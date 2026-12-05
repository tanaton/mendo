#pragma once
#include "win_handle.h"
#include <windows.h>
#include <algorithm>
#include <cassert>
#include <format>
#include <limits>
#include <string>
#include <string_view>

// GMEM_MOVEABLE で確保し、ロック中の領域へ fill(void* dst) -> bool で直接書かせる。失敗したら空 (確保分は解放)。
template <class Fill>
UniqueGlobalMem AllocGlobalFilled(size_t size, Fill&& fill)
{
    UniqueGlobalMem mem{ GlobalAlloc(GMEM_MOVEABLE, size) };
    if (!mem) {
        return {};
    }
    void* ptr = GlobalLock(mem.get());
    if (!ptr) {
        return {};
    }
    const bool ok = fill(ptr);
    GlobalUnlock(mem.get());
    if (!ok) {
        return {};
    }
    return mem;
}

// try_open が成功するまで、interval_ms おきに attempts 回まで試す。
template <class TryOpen, class Wait>
bool RetryOpen(TryOpen&& try_open, Wait&& wait, int attempts, DWORD interval_ms)
{
    for (int i = 1;; ++i) {
        if (try_open()) {
            return true;
        }
        if (i >= attempts) {
            return false;
        }
        wait(interval_ms);
    }
}

class ClipboardSession {
public:
    // ほかのプロセス (クリップボードの履歴・リモートデスクトップなど) が一瞬開いていると OpenClipboard は失敗するので、
    // 10ms おきに 5 回まで開き直す。押したその場で終わるコピーなので、UI を止めるのは開けなかったときの 4 回の Sleep
    // (タイマーの分解能に切り上がる) だけで済ませる。
    explicit ClipboardSession(HWND hwnd) noexcept
        : open_(RetryOpen([hwnd] { return ::OpenClipboard(hwnd) != FALSE; }, [](DWORD ms) static { ::Sleep(ms); }, 5, 10))
    {
        if (open_) {
            ::EmptyClipboard();
        }
    }
    ~ClipboardSession()
    {
        if (open_) {
            ::CloseClipboard();
        }
    }
    ClipboardSession(const ClipboardSession&) = delete;
    ClipboardSession& operator=(const ClipboardSession&) = delete;

    explicit operator bool() const noexcept
    {
        return open_;
    }

private:
    bool open_;
};

// EmptyClipboard より前にバッファを確保できるよう、構築と SetClipboardData を分離する。
// 確保失敗時に既存クリップボードを破壊しないための土台 (WriteClipboardDiagram 参照)。
inline UniqueGlobalMem BuildGlobalZeroTerminated(std::string_view text) noexcept
{
    return AllocGlobalFilled(text.size() + 1, [text](void* p) noexcept {
        auto* dest = static_cast<char*>(p);
        std::char_traits<char>::copy(dest, text.data(), text.size());
        dest[text.size()] = '\0';
        return true;
    });
}

inline bool CommitClipboardGlobal(UINT format, UniqueGlobalMem mem) noexcept
{
    if (format == 0 || !mem) {
        return false;
    }
    if (!SetClipboardData(format, mem.get())) {
        return false;
    }
    mem.release();
    return true;
}

// UTF-8 を GlobalAlloc 先へ直接 UTF-16 変換する。巨大な全選択コピーで中間 wstring
// (UTF-8 byte 数ぶんの上限確保) とそのコピーを持たないため。失敗時は空。
inline UniqueGlobalMem BuildGlobalWideFromUtf8(std::string_view utf8) noexcept
{
    if (utf8.empty() || utf8.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    const int src_len = static_cast<int>(utf8.size());
    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), src_len, nullptr, 0);
    if (wide_len <= 0) {
        return {};
    }
    return AllocGlobalFilled((static_cast<size_t>(wide_len) + 1) * sizeof(wchar_t), [&](void* p) noexcept {
        auto* dst = static_cast<wchar_t*>(p);
        const int written = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), src_len, dst, wide_len);
        dst[wide_len] = L'\0';
        return written == wide_len;
    });
}

// HTML Format 仕様: https://learn.microsoft.com/windows/win32/dataxchg/html-clipboard-format
// ヘッダ内の各オフセットは UTF-8 バイト位置で 10 桁ゼロ埋め。
namespace cf_html_detail {

inline constexpr std::string_view kHeaderFormat = "Version:0.9\r\nStartHTML:{:010}\r\nEndHTML:{:010}\r\nStartFragment:{:010}\r\nEndFragment:{:010}\r\n";
// 4 つの {:010} はどれも 10 桁になるので、ヘッダの長さは値によらず一定。
inline constexpr size_t kHeaderSize = kHeaderFormat.size() + 4 * (10 - std::string_view("{:010}").size());
inline constexpr std::string_view kHtmlPrefix = "<html>\r\n<body>\r\n<!--StartFragment-->";
inline constexpr std::string_view kHtmlSuffix = "<!--EndFragment-->\r\n</body>\r\n</html>";

} // namespace cf_html_detail

constexpr size_t CfHtmlPayloadSize(size_t fragment_size) noexcept
{
    using namespace cf_html_detail;
    return kHeaderSize + kHtmlPrefix.size() + fragment_size + kHtmlSuffix.size();
}

