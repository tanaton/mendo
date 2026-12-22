#include <gtest/gtest.h>
#include "context_menu.h"
#include "i18n.h"
#include "test_helpers.h"
#include "theme.h"
#include <algorithm>
#include <dwrite.h>
#include <iterator>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

using ItemType = ContextMenu::ItemType;

struct ExpectedItem {
    ItemType type;
    MenuCommand command;
};

constexpr ExpectedItem kMdPaneItems[] = {
    { ItemType::NavRow, MenuCommand::None },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::NewWindow },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::EditFile },
    { ItemType::Text, MenuCommand::Copy },
    { ItemType::Text, MenuCommand::CopyFormatted },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::ZoomRow, MenuCommand::None },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::ToggleDarkMode },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::ToggleFilePane },
    { ItemType::Text, MenuCommand::ToggleTocPane },
};

constexpr ExpectedItem kNonMdPaneItems[] = {
    { ItemType::NavRow, MenuCommand::None },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::NewWindow },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::ZoomRow, MenuCommand::None },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::ToggleDarkMode },
    { ItemType::Separator, MenuCommand::None },
    { ItemType::Text, MenuCommand::ToggleFilePane },
    { ItemType::Text, MenuCommand::ToggleTocPane },
};

} // namespace

// ============================================================
// BuildItems テスト（DWrite不要）
// ============================================================

class ContextMenuTest : public ::testing::Test {
protected:
    ContextMenu menu_;
    Theme theme_ = GetLightTheme();
    ZoomLevel zoom_;

    void Build(const ContextMenuParams& params)
    {
        menu_.BuildItems(params);
    }

    ContextMenuParams MakeParams(bool show_file = true) const
    {
        ContextMenuParams p;
        p.env.theme = &theme_;
        p.env.dpi_scale = 1.0f;
        p.zoom = &zoom_;
        p.can_go_back = true;
        p.can_go_forward = true;
        p.can_edit_file = true;
        p.has_selection = true;
        p.show_file_items = show_file;
        return p;
    }

    const ContextMenu::Item* FindItem(MenuCommand command) const
    {
        const auto& items = menu_.items;
        const auto it = std::ranges::find(items, command, &ContextMenu::Item::command);
        return it != items.end() ? &*it : nullptr;
    }
};

// MdPane 以外ではファイル操作 (Edit / Copy / CopyFormatted) と直後の区切りが消える。
TEST_F(ContextMenuTest, ItemSequenceDependsOnPane)
{
    struct Case {
        const char* name;
        bool show_file;
        std::span<const ExpectedItem> expected;
    };
    constexpr Case kCases[] = {
        { "MdPane", true, kMdPaneItems },
        { "NonMdPane", false, kNonMdPaneItems },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        Build(MakeParams(c.show_file));
        const auto& items = menu_.items;
        ASSERT_EQ(items.size(), c.expected.size());
        for (size_t i = 0; i < items.size(); ++i) {
            SCOPED_TRACE(i);
            EXPECT_EQ(items[i].type, c.expected[i].type);
            EXPECT_EQ(items[i].command, c.expected[i].command);
        }
    }
}

// ファイル一覧の項目の上では、同じ項目がその項目を開く文言になる。
TEST_F(ContextMenuTest, NewWindowLabelFollowsFileEntry)
{
    const auto& ls = i18n::S();
    for (const bool on_entry : { false, true }) {
        SCOPED_TRACE(on_entry);
        auto p = MakeParams(false);
        p.on_file_entry = on_entry;
        Build(p);
        const auto* item = FindItem(MenuCommand::NewWindow);
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(item->text, on_entry ? ls.menu_open_in_new_window : ls.menu_new_window);
    }
}

