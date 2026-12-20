#include "steam_session.h"

#include <winsock2.h>

#include "log.h"

#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace
{
// Matches Steamworks' P2PSessionState_t.
struct P2PSessionState
{
    uint8_t connectionActive;
    uint8_t connecting;
    uint8_t sessionError;
    uint8_t usingRelay;
    int32_t bytesQueuedForSend;
    int32_t packetsQueuedForSend;
    uint32_t remoteIp;
    uint16_t remotePort;
};
static_assert(sizeof(P2PSessionState) == 20, "P2PSessionState_t layout changed");

// Dark Souls III 1.15.2 global RVA fallbacks. The preferred path scans the
// executable for the instructions that load these globals so minor game
// updates do not silently break character name discovery.
constexpr uintptr_t kWorldChrManFallback = 0x477FDB8;
constexpr uintptr_t kSprjSessionManagerFallback = 0x4796270;

const std::vector<int> kWorldChrManPattern = {
    0x48, 0x8B, 0x1D, -1,   -1,   -1,   -1,   0x48, 0x8B, 0xF9, 0x48,
    0x85, 0xDB, -1,   -1,   0x8B, 0x11, 0x85, 0xD2, -1,   -1,   0x8D,
};

const std::vector<int> kSprjSessionManagerPattern = {
    0x48, 0x8B, 0x0D, -1,   -1,   -1,   -1,   0x41, 0x8B, 0xF9,
    0x49, 0x8B, 0xF0, 0x8B, 0xEA, 0x48, 0x85, 0xC9, 0x75, 0x26,
};

bool IsUsablePointer(uintptr_t address)
{
    return address >= 0x10000u && address < 0x00007FFFFFFE0000ull;
}

bool ReadMemory(uintptr_t address, void* buffer, size_t size)
{
    if (!buffer || size == 0 || !IsUsablePointer(address))
        return false;

    SIZE_T bytesRead = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address),
                           buffer, size, &bytesRead))
    {
        return false;
    }

    return bytesRead == size;
}

bool ReadPointer(uintptr_t address, uintptr_t& value)
{
    return ReadMemory(address, &value, sizeof(value));
}

template <typename T>
bool ReadValue(uintptr_t address, T& value)
{
    return ReadMemory(address, &value, sizeof(value));
}

std::wstring ReadCharacterNameAt(uintptr_t address)
{
    wchar_t buffer[17] = {};
    if (!ReadMemory(address, buffer, 16 * sizeof(wchar_t)))
        return {};
    buffer[16] = L'\0';
    return std::wstring(buffer);
}

bool ResolveRipRelativeTarget(HMODULE module, const std::vector<int>& pattern,
                              uintptr_t& target)
{
    if (!module || pattern.size() < 7)
        return false;

    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;

    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(base);
    const uintptr_t imageEnd = imageBase + nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);

    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        const IMAGE_SECTION_HEADER& section = sections[i];
        if (!(section.Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;

        const uintptr_t sectionStart =
            reinterpret_cast<uintptr_t>(base) + section.VirtualAddress;
        if (sectionStart < imageBase || sectionStart >= imageEnd)
            continue;

        size_t sectionSize = section.SizeOfRawData;
        if (sectionSize > imageEnd - sectionStart)
            sectionSize = static_cast<size_t>(imageEnd - sectionStart);
        if (sectionSize < pattern.size())
            continue;

        const auto* begin = reinterpret_cast<const uint8_t*>(sectionStart);
        const size_t lastOffset = sectionSize - pattern.size();
        for (size_t offset = 0; offset <= lastOffset; ++offset)
        {
            if (pattern[0] >= 0 &&
                begin[offset] != static_cast<uint8_t>(pattern[0]))
            {
                continue;
            }

            bool matches = true;
            for (size_t j = 1; j < pattern.size(); ++j)
            {
                if (pattern[j] >= 0 &&
                    begin[offset + j] != static_cast<uint8_t>(pattern[j]))
                {
                    matches = false;
                    break;
                }
            }
            if (!matches)
                continue;

            int32_t displacement = 0;
            std::memcpy(&displacement, begin + offset + 3, sizeof(displacement));
            const uintptr_t instructionAddress =
                sectionStart + static_cast<uintptr_t>(offset);
            const uintptr_t resolved =
                instructionAddress + 7 +
                static_cast<uintptr_t>(static_cast<intptr_t>(displacement));
            if (resolved >= imageBase && resolved < imageEnd)
            {
                target = resolved;
                return true;
            }
        }
    }

    return false;
}

