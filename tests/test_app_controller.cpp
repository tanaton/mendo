#include <gtest/gtest.h>
#include "app_controller.h"
#include "document_test_helpers.h"
#include "layout_computer.h"
#include "mermaid_util.h"
#include "reducer_harness.h"
#include "test_helpers.h"
#include "tooltip.h"
#include <optional>
#include <utility>
#include <vector>
#include <windows.h>

namespace {

// 同じ alternative であることに加え、payload を持つものは中身まで比較する。nullopt は割り当ての無いキー。
void ExpectSameBinding(const std::optional<AppBinding>& actual_opt, const std::optional<AppBinding>& expected_opt)
{
    ASSERT_EQ(actual_opt.has_value(), expected_opt.has_value());
    if (!expected_opt) {
        return;
    }
    ASSERT_EQ(actual_opt->index(), expected_opt->index());
    if (const auto* command = std::get_if<AppCommand>(&*expected_opt)) {
        EXPECT_EQ(std::get<AppCommand>(*actual_opt), *command);
        return;
    }
    const AppAction& actual = std::get<AppAction>(*actual_opt);
    const AppAction& expected = std::get<AppAction>(*expected_opt);
    ASSERT_EQ(actual.index(), expected.index());
    if (const auto* step = std::get_if<SearchStepAction>(&expected)) {
        EXPECT_EQ(std::get<SearchStepAction>(actual).forward, step->forward);
    }
    if (const auto* nav = std::get_if<NavigateHistoryAction>(&expected)) {
        EXPECT_EQ(std::get<NavigateHistoryAction>(actual).forward, nav->forward);
    }
    if (const auto* scroll = std::get_if<KeyScrollAction>(&expected)) {
        EXPECT_EQ(std::get<KeyScrollAction>(actual).type, scroll->type);
    }
    if (const auto* toggle = std::get_if<TogglePaneAction>(&expected)) {
        EXPECT_EQ(std::get<TogglePaneAction>(actual).target, toggle->target);
    }
    if (const auto* zoom = std::get_if<ZoomAction>(&expected)) {
        EXPECT_EQ(std::get<ZoomAction>(actual).direction, zoom->direction);
        EXPECT_EQ(std::get<ZoomAction>(actual).steps, zoom->steps);
        EXPECT_EQ(std::get<ZoomAction>(actual).pane, zoom->pane);
    }
}

struct KeyCase {
    const char* name;
    KeyDownEvent ev;
    std::optional<AppBinding> expected;
};

} // namespace

