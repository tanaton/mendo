#pragma once
#include "document_types.h"
#include "layout_cache.h"
#include "ui_types.h"
#include <algorithm>

// スクロール位置の「目的地」。node が有効な間、レイアウトが変わると scroll_y = Top(node) + offset で再評価され、
// ピクセル位置でのスクロール (SetScrollY / ScrollTo / DirectScrollBy) で無効になる。
struct ScrollTarget {
    int node = -1;       // -1 = 無効
    double offset = 0.0; // ノード先頭からのピクセル距離 (巨大な表の中では float の刻みが粗くなる大きさになる)
    // 表の中なら、その行と行の上端からの距離。上の行の高さが変わっても同じ行を見せる。-1 = 表の外か、行の位置が未計測。
    int row = -1;
    double row_offset = 0.0;

    constexpr bool IsValid() const noexcept
    {
        return node >= 0;
    }
};

// スクロール、選択、ズームの純粋な状態管理。
class ViewportManager {
public:
    // ---- スクロール ----

    // 文書の Y なので double。float では大きな文書で刻みが粗くなり、タッチパッドの 1 DIP 未満のスクロールが消える。
    constexpr double GetScrollY() const noexcept
    {
        return scroll_y_;
    }

    // ピクセル絶対スクロール。scroll_target_ を無効化する。
    constexpr void ScrollTo(double position, double max_scroll) noexcept
    {
        scroll_y_ = std::clamp(position, 0.0, max_scroll);
        scroll_target_ = {};
    }

    // ユーザー発のピクセルスクロール。scroll_target_ を無効化する。
    constexpr void DirectScrollBy(float delta, double max_scroll) noexcept
    {
        ScrollTo(scroll_y_ + delta, max_scroll);
    }

    // scroll_target_ は残す (以降のレイアウト変化でも見ている位置を保つ)。
    constexpr void ClampScroll(double max_scroll) noexcept
    {
        scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll);
    }

    // scroll_target_ を明示設定する。scroll_y_ は更新しないので、
    // 呼び出し側は直後に ApplyScrollTarget を呼ぶか、レイアウト操作経由のフックで再評価されるのを待つ。
    constexpr void SetScrollTarget(const ScrollTarget& target) noexcept
    {
        scroll_target_ = target;
    }
    constexpr void SetScrollTarget(int node, double offset) noexcept
    {
        SetScrollTarget(ScrollTarget{ node, offset });
    }

    constexpr const ScrollTarget& GetScrollTarget() const noexcept
    {
        return scroll_target_;
    }

    // scroll_target_ が有効な場合、現在のレイアウトキャッシュから scroll_y_ を再評価する。
    // max_scroll によるクランプは行わない（ClampScroll が担当する）。
    // 負値は NodeOffsetToScrollY 側で 0 に、node はキャッシュ末尾にクランプされる。
    void ApplyScrollTarget(const LayoutCache& cache) noexcept
    {
        const auto& t = scroll_target_;
        if (!t.IsValid()) {
            return;
        }
        double offset = t.offset;
        if (const auto row = static_cast<size_t>(t.row); t.row >= 0) {
            if (const auto* tl = TableGeometry(cache, t.node); tl && row < tl->row_count) {
                offset = tl->row_cum_y[row] + std::min<double>(t.row_offset, tl->row_heights[row]);
            }
        }
        scroll_y_ = NodeOffsetToScrollY(cache, t.node, offset);
    }

    // scroll_target_ が未設定なら、今の可視先頭ノードから合成する。レイアウト変化を挟む処理 (OnPaint / SettleViewport /
    // OnDeferredLayout 等) の直前に呼び、「見ている位置を保つ」挙動を target で表す。
    void EnsureScrollTarget(const LayoutCache& cache) noexcept
    {
        if (!scroll_target_.IsValid()) {
            scroll_target_ = CurrentTarget(cache);
        }
        else if (scroll_target_.row < 0) {
            ResolveRow(scroll_target_, cache);
        }
    }

    // 可視先頭ノード (下端が scroll_y_ より下にある最初のノード) 基準の現在位置。ノードが無ければ node=-1, offset=scroll_y。
    ScrollTarget CurrentTarget(const LayoutCache& cache) const noexcept
    {
        const int idx = FindFirstVisibleNodeIndex(cache, scroll_y_);
        const auto i = static_cast<size_t>(idx);
        if (i >= cache.size()) {
            return { -1, scroll_y_ };
        }
        ScrollTarget target{ idx, scroll_y_ - cache.Top(i) };
        ResolveRow(target, cache);
        return target;
    }

    // scroll_target_ を無効にし、クランプせずに書く。max_scroll が未確定な段階 (ファイルロード直後など) のシードに使う。
    constexpr void SetScrollY(double y) noexcept
    {
        scroll_y_ = y;
        scroll_target_ = {};
    }

    // ---- 選択 ----

    constexpr const TextSelection& GetSelection() const noexcept
    {
        return selection_;
    }
    constexpr void SetSelection(const TextSelection& selection) noexcept
    {
        selection_ = selection;
    }
    constexpr void ClearSelection() noexcept
    {
        selection_.Clear();
    }

    constexpr void SelectAll(std::span<const Node> nodes) noexcept
    {
        if (nodes.empty()) {
            ClearSelection();
            return;
        }
        const int last = static_cast<int>(nodes.size()) - 1;
        selection_ = TextSelection::MakeOrdered(
            0, 0, last, static_cast<uint32_t>(nodes[last].GetText().size()));
    }

    // ---- ズーム ----

    constexpr auto& Zoom(this auto& self) noexcept
    {
        return self.zoom_;
    }

private:
    // node が計測済みの表なら、その幾何。
    static const TableLayoutData* TableGeometry(const LayoutCache& cache, int node) noexcept
    {
        const auto i = static_cast<size_t>(node);
        const auto* tl = i < cache.size() ? cache[i].table_layout() : nullptr;
        return tl && tl->HasGeometry() ? tl : nullptr;
    }
    static void ResolveRow(ScrollTarget& target, const LayoutCache& cache) noexcept
    {
        if (const auto* tl = TableGeometry(cache, target.node)) {
            target.row = tl->RowIndexAt(target.offset);
            target.row_offset = target.row >= 0 ? target.offset - tl->row_cum_y[static_cast<size_t>(target.row)] : 0.0;
        }
    }

    double scroll_y_ = 0.0;
    ScrollTarget scroll_target_{};
    TextSelection selection_;
    ZoomLevel zoom_;
};