uint64_t ReadTruePlayerSteamId(uintptr_t playerIns, uintptr_t sessionManager)
{
    if (!IsUsablePointer(sessionManager))
        return 0;

    uintptr_t networkObject = 0;
    if (!ReadPointer(playerIns + 0x1FD0, networkObject) ||
        !IsUsablePointer(networkObject))
    {
        return 0;
    }

    uint64_t playerNetHandle = 0;
    if (!ReadValue(networkObject + 0x8, playerNetHandle) || playerNetHandle == 0)
        return 0;

    uintptr_t sessionObject = 0;
    if (!ReadPointer(sessionManager + 0x18, sessionObject) ||
        !IsUsablePointer(sessionObject))
    {
        return 0;
    }

    const uintptr_t connection = sessionObject + 0x68;
    uintptr_t begin = 0;
    uintptr_t end = 0;
    if (!ReadPointer(connection, begin) || !ReadPointer(connection + 8, end) ||
        !IsUsablePointer(begin) || end <= begin)
    {
        return 0;
    }

    for (size_t i = 0; i <= 100; ++i)
    {
        const uintptr_t entryAddress = begin + i * sizeof(uintptr_t);
        if (entryAddress < begin || entryAddress >= end)
            break;

        uintptr_t entry = 0;
        if (!ReadPointer(entryAddress, entry) || !IsUsablePointer(entry))
            continue;

        uint64_t currentHandle = 0;
        if (!ReadValue(entry + 0x68, currentHandle) ||
            currentHandle != playerNetHandle)
        {
            continue;
        }

        uint64_t steamId = 0;
        if (!ReadValue(entry + 0xC8, steamId))
            return 0;
        return steamId;
    }

    return 0;
}

class GameMemoryReader
{
public:
    void Resolve()
    {
        module_ = GetModuleHandleW(nullptr);
        if (!module_)
        {
            Log("Could not get the game module for character name reading");
            return;
        }

        const uintptr_t base = reinterpret_cast<uintptr_t>(module_);
        if (!ResolveRipRelativeTarget(module_, kWorldChrManPattern,
                                      worldChrManAddress_))
        {
            worldChrManAddress_ = base + kWorldChrManFallback;
            Log("WorldChrMan signature not found; using fallback offset");
        }

        if (!ResolveRipRelativeTarget(module_, kSprjSessionManagerPattern,
                                      sprjSessionManagerAddress_))
        {
            sprjSessionManagerAddress_ = base + kSprjSessionManagerFallback;
            Log("SprjSessionManager signature not found; using fallback offset");
        }
    }

    void ReadCharacterNames(
        std::unordered_map<uint64_t, std::wstring>& characterNames) const
    {
        characterNames.clear();

        uintptr_t worldChrMan = 0;
        if (!ReadPointer(worldChrManAddress_, worldChrMan))
            return;

        uintptr_t entries = 0;
        if (!ReadPointer(worldChrMan + 0x40, entries))
            return;

        uintptr_t sessionManager = 0;
        ReadPointer(sprjSessionManagerAddress_, sessionManager);

        for (uintptr_t slot = 1; slot <= 5; ++slot)
        {
            uintptr_t playerIns = 0;
            if (!ReadPointer(entries + slot * 0x38, playerIns))
                continue;

            uintptr_t gameData = 0;
            if (!ReadPointer(playerIns + 0x1FA0, gameData))
                continue;

            std::wstring name = ReadCharacterNameAt(gameData + 0x88);
            if (name.empty())
                continue;

            const uint64_t steamId =
                ReadTruePlayerSteamId(playerIns, sessionManager);
            if (steamId == 0)
                continue;

            characterNames[steamId] = std::move(name);
        }
    }

private:
    HMODULE module_ = nullptr;
    uintptr_t worldChrManAddress_ = 0;
    uintptr_t sprjSessionManagerAddress_ = 0;
};

constexpr DWORD kPingIntervalMs = 1000;
constexpr DWORD kPingTimeoutMs = 750;
constexpr DWORD kTraceHopTimeoutMs = 200;
constexpr DWORD kTraceProbeTimeoutMs = 400;
constexpr DWORD kTraceRescanIntervalMs = 30000;
constexpr int kTraceMaxTtl = 30;
constexpr int kTraceSilentHopLimit = 4;

