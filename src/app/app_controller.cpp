#include "app_controller.h"
#include "document_utils.h"
#include "i18n.h"
#include "startup_plan.h"
#include "string_convert.h"
#include "titlebar.h"
#include "tooltip.h"
#include "ui_constants.h"
#include <optional>
#include <string_view>
#include <utility>
#include <windows.h>

namespace app_controller {

namespace {

// サイドペイン (rect) で dip_y にある項目の番号。無ければ -1。
int SidePaneItemAt(const AppState& state, PaneTarget pane, const PaneRect& rect, float dip_y)
{
    const float item_h = SidePaneItemHeight(state, pane);
    const float local_y = SidePaneLocalY(dip_y, PaneContentTop(rect, state.theme->pane_header_height), state.view.panes.SidePaneScroll(pane));
    return HitTestUniformList(local_y, item_h, SidePaneItemCount(state, pane));
}

// 入力欄が編集に使うキー: キャレット移動・削除・空白・Insert (Shift+Insert の貼り付け) と、Ctrl を付けた貼り付け・切り取り・元に戻す・やり直し。
// コピー (Ctrl+C・Ctrl+Insert) は本体の割り当てに回し、HandleSearchEditKeyDown が欄の選択で振り分ける。
// 単行 EDIT の ↑↓ は ←→ と同じ動きしかしないので、本体のスクロールに回す。
constexpr bool IsSearchEditOwnKey(const KeyDownEvent& event) noexcept
{
    if (event.alt) {
        return false;
    }
    switch (event.key) {
    case VK_LEFT:
    case VK_RIGHT:
    case VK_HOME:
    case VK_END:
    case VK_BACK:
    case VK_DELETE:
    case VK_SPACE:
        return true;
    case VK_INSERT:
        return !event.ctrl;
    case 'V':
    case 'X':
    case 'Z':
    case 'Y':
        return event.ctrl;
    }
    return false;
}

bool IsCopyCommand(const std::optional<AppBinding>& binding) noexcept
{
    const auto* command = binding ? std::get_if<AppCommand>(&*binding) : nullptr;
    return command && (*command == AppCommand::Copy || *command == AppCommand::CopyFormatted);
}

} // namespace

std::optional<AppBinding> TitleBarClickBinding(TitleBarHitZone zone)
{
    switch (zone) {
    case TitleBarHitZone::OpenFile:
        return AppCommand::OpenFile;
    case TitleBarHitZone::Help:
        return ShowHelpAction{};
    case TitleBarHitZone::Search:
        return OpenSearchBarAction{};
    case TitleBarHitZone::ThemeToggle:
        return AppCommand::ToggleDarkMode;
    case TitleBarHitZone::FileToggle:
        return TogglePaneAction{ PaneTarget::File };
    case TitleBarHitZone::TocToggle:
        return TogglePaneAction{ PaneTarget::Toc };
    default:
        return std::nullopt;
    }
}

std::optional<AppBinding> HandleKeyDown(const KeyDownEvent& event)
{
    // AltGr は Ctrl+Alt として届く。ドイツ語配列の AltGr+0 (}) などを検索欄で打つとズームが動くので、
    // Ctrl+Alt にはショートカットを割り当てない。
    if (event.ctrl && event.alt) {
        return std::nullopt;
    }
    if (event.alt) {
        switch (event.key) {
        case VK_LEFT:
            return NavigateHistoryAction{ .forward = false };
        case VK_RIGHT:
            return NavigateHistoryAction{ .forward = true };
        }
        return std::nullopt;
    }

    if (event.ctrl) {
        switch (event.key) {
        case 'C':
            return event.shift ? AppCommand::CopyFormatted : AppCommand::Copy;
        case VK_INSERT:
            // Windows の標準のコピーのキー。EDIT は Ctrl+Shift+Insert で何もしないので、検索欄の選択の有無で結果が変わらないよう合わせる。
            if (!event.shift) {
                return AppCommand::Copy;
            }
            break;
        case 'A':
            return SelectAllAction{};
        case 'O':
            return AppCommand::OpenFile;
        case 'N':
            // 押し続けるとリピートの数だけプロセスが立ち上がる。
            if (event.repeat) {
                return std::nullopt;
            }
            return AppCommand::NewWindow;
        case 'F':
            return OpenSearchBarAction{};
        case 'G':
            return SearchStepAction{ .forward = !event.shift };
        case '1':
            return TogglePaneAction{ PaneTarget::File };
        case '2':
            return TogglePaneAction{ PaneTarget::Toc };
        case VK_OEM_PLUS:
        case VK_ADD:
            return ZoomAction{ ZoomDirection::In };
        case VK_OEM_MINUS:
        case VK_SUBTRACT:
            return ZoomAction{ ZoomDirection::Out };
        case '0':
        case VK_NUMPAD0:
            return ZoomAction{ ZoomDirection::Reset };
        case VK_HOME:
            return KeyScrollAction{ ScrollType::Home };
        case VK_END:
            return KeyScrollAction{ ScrollType::End };
        }
        return std::nullopt;
    }

    switch (event.key) {
    case VK_UP:
        return KeyScrollAction{ ScrollType::LineUp };
    case VK_DOWN:
        return KeyScrollAction{ ScrollType::LineDown };
    case VK_PRIOR:
        return KeyScrollAction{ ScrollType::PageUp };
    case VK_NEXT:
        return KeyScrollAction{ ScrollType::PageDown };
    case VK_SPACE:
        return KeyScrollAction{ event.shift ? ScrollType::PageUp : ScrollType::PageDown };
    case VK_HOME:
        return KeyScrollAction{ ScrollType::Home };
    case VK_END:
        return KeyScrollAction{ ScrollType::End };
    case VK_F1:
        return ShowHelpAction{};
    case VK_F3:
        return SearchStepAction{ .forward = !event.shift };
    case VK_F5:
        return AppCommand::Reload;
    case VK_ESCAPE:
        return ClearSelectionAction{};
    }

    return std::nullopt;
}

std::optional<AppBinding> HandleSearchEditKeyDown(const KeyDownEvent& event, bool search_has_selection)
{
    if (!event.ctrl && !event.alt && event.key == VK_RETURN) {
        return SearchStepAction{ .forward = !event.shift };
    }
    if (event.ctrl && !event.alt && event.key == 'A') {
        return AppCommand::SearchSelectAll;
    }
    if (IsSearchEditOwnKey(event)) {
        return std::nullopt;
    }
    // Esc と Ctrl+F は、本体の割り当てでも検索欄が開いていれば閉じる。
    auto binding = HandleKeyDown(event);
    // フォーカスは欄のままなので、コピーは欄に選択があれば欄に任せる。本文のクリックでフォーカスを移す形は、打った文字が欄に
    // 入らなくなるので採らなかった。欄に選択が無いとき、後で EDIT に届く WM_CHAR (0x03) は何もしない。
    if (search_has_selection && IsCopyCommand(binding)) {
        return std::nullopt;
    }
    return binding;
}

std::vector<std::wstring_view> NewWindowArgs(const AppState& state, std::wstring_view path, std::wstring_view anchor)
{
    if (path.empty()) {
        const auto& doc = state.document.doc;
        path = doc.HasBackingFile() ? doc.GetFilePath() : state.file_explorer.GetDirectory();
    }
    return BuildStartupArgs(path, anchor);
}

namespace {

PaneHeaderButton HitSidePaneHeaderButton(float dip_x, float dip_y, const PaneRect& rect, float header_h, bool is_file_pane, bool reveal_enabled)
{
    PaneHeaderButton hit = PaneHeaderButton::None;
    ForEachPaneHeaderButton(rect.width, header_h, is_file_pane, reveal_enabled, [&](const D2D1_RECT_F& local, PaneHeaderButton button, bool enabled) {
        if (enabled && PointInRect(dip_x - rect.x, dip_y - rect.y, local)) {
            hit = button;
        }
    });
    return hit;
}

bool IsOverPaneScrollbar(float dip_x, const PaneRect& rect, const PaneScrollInfo& scroll_info, bool may_grow = false) noexcept
{
    return ShowsVScrollbar(scroll_info, may_grow) && InVScrollbarHitX(dip_x, rect.x + rect.width);
}

std::wstring_view OverlayButtonTooltipText(OverlayButton kind) noexcept
{
    switch (kind) {
    case OverlayButton::DiagramCopy:
        return i18n::S().tooltip_copy_diagram;
    case OverlayButton::DiagramSave:
        return i18n::S().tooltip_save_image;
    case OverlayButton::DiagramView:
        return i18n::S().tooltip_view_diagram;
    case OverlayButton::CodeCopy:
    case OverlayButton::None:
        return i18n::S().copy_formatted;
    }
    std::unreachable();
}

std::wstring_view TitleBarTooltipText(TitleBarHitZone zone, bool is_maximized) noexcept
{
    const auto& ls = i18n::S();
    switch (zone) {
    case TitleBarHitZone::None:
    case TitleBarHitZone::Caption:
    case TitleBarHitZone::Icon:
        return {};
    case TitleBarHitZone::OpenFile:
        return ls.tooltip_open_file;
    case TitleBarHitZone::Help:
        return ls.tooltip_help;
    case TitleBarHitZone::Settings:
        return ls.settings_title;
    case TitleBarHitZone::ThemeToggle:
        return ls.tooltip_theme_toggle;
    case TitleBarHitZone::Search:
        return ls.tooltip_search;
    case TitleBarHitZone::FileToggle:
        return ls.tooltip_file_pane;
    case TitleBarHitZone::TocToggle:
        return ls.tooltip_toc_pane;
    case TitleBarHitZone::Minimize:
        return ls.tooltip_minimize;
    case TitleBarHitZone::Maximize:
        return is_maximized ? ls.tooltip_restore : ls.tooltip_maximize;
    case TitleBarHitZone::Close:
        return ls.tooltip_close;
    }
    std::unreachable();
}

std::wstring_view SearchBarTooltipText(SearchBarHitZone zone) noexcept
{
    const auto& ls = i18n::S();
    switch (zone) {
    case SearchBarHitZone::Up:
        return ls.tooltip_search_prev;
    case SearchBarHitZone::Down:
        return ls.tooltip_search_next;
    case SearchBarHitZone::CaseSensitive:
        return ls.tooltip_search_case;
    case SearchBarHitZone::Highlight:
        return ls.tooltip_search_highlight;
    case SearchBarHitZone::Close:
        return ls.tooltip_search_close;
    case SearchBarHitZone::None:
    case SearchBarHitZone::Input:
        return {};
    }
    std::unreachable();
}

std::wstring_view NavButtonTooltipText(NavDirection hit) noexcept
{
    switch (hit) {
    case NavDirection::None:
        return {};
    case NavDirection::Back:
        return i18n::S().tooltip_nav_back;
    case NavDirection::Forward:
        return i18n::S().tooltip_nav_forward;
    }
    std::unreachable();
}

std::wstring_view PaneHeaderButtonTooltipText(PaneHeaderButton hit) noexcept
{
    switch (hit) {
    case PaneHeaderButton::None:
        return {};
    case PaneHeaderButton::Close:
        return i18n::S().tooltip_close;
    case PaneHeaderButton::Refresh:
        return i18n::S().tooltip_pane_refresh;
    case PaneHeaderButton::Reveal:
        return i18n::S().tooltip_pane_reveal;
    }
    std::unreachable();
}

// 上位 32bit に親 (node index・一覧の世代)、下位に子 (リンク index・項目 index) を詰める。
constexpr uint64_t PackTooltipKey(uint32_t outer, uint32_t inner) noexcept
{
    return (uint64_t{ outer } << 32) | inner;
}

// リンクの付いた画像はリンク先を出す。リンクは下端の行き先の表示 (HoverLink) と別に、書いたままの URL をここにも出す
// (両方出すのは issue #433 で決めた)。
TooltipHover BuildMdContentTooltip(const AppState& state, int hit_node, std::optional<LinkHit> link, std::optional<ImageHit> image)
{
    if (hit_node < 0) {
        return {};
    }
    const auto& current = state.interaction.tooltip;
    const auto node_index = static_cast<uint32_t>(hit_node);
    if (link) {
        const uint64_t key = PackTooltipKey(node_index, link->index);
        return MakeTooltip(current, TooltipTarget::Zone::MdLink, key, [&](std::wstring& text) {
            text = ToDisplayUrl(string_convert::Utf8ToWide(link->url));
        });
    }
    if (!image) {
        return {};
    }
    return MakeTooltip(current, TooltipTarget::Zone::MdImage, PackTooltipKey(node_index, image->start), [&](std::wstring& text) {
        if (!image->alt.empty()) {
            text = string_convert::Utf8ToWide(image->alt);
            text += L"\n";
        }
        text += ToDisplayUrl(string_convert::Utf8ToWide(image->src));
    });
}

TooltipHover BuildSidePaneTooltip(const AppState& state, PaneTarget target, PaneHeaderButton hit, int idx)
{
    const bool is_file = target == PaneTarget::File;
    const auto& current = state.interaction.tooltip;
    if (hit != PaneHeaderButton::None) {
        const auto zone = is_file ? TooltipTarget::Zone::FilePaneButton : TooltipTarget::Zone::TocPaneButton;
        return MakeTooltip(current, zone, std::to_underlying(hit), PaneHeaderButtonTooltipText(hit));
    }
    if (idx < 0) {
        return {};
    }
    const auto item = static_cast<uint32_t>(idx);
    if (is_file) {
        const auto& entries = state.file_explorer.GetEntries();
        // 一覧は列挙し直すと並びが変わるため世代を含める。
        const uint64_t key = PackTooltipKey(state.file_explorer.GetGeneration(), item);
        return MakeTooltip(current, TooltipTarget::Zone::FilePaneItem, key, [&](std::wstring& text) {
            text = entries[item].full_path;
        });
    }
    const auto& toc_entries = state.document.doc.GetToc();
    return MakeTooltip(current, TooltipTarget::Zone::TocPaneItem, item, [&](std::wstring& text) {
        std::string heading_text;
        text = string_convert::Utf8ToWide(TocHeadingText(state.document.doc.GetNodes()[toc_entries[item].node_index], heading_text));
    });
}

void HoverSidePane(const AppState& state, PaneTarget target, const PaneLayout& layout, float dip_x, float dip_y, PointerHoverResult& result)
{
    const auto hit = ResolveSidePaneHit(state, target, layout, dip_x, dip_y);
    const auto k = std::to_underlying(target);
    result.hover.side_button[k] = hit.button;
    result.hover.side_index[k] = hit.item;
    result.hover.tooltip = BuildSidePaneTooltip(state, target, hit.button, hit.item);
    result.cursor = hit.button != PaneHeaderButton::None ? PointerCursor::Hand : PointerCursor::Arrow;
}

void HoverLink(const AppState& state, const PaneLayout& layout, int node, const LinkHit& link, DipPoint pointer, PointerHoverAction& hover)
{
    auto& h = hover.link;
    h.node = node;
    h.index = link.index;
    if (const auto& current = state.view.hover.link; h.SameLink(current)) {
        h.destination = current.destination;
    }
    else {
        h.destination = std::make_shared<const LinkDestination>(DescribeLinkDestination(link.url, state.document.doc.GetFilePath()));
    }
    h.dock = LinkStatusDockAt(LinkStatusBand(AboveSearchBar(layout.md_rect, state.search.search_state.IsVisible())), pointer);
}

void HoverMdPane(const AppState& state, const PaneLayout& layout, float dip_x, float dip_y, PointerHoverResult& result)
{
    auto& hover = result.hover;
    const auto& current_tooltip = state.interaction.tooltip;
    const auto hit_ctx = MakeMdPaneHitContext(state, layout, { dip_x, dip_y });
    const auto target = ResolveMdPaneHit(state, hit_ctx, layout, dip_x, dip_y);
    switch (target.kind) {
    case MdPaneHit::Kind::SearchBar:
        hover.search_bar = target.search_bar;
        hover.tooltip = MakeTooltip(current_tooltip, TooltipTarget::Zone::SearchBarButton, std::to_underlying(hover.search_bar), SearchBarTooltipText(hover.search_bar));
        result.cursor = hover.search_bar == SearchBarHitZone::Input ? PointerCursor::IBeam : PointerCursor::Arrow;
        return;
    case MdPaneHit::Kind::NavButton:
        hover.nav = target.nav;
        hover.tooltip = MakeTooltip(current_tooltip, TooltipTarget::Zone::NavButton, std::to_underlying(hover.nav), NavButtonTooltipText(hover.nav));
        result.cursor = PointerCursor::Hand;
        return;
    case MdPaneHit::Kind::Scrollbar:
    case MdPaneHit::Kind::None:
        result.cursor = PointerCursor::Arrow;
        return;
    case MdPaneHit::Kind::OverlayButton:
    case MdPaneHit::Kind::Content:
        break;
    }

    const int node_index = hit_test::HitNode(hit_ctx);
    if (hit_test::DiagramImageHitTest(hit_ctx, node_index)) {
        hover.diagram = node_index;
    }
    // 横スクロールできるブロック (Table / CodeBlock) だけバーを出す。
    if (state.view.HDragNode() < 0 && ResolveBlockHScrollGeometry(state, node_index, layout.md_rect.width).can_scroll()) {
        hover.h_block = node_index;
    }

    hover.overlay_button = target.overlay_button;
    if (hover.overlay_button.Any()) {
        const auto kind = hover.overlay_button.kind;
        // 小さな図ではボタンが画像の外へはみ出す。ボタンの上でも図のボタンを出したままにする。
        if (IsDiagramButton(kind)) {
            hover.diagram = hover.overlay_button.node;
        }
        hover.tooltip = MakeTooltip(current_tooltip, TooltipTarget::Zone::OverlayButton, std::to_underlying(kind), OverlayButtonTooltipText(kind));
        result.cursor = PointerCursor::Hand;
        return;
    }

    // 文字位置はリンクと画像の判定にしか使わないので、それらを含むノードの上でだけ求める。
    std::optional<LinkHit> link;
    std::optional<ImageHit> image;
    // クリックで拡大表示に開ける画像。クリックと同じく、リンクの中の画像はリンクを開く。
    bool viewable = false;
    if (node_index >= 0) {
        const auto& doc = state.document.doc;
        const Node& node = doc.GetNodes()[node_index];
        const bool has_images = node.has_images();
        if (!node.view_link_urls().empty() || has_images) {
            const auto hit = hit_test::HitTest(hit_ctx);
            link = LinkAtHit(state, hit);
            if (link) {
                HoverLink(state, layout, hit.node_index, *link, { dip_x, dip_y }, hover);
            }
            if (has_images && hit.node_index == node_index && hit.char_pos != hit_test::HitResult::kNoChar) {
                image = FindImageHitAtPosition(node, hit.char_pos);
                viewable = !link && hit.on_image;
            }
        }
    }
    hover.tooltip = BuildMdContentTooltip(state, node_index, link, image);
    result.cursor = hover.link.Navigable() || viewable ? PointerCursor::Hand : PointerCursor::IBeam;
}

} // namespace

MdPaneHitContext MakeMdPaneHitContext(const AppState& state, const PaneLayout& layout, DipPoint window_dip) noexcept
{
    const Theme& theme = *state.theme;
    const double scroll_y = state.view.viewport.GetScrollY();
    return MdPaneHitContext{
        .nodes = state.document.doc.GetNodes(),
        .cache = state.document.layout_cache,
        .theme = theme,
        .scroll_y = scroll_y,
        .point = { window_dip.x - layout.md_rect.x, window_dip.y - layout.md_rect.y + scroll_y },
        .content_width = theme.ContentWidth(layout.md_rect.width),
        .block_scroll_x = &state.view.block_scroll_x,
    };
}

std::optional<LinkHit> LinkAtHit(const AppState& state, const hit_test::HitResult& hit)
{
    const auto& nodes = state.document.doc.GetNodes();
    const Node* node = NodeAt(nodes, hit.node_index);
    return node ? FindLinkHitAtPosition(*node, hit.char_pos) : std::nullopt;
}

std::optional<ImageHit> ImageAtHit(const AppState& state, const hit_test::HitResult& hit)
{
    const Node* node = NodeAt(state.document.doc.GetNodes(), hit.node_index);
    return node && hit.on_image ? FindImageHitAtPosition(*node, hit.char_pos) : std::nullopt;
}

std::optional<LinkHit> LinkAtPoint(const AppState& state, const PaneLayout& layout, DipPoint window_dip)
{
    const auto hit_ctx = MakeMdPaneHitContext(state, layout, window_dip);
    if (ResolveMdPaneHit(state, hit_ctx, layout, window_dip.x, window_dip.y).kind != MdPaneHit::Kind::Content) {
        return std::nullopt;
    }
    return LinkAtHit(state, hit_test::HitTest(hit_ctx));
}

bool IsOverMdScrollbar(const AppState& state, const PaneLayout& layout, float dip_x, float dip_y) noexcept
{
    const PaneRect& md = layout.md_rect;
    if (state.view.loading_shown || dip_y < md.y || dip_y > md.y + md.height) {
        return false;
    }
    const auto bar = MdPaneScrollbar(state.document.layout_cache, md, state.theme->margin_bottom);
    return IsOverPaneScrollbar(dip_x, md, bar.info, bar.may_grow);
}

MdPaneHit ResolveMdPaneHit(const AppState& state, const MdPaneHitContext& hit_ctx, const PaneLayout& layout, float dip_x, float dip_y) noexcept
{
    using Kind = MdPaneHit::Kind;
    if (state.view.loading_shown) {
        return { .kind = Kind::None };
    }
    if (state.search.search_state.IsVisible()) {
        if (const auto sbl = SearchBarLayoutFor(state, layout.md_rect); dip_y >= sbl.bar_rect.top) {
            return { .kind = Kind::SearchBar, .search_bar = HitTestSearchBar(sbl, dip_x, dip_y) };
        }
    }
    // ナビボタンはどちらかへ移れるときだけ描く。
    const auto& history = state.view.nav_history;
    if (history.CanGoBack() || history.CanGoForward()) {
        if (const auto nav = hit_test::NavButtonHitTest(dip_x, dip_y, AboveSearchBar(layout.md_rect, state.search.search_state.IsVisible())); nav != NavDirection::None) {
            return { .kind = Kind::NavButton, .nav = nav };
        }
    }
    // 縮小表示で余白が狭いとボタンがスクロールバーのヒット余白に掛かるので、ボタンを優先する。
    if (const auto button = hit_test::OverlayButtonHitTest(hit_ctx); button.Any()) {
        return { .kind = Kind::OverlayButton, .overlay_button = button };
    }
    if (IsOverMdScrollbar(state, layout, dip_x, dip_y)) {
        return { .kind = Kind::Scrollbar };
    }
    return {};
}

SidePaneHit ResolveSidePaneHit(const AppState& state, PaneTarget target, const PaneLayout& layout, float dip_x, float dip_y) noexcept
{
    const float header_h = state.theme->pane_header_height;
    const PaneRect& rect = layout.Get(target);
    SidePaneHit hit{ .in_header = dip_y - rect.y < header_h };
    if (hit.in_header) {
        hit.button = HitSidePaneHeaderButton(dip_x, dip_y, rect, header_h, target == PaneTarget::File, SidePaneRevealEnabled(state, target));
    }
    // スクロールしていると、ヘッダーの位置にもその下に隠れた項目が並んでいる。
    else {
        hit.scrollbar = IsOverPaneScrollbar(dip_x, rect, SidePaneScrollInfo(state, target, layout));
        if (!hit.scrollbar) {
            hit.item = SidePaneItemAt(state, target, rect, dip_y);
        }
    }
    return hit;
}

float SelectionScrollStep(const PaneRect& visible, float dip_y) noexcept
{
    // 最大化した窓の下端は画面の端で、ポインタが外へ出られない。
    constexpr float kEdge = 2.0f;
    const auto speed = [](float distance) static { return std::min(4.0f + distance * 0.5f, 60.0f); };
    if (const float above = visible.y - dip_y; above > 0.0f) {
        return -speed(above);
    }
    if (const float below = dip_y - (visible.y + visible.height - kEdge); below > 0.0f) {
        return speed(below);
    }
    return 0.0f;
}

PointerHoverResult ResolvePointerHover(const AppState& state, const PaneLayout& layout, int px, int py, bool maximized)
{
    const auto dip = PixelToDip(px, py, state.window.cached_dpi_scale);
    PointerHoverResult result;
    if (dip.y < TitleBar::BASE_HEIGHT) {
        auto& hover = result.hover;
        hover.titlebar = state.window.titlebar.HitTest(dip.x, dip.y);
        // 最大化ボタンは状態で文言が変わるため key を分ける。
        const uint64_t key = std::to_underlying(hover.titlebar) * 2ull + (hover.titlebar == TitleBarHitZone::Maximize && maximized);
        // スナップレイアウトの候補と重なるので、出る OS では最大化ボタンの説明を出さない。
        if (hover.titlebar == TitleBarHitZone::Maximize && state.window.snap_layouts) {
            return result;
        }
        hover.tooltip = MakeTooltip(state.interaction.tooltip, TooltipTarget::Zone::TitleBarButton, key, TitleBarTooltipText(hover.titlebar, maximized));
        return result;
    }
    switch (const auto zone = DetectPaneZone(dip.x, layout, state.theme->splitter_width)) {
    case PaneZone::Splitter1:
    case PaneZone::Splitter2:
        result.cursor = PointerCursor::SizeWE;
        break;
    case PaneZone::FilePane:
    case PaneZone::TocPane:
        HoverSidePane(state, *ToPaneTarget(zone), layout, dip.x, dip.y, result);
        break;
    case PaneZone::MdPane:
        HoverMdPane(state, layout, dip.x, dip.y, result);
        break;
    case PaneZone::None:
        break;
    }
    return result;
}

} // namespace app_controller
