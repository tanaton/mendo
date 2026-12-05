#include "renderer.h"
#include "math_raster.h"
#include "d2d_util.h"
#include "i18n.h"
#include "profiler.h"
#include "resource.h"
#include "ui_constants.h"
#include "utility.h"
#include "wic_util.h"
#include "win32_util.h"
#include <d2d1_1.h>
#include <wincodec.h>
#include <algorithm>
#include <utility>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

// 本文ズームは Markdown 本文だけを対象にするので、窓枠側の寸法は固定値で持つ (DIP)。図とコードブロックのボタン
// (OVERLAY_BTN_SIZE) とジェスチャーのパネルもズームしないので、中の文字も固定にする。
constexpr float TITLEBAR_TEXT_FONT_SIZE = 13.0f;
// タイトルバーと検索バーのアイコン。
constexpr float UI_ICON_FONT_SIZE = 14.0f;
constexpr float OVERLAY_BUTTON_ICON_FONT_SIZE = 16.0f;
constexpr float GESTURE_OVERLAY_FONT_SIZE = 32.0f;
constexpr float SEARCH_COUNT_FONT_SIZE = SEARCH_INPUT_FONT_SIZE * 0.9f;
constexpr float GESTURE_TRAIL_STROKE_WIDTH = 4.0f;

} // namespace

bool Renderer::Init(HWND hwnd, const Theme& theme)
{
    theme_ = &theme;
    math_masks_ = std::make_unique<MathMaskCache>();

    if (!CreateFactories(hwnd)) {
        return false;
    }

    RecreateAllTextFormats();
    DecodeAppIcon();

    cmd_generator_.Init(theme, fmt_.md, text_layouts_);

    return true;
}

void Renderer::PrepareChrome(const TitleBarRenderState& titlebar, const SidePaneState& sp)
{
    // 隠れているペインの書式は描画で参照しないので作らない。
    for (const PaneTarget target : { PaneTarget::File, PaneTarget::Toc }) {
        if (const auto& pane = sp.Get(target); pane.show) {
            EnsurePaneListFormats(target, pane.zoom);
        }
    }
    frame_cmds_.clear();
    chrome::EmitTitleBar({ frame_cmds_, text_layouts_ }, fmt_.ui_icon.Get(), fmt_.titlebar_text.Get(), app_icon_bitmap_.Get(), theme_->dark, titlebar);
    const auto& file_fmt = pane_list_fmt_[std::to_underlying(PaneTarget::File)];
    const auto& toc_fmt = pane_list_fmt_[std::to_underlying(PaneTarget::Toc)];
    const chrome::SidePaneFormats fmts{
        .header = fmt_.pane_header.Get(),
        .header_icon = fmt_.pane_icon.Get(),
        .file_item = file_fmt.item.Get(),
        .toc_item = toc_fmt.item.Get(),
        .file_icon = file_fmt.icon.Get(),
        .item_fonts = pane_item_fonts_,
    };
    chrome::EmitSidePanes({ frame_cmds_, text_layouts_ }, fmts, *theme_, sp);
}

Renderer::FrameResult Renderer::Render(const RenderParams& p)
{
    MENDO_PROFILE("Render");

    if (device_.IsLost()) {
        return CreateDevice() ? FrameResult::DeviceRecreated : FrameResult::RetryLater;
    }
    if (!device_.IsReady()) {
        return FrameResult::Done;
    }

    text_layouts_.BeginFrame();
    PrepareChrome(p.titlebar, p.side_panes);
    if (!p.loading_angle) {
        cmd_generator_.GenerateMdPane(frame_cmds_, p.md, DpiScaleFrom(dpi_));
    }
    GenOverlays(p);
    MENDO_PLOT("draw.command_count", static_cast<int64_t>(frame_cmds_.size()));

    // メッセージループが取っていなければ (モーダルループや UpdateWindow からの描画) ここで待つ。
    AcquireFrame();
    rt()->BeginDraw();
    rt()->Clear(theme_->Color(BrushId::Background));
    ExecuteDrawCommands(frame_cmds_, rt(), brushes_, p.inline_drawings, math_masks_.get(), scrolling_diagrams_ ? &diagram_bitmaps_ : nullptr);

    const HRESULT hr = rt()->EndDraw();
    math_masks_->EndFrame(MathMaskCache::kBudgetBytes);
    diagram_bitmaps_.EndFrame();
    // 検索のハイライトの多い画面で膨らんだ容量を、使わなくなったら返す (検索のように使わないセッションもある機能の分は
    // 小さくても返す)。2 文字に 1 回当たる検索の画面は矩形が数千個になり、その容量が残っていた。
    // 普段の画面 (数百個) では縮めない。
    constexpr size_t kRetainedCommands = 4096;
    if (frame_cmds_.capacity() > kRetainedCommands && frame_cmds_.size() < frame_cmds_.capacity() / 4) {
        frame_cmds_.shrink_to_fit();
    }
    if (device_.OnEndDraw(hr)) {
        Present();
    }
    // 作り直しは次のフレームの冒頭に任せる。
    return device_.IsLost() ? FrameResult::RedrawNow : FrameResult::Done;
}

