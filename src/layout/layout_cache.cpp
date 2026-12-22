#include "layout_cache.h"
#include "doc_dwrite_bridge.h"
#include "ui_constants.h"
#include <algorithm>
#include <cassert>
#include <ranges>

NodeLayoutEntry::Aux::~Aux() = default;

std::pair<size_t, size_t> TableLayoutData::VisibleRowRange(double local_top, double local_bottom) const noexcept
{
    size_t r_begin = 0;
    const auto upper = std::ranges::upper_bound(row_cum_y, local_top);
    if (upper != row_cum_y.begin()) {
        r_begin = static_cast<size_t>(std::ranges::distance(row_cum_y.begin(), upper)) - 1;
    }
    const auto lower = std::ranges::lower_bound(row_cum_y, local_bottom);
    return { r_begin, std::min(row_count, static_cast<size_t>(std::ranges::distance(row_cum_y.begin(), lower))) };
}

std::pair<size_t, size_t> TableLayoutData::VisibleColRange(float local_left, float local_right) const noexcept
{
    // 列 c の右端は col_cum_x[c + 1]、左端は col_cum_x[c]。
    const auto rights = std::ranges::subrange(col_cum_x.begin() + 1, col_cum_x.end());
    const auto c_begin = static_cast<size_t>(std::ranges::lower_bound(rights, local_left) - rights.begin());
    const auto lefts = std::ranges::subrange(col_cum_x.begin() + static_cast<ptrdiff_t>(c_begin), col_cum_x.end() - 1);
    const auto c_end = static_cast<size_t>(std::ranges::upper_bound(lefts, local_right) - col_cum_x.begin());
    return { c_begin, c_end };
}

void TableLayoutData::RebuildRowCumY(size_t first_row)
{
    // row_cum_y[0] は常に 0。加算順は全行の積み直しと同じなので、途中から再開しても結果は一致する。
    double ry = row_cum_y[first_row];
    for (size_t r = first_row; r < row_count; r++) {
        row_cum_y[r] = ry;
        ry += row_heights[r] + TABLE_BORDER_WIDTH;
    }
    row_cum_y[row_count] = ry;
}

void TableLayoutData::RebuildColCumX()
{
    float cx = TABLE_BORDER_WIDTH;
    for (size_t c = 0; c < col_count; c++) {
        col_cum_x[c] = cx;
        cx += ColumnStep(c);
    }
    col_cum_x[col_count] = cx;
}

int TableLayoutData::RowIndexAt(double local_y) const noexcept
{
    const auto it = std::ranges::upper_bound(row_cum_y, local_y);
    if (it == row_cum_y.begin()) {
        return -1;
    }
    const auto idx = std::ranges::distance(row_cum_y.begin(), it) - 1;
    if (static_cast<size_t>(idx) >= row_count) {
        return -1;
    }
    return static_cast<int>(idx);
}

size_t TableLayoutData::ColIndexAt(float local_x) const noexcept
{
    const auto it = std::ranges::upper_bound(col_cum_x, local_x + TABLE_BORDER_WIDTH);
    return std::clamp(static_cast<size_t>(it - col_cum_x.begin()), size_t{ 1 }, static_cast<size_t>(col_count)) - 1;
}

std::pair<double, float> NodeLayoutEntry::GetMatchYRange(
    int table_row, int table_col, uint32_t text_offset_w, double entry_text_top) const noexcept
{
    IDWriteTextLayout* layout = nullptr;
    double base_y = entry_text_top;
    float fallback_h = height;

    if (const auto* tl = table_layout(); table_row >= 0 && tl) {
        const auto row = static_cast<size_t>(table_row);
        if (row < tl->row_count) {
            base_y = entry_text_top + tl->row_cum_y[row];
            fallback_h = tl->row_heights[row];
            if (table_col >= 0 && static_cast<size_t>(table_col) < tl->col_count) {
                layout = tl->GetCellLayout(row, static_cast<size_t>(table_col));
            }
        }
        if (layout != nullptr) {
            // 行上端からセル本文までの差だけ足す (行上端は float に収まらない大きさになりうる)。
            base_y += tl->cell_padding;
        }
    }
    else {
        layout = text_layout();
    }

    if (layout != nullptr) {
        if (const auto line = LineBoxAt(layout, text_offset_w)) {
            const float line_h = (line->height > 0.0f) ? line->height : fallback_h;
            return { base_y + line->top, line_h };
        }
    }
    return { base_y, fallback_h };
}

