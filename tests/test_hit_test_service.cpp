#include <gtest/gtest.h>
#include "document_test_helpers.h"
#include "document_utils.h"
#include "hit_test_service.h"
#include "mock_text_measurer.h"
#include "chrome_layout.h"
#include "syntax.h"
#include "ui_constants.h"
#include "ui_types.h"
#include <algorithm>
#include <utility>
#include <vector>

// DirectWrite の経路は test_hit_test_service_dwrite.cpp で見る。

using layout::NodeBoxPadBottom;
using layout::NodeBoxPadTop;
using layout::NodeIndent;

class HitTestTest : public MockLayoutTestBase {
protected:
    // ペインの原点を窓の原点に置いたときの、窓の座標 (x, y) の点。
    MdPaneHitContext Ctx(const ParsedLayout& pl, double scroll_y, float x, double y) const
    {
        return { pl.nodes, pl.cache, theme_, scroll_y, { x, y + scroll_y } };
    }

    // オーバーレイボタンはコンテンツ幅で決まる。
    MdPaneHitContext OverlayCtx(const ParsedLayout& pl, float x, double y, double scroll_y = 0.0) const
    {
        return { pl.nodes, pl.cache, theme_, scroll_y, { x, y + scroll_y }, theme_.ContentWidth(800.0f) };
    }
};

// ---- NavButtonHitTest: 純粋な座標計算のみ ----
// 矩形は src 側の NavBackButtonRect / NavForwardButtonRect を使う (式を二重に書くと、リファクタでテストもずれる)。

TEST_F(HitTestTest, NavButton_HitsButtonsInclusiveAndMissesAround)
{
    // MD ペインが原点以外にある場合も同じ結果になること
    constexpr PaneRect kPanes[] = {
        { 0.0f, 0.0f, 800.0f, 600.0f },
        { 200.0f, 40.0f, 600.0f, 500.0f },
    };
    for (const auto& md : kPanes) {
        const D2D1_RECT_F b = NavBackButtonRect(md);
        const D2D1_RECT_F f = NavForwardButtonRect(md);
        const auto [b_cx, b_cy] = RectCenter(b);
        const auto [f_cx, f_cy] = RectCenter(f);
        const struct {
            const char* name;
            float x;
            float y;
            NavDirection expected;
        } cases[] = {
            { "BackCenter", b_cx, b_cy, NavDirection::Back },
            { "ForwardCenter", f_cx, f_cy, NavDirection::Forward },
            // PointInRectInclusive なので左右の端ちょうども Back
            { "BackLeftEdge", b.left, b_cy, NavDirection::Back },
            { "BackRightEdge", b.right, b_cy, NavDirection::Back },
            { "GapBetweenButtons", b.right + NAV_BTN_GAP * 0.5f, b_cy, NavDirection::None },
            { "AboveBack", b_cx, b.top - 1.0f, NavDirection::None },
            { "BelowBack", b_cx, b.bottom + 1.0f, NavDirection::None },
            { "LeftOfBack", b.left - 1.0f, b_cy, NavDirection::None },
            { "RightOfForward", f.right + 1.0f, f_cy, NavDirection::None },
        };
        for (const auto& c : cases) {
            SCOPED_TRACE(::testing::Message() << c.name << " pane=(" << md.x << "," << md.y << ")");
            EXPECT_EQ(hit_test::NavButtonHitTest(c.x, c.y, md), c.expected);
        }
    }
}

// ---- HitTest: MD ペイン汎用ヒット ----

TEST_F(HitTestTest, HitTest_EmptyDocumentReturnsSentinel)
{
    const ParsedLayout pr;
    const auto ctx = Ctx(pr, 0.0f, 100, 100);
    auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, -1);
    EXPECT_EQ(r.text_pos, 0u);
}

