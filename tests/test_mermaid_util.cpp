#include <gtest/gtest.h>
#include "mermaid_util.h"
#include "parser.h"
#include "test_nodes.h"
#include <algorithm>
#include <vector>

using namespace std::literals;

TEST(SanitizeErrorMessage, CollapsesTrimsAndTruncates)
{
    struct Case {
        std::wstring_view msg;
        size_t max_len;
        std::wstring_view expected;
    };
    constexpr Case kCases[] = {
        { L""sv, 100, L""sv },
        { L"simple error"sv, 100, L"simple error"sv },
        { L"Parse error on line 2:\n\n----^\t got 'X'"sv, 100, L"Parse error on line 2: ----^ got 'X'"sv },
        // mermaid の文言に入る制御文字も豆腐表示にせず空白に潰す
        { L"got\x0b\x1bhere"sv, 100, L"got here"sv },
        { L"  \n boom \n "sv, 100, L"boom"sv },
        { L" \n\t "sv, 100, L""sv },
        { L"abcdefghij"sv, 5, L"abcd…"sv },
        { L"abcde"sv, 5, L"abcde"sv },
        // max_len 到達後の残りが空白のみなら実質切り詰め無しで省略記号を付けない
        { L"abcde \n\t "sv, 5, L"abcde"sv },
        // 切る位置がサロゲートペアの後半なら、前半だけを残さずペアごと省く (U+1F600)
        { L"abc\xD83D\xDE00xyz"sv, 5, L"abc…"sv },
        { L"abcd\xD83D\xDE00xyz"sv, 5, L"abcd…"sv },
        { L"ab\xD83D\xDE00xyz"sv, 5, L"ab\xD83D\xDE00…"sv },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(::testing::PrintToString(std::wstring{ c.msg }) + " max_len=" + std::to_string(c.max_len));
        EXPECT_EQ(mermaid_util::SanitizeErrorMessage(c.msg, c.max_len), c.expected);
    }
}

namespace {

Node ParseSingleCodeBlock(std::string_view md)
{
    auto nodes = ParseNodes(md);
    EXPECT_EQ(nodes.size(), 1u);
    return std::move(nodes.front());
}

uint64_t RequestHash(const Node& node, bool dark_mode)
{
    return mermaid_util::DiagramRequestHash(node.GetText(), dark_mode);
}

} // namespace

TEST(DiagramRequestHash, DependsOnTextAndTheme)
{
    const auto a = ParseSingleCodeBlock("```mermaid\ngraph TD; A-->B\n```");
    const auto b = ParseSingleCodeBlock("```mermaid\ngraph TD; A-->C\n```");
    const uint64_t base = RequestHash(a, false);

    EXPECT_NE(RequestHash(b, false), base);
    EXPECT_NE(RequestHash(a, true), base);
    EXPECT_EQ(RequestHash(a, false), base);
}

// 幅の上限に収まる図の大きさはそのまま。収まらない図は幅を上限に合わせ、ブラウザのレイアウトと同じく 1/64 px に切り捨てて
// から切り上げる (保存・コピーの画像の大きさ)。
TEST(FittedDiagramSize, KeepsFittingSizeAndFloorsShrunkSizeTo64ths)
{
    const mermaid_util::DiagramDrawing drawing{ .width = 837.0f, .height = 520.0f };
    for (const float fits : { 837.0f, 900.0f, 0.0f }) {
        const auto size = mermaid_util::FittedDiagramSize(drawing, fits);
        EXPECT_EQ(size.width, 837.0f) << fits;
        EXPECT_EQ(size.height, 520.0f) << fits;
    }
    // 520 * 800 / 837 = 497.013 → 497 (切り上げるだけだと 498)。
    const auto shrunk = mermaid_util::FittedDiagramSize(drawing, 800.0f);
    EXPECT_EQ(shrunk.width, 800.0f);
    EXPECT_EQ(shrunk.height, 497.0f);
    const auto fractional = mermaid_util::FittedDiagramSize(drawing, 413.5f);
    EXPECT_EQ(fractional.width, 414.0f);
    EXPECT_EQ(fractional.height, 257.0f);
}