uint32_t ByteSwap32(uint32_t value)
{
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
           ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

// Steam's P2PSessionState_t::m_nRemoteIP stores 1.2.3.4 as 0x01020304 on
// little-endian hosts. Format that value without going through winsock.
void FormatSteamIpv4(uint32_t ip, char* buffer, size_t bufferSize)
{
    if (!buffer || bufferSize == 0)
        return;
    snprintf(buffer, bufferSize, "%u.%u.%u.%u", (ip >> 24) & 0xFFu,
             (ip >> 16) & 0xFFu, (ip >> 8) & 0xFFu, ip & 0xFFu);
}

struct PingProbe
{
    uint32_t remoteIp = 0;
    uint16_t remotePort = 0;
    std::atomic<int> pingMs{-1};
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;

    ~PingProbe()
    {
        Stop();
    }

    void Stop()
    {
        stop.store(true, std::memory_order_relaxed);
        wake.notify_all();
        if (thread.joinable())
            thread.join();
    }
};

struct EchoResult
{
    DWORD replyCount = 0;
    DWORD status = 0;
    DWORD error = 0;
    DWORD roundTripMs = 0;
    DWORD elapsedMs = 0;
    bool replied = false;
};

EchoResult SendEchoOnce(HANDLE icmp, IPAddr destination, char* payload,
                        WORD payloadSize, unsigned char* replyBuffer,
                        DWORD replyBufferSize, int ttl, DWORD timeout)
{
    IP_OPTION_INFORMATION options = {};
    options.Ttl = static_cast<UCHAR>(ttl);
    IP_OPTION_INFORMATION* optionsPtr = ttl > 0 ? &options : nullptr;

    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    SetLastError(0);
    DWORD replies = IcmpSendEcho(icmp, destination, payload, payloadSize,
                                 optionsPtr, replyBuffer, replyBufferSize,
                                 timeout);
    const DWORD error = GetLastError();
    const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               Clock::now() - started)
                               .count();

    EchoResult result;
    result.replyCount = replies;
    result.error = error;
    result.elapsedMs = static_cast<DWORD>(
        elapsedUs <= 0 ? 0 : (elapsedUs + 999) / 1000);

    if (replies > 0 && replyBuffer)
    {
        const auto* reply =
            reinterpret_cast<const ICMP_ECHO_REPLY*>(replyBuffer);
        result.replied = true;
        result.status = reply->Status;
        result.roundTripMs = reply->RoundTripTime;
    }
    else
    {
        result.status = error;
    }
    return result;
}

bool IsTtlExpired(const EchoResult& result)
{
    return result.replied &&
           (result.status == IP_TTL_EXPIRED_TRANSIT ||
            result.status == IP_TTL_EXPIRED_REASSEM);
}

DWORD TraceRoundTripMs(const EchoResult& result)
{
    // Windows can leave RoundTripTime unset on TTL-expired replies.
    return result.roundTripMs > 0 ? result.roundTripMs : result.elapsedMs;
}

struct TraceScanResult
{
    bool found = false;
    int ttl = 0;
    int rttMs = 0;
    bool targetReplied = false;
};

TraceScanResult ScanTraceroute(PingProbe* probe, HANDLE icmp, IPAddr destination,
                               char* payload, WORD payloadSize,
                               unsigned char* replyBuffer, DWORD replyBufferSize)
{
    TraceScanResult best;
    int silentHops = 0;

    for (int ttl = 1; ttl <= kTraceMaxTtl; ++ttl)
    {
        if (probe->stop.load(std::memory_order_relaxed))
            break;

        const EchoResult result =
            SendEchoOnce(icmp, destination, payload, payloadSize, replyBuffer,
                         replyBufferSize, ttl, kTraceHopTimeoutMs);

        if (IsTtlExpired(result))
        {
            best.found = true;
            best.ttl = ttl;
            best.rttMs = static_cast<int>(TraceRoundTripMs(result));
            best.targetReplied = false;
            silentHops = 0;
            continue;
        }

        if (result.replied && result.status == IP_SUCCESS)
        {
            best.found = true;
            best.ttl = ttl;
            best.rttMs = static_cast<int>(result.roundTripMs);
            best.targetReplied = true;
            break;
        }

        ++silentHops;
        if (best.found && silentHops >= kTraceSilentHopLimit)
            break;
    }

    return best;
}