TEST(AppControllerTest, HandleKeyDown)
{
    const KeyCase kCases[] = {
        { "Up", { .key = VK_UP }, KeyScrollAction{ ScrollType::LineUp } },
        { "Down", { .key = VK_DOWN }, KeyScrollAction{ ScrollType::LineDown } },
        { "PageUp", { .key = VK_PRIOR }, KeyScrollAction{ ScrollType::PageUp } },
        { "PageDown", { .key = VK_NEXT }, KeyScrollAction{ ScrollType::PageDown } },
        { "Home", { .key = VK_HOME }, KeyScrollAction{ ScrollType::Home } },
        { "End", { .key = VK_END }, KeyScrollAction{ ScrollType::End } },
        { "Ctrl+Home", { .key = VK_HOME, .ctrl = true }, KeyScrollAction{ ScrollType::Home } },
        { "Ctrl+End", { .key = VK_END, .ctrl = true }, KeyScrollAction{ ScrollType::End } },
        { "Space", { .key = VK_SPACE }, KeyScrollAction{ ScrollType::PageDown } },
        { "Shift+Space", { .key = VK_SPACE, .shift = true }, KeyScrollAction{ ScrollType::PageUp } },

        { "F1", { .key = VK_F1 }, ShowHelpAction{} },
        { "F5", { .key = VK_F5 }, AppCommand::Reload },
        { "Escape", { .key = VK_ESCAPE }, ClearSelectionAction{} },

        { "Ctrl+C", { .key = 'C', .ctrl = true }, AppCommand::Copy },
        { "Ctrl+Shift+C", { .key = 'C', .ctrl = true, .shift = true }, AppCommand::CopyFormatted },
        { "Ctrl+Insert", { .key = VK_INSERT, .ctrl = true }, AppCommand::Copy },
        { "Ctrl+Shift+Insert", { .key = VK_INSERT, .ctrl = true, .shift = true }, std::nullopt },
        { "Ctrl+A", { .key = 'A', .ctrl = true }, SelectAllAction{} },
        { "Ctrl+O", { .key = 'O', .ctrl = true }, AppCommand::OpenFile },
        { "Ctrl+N", { .key = 'N', .ctrl = true }, AppCommand::NewWindow },
        { "Ctrl+N repeat", { .key = 'N', .ctrl = true, .repeat = true }, std::nullopt },
        { "N without Ctrl", { .key = 'N' }, std::nullopt },
        { "Ctrl+1", { .key = '1', .ctrl = true }, TogglePaneAction{ PaneTarget::File } },
        { "Ctrl+2", { .key = '2', .ctrl = true }, TogglePaneAction{ PaneTarget::Toc } },
        { "Ctrl+Plus", { .key = VK_OEM_PLUS, .ctrl = true }, ZoomAction{ ZoomDirection::In } },
        { "Ctrl+NumpadPlus", { .key = VK_ADD, .ctrl = true }, ZoomAction{ ZoomDirection::In } },
        { "Ctrl+Minus", { .key = VK_OEM_MINUS, .ctrl = true }, ZoomAction{ ZoomDirection::Out } },
        { "Ctrl+NumpadMinus", { .key = VK_SUBTRACT, .ctrl = true }, ZoomAction{ ZoomDirection::Out } },
        { "Ctrl+0", { .key = '0', .ctrl = true }, ZoomAction{ ZoomDirection::Reset } },
        { "Ctrl+Numpad0", { .key = VK_NUMPAD0, .ctrl = true }, ZoomAction{ ZoomDirection::Reset } },

        { "Z", { .key = 'Z' }, std::nullopt },
        { "C without Ctrl", { .key = 'C' }, std::nullopt },
        { "Ctrl+Z", { .key = 'Z', .ctrl = true }, std::nullopt },

        { "Alt+Left", { .key = VK_LEFT, .alt = true }, NavigateHistoryAction{ .forward = false } },
        { "Alt+Right", { .key = VK_RIGHT, .alt = true }, NavigateHistoryAction{ .forward = true } },
        { "Alt+Up", { .key = VK_UP, .alt = true }, std::nullopt },
        // Ctrl+Alt (AltGr) には何も割り当てない
        { "Ctrl+Alt+Left", { .key = VK_LEFT, .ctrl = true, .alt = true }, std::nullopt },
        { "AltGr+0", { .key = '0', .ctrl = true, .alt = true }, std::nullopt },
        { "AltGr+Plus", { .key = VK_OEM_PLUS, .ctrl = true, .alt = true }, std::nullopt },
        { "AltGr+F", { .key = 'F', .ctrl = true, .alt = true }, std::nullopt },

        { "F3", { .key = VK_F3 }, SearchStepAction{ .forward = true } },
        { "Shift+F3", { .key = VK_F3, .shift = true }, SearchStepAction{ .forward = false } },
        { "Ctrl+F", { .key = 'F', .ctrl = true }, OpenSearchBarAction{} },
        { "Ctrl+G", { .key = 'G', .ctrl = true }, SearchStepAction{ .forward = true } },
        { "Ctrl+Shift+G", { .key = 'G', .ctrl = true, .shift = true }, SearchStepAction{ .forward = false } },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        ExpectSameBinding(app_controller::HandleKeyDown(c.ev), c.expected);
    }
}