TEST_F(HitTestTest, HitTest_BelowAllNodesReturnsLastNonEmpty)
{
    auto pr = ParseAndLayout("First paragraph\n\nSecond paragraph");
    ASSERT_FALSE(pr.nodes.empty());

    // 全ノードの下端より十分下 (scroll=0 なので y がそのまま文書の Y)
    double last_bottom = 0.0;
    for (size_t i = 0; i < pr.nodes.size(); ++i) {
        const double text_top = pr.cache.Top(i);
        last_bottom = std::max(last_bottom, text_top + pr.cache[i].height);
    }
    const auto ctx = Ctx(pr, 0.0f, 50.0f, last_bottom + 1000.0f);
    auto r = hit_test::HitTest(ctx);

    const auto last_non_empty = std::ranges::find_last_if(
        pr.nodes, [](const Node& n) static noexcept { return !n.GetText().empty(); });
    ASSERT_FALSE(last_non_empty.empty());
    const int expected_idx = static_cast<int>(last_non_empty.begin() - pr.nodes.begin());
    EXPECT_EQ(r.node_index, expected_idx);
    EXPECT_EQ(r.text_pos,
              static_cast<uint32_t>(pr.nodes[expected_idx].GetText().size()));
}

TEST_F(HitTestTest, HitTest_AboveFirstNodeClampsToFirstNodeStart)
{
    // MockTextMeasurer の text_layout は null。先頭ノードより上 (margin_top 内) のクリックは先頭の非空ノードの先頭に返る。
    auto pr = ParseAndLayout("Hello\n\nWorld");
    ASSERT_GE(pr.nodes.size(), 2u);

    const auto ctx = Ctx(pr, 0.0f, 50, 0);
    auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, 0);
    EXPECT_EQ(r.text_pos, 0u);
}

TEST_F(HitTestTest, HitTest_GapBetweenNodesClampsToPrecedingNodeEnd)
{
    // ノード間の余白クリックは直前の非空ノード末尾に返る。文書の末尾へ飛ばすと、余白からのドラッグで巨大な選択になる。
    auto pr = ParseAndLayout("Hello\n\nWorld");
    ASSERT_GE(pr.nodes.size(), 2u);
    const double node0_bottom = pr.cache.Top(0) + pr.cache[0].height;
    ASSERT_LT(node0_bottom, pr.cache.Top(1)) << "ノード間に余白があること";

    const double gap_y = (node0_bottom + pr.cache.Top(1)) * 0.5f;
    const auto ctx = Ctx(pr, gap_y, 50, 0);
    auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, 0);
    EXPECT_EQ(r.text_pos, pr.nodes[0].GetText().size());
}

// 表の直下の余白は表のテキスト末尾へ寄せる。表を飛ばして直前の段落末尾に寄せると、そこからのドラッグで表全体が選択に入る。
TEST_F(HitTestTest, HitTest_GapBelowTableClampsToTableTextEnd)
{
    auto pr = ParseAndLayout("Before\n\n| a |\n|---|\n| b |\n\nAfter");
    ASSERT_EQ(pr.nodes.size(), 3u);
    ASSERT_EQ(pr.nodes[1].type, NodeType::Table);
    ASSERT_EQ(pr.nodes[1].GetText(), "a\nb");
    const double table_bottom = pr.cache.Bottom(1) + layout::NodeBoxPadBottom(pr.nodes[1], theme_);
    ASSERT_LT(table_bottom, pr.cache.Top(2)) << "表と次の段落の間に余白があること";

    const double gap_y = (table_bottom + pr.cache.Top(2)) * 0.5f;
    const auto ctx = Ctx(pr, gap_y, 50, 0);
    const auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, 1);
    EXPECT_EQ(r.text_pos, 3u);
}

TEST_F(HitTestTest, HitTest_TextlessCandidateFallsForwardToFirstNonEmpty)
{
    // candidate がテキストを持たないノード (水平線) なら、後方探索が外れても -1 ではなく先頭の非空ノードに倒れる。
    auto pr = ParseAndLayout("---\n\nHello");
    ASSERT_GE(pr.nodes.size(), 2u);
    ASSERT_EQ(pr.nodes[0].type, NodeType::HorizontalRule);
    ASSERT_TRUE(pr.nodes[0].GetText().empty());
    ASSERT_FALSE(pr.nodes[1].GetText().empty());
    ASSERT_GT(pr.cache[0].height, 0.0f);

    const double mid_y = pr.cache.Top(0) + pr.cache[0].height * 0.5f;
    const auto ctx = Ctx(pr, mid_y, 50, 0);
    auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, 1);
    EXPECT_EQ(r.text_pos, 0u);
}