TEST_F(ContextMenuTest, ItemFlagsFollowParams)
{
    struct Case {
        const char* name;
        void (*tweak)(ContextMenuParams&);
        MenuCommand command;
        bool ContextMenu::Item::* flag;
        bool expected;
    };
    using Item = ContextMenu::Item;
    constexpr Case kCases[] = {
        { "EditFileDisabledWhenNoFile", [](ContextMenuParams& p) static { p.can_edit_file = false; }, MenuCommand::EditFile, &Item::enabled, false },
        { "CopyDisabledWhenNoSelection", [](ContextMenuParams& p) static { p.has_selection = false; }, MenuCommand::Copy, &Item::enabled, false },
        { "CopyFormattedDisabledWhenNoSelection", [](ContextMenuParams& p) static { p.has_selection = false; }, MenuCommand::CopyFormatted, &Item::enabled, false },
        { "DarkModeChecked", [](ContextMenuParams& p) static { p.dark_mode_checked = true; }, MenuCommand::ToggleDarkMode, &Item::checked, true },
        { "DarkModeUnchecked", nullptr, MenuCommand::ToggleDarkMode, &Item::checked, false },
        { "DarkModeAlwaysEnabled", nullptr, MenuCommand::ToggleDarkMode, &Item::enabled, true },
        { "FilePaneChecked", [](ContextMenuParams& p) static { p.file_pane_checked = true; }, MenuCommand::ToggleFilePane, &Item::checked, true },
        { "FilePaneUnchecked", [](ContextMenuParams& p) static { p.file_pane_checked = false; }, MenuCommand::ToggleFilePane, &Item::checked, false },
        { "TocPaneChecked", [](ContextMenuParams& p) static { p.toc_pane_checked = true; }, MenuCommand::ToggleTocPane, &Item::checked, true },
        { "TocPaneUnchecked", [](ContextMenuParams& p) static { p.toc_pane_checked = false; }, MenuCommand::ToggleTocPane, &Item::checked, false },
        { "FilePaneAlwaysEnabled", nullptr, MenuCommand::ToggleFilePane, &Item::enabled, true },
        { "TocPaneAlwaysEnabled", nullptr, MenuCommand::ToggleTocPane, &Item::enabled, true },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        auto p = MakeParams(true);
        if (c.tweak) {
            c.tweak(p);
        }
        Build(p);
        const auto* item = FindItem(c.command);
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(item->*c.flag, c.expected);
    }
}

TEST_F(ContextMenuTest, NavEnabledFollowsParams)
{
    for (const bool back : { true, false }) {
        for (const bool fwd : { true, false }) {
            SCOPED_TRACE(::testing::Message() << "back=" << back << " fwd=" << fwd);
            auto p = MakeParams(true);
            p.can_go_back = back;
            p.can_go_forward = fwd;
            Build(p);
            EXPECT_EQ(menu_.nav_layout.back_enabled, back);
            EXPECT_EQ(menu_.nav_layout.fwd_enabled, fwd);
        }
    }
}

// ============================================================
// レイアウト・ヒットテスト（DWrite必要）
// ============================================================

// CreateBaseTextFormats / ComputeLayout は DWrite だけを使う。D2D は Show で描くときにしか要らない。
class ContextMenuLayoutTest : public ContextMenuTest {
protected:
    void SetUp() override
    {
        menu_.dwrite_factory = SharedDWriteFactory();
        ASSERT_NE(menu_.dwrite_factory, nullptr);
    }

    void BuildAndLayout(const ContextMenuParams& params)
    {
        menu_.theme = params.env.theme;
        menu_.BuildItems(params);
        menu_.CreateBaseTextFormats(context_menu_constants::ICON_FONT_SIZE);
        menu_.ComputeLayout();
    }
};

TEST_F(ContextMenuLayoutTest, MenuHasMinimumWidthAndPositiveHeight)
{
    BuildAndLayout(MakeParams());
    EXPECT_GE(menu_.width, 160.0f);
    EXPECT_GT(menu_.height, 0.0f);
}

// 幅は書式で測った文字幅に合わせる。
TEST_F(ContextMenuLayoutTest, WidthFollowsFontSize)
{
    auto params = MakeParams();
    BuildAndLayout(params);
    const float width = menu_.width;

    Theme big = *params.env.theme;
    big.pane_font_size *= 4.0f;
    params.env.theme = &big;
    BuildAndLayout(params);
    EXPECT_GT(menu_.width, width);
}