std::pair<float, float> NodeLayoutEntry::GetMatchXRange(int table_row, int table_col, uint32_t text_offset_w, uint32_t length_w) const noexcept
{
    IDWriteTextLayout* layout = text_layout();
    float left = 0.0f;
    if (const auto* tl = table_layout(); tl && static_cast<size_t>(table_row) < tl->row_count && static_cast<size_t>(table_col) < tl->col_count) {
        left = tl->CellTextOrigin(tl->col_cum_x[static_cast<size_t>(table_col)], 0.0f).x;
        layout = tl->GetCellLayout(static_cast<size_t>(table_row), static_cast<size_t>(table_col));
    }
    if (!layout || length_w == 0) {
        return { left, left };
    }
    float begin = 0.0f;
    float end = 0.0f;
    float y = 0.0f;
    DWRITE_HIT_TEST_METRICS metrics{};
    layout->HitTestTextPosition(text_offset_w, FALSE, &begin, &y, &metrics);
    layout->HitTestTextPosition(text_offset_w + length_w - 1, TRUE, &end, &y, &metrics);
    return { left + std::min(begin, end), left + std::max(begin, end) };
}

// ---------- LayoutCache helpers ----------

namespace {

// 確保に失敗したらその場で解放する。
void Bury(ReleasedLayouts& released, Microsoft::WRL::ComPtr<IDWriteTextLayout>&& layout) noexcept
{
    if (!layout) {
        return;
    }
    try {
        released.push_back(std::move(layout));
    } catch (const std::bad_alloc&) {
        layout.Reset();
    }
}

} // namespace

void TableLayoutData::EvictRow(size_t r, ReleasedLayouts& released) noexcept
{
    bool buried = false;
    if (const auto row_layouts = std::move(row_layouts_[r])) {
        for (size_t c = 0; c < col_count; ++c) {
            if (auto& cell = row_layouts->cells[c]) {
                Bury(released, std::move(cell));
                buried = true;
            }
        }
    }
    if (buried && !row_evicted_[r]) {
        row_evicted_[r] = 1;
        ++evicted_row_count_;
    }
}

void TableLayoutData::EvictRowsOutside(size_t keep_begin, size_t keep_end, ReleasedLayouts& released) noexcept
{
    live_rows_.ShrinkTo(keep_begin, keep_end, [&](size_t r) noexcept { EvictRow(r, released); });
}

namespace {

// テキストとセルのレイアウトを released へ移し、計測・描画で作った状態をテーブル幾何も含めて捨てる。
void ReleaseEntryLayouts(NodeLayoutEntry& e, ReleasedLayouts& released) noexcept
{
    if (auto* tl = e.table_layout()) {
        tl->EvictRowsOutside(0, 0, released);
    }
    Bury(released, e.take_text_layout());
    e.release_layout_state();
    // 原文のまま組んだのは捨てた layout なので、組み直しを待つ印も下ろす (残すと数式が届くたびに再レイアウトが空振りする)。
    e.pending_inline = false;
}

void EvictEntryLayout(NodeLayoutEntry& e, ReleasedLayouts& released) noexcept
{
    // テーブルは列幅・行高さを残してセル layout だけ捨てる。幾何ごと捨てると再表示時に
    // 全セルの CreateTextLayout (巨大テーブルで秒単位) をやり直すことになる。
    if (auto* tl = e.table_layout()) {
        tl->EvictRowsOutside(0, 0, released);
        return;
    }
    // レイアウトを持たないノード (HR / 図 / 空テキスト) は計測済みのまま残す。
    const bool had_layout = e.text_layout() != nullptr;
    ReleaseEntryLayouts(e, released);
    if (had_layout) {
        e.layout_dirty = true;
    }
}

} // namespace

// ---------- LayoutCache public ----------