// タイトルバーのボタンはキーと同じ割り当てにする。ウィンドウの操作と設定ダイアログは App が直接行う。
TEST(AppControllerTest, TitleBarClickBinding)
{
    struct Case {
        TitleBarHitZone zone;
        std::optional<AppBinding> expected;
    };
    const Case kCases[]{
        { TitleBarHitZone::OpenFile, AppCommand::OpenFile },
        { TitleBarHitZone::Help, ShowHelpAction{} },
        { TitleBarHitZone::Search, OpenSearchBarAction{} },
        { TitleBarHitZone::ThemeToggle, AppCommand::ToggleDarkMode },
        { TitleBarHitZone::FileToggle, TogglePaneAction{ PaneTarget::File } },
        { TitleBarHitZone::TocToggle, TogglePaneAction{ PaneTarget::Toc } },
        { TitleBarHitZone::Settings, std::nullopt },
        { TitleBarHitZone::Minimize, std::nullopt },
        { TitleBarHitZone::Maximize, std::nullopt },
        { TitleBarHitZone::Close, std::nullopt },
        { TitleBarHitZone::Caption, std::nullopt },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(static_cast<int>(c.zone));
        ExpectSameBinding(app_controller::TitleBarClickBinding(c.zone), c.expected);
    }
}

TEST(AppControllerTest, HandleSearchEditKeyDown)
{
    // nullopt は入力欄 (EDIT) に処理させるキー。
    const KeyCase kCases[] = {
        { "Enter", { .key = VK_RETURN }, SearchStepAction{ .forward = true } },
        { "Shift+Enter", { .key = VK_RETURN, .shift = true }, SearchStepAction{ .forward = false } },
        { "Ctrl+A", { .key = 'A', .ctrl = true }, AppCommand::SearchSelectAll },

        { "Left", { .key = VK_LEFT }, std::nullopt },
        { "Shift+Right", { .key = VK_RIGHT, .shift = true }, std::nullopt },
        { "Ctrl+Left", { .key = VK_LEFT, .ctrl = true }, std::nullopt },
        { "Home", { .key = VK_HOME }, std::nullopt },
        { "Ctrl+Home", { .key = VK_HOME, .ctrl = true }, std::nullopt },
        { "Space", { .key = VK_SPACE }, std::nullopt },
        { "End", { .key = VK_END }, std::nullopt },
        { "Backspace", { .key = VK_BACK }, std::nullopt },
        { "Delete", { .key = VK_DELETE }, std::nullopt },
        { "Shift+Insert", { .key = VK_INSERT, .shift = true }, std::nullopt },
        { "Ctrl+Shift+Insert", { .key = VK_INSERT, .ctrl = true, .shift = true }, std::nullopt },
        { "Ctrl+V", { .key = 'V', .ctrl = true }, std::nullopt },
        { "Ctrl+X", { .key = 'X', .ctrl = true }, std::nullopt },
        { "Ctrl+Z", { .key = 'Z', .ctrl = true }, std::nullopt },
        { "Letter", { .key = 'Z' }, std::nullopt },
        { "IME", { .key = VK_PROCESSKEY }, std::nullopt },
        { "AltGr+0", { .key = '0', .ctrl = true, .alt = true }, std::nullopt },
        { "AltGr+Q", { .key = 'Q', .ctrl = true, .alt = true }, std::nullopt },

        // 本体と同じ割り当て。
        { "Escape", { .key = VK_ESCAPE }, ClearSelectionAction{} },
        { "Ctrl+F", { .key = 'F', .ctrl = true }, OpenSearchBarAction{} },
        { "F3", { .key = VK_F3 }, SearchStepAction{ .forward = true } },
        { "Ctrl+Shift+G", { .key = 'G', .ctrl = true, .shift = true }, SearchStepAction{ .forward = false } },
        { "F5", { .key = VK_F5 }, AppCommand::Reload },
        { "Ctrl+O", { .key = 'O', .ctrl = true }, AppCommand::OpenFile },
        { "Ctrl+N", { .key = 'N', .ctrl = true }, AppCommand::NewWindow },
        { "Down", { .key = VK_DOWN }, KeyScrollAction{ ScrollType::LineDown } },
        { "PageUp", { .key = VK_PRIOR }, KeyScrollAction{ ScrollType::PageUp } },
        { "Alt+Left", { .key = VK_LEFT, .alt = true }, NavigateHistoryAction{ .forward = false } },
        { "Alt+Right", { .key = VK_RIGHT, .alt = true }, NavigateHistoryAction{ .forward = true } },
    };
    for (const bool search_has_selection : { false, true }) {
        for (const auto& c : kCases) {
            SCOPED_TRACE(testing::Message() << c.name << " search_has_selection=" << search_has_selection);
            ExpectSameBinding(app_controller::HandleSearchEditKeyDown(c.ev, search_has_selection), c.expected);
        }
    }
}

