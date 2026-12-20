#pragma once

#include "steam_session.h"

#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>
#include <dxgi.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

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

    void OnPresent(IDXGISwapChain* swapChain,
                   const DXGI_SWAP_CHAIN_DESC* description = nullptr);
    void Toggle();
    void CyclePosition();
    bool IsVisible() const;

private:
    struct PanelBrushes
    {
        ID2D1SolidColorBrush* panel = nullptr;
        ID2D1SolidColorBrush* border = nullptr;
        ID2D1SolidColorBrush* text = nullptr;
        ID2D1SolidColorBrush* muted = nullptr;
        ID2D1SolidColorBrush* accent = nullptr;
        ID2D1SolidColorBrush* relay = nullptr;
    };

    struct RowLayout
    {
        IDWriteTextLayout* name = nullptr;
        IDWriteTextLayout* character = nullptr;
        IDWriteTextLayout* ping = nullptr;
        IDWriteTextLayout* meta = nullptr;
        bool relay = false;
        int pingMs = -1;
    };

    Overlay() = default;

    bool Initialize(IDXGISwapChain* swapChain);
    bool CreateTextFormats(float scale);
    void ReleaseTextFormats();
    bool CreateDeviceResources(IDXGISwapChain* swapChain);
    void ReleaseDeviceResources();
    void Draw();

    bool EnsureLayouts(const SessionSnapshotPtr& snapshot, float scale);
    void ReleaseLayouts();
    bool CreateLayout(const std::wstring& text, IDWriteTextFormat* format,
                      float width, float height, IDWriteInlineObject* ellipsis,
                      IDWriteTextLayout** layout);

    bool CreateBrushes(ID2D1RenderTarget* target, PanelBrushes& brushes);
    void ReleaseBrushes(PanelBrushes& brushes);

    bool EnsurePanelCache(const SessionSnapshotPtr& snapshot, float scale,
                          float panelWidth, float panelHeight);
    void ReleasePanelCache();
    void DrawPanelContent(ID2D1RenderTarget* target, const PanelBrushes& brushes,
                          const SessionSnapshot& snapshot, float scale,
                          float left, float top, float panelWidth, float panelHeight);

    Position CurrentPosition() const;

    std::atomic<bool> visible_{true};
    std::atomic<int> position_{static_cast<int>(Position::TopRight)};

    ID2D1Factory* d2dFactory_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;
    ID2D1RenderTarget* renderTarget_ = nullptr;

    PanelBrushes brushes_;
    PanelBrushes panelBrushes_;

    ID2D1BitmapRenderTarget* panelRenderTarget_ = nullptr;
    ID2D1Bitmap* panelBitmap_ = nullptr;
    SessionSnapshotPtr panelSnapshot_;
    float panelScale_ = 0.0f;
    float panelWidth_ = 0.0f;
    float panelHeight_ = 0.0f;
    bool panelCacheUnavailable_ = false;
    bool loggedPanelCacheFailure_ = false;

    IDWriteTextFormat* statusFormat_ = nullptr;
    IDWriteTextFormat* rowFormat_ = nullptr;
    IDWriteTextFormat* rowSubFormat_ = nullptr;
    IDWriteTextFormat* rowMetaFormat_ = nullptr;
    IDWriteTextFormat* footerFormat_ = nullptr;

    IDWriteInlineObject* rowEllipsis_ = nullptr;
    IDWriteInlineObject* rowSubEllipsis_ = nullptr;
    IDWriteInlineObject* rowMetaEllipsis_ = nullptr;

    IDWriteTextLayout* statusLayout_ = nullptr;
    IDWriteTextLayout* footerLayout_ = nullptr;
    std::vector<RowLayout> rowLayouts_;
    SessionSnapshotPtr layoutSnapshot_;
    SessionSnapshotPtr snapshot_;
    uint64_t snapshotVersion_ = 0;
    float layoutScale_ = 0.0f;

    UINT width_ = 0;
    UINT height_ = 0;
    float fontScale_ = 0.0f;
};