// alt が空の画像の上でも、前のノードへ移らず画像自身に当たる (src のツールチップを出すため)。
TEST_F(HitTestTest, HitTest_InsideEmptyAltImageHitsImage)
{
    auto pr = ParseAndLayout("Before\n\n![](x.png)\n\nAfter");
    ASSERT_EQ(pr.nodes.size(), 3u);
    ASSERT_EQ(pr.nodes[1].GetText(), kImagePlaceholder);
    ASSERT_GT(pr.cache[1].height, 0.0f);

    const double mid_y = pr.cache.Top(1) + pr.cache[1].height * 0.5f;
    const auto ctx = Ctx(pr, mid_y, 50, 0);
    const auto r = hit_test::HitTest(ctx);
    EXPECT_EQ(r.node_index, 1);
    EXPECT_EQ(hit_test::HitNode(ctx), 1);
    const auto image = FindImageHitAtPosition(pr.nodes[1], 0);
    ASSERT_TRUE(image.has_value());
    EXPECT_EQ(image->src, "x.png");
    EXPECT_TRUE(image->alt.empty());
}

// ホバーは HitNode でノードだけ求める。ノードの上では HitTest と同じノードを返し、余白と文書の下の空白では -1。
TEST_F(HitTestTest, HitNodeMatchesHitTestNodeIndex)
{
    auto pr = ParseAndLayout("![](x.png)\n\nHello\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n```cpp\nint x;\n```\n\n---\n\nWorld");
    ASSERT_FALSE(pr.nodes.empty());
    const double bottom = pr.cache.Bottom(pr.nodes.size() - 1) + 50.0f;
    for (float y = -10.0f; y < bottom; y += 3.0f) {
        const auto ctx = Ctx(pr, y, 50, 0);
        const int node = hit_test::HitNode(ctx);
        const int i = static_cast<int>(FindFirstNodeBelow(pr.cache, y)) - 1;
        const bool inside = i >= 0 && y <= pr.cache.Bottom(static_cast<size_t>(i)) + layout::NodeBoxPadBottom(pr.nodes[static_cast<size_t>(i)], theme_);
        EXPECT_EQ(node, inside ? i : -1) << "y=" << y;
        if (node >= 0 && pr.nodes[static_cast<size_t>(node)].type != NodeType::HorizontalRule) {
            EXPECT_EQ(node, hit_test::HitTest(ctx).node_index) << "y=" << y;
        }
    }
}

// ---- 表 ----

TEST_F(HitTestTest, Table_NoLayoutDataReturnsTextEnd)
{
    auto pr = ParseAndLayout("| A | B |\n|---|---|\n| 1 | 2 |");
    const int table_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Table);
    ASSERT_GE(table_idx, 0);

    // 高さだけを持ち、表の幾何は持たない (計測前の) エントリ。
    const auto i = static_cast<size_t>(table_idx);
    pr.cache[i].release_layout_state();
    ASSERT_EQ(pr.cache[i].table_layout(), nullptr);

    const auto r = hit_test::HitTest(Ctx(pr, 0.0, 100.0f, pr.cache.Top(i) + 5.0));
    EXPECT_EQ(r.node_index, table_idx);
    EXPECT_EQ(r.text_pos, static_cast<uint32_t>(pr.nodes[i].GetText().size()));
}