void RunPingProbe(PingProbe* probe)
{
    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE || !icmp)
    {
        static std::atomic<bool> loggedFailure{false};
        if (!loggedFailure.exchange(true))
            Log("ICMP ping is unavailable (%lu)", GetLastError());
        return;
    }

    char ipText[16] = {};
    FormatSteamIpv4(probe->remoteIp, ipText, sizeof(ipText));
    const IPAddr destination = static_cast<IPAddr>(ByteSwap32(probe->remoteIp));
    char payload[32] = {};
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = static_cast<char>(i);

    alignas(ICMP_ECHO_REPLY) unsigned char replyBuffer[
        sizeof(ICMP_ECHO_REPLY) + sizeof(payload) + 8] = {};

    int cachedTraceTtl = 0;
    ULONGLONG lastTraceScanAt = 0;
    bool loggedDirectFailure = false;
    int lastReportedKind = 0; // 1 direct, 2 trace, -1 no response
    int lastReportedTtl = 0;

    while (!probe->stop.load(std::memory_order_relaxed))
    {
        const ULONGLONG cycleStarted = GetTickCount64();
        int ping = -1;
        int mode = -1;
        int traceTtl = 0;
        bool traceTargetReply = false;

        const EchoResult direct =
            SendEchoOnce(icmp, destination, payload,
                         static_cast<WORD>(sizeof(payload)), replyBuffer,
                         static_cast<DWORD>(sizeof(replyBuffer)), 0,
                         kPingTimeoutMs);
        if (direct.replied && direct.status == IP_SUCCESS)
        {
            ping = static_cast<int>(direct.roundTripMs);
            mode = 1;
            if (lastReportedKind != 1)
            {
                Log("Ping %s: direct ICMP echo %d ms", ipText, ping);
                lastReportedKind = 1;
                lastReportedTtl = 0;
            }
        }
        else
        {
            if (!loggedDirectFailure)
            {
                Log("ICMP echo to %s timed out or failed "
                    "(replies=%lu status/error=%lu rtt=%lu elapsed=%lu ms); "
                    "trying traceroute fallback",
                    ipText, static_cast<unsigned long>(direct.replyCount),
                    static_cast<unsigned long>(direct.status),
                    static_cast<unsigned long>(direct.roundTripMs),
                    static_cast<unsigned long>(direct.elapsedMs));
                loggedDirectFailure = true;
            }

            if (cachedTraceTtl > 0)
            {
                const EchoResult hop = SendEchoOnce(
                    icmp, destination, payload,
                    static_cast<WORD>(sizeof(payload)), replyBuffer,
                    static_cast<DWORD>(sizeof(replyBuffer)), cachedTraceTtl,
                    kTraceProbeTimeoutMs);
                if (IsTtlExpired(hop))
                {
                    ping = static_cast<int>(TraceRoundTripMs(hop));
                    mode = 2;
                    traceTtl = cachedTraceTtl;
                }
                else if (hop.replied && hop.status == IP_SUCCESS)
                {
                    ping = static_cast<int>(hop.roundTripMs);
                    mode = 2;
                    traceTtl = cachedTraceTtl;
                    traceTargetReply = true;
                }
                else
                {
                    cachedTraceTtl = 0;
                    lastTraceScanAt = 0;
                }
            }

            if (mode < 0 && cachedTraceTtl == 0)
            {
                const ULONGLONG now = GetTickCount64();
                if (lastTraceScanAt == 0 ||
                    now - lastTraceScanAt >= kTraceRescanIntervalMs)
                {
                    lastTraceScanAt = now;
                    const TraceScanResult scan = ScanTraceroute(
                        probe, icmp, destination, payload,
                        static_cast<WORD>(sizeof(payload)), replyBuffer,
                        static_cast<DWORD>(sizeof(replyBuffer)));
                    if (scan.found)
                    {
                        cachedTraceTtl = scan.ttl;
                        ping = scan.rttMs;
                        mode = 2;
                        traceTtl = scan.ttl;
                        traceTargetReply = scan.targetReplied;
                    }
                    else
                    {
                        if (lastReportedKind != -1)
                        {
                            Log("ICMP traceroute to %s found no responding hops",
                                ipText);
                        }
                        lastReportedKind = -1;
                        lastReportedTtl = 0;
                    }
                }
            }
        }

        if (mode == 2 && (lastReportedKind != 2 ||
                          lastReportedTtl != traceTtl))
        {
            Log("Ping %s: traceroute estimate %d ms via hop TTL %d%s",
                ipText, ping, traceTtl,
                traceTargetReply ? " (target)" : "");
            lastReportedKind = 2;
            lastReportedTtl = traceTtl;
        }

        probe->pingMs.store(ping, std::memory_order_relaxed);

        const ULONGLONG elapsed = GetTickCount64() - cycleStarted;
        const DWORD waitMs =
            elapsed < kPingIntervalMs
                ? static_cast<DWORD>(kPingIntervalMs - elapsed)
                : 100u;
        std::unique_lock<std::mutex> lock(probe->mutex);
        probe->wake.wait_for(lock, std::chrono::milliseconds(waitMs), [probe] {
            return probe->stop.load(std::memory_order_relaxed);
        });
    }

    IcmpCloseHandle(icmp);
}

using GetHSteamPipeFn = int32_t (*)();
using InterfaceAccessorFn = void* (*)();

// Modern Steamworks SDK flat exports.
using FlatGetCoplayFriendCountFn = int (*)(void*);
using FlatGetCoplayFriendFn = uint64_t (*)(void*, int);
using FlatGetFriendPersonaNameFn = const char* (*)(void*, uint64_t);
using FlatGetP2PSessionStateFn = bool (*)(void*, uint64_t, P2PSessionState*);

