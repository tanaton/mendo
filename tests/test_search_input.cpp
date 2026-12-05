// 検索欄の文字列 (MeasureSearchInput / HitTestSearchInput) と、検索バーに積む文字列。レイアウトを作るのに実 DirectWrite が要る。
#include <gtest/gtest.h>
#include "dwrite_test_base.h"
#include "command_generator.h"
#include "draw_cmd_test_util.h"
#include "render_params.h"
#include "test_helpers.h"
#include "chrome_layout.h"
#include "search_state.h"
#include <algorithm>
#include <format>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

constexpr PaneRect kPane{ 100.0f, 50.0f, 600.0f, 400.0f };
constexpr float kWidth = 300.0f;

class SearchInputTest : public DWriteTestBase {
protected:
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_;
    TextLayoutCache text_layouts_;

    void SetUp() override
    {
        DWriteTestBase::SetUp();
        fmt_ = CreateThemeFormat(SEARCH_INPUT_FONT_SIZE);
        ASSERT_NE(fmt_, nullptr);
        // 本番の検索欄の書式と同じく折り返さない (長い文字列が欄の外へ伸びる)。
        fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        text_layouts_.SetFactory(dwrite_factory_.Get());
    }

    SearchInputMetrics Measure(const SearchBarRenderState& sb, float width)
    {
        return MeasureSearchInput(text_layouts_, fmt_.Get(), sb, width);
    }
    int HitTest(std::wstring_view query, float local_x, float width)
    {
        return HitTestSearchInput(text_layouts_, fmt_.Get(), query, local_x, width);
    }

    // text_pos の前に置くキャレットの x。
    static float XOf(IDWriteTextLayout* layout, int text_pos)
    {
        FLOAT x = 0.0f;
        FLOAT y = 0.0f;
        DWRITE_HIT_TEST_METRICS m{};
        layout->HitTestTextPosition(static_cast<UINT32>(text_pos), FALSE, &x, &y, &m);
        return x;
    }

    // 検索バーに積んだ文字列。書式は件数と "Aa" の分だけ渡す。
    std::vector<std::wstring> BarTexts(const SearchBarRenderState& sb)
    {
        DrawCommandList cmds;
        overlay::EmitSearchBar({ cmds, text_layouts_ }, nullptr, fmt_.Get(), ComputeSearchBarLayout(kPane, !sb.query.empty()), sb, {});
        return TextsOf(cmds);
    }

    std::vector<std::wstring> TextsOf(const DrawCommandList& cmds) const
    {
        std::vector<std::wstring> texts;
        for (const auto& t : CollectCmds<DrawTextLayoutCmd>(cmds)) {
            texts.emplace_back(text_layouts_.TextOf(t.layout));
        }
        return texts;
    }
};

} // namespace

TEST_F(SearchInputTest, MeasuresNothingWithoutTextOrFormat)
{
    EXPECT_EQ(Measure({}, kWidth).layout, nullptr);
    EXPECT_EQ(MeasureSearchInput(text_layouts_, nullptr, { .query = L"abc" }, kWidth).layout, nullptr);
    EXPECT_EQ(HitTestSearchInput(text_layouts_, nullptr, L"abc", 100.0f, kWidth), 0);
}

// キャレットは caret_pos の前、-1 なら末尾。
TEST_F(SearchInputTest, CaretSitsBeforeCaretPos)
{
    const auto end = Measure({ .query = L"abc" }, kWidth);
    ASSERT_NE(end.layout, nullptr);
    EXPECT_GT(end.caret_x, 0.0f);
    EXPECT_FLOAT_EQ(end.caret_x, XOf(end.layout, 3));

    const auto mid = Measure({ .query = L"abc", .caret_pos = 1 }, kWidth);
    EXPECT_FLOAT_EQ(mid.caret_x, XOf(mid.layout, 1));
    EXPECT_FLOAT_EQ(Measure({ .query = L"abc", .caret_pos = 0 }, kWidth).caret_x, 0.0f);
}

