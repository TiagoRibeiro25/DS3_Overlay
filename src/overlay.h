#pragma once

#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>
#include <dxgi.h>

#include <atomic>
#include <string>

class Overlay
{
public:
    enum class Position
    {
        TopLeft,
        TopRight,
        BottomLeft,
        BottomRight,
    };

    static Overlay& Instance();

    void OnPresent(IDXGISwapChain* swapChain);
    void Toggle();
    void CyclePosition();
    bool IsVisible() const;

private:
    Overlay() = default;

    bool Initialize(IDXGISwapChain* swapChain);
    bool CreateTextFormats(float scale);
    void ReleaseTextFormats();
    bool CreateDeviceResources(IDXGISwapChain* swapChain);
    void ReleaseDeviceResources();
    void Draw();

    void DrawSimpleText(const wchar_t* text, IDWriteTextFormat* format,
                        const D2D1_RECT_F& rect, ID2D1Brush* brush);
    void DrawTrimmedText(const std::wstring& text, IDWriteTextFormat* format,
                         const D2D1_RECT_F& rect, ID2D1Brush* brush);

    Position CurrentPosition() const;

    std::atomic<bool> visible_{true};
    std::atomic<int> position_{static_cast<int>(Position::TopRight)};

    ID2D1Factory* d2dFactory_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;
    ID2D1RenderTarget* renderTarget_ = nullptr;

    ID2D1SolidColorBrush* panelBrush_ = nullptr;
    ID2D1SolidColorBrush* borderBrush_ = nullptr;
    ID2D1SolidColorBrush* textBrush_ = nullptr;
    ID2D1SolidColorBrush* mutedBrush_ = nullptr;
    ID2D1SolidColorBrush* accentBrush_ = nullptr;
    ID2D1SolidColorBrush* relayBrush_ = nullptr;

    IDWriteTextFormat* statusFormat_ = nullptr;
    IDWriteTextFormat* rowFormat_ = nullptr;
    IDWriteTextFormat* rowMetaFormat_ = nullptr;
    IDWriteTextFormat* footerFormat_ = nullptr;

    UINT width_ = 0;
    UINT height_ = 0;
    float fontScale_ = 0.0f;
};