// dst に CfHtmlPayloadSize(fragment.size()) バイトの CF_HTML ペイロードを書く (NUL 終端は含まない)。
inline void WriteCfHtmlPayload(char* dst, std::string_view fragment_utf8) noexcept
{
    using namespace cf_html_detail;
    const size_t start_html = kHeaderSize;
    const size_t start_fragment = start_html + kHtmlPrefix.size();
    const size_t end_fragment = start_fragment + fragment_utf8.size();
    const size_t end_html = end_fragment + kHtmlSuffix.size();
    char* p = std::format_to(dst, kHeaderFormat, start_html, end_html, start_fragment, end_fragment);
    assert(p == dst + kHeaderSize);
    p = std::ranges::copy(kHtmlPrefix, p).out;
    p = std::ranges::copy(fragment_utf8, p).out;
    std::ranges::copy(kHtmlSuffix, p);
}

// CF_HTML ペイロードを GlobalAlloc 先に直接組み立てる (中間 std::string のコピーを持たない)。
inline UniqueGlobalMem BuildGlobalCfHtml(std::string_view fragment_utf8) noexcept
{
    const size_t size = CfHtmlPayloadSize(fragment_utf8.size());
    return AllocGlobalFilled(size + 1, [&](void* p) noexcept {
        auto* dst = static_cast<char*>(p);
        WriteCfHtmlPayload(dst, fragment_utf8);
        dst[size] = '\0';
        return true;
    });
}

// CF_DIB (32bpp トップダウン BGRA) のバイト数。色テーブルは 32bpp では要らない。桁あふれなら 0。
inline size_t DibTotalBytes(UINT width, UINT height) noexcept
{
    if (width == 0 || height == 0) {
        return 0;
    }
    const size_t stride = static_cast<size_t>(width) * 4; // 32bpp は常に 4 バイト境界
    if (height > (std::numeric_limits<size_t>::max() - sizeof(BITMAPINFOHEADER)) / stride) {
        return 0;
    }
    return sizeof(BITMAPINFOHEADER) + stride * height;
}

// ヘッダに続くピクセル領域 (dst + sizeof(header)) には呼び出し側がトップダウン 32bpp BGRA を width*4*height バイト書く。
// CF_DIB を載せれば Windows が CF_BITMAP / CF_DIBV5 を自動合成するので、広く貼り付けられる。
inline void WriteDibHeader(void* dst, UINT width, UINT height) noexcept
{
    auto* bih = static_cast<BITMAPINFOHEADER*>(dst);
    *bih = {};
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = static_cast<LONG>(width);
    bih->biHeight = -static_cast<LONG>(height); // 負 = トップダウン
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = static_cast<DWORD>(static_cast<size_t>(width) * 4 * height);
}

// ダイアグラム (Mermaid) をクリップボードへコピーする統合書き込み。
// "image/svg+xml": Office 2016+ や Inkscape がベクタ画像として認識。
// CF_DIB:          画像。Paint / チャット / Office などへの貼り付け用。基本形式。
// CF_UNICODETEXT:  SVG マークアップ原文のテキストフォールバック。
// 並び順 = 優先度。ベクタを優先する貼り付け先のため SVG を先頭に積む。
// 戻り値: 画像 (CF_DIB) が載れば true。画像は必ず載せる基本形式なので、画像が無ければクリップボードに触れずに false を返す
//         (SVG だけ載せて失敗と知らせない)。svg/テキストはベストエフォートの付加形式。
inline bool WriteClipboardDiagram(HWND hwnd, UniqueGlobalMem dib, std::string_view svg_utf8) noexcept
{
    if (!dib) {
        return false;
    }
    // EmptyClipboard より前に各バッファを確保する (HTML 経路と同じ「揃ってから開く」方針)。
    UniqueGlobalMem svg_unicode = BuildGlobalWideFromUtf8(svg_utf8);
    UniqueGlobalMem svg_utf8_mem = BuildGlobalZeroTerminated(svg_utf8);

    ClipboardSession session(hwnd);
    if (!session) {
        return false;
    }

    // CommitClipboardGlobal は空のペイロードを飛ばす。
    static const UINT cf_svg = RegisterClipboardFormatW(L"image/svg+xml");
    CommitClipboardGlobal(cf_svg, std::move(svg_utf8_mem));
    const bool dib_committed = CommitClipboardGlobal(CF_DIB, std::move(dib));
    CommitClipboardGlobal(CF_UNICODETEXT, std::move(svg_unicode));
    return dib_committed;
}

// plain_text_utf8: 書式付きに対応していないアプリ向けのフォールバック (UTF-8)。
// 戻り値: 何も載せられなければ false (載せる物が無いときは true)。
inline bool WriteClipboardHtml(HWND hwnd, std::string_view fragment_utf8, std::string_view plain_text_utf8) noexcept
{
    if (fragment_utf8.empty() && plain_text_utf8.empty()) {
        return true;
    }
    // EmptyClipboard で既存内容を破壊しないよう、ペイロードを揃えてからセッションを開く。
    UniqueGlobalMem html = fragment_utf8.empty() ? UniqueGlobalMem{} : BuildGlobalCfHtml(fragment_utf8);
    UniqueGlobalMem plain = BuildGlobalWideFromUtf8(plain_text_utf8);
    if (!html && !plain) {
        return false;
    }
    ClipboardSession session(hwnd);
    if (!session) {
        return false;
    }

    static const UINT cf_html = RegisterClipboardFormatW(L"HTML Format");
    const bool html_committed = CommitClipboardGlobal(cf_html, std::move(html));
    const bool plain_committed = CommitClipboardGlobal(CF_UNICODETEXT, std::move(plain));
    return html_committed || plain_committed;
}
