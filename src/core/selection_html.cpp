#include "selection_html.h"
#include "ascii_util.h"
#include "document_utils.h"
#include "file_io.h"
#include "syntax.h"
#include "theme_palette.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <ranges>
#include <span>
#include <string>
#include <utility>

namespace {

// 範囲外の node index を飛ばしながら選択範囲内のノードを走査し、fn(i, node, start, end) にノード内の選択範囲を渡す。
template <class Fn>
void ForEachSelectedNode(std::span<const Node> nodes, const TextSelection& selection, Fn&& fn)
{
    const int first = std::max(selection.start_node, 0);
    const int last = std::min(selection.end_node, static_cast<int>(nodes.size()) - 1);
    for (int i = first; i <= last; ++i) {
        const auto [start, end] = selection.ClampedRange(i, nodes[i].GetText().size());
        fn(i, nodes[i], start, end);
    }
}

constexpr const theme_palette::SharedColors& PaletteFor(bool dark_mode) noexcept
{
    return dark_mode ? theme_palette::kDark : theme_palette::kLight;
}

using ascii_util::AppendHtmlEscaped;

struct InlineState {
    uint8_t flags = 0;
    int16_t link_url_index = -1;
    bool operator==(const InlineState&) const = default;
};

struct InlineTag {
    uint8_t flag;
    std::string_view open;
    std::string_view close;
};
constexpr InlineTag kInlineTags[]{
    { TextRun::kBold,          "<strong>", "</strong>" },
    { TextRun::kItalic,        "<em>",     "</em>"     },
    { TextRun::kStrikethrough, "<s>",      "</s>"      },
    { TextRun::kCode,          "<code>",   "</code>"   },
};

// 開く順: <a> → kInlineTags の順 (<strong> → <em> → <s> → <code>。code は最内側)。
// s.link_url_index は InlineStateOf が link_urls の範囲に収めたもの。
void OpenInline(std::string& out, const InlineState& s, std::span<const std::string_view> link_urls)
{
    if (s.link_url_index >= 0) {
        out.append("<a href=\"");
        AppendHtmlEscaped(out, link_urls[static_cast<size_t>(s.link_url_index)]);
        out.append("\">");
    }
    for (const auto& tag : kInlineTags) {
        if (s.flags & tag.flag) {
            out.append(tag.open);
        }
    }
}

void CloseInline(std::string& out, const InlineState& s)
{
    for (const auto& tag : kInlineTags | std::views::reverse) {
        if (s.flags & tag.flag) {
            out.append(tag.close);
        }
    }
    if (s.link_url_index >= 0) {
        out.append("</a>");
    }
}

// 貼り付け先で読み込まれても外部アクセスの経路にならない src か。http(s) とスキームの無い相対パスだけ通す。
// javascript: / file: / C:\ などのスキームと、認証付きで取りに行かれる //host・\\host (UNC) は外す。
// ブラウザは解析前に先頭の制御文字・空白と途中のタブ・改行を捨てるので、それに合わせて判定する。
bool IsSafeImageSrc(std::string_view src)
{
    src.remove_prefix(std::ranges::find_if(src, [](char c) static { return static_cast<unsigned char>(c) > 0x20; }) - src.begin());
    std::string s;
    std::ranges::copy_if(src, std::back_inserter(s), [](char c) static { return c != '\t' && c != '\n' && c != '\r'; });
    if (ascii_util::istarts_with(s, "http://") || ascii_util::istarts_with(s, "https://")) {
        return true;
    }
    if (s.empty() || (s.size() >= 2 && path_util::IsPathSlash(s[0]) && path_util::IsPathSlash(s[1]))) {
        return false;
    }
    // スキームの ':' はパス・クエリ・フラグメントより前にしか現れない。
    const size_t p = s.find_first_of(":/\\?#");
    return p == std::string::npos || s[p] != ':';
}

// 範囲外の番号と危険なスキームのリンクは外す。画像の印はタグにならないので比べない (画像の前後でリンクを閉じない)。
InlineState InlineStateOf(const TextRun& r, std::span<const std::string_view> link_urls)
{
    InlineState s{ static_cast<uint8_t>(r.flags & ~TextRun::kImage), r.link_url_index };
    if (s.link_url_index >= 0 &&
        (static_cast<size_t>(s.link_url_index) >= link_urls.size() || !IsSafeUrlScheme(link_urls[static_cast<size_t>(s.link_url_index)]))) {
        s.link_url_index = -1;
    }
    return s;
}

// src は外部へのアクセスにならないものだけ記述値のまま出す (相対パスは貼付先で解決できないが仕様上の限界)。
// alt は image の alt のうち [start, end) にかかる文字。
void AppendImageTag(std::string& out, std::string_view src, std::string_view text, const TextRun& image, uint32_t start, uint32_t end)
{
    out.append("<img");
    if (IsSafeImageSrc(src)) {
        out.append(" src=\"");
        AppendHtmlEscaped(out, src);
        out.append("\"");
    }
    out.append(" alt=\"");
    if (const uint32_t b = std::max(start, image.start), e = std::min(end, image.start + image.length); b < e && !ImageAlt(text, image).empty()) {
        AppendHtmlEscaped(out, text.substr(b, e - b));
    }
    out.append("\">");
}

// runs は start 昇順・非重複で並ぶ前提。run 境界単位で処理することで
// 同一 state 区間の比較を run あたり 1 回に抑える。owner はリンク URL と画像の src を引くノード (表のセルは表のノード)。
void AppendInlineHtml(
    std::string& out,
    const Node& owner,
    std::string_view text,
    std::span<const TextRun> runs,
    uint32_t start, uint32_t end)
{
    assert(end <= text.size());
    if (start >= end) {
        return;
    }
    const auto link_urls = owner.view_link_urls();

    InlineState current;
    // current のタグを開いている。例外で抜けると書きかけの out は捨てられるので、閉じるのは正常に書き終えたときだけでよい。
    bool opened = false;
    const auto close = [&] {
        if (std::exchange(opened, false)) {
            CloseInline(out, current);
        }
    };
    // 書く直前に呼ぶ。開いていれば何もしない。
    const auto open = [&] {
        if (!std::exchange(opened, true)) {
            OpenInline(out, current, link_urls);
        }
    };
    size_t run_idx = 0;
    uint32_t pos = start;

    while (pos < end) {
        while (run_idx < runs.size() && runs[run_idx].start + runs[run_idx].length <= pos) {
            ++run_idx;
        }

        const TextRun* const next = run_idx < runs.size() ? &runs[run_idx] : nullptr;
        // pos を含む run。run の隙間なら null で、次の run まで既定スタイル。
        const TextRun* const run = next && next->start <= pos ? next : nullptr;
        const uint32_t segment_end = std::min(end, run ? run->start + run->length : next ? next->start
                                                                                         : end);
        if (const InlineState s = run ? InlineStateOf(*run, link_urls) : InlineState{}; s != current) {
            close();
            current = s;
        }

        if (run && run->image()) {
            // alt でなく <img> を 1 つ出す。
            open();
            AppendImageTag(out, owner.image_src(*run), text, *run, pos, end);
            pos = segment_end;
            continue;
        }

        // 数式は区切り ($ / $$) を除いた TeX だけを出す。
        const uint32_t delim = run ? MathDelimiterLength(text, *run) : 0;
        uint32_t batch = run ? std::max(pos, run->start + delim) : pos;
        const uint32_t text_end = run ? std::min(segment_end, run->start + run->length - delim) : segment_end;
        // LF の位置で区切り、連続する非 LF 区間をまとめて AppendHtmlEscaped に渡す。
        while (batch < text_end) {
            const auto* lf_ptr = static_cast<const char*>(
                std::memchr(text.data() + batch, '\n', text_end - batch));
            const uint32_t lf_pos = lf_ptr ? static_cast<uint32_t>(lf_ptr - text.data()) : text_end;

            if (batch < lf_pos) {
                open();
                AppendHtmlEscaped(out, text.substr(batch, lf_pos - batch));
            }

            if (lf_ptr) {
                close();
                out.append("<br>");
                batch = lf_pos + 1;
            }
            else {
                batch = text_end;
            }
        }
        pos = segment_end;
    }
    close();
}

// 添字は SyntaxTokenType。Plain は span を付けない。
using theme_palette::SharedColors;
constexpr uint32_t SharedColors::* kSyntaxColors[]{
    nullptr,
    &SharedColors::syntax_keyword,
    &SharedColors::syntax_type,
    &SharedColors::syntax_string,
    &SharedColors::syntax_number,
    &SharedColors::syntax_comment,
    &SharedColors::syntax_preprocessor,
    &SharedColors::syntax_function,
    &SharedColors::syntax_inserted,
    &SharedColors::syntax_deleted,
};
static_assert(std::size(kSyntaxColors) == std::to_underlying(SyntaxTokenType::Deleted) + 1);

void AppendSyntaxHighlightedSpan(std::string& out, std::string_view chunk, SyntaxTokenType type, const SharedColors& palette)
{
    const auto color = kSyntaxColors[std::to_underlying(type)];
    if (!color) {
        AppendHtmlEscaped(out, chunk);
        return;
    }
    out.append("<span style=\"color:");
    ascii_util::AppendHexColor(out, palette.*color);
    out.append("\">");
    AppendHtmlEscaped(out, chunk);
    out.append("</span>");
}

// tokens は start 昇順・非重複の前提。トークンの隙間は Plain として出力する。
void AppendHighlightedCode(
    std::string& out,
    std::string_view text,
    std::span<const SyntaxToken> tokens,
    uint32_t start, uint32_t end,
    const theme_palette::SharedColors& palette)
{
    uint32_t pos = start;
    for (const auto& tok : tokens) {
        const uint32_t tok_end = tok.start + tok.length;
        if (tok_end <= pos) {
            continue;
        }
        if (tok.start >= end) {
            break;
        }
        if (tok.start > pos) {
            AppendHtmlEscaped(out, text.substr(pos, tok.start - pos));
            pos = tok.start;
        }
        const uint32_t seg_end = std::min(tok_end, end);
        AppendSyntaxHighlightedSpan(out, text.substr(pos, seg_end - pos), tok.type, palette);
        pos = seg_end;
        if (pos >= end) {
            break;
        }
    }
    if (pos < end) {
        AppendHtmlEscaped(out, text.substr(pos, end - pos));
    }
}

constexpr std::string_view kCodeBlockClose = "</code></pre>";

// font-family をテーマのフォント候補から組むためにコンパイル時に連結する。
constexpr std::string BuildCodeBlockStyleTail()
{
    std::string s = ";padding:16px;border-radius:6px;overflow:auto;font-family:";
    for (const std::wstring_view name : theme_palette::kMonospaceFontCandidates) {
        s += '\'';
        for (const wchar_t c : name) {
            if (c >= 0x80) {
                throw "font candidate must be ASCII"; // 定数評価中なのでコンパイルエラーになる
            }
            s += static_cast<char>(c);
        }
        s += "',";
    }
    s += "monospace;font-size:13px;line-height:1.45;\"><code>";
    return s;
}

// constexpr の std::string は定数評価の外へ持ち出せないので固定長配列に写す。
constexpr auto kCodeBlockStyleTailBuf = [] {
    std::array<char, BuildCodeBlockStyleTail().size()> buf{};
    std::ranges::copy(BuildCodeBlockStyleTail(), buf.begin());
    return buf;
}();
constexpr std::string_view kCodeBlockStyleTail(kCodeBlockStyleTailBuf.data(), kCodeBlockStyleTailBuf.size());
void AppendCodeBlockOpen(std::string& out, bool dark_mode)
{
    const auto& palette = PaletteFor(dark_mode);
    out.append("<pre style=\"background-color:");
    ascii_util::AppendHexColor(out, palette.code_bg);
    // ダーク時のみテキスト色を明示する（ライトは呼び出し側の親要素の色を継承）。
    if (dark_mode) {
        out.append(";color:");
        ascii_util::AppendHexColor(out, palette.code_text);
    }
    out.append(kCodeBlockStyleTail);
}

void AppendTableCellStyle(std::string& out, TableAlign align, bool dark_mode)
{
    out.append(" style=\"border:1px solid ");
    ascii_util::AppendHexColor(out, PaletteFor(dark_mode).rule);
    out.append(";padding:6px 13px");
    out.append(align == TableAlign::Center  ? ";text-align:center"
               : align == TableAlign::Right ? ";text-align:right"
                                            : "");
    out.append(";\"");
}

// start / end は concat_text の offset。プレーンテキスト版と同じく読み順の範囲で切り取り、
// 範囲にかかる最初の行から最後の行までを出す。範囲外のセルは表の形を保つため空セルにする。
void AppendTableHtml(std::string& out, const Node& node, uint32_t start, uint32_t end, bool dark_mode)
{
    const auto* tbl = node.table_data();
    // [start, end) は呼び出し側で concat_text (= GetText) の長さにクランプ済み。
    if (start >= end) {
        return;
    }
    const auto col_count = static_cast<size_t>(tbl->col_count);

    // 行のセル文字範囲 [行頭セルの開始, 行末セルの終端] は読み順で単調なので、範囲にかかりうる行帯を二分探索で求める。
    const auto row_begin = [&](size_t r) {
        return tbl->CellTextStart(r, 0);
    };
    const auto row_end = [&](size_t r) {
        return tbl->CellTextEnd(r, col_count - 1);
    };
    const auto rows = std::views::iota(size_t{ 0 }, static_cast<size_t>(tbl->row_count));
    size_t first_row = static_cast<size_t>(std::ranges::partition_point(rows, [&](size_t r) { return row_end(r) < start; }) - rows.begin());
    size_t end_row = static_cast<size_t>(std::ranges::partition_point(rows, [&](size_t r) { return row_begin(r) <= end; }) - rows.begin());
    // 端の行は、選択文字を持つセルがあるか、行全体が選択範囲に含まれるときだけ出す。
    // 区切り文字だけにかかる行は出さず、全選択では空セルだけの行 (空のヘッダ行など) も落とさない。
    const auto row_selected = [&](size_t r) {
        if (start <= row_begin(r) && row_end(r) <= end) {
            return true;
        }
        return std::ranges::any_of(std::views::iota(size_t{ 0 }, col_count), [&](size_t c) {
            return std::max(start, tbl->CellTextStart(r, c)) < std::min(end, tbl->CellTextEnd(r, c));
        });
    };
    while (first_row < end_row && !row_selected(first_row)) {
        ++first_row;
    }
    while (end_row > first_row && !row_selected(end_row - 1)) {
        --end_row;
    }
    if (first_row >= end_row) {
        return;
    }

    // セルの開きタグは列と見出し行かどうかだけで決まるので、表ごとに 1 回だけ組み立てる。
    std::vector<std::string> open_tags(col_count * 2);
    for (size_t c = 0; c < col_count; c++) {
        for (const bool header : { false, true }) {
            auto& tag = open_tags[c * 2 + header];
            tag = header ? "<th" : "<td";
            AppendTableCellStyle(tag, tbl->ColAlign(c), dark_mode);
            tag += '>';
        }
    }

    out.append("<table style=\"border-collapse:collapse;\">");
    std::string_view section_close;
    for (size_t r = first_row; r < end_row; r++) {
        const bool header_row = tbl->IsHeaderRow(r);
        if (const std::string_view close = header_row ? "</thead>" : "</tbody>"; close != section_close) {
            out.append(section_close);
            out.append(header_row ? "<thead>" : "<tbody>");
            section_close = close;
        }

        const std::string_view close_tag = header_row ? "</th>" : "</td>";
        out.append("<tr>");
        for (size_t c = 0; c < col_count; c++) {
            out.append(open_tags[c * 2 + header_row]);
            const uint32_t cell_start = tbl->CellTextStart(r, c);
            const uint32_t cell_end = tbl->CellTextEnd(r, c);
            AppendInlineHtml(out, node, tbl->GetCellText(r, c), tbl->GetCellRuns(r, c),
                             std::clamp(start, cell_start, cell_end) - cell_start, std::clamp(end, cell_start, cell_end) - cell_start);
            out.append(close_tag);
        }
        out.append("</tr>");
    }
    out.append(section_close);
    out.append("</table>");
}

// 開いている引用とリストを外側から積む。引用の中の段落・リスト・コード・表は同じ <blockquote> に入れる。
// リストの各段の <li> は次の項目かその段を出るまで開いたままにし、loose list の本文や項目内のコードブロック・
// 入れ子のリスト (LI の後ろに別ノードで並ぶ) を同じ <li> に入れる。
class HtmlContainerStack {
public:
    explicit HtmlContainerStack(std::string& out) noexcept : out_(out)
    {}

