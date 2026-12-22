#include <gtest/gtest.h>
#include "win32_util.h"
#include <shellapi.h>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

namespace {

// exe の後ろに付けた引数が、CommandLineToArgvW で 1 つの引数としてそのまま戻るか。
std::wstring RoundTrip(std::wstring_view arg)
{
    std::wstring cmd = L"mendo.exe " + QuoteCommandLineArg(arg);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(cmd.c_str(), &argc);
    std::wstring result = argc == 2 ? argv[1] : L"<argc mismatch>";
    LocalFree(argv);
    return result;
}

constexpr auto Tie(const RECT& r) noexcept
{
    return std::tie(r.left, r.top, r.right, r.bottom);
}

} // namespace

TEST(Win32UtilTest, QuoteCommandLineArgRoundTrips)
{
    constexpr std::wstring_view kCases[] = {
        L"C:\\docs\\a.md",
        L"C:\\my docs\\a b.md",
        L"C:\\",
        L"\\\\server\\share\\",
        L"C:\\dir\\\\",
        // 見出し (--anchor) には " がありうる。前の \ も数を保つ。
        L"say \"hi\"",
        L"a\\\"b",
        L"\"",
        L"a\\\\\"",
        L"",
    };
    for (const auto arg : kCases) {
        SCOPED_TRACE(std::wstring{ arg });
        EXPECT_EQ(RoundTrip(arg), arg);
    }
}

// 初めての窓は DIP で大きさを決め、作業領域からはみ出さない。
TEST(Win32UtilTest, DefaultWindowRect)
{
    EXPECT_EQ(Tie(DefaultWindowRect({ 0, 0, 2560, 1400 }, 96)), Tie({ 480, 250, 2080, 1150 }));
    EXPECT_EQ(Tie(DefaultWindowRect({ 0, 0, 3840, 2100 }, 192)), Tie({ 320, 150, 3520, 1950 }));
    EXPECT_EQ(Tie(DefaultWindowRect({ -1366, 0, 0, 728 }, 96)), Tie({ -1366, 0, 0, 728 }));
}

TEST(Win32UtilTest, CascadeRect)
{
    constexpr RECT kWork{ 0, 0, 1000, 800 };
    constexpr RECT kRect{ 100, 100, 600, 500 };
    // 元のウィンドウ自身 (100, 100) も開いているウィンドウとして渡る。
    constexpr POINT kChain[] = { { 164, 164 }, { 100, 100 }, { 132, 132 } };
    constexpr POINT kUnrelated[] = { { 100, 100 }, { 133, 132 } };
    constexpr POINT kTopLeft[] = { { 0, 0 } };
    struct Case {
        const char* name;
        RECT work;
        RECT rect;
        std::span<const POINT> occupied;
        RECT expected;
    };
    const Case kCases[] = {
        { "Shifted", kWork, kRect, {}, { 132, 132, 632, 532 } },
        { "FitsExactly", kWork, { 468, 368, 968, 768 }, {}, { 500, 400, 1000, 800 } },
        { "OverflowRightWrapsToTopLeft", kWork, { 469, 100, 969, 500 }, {}, { 0, 0, 500, 400 } },
        { "OverflowBottomWrapsToTopLeft", kWork, { 100, 369, 600, 769 }, {}, { 0, 0, 500, 400 } },
        { "LargerThanWork", kWork, kWork, {}, kWork },
        // 左の画面は座標が負になる。
        { "NegativeCoordinates", { -1920, 0, 0, 1040 }, { -1800, 50, -1000, 650 }, {}, { -1768, 82, -968, 682 } },
        // 同じウィンドウから続けて開いても、開いているウィンドウと左上が重ならない所まで進める。
        { "SkipOccupiedInAnyOrder", kWork, kRect, kChain, { 196, 196, 696, 596 } },
        { "OnlyExactOriginCounts", kWork, kRect, kUnrelated, { 132, 132, 632, 532 } },
        // 作業領域いっぱいの窓は左上へ戻るたびに同じ所に来る。空きが無くても抜ける。
        { "NoFreeSlotStops", kWork, kWork, kTopLeft, kWork },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(Tie(CascadeRect(c.rect, c.work, 32, c.occupied)), Tie(c.expected));
    }
}

// ショートカットの「実行時の大きさ」の最小化 (SW_SHOWMINNOACTIVE) と最大化は、保存した配置より優先する。
TEST(Win32UtilTest, PlacementShowFor)
{
    struct Case {
        const char* name;
        int n_cmd_show;
        bool saved_maximized;
        UINT show_cmd;
        UINT flags;
    };
    constexpr Case kCases[] = {
        { "NormalUsesSaved",                   SW_SHOWNORMAL,      false, SW_SHOWNORMAL,      0                      },
        { "NormalUsesSavedMaximized",          SW_SHOWNORMAL,      true,  SW_SHOWMAXIMIZED,   0                      },
        { "DefaultUsesSaved",                  SW_SHOWDEFAULT,     true,  SW_SHOWMAXIMIZED,   0                      },
        { "ShortcutMinimizedStaysInactive",    SW_SHOWMINNOACTIVE, false, SW_SHOWMINNOACTIVE, 0                      },
        { "Minimized",                         SW_SHOWMINIMIZED,   false, SW_SHOWMINIMIZED,   0                      },
        { "Minimize",                          SW_MINIMIZE,        false, SW_MINIMIZE,        0                      },
        { "ForceMinimizeIsNotAShowCmd",        SW_FORCEMINIMIZE,   false, SW_MINIMIZE,        0                      },
        // 元に戻したときに最大化させる指定は SW_SHOWMINIMIZED でしか効かない。
        { "MinimizedRestoresToSavedMaximized", SW_SHOWMINNOACTIVE, true,  SW_SHOWMINIMIZED,   WPF_RESTORETOMAXIMIZED },
        { "ShortcutMaximized",                 SW_SHOWMAXIMIZED,   false, SW_SHOWMAXIMIZED,   0                      },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        const auto show = PlacementShowFor(c.n_cmd_show, c.saved_maximized);
        EXPECT_EQ(show.show_cmd, c.show_cmd);
        EXPECT_EQ(show.flags, c.flags);
    }
}
