#include "overlay.h"

#include "log.h"

#include <d2d1helper.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace
{
constexpr float kMargin = 14.0f;
constexpr float kPadding = 10.0f;
constexpr float kRowHeight = 34.0f;
constexpr float kRowLineHeight = 17.0f;
constexpr float kGap = 6.0f;
constexpr float kStatusFontSize = 13.0f;
constexpr float kRowFontSize = 12.0f;
constexpr float kRowMetaFontSize = 11.0f;
constexpr float kFooterFontSize = 10.0f;
constexpr float kPanelWidth = 320.0f;
constexpr float kMetaWidth = 155.0f;
constexpr float kPingWidth = 52.0f;
constexpr float kMetaGap = 6.0f;
constexpr float kLineHeight = 1.35f;
constexpr float kCornerRadius = 7.0f;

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

std::wstring FormatPing(int pingMs)
{
    if (pingMs < 0)
        return L"--";
    return std::to_wstring(pingMs) + L" ms";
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

void Overlay::OnPresent(IDXGISwapChain* swapChain,
                        const DXGI_SWAP_CHAIN_DESC* providedDescription)
{
    if (!IsVisible() || !swapChain)
        return;

    DXGI_SWAP_CHAIN_DESC localDescription = {};
    const DXGI_SWAP_CHAIN_DESC* description = providedDescription;
    if (!description)
    {
        if (FAILED(swapChain->GetDesc(&localDescription)))
            return;
        description = &localDescription;
    }

    if (!renderTarget_ && !Initialize(swapChain))
        return;

    if (description->BufferDesc.Width != width_ ||
        description->BufferDesc.Height != height_)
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

    if (!create(kStatusFontSize * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, &statusFormat_) ||
        !create(kRowFontSize * scale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_LEADING, &rowFormat_) ||
        !create(kRowMetaFontSize * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, &rowSubFormat_) ||
        !create(kRowMetaFontSize * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_TRAILING, &rowMetaFormat_) ||
        !create(kFooterFontSize * scale, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, &footerFormat_))
    {
        Log("Failed to create DirectWrite text formats");
        ReleaseTextFormats();
        return false;
    }

    if (FAILED(dwriteFactory_->CreateEllipsisTrimmingSign(rowFormat_, &rowEllipsis_)) ||
        FAILED(dwriteFactory_->CreateEllipsisTrimmingSign(rowSubFormat_, &rowSubEllipsis_)) ||
        FAILED(dwriteFactory_->CreateEllipsisTrimmingSign(rowMetaFormat_, &rowMetaEllipsis_)) ||
        !rowEllipsis_ || !rowSubEllipsis_ || !rowMetaEllipsis_)
    {
        Log("Failed to create ellipsis trimming signs");
        ReleaseTextFormats();
        return false;
    }

    fontScale_ = scale;
    return true;
}

void Overlay::ReleaseTextFormats()
{
    ReleaseLayouts();
    SafeRelease(rowEllipsis_);
    SafeRelease(rowSubEllipsis_);
    SafeRelease(rowMetaEllipsis_);
    SafeRelease(statusFormat_);
    SafeRelease(rowFormat_);
    SafeRelease(rowSubFormat_);
    SafeRelease(rowMetaFormat_);
    SafeRelease(footerFormat_);
    fontScale_ = 0.0f;
}

bool Overlay::CreateBrushes(ID2D1RenderTarget* target, PanelBrushes& brushes)
{
    if (!target)
        return false;

    target->CreateSolidColorBrush(Color(0.035f, 0.040f, 0.050f, 0.86f), &brushes.panel);
    target->CreateSolidColorBrush(Color(1.0f, 1.0f, 1.0f, 0.14f), &brushes.border);
    target->CreateSolidColorBrush(Color(0.95f, 0.95f, 0.96f, 1.0f), &brushes.text);
    target->CreateSolidColorBrush(Color(0.62f, 0.64f, 0.68f, 1.0f), &brushes.muted);
    target->CreateSolidColorBrush(Color(0.48f, 0.86f, 0.58f, 1.0f), &brushes.accent);
    target->CreateSolidColorBrush(Color(1.0f, 0.70f, 0.30f, 1.0f), &brushes.relay);

    if (!brushes.panel || !brushes.border || !brushes.text ||
        !brushes.muted || !brushes.accent || !brushes.relay)
    {
        ReleaseBrushes(brushes);
        return false;
    }

    return true;
}

void Overlay::ReleaseBrushes(PanelBrushes& brushes)
{
    SafeRelease(brushes.panel);
    SafeRelease(brushes.border);
    SafeRelease(brushes.text);
    SafeRelease(brushes.muted);
    SafeRelease(brushes.accent);
    SafeRelease(brushes.relay);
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

    if (!CreateBrushes(renderTarget_, brushes_))
    {
        Log("Failed to create overlay brushes");
        ReleaseDeviceResources();
        return false;
    }

    panelCacheUnavailable_ = false;
    return true;
}

void Overlay::ReleaseDeviceResources()
{
    ReleasePanelCache();
    ReleaseBrushes(brushes_);
    SafeRelease(renderTarget_);
    width_ = 0;
    height_ = 0;
}

void Overlay::ReleasePanelCache()
{
    ReleaseBrushes(panelBrushes_);
    SafeRelease(panelBitmap_);
    SafeRelease(panelRenderTarget_);
    panelSnapshot_.reset();
    panelScale_ = 0.0f;
    panelWidth_ = 0.0f;
    panelHeight_ = 0.0f;
}

bool Overlay::CreateLayout(const std::wstring& text, IDWriteTextFormat* format,
                           float width, float height,
                           IDWriteInlineObject* ellipsis,
                           IDWriteTextLayout** layout)
{
    if (layout)
        *layout = nullptr;
    if (!layout || !format || !dwriteFactory_)
        return false;

    IDWriteTextLayout* created = nullptr;
    const HRESULT result = dwriteFactory_->CreateTextLayout(
        text.c_str(), static_cast<UINT32>(text.size()), format,
        width, height, &created);
    if (FAILED(result) || !created)
        return false;

    if (ellipsis)
    {
        DWRITE_TRIMMING trimming = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        created->SetTrimming(&trimming, ellipsis);
    }

    *layout = created;
    return true;
}

void Overlay::ReleaseLayouts()
{
    SafeRelease(statusLayout_);
    SafeRelease(footerLayout_);
    for (RowLayout& row : rowLayouts_)
    {
        SafeRelease(row.name);
        SafeRelease(row.character);
        SafeRelease(row.ping);
        SafeRelease(row.meta);
    }
    rowLayouts_.clear();
    layoutSnapshot_.reset();
    layoutScale_ = 0.0f;
}

bool Overlay::EnsureLayouts(const SessionSnapshotPtr& snapshot, float scale)
{
    if (!snapshot || !dwriteFactory_ || !statusFormat_ || !rowFormat_ ||
        !rowSubFormat_ || !rowMetaFormat_ || !footerFormat_)
    {
        return false;
    }

    if (layoutSnapshot_.get() == snapshot.get() &&
        statusLayout_ && footerLayout_ &&
        rowLayouts_.size() == snapshot->players.size() &&
        std::fabs(layoutScale_ - scale) <= 0.001f)
    {
        return true;
    }

    ReleaseLayouts();

    const float padding = kPadding * scale;
    const float lineHeight = kRowLineHeight * scale;
    const float statusLine = kStatusFontSize * scale * kLineHeight;
    const float footerLine = kFooterFontSize * scale * kLineHeight;
    const float contentWidth = kPanelWidth * scale - 2.0f * padding;
    const float metaWidth = kMetaWidth * scale;
    const float pingWidth = kPingWidth * scale;
    const float nameWidth = contentWidth - pingWidth - kMetaGap * scale;
    const float characterWidth = contentWidth - metaWidth - kMetaGap * scale;

    std::wstring status;
    if (!snapshot->steamReady)
        status = L"Waiting for Steam...";
    else if (snapshot->players.empty())
        status = L"No players in session";
    else
        status = L"Players in session: " +
                 std::to_wstring(
                     static_cast<unsigned long long>(snapshot->players.size()));

    if (!CreateLayout(status, statusFormat_, contentWidth, statusLine,
                      nullptr, &statusLayout_) ||
        !CreateLayout(L"F9 move   F10 toggle", footerFormat_,
                      contentWidth, footerLine, nullptr, &footerLayout_))
    {
        ReleaseLayouts();
        return false;
    }

    rowLayouts_.reserve(snapshot->players.size());
    for (const PlayerInfo& player : snapshot->players)
    {
        RowLayout row;
        row.relay = player.relay;
        row.pingMs = player.pingMs;

        if (!CreateLayout(player.name, rowFormat_, nameWidth, lineHeight,
                          rowEllipsis_, &row.name))
        {
            ReleaseLayouts();
            return false;
        }

        if (!CreateLayout(FormatPing(player.pingMs), rowMetaFormat_, pingWidth,
                          lineHeight, nullptr, &row.ping))
        {
            SafeRelease(row.name);
            ReleaseLayouts();
            return false;
        }

        if (!player.characterName.empty() &&
            !CreateLayout(player.characterName, rowSubFormat_, characterWidth,
                          lineHeight, rowSubEllipsis_, &row.character))
        {
            SafeRelease(row.name);
            SafeRelease(row.ping);
            ReleaseLayouts();
            return false;
        }

        std::wstring meta = std::to_wstring(
            static_cast<unsigned long long>(player.steamId));
        if (player.relay)
            meta += L" [relay]";

        if (!CreateLayout(meta, rowMetaFormat_, metaWidth, lineHeight,
                          rowMetaEllipsis_, &row.meta))
        {
            SafeRelease(row.name);
            SafeRelease(row.character);
            SafeRelease(row.ping);
            ReleaseLayouts();
            return false;
        }

        rowLayouts_.push_back(row);
    }

    layoutSnapshot_ = snapshot;
    layoutScale_ = scale;
    return true;
}

bool Overlay::EnsurePanelCache(const SessionSnapshotPtr& snapshot, float scale,
                               float panelWidth, float panelHeight)
{
    if (!renderTarget_ || !snapshot || panelWidth <= 0.0f || panelHeight <= 0.0f)
        return false;

    if (panelBitmap_ && panelRenderTarget_ &&
        panelSnapshot_.get() == snapshot.get() &&
        std::fabs(panelScale_ - scale) <= 0.001f &&
        std::fabs(panelWidth_ - panelWidth) <= 0.5f &&
        std::fabs(panelHeight_ - panelHeight) <= 0.5f)
    {
        return true;
    }

    if (panelCacheUnavailable_)
        return false;

    ReleasePanelCache();

    auto disableCache = [this](const char* message, HRESULT result) {
        if (!loggedPanelCacheFailure_)
        {
            Log("%s: 0x%08lX", message, static_cast<unsigned long>(result));
            loggedPanelCacheFailure_ = true;
        }
        panelCacheUnavailable_ = true;
        ReleasePanelCache();
        return false;
    };

    D2D1_PIXEL_FORMAT format = renderTarget_->GetPixelFormat();
    format.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    const D2D1_SIZE_F desiredSize = D2D1::SizeF(panelWidth, panelHeight);
    HRESULT result = renderTarget_->CreateCompatibleRenderTarget(
        &desiredSize, nullptr, &format,
        D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
        &panelRenderTarget_);
    if (FAILED(result) || !panelRenderTarget_)
        return disableCache("CreateCompatibleRenderTarget failed", result);

    panelRenderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    panelRenderTarget_->SetDpi(96.0f, 96.0f);

    if (!CreateBrushes(panelRenderTarget_, panelBrushes_))
        return disableCache("Failed to create cached overlay brushes", E_FAIL);

    panelRenderTarget_->BeginDraw();
    panelRenderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
    panelRenderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawPanelContent(panelRenderTarget_, panelBrushes_, *snapshot, scale,
                     0.0f, 0.0f, panelWidth, panelHeight);

    result = panelRenderTarget_->EndDraw();
    if (result == D2DERR_RECREATE_TARGET)
    {
        ReleasePanelCache();
        return false;
    }
    if (FAILED(result))
        return disableCache("Cached overlay EndDraw failed", result);

    result = panelRenderTarget_->GetBitmap(&panelBitmap_);
    if (FAILED(result) || !panelBitmap_)
        return disableCache("GetBitmap for cached overlay failed", result);

    panelSnapshot_ = snapshot;
    panelScale_ = scale;
    panelWidth_ = panelWidth;
    panelHeight_ = panelHeight;
    return true;
}

void Overlay::DrawPanelContent(ID2D1RenderTarget* target,
                               const PanelBrushes& brushes,
                               const SessionSnapshot& snapshot, float scale,
                               float left, float top,
                               float panelWidth, float panelHeight)
{
    if (!target)
        return;

    const float padding = kPadding * scale;
    const float rowHeight = kRowHeight * scale;
    const float lineHeight = kRowLineHeight * scale;
    const float gap = kGap * scale;
    const float statusLine = kStatusFontSize * scale * kLineHeight;
    const float footerLine = kFooterFontSize * scale * kLineHeight;
    const float right = left + panelWidth;
    const float bottom = top + panelHeight;

    const D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(
        D2D1::RectF(left, top, right, bottom),
        kCornerRadius * scale, kCornerRadius * scale);
    target->FillRoundedRectangle(panel, brushes.panel);
    target->DrawRoundedRectangle(panel, brushes.border, 1.0f * scale);

    float y = top + padding;

    ID2D1Brush* statusBrush = brushes.text;
    if (!snapshot.steamReady)
        statusBrush = brushes.relay;
    else if (snapshot.players.empty())
        statusBrush = brushes.muted;
    else
        statusBrush = brushes.accent;

    if (statusLayout_)
    {
        target->DrawTextLayout(
            D2D1::Point2F(left + padding, y), statusLayout_, statusBrush,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    y += statusLine;

    if (!snapshot.players.empty())
    {
        y += gap;

        const float metaWidth = kMetaWidth * scale;
        const float metaLeft = right - padding - metaWidth;
        const float pingWidth = kPingWidth * scale;
        const float pingLeft = right - padding - pingWidth;
        const float nameLeft = left + padding;

        for (size_t i = 0; i < rowLayouts_.size(); ++i)
        {
            const RowLayout& row = rowLayouts_[i];
            const float secondLineY = y + lineHeight;

            if (row.name)
            {
                target->DrawTextLayout(
                    D2D1::Point2F(nameLeft, y), row.name, brushes.text,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            if (row.ping)
            {
                ID2D1Brush* pingBrush = brushes.muted;
                if (row.pingMs >= 0)
                {
                    if (row.pingMs <= 60)
                        pingBrush = brushes.accent;
                    else if (row.pingMs <= 140)
                        pingBrush = brushes.text;
                    else
                        pingBrush = brushes.relay;
                }

                target->DrawTextLayout(
                    D2D1::Point2F(pingLeft, y), row.ping, pingBrush,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            if (row.character)
            {
                target->DrawTextLayout(
                    D2D1::Point2F(nameLeft, secondLineY), row.character,
                    brushes.muted, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            if (row.meta)
            {
                target->DrawTextLayout(
                    D2D1::Point2F(metaLeft, secondLineY), row.meta,
                    row.relay ? brushes.relay : brushes.muted,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            y += rowHeight;
        }
    }

    const float footerY = bottom - padding - footerLine;
    target->DrawLine(
        D2D1::Point2F(left + padding, footerY - 4.0f * scale),
        D2D1::Point2F(right - padding, footerY - 4.0f * scale),
        brushes.border, 1.0f * scale);

    if (footerLayout_)
    {
        target->DrawTextLayout(
            D2D1::Point2F(left + padding, footerY), footerLayout_, brushes.muted,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

void Overlay::Draw()
{
    PollSessionSnapshot(snapshot_, snapshotVersion_);
    const SessionSnapshotPtr& snapshot = snapshot_;
    if (!snapshot)
        return;

    const float scale = std::clamp(static_cast<float>(height_) / 1080.0f, 0.8f, 1.5f);

    if (!statusFormat_ || std::fabs(fontScale_ - scale) > 0.001f)
    {
        if (!CreateTextFormats(scale))
            return;
    }

    if (!EnsureLayouts(snapshot, scale))
        return;

    const float margin = kMargin * scale;
    const float padding = kPadding * scale;
    const float rowHeight = kRowHeight * scale;
    const float gap = kGap * scale;
    const float statusSize = kStatusFontSize * scale;
    const float footerSize = kFooterFontSize * scale;
    const float statusLine = statusSize * kLineHeight;
    const float footerLine = footerSize * kLineHeight;
    const float panelWidth = kPanelWidth * scale;
    const float rowsHeight = rowHeight * static_cast<float>(snapshot->players.size());
    const float panelHeight = padding * 2.0f + statusLine +
                              (snapshot->players.empty() ? 0.0f : gap + rowsHeight) +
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

    const bool panelCached =
        EnsurePanelCache(snapshot, scale, panelWidth, panelHeight);

    renderTarget_->BeginDraw();

    if (panelCached)
    {
        renderTarget_->DrawBitmap(
            panelBitmap_,
            D2D1::RectF(left, top, left + panelWidth, top + panelHeight),
            1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    else
    {
        DrawPanelContent(renderTarget_, brushes_, *snapshot, scale,
                         left, top, panelWidth, panelHeight);
    }

    const HRESULT result = renderTarget_->EndDraw();
    if (result == D2DERR_RECREATE_TARGET)
        ReleaseDeviceResources();
    else if (FAILED(result))
        Log("Overlay EndDraw failed: 0x%08lX", static_cast<unsigned long>(result));
}