    // node を含まない入れ物を閉じ、node の引用を開く。node が項目なら <li> も開く (同じリストの続きなら前の </li> を閉じる)。
    void Enter(const Node& node)
    {
        const auto outside = std::ranges::find_if_not(open_, [&](const Container& c) { return Contains(c, node); });
        CloseDownTo(static_cast<size_t>(outside - open_.begin()));
        for (int depth = QuoteDepth(); depth < node.quote_depth; ++depth) {
            out_.append("<blockquote>");
            open_.push_back({ .quote_depth = depth + 1, .quote_group = node.blockquote_group });
        }
        if (IsListItem(node)) {
            EnterListItem(node);
        }
    }

    void CloseAll()
    {
        CloseDownTo(0);
    }

private:
    struct Container {
        int quote_depth = 0; // 引用なら自身の深さ、リストなら項目のある深さ
        int quote_group = 0; // 引用だけ
        int indent = -1;     // リストだけ。引用は -1
        bool ordered = false;
        int32_t next_number = 0;

        constexpr bool is_list() const noexcept
        {
            return indent >= 0;
        }
    };

    // リストは、同じ引用の深さなら段以上のインデントが項目の中。引用の深さが変わるノードは、その引用が項目の中で
    // 始まったとき (段より深いインデント) だけ含める。リストを出た直後の引用もインデントが上がるため。
    static constexpr bool Contains(const Container& c, const Node& node) noexcept
    {
        if (!c.is_list()) {
            return node.quote_depth >= c.quote_depth && node.blockquote_group == c.quote_group;
        }
        return node.quote_depth == c.quote_depth ? node.indent_level >= c.indent
                                                 : node.quote_depth > c.quote_depth && node.indent_level > c.indent;
    }

