#include "steam_session.h"

#include "log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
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
        if (a.steamId != b.steamId || a.relay != b.relay || a.name != b.name)
            return false;
    }

    return true;
}

void PublishSnapshot(SessionSnapshot snapshot)
{
    auto next = std::make_shared<SessionSnapshot>(std::move(snapshot));

    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    if (g_snapshot && SameSnapshot(*g_snapshot, *next))
        return;

    g_snapshot = std::move(next);
    ++g_snapshotGeneration;
    g_publishedGeneration.store(g_snapshotGeneration, std::memory_order_release);
}

void MonitorLoop()
{
    SteamApi api;
    std::unordered_map<uint64_t, std::wstring> nameCache;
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