// Legacy Steamworks interfaces (SteamFriends013 and SteamNetworking005).
// The CSteamID arguments are 64-bit values on Windows x64. GetCoplayFriend
// returns CSteamID by hidden pointer in RDX, with the index in R8D.
using VtableGetCoplayFriendCountFn = int (*)(void*);
using VtableGetCoplayFriendFn = void (*)(void*, uint64_t*, int);
using VtableGetFriendPersonaNameFn = const char* (*)(void*, uint64_t);
using VtableGetP2PSessionStateFn = bool (*)(void*, uint64_t, P2PSessionState*);

constexpr size_t kFriendsGetFriendPersonaNameSlot = 7;
constexpr size_t kFriendsGetCoplayFriendCountSlot = 43;
constexpr size_t kFriendsGetCoplayFriendSlot = 44;
constexpr size_t kNetworkingGetP2PSessionStateSlot = 6;

std::mutex g_snapshotMutex;
SessionSnapshotPtr g_snapshot;
uint64_t g_snapshotGeneration = 0;
std::atomic<uint64_t> g_publishedGeneration{0};
std::atomic<bool> g_monitorStarted = false;

std::wstring Utf8ToWide(const char* text)
{
    if (!text || !*text)
        return {};

    const int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (length <= 1)
        return {};

    std::wstring result(static_cast<size_t>(length - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), length);
    return result;
}

template <typename Function>
Function VtableFunction(void* object, size_t slot)
{
    if (!object)
        return nullptr;

    void** vtable = *reinterpret_cast<void***>(object);
    if (!vtable)
        return nullptr;

    return reinterpret_cast<Function>(vtable[slot]);
}

void* FindExportByPrefix(HMODULE module, const char* prefix)
{
    if (!module)
        return nullptr;

    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    const IMAGE_DATA_DIRECTORY& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (directory.VirtualAddress == 0 || directory.Size == 0)
        return nullptr;

    const auto* exports =
        reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);

    const size_t prefixLength = strlen(prefix);
    const char* bestName = nullptr;
    long bestVersion = -1;

    for (DWORD i = 0; i < exports->NumberOfNames; ++i)
    {
        const char* name = reinterpret_cast<const char*>(base + names[i]);
        if (strncmp(name, prefix, prefixLength) != 0)
            continue;

        char* end = nullptr;
        const long version = strtol(name + prefixLength, &end, 10);
        if (end == name + prefixLength)
            continue;

        if (version > bestVersion)
        {
            bestVersion = version;
            bestName = name;
        }
    }

    if (!bestName)
        return nullptr;

    for (DWORD i = 0; i < exports->NumberOfNames; ++i)
    {
        const char* name = reinterpret_cast<const char*>(base + names[i]);
        if (strcmp(name, bestName) == 0)
            return const_cast<uint8_t*>(base) + functions[ordinals[i]];
    }

    return nullptr;
}

class SteamApi
{
public:
    bool Resolve()
    {
        HMODULE module = GetModuleHandleW(L"steam_api64.dll");
        if (!module)
        {
            module_ = nullptr;
            resolved_ = false;
            error_ = "steam_api64.dll is not loaded yet";
            return false;
        }

        if (module == module_ && resolved_)
            return true;

        Reset();
        module_ = module;

        getHSteamPipe_ = reinterpret_cast<GetHSteamPipeFn>(
            GetProcAddress(module, "SteamAPI_GetHSteamPipe"));

        friendsAccessor_ = reinterpret_cast<InterfaceAccessorFn>(
            FindExportByPrefix(module, "SteamAPI_SteamFriends_v"));
        if (!friendsAccessor_)
            friendsAccessor_ = reinterpret_cast<InterfaceAccessorFn>(
                GetProcAddress(module, "SteamFriends"));

        networkingAccessor_ = reinterpret_cast<InterfaceAccessorFn>(
            FindExportByPrefix(module, "SteamAPI_SteamNetworking_v"));
        if (!networkingAccessor_)
            networkingAccessor_ = reinterpret_cast<InterfaceAccessorFn>(
                GetProcAddress(module, "SteamNetworking"));

        flatGetCoplayFriendCount_ = reinterpret_cast<FlatGetCoplayFriendCountFn>(
            GetProcAddress(module, "SteamAPI_ISteamFriends_GetCoplayFriendCount"));
        flatGetCoplayFriend_ = reinterpret_cast<FlatGetCoplayFriendFn>(
            GetProcAddress(module, "SteamAPI_ISteamFriends_GetCoplayFriend"));
        flatGetFriendPersonaName_ = reinterpret_cast<FlatGetFriendPersonaNameFn>(
            GetProcAddress(module, "SteamAPI_ISteamFriends_GetFriendPersonaName"));
        flatGetP2PSessionState_ = reinterpret_cast<FlatGetP2PSessionStateFn>(
            GetProcAddress(module, "SteamAPI_ISteamNetworking_GetP2PSessionState"));

        if (!getHSteamPipe_ || !friendsAccessor_ || !networkingAccessor_)
        {
            error_ = "required Steamworks exports are missing";
            Reset();
            return false;
        }

        if (flatGetCoplayFriendCount_ && flatGetCoplayFriend_ &&
            flatGetFriendPersonaName_ && flatGetP2PSessionState_)
        {
            mode_ = Mode::Flat;
            resolved_ = true;
            return true;
        }

        const bool hasLegacyAccessors =
            GetProcAddress(module, "SteamFriends") != nullptr &&
            GetProcAddress(module, "SteamNetworking") != nullptr;
        if (hasLegacyAccessors)
        {
            mode_ = Mode::Legacy;
            resolved_ = true;
            return true;
        }

        error_ = "required Steamworks exports are missing";
        Reset();
        return false;
    }