// コピーは、欄に選択があれば欄に、無ければ本文に回す (issue #483)。
TEST(AppControllerTest, HandleSearchEditKeyDown_Copy)
{
    // 欄に選択が無いときの割り当て。選択があれば、どれも欄 (nullopt)。
    const KeyCase kCases[] = {
        { "Ctrl+C", { .key = 'C', .ctrl = true }, AppCommand::Copy },
        { "Ctrl+Shift+C", { .key = 'C', .ctrl = true, .shift = true }, AppCommand::CopyFormatted },
        { "Ctrl+Insert", { .key = VK_INSERT, .ctrl = true }, AppCommand::Copy },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        ExpectSameBinding(app_controller::HandleSearchEditKeyDown(c.ev, false), c.expected);
        ExpectSameBinding(app_controller::HandleSearchEditKeyDown(c.ev, true), std::nullopt);
    }
}

// 新しいウィンドウに渡す引数。開く先が無ければ表示中の文書、ヘルプのようにファイルが無ければファイル一覧のフォルダを渡す。
// リンクの Ctrl+クリック・中クリックは、見出しも --anchor で渡す。
TEST(AppControllerTest, NewWindowArgs)
{
    using Args = std::vector<std::wstring_view>;
    struct Case {
        const char* name;
        std::wstring_view doc_path;
        std::wstring_view pane_dir;
        std::wstring_view path;
        std::wstring_view anchor;
        Args expected;
    };
    const Case kCases[] = {
        { "ExplicitPath", L"C:\\docs\\a.md", L"C:\\pane", L"C:\\docs\\b.md", L"", { L"C:\\docs\\b.md" } },
        { "CurrentFile", L"C:\\docs\\a.md", L"C:\\pane", L"", L"", { L"C:\\docs\\a.md" } },
        { "HelpUsesPaneDirectory", HELP_PATH, L"C:\\pane", L"", L"", { L"C:\\pane" } },
        { "NoFileUsesPaneDirectory", L"", L"C:\\pane", L"", L"", { L"C:\\pane" } },
        // 開くものが無ければ引数なしで起動する。
        { "NothingToOpen", L"", L"", L"", L"", {} },
        { "LinkToOtherFile", L"C:\\docs\\a.md", L"C:\\pane", L"C:\\docs\\b.md", L"使い方", { L"C:\\docs\\b.md", L"--anchor", L"使い方" } },
        // 表示中の文書の見出しへのリンク。
        { "LinkToHeading", L"C:\\docs\\a.md", L"C:\\pane", L"C:\\docs\\a.md", L"usage", { L"C:\\docs\\a.md", L"--anchor", L"usage" } },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        AppState state;
        state.file_explorer.SetDirectory(c.pane_dir);
        SetDocument(state, "Hello", c.doc_path);
        EXPECT_EQ(app_controller::NewWindowArgs(state, c.path, c.anchor), c.expected);
    }
}

// ============================================================
// ポインタの判定 (ResolvePointerHover / Resolve*Hit)
// ============================================================

namespace {

// 本番と同じく、タイトルバーの下にファイル・目次・本文の順で並べる。
class PointerHitTest : public ::testing::Test {
protected:
    static constexpr float kTop = TitleBar::BASE_HEIGHT;
    static constexpr float kPaneHeight = 400.0f;

    PointerHitTest() : h_({ .markdown = md_, .md_height = kPaneHeight }), layout_(ComputePaneLayout(h_.state)) {}

