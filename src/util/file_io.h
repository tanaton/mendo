#pragma once
#include "ascii_util.h"
#include "utility.h"
#include "win_handle.h"
#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// 確保した後で書き込んで埋めるバイト列 (ファイルの読み込みなど)。std::vector と違い確保時に 0 で埋めない。
// 0 で埋める手間は、読み込みに対して無視できない。
class ByteBuffer {
public:
    ByteBuffer() noexcept = default;
    // 中身は未初期化。呼び出し側が size バイトを書き込む。
    explicit ByteBuffer(size_t size) : data_(std::make_unique_for_overwrite<uint8_t[]>(size)), size_(size)
    {}

    uint8_t* data() noexcept
    {
        return data_.get();
    }
    const uint8_t* data() const noexcept
    {
        return data_.get();
    }
    size_t size() const noexcept
    {
        return size_;
    }
    bool empty() const noexcept
    {
        return size_ == 0;
    }
    const uint8_t* begin() const noexcept
    {
        return data_.get();
    }
    const uint8_t* end() const noexcept
    {
        return data_.get() + size_;
    }

private:
    std::unique_ptr<uint8_t[]> data_;
    size_t size_ = 0;
};

namespace path_util {

// 外部エディタとの同時アクセスを許す共有モード。編集中のファイルを開いたまま読み直せるよう、読み取りと監視はどれもこれで開く。
inline constexpr DWORD kFileShareRWDelete = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// NTFS と挙動が一致する、Unicode 込みの ordinal case-insensitive 比較。
inline bool iequal(std::wstring_view a, std::wstring_view b) noexcept
{
    return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

inline bool iless(std::wstring_view a, std::wstring_view b) noexcept
{
    return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
}

constexpr bool IsPathSlash(wchar_t c) noexcept
{
    return c == L'/' || c == L'\\';
}

// "C:\" のようなルートの区切りは残す。
constexpr std::wstring_view TrimTrailingSeparators(std::wstring_view path) noexcept
{
    while (path.size() > 3 && IsPathSlash(path.back())) {
        path.remove_suffix(1);
    }
    return path;
}

// \??\ は Win32 の正規化を通らず NT パスとして解釈されるので \??\UNC\host も届いてしまう。
constexpr bool HasNtPrefix(std::wstring_view path) noexcept
{
    return path.size() >= 4 && IsPathSlash(path[0]) && path[1] == L'?' && path[2] == L'?' && IsPathSlash(path[3]);
}

// 開いてもネットワークに出ないパスか。UNC (\\host・//host) やデバイスパス (\\?\・\\.\・\??\) は
// 開くだけで SMB/WebDAV 接続と NTLM 認証が走る。
constexpr bool IsLocalPath(std::wstring_view path) noexcept
{
    if (path.size() < 2 || !IsPathSlash(path[0])) {
        return true;
    }
    return !IsPathSlash(path[1]) && !HasNtPrefix(path);
}

// 最後のパス区切り以降。区切りで終わるパスでは空。
constexpr std::wstring_view FilenameView(std::wstring_view path) noexcept
{
    const auto last_slash = std::ranges::find_last_if(path, IsPathSlash);
    return last_slash.empty() ? path : std::wstring_view{ last_slash.begin() + 1, path.end() };
}

// 最後のパス区切り以降の "." を含む拡張子。無ければ空。
constexpr std::wstring_view ExtensionView(std::wstring_view path) noexcept
{
    const auto name = FilenameView(path);
    const auto dot_pos = name.rfind(L'.');
    return dot_pos == std::wstring_view::npos ? std::wstring_view{} : name.substr(dot_pos);
}

// 拡張子の大文字小文字は区別しない。
constexpr bool IsMarkdownFile(std::wstring_view path) noexcept
{
    constexpr ascii_util::LowercaseAsciiLiteral kMarkdownExts[]{
        L".md",
        L".markdown",
        L".mkd",
    };
    const auto ext = ExtensionView(path);
    return std::ranges::any_of(kMarkdownExts, [&](const auto& e) noexcept { return ascii_util::iequal(ext, e); });
}

// 空パスや区切りを含まないパスでは空を返す。
inline std::wstring ParentDirectory(std::wstring_view path)
{
    return std::wstring{ std::filesystem::path(path).parent_path().native() };
}

// C: か C:\ で始まるか。
constexpr bool StartsWithDrive(std::wstring_view path) noexcept
{
    return path.size() >= 2 && ascii_util::IsAsciiAlpha(path[0]) && path[1] == L':' && (path.size() == 2 || IsPathSlash(path[2]));
}

// 割り当てたネットワークドライブ上のパスか。切断されたドライブは、存在の確認や開くだけでウィンドウを出す前に数秒止まる。
// ドライブ文字の種類だけを見て、ドライブには触れない。
inline bool IsOnNetworkDrive(std::wstring_view path) noexcept
{
    if (!StartsWithDrive(path)) {
        return false;
    }
    const wchar_t root[] = { path[0], L':', L'\\', L'\0' };
    return GetDriveTypeW(root) == DRIVE_REMOTE;
}

// UNC の共有のルート (\\server\share) か。親の \\server はフォルダとして列挙できない。
constexpr bool IsUncShareRoot(std::wstring_view path) noexcept
{
    if (path.size() < 3 || !IsPathSlash(path[0]) || !IsPathSlash(path[1]) || path[2] == L'?' || path[2] == L'.') {
        return false;
    }
    path = TrimTrailingSeparators(path).substr(2);
    const auto sep = std::ranges::find_if(path, IsPathSlash);
    if (sep == path.begin() || sep == path.end()) {
        return false;
    }
    const std::wstring_view share{ sep + 1, path.end() };
    return !share.empty() && std::ranges::none_of(share, IsPathSlash);
}

// \\?\C:\a・\\.\C:\a を C:\a に、\\?\UNC\host\share を \\host\share に直す。
// デバイス名前空間では .. がドライブや共有を越えて \\?\UNC\host へ届くが、Win32 形式ならルートで止まる。
// ドライブでも UNC でもないデバイスパス (\\.\pipe\x 等) は nullopt。それ以外のパスはそのまま返す。
inline std::optional<std::wstring> ToWin32Path(std::wstring_view path)
{
    const bool device = path.size() >= 4 && IsPathSlash(path[0]) && IsPathSlash(path[1]) && (path[2] == L'?' || path[2] == L'.') && IsPathSlash(path[3]);
    if (!device && !HasNtPrefix(path)) {
        return std::wstring(path);
    }
    const auto rest = path.substr(4);
    if (StartsWithDrive(rest)) {
        return std::wstring(rest);
    }
    if (rest.size() >= 4 && iequal(rest.substr(0, 3), L"UNC") && IsPathSlash(rest[3])) {
        return L"\\\\" + std::wstring(rest.substr(4));
    }
    return std::nullopt;
}

} // namespace path_util

enum class FileLoadError : uint8_t {
    NotFound,   // ファイルが見つからない、またはアクセス拒否 (Locked 以外の CreateFileW の失敗)
    Locked,     // 他のプロセスが共有を許さずに開いている (エディタの保存中など)。時間をおけば読める
    TooLarge,   // ファイルサイズが上限を超過したか、読み込み・パースでメモリを確保できなかった
    ReadFailed, // サイズの取得や読み込み中のI/Oエラー
};

inline std::wstring_view FileLoadErrorMessage(FileLoadError e, const auto& strings) noexcept
{
    switch (e) {
    case FileLoadError::NotFound:
        return strings.toast_file_not_found;
    case FileLoadError::Locked:
        return strings.toast_file_locked;
    case FileLoadError::TooLarge:
        return strings.toast_file_too_large;
    case FileLoadError::ReadFailed:
        return strings.toast_file_read_failed;
    }
    std::unreachable();
}

struct OpenedFile {
    UniqueHandle handle;
    size_t size = 0;
};

// CreateFileW (kFileShareRWDelete) + GetFileSizeEx + サイズ上限チェックを束ねる。
// 読み取り系は wstring から filesystem::path を作るヒープ確保を避けるため、NUL 終端文字列で受ける。
[[nodiscard]] std::expected<OpenedFile, FileLoadError> OpenFileForReadShared(const wchar_t* path, LONGLONG max_size) noexcept;

// 失敗時と空ファイルは空を返す。読めなかった理由が要るときは OpenFileForReadShared を使う。
[[nodiscard]] ByteBuffer ReadAllBytes(const wchar_t* path, LONGLONG max_size);

// size バイトを ReadFile の DWORD 上限ごとに分けて読み切る。EOF・パイプ切断 (bytes_read == 0) は失敗として false。
[[nodiscard]] inline bool ReadExact(HANDLE file, void* dst, size_t size) noexcept
{
    auto* const out = static_cast<uint8_t*>(dst);
    size_t total_read = 0;
    while (total_read < size) {
        DWORD bytes_read = 0;
        const DWORD to_read = static_cast<DWORD>(std::min<size_t>(size - total_read, std::numeric_limits<DWORD>::max()));
        if (!ReadFile(file, out + total_read, to_read, &bytes_read, nullptr) || bytes_read == 0) {
            return false;
        }
        total_read += bytes_read;
    }
    return true;
}

// 読み込んだ後にファイルがさらに伸びていれば、エディタが書き込み途中の可能性が高い。
// BOM の 3 バイトのずれ等を吸収するため 16 バイトの許容範囲を持たせる。
bool IsFileLargerThan(const wchar_t* path, size_t reference_size) noexcept;

// path に data を書き、成功したかを返す。既存のファイルは切り詰めて上書きするので、途中で失敗すると元の内容は残らない。
bool WriteFileBytes(const std::filesystem::path& path, const void* data, size_t size);

// ファイル選択ダイアログ。`<commdlg.h>` は file_io.cpp だけが読む。
namespace file_dialog {

// キャンセル時は空文字列。
[[nodiscard]] std::wstring OpenMarkdownFile(HWND owner, const std::wstring& initial_dir);

// キャンセル時は空文字列。
[[nodiscard]] std::wstring SavePngFile(HWND owner, std::wstring_view default_filename, const std::wstring& initial_dir);

} // namespace file_dialog