// 項目は UI の文言なので、言語を切り替えたら書式もその言語のロケールで作り直す。
TEST_F(ContextMenuLayoutTest, TextFormatFollowsUiLanguage)
{
    const auto params = MakeParams();
    for (const i18n::Strings* language : { &i18n::kZhHant, &i18n::kKo, &i18n::kJa }) {
        SCOPED_TRACE(std::wstring(language->lang_key));
        const ScopedLanguage scoped(language);
        BuildAndLayout(params);
        wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
        ASSERT_TRUE(SUCCEEDED(menu_.fmt_text->GetLocaleName(locale, LOCALE_NAME_MAX_LENGTH)));
        EXPECT_STREQ(locale, language->lang_locale);
    }
}

TEST_F(ContextMenuLayoutTest, NonMdPaneMenuIsShorter)
{
    BuildAndLayout(MakeParams(true));
    const float full_h = menu_.height;

    BuildAndLayout(MakeParams(false));
    const float short_h = menu_.height;

    EXPECT_LT(short_h, full_h);
}

// 項目は全幅で、重ならずに上から積まれ、メニューの高さに収まる。
TEST_F(ContextMenuLayoutTest, ItemsStackVerticallyAtFullWidth)
{
    BuildAndLayout(MakeParams());
    const float w = menu_.width;
    const float h = menu_.height;
    const auto& items = menu_.items;
    for (size_t i = 0; i < items.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& rect = items[i].rect;
        EXPECT_LT(rect.top, rect.bottom);
        EXPECT_FLOAT_EQ(rect.left, 0.0f);
        EXPECT_FLOAT_EQ(rect.right, w);
        EXPECT_LE(rect.bottom, h);
        if (i > 0) {
            EXPECT_GE(rect.top, items[i - 1].rect.bottom);
        }
    }
}

// 同じ大きさの 2 ボタンが間を空けて並び、ナビ行の中で左右中央に置かれる。
TEST_F(ContextMenuLayoutTest, NavButtonsAreCenteredPairInNavRow)
{
    BuildAndLayout(MakeParams());
    const auto& nav = menu_.nav_layout;
    const float bw = nav.back_rect.right - nav.back_rect.left;
    const float bh = nav.back_rect.bottom - nav.back_rect.top;
    EXPECT_GT(bw, 0.0f);
    EXPECT_GT(bh, 0.0f);
    EXPECT_FLOAT_EQ(nav.fwd_rect.right - nav.fwd_rect.left, bw);
    EXPECT_FLOAT_EQ(nav.fwd_rect.bottom - nav.fwd_rect.top, bh);
    EXPECT_GT(nav.fwd_rect.left - nav.back_rect.right, 0.0f);

    const float btn_center = (nav.back_rect.left + nav.fwd_rect.right) / 2.0f;
    EXPECT_NEAR(btn_center, menu_.width / 2.0f, 1.0f);

    const auto& items = menu_.items;
    ASSERT_FALSE(items.empty());
    ASSERT_EQ(items[0].type, ItemType::NavRow);
    const auto& row = items[0].rect;
    EXPECT_GE(nav.back_rect.left, row.left);
    EXPECT_LE(nav.fwd_rect.right, row.right);
    EXPECT_GE(nav.back_rect.top, row.top);
    EXPECT_LE(nav.back_rect.bottom, row.bottom);
}

// Text 項目の中心は自身の項目。NavRow の中心 (2 つのボタンの間)・ZoomRow の中心・Separator の中心は None。
TEST_F(ContextMenuLayoutTest, HitTestAtItemCenters)
{
    BuildAndLayout(MakeParams());
    const auto& items = menu_.items;
    ASSERT_EQ(items.size(), std::size(kMdPaneItems));
    for (size_t i = 0; i < items.size(); ++i) {
        SCOPED_TRACE(i);
        const auto [cx, cy] = RectCenter(items[i].rect);
        EXPECT_EQ(menu_.HitTest(cx, cy), kMdPaneItems[i].command);
    }
}

TEST_F(ContextMenuLayoutTest, HitTestOutsideReturnsNone)
{
    BuildAndLayout(MakeParams());
    EXPECT_EQ(menu_.HitTest(-10.0f, -10.0f), MenuCommand::None);
    EXPECT_EQ(menu_.HitTest(9999.0f, 9999.0f), MenuCommand::None);
}