    app_controller::PointerHoverResult Hover(float x, float y) const
    {
        return app_controller::ResolvePointerHover(h_.state, layout_, static_cast<int>(x), static_cast<int>(y), false);
    }
    app_controller::MdPaneHit ResolveMd(float x, float y) const
    {
        const auto ctx = app_controller::MakeMdPaneHitContext(h_.state, layout_, { x, y });
        return app_controller::ResolveMdPaneHit(h_.state, ctx, layout_, x, y);
    }
    int FirstCodeBlock() const
    {
        return FindFirstNodeIndexByType(h_.state.document.doc.GetNodes(), NodeType::CodeBlock);
    }
    // 本文のノード i の中ほど (画面の DIP)。scroll_y は 0。
    float NodeMidY(int i) const
    {
        return layout_.md_rect.y + static_cast<float>(h_.state.document.layout_cache.Top(static_cast<size_t>(i))) + ReducerHarness::kNodeHeight / 2.0f;
    }

    std::string md_ = MakeHarnessMarkdown(20);
    ReducerHarness h_;
    PaneLayout layout_;
};

} // namespace

TEST_F(PointerHitTest, SplittersShowResizeCursor)
{
    EXPECT_EQ(Hover(152.0f, 200.0f).cursor, app_controller::PointerCursor::SizeWE);
    EXPECT_EQ(Hover(306.0f, 200.0f).cursor, app_controller::PointerCursor::SizeWE);
}

TEST_F(PointerHitTest, TocPaneHeaderButtonAndItem)
{
    const auto toc = std::to_underlying(PaneTarget::Toc);
    const float header_h = h_.theme.pane_header_height;
    const auto close = PaneHeaderButtonRect(layout_.toc_rect.width, header_h, PaneHeaderButton::Close);
    const auto [close_cx, close_cy] = RectCenter(close);
    const auto on_close = Hover(layout_.toc_rect.x + close_cx, kTop + close_cy);
    EXPECT_EQ(on_close.hover.side_button[toc], PaneHeaderButton::Close);
    EXPECT_EQ(on_close.cursor, app_controller::PointerCursor::Hand);
    EXPECT_EQ(on_close.hover.tooltip.target.zone, TooltipTarget::Zone::TocPaneButton);

    const auto on_item = Hover(layout_.toc_rect.x + 20.0f, kTop + header_h + h_.theme.pane_item_height * 1.5f);
    EXPECT_EQ(on_item.hover.side_index[toc], 1);
    EXPECT_EQ(on_item.hover.side_button[toc], PaneHeaderButton::None);
    EXPECT_EQ(on_item.cursor, app_controller::PointerCursor::Arrow);
    EXPECT_EQ(on_item.hover.tooltip.target, (TooltipTarget{ TooltipTarget::Zone::TocPaneItem, 1 }));
    EXPECT_FALSE(on_item.hover.tooltip.text.empty());
    // 他のペインのホバーは既定値のまま返して解除させる。
    EXPECT_EQ(on_item.hover.side_index[std::to_underlying(PaneTarget::File)], -1);
    EXPECT_EQ(on_item.hover.h_block, -1);
}

TEST(AppControllerTest, SelectionScrollStepGrowsOutsideVisibleRange)
{
    constexpr PaneRect visible{ .x = 0.0f, .y = 32.0f, .width = 400.0f, .height = 500.0f };
    EXPECT_EQ(app_controller::SelectionScrollStep(visible, 32.0f), 0.0f);
    EXPECT_EQ(app_controller::SelectionScrollStep(visible, 529.0f), 0.0f);
    EXPECT_LT(app_controller::SelectionScrollStep(visible, 20.0f), 0.0f);
    // 最大化した窓では、下端の 1px 手前までしか動けない。
    EXPECT_GT(app_controller::SelectionScrollStep(visible, 531.0f), 0.0f);
    EXPECT_GT(app_controller::SelectionScrollStep(visible, 580.0f), app_controller::SelectionScrollStep(visible, 540.0f));
}

