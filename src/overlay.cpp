#include "overlay.h"

#include "log.h"
#include "steam_session.h"

#include <d3d11.h>
#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <cwchar>

namespace
{
template <typename T>
void SafeRelease(T*& pointer)
{
    if (pointer)
    {
        pointer->Release();
        pointer = nullptr;
    }
}

D2D1_COLOR_F Color(float r, float g, float b, float a)
{
    return D2D1::ColorF(r, g, b, a);
}
}

Overlay& Overlay::Instance()
{
    static Overlay overlay;
    return overlay;
}

void Overlay::Toggle()
{
    visible_.store(!visible_.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void Overlay::CyclePosition()
{
    int next = position_.load(std::memory_order_relaxed) + 1;
    if (next > static_cast<int>(Position::BottomRight))
        next = static_cast<int>(Position::TopLeft);
    position_.store(next, std::memory_order_relaxed);
}

bool Overlay::IsVisible() const
{
    return visible_.load(std::memory_order_relaxed);
}

Overlay::Position Overlay::CurrentPosition() const
{
    return static_cast<Position>(position_.load(std::memory_order_relaxed));
}

void Overlay::OnPresent(IDXGISwapChain* swapChain)
{
    if (!IsVisible() || !swapChain)
        return;

    if (!renderTarget_ && !Initialize(swapChain))
        return;

    DXGI_SWAP_CHAIN_DESC description = {};
    if (FAILED(swapChain->GetDesc(&description)))
        return;

    if (description.BufferDesc.Width != width_ || description.BufferDesc.Height != height_)
    {
        ReleaseDeviceResources();
        if (!CreateDeviceResources(swapChain))
            return;
    }

    Draw();
}

bool Overlay::Initialize(IDXGISwapChain* swapChain)
{
    if (!d2dFactory_)
    {
        const HRESULT result = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory_);
        if (FAILED(result))
        {
            Log("D2D1CreateFactory failed: 0x%08lX", static_cast<unsigned long>(result));
            return false;
        }
    }

    if (!dwriteFactory_)
    {
        const HRESULT result = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(&dwriteFactory_));
        if (FAILED(result))
        {
            Log("DWriteCreateFactory failed: 0x%08lX", static_cast<unsigned long>(result));
            return false;
        }
    }

    return CreateDeviceResources(swapChain);
}