// 下端の罫線はどの行のものでもない。末尾は concat_text の長さ (0 だと先頭セルと区別できない)。
TEST_F(HitTestTest, Table_BottomBorderReturnsTextEnd)
{
    auto pr = ParseAndLayout("| A | B |\n|---|---|\n| 1 | 2 |\n| 3 | 4 |");
    const int table_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Table);
    ASSERT_GE(table_idx, 0);

    const auto i = static_cast<size_t>(table_idx);
    const auto* tl = pr.cache[i].table_layout();
    ASSERT_NE(tl, nullptr);

    const auto r = hit_test::HitTest(Ctx(pr, 0.0, theme_.margin_left + 10.0f, pr.cache.Top(i) + tl->row_cum_y[tl->row_count] + 0.5));
    EXPECT_EQ(r.node_index, table_idx);
    EXPECT_EQ(r.text_pos, static_cast<uint32_t>(pr.nodes[i].GetText().size()));
}

TEST_F(HitTestTest, Table_HitsFirstCellWithoutCellLayout)
{
    // MockTextMeasurer はセル layout を生成しないので text_pos はセルの先頭。先頭行・先頭列では 0。
    auto pr = ParseAndLayout("| A | B |\n|---|---|\n| 1 | 2 |");
    const int table_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Table);
    ASSERT_GE(table_idx, 0);

    const auto i = static_cast<size_t>(table_idx);
    const auto* tl = pr.cache[i].table_layout();
    ASSERT_NE(tl, nullptr);

    const auto r = hit_test::HitTest(Ctx(pr, 0.0, theme_.margin_left + tl->col_widths[0] * 0.5f, pr.cache.Top(i) + tl->row_heights[0] * 0.5));
    EXPECT_EQ(r.node_index, table_idx);
    EXPECT_EQ(r.text_pos, 0u);
}

// 表の中の Y が float では 2 DIP 刻みになる大きさでも、行の境目の前後で正しい行に当たる (文書の Y の点から当てる)。
TEST_F(HitTestTest, Table_GiantTableRowBoundaries)
{
    std::string md = "| a | b |\n|---|---|\n";
    for (int r = 0; r < 10; ++r) {
        md += "| 1 | 2 |\n";
    }
    auto pr = ParseAndLayout(md);
    const int table_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Table);
    ASSERT_GE(table_idx, 0);
    const auto* tl = pr.cache[table_idx].table_layout();
    ASSERT_NE(tl, nullptr);
    const double top = MakeFirstTableRowGiant(pr.nodes, pr.cache, static_cast<size_t>(table_idx));

    const auto* tbl = pr.nodes[table_idx].table_data();
    const float x = theme_.margin_left + 1.0f;
    for (size_t r = 2; r < 6; ++r) {
        const double row_top = top + tl->row_cum_y[r];
        const auto hit = [&](double y) { return hit_test::HitTest(Ctx(pr, 0.0, x, y)).text_pos; };
        EXPECT_EQ(hit(row_top + 0.25), tbl->CellTextStart(r, 0)) << "row " << r;
        EXPECT_EQ(hit(row_top - 0.25), tbl->CellTextStart(r - 1, 0)) << "row " << r;
    }
}

// ---- BlockHScrollbarHitTest ----

// 本文幅に収まらないコードブロックの、下端に置くバーの上だけ。収まるブロックにはバーが無い。
TEST_F(HitTestTest, BlockHScrollbar_HitsBarOfScrollableBlockOnly)
{
    auto pr = ParseAndLayout("text\n\n```\ncode\n```");
    const int code_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::CodeBlock);
    ASSERT_GE(code_idx, 0);
    const auto i = static_cast<size_t>(code_idx);
    const float x = theme_.margin_left + 10.0f;
    const double bar_y = pr.cache.Top(i) + BlockHScrollbarBarY(pr.cache[i].height, NodeBoxPadBottom(pr.nodes[i], theme_)) + 1.0;

    pr.cache[i].set_natural_code_width(theme_.ContentWidth(800.0f) + 100.0f);
    EXPECT_TRUE(hit_test::BlockHScrollbarHitTest(OverlayCtx(pr, x, bar_y), code_idx));
    EXPECT_FALSE(hit_test::BlockHScrollbarHitTest(OverlayCtx(pr, x, bar_y - 30.0), code_idx));
    EXPECT_FALSE(hit_test::BlockHScrollbarHitTest(OverlayCtx(pr, x, bar_y), -1));

    pr.cache[i].set_natural_code_width(10.0f);
    EXPECT_FALSE(hit_test::BlockHScrollbarHitTest(OverlayCtx(pr, x, bar_y), code_idx));
}