// クリックはヘッダー (ボタンの外も消費する)、スクロールバー、項目の順に見る。
TEST_F(PointerHitTest, SidePaneClickSeesScrollbarBeforeItem)
{
    const float header_h = h_.theme.pane_header_height;
    const float item_y = kTop + header_h + h_.theme.pane_item_height * 0.5f;
    const float right = layout_.toc_rect.x + layout_.toc_rect.width;
    ASSERT_TRUE(InVScrollbarHitX(right - 3.0f, right));

    const auto on_bar = app_controller::ResolveSidePaneHit(h_.state, PaneTarget::Toc, layout_, right - 3.0f, item_y);
    EXPECT_FALSE(on_bar.in_header);
    EXPECT_TRUE(on_bar.scrollbar) << "目次は 20 項目以上でペインに収まらない";
    EXPECT_EQ(on_bar.item, -1);
    const auto on_item = app_controller::ResolveSidePaneHit(h_.state, PaneTarget::Toc, layout_, layout_.toc_rect.x + 5.0f, item_y);
    EXPECT_FALSE(on_item.scrollbar);
    EXPECT_EQ(on_item.item, 0);
    // バーの上では、下の項目の強調もツールチップも出さない。
    const auto hover_bar = Hover(right - 3.0f, item_y);
    EXPECT_EQ(hover_bar.hover.side_index[std::to_underlying(PaneTarget::Toc)], -1);
    EXPECT_TRUE(hover_bar.hover.tooltip.text.empty());

    const auto in_header = app_controller::ResolveSidePaneHit(h_.state, PaneTarget::Toc, layout_, layout_.toc_rect.x + 5.0f, kTop + 2.0f);
    EXPECT_TRUE(in_header.in_header);
    EXPECT_EQ(in_header.button, PaneHeaderButton::None);
    EXPECT_FALSE(in_header.scrollbar);
    EXPECT_EQ(in_header.item, -1);
}

// スクロールした一覧のヘッダーの上では、その下に隠れた項目に当たらない (ツールチップを出さない)。
TEST_F(PointerHitTest, ScrolledSidePaneHeaderHidesItems)
{
    const auto toc = std::to_underlying(PaneTarget::Toc);
    h_.state.view.panes.SidePaneScroll(PaneTarget::Toc) = h_.theme.pane_item_height * 5.0f;
    const auto on_header = Hover(layout_.toc_rect.x + 5.0f, kTop + 2.0f);
    EXPECT_EQ(on_header.hover.side_index[toc], -1);
    EXPECT_EQ(on_header.hover.side_button[toc], PaneHeaderButton::None);
    EXPECT_TRUE(on_header.hover.tooltip.text.empty());
}

// 横スクロールのドラッグ中は、ホバーで別のブロックのバーを出さない (ドラッグ中のバーだけを描く)。
TEST_F(PointerHitTest, BlockHScrollbarHiddenWhileDragging)
{
    const int code = FirstCodeBlock();
    ASSERT_GE(code, 0);
    const float x = layout_.md_rect.x + 100.0f;
    EXPECT_EQ(Hover(x, NodeMidY(code)).hover.h_block, code);
    EXPECT_EQ(Hover(x, NodeMidY(code)).cursor, app_controller::PointerCursor::IBeam);

    h_.state.view.drag = left_drag::BlockHScroll{ .node = code };
    EXPECT_EQ(Hover(x, NodeMidY(code)).hover.h_block, -1);
}