// 選択範囲は起点とキャレットの間。向きによらない。
TEST_F(SearchInputTest, SelectionSpansAnchorToCaret)
{
    for (const auto [anchor, caret] : {
             std::pair{ 1, 3 },
             std::pair{ 3, 1 }
    }) {
        const auto m = Measure({ .query = L"abcd", .caret_pos = caret, .selection_start = anchor }, kWidth);
        ASSERT_NE(m.layout, nullptr);
        EXPECT_FLOAT_EQ(m.selection_x, XOf(m.layout, 1));
        EXPECT_NEAR(m.selection_width, XOf(m.layout, 3) - XOf(m.layout, 1), 1e-3f);
    }
    EXPECT_EQ(Measure({ .query = L"abcd", .caret_pos = 2, .selection_start = 2 }, kWidth).selection_width, 0.0f);
}

// IME の合成中テキストはキャレットの位置に挿入して下線を引き、キャレットはその末尾。選択範囲は描かない。
TEST_F(SearchInputTest, CompositionIsInsertedAtCaretWithUnderline)
{
    const auto m = Measure({ .query = L"ab", .ime_composition = L"xy", .caret_pos = 1, .selection_start = 0 }, kWidth);
    ASSERT_NE(m.layout, nullptr);
    BOOL underline = FALSE;
    m.layout->GetUnderline(0, &underline);
    EXPECT_FALSE(underline);
    m.layout->GetUnderline(1, &underline);
    EXPECT_TRUE(underline);
    m.layout->GetUnderline(3, &underline);
    EXPECT_FALSE(underline);
    EXPECT_FLOAT_EQ(m.caret_x, XOf(m.layout, 3));
    EXPECT_FLOAT_EQ(m.composition_x, XOf(m.layout, 1));
    EXPECT_EQ(m.selection_width, 0.0f);

    // 変換していなければ、変換の左端はキャレット。
    const auto plain = Measure({ .query = L"ab", .caret_pos = 1 }, kWidth);
    EXPECT_FLOAT_EQ(plain.composition_x, plain.caret_x);
}

// 欄の右端で長く変換すると、変換の末尾 (キャレット) が見えるよう文字列をずらし、変換の左端も同じだけ左へ動く。
TEST_F(SearchInputTest, LongCompositionScrollsItsStartLeft)
{
    constexpr float kNarrow = 100.0f;
    const std::wstring query(30, L'W');
    const auto before = Measure({ .query = query }, kNarrow);
    const float start_before = before.composition_x - before.scroll_x;

    const auto composing = MeasureSearchInput(text_layouts_, fmt_.Get(), { .query = query, .ime_composition = std::wstring(10, L'W') }, kNarrow, before.scroll_x);
    EXPECT_FLOAT_EQ(composing.composition_x, XOf(composing.layout, static_cast<int>(query.size())));
    EXPECT_LE(composing.caret_x - composing.scroll_x, kNarrow);
    EXPECT_LT(composing.composition_x - composing.scroll_x, start_before - 50.0f);
}

// 文字列と幅が同じ間はレイアウトを作り直さない。IME の合成中は下線の範囲もキーなので、同じ文字列の確定後とは別になる。
TEST_F(SearchInputTest, ReusesLayoutWhileTextAndWidthUnchanged)
{
    auto* const first = Measure({ .query = L"abc" }, kWidth).layout;
    EXPECT_EQ(Measure({ .query = L"abc", .caret_pos = 1 }, kWidth).layout, first);
    EXPECT_NE(Measure({ .query = L"abc" }, kWidth + 10.0f).layout, first);

    auto* const plain = Measure({ .query = L"ab" }, kWidth).layout;
    auto* const composing = Measure({ .query = L"a", .ime_composition = L"b", .caret_pos = 1 }, kWidth).layout;
    EXPECT_NE(composing, plain);
    EXPECT_EQ(Measure({ .query = L"a", .ime_composition = L"b", .caret_pos = 1 }, kWidth).layout, composing);
}