    int QuoteDepth() const noexcept
    {
        return open_.empty() ? 0 : open_.back().quote_depth;
    }

    void EnterListItem(const Node& node)
    {
        const bool ordered = node.list_ordered();
        const int32_t number = node.list_number();
        const bool same_level = !open_.empty() && open_.back().is_list() && open_.back().indent == node.indent_level && open_.back().quote_depth == node.quote_depth;
        // 番号が続かない番号付きは別のリスト ("1. a" の後の "1) b" 等)。
        if (same_level && open_.back().ordered == ordered && (!ordered || open_.back().next_number == number)) {
            out_.append("</li>");
            open_.back().next_number = number + 1;
            return;
        }
        if (same_level) {
            CloseDownTo(open_.size() - 1);
        }
        if (!ordered) {
            out_.append("<ul>");
        }
        else if (number == 1) {
            out_.append("<ol>");
        }
        else {
            std::format_to(std::back_inserter(out_), "<ol start=\"{}\">", number);
        }
        open_.push_back({ .quote_depth = node.quote_depth, .indent = node.indent_level, .ordered = ordered, .next_number = number + 1 });
    }

    void CloseDownTo(size_t count)
    {
        for (; open_.size() > count; open_.pop_back()) {
            const Container& c = open_.back();
            out_.append(!c.is_list() ? "</blockquote>" : c.ordered ? "</li></ol>"
                                                                   : "</li></ul>");
        }
    }