// ---- OverlayButtonHitTest ----

TEST_F(HitTestTest, SaveButton_UnrenderedDiagramReturnsNegative)
{
    // Mermaid ブロックはあるが図を描いていない（未ロード）のでボタンは無い
    auto pr = ParseAndLayout("```mermaid\ngraph TD\n```");
    const int mermaid_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Diagram);
    ASSERT_GE(mermaid_idx, 0);
    ASSERT_TRUE(IsDiagramLanguage(pr.nodes[mermaid_idx].code_language));
    const auto* diagram = pr.cache.FindDiagram(static_cast<size_t>(mermaid_idx));
    ASSERT_TRUE(diagram == nullptr || !diagram->HasImage());

    const float content_width = theme_.ContentWidth(800.0f);
    const double entry_text_top = pr.cache.Top(static_cast<size_t>(mermaid_idx));
    const auto ctx = OverlayCtx(pr, theme_.margin_left + content_width - 10.0f, entry_text_top + 5.0f);
    EXPECT_NE(hit_test::OverlayButtonHitTest(ctx).kind, OverlayButton::DiagramSave);
}

class CopyButtonTest : public HitTestTest {
protected:

    float ContentWidth() const
    {
        return theme_.ContentWidth(800.0f);
    }

    // コードブロックのコピーボタン中心を、ペインの原点を窓の原点に置いたときの窓の座標で返す。文書の Y は y + scroll_y。
    DipPoint CopyBtnCenter(const ParsedLayout& pr, int node_index, double scroll_y = 0.0) const
    {
        const float indent = NodeIndent(pr.nodes[node_index], theme_);
        const float x = theme_.margin_left + indent;
        const float w = ContentWidth() - indent;
        // ボタンはノードの上端を 0 にした系で求め、窓の Y (文書の Y - scroll_y) に直す。
        const D2D1_RECT_F btn = OverlayButtonRect(x + w, -NodeBoxPadTop(pr.nodes[node_index], theme_), OverlayButton::CodeCopy);
        const auto [cx, cy] = RectCenter(btn);
        return { cx, static_cast<float>(pr.cache.Top(node_index) - scroll_y) + cy };
    }

    int CopyNodeAt(const ParsedLayout& pr, float x, float y, double scroll_y = 0.0) const
    {
        const auto hit = hit_test::OverlayButtonHitTest(OverlayCtx(pr, x, y, scroll_y));
        return hit.kind == OverlayButton::CodeCopy ? hit.node : -1;
    }
};

// ---- OverlayButtonRect ----

// コピーボタンは OVERLAY_BTN_SIZE の正方形で、ブロックの右上から OVERLAY_BTN_MARGIN だけ内側に置く。
TEST_F(CopyButtonTest, CopyButtonRectSitsInsideBlockTopRight)
{
    const D2D1_RECT_F r = OverlayButtonRect(500.0f, 100.0f, OverlayButton::CodeCopy);
    EXPECT_FLOAT_EQ(r.right - r.left, OVERLAY_BTN_SIZE);
    EXPECT_FLOAT_EQ(r.bottom - r.top, OVERLAY_BTN_SIZE);
    EXPECT_FLOAT_EQ(r.right, 500.0f - OVERLAY_BTN_MARGIN);
    EXPECT_FLOAT_EQ(r.top, 100.0f + OVERLAY_BTN_MARGIN);
}

// 図のボタンは右から 保存・コピー・拡大表示 の順に、重ならず並ぶ。
TEST_F(CopyButtonTest, DiagramButtonsLineUpFromTheRight)
{
    const D2D1_RECT_F save = OverlayButtonRect(500.0f, 100.0f, OverlayButton::DiagramSave);
    const D2D1_RECT_F copy = OverlayButtonRect(500.0f, 100.0f, OverlayButton::DiagramCopy);
    const D2D1_RECT_F view = OverlayButtonRect(500.0f, 100.0f, OverlayButton::DiagramView);
    EXPECT_FLOAT_EQ(save.right, 500.0f - OVERLAY_BTN_MARGIN);
    EXPECT_FLOAT_EQ(copy.right, save.left - OVERLAY_BTN_GAP);
    EXPECT_FLOAT_EQ(view.right, copy.left - OVERLAY_BTN_GAP);
    EXPECT_FLOAT_EQ(view.top, save.top);
}