// 欄に収まらない文字列は、キャレットが欄の外に出るときだけずらす。キャレットが見えている間は前のずらし量を保つ。
TEST_F(SearchInputTest, LongQueryScrollsOnlyToKeepCaretVisible)
{
    constexpr float kNarrow = 100.0f;
    const std::wstring query(80, L'W');
    const auto end = Measure({ .query = query }, kNarrow);
    ASSERT_NE(end.layout, nullptr);
    ASSERT_GT(end.caret_x, kNarrow);
    // 末尾のキャレットは欄の右端に見え、それより左へはずらさない。
    EXPECT_GT(end.scroll_x, 0.0f);
    EXPECT_LE(end.caret_x - end.scroll_x, kNarrow);
    EXPECT_GT(end.caret_x - end.scroll_x, kNarrow - 5.0f);

    // 見えている範囲でキャレットを動かしても文字列は動かない。
    const int visible_pos = static_cast<int>(query.size()) - 3;
    const auto still = MeasureSearchInput(text_layouts_, fmt_.Get(), { .query = query, .caret_pos = visible_pos }, kNarrow, end.scroll_x);
    EXPECT_FLOAT_EQ(still.scroll_x, end.scroll_x);

    // 左端より前へ動かすと、キャレットが左端に来るまで戻す。
    const auto head = MeasureSearchInput(text_layouts_, fmt_.Get(), { .query = query, .caret_pos = 10 }, kNarrow, end.scroll_x);
    EXPECT_FLOAT_EQ(head.scroll_x, XOf(head.layout, 10));
    EXPECT_FLOAT_EQ(MeasureSearchInput(text_layouts_, fmt_.Get(), { .query = query, .caret_pos = 0 }, kNarrow, end.scroll_x).scroll_x, 0.0f);

    // 収まる文字列は前のずらし量があってもずらさない (消して短くなったとき)。
    EXPECT_FLOAT_EQ(MeasureSearchInput(text_layouts_, fmt_.Get(), { .query = L"abc" }, kNarrow, end.scroll_x).scroll_x, 0.0f);
}

// ずらした文字列・選択範囲・キャレットは同じ量だけ左へ動かし、文字の領域で切り取って件数やボタンに重ねない。
TEST_F(SearchInputTest, ScrolledInputIsClippedToTextArea)
{
    const auto sbl = ComputeSearchBarLayout(kPane, true);
    const std::wstring query(120, L'W');
    const SearchBarRenderState sb{ .query = query, .total_matches = 1, .caret_pos = 118, .selection_start = 116, .visible = true, .caret_visible = true };
    const auto m = Measure(sb, sbl.text_width());
    ASSERT_GT(m.scroll_x, 0.0f);
    ASSERT_GT(m.selection_width, 0.0f);

    DrawCommandList cmds;
    overlay::EmitSearchBar({ cmds, text_layouts_ }, nullptr, nullptr, sbl, sb, m);
    const auto at = [&](auto pred) { return std::ranges::find_if(cmds, pred); };
    const auto push = at([](const DrawCommand& c) { return std::holds_alternative<PushClipCmd>(c); });
    const auto pop = at([](const DrawCommand& c) { return std::holds_alternative<PopClipCmd>(c); });
    const auto sel = at([](const DrawCommand& c) {
        const auto* f = std::get_if<FillRectCmd>(&c);
        return f && f->brush_id == BrushId::Selection;
    });
    const auto text = at([&](const DrawCommand& c) {
        const auto* t = std::get_if<DrawTextLayoutCmd>(&c);
        return t && t->layout == m.layout;
    });
    const auto caret = at([](const DrawCommand& c) { return std::holds_alternative<DrawLineCmd>(c) && std::get<DrawLineCmd>(c).brush_id == BrushId::SearchInputText; });
    ASSERT_NE(push, cmds.end());
    ASSERT_NE(pop, cmds.end());
    for (const auto it : { sel, text, caret }) {
        ASSERT_NE(it, cmds.end());
        EXPECT_LT(push, it);
        EXPECT_LT(it, pop);
    }

    const auto& clip = std::get<PushClipCmd>(*push).rect;
    EXPECT_FLOAT_EQ(clip.left, sbl.text_left());
    EXPECT_FLOAT_EQ(clip.right, sbl.text_right());
    const float origin = sbl.text_left() - m.scroll_x;
    EXPECT_FLOAT_EQ(std::get<DrawTextLayoutCmd>(*text).origin.x, origin);
    EXPECT_FLOAT_EQ(std::get<FillRectCmd>(*sel).rect.left, origin + m.selection_x);
    const float caret_x = std::get<DrawLineCmd>(*caret).p0.x;
    EXPECT_FLOAT_EQ(caret_x, origin + m.caret_x + 1.0f);
    EXPECT_LT(caret_x, sbl.text_right());
    EXPECT_GT(caret_x, sbl.text_left());
}

