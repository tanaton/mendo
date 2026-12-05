#include "file_explorer.h"
#include "file_io.h"
#include "win_handle.h"
#include <algorithm>
#include <filesystem>
#include <thread>

namespace {
bool IsDirectory(const WIN32_FIND_DATAW& fd) noexcept
{
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// "."/".."・システム属性を除外し、ディレクトリまたは Markdown ファイルのみ一覧に含める。
bool ShouldListEntry(const WIN32_FIND_DATAW& fd) noexcept
{
    const std::wstring_view name{ fd.cFileName };
    if (name == L"." || name == L".." || (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0) {
        return false;
    }
    return IsDirectory(fd) || path_util::IsMarkdownFile(fd.cFileName);
}
} // namespace

std::wstring_view FileEntry::GetDisplayName() const noexcept
{
    return is_parent ? std::wstring_view{ L".." } : path_util::FilenameView(full_path);
}

void FileExplorer::SetDirectory(std::wstring_view dir_path)
{
    const std::wstring_view normalized = path_util::TrimTrailingSeparators(dir_path);
    if (directory_ == normalized) {
        return;
    }
    directory_ = normalized;
    // 前のフォルダで頼まれた表示を、ユーザーが移った先の一覧に持ち越さない。
    reveal_deferred_ = false;
    Refresh();
}

void FileExplorer::EnsureListed()
{
    if (!stale_) {
        return;
    }
    stale_ = false;
    ++request_;
    if (lister_ && !directory_.empty()) {
        // ネットワークドライブや大きいフォルダでは数百 ms かかるので、終わるまで前の一覧を見せておく。
        listing_ = true;
        lister_(directory_, request_);
    }
    else {
        ReplaceEntries(directory_.empty() ? std::vector<FileEntry>{} : List(directory_));
    }
}

bool FileExplorer::ApplyListing(uint32_t request, std::vector<FileEntry> entries)
{
    // 列挙し直しを待っている間 (フォルダの移動直後など) は、届いた結果も古い。
    if (request != request_ || !listing_ || stale_) {
        return false;
    }
    ReplaceEntries(std::move(entries));
    return true;
}

void FileExplorer::ReplaceEntries(std::vector<FileEntry> entries)
{
    listing_ = false;
    ++generation_;
    entries_ = std::move(entries);
    ApplyCurrentFile();
}

std::vector<FileEntry> FileExplorer::List(std::wstring_view dir)
{
    std::vector<FileEntry> entries;
    const std::filesystem::path dir_base{ dir };
    // ドライブと UNC の共有のルートでは ".." を出さない。
    if (auto parent = dir_base.parent_path(); parent != dir_base && !path_util::IsUncShareRoot(dir)) {
        entries.push_back({ .full_path = parent.native(), .is_directory = true, .is_parent = true });
    }
    // ".." はソート対象外で常に先頭。後段ソートはこの範囲を除く。
    const size_t sort_begin = entries.size();

    const auto pattern = dir_base / L"*";
    WIN32_FIND_DATAW fd;
    // 短縮名は使わないので取得を省き、大きなバッファで列挙してディレクトリの往復を減らす。
    UniqueFindHandle hFind{ FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH) };
    if (!hFind) {
        return entries;
    }

    static constexpr size_t MAX_ENTRIES = 4096;

    for (;;) {
        if (ShouldListEntry(fd)) {
            entries.push_back({ .full_path = (dir_base / fd.cFileName).native(), .is_directory = IsDirectory(fd) });
        }
        if (entries.size() - sort_begin >= MAX_ENTRIES) {
            break;
        }
        if (!FindNextFileW(hFind.get(), &fd)) {
            // 列挙の途中の失敗 (ERROR_NO_MORE_FILES 以外) では、部分結果を完全な一覧と誤認させないよう破棄する。
            if (GetLastError() != ERROR_NO_MORE_FILES) {
                entries.resize(sort_begin);
            }
            break;
        }
    }

    std::ranges::sort(entries.begin() + static_cast<ptrdiff_t>(sort_begin), entries.end(), [](const FileEntry& a, const FileEntry& b) static noexcept {
        if (a.is_directory != b.is_directory) {
            return a.is_directory > b.is_directory;
        }
        return path_util::iless(a.GetDisplayName(), b.GetDisplayName());
    });
    return entries;
}

void FileExplorer::SetCurrentFile(std::wstring_view path)
{
    current_file_ = path;
    ApplyCurrentFile();
}

void FileExplorer::ApplyCurrentFile()
{
    for (auto& entry : entries_) {
        entry.is_current = !entry.is_directory && path_util::iequal(entry.full_path, current_file_);
    }
}

void AsyncFileLister::Request(std::wstring dir, uint32_t request)
{
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = FindRunning(dir); it != running_.end()) {
            it->again = request;
            return;
        }
        running_.push_back({ dir });
    }
    // 共有 scheduler の画像デコード待ちの後ろに並ばないよう専用スレッドにする。
    std::thread(&AsyncFileLister::Run, shared_from_this(), std::move(dir), request).detach();
}

std::vector<AsyncFileLister::Running>::iterator AsyncFileLister::FindRunning(std::wstring_view dir)
{
    return std::ranges::find_if(running_, [dir](const Running& r) { return path_util::iequal(r.dir, dir); });
}

void AsyncFileLister::Run(std::wstring dir, uint32_t request)
{
    for (;;) {
        auto entries = list_(dir);
        std::unique_lock lock(mutex_);
        const auto it = FindRunning(dir);
        if (it->again) {
            // 列挙している間に頼み直された。この結果は古いので出さずに列挙し直す。
            request = *std::exchange(it->again, std::nullopt);
            continue;
        }
        running_.erase(it);
        if (result_ && result_->first >= request) {
            return;
        }
        result_.emplace(request, std::move(entries));
        lock.unlock();
        wake_();
        return;
    }
}

std::optional<AsyncFileLister::Result> AsyncFileLister::Take()
{
    const std::lock_guard lock(mutex_);
    return std::exchange(result_, std::nullopt);
}