    bool IsInitialized() const
    {
        return getHSteamPipe_ && getHSteamPipe_() != 0;
    }

    void* Friends() const
    {
        return friendsAccessor_ ? friendsAccessor_() : nullptr;
    }

    void* Networking() const
    {
        return networkingAccessor_ ? networkingAccessor_() : nullptr;
    }

    int CoplayFriendCount(void* friends) const
    {
        if (mode_ == Mode::Flat)
            return flatGetCoplayFriendCount_(friends);

        const auto function =
            VtableFunction<VtableGetCoplayFriendCountFn>(
                friends, kFriendsGetCoplayFriendCountSlot);
        return function ? function(friends) : 0;
    }

    uint64_t CoplayFriend(void* friends, int index) const
    {
        if (mode_ == Mode::Flat)
            return flatGetCoplayFriend_(friends, index);

        const auto function = VtableFunction<VtableGetCoplayFriendFn>(
            friends, kFriendsGetCoplayFriendSlot);
        if (!function)
            return 0;

        uint64_t steamId = 0;
        function(friends, &steamId, index);
        return steamId;
    }

    const char* PersonaName(void* friends, uint64_t steamId) const
    {
        if (mode_ == Mode::Flat)
            return flatGetFriendPersonaName_(friends, steamId);

        const auto function = VtableFunction<VtableGetFriendPersonaNameFn>(
            friends, kFriendsGetFriendPersonaNameSlot);
        return function ? function(friends, steamId) : nullptr;
    }

    bool SessionState(void* networking, uint64_t steamId,
                      P2PSessionState* state) const
    {
        if (mode_ == Mode::Flat)
            return flatGetP2PSessionState_(networking, steamId, state);

        const auto function = VtableFunction<VtableGetP2PSessionStateFn>(
            networking, kNetworkingGetP2PSessionStateSlot);
        return function ? function(networking, steamId, state) : false;
    }

    const char* Error() const
    {
        return error_.c_str();
    }

    const char* ModeName() const
    {
        return mode_ == Mode::Flat ? "flat exports" : "legacy interfaces";
    }

private:
    enum class Mode
    {
        None,
        Flat,
        Legacy,
    };

    void Reset()
    {
        module_ = nullptr;
        resolved_ = false;
        mode_ = Mode::None;
        getHSteamPipe_ = nullptr;
        friendsAccessor_ = nullptr;
        networkingAccessor_ = nullptr;
        flatGetCoplayFriendCount_ = nullptr;
        flatGetCoplayFriend_ = nullptr;
        flatGetFriendPersonaName_ = nullptr;
        flatGetP2PSessionState_ = nullptr;
    }

    HMODULE module_ = nullptr;
    bool resolved_ = false;
    Mode mode_ = Mode::None;
    std::string error_;
    GetHSteamPipeFn getHSteamPipe_ = nullptr;
    InterfaceAccessorFn friendsAccessor_ = nullptr;
    InterfaceAccessorFn networkingAccessor_ = nullptr;
    FlatGetCoplayFriendCountFn flatGetCoplayFriendCount_ = nullptr;
    FlatGetCoplayFriendFn flatGetCoplayFriend_ = nullptr;
    FlatGetFriendPersonaNameFn flatGetFriendPersonaName_ = nullptr;
    FlatGetP2PSessionStateFn flatGetP2PSessionState_ = nullptr;
};

bool SameSnapshot(const SessionSnapshot& left, const SessionSnapshot& right)
{
    if (left.steamReady != right.steamReady ||
        left.players.size() != right.players.size())
    {
        return false;
    }

    for (size_t i = 0; i < left.players.size(); ++i)
    {
        const PlayerInfo& a = left.players[i];
        const PlayerInfo& b = right.players[i];
        if (a.steamId != b.steamId || a.relay != b.relay ||
            a.name != b.name || a.characterName != b.characterName ||
            a.pingMs != b.pingMs)
        {
            return false;
        }
    }

    return true;
}

