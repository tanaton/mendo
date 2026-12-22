#include "file_io.h"
#include "win32_util.h"
#include <commdlg.h>
#include <new>

std::expected<OpenedFile, FileLoadError> OpenFileForReadShared(const wchar_t* path, LONGLONG max_size) noexcept
{
    UniqueHandle hFile(CreateFileW(path, GENERIC_READ, path_util::kFileShareRWDelete, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!hFile) {
        const DWORD error = GetLastError();
        return std::unexpected(error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION ? FileLoadError::Locked : FileLoadError::NotFound);
    }
    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(hFile.get(), &file_size) || file_size.QuadPart < 0) {
        return std::unexpected(FileLoadError::ReadFailed);
    }
    if (file_size.QuadPart > max_size) {
        return std::unexpected(FileLoadError::TooLarge);
    }
    return OpenedFile{ std::move(hFile), static_cast<size_t>(file_size.QuadPart) };
}

ByteBuffer ReadAllBytes(const wchar_t* path, LONGLONG max_size)
{
    auto r = OpenFileForReadShared(path, max_size);
    if (!r || r->size == 0) {
        return {};
    }
    // worker からも呼ぶので、巨大ファイルで確保に失敗しても例外を外へ出さず失敗扱いにする。
    ByteBuffer buf;
    try {
        buf = ByteBuffer(r->size);
    } catch (const std::bad_alloc&) {
        return {};
    }
    if (!ReadExact(r->handle.get(), buf.data(), r->size)) {
        return {};
    }
    return buf;
}

bool IsFileLargerThan(const wchar_t* path, size_t reference_size) noexcept
{
    constexpr uint64_t kTolerance = 16;
    // 大きさを取れない (存在しない・アクセス不可・仮想パス) なら大きくない。
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &attr)) {
        return false;
    }
    const uint64_t size = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) | static_cast<uint64_t>(attr.nFileSizeLow);
    return size > static_cast<uint64_t>(reference_size) + kTolerance;
}

bool WriteFileBytes(const std::filesystem::path& path, const void* data, size_t size)
{
    if (size > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    const UniqueHandle hFile(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    DWORD bytes_written = 0;
    return hFile && WriteFile(hFile.get(), data, static_cast<DWORD>(size), &bytes_written, nullptr) && bytes_written == static_cast<DWORD>(size);
}

namespace {

using FileDialogFn = BOOL(WINAPI*)(LPOPENFILENAMEW);

std::wstring ShowFileDialog(FileDialogFn show, HWND owner, const wchar_t* filter, const wchar_t* default_ext,
                            DWORD flags, std::wstring_view initial_name, const std::wstring& initial_dir)
{
    // 長いパスの上限 (32767 文字と NUL)。
    std::wstring filename(initial_name);
    filename.resize(32768);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = filename.data();
    ofn.nMaxFile = static_cast<DWORD>(filename.size());
    ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
    ofn.Flags = flags;
    ofn.lpstrDefExt = default_ext;

    const bool chosen = show(&ofn) != FALSE;
    // ダイアログは選んだフォルダをカレントディレクトリにする。
    ReleaseCurrentDirectory();
    return chosen ? std::wstring{ filename.c_str() } : std::wstring{};
}

} // namespace

namespace file_dialog {

std::wstring OpenMarkdownFile(HWND owner, const std::wstring& initial_dir)
{
    return ShowFileDialog(GetOpenFileNameW, owner, L"Markdown Files\0*.md;*.markdown;*.mkd;*.txt\0All Files\0*.*\0", L"md",
                          OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST, {}, initial_dir);
}

std::wstring SavePngFile(HWND owner, std::wstring_view default_filename, const std::wstring& initial_dir)
{
    return ShowFileDialog(GetSaveFileNameW, owner, L"PNG Image\0*.png\0All Files\0*.*\0", L"png",
                          OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST, default_filename, initial_dir);
}

} // namespace file_dialog