void Renderer::GenOverlays(const RenderParams& p)
{
    gesture_trail_.Reset();
    const PaneRect& md_pane_rect = p.md.md_pane_rect;
    const bool dark = theme_->dark;
    if (p.loading_angle) {
        overlay::EmitLoadingSpinner(frame_cmds_, *p.loading_angle, md_pane_rect);
    }
    else {
        if (p.can_go_back || p.can_go_forward) {
            overlay::EmitNavButtons({ frame_cmds_, text_layouts_ }, fmt_.nav_button.Get(), md_pane_rect, dark, p.can_go_back, p.can_go_forward, p.nav_hovered);
        }
        if (p.gesture.trail) {
            GenGestureTrail(*p.gesture.trail);
        }
    }
    // 読み込み中もジェスチャーとトーストは出す。
    overlay::EmitGestureOverlay({ frame_cmds_, text_layouts_ }, fmt_.gesture_overlay.Get(), md_pane_rect, dark, p.gesture.direction);
    overlay::EmitToast({ frame_cmds_, text_layouts_ }, fmt_.toast_text.Get(), md_pane_rect, dark, p.toast_message);
    if (p.loading_angle) {
        return;
    }
    if (p.search_bar.visible) {
        const auto sbl = ComputeSearchBarLayout(md_pane_rect, !p.search_bar.query.empty());
        const auto input = MeasureSearchInput(text_layouts_, fmt_.search_input.Get(), p.search_bar, sbl.text_width(), search_scroll_x_);
        search_scroll_x_ = input.scroll_x;
        overlay::EmitSearchBar({ frame_cmds_, text_layouts_ }, fmt_.ui_icon.Get(), fmt_.search_count.Get(), sbl, p.search_bar, input);
    }
    const auto bar = MdPaneScrollbar(p.md.cache, md_pane_rect, theme_->margin_bottom);
    if (const auto thumb = VScrollThumb(md_pane_rect, bar.info, p.md.scroll_y, bar.may_grow)) {
        frame_cmds_.push_back(*thumb);
    }
    overlay::EmitLinkStatus({ frame_cmds_, text_layouts_ }, fmt_.link_status.Get(), LinkStatusBand(md_pane_rect, p.search_bar.visible), p.link_status_dock,
                            p.link_status);
}

void Renderer::GenGestureTrail(const std::vector<DipPoint>& points)
{
    if (points.size() < 2) {
        return;
    }
    auto* const factory = GetD2DFactory();
    // パスジオメトリで一筆描きすることで、結合部のアルファ蓄積（節）を防ぐ
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&gesture_trail_)) || FAILED(gesture_trail_->Open(&sink))) {
        gesture_trail_.Reset();
        return;
    }
    sink->BeginFigure(D2D1::Point2F(points[0].x, points[0].y), D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = 1; i < points.size(); i++) {
        sink->AddLine(D2D1::Point2F(points[i].x, points[i].y));
    }
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) {
        gesture_trail_.Reset();
        return;
    }

    if (!gesture_stroke_style_) {
        // 滑らかなジェスチャー軌跡のための丸型キャップと結合（初回のみ生成）
        const D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(ssp, nullptr, 0, &gesture_stroke_style_);
    }
    frame_cmds_.push_back(DrawGeometryCmd{
        .geometry = gesture_trail_.Get(),
        .stroke_style = gesture_stroke_style_.Get(),
        .stroke_width = GESTURE_TRAIL_STROKE_WIDTH,
        .brush_id = BrushId::GestureTrail,
        .opacity = 0.5f,
    });
}