    std::string& out_;
    std::vector<Container> open_;
};

// node の [start, end) を、数式の区切り ($ / $$) と画像の置き換え文字を除いた断片に分けて順に fn へ渡す。
// 画像の alt は残す (alt を文字として写す)。
template <class Fn>
void ForEachCopiedSlice(const Node& node, uint32_t start, uint32_t end, Fn&& fn)
{
    const std::string_view text = node.GetText();
    uint32_t pos = start;
    // run は start 昇順で、表のセルも読み順に見るので、飛ばす範囲は前から順に来る。
    const auto skip = [&](uint32_t from, uint32_t to) {
        from = std::max(from, pos);
        to = std::min(to, end);
        if (from >= to) {
            return;
        }
        if (pos < from) {
            fn(text.substr(pos, from - pos));
        }
        pos = to;
    };
    // base は runs の位置を node のテキストの位置に直す差 (表のセルの開始位置)。
    const auto skip_delimiters = [&](std::string_view local, std::span<const TextRun> runs, uint32_t base) {
        for (const auto& r : runs) {
            const uint32_t run_start = base + r.start;
            if (run_start >= end) {
                break;
            }
            if (r.image() && ImageAlt(local, r).empty()) {
                skip(run_start, run_start + r.length);
            }
            else if (const uint32_t delim = MathDelimiterLength(local, r); delim > 0) {
                skip(run_start, run_start + delim);
                skip(run_start + r.length - delim, run_start + r.length);
            }
        }
    };
    if (const auto* tbl = node.table_data()) {
        // 数式と画像の無い表 (大半) はセルを回らない。run はセルより桁違いに少ない。
        if (std::ranges::any_of(tbl->all_runs, [](const TextRun& r) static noexcept { return r.math() || r.image(); })) {
            const size_t cells = tbl->CellCount();
            for (size_t idx = tbl->CellIndexAt(start); idx < cells && tbl->cell_text_starts[idx] < end; ++idx) {
                if (tbl->cell_run_starts[idx] == tbl->cell_run_starts[idx + 1]) {
                    continue;
                }
                skip_delimiters(tbl->CellText(idx), tbl->CellRuns(idx), tbl->cell_text_starts[idx]);
            }
        }
    }
    else {
        skip_delimiters(text, node.runs(), 0);
    }
    if (pos < end) {
        fn(text.substr(pos, end - pos));
    }
}

// 選んだ範囲のバイト数の和。コピーの文字列の予約に使う (ノード全体で見積もると、巨大な表の数セルだけのコピーで
// ノード全体分を確保する)。
size_t SelectedBytes(std::span<const Node> nodes, const TextSelection& selection)
{
    size_t bytes = 0;
    ForEachSelectedNode(nodes, selection, [&bytes](int, const Node&, uint32_t start, uint32_t end) {
        bytes += end > start ? end - start : 0;
    });
    return bytes;
}

} // namespace