void LayoutCache::InvalidateAllLayouts(std::span<const Node> nodes) noexcept
{
    assert(entries_.size() == nodes.size());
    for (size_t i = 0; i < entries_.size(); i++) {
        auto& e = entries_[i];
        // 表の幾何も旧倍率のものなので残さない (計測で全部作り直す)。
        ReleaseEntryLayouts(e, released_layouts_);
        // ズーム変更で計測条件が変わるので、測れなかったノードも改めて試す。旧倍率の実測値も推定に使わせない。
        e.layout_dirty = true;
        e.forget_measured();
        // 推定は高さを縮めないので、旧倍率の高さを残すとズームアウト後に総高さが過大なままになる。
        // 全レイアウトを捨てた直後は計測済みノードとの重なりが起きないので、推定からやり直させる。
        // 図のノードの高さは図の寸法で決まるので残す。
        if (nodes[i].type != NodeType::Diagram) {
            e.height = 0.0f;
        }
    }
    has_dirty_nodes_ = true;
    // 高さを 0 にした分の Y は、次の Reestimate に推定から組み直させる。
    estimate_basis_ = {};
}

bool LayoutCache::InvalidatePendingInlineLayouts(bool tables, const std::function<bool(size_t)>& affected) noexcept
{
    bool any = false;
    // 全ノードを見る。layout を作ったノードの範囲を覚えて絞るのは、数十万ノードの文書でしか効かない。
    for (size_t i = 0; i < entries_.size(); ++i) {
        auto& e = entries_[i];
        if (!e.pending_inline || (!tables && e.table_layout())) {
            continue;
        }
        // 届いた組の数式を待たないノードは、組み直しても仮のままになる。
        if (affected && !e.table_layout() && !affected(i)) {
            continue;
        }
        // 数式や画像の寸法で折り返しと行の高さが変わるので、表なら列幅と行の高さも含めて組み直す。
        ReleaseEntryLayouts(e, released_layouts_);
        e.layout_dirty = true;
        any = true;
    }
    has_dirty_nodes_ |= any;
    return any;
}

bool LayoutCache::InvalidateLayoutsOf(std::span<const size_t> indices) noexcept
{
    for (const size_t i : indices) {
        auto& e = entries_[i];
        ReleaseEntryLayouts(e, released_layouts_);
        e.layout_dirty = true;
    }
    has_dirty_nodes_ |= !indices.empty();
    return !indices.empty();
}

void LayoutCache::InvalidateAllDiagramCommands() noexcept
{
    for (auto& d : diagrams_ | std::views::values) {
        d.EvictForRetry();
    }
}

void LayoutCache::EvictTextLayouts(size_t first_keep_inclusive, size_t last_keep_exclusive) noexcept
{
    // keep の外の全ノードを見る。layout を作ったノードの範囲を覚えて絞るのは数十万ノードの文書でしか効かず、layout を作る経路が
    // どれも範囲を記録する約束が要る (記録し忘れた layout は捨てられなくなる)。
    IndexRange{ 0, entries_.size() }.ShrinkTo(first_keep_inclusive, last_keep_exclusive, [&](size_t i) noexcept {
        EvictEntryLayout(entries_[i], released_layouts_);
    });
}

void LayoutCache::EvictInvisibleTableRows(std::span<const size_t> table_indices, YRange keep) noexcept
{
    for (const size_t idx : table_indices) {
        auto* tl = entries_[idx].table_layout();
        if (!tl) {
            continue;
        }
        const auto local = keep.ToLocal(Top(idx));
        const auto [keep_begin, keep_end] = tl->VisibleRowRange(local.top, local.bottom);
        tl->EvictRowsOutside(keep_begin, keep_end, released_layouts_);
    }
}

void LayoutCache::TakeEntries(LayoutCache& src, size_t from, size_t to, size_t count)
{
    for (size_t k = 0; k < count; ++k) {
        entries_[to + k] = std::move(src.entries_[from + k]);
    }
    for (auto& [index, diagram] : src.diagrams_) {
        if (index >= from && index - from < count) {
            diagrams_.insert_or_assign(index - from + to, std::move(diagram));
        }
    }
}

bool LayoutCache::TakeDiagramAsStale(LayoutCache& src, size_t from, size_t to)
{
    const auto it = src.diagrams_.find(from);
    // 絵を捨てた画面外の図も、寸法を引き継ぐ。
    if (it == src.diagrams_.end() || !it->second.HasStaleableResult()) {
        return false;
    }
    diagrams_.insert_or_assign(to, std::move(it->second)).first->second.MarkStale();
    entries_[to].height = src.entries_[from].height;
    return true;
}