TEST_F(SearchInputTest, HitTestFindsNearestBoundary)
{
    const auto m = Measure({ .query = L"abc" }, kWidth);
    ASSERT_NE(m.layout, nullptr);
    EXPECT_EQ(HitTest(L"abc", 0.0f, kWidth), 0);
    EXPECT_EQ(HitTest(L"abc", XOf(m.layout, 2) + 0.5f, kWidth), 2);
    EXPECT_EQ(HitTest(L"abc", 1000.0f, kWidth), 3);
    EXPECT_EQ(HitTest(L"", 10.0f, kWidth), 0);
    // 表示中のレイアウトと違う文字列でも測れる。
    EXPECT_EQ(HitTest(L"abcdef", 1000.0f, kWidth), 6);
}

// 件数は「今の番号 / 全件」、見つからなければ 0。初めての検索の途中 (-1) とクエリが空のときは出さない。
TEST_F(SearchInputTest, MatchCountShowsCurrentOfTotal)
{
    using Texts = std::vector<std::wstring>;
    EXPECT_EQ(BarTexts({ .query = L"a", .current_match = 1, .total_matches = 5, .visible = true }), (Texts{ L"2 / 5", L"Aa" }));
    // 上限で打ち切ったら、全件はもっと多いと分かるように「+」を付ける。
    EXPECT_EQ(BarTexts({ .query = L"a", .current_match = 1, .total_matches = 5, .matches_truncated = true, .visible = true }), (Texts{ L"2 / 5+", L"Aa" }));
    EXPECT_EQ(BarTexts({ .query = L"a", .total_matches = 0, .visible = true }), (Texts{ L"0", L"Aa" }));
    EXPECT_EQ(BarTexts({ .query = L"a", .total_matches = -1, .visible = true }), (Texts{ L"Aa" }));
    EXPECT_EQ(BarTexts({ .total_matches = 5, .visible = true }), (Texts{ L"Aa" }));
}

// 件数の欄は、上限まで集めて打ち切ったいちばん長い件数も収める (はみ出すと前後のボタンに重なる)。
TEST_F(SearchInputTest, WidestMatchCountFitsCountArea)
{
    const auto fmt = CreateThemeFormat(SEARCH_COUNT_FONT_SIZE);
    ASSERT_NE(fmt, nullptr);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    const std::wstring widest = std::format(L"{} / {}+", SearchState::MAX_MATCHES, SearchState::MAX_MATCHES);
    auto* const layout = text_layouts_.Get(fmt.Get(), widest, { SEARCH_MATCH_COUNT_WIDTH, SEARCH_BAR_HEIGHT });
    ASSERT_NE(layout, nullptr);
    DWRITE_TEXT_METRICS m{};
    ASSERT_HRESULT_SUCCEEDED(layout->GetMetrics(&m));
    EXPECT_LE(m.widthIncludingTrailingWhitespace, SEARCH_MATCH_COUNT_WIDTH);
}

