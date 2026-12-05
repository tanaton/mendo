#pragma once
// Renderer::Render の引数として渡す各種描画パラメータ構造体。
#include "block_h_scroll.h"
#include "document_types.h"
#include "layout_cache.h"
#include "titlebar.h"
#include "chrome_layout.h"
#include "pane_layout.h"
#include "ui_types.h"
#include "search_state.h"
#include <optional>
#include <span>
#include <string_view>
#include <utility>

struct InlineDrawings;

// App がマウスジェスチャーとスワイプから作る (ResolveGestureOverlay)。
struct GestureRenderState {
    // ジェスチャー中の軌跡。描かないときは null。
    const std::vector<DipPoint>* trail = nullptr;
    NavDirection direction = NavDirection::None;
};

struct TitleBarRenderState {
    const TitleBar& bar;
    std::wstring_view title_text;
    float window_width = 0.0f;
    // ホバー中のボタン。ボタンごとに bool を持たせず一元管理する。
    TitleBarHitZone hovered_zone = TitleBarHitZone::None;
    bool search_active = false;
    bool file_pane_visible = false;
    bool toc_pane_visible = false;
    bool is_maximized = false;
    bool window_active = true;
};

// File / TOC ペインの対称な状態をまとめた値型。SidePaneState::panes[2] の要素。
struct SidePaneInstance {
    PaneRect rect{};
    float scroll_y = 0.0f;
    int hovered_index = -1;
    bool show = false;
    PaneHeaderButton hovered_button = PaneHeaderButton::None;
    bool reveal_enabled = false; // TOC 側は常に false
    // 一覧の項目に掛ける倍率と、それを掛けた行の高さ (当たり判定と同じ SidePaneItemHeight)。
    float zoom = 1.0f;
    float item_height = 0.0f;
};

struct SidePaneState {
    SidePaneInstance panes[2];
    const std::vector<FileEntry>& file_entries;
    const std::vector<TocEntry>& toc_entries;
    std::span<const Node> nodes; // TocEntryからのテキスト参照用
    int active_toc_index;

    constexpr const SidePaneInstance& Get(PaneTarget t) const noexcept
    {
        return panes[std::to_underlying(t)];
    }
};

struct SearchBarRenderState {
    std::wstring_view query;
    std::wstring_view ime_composition;
    int current_match = -1;   // 0-based、-1 = マッチなし
    int total_matches = 0;    // -1 = 見せる結果がまだ無い (初めての検索の途中)
    bool matches_truncated = false; // 上限で打ち切った (全件は total_matches より多い)
    int caret_pos = -1;       // キャレット位置（-1 = テキスト末尾）
    int selection_start = -1; // 選択開始位置（caret_posと異なる場合、選択範囲あり）
    bool visible = false;
    bool caret_visible = false; // 非アクティブ時は隠す。点滅させない (点滅のたびに全画面再描画が走る)
    // チェックボックス状態
    bool case_sensitive = false;
    bool highlight_enabled = true;
    SearchBarHitZone hovered = SearchBarHitZone::None;
};

// 検索欄に選択があるか。-1 (開いてから EDIT の選択を写すまでの値) は選択とみなさない。
constexpr bool HasSearchSelection(int selection_start, int caret_pos) noexcept
{
    return selection_start >= 0 && caret_pos >= 0 && selection_start != caret_pos;
}

// 本文ペインの描画コマンドを作る入力 (CommandGenerator::GenerateMdPane)。
struct MdPaneParams {
    std::span<const Node> nodes;
    const LayoutCache& cache;
    const TextSelection& selection;
    PaneRect md_pane_rect;
    double scroll_y = 0.0;
    OverlayButtonHit hovered;
    int hovered_diagram = -1;
    // ブロック単位の横スクロール。値で持ち、ポインタで AppState 側 map を参照する。
    BlockHScrollContext block_h_scroll;
    // 検索のハイライト。空なら描かない。
    std::span<const SearchMatch> search_matches;
    int current_match_index = -1;
};

// 本文ペインの縦スクロールバー。描画 (つまみ) とヒット判定 (バーの上か) で同じものを使う。
struct MdScrollbar {
    // つまみの寸法。サイドペインと同じ float で、大きな文書では max_scroll も丸まる。スクロール位置を収めるのは
    // MdPaneScrollRange の max_scroll。
    PaneScrollInfo info;
    // 計測待ちのノードがあり、内容が伸びうる (ShowsVScrollbar)。
    bool may_grow = false;
};
inline MdScrollbar MdPaneScrollbar(const LayoutCache& cache, const PaneRect& md_rect, float margin_bottom) noexcept
{
    return { ComputeScrollInfo(md_rect, 0.0f, static_cast<float>(ComputeTotalContentHeight(cache, margin_bottom))), cache.HasDirtyNodes() };
}

// 本文ペインのスクロール位置の範囲。スクロール位置を動かす処理 (ホイール・キー・検索) はつまみの寸法が要らないので、
// MdPaneScrollbar を組まずにこれだけ求める。
struct MdScrollRange {
    // 表示の高さ (ComputeScrollInfo の content_height と同じ。本文ペインにヘッダーは無い)。
    float page_height;
    // スクロール位置の上限。丸めない文書の Y。
    double max_scroll;
};
inline MdScrollRange MdPaneScrollRange(const LayoutCache& cache, const PaneRect& md_rect, float margin_bottom) noexcept
{
    const float page_height = std::max(0.0f, md_rect.height);
    return { page_height, MaxScroll(ComputeTotalContentHeight(cache, margin_bottom), page_height) };
}

struct RenderParams {
    MdPaneParams md;
    const InlineDrawings& inline_drawings;
    const SidePaneState& side_panes;
    const TitleBarRenderState& titlebar;
    const GestureRenderState& gesture;
    // 空なら非表示。
    std::wstring_view toast_message;
    const SearchBarRenderState& search_bar;
    NavDirection nav_hovered = NavDirection::None;
    bool can_go_back = false;
    bool can_go_forward = false;
    // 指しているリンクの行き先。空なら出さない。
    std::wstring_view link_status;
    LinkStatusDock link_status_dock = LinkStatusDock::Left;
    // 読み込み中のスピナーの角度。あれば本文ペイン・ナビボタン・ジェスチャーの軌跡・検索バー・スクロールバー・リンクの行き先の
    // 代わりにスピナーを描く。
    std::optional<float> loading_angle;
};
