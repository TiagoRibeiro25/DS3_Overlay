#include "hooks.h"

#include "log.h"
#include "overlay.h"
#include "steam_session.h"

#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cwchar>
#include <thread>

namespace
{
using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT,
                                    const DXGI_PRESENT_PARAMETERS*);

std::atomic<PresentFn> g_originalPresent{nullptr};
std::atomic<Present1Fn> g_originalPresent1{nullptr};
HWND g_gameWindow = nullptr;
HWND g_failedWindow = nullptr;
WNDPROC g_originalWndProc = nullptr;
bool g_hookInstalled = false;

LRESULT CALLBACK GameWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (wParam == VK_F9 || wParam == VK_F10)
    {
        if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN)
        {
            if ((lParam & 0x40000000) == 0)
            {
                if (wParam == VK_F10)
                    Overlay::Instance().Toggle();
                else
                    Overlay::Instance().CyclePosition();
            }
            return 0;
        }

        if (message == WM_KEYUP || message == WM_SYSKEYUP)
            return 0;
    }

    WNDPROC original = g_originalWndProc;
    if (message == WM_DESTROY && window == g_gameWindow)
    {
        g_gameWindow = nullptr;
        g_failedWindow = nullptr;
        g_originalWndProc = nullptr;
    }

    if (original)
        return CallWindowProcW(original, window, message, wParam, lParam);

    return DefWindowProcW(window, message, wParam, lParam);
}

void EnsureWindowSubclass(HWND window)
{
    if (!window || window == g_gameWindow || window == g_failedWindow)
        return;

    if (!IsWindow(window))
        return;

    if (g_gameWindow && g_originalWndProc && IsWindow(g_gameWindow))
    {
        SetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(g_originalWndProc));
    }

    g_gameWindow = nullptr;
    g_originalWndProc = nullptr;

    SetLastError(0);
    const WNDPROC previous = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(window, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(&GameWndProc)));
    if (!previous && GetLastError() != 0)
    {
        Log("Failed to subclass the game window (%lu)", GetLastError());
        g_failedWindow = window;
        return;
    }

    g_gameWindow = window;
    g_failedWindow = nullptr;
    g_originalWndProc = previous;
    Log("Game window subclassed");
}

struct FindWindowState
{
    DWORD processId = 0;
    HWND bestWindow = nullptr;
    LONG64 bestArea = 0;
};

BOOL CALLBACK EnumGameWindowsProc(HWND window, LPARAM parameter)
{
    auto* state = reinterpret_cast<FindWindowState*>(parameter);

    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId != state->processId)
        return TRUE;

    if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER) != nullptr)
        return TRUE;

    wchar_t className[64] = {};
    if (GetClassNameW(window, className, 64) > 0 &&
        wcscmp(className, L"DS3ConnectionInfoDummyWindow") == 0)
    {
        return TRUE;
    }

    RECT client = {};
    if (!GetClientRect(window, &client))
        return TRUE;

    const LONG64 width = static_cast<LONG64>(client.right) - client.left;
    const LONG64 height = static_cast<LONG64>(client.bottom) - client.top;
    const LONG64 area = width * height;
    if (area <= 0 || area <= state->bestArea)
        return TRUE;

    state->bestWindow = window;
    state->bestArea = area;
    return TRUE;
}

HWND FindGameWindow()
{
    FindWindowState state;
    state.processId = GetCurrentProcessId();
    EnumWindows(&EnumGameWindowsProc, reinterpret_cast<LPARAM>(&state));
    return state.bestWindow;
}

void RenderOverlay(IDXGISwapChain* swapChain)
{
    if (!swapChain)
        return;

    if (g_gameWindow && !IsWindow(g_gameWindow))
    {
        g_gameWindow = nullptr;
        g_originalWndProc = nullptr;
        g_failedWindow = nullptr;
    }

    const bool visible = Overlay::Instance().IsVisible();
    DXGI_SWAP_CHAIN_DESC description = {};
    bool hasDescription = false;
    if (visible || !g_gameWindow)
        hasDescription = SUCCEEDED(swapChain->GetDesc(&description));

    HWND window = nullptr;
    if (hasDescription && description.OutputWindow &&
        IsWindow(description.OutputWindow))
    {
        window = description.OutputWindow;
    }

    if (!window)
        window = g_gameWindow ? g_gameWindow : FindGameWindow();

    if (window)
        EnsureWindowSubclass(window);

    if (visible)
        Overlay::Instance().OnPresent(
            swapChain, hasDescription ? &description : nullptr);
}