TEST_F(SearchInputTest, TocRowsDrawHeadingText)
{
    const Theme theme = GetLightTheme();
    const auto nodes = ParseNodes("# A\n\n## B");
    const std::vector<TocEntry> toc{ { 0 }, { 1 } };
    const SidePaneState sp = TocOnlySidePane(kPane, 24.0f, toc, nodes);
    chrome::SidePaneFormats fmts;
    fmts.toc_item = fmt_.Get();
    DrawCommandList cmds;
    chrome::EmitSidePanes({ cmds, text_layouts_ }, fmts, theme, sp);
    EXPECT_EQ(TextsOf(cmds), (std::vector<std::wstring>{ L"A", L"B" }));
}

// 一覧の項目にだけフォントを明示する。ペインの見出しは UI のロケールなので、本文の対応を掛けない。
TEST_F(SearchInputTest, PaneItemFontsApplyToItemsButNotHeader)
{
    const FallbackFontMap& fonts = measurer_.BodyFonts();
    const wchar_t* const family = fonts.FamilyFor(L'漢');
    if (!family) {
        GTEST_SKIP() << "この環境には漢字のフォールバック先が無い";
    }

    const auto nodes = ParseNodes("# 漢字");
    const std::vector<TocEntry> toc{ { 0 } };
    const SidePaneState sp = TocOnlySidePane(kPane, 24.0f, toc, nodes);
    const auto header_fmt = CreateThemeFormat(13.0f);
    chrome::SidePaneFormats fmts;
    fmts.header = header_fmt.Get();
    fmts.toc_item = fmt_.Get();
    fmts.item_fonts = &fonts;
    DrawCommandList cmds;
    chrome::EmitSidePanes({ cmds, text_layouts_ }, fmts, theme_, sp);

    std::vector<std::wstring> names;
    for (const auto& text : CollectCmds<DrawTextLayoutCmd>(cmds)) {
        wchar_t name[LF_FACESIZE]{};
        text.layout->GetFontFamilyName(0, name, LF_FACESIZE);
        names.emplace_back(name);
    }
    EXPECT_EQ(names, (std::vector<std::wstring>{ theme_.font_family, family }));
}

// 測った選択範囲を、文字列より先に、文字列の左端からの位置に塗る。
TEST_F(SearchInputTest, SelectionIsPaintedBeforeText)
{
    const SearchBarRenderState sb{ .query = L"abc", .total_matches = 1, .caret_pos = 2, .selection_start = 0, .visible = true };
    const auto sbl = ComputeSearchBarLayout(kPane, true);
    const auto m = Measure(sb, sbl.text_width());
    ASSERT_GT(m.selection_width, 0.0f);

    DrawCommandList cmds;
    overlay::EmitSearchBar({ cmds, text_layouts_ }, nullptr, nullptr, sbl, sb, m);
    const auto sel = std::ranges::find_if(cmds, [](const DrawCommand& c) {
        const auto* f = std::get_if<FillRectCmd>(&c);
        return f && f->brush_id == BrushId::Selection;
    });
    const auto text = std::ranges::find_if(cmds, [&](const DrawCommand& c) {
        const auto* t = std::get_if<DrawTextLayoutCmd>(&c);
        return t && t->layout == m.layout;
    });
    ASSERT_NE(sel, cmds.end());
    ASSERT_NE(text, cmds.end());
    EXPECT_LT(sel, text);

    const auto& sel_rect = std::get<FillRectCmd>(*sel).rect;
    EXPECT_FLOAT_EQ(sel_rect.left, sbl.text_left() + m.selection_x);
    EXPECT_FLOAT_EQ(sel_rect.right, sbl.text_left() + m.selection_x + m.selection_width);
    EXPECT_GT(sel_rect.top, sbl.input_rect.top);
    EXPECT_LT(sel_rect.bottom, sbl.input_rect.bottom);
    const auto& text_cmd = std::get<DrawTextLayoutCmd>(*text);
    EXPECT_FLOAT_EQ(text_cmd.origin.x, sbl.text_left());
    EXPECT_FLOAT_EQ(text_cmd.origin.y, sbl.input_rect.top);
}