// 縮小・倍率・拡大・元に戻すが左から重ならずに並び、見出しの右・メニューの内側に収まる。
TEST_F(ContextMenuLayoutTest, ZoomRowButtonsLineUpInsideRow)
{
    ZoomLevel zoom;
    auto p = MakeParams(false);
    p.zoom = &zoom;
    BuildAndLayout(p);
    const auto it = std::ranges::find(menu_.items, ItemType::ZoomRow, &ContextMenu::Item::type);
    ASSERT_NE(it, menu_.items.end());
    const auto& row = it->rect;
    const auto& z = menu_.zoom_layout;
    EXPECT_GT(z.out_rect.left, menu_.Measure(it->text, menu_.fmt_text.Get()));
    EXPECT_LE(z.out_rect.right, z.percent_rect.left);
    EXPECT_LE(z.percent_rect.right, z.in_rect.left);
    EXPECT_LT(z.in_rect.right, z.reset_rect.left);
    EXPECT_LE(z.reset_rect.right, menu_.width);
    for (const auto* r : { &z.out_rect, &z.percent_rect, &z.in_rect, &z.reset_rect }) {
        EXPECT_GE(r->top, row.top);
        EXPECT_LE(r->bottom, row.bottom);
    }
}

// 端に着いた向きと、等倍での元に戻すは押せない。倍率の数字は押せない。
TEST_F(ContextMenuLayoutTest, ZoomButtonsFollowZoomLevel)
{
    struct Case {
        const char* name;
        int index;
        bool out, in, reset;
    };
    constexpr Case kCases[] = {
        { "Default", ZOOM_DEFAULT_INDEX, true, true, false },
        { "Max", ZOOM_STEP_COUNT - 1, true, false, true },
        { "Min", 0, false, true, true },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        ZoomLevel zoom;
        zoom.SetIndex(c.index);
        auto p = MakeParams(false);
        p.zoom = &zoom;
        BuildAndLayout(p);
        const auto& z = menu_.zoom_layout;
        const auto hit = [this](const DipRect& r) {
            const auto [cx, cy] = RectCenter(r);
            return menu_.HitTest(cx, cy);
        };
        const auto expect = [](bool enabled, MenuCommand c) { return enabled ? c : MenuCommand::None; };
        EXPECT_EQ(hit(z.out_rect), expect(c.out, MenuCommand::ZoomOut));
        EXPECT_EQ(hit(z.in_rect), expect(c.in, MenuCommand::ZoomIn));
        EXPECT_EQ(hit(z.reset_rect), expect(c.reset, MenuCommand::ZoomReset));
        EXPECT_EQ(hit(z.percent_rect), MenuCommand::None);
    }
}

// ズームのボタンは閉じずに倍率を変え、項目は選んで閉じる。押せない所と中ボタンでは何も起きない。
TEST_F(ContextMenuLayoutTest, OnPressZoomsWithoutClosingAndSelectsItems)
{
    auto p = MakeParams();
    p.has_selection = false;
    std::vector<ZoomDirection> zoomed;
    p.on_zoom = [&](ZoomDirection d) { zoomed.push_back(d); };
    ZoomLevel zoom;
    zoom.SetIndex(ZOOM_DEFAULT_INDEX + 1);
    p.zoom = &zoom;
    BuildAndLayout(p);
    const auto press = [this](UINT msg, const DipRect& r) {
        const auto [x, y] = RectCenter(r);
        menu_.OnPress(msg, x, y);
    };
    const auto& z = menu_.zoom_layout;
    press(WM_LBUTTONDOWN, z.out_rect);
    press(WM_LBUTTONDOWN, z.in_rect);
    press(WM_LBUTTONDOWN, z.reset_rect);
    EXPECT_EQ(zoomed, (std::vector{ ZoomDirection::Out, ZoomDirection::In, ZoomDirection::Reset }));
    press(WM_LBUTTONDOWN, FindItem(MenuCommand::Copy)->rect);
    press(WM_MBUTTONDOWN, FindItem(MenuCommand::NewWindow)->rect);
    EXPECT_FALSE(menu_.done);

    press(WM_LBUTTONDOWN, FindItem(MenuCommand::NewWindow)->rect);
    EXPECT_TRUE(menu_.done);
    EXPECT_EQ(menu_.selected, MenuCommand::NewWindow);
}