std::string ExtractSelectedText(std::span<const Node> nodes, const TextSelection& selection)
{
    if (!selection.active()) {
        return {};
    }

    // CF_UNICODETEXT は CRLF が慣例で、LF だけでは改行しないアプリがあるため、
    // ノード内の改行 (コード行・BR・表の行区切り) も CRLF にする。本文は読み込み時に LF へ正規化済み。
    // 予約は選択の大きさだけにし、CR で増える分は伸ばす。先に正確な長さを数えて 1 回で確保する 2 パスは、全選択
    // (100MB 級) の伸長で一時的に旧新のバッファを持つのを避けるだけなのでやめた。
    std::string result;
    result.reserve(SelectedBytes(nodes, selection));
    ForEachSelectedNode(nodes, selection, [&](int i, const Node& node, uint32_t start, uint32_t end) {
        // セルの中の改行 (<br>) は空白にし、貼り付けた先で表の行が割れないようにする。行の区切りだけの表 (大半) は調べない。
        const auto* const tbl = node.table_data();
        const std::string_view text = node.GetText();
        const bool has_cell_breaks = tbl && std::ranges::count(text, '\n') >= tbl->row_count;
        const auto in_cell = [&](const char* lf) {
            const auto pos = static_cast<uint32_t>(lf - text.data());
            return has_cell_breaks && pos + 1 != tbl->cell_text_starts[tbl->CellIndexAt(pos) + 1];
        };
        if (start < end) {
            ForEachCopiedSlice(node, start, end, [&](std::string_view s) {
                for (size_t lf = s.find('\n'); lf != std::string_view::npos; lf = s.find('\n')) {
                    result.append(s.substr(0, lf)).append(in_cell(s.data() + lf) ? " " : "\r\n");
                    s.remove_prefix(lf + 1);
                }
                result.append(s);
            });
        }
        if (i < selection.end_node && !JoinsNextInline(nodes, static_cast<size_t>(i))) {
            result.append("\r\n");
        }
    });
    return result;
}