// 縮小表示で右の余白が狭いと、コピーボタンが本文のスクロールバーのヒット余白に掛かる。
// ボタンを優先しないと、押せるように見えるボタンでスクロールバーのドラッグが始まる。
TEST_F(PointerHitTest, OverlayButtonWinsOverScrollbarHitPadding)
{
    h_.theme.margin_right = 0.0f;
    const int code = FirstCodeBlock();
    ASSERT_GE(code, 0);
    const auto& node = h_.state.document.doc.GetNodes()[code];
    const auto& theme = h_.theme;
    const auto top = static_cast<float>(h_.state.document.layout_cache.Top(static_cast<size_t>(code)));
    D2D1_RECT_F button{};
    layout::ForEachOverlayButton(node, h_.state.document.layout_cache, static_cast<size_t>(code), layout::NodeBlockX(node, theme),
                                 layout::NodeContentWidth(node, theme, theme.ContentWidth(layout_.md_rect.width)), top, theme,
                                 [&](const D2D1_RECT_F& r, OverlayButton) { button = r; });
    const float md_right = layout_.md_rect.x + layout_.md_rect.width;
    // ボタンの中で、スクロールバーのヒット余白にも入る x。
    std::optional<float> x;
    for (float lx = button.left + 1.0f; lx < button.right; lx += 1.0f) {
        if (InVScrollbarHitX(layout_.md_rect.x + lx, md_right)) {
            x = layout_.md_rect.x + lx;
            break;
        }
    }
    ASSERT_TRUE(x.has_value()) << "ボタンがヒット余白に掛からない配置になっている";
    const float button_y = layout_.md_rect.y + RectCenter(button).y;

    EXPECT_EQ(ResolveMd(*x, button_y).kind, app_controller::MdPaneHit::Kind::OverlayButton);
    const auto hover = Hover(*x, button_y);
    EXPECT_EQ(hover.hover.overlay_button.kind, OverlayButton::CodeCopy);
    EXPECT_EQ(hover.cursor, app_controller::PointerCursor::Hand);
    EXPECT_EQ(hover.hover.tooltip.target.zone, TooltipTarget::Zone::OverlayButton);

    // ボタンの外なら、同じ x はスクロールバー。
    EXPECT_EQ(ResolveMd(*x, NodeMidY(code + 1)).kind, app_controller::MdPaneHit::Kind::Scrollbar);
    EXPECT_EQ(Hover(*x, NodeMidY(code + 1)).cursor, app_controller::PointerCursor::Arrow);
}

// 細い図ではボタンが画像の左へはみ出す。画像の外のボタンの上でも図のボタンを出したままにしないと、
// 消えたボタンの場所で手のカーソルとツールチップが出る。
TEST(PointerHover, DiagramButtonOutsideImageKeepsButtonsShown)
{
    ReducerHarness h({ .markdown = "```mermaid\ngraph TD; A\n```\n" });
    const PaneLayout layout = ComputePaneLayout(h.state);
    const int index = FindFirstNodeIndexByType(h.state.document.doc.GetNodes(), NodeType::Diagram);
    ASSERT_GE(index, 0);
    auto& cache = h.state.document.layout_cache;
    auto& diagram = cache.EnsureDiagram(static_cast<size_t>(index));
    diagram.width = 40.0f;
    diagram.height = 40.0f;
    diagram.commands = &SharedStubCommandList();
    diagram.drawing = std::make_shared<const mermaid_util::DiagramDrawing>();

    const auto& node = h.state.document.doc.GetNodes()[static_cast<size_t>(index)];
    const auto& theme = h.theme;
    const float x = layout::NodeBlockX(node, theme);
    const float w = layout::NodeContentWidth(node, theme, theme.ContentWidth(layout.md_rect.width));
    const auto top = static_cast<float>(cache.Top(static_cast<size_t>(index)));
    D2D1_RECT_F button{};
    layout::ForEachOverlayButton(node, cache, static_cast<size_t>(index), x, w, top, theme, [&](const D2D1_RECT_F& r, OverlayButton kind) {
        if (kind == OverlayButton::DiagramView) {
            button = r;
        }
    });
    ASSERT_LT(button.left, DiagramRect(diagram.width, diagram.height, x, w, top).left);

    const auto hover = app_controller::ResolvePointerHover(h.state, layout, static_cast<int>(layout.md_rect.x + button.left + 1.0f),
                                                           static_cast<int>(layout.md_rect.y + button.top + 1.0f), false);
    EXPECT_EQ(hover.hover.overlay_button.kind, OverlayButton::DiagramView);
    EXPECT_EQ(hover.hover.diagram, index);
}

TEST_F(PointerHitTest, NavButtonsComeBeforeContent)
{
    h_.state.view.nav_history.Push({ .file_path = L"prev.md" });
    const auto [x, y] = RectCenter(NavBackButtonRect(layout_.md_rect));
    EXPECT_EQ(ResolveMd(x, y).kind, app_controller::MdPaneHit::Kind::NavButton);
    const auto hover = Hover(x, y);
    EXPECT_EQ(hover.hover.nav, NavDirection::Back);
    EXPECT_EQ(hover.cursor, app_controller::PointerCursor::Hand);
}