bool Overlay::CreateTextFormats(float scale)
{
    ReleaseTextFormats();

    auto create = [this](float size, DWRITE_FONT_WEIGHT weight,
                         DWRITE_TEXT_ALIGNMENT alignment,
                         IDWriteTextFormat** format) -> bool {
        const HRESULT result = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", format);
        if (FAILED(result) || !*format)
            return false;

        (*format)->SetTextAlignment(alignment);
        (*format)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        (*format)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    if (!create(13.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, &statusFormat_) ||
        !create(12.0f * scale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_LEADING, &rowFormat_) ||
        !create(11.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_TRAILING, &rowMetaFormat_) ||
        !create(10.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, &footerFormat_))
    {
        Log("Failed to create DirectWrite text formats");
        ReleaseTextFormats();
        return false;
    }

    fontScale_ = scale;
    return true;
}

void Overlay::ReleaseTextFormats()
{
    SafeRelease(statusFormat_);
    SafeRelease(rowFormat_);
    SafeRelease(rowMetaFormat_);
    SafeRelease(footerFormat_);
    fontScale_ = 0.0f;
}

bool Overlay::CreateDeviceResources(IDXGISwapChain* swapChain)
{
    ID3D11Texture2D* backBuffer = nullptr;
    HRESULT result = swapChain->GetBuffer(
        0, IID_ID3D11Texture2D, reinterpret_cast<void**>(&backBuffer));
    if (FAILED(result) || !backBuffer)
    {
        Log("GetBuffer failed: 0x%08lX", static_cast<unsigned long>(result));
        return false;
    }

    IDXGISurface* surface = nullptr;
    result = backBuffer->QueryInterface(
        IID_IDXGISurface, reinterpret_cast<void**>(&surface));
    backBuffer->Release();
    if (FAILED(result) || !surface)
    {
        Log("IDXGISurface query failed: 0x%08lX", static_cast<unsigned long>(result));
        return false;
    }

    DXGI_SURFACE_DESC surfaceDescription = {};
    surface->GetDesc(&surfaceDescription);

    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_IGNORE));

    result = d2dFactory_->CreateDxgiSurfaceRenderTarget(
        surface, &properties, &renderTarget_);
    surface->Release();

    if (FAILED(result) || !renderTarget_)
    {
        Log("CreateDxgiSurfaceRenderTarget failed: 0x%08lX",
            static_cast<unsigned long>(result));
        return false;
    }

    renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    renderTarget_->SetDpi(96.0f, 96.0f);

    width_ = surfaceDescription.Width;
    height_ = surfaceDescription.Height;

    renderTarget_->CreateSolidColorBrush(Color(0.035f, 0.040f, 0.050f, 0.86f), &panelBrush_);
    renderTarget_->CreateSolidColorBrush(Color(1.0f, 1.0f, 1.0f, 0.14f), &borderBrush_);
    renderTarget_->CreateSolidColorBrush(Color(0.95f, 0.95f, 0.96f, 1.0f), &textBrush_);
    renderTarget_->CreateSolidColorBrush(Color(0.62f, 0.64f, 0.68f, 1.0f), &mutedBrush_);
    renderTarget_->CreateSolidColorBrush(Color(0.48f, 0.86f, 0.58f, 1.0f), &accentBrush_);
    renderTarget_->CreateSolidColorBrush(Color(1.0f, 0.70f, 0.30f, 1.0f), &relayBrush_);

    if (!panelBrush_ || !borderBrush_ || !textBrush_ ||
        !mutedBrush_ || !accentBrush_ || !relayBrush_)
    {
        Log("Failed to create overlay brushes");
        ReleaseDeviceResources();
        return false;
    }

    return true;
}

void Overlay::ReleaseDeviceResources()
{
    SafeRelease(panelBrush_);
    SafeRelease(borderBrush_);
    SafeRelease(textBrush_);
    SafeRelease(mutedBrush_);
    SafeRelease(accentBrush_);
    SafeRelease(relayBrush_);
    SafeRelease(renderTarget_);
    width_ = 0;
    height_ = 0;
}

