#include "hooks.h"
#include "log.h"

#include <windows.h>
#include <unknwn.h>

#include <string>

namespace
{
HMODULE g_realDInput8 = nullptr;

using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

DirectInput8CreateFn g_realDirectInput8Create = nullptr;

void EnsureRealDInput8()
{
    if (g_realDInput8)
        return;

    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
    {
        Log("GetSystemDirectoryW failed (%lu)", GetLastError());
        return;
    }

    std::wstring path(systemDirectory);
    path += L"\\dinput8.dll";

    g_realDInput8 = LoadLibraryW(path.c_str());
    if (!g_realDInput8)
    {
        Log("Failed to load the system dinput8.dll (%lu)", GetLastError());
        return;
    }

    g_realDirectInput8Create = reinterpret_cast<DirectInput8CreateFn>(
        GetProcAddress(g_realDInput8, "DirectInput8Create"));
    if (!g_realDirectInput8Create)
        Log("System dinput8.dll does not export DirectInput8Create");
}

template <typename T>
T RealDInput8Proc(const char* name)
{
    EnsureRealDInput8();
    if (!g_realDInput8)
        return nullptr;
    return reinterpret_cast<T>(GetProcAddress(g_realDInput8, name));
}

DWORD WINAPI InitThread(LPVOID)
{
    StartHooks();
    return 0;
}
}

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE instance, DWORD version, REFIID interfaceId,
    LPVOID* output, LPUNKNOWN outer)
{
    EnsureRealDInput8();
    if (!g_realDirectInput8Create)
        return E_FAIL;
    return g_realDirectInput8Create(instance, version, interfaceId, output, outer);
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(
    REFCLSID classId, REFIID interfaceId, LPVOID* output)
{
    using Function = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
    const Function function = RealDInput8Proc<Function>("DllGetClassObject");
    return function ? function(classId, interfaceId, output) : E_FAIL;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow()
{
    using Function = HRESULT(WINAPI*)();
    const Function function = RealDInput8Proc<Function>("DllCanUnloadNow");
    return function ? function() : S_FALSE;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllRegisterServer()
{
    using Function = HRESULT(WINAPI*)();
    const Function function = RealDInput8Proc<Function>("DllRegisterServer");
    return function ? function() : E_FAIL;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllUnregisterServer()
{
    using Function = HRESULT(WINAPI*)();
    const Function function = RealDInput8Proc<Function>("DllUnregisterServer");
    return function ? function() : E_FAIL;
}

extern "C" __declspec(dllexport) void* WINAPI GetdfDIJoystick()
{
    using Function = void* (WINAPI*)();
    const Function function = RealDInput8Proc<Function>("GetdfDIJoystick");
    return function ? function() : nullptr;
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);

        LogInit(module);
        Log("DS3ConnectionInfo loaded");

        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&DllMain), &pinned))
        {
            Log("Failed to pin the module (%lu)", GetLastError());
        }

        HANDLE thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (thread)
            CloseHandle(thread);
        else
            Log("Failed to create the init thread (%lu)", GetLastError());
    }

    (void)reserved;
    return TRUE;
}