// 矢印は押せるものだけを見た目の順に巡り、端で反対側へ回る。Enter は選んだものを押す。
TEST_F(ContextMenuLayoutTest, KeysMoveOverEnabledItemsAndRun)
{
    auto p = MakeParams();
    p.can_go_back = false;
    p.can_go_forward = true;
    BuildAndLayout(p);
    std::vector<ZoomDirection> zoomed;
    menu_.on_zoom = [&](ZoomDirection d) { zoomed.push_back(d); };

    // 何も選んでいない Enter は、土台に任せて閉じるだけ。
    EXPECT_FALSE(menu_.OnKeyDown(VK_RETURN));
    EXPECT_TRUE(menu_.OnKeyDown(VK_DOWN));
    EXPECT_EQ(menu_.hovered, MenuCommand::NavForward);
    menu_.OnKeyDown(VK_DOWN);
    EXPECT_EQ(menu_.hovered, MenuCommand::NewWindow);
    menu_.OnKeyDown(VK_UP);
    menu_.OnKeyDown(VK_UP);
    EXPECT_EQ(menu_.hovered, MenuCommand::ToggleTocPane);
    menu_.OnKeyDown(VK_DOWN);
    EXPECT_EQ(menu_.hovered, MenuCommand::NavForward);
    menu_.OnKeyDown(VK_END);
    EXPECT_EQ(menu_.hovered, MenuCommand::ToggleTocPane);
    menu_.OnKeyDown(VK_HOME);
    EXPECT_EQ(menu_.hovered, MenuCommand::NavForward);

    menu_.hovered = MenuCommand::ZoomIn;
    EXPECT_TRUE(menu_.OnKeyDown(VK_RETURN));
    EXPECT_EQ(zoomed, std::vector{ ZoomDirection::In });
    EXPECT_FALSE(menu_.done);

    menu_.hovered = MenuCommand::ToggleDarkMode;
    EXPECT_TRUE(menu_.OnKeyDown(VK_RETURN));
    EXPECT_TRUE(menu_.done);
    EXPECT_EQ(menu_.selected, MenuCommand::ToggleDarkMode);
    EXPECT_FALSE(menu_.OnKeyDown(VK_ESCAPE));
}

TEST_F(ContextMenuLayoutTest, NavButtonsHitTest)
{
    using Nav = ContextMenu::NavRowLayout;
    struct Case {
        const char* name;
        bool can_go_back;
        bool can_go_forward;
        DipPoint (*point)(const Nav&);
        MenuCommand expected;
    };
    constexpr Case kCases[] = {
        { "Back", true, true, [](const Nav& n) static { return RectCenter(n.back_rect); }, MenuCommand::NavBack },
        { "Forward", true, true, [](const Nav& n) static { return RectCenter(n.fwd_rect); }, MenuCommand::NavForward },
        { "BetweenButtons", true, true, [](const Nav& n) static { return DipPoint{ (n.back_rect.right + n.fwd_rect.left) / 2.0f, RectCenter(n.back_rect).y }; }, MenuCommand::None },
        { "DisabledBack", false, true, [](const Nav& n) static { return RectCenter(n.back_rect); }, MenuCommand::None },
        { "DisabledForward", true, false, [](const Nav& n) static { return RectCenter(n.fwd_rect); }, MenuCommand::None },
        { "Outside", true, true, [](const Nav&) static { return DipPoint{ -10.0f, -10.0f }; }, MenuCommand::None },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        auto p = MakeParams();
        p.can_go_back = c.can_go_back;
        p.can_go_forward = c.can_go_forward;
        BuildAndLayout(p);
        const auto [x, y] = c.point(menu_.nav_layout);
        EXPECT_EQ(menu_.HitTest(x, y), c.expected);
    }
}