// 検索バーを出すと、ナビボタンはその上へ移る。
TEST_F(PointerHitTest, NavButtonsMoveAboveSearchBar)
{
    h_.state.view.nav_history.Push({ .file_path = L"prev.md" });
    h_.state.search.search_state.Show();
    const auto [x, y] = RectCenter(NavBackButtonRect(AboveSearchBar(layout_.md_rect, true)));
    EXPECT_EQ(ResolveMd(x, y).kind, app_controller::MdPaneHit::Kind::NavButton);
    const auto [old_x, old_y] = RectCenter(NavBackButtonRect(layout_.md_rect));
    EXPECT_NE(ResolveMd(old_x, old_y).kind, app_controller::MdPaneHit::Kind::NavButton);
}

// 履歴が空ならナビボタンは描かないので、その位置は本文として扱う。
TEST_F(PointerHitTest, NavButtonsIgnoredWithoutHistory)
{
    const auto [x, y] = RectCenter(NavBackButtonRect(layout_.md_rect));
    EXPECT_EQ(ResolveMd(x, y).kind, app_controller::MdPaneHit::Kind::Content);
    EXPECT_EQ(Hover(x, y).hover.nav, NavDirection::None);
}

// スピナーを出している間の本文ペインは何も描かないので、リンク・ボタン・スクロールバーのどれにも当たらない。
TEST_F(PointerHitTest, LoadingMdPaneHitsNothing)
{
    h_.state.view.nav_history.Push({ .file_path = L"prev.md" });
    h_.state.view.loading_shown = true;
    const auto [nav_x, nav_y] = RectCenter(NavBackButtonRect(layout_.md_rect));
    EXPECT_EQ(ResolveMd(nav_x, nav_y).kind, app_controller::MdPaneHit::Kind::None);
    const auto hover = Hover(nav_x, nav_y);
    EXPECT_EQ(hover.hover, HoverHighlights{});
    EXPECT_TRUE(hover.hover.tooltip.target.IsEmpty());
    EXPECT_EQ(hover.cursor, app_controller::PointerCursor::Arrow);

    const float right_edge = layout_.md_rect.x + layout_.md_rect.width - 2.0f;
    EXPECT_FALSE(app_controller::IsOverMdScrollbar(h_.state, layout_, right_edge, layout_.md_rect.y + 10.0f));
}

// 空かどうかは zone だけで決まり、key は見ない。既定は空。
TEST(TooltipTarget, IsEmptyFollowsZoneOnly)
{
    EXPECT_EQ(TooltipTarget{}.zone, TooltipTarget::Zone::None);
    EXPECT_TRUE(TooltipTarget{}.IsEmpty());
    EXPECT_FALSE((TooltipTarget{ TooltipTarget::Zone::OverlayButton, 0 }).IsEmpty());
    EXPECT_TRUE((TooltipTarget{ TooltipTarget::Zone::None, 5 }).IsEmpty());
}

// ホバー移動ごとに表示文字列を作らないため、同じ対象なら文言を作らない (同一判定は zone と key だけ)。
TEST(TooltipTarget, MakeTooltipBuildsTextOnlyWhenTargetChanges)
{
    const TooltipHover current = MakeTooltip({}, TooltipTarget::Zone::NavButton, 1, L"back");
    EXPECT_EQ(current.text, L"back");

    int fills = 0;
    const auto same = MakeTooltip(current.target, TooltipTarget::Zone::NavButton, 1, [&](std::wstring&) { ++fills; });
    EXPECT_EQ(fills, 0);
    EXPECT_EQ(same.target, current.target);
    EXPECT_TRUE(same.text.empty());

    const auto other = MakeTooltip(current.target, TooltipTarget::Zone::NavButton, 2, L"forward");
    EXPECT_EQ(other.text, L"forward");
    // 該当ボタンが無いときは文言が空になるので、ゾーンを残さず非表示にする。
    EXPECT_TRUE(MakeTooltip({}, TooltipTarget::Zone::NavButton, 0, L"").target.IsEmpty());
}