// ---- コピーボタンの OverlayButtonHitTest ----

// ボタンの外、コードブロックの無い文書、空の文書ではどのボタンにも当たらない。
TEST_F(CopyButtonTest, MissesOutsideCopyButton)
{
    struct Case {
        std::string_view md;
        float x;
        float y;
    };
    constexpr Case kCases[] = {
        { "```\nsome code\n```", 5.0f, 5.0f },
        { "Just a paragraph", 400.0f, 20.0f },
        { "", 400.0f, 400.0f },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.md);
        auto pr = ParseAndLayout(c.md);
        EXPECT_FALSE(hit_test::OverlayButtonHitTest(OverlayCtx(pr, c.x, c.y)).Any());
    }
}

TEST_F(CopyButtonTest, MermaidBlockReturnsNegative)
{
    // ダイアグラムにはテキスト用コピーボタン(CodeCopy)は付かない (専用のダイアグラムコピーボタンは別)
    auto pr = ParseAndLayout("```mermaid\ngraph TD\n```");
    const int mermaid_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::Diagram);
    ASSERT_GE(mermaid_idx, 0);
    auto [cx, cy] = CopyBtnCenter(pr, mermaid_idx);
    EXPECT_EQ(CopyNodeAt(pr, cx, cy), -1);
}

TEST_F(CopyButtonTest, MultipleCodeBlocksHitCorrectOne)
{
    auto pr = ParseAndLayout("```\nfirst\n```\n\n```\nsecond\n```");

    std::vector<int> code_indices;
    for (size_t i = 0; i < pr.nodes.size(); i++) {
        if (pr.nodes[i].type == NodeType::CodeBlock) {
            code_indices.emplace_back(static_cast<int>(i));
        }
    }
    ASSERT_GE(code_indices.size(), 2u) << "2つ以上のコードブロックが必要";

    auto [cx1, cy1] = CopyBtnCenter(pr, code_indices[0]);
    EXPECT_EQ(CopyNodeAt(pr, cx1, cy1), code_indices[0]);

    auto [cx2, cy2] = CopyBtnCenter(pr, code_indices[1]);
    EXPECT_EQ(CopyNodeAt(pr, cx2, cy2), code_indices[1]);
}

TEST_F(CopyButtonTest, ScrolledViewportHitTest)
{
    auto pr = ParseAndLayout(MakeParagraphs(30) + "```\nscrolled code\n```");
    const int code_idx = FindFirstNodeIndexByType(pr.nodes, NodeType::CodeBlock);
    ASSERT_GE(code_idx, 0);

    const double scroll_y = std::max(0.0, pr.cache.Top(code_idx) - 50.0);
    auto [sx, sy] = CopyBtnCenter(pr, code_idx, scroll_y);
    EXPECT_EQ(CopyNodeAt(pr, sx, sy, scroll_y), code_idx);
}

// 区切ったコードブロックのコピーボタンは先頭にだけ置く。
TEST_F(CopyButtonTest, SplitCodeBlockHasCopyButtonOnlyOnFirstChunk)
{
    const std::string md = MakeCodeBlockMd(5000);
    auto pr = ParseAndLayout(md);
    ASSERT_GT(pr.nodes.size(), 1u);
    ASSERT_TRUE(pr.nodes[1].continues_prev());

    const auto [x0, y0] = CopyBtnCenter(pr, 0);
    EXPECT_EQ(CopyNodeAt(pr, x0, y0), 0);
    const double scroll_y = pr.cache.Top(1) - 100.0f;
    const auto [x1, y1] = CopyBtnCenter(pr, 1, scroll_y);
    EXPECT_EQ(CopyNodeAt(pr, x1, y1, scroll_y), -1);
}