std::string WideToUtf8(const std::wstring& text)
{
    if (text.empty())
        return {};

    const int inputLength = static_cast<int>(text.size());
    const int outputLength = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), inputLength, nullptr, 0, nullptr, nullptr);
    if (outputLength <= 0)
        return "?";

    std::string result(static_cast<size_t>(outputLength), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text.data(), inputLength,
                            result.data(), outputLength, nullptr, nullptr) <= 0)
    {
        return "?";
    }
    return result;
}

void LogPlayer(const PlayerInfo& player)
{
    const std::string steamName = WideToUtf8(player.name);
    const std::string characterName =
        player.characterName.empty() ? "(not available)"
                                     : WideToUtf8(player.characterName);
    char pingText[32] = {};
    if (player.pingMs < 0)
        snprintf(pingText, sizeof(pingText), "--");
    else
        snprintf(pingText, sizeof(pingText), "%d ms", player.pingMs);

    Log("Player: steam=\"%s\" character=\"%s\" ping=%s steamId=%llu%s",
        steamName.empty() ? "Unknown" : steamName.c_str(),
        characterName.c_str(), pingText,
        static_cast<unsigned long long>(player.steamId),
        player.relay ? " [relay]" : "");
}

void PublishSnapshot(SessionSnapshot snapshot)
{
    auto next = std::make_shared<SessionSnapshot>(std::move(snapshot));
    SessionSnapshotPtr previous;

    {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        if (g_snapshot && SameSnapshot(*g_snapshot, *next))
            return;

        previous = g_snapshot;
        g_snapshot = next;
        ++g_snapshotGeneration;
        g_publishedGeneration.store(g_snapshotGeneration,
                                    std::memory_order_release);
    }

    for (const PlayerInfo& player : next->players)
    {
        const PlayerInfo* oldPlayer = nullptr;
        if (previous)
        {
            for (const PlayerInfo& candidate : previous->players)
            {
                if (candidate.steamId == player.steamId)
                {
                    oldPlayer = &candidate;
                    break;
                }
            }
        }

        if (!oldPlayer)
            LogPlayer(player);
    }
}

