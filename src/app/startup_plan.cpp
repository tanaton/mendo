#include "startup_plan.h"
#include "file_io.h"
#include <algorithm>

namespace {

constexpr std::wstring_view kAnchorOption = L"--anchor";

bool IsIgnoredCwd(const StartupContext& ctx)
{
    const auto cwd = path_util::TrimTrailingSeparators(ctx.cwd);
    return std::ranges::any_of(ctx.ignored_cwds, [cwd](std::wstring_view dir) {
        return path_util::iequal(cwd, path_util::TrimTrailingSeparators(dir));
    });
}

// スタートメニュー等からの起動では cwd がユーザーの作業場所と無関係なので、前回ファイルのフォルダを優先する。
std::wstring PaneDirectoryFromCwd(const StartupContext& ctx)
{
    if (!ctx.last_file.empty() && (ctx.cwd.empty() || IsIgnoredCwd(ctx))) {
        return path_util::ParentDirectory(ctx.last_file);
    }
    return std::wstring{ ctx.cwd };
}

} // namespace

StartupArgs ParseStartupArgs(std::span<const wchar_t* const> argv)
{
    StartupArgs args;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::wstring_view arg = argv[i];
        if (arg == kAnchorOption) {
            if (i + 1 < argv.size()) {
                args.anchor = argv[++i];
                // URL やリンクからコピーした # 付きの書き方も受け付ける。
                if (args.anchor.starts_with(L'#')) {
                    args.anchor.remove_prefix(1);
                }
            }
        }
        else if (args.path.empty()) {
            args.path = arg;
        }
    }
    return args;
}

std::vector<std::wstring_view> BuildStartupArgs(std::wstring_view path, std::wstring_view anchor)
{
    if (path.empty()) {
        return {};
    }
    if (anchor.empty()) {
        return { path };
    }
    return { path, kAnchorOption, anchor };
}

StartupPlan DecideStartupPlan(const StartupContext& ctx)
{
    StartupPlan plan;
    switch (ctx.arg_kind) {
    case StartupArgKind::File:
        plan.document_path = ctx.arg_path;
        plan.pane_directory = path_util::ParentDirectory(ctx.arg_path);
        if (!ctx.anchor.empty()) {
            plan.scroll = startup_scroll::Anchor{ std::wstring{ ctx.anchor } };
        }
        else if (path_util::iequal(ctx.arg_path, ctx.last_file)) {
            // 大小の違いだけなら同じファイル。表記の違う同じファイル (8.3 短縮名・リンク・subst) は、開いて確かめずに
            // 別のファイルとみなす。
            plan.scroll = startup_scroll::Restore{};
        }
        return plan;
    case StartupArgKind::Directory:
        plan.document_path = ctx.last_file;
        plan.pane_directory = ctx.arg_path;
        if (!ctx.last_file.empty()) {
            plan.scroll = startup_scroll::Restore{};
        }
        return plan;
    case StartupArgKind::None:
        plan.document_path = ctx.last_file;
        plan.pane_directory = PaneDirectoryFromCwd(ctx);
        if (!ctx.last_file.empty()) {
            plan.scroll = startup_scroll::Restore{};
        }
        return plan;
    case StartupArgKind::Invalid:
        // 前回ファイルは復元せず直接ヘルプを出す。
        plan.pane_directory = PaneDirectoryFromCwd(ctx);
        return plan;
    }
    std::unreachable();
}
