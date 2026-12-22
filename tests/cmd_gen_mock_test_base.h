#pragma once
// MockTextMeasurer + LayoutEngine + GenerateMdPane のフィクスチャ基底。IDWriteTextLayout の要らない
// コマンド生成テスト用で、DirectWrite 経路を踏むテストは dwrite_test_base.h を使う。
#include <gtest/gtest.h>
#include "command_generator.h"
#include "draw_cmd_test_util.h"
#include "draw_command.h"
#include "mock_text_measurer.h"
#include <string_view>
#include <utility>
#include <vector>

class CmdGenMockTestBase : public MockLayoutTestBase {
protected:
    LayoutCache cache_;
    std::vector<Node> nodes_;

    static constexpr float kViewportW = 800.0f;

    void Parse(std::string_view md)
    {
        auto [nodes, cache] = ParseAndLayout(md, kViewportW);
        nodes_ = std::move(nodes);
        cache_ = std::move(cache);
    }

    static constexpr PaneRect kDefaultPane{ 0, 0, kViewportW, 2000.0f };

    // nodes_ / cache_ を描いたコマンド。
    DrawCommandList Draw(const PaneRect& pane = kDefaultPane, double scroll_y = 0.0, float dpi = 1.0f)
    {
        DrawCommandList cmds;
        GenerateMdPaneWithoutText(cmds, theme_, { .nodes = nodes_, .cache = cache_, .selection = TextSelection{}, .md_pane_rect = pane, .scroll_y = scroll_y }, dpi);
        return cmds;
    }

    // 呼び出し後も nodes_ / cache_ で期待値を組み立てられる。
    DrawCommandList Generate(std::string_view md, const PaneRect& pane = kDefaultPane, double scroll_y = 0.0, float dpi = 1.0f)
    {
        Parse(md);
        return Draw(pane, scroll_y, dpi);
    }
};