std::string ExtractSelectedTextAsHtml(std::span<const Node> nodes, const TextSelection& selection, bool dark_mode)
{
    if (!selection.active()) {
        return {};
    }

    std::string out;
    // シンタックスハイライトの span やテーブルの style 属性でタグのオーバーヘッドが増える。
    // 3 倍の予約は 100MB 選択で 300MB を確保するため 2 倍に留め、超過分は成長に任せる。
    out.reserve(SelectedBytes(nodes, selection) * 2 + 128);

    HtmlContainerStack containers(out);
    ForEachSelectedNode(nodes, selection, [&](int i, const Node& node, uint32_t start, uint32_t end) {
        containers.Enter(node);
        // 区切ったテキストの並びは 1 つの要素にまとめ、間に元の改行を戻す。
        const bool opens = !node.continues_prev() || i == selection.start_node;
        const bool closes = !node.continues_next() || i == selection.end_node;
        const bool newline_before = !opens && node.newline_before_chunk();

        const auto wrap_inline = [&](std::string_view open, std::string_view close) {
            if (opens) {
                out.append(open);
            }
            else if (newline_before) {
                out.append("<br>");
            }
            AppendInlineHtml(out, node, node.GetText(), node.runs(), start, end);
            if (closes) {
                out.append(close);
            }
        };
        switch (node.type) {
        case NodeType::Heading: {
            const int level = node.heading_level;
            std::format_to(std::back_inserter(out), "<h{}>", level);
            AppendInlineHtml(out, node, node.GetText(), node.runs(), start, end);
            std::format_to(std::back_inserter(out), "</h{}>", level);
            break;
        }
        case NodeType::Paragraph:
            wrap_inline("<p>", "</p>");
            break;
        case NodeType::CodeBlock:
        case NodeType::Diagram:
            if (opens) {
                AppendCodeBlockOpen(out, dark_mode);
            }
            else if (newline_before) {
                out.push_back('\n');
            }
            if (start < end) {
                AppendHighlightedCode(out, node.GetText(), Tokenize(node.GetText(), node.code_language), start, end, PaletteFor(dark_mode));
            }
            if (closes) {
                out.append(kCodeBlockClose);
            }
            break;
        case NodeType::ListItem:
        case NodeType::TaskListItem: {
            const std::string_view head = node.type == NodeType::ListItem ? "<li>"
                                          : node.task_checked()          ? "<li><input type=\"checkbox\" checked disabled> "
                                                                         : "<li><input type=\"checkbox\" disabled> ";
            if (!IsLooseListItem(node)) {
                wrap_inline(head, "");
                break;
            }
            // loose の項目は吸った段落を段落と同じに包む。
            wrap_inline(std::string{ head }.append("<p>"), "</p>");
            break;
        }
        case NodeType::HorizontalRule:
            out.append("<hr>");
            break;
        case NodeType::Table:
            AppendTableHtml(out, node, start, end, dark_mode);
            break;
        }
    });
    containers.CloseAll();
    return out;
}