void Renderer::DecodeAppIcon()
{
    const HMODULE hModule = GetModuleHandleW(nullptr);
    const HICON hIcon = static_cast<HICON>(LoadImageW(hModule, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    if (!hIcon) {
        MENDO_TRACE("DecodeAppIcon: LoadImageW(IDI_APP_ICON) failed");
        return;
    }
    const auto icon_guard = ScopeGuard([hIcon] { DestroyIcon(hIcon); });

    auto* wic = wic_factory_.Get();
    if (!wic) {
        return;
    }

    ComPtr<IWICBitmap> wic_bitmap;
    HRESULT hr = wic->CreateBitmapFromHICON(hIcon, &wic_bitmap);
    if (FAILED(hr)) {
        LogHrFailure("DecodeAppIcon: CreateBitmapFromHICON", hr);
        return;
    }

    auto converter = wic_util::ConvertBitmapSource(wic, wic_bitmap.Get());
    if (!converter) {
        MENDO_TRACE("DecodeAppIcon: ConvertBitmapSource failed");
        return;
    }

    // 変換をここで確定させ、デバイス作成後の処理を D2D ビットマップへの転送だけにする。
    hr = wic->CreateBitmapFromSource(converter.Get(), WICBitmapCacheOnLoad, &app_icon_wic_);
    if (FAILED(hr)) {
        LogHrFailure("DecodeAppIcon: CreateBitmapFromSource", hr);
    }
}

void Renderer::LoadAppIconBitmap()
{
    app_icon_bitmap_.Reset();
    if (!app_icon_wic_) {
        return;
    }
    const HRESULT hr = rt()->CreateBitmapFromWicBitmap(app_icon_wic_.Get(), nullptr, &app_icon_bitmap_);
    if (FAILED(hr)) {
        LogHrFailure("LoadAppIconBitmap: CreateBitmapFromWicBitmap", hr);
    }
}

void Renderer::OnThemeColorsChanged()
{
    auto* const target = rt();
    if (!target) {
        return;
    }

    for (size_t i = 0; i < brushes_.size(); ++i) {
        CreateSolidColorBrushOrFallback(target, theme_->colors[i], brushes_[i]);
    }
}

void Renderer::EnsurePaneListFormats(PaneTarget target, float zoom)
{
    auto& f = pane_list_fmt_[std::to_underlying(target)];
    if (f.zoom == zoom) {
        return;
    }
    auto* const dw = dwrite_factory_.Get();
    const float size = theme_->pane_font_size * zoom;
    // 本文のズーム (CreateTextFormats) と同じく、見えている項目の分が上限まで残らないよう古い書式のレイアウトを捨てる。
    text_layouts_.Forget(f.item.Get());
    f.item = CreateTextFormat(dw, { .family = theme_->font_family.c_str(), .size = size, .locale = theme_->text_locale, .para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER, .no_wrap = true });
    // アイコンはファイル一覧だけ。
    if (target == PaneTarget::File) {
        text_layouts_.Forget(f.icon.Get());
        f.icon = CreateTextFormat(dw, { .family = theme_->icon_font.c_str(), .size = size, .text_align = DWRITE_TEXT_ALIGNMENT_CENTER, .para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER, .no_wrap = true });
    }
    f.zoom = zoom;
}

void Renderer::RecreateAllTextFormats()
{
    CreateTextFormats();
    std::ranges::fill(pane_list_fmt_, PaneListFormats{});

    // 古い書式のレイアウトは二度と引かれないので、まとめて捨てる。
    text_layouts_.SetFactory(dwrite_factory_.Get());
}

void Renderer::CreateTextFormats(bool zoomed_only)
{
    constexpr DWRITE_FONT_WEIGHT W = DWRITE_FONT_WEIGHT_NORMAL;
    constexpr DWRITE_FONT_WEIGHT SEMI = DWRITE_FONT_WEIGHT_SEMI_BOLD;
    constexpr DWRITE_TEXT_ALIGNMENT TA_LEAD = DWRITE_TEXT_ALIGNMENT_LEADING;
    constexpr DWRITE_TEXT_ALIGNMENT TA_CTR = DWRITE_TEXT_ALIGNMENT_CENTER;
    constexpr DWRITE_TEXT_ALIGNMENT TA_TAIL = DWRITE_TEXT_ALIGNMENT_TRAILING;
    constexpr DWRITE_PARAGRAPH_ALIGNMENT PA_TOP = DWRITE_PARAGRAPH_ALIGNMENT_NEAR;
    constexpr DWRITE_PARAGRAPH_ALIGNMENT PA_CTR = DWRITE_PARAGRAPH_ALIGNMENT_CENTER;

    const wchar_t* const body_font = theme_->font_family.c_str();
    const wchar_t* const icon_font = theme_->icon_font.c_str();

    // i18n::TextLocale の文書から来る文字は Doc、UI の決まった文言は Ui のロケールで組む。アイコンは En。
    enum class Loc : uint8_t {
        Doc,
        Ui,
        En,
    };
    struct FormatSpec {
        // ComPtr の & は中身を解放するので、参照で持つ。
        ComPtr<IDWriteTextFormat>& target;
        Loc loc;
        // locale は loc から決める。
        TextFormatSpec spec;
        // 大きさがズームに従う。
        bool zoomed = false;
    };

    // clang-format off
    const FormatSpec specs[] = {
        { fmt_.md.checkbox,          Loc::Doc,  { body_font, W,                       theme_->font_size_body,        nullptr, TA_LEAD, PA_TOP, false, BODY_LINE_HEIGHT_FACTOR }, true },
        { fmt_.md.overlay_btn_icon,  Loc::En,   { icon_font, W,                       OVERLAY_BUTTON_ICON_FONT_SIZE, nullptr, TA_CTR,  PA_CTR, true  } },
        { fmt_.md.list_number,       Loc::Doc,  { body_font, W,                       theme_->font_size_body,        nullptr, TA_TAIL, PA_TOP, true,  BODY_LINE_HEIGHT_FACTOR }, true },
        { fmt_.md.placeholder_text,  Loc::Ui,   { body_font, W,                       theme_->font_size_body,        nullptr, TA_CTR,  PA_CTR, false, 0.0f, true }, true },
        { fmt_.titlebar_text,        Loc::Doc,  { body_font, W,                       TITLEBAR_TEXT_FONT_SIZE,       nullptr, TA_CTR,  PA_CTR, true, 0.0f, true } },
        { fmt_.ui_icon,              Loc::En,   { icon_font, W,                       UI_ICON_FONT_SIZE,             nullptr, TA_CTR,  PA_CTR, true  } },
        { fmt_.pane_icon,            Loc::En,   { icon_font, W,                       theme_->pane_font_size,        nullptr, TA_CTR,  PA_CTR, true  } },
        { fmt_.pane_header,          Loc::Ui,   { body_font, SEMI,                    theme_->pane_font_size,        nullptr, TA_LEAD, PA_CTR, true  } },
        { fmt_.nav_button,           Loc::Doc,  { body_font, W,                       theme_->pane_font_size,        nullptr, TA_CTR,  PA_CTR, true  } },
        { fmt_.gesture_overlay,      Loc::Ui,   { body_font, DWRITE_FONT_WEIGHT_BOLD, GESTURE_OVERLAY_FONT_SIZE,     nullptr, TA_CTR,  PA_CTR, false } },
        { fmt_.toast_text,           Loc::Ui,   { body_font, SEMI,                    theme_->pane_font_size * 1.1f, nullptr, TA_CTR,  PA_CTR, true  } },
        { fmt_.search_input,         Loc::Doc,  { body_font, W,                       SEARCH_INPUT_FONT_SIZE,        nullptr, TA_LEAD, PA_CTR, true  } },
        { fmt_.search_count,         Loc::Doc,  { body_font, W,                       SEARCH_COUNT_FONT_SIZE,        nullptr, TA_CTR,  PA_CTR, true  } },
        // 長いパスはファイル名を残して手前を省く。
        { fmt_.link_status,          Loc::Doc,  { body_font, W,                       theme_->pane_font_size,        nullptr, TA_LEAD, PA_CTR, true, 0.0f, true, L'\\' } },
    };
    // clang-format on

    const auto locale_of = [this](Loc loc) noexcept {
        switch (loc) {
        case Loc::Doc:
            return theme_->text_locale;
        case Loc::Ui:
            return i18n::S().lang_locale;
        case Loc::En:
            break;
        }
        return L"en-us";
    };
    auto* const dw = dwrite_factory_.Get();
    for (const auto& s : specs) {
        if (zoomed_only && !s.zoomed) {
            continue;
        }
        auto spec = s.spec;
        spec.locale = locale_of(s.loc);
        // ズームのたびに見えているリスト番号などの分が残り続けないよう、古い書式のレイアウトを捨てる。
        text_layouts_.Forget(s.target.Get());
        s.target = CreateTextFormat(dw, spec);
    }
}