void Overlay::Draw()
{
    const SessionSnapshot snapshot = GetSessionSnapshot();

    const float scale = std::clamp(static_cast<float>(height_) / 1080.0f, 0.8f, 1.5f);
    const float margin = 14.0f * scale;
    const float padding = 10.0f * scale;
    const float rowHeight = 18.0f * scale;
    const float gap = 6.0f * scale;
    const float statusSize = 13.0f * scale;
    const float footerSize = 10.0f * scale;

    if (!statusFormat_ || std::fabs(fontScale_ - scale) > 0.001f)
    {
        if (!CreateTextFormats(scale))
            return;
    }

    const float statusLine = statusSize * 1.35f;
    const float footerLine = footerSize * 1.35f;
    const float panelWidth = 320.0f * scale;
    const float rowsHeight = rowHeight * static_cast<float>(snapshot.players.size());
    const float panelHeight = padding * 2.0f + statusLine +
                              (snapshot.players.empty() ? 0.0f : gap + rowsHeight) +
                              gap + footerLine;

    const Position position = CurrentPosition();
    const bool alignRight =
        position == Position::TopRight || position == Position::BottomRight;
    const bool alignBottom =
        position == Position::BottomLeft || position == Position::BottomRight;

    const float maxLeft =
        std::max(margin, static_cast<float>(width_) - panelWidth - margin);
    const float maxTop =
        std::max(margin, static_cast<float>(height_) - panelHeight - margin);

    const float left = std::clamp(
        alignRight ? static_cast<float>(width_) - panelWidth - margin : margin,
        margin, maxLeft);
    const float top = std::clamp(
        alignBottom ? static_cast<float>(height_) - panelHeight - margin : margin,
        margin, maxTop);
    const float right = left + panelWidth;
    const float bottom = top + panelHeight;

    renderTarget_->BeginDraw();
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());

    const D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(
        D2D1::RectF(left, top, right, bottom), 7.0f * scale, 7.0f * scale);
    renderTarget_->FillRoundedRectangle(panel, panelBrush_);
    renderTarget_->DrawRoundedRectangle(panel, borderBrush_, 1.0f * scale);

    float y = top + padding;

    std::wstring status;
    ID2D1Brush* statusBrush = textBrush_;
    if (!snapshot.steamReady)
    {
        status = L"Waiting for Steam...";
        statusBrush = relayBrush_;
    }
    else if (snapshot.players.empty())
    {
        status = L"No players in session";
        statusBrush = mutedBrush_;
    }
    else
    {
        status = L"Players in session: " +
                 std::to_wstring(
                     static_cast<unsigned long long>(snapshot.players.size()));
        statusBrush = accentBrush_;
    }

    DrawSimpleText(status.c_str(), statusFormat_,
                   D2D1::RectF(left + padding, y, right - padding, y + statusLine),
                   statusBrush);
    y += statusLine;

    if (!snapshot.players.empty())
    {
        y += gap;

        const float metaWidth = 155.0f * scale;
        const float metaLeft = right - padding - metaWidth;
        const float nameRight = metaLeft - 6.0f * scale;

        for (const PlayerInfo& player : snapshot.players)
        {
            DrawTrimmedText(player.name, rowFormat_,
                            D2D1::RectF(left + padding, y, nameRight, y + rowHeight),
                            textBrush_);

            std::wstring meta = std::to_wstring(
                static_cast<unsigned long long>(player.steamId));
            if (player.relay)
                meta += L" [relay]";

            DrawTrimmedText(meta, rowMetaFormat_,
                            D2D1::RectF(metaLeft, y, right - padding, y + rowHeight),
                            player.relay ? relayBrush_ : mutedBrush_);

            y += rowHeight;
        }
    }

    const float footerY = bottom - padding - footerLine;
    renderTarget_->DrawLine(
        D2D1::Point2F(left + padding, footerY - 4.0f * scale),
        D2D1::Point2F(right - padding, footerY - 4.0f * scale),
        borderBrush_, 1.0f * scale);

    DrawSimpleText(L"F9 move   F10 toggle", footerFormat_,
                   D2D1::RectF(left + padding, footerY, right - padding, bottom - padding),
                   mutedBrush_);

    const HRESULT result = renderTarget_->EndDraw();
    if (result == D2DERR_RECREATE_TARGET)
        ReleaseDeviceResources();
    else if (FAILED(result))
        Log("Overlay EndDraw failed: 0x%08lX", static_cast<unsigned long>(result));
}

void Overlay::DrawSimpleText(const wchar_t* text, IDWriteTextFormat* format,
                             const D2D1_RECT_F& rect, ID2D1Brush* brush)
{
    if (!text || !format || !brush || !renderTarget_)
        return;

    renderTarget_->DrawTextW(
        text, static_cast<UINT32>(wcslen(text)), format, rect, brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Overlay::DrawTrimmedText(const std::wstring& text, IDWriteTextFormat* format,
                              const D2D1_RECT_F& rect, ID2D1Brush* brush)
{
    if (text.empty() || !format || !brush || !dwriteFactory_ || !renderTarget_)
        return;

    IDWriteTextLayout* layout = nullptr;
    HRESULT result = dwriteFactory_->CreateTextLayout(
        text.c_str(), static_cast<UINT32>(text.size()), format,
        rect.right - rect.left, rect.bottom - rect.top, &layout);
    if (FAILED(result) || !layout)
        return;

    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    DWRITE_TRIMMING trimming = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    IDWriteInlineObject* ellipsis = nullptr;
    if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(format, &ellipsis)))
    {
        layout->SetTrimming(&trimming, ellipsis);
        ellipsis->Release();
    }

    renderTarget_->DrawTextLayout(
        D2D1::Point2F(rect.left, rect.top), layout, brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP);
    layout->Release();
}