HRESULT WINAPI HookedPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
{
    RenderOverlay(swapChain);

    const PresentFn original = g_originalPresent.load(std::memory_order_acquire);
    if (original)
        return original(swapChain, syncInterval, flags);

    return E_FAIL;
}

HRESULT WINAPI HookedPresent1(IDXGISwapChain1* swapChain, UINT syncInterval,
                              UINT flags, const DXGI_PRESENT_PARAMETERS* parameters)
{
    RenderOverlay(swapChain);

    const Present1Fn original = g_originalPresent1.load(std::memory_order_acquire);
    if (original)
        return original(swapChain, syncInterval, flags, parameters);

    return E_FAIL;
}

template <typename Function>
bool PatchVtableSlot(void** slot, Function detour, std::atomic<Function>& original)
{
    DWORD oldProtection = 0;
    if (!VirtualProtect(slot, sizeof(void*),
                        PAGE_EXECUTE_READWRITE, &oldProtection))
        return false;

    original.store(reinterpret_cast<Function>(*slot), std::memory_order_release);
    *slot = reinterpret_cast<void*>(detour);

    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

bool InstallPresentHook()
{
    if (g_hookInstalled)
        return true;

    const wchar_t* className = L"DS3ConnectionInfoDummyWindow";

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = className;
    RegisterClassExW(&windowClass);

    HWND window = CreateWindowExW(
        0, className, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
        nullptr, nullptr, windowClass.hInstance, nullptr);
    if (!window)
    {
        Log("Failed to create the dummy overlay window (%lu)", GetLastError());
        return false;
    }

    DXGI_SWAP_CHAIN_DESC swapChainDescription = {};
    swapChainDescription.BufferCount = 1;
    swapChainDescription.BufferDesc.Width = 64;
    swapChainDescription.BufferDesc.Height = 64;
    swapChainDescription.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainDescription.BufferDesc.RefreshRate.Numerator = 60;
    swapChainDescription.BufferDesc.RefreshRate.Denominator = 1;
    swapChainDescription.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDescription.OutputWindow = window;
    swapChainDescription.SampleDesc.Count = 1;
    swapChainDescription.Windowed = TRUE;
    swapChainDescription.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapChain = nullptr;

    auto createDevice = [&](D3D_DRIVER_TYPE driverType) -> HRESULT {
        return D3D11CreateDeviceAndSwapChain(
            nullptr, driverType, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
            &swapChainDescription, &swapChain, &device, nullptr, &context);
    };

    HRESULT result = createDevice(D3D_DRIVER_TYPE_HARDWARE);
    if (FAILED(result))
        result = createDevice(D3D_DRIVER_TYPE_WARP);

    if (FAILED(result) || !swapChain)
    {
        Log("Failed to create a dummy D3D11 device (0x%08lX)",
            static_cast<unsigned long>(result));
        if (context)
            context->Release();
        if (device)
            device->Release();
        DestroyWindow(window);
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(swapChain);
    if (!PatchVtableSlot(&vtable[8], &HookedPresent, g_originalPresent))
    {
        Log("Failed to patch the Present hook (%lu)", GetLastError());
        swapChain->Release();
        context->Release();
        device->Release();
        DestroyWindow(window);
        return false;
    }

    IDXGISwapChain1* swapChain1 = nullptr;
    if (SUCCEEDED(swapChain->QueryInterface(
            IID_IDXGISwapChain1, reinterpret_cast<void**>(&swapChain1))) &&
        swapChain1)
    {
        void** vtable1 = *reinterpret_cast<void***>(swapChain1);
        if (!PatchVtableSlot(&vtable1[22], &HookedPresent1, g_originalPresent1))
            Log("Failed to patch the Present1 hook (%lu)", GetLastError());
        swapChain1->Release();
    }

    swapChain->Release();
    context->Release();
    device->Release();
    DestroyWindow(window);

    g_hookInstalled = true;
    Log("D3D11 Present hook installed");
    return true;
}
}

void StartHooks()
{
    StartSteamMonitor();

    std::thread([] {
        bool loggedWaiting = false;
        bool loggedFailure = false;

        for (;;)
        {
            if (!GetModuleHandleW(L"d3d11.dll"))
            {
                if (!loggedWaiting)
                {
                    Log("Waiting for d3d11.dll");
                    loggedWaiting = true;
                }
                Sleep(200);
                continue;
            }

            if (InstallPresentHook())
                return;

            if (!loggedFailure)
            {
                Log("D3D11 hook installation failed; retrying");
                loggedFailure = true;
            }
            Sleep(500);
        }
    }).detach();
}