void MonitorLoop()
{
    GameMemoryReader gameMemory;
    gameMemory.Resolve();

    SteamApi api;
    std::unordered_map<uint64_t, std::wstring> nameCache;
    std::unordered_map<uint64_t, std::unique_ptr<PingProbe>> pingProbes;
    std::unordered_map<uint64_t, uint64_t> loggedEndpoints;
    std::string loggedResolveError;
    bool loggedWaiting = false;
    bool loggedMissingInterfaces = false;
    bool loggedReady = false;

    for (;;)
    {
        SessionSnapshot snapshot;

        if (!api.Resolve())
        {
            const std::string error = api.Error();
            if (error != loggedResolveError)
            {
                Log("Steam API: %s", error.c_str());
                loggedResolveError = error;
            }
            loggedWaiting = false;
            loggedMissingInterfaces = false;
            loggedReady = false;
        }
        else
        {
            loggedResolveError.clear();

            if (!api.IsInitialized())
            {
                if (!loggedWaiting)
                {
                    Log("Waiting for Steam to initialize");
                    loggedWaiting = true;
                }
                loggedMissingInterfaces = false;
                loggedReady = false;
            }
            else
            {
                loggedWaiting = false;

                void* friends = api.Friends();
                void* networking = api.Networking();
                if (friends && networking)
                {
                    snapshot.steamReady = true;
                    loggedMissingInterfaces = false;

                    int count = api.CoplayFriendCount(friends);
                    if (count > 0)
                    {
                        // The coplay list is small; cap it defensively anyway.
                        if (count > 128)
                            count = 128;

                        snapshot.players.reserve(static_cast<size_t>(count));

                        std::unordered_map<uint64_t, std::wstring> characterNames;
                        gameMemory.ReadCharacterNames(characterNames);

                        for (int i = 0; i < count; ++i)
                        {
                            const uint64_t steamId = api.CoplayFriend(friends, i);
                            if (steamId == 0)
                                continue;

                            P2PSessionState state = {};
                            if (!api.SessionState(networking, steamId, &state))
                                continue;
                            if (!state.connectionActive && !state.connecting)
                                continue;

                            PlayerInfo player;
                            player.steamId = steamId;
                            player.relay = state.usingRelay != 0;

                            char ipText[16] = {};
                            FormatSteamIpv4(state.remoteIp, ipText, sizeof(ipText));
                            const uint64_t endpointKey =
                                (static_cast<uint64_t>(state.connectionActive != 0) << 49) |
                                (static_cast<uint64_t>(state.connecting != 0) << 50) |
                                (static_cast<uint64_t>(state.usingRelay) << 48) |
                                (static_cast<uint64_t>(state.remotePort) << 32) |
                                state.remoteIp;
                            const auto loggedEndpoint = loggedEndpoints.find(steamId);
                            if (loggedEndpoint == loggedEndpoints.end() ||
                                loggedEndpoint->second != endpointKey)
                            {
                                Log("P2P peer %llu: endpoint=%s:%u rawIp=0x%08lX "
                                    "relay=%u active=%u connecting=%u error=%u",
                                    static_cast<unsigned long long>(steamId),
                                    ipText, static_cast<unsigned>(state.remotePort),
                                    static_cast<unsigned long>(state.remoteIp),
                                    static_cast<unsigned>(state.usingRelay),
                                    static_cast<unsigned>(state.connectionActive),
                                    static_cast<unsigned>(state.connecting),
                                    static_cast<unsigned>(state.sessionError));
                                loggedEndpoints[steamId] = endpointKey;
                            }

                            const auto character = characterNames.find(steamId);
                            if (character != characterNames.end())
                                player.characterName = character->second;

                            const auto cached = nameCache.find(steamId);
                            if (cached != nameCache.end())
                            {
                                player.name = cached->second;
                            }
                            else
                            {
                                player.name = Utf8ToWide(
                                    api.PersonaName(friends, steamId));
                                if (player.name.empty())
                                {
                                    player.name = L"Unknown";
                                }
                                else
                                {
                                    if (nameCache.size() >= 1024)
                                        nameCache.clear();
                                    nameCache.emplace(steamId, player.name);
                                }
                            }

                            if (state.remoteIp != 0)
                            {
                                auto probe = pingProbes.find(steamId);
                                if (probe != pingProbes.end() &&
                                    (probe->second->remoteIp != state.remoteIp ||
                                     probe->second->remotePort != state.remotePort))
                                {
                                    pingProbes.erase(probe);
                                    probe = pingProbes.end();
                                }

                                if (probe == pingProbes.end())
                                {
                                    auto created = std::make_unique<PingProbe>();
                                    created->remoteIp = state.remoteIp;
                                    created->remotePort = state.remotePort;
                                    created->thread =
                                        std::thread(&RunPingProbe, created.get());
                                    probe = pingProbes
                                                .emplace(steamId,
                                                         std::move(created))
                                                .first;
                                }

                                player.pingMs = probe->second->pingMs.load(
                                    std::memory_order_relaxed);
                            }

                            snapshot.players.push_back(std::move(player));
                        }
                    }

                    std::sort(snapshot.players.begin(), snapshot.players.end(),
                              [](const PlayerInfo& left, const PlayerInfo& right) {
                                  if (left.name != right.name)
                                      return left.name < right.name;
                                  return left.steamId < right.steamId;
                              });

                    if (!loggedReady)
                    {
                        Log("Steam is ready; monitoring P2P sessions (%s)",
                            api.ModeName());
                        loggedReady = true;
                    }
                }
                else
                {
                    loggedReady = false;
                    if (!loggedMissingInterfaces)
                    {
                        Log("Steam interfaces are not available yet");
                        loggedMissingInterfaces = true;
                    }
                }
            }
        }

        for (auto it = pingProbes.begin(); it != pingProbes.end();)
        {
            bool active = false;
            for (const PlayerInfo& player : snapshot.players)
            {
                if (player.steamId == it->first)
                {
                    active = true;
                    break;
                }
            }

            if (active)
                ++it;
            else
                it = pingProbes.erase(it);
        }

        for (auto it = loggedEndpoints.begin(); it != loggedEndpoints.end();)
        {
            bool active = false;
            for (const PlayerInfo& player : snapshot.players)
            {
                if (player.steamId == it->first)
                {
                    active = true;
                    break;
                }
            }

            if (active)
                ++it;
            else
                it = loggedEndpoints.erase(it);
        }

        PublishSnapshot(std::move(snapshot));

        Sleep(1000);
    }
}
}

void StartSteamMonitor()
{
    if (g_monitorStarted.exchange(true))
        return;

    {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        if (!g_snapshot)
        {
            g_snapshot = std::make_shared<const SessionSnapshot>();
            ++g_snapshotGeneration;
            g_publishedGeneration.store(
                g_snapshotGeneration, std::memory_order_release);
        }
    }

    std::thread(MonitorLoop).detach();
}

void PollSessionSnapshot(SessionSnapshotPtr& snapshot, uint64_t& version)
{
    const uint64_t published = g_publishedGeneration.load(std::memory_order_acquire);
    if (snapshot && published == version)
        return;

    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    version = g_snapshotGeneration;
    if (g_snapshot)
    {
        snapshot = g_snapshot;
    }
    else if (!snapshot)
    {
        static const SessionSnapshotPtr kEmpty =
            std::make_shared<const SessionSnapshot>();
        snapshot = kEmpty;
    }
}
