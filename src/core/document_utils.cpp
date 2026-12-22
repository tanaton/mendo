#include "document_utils.h"
#include "document.h"
#include "ascii_util.h"
#include "file_io.h"
#include "profiler.h"
#include "string_convert.h"
#include "utf8_codec.h"
#include <emmintrin.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <ranges>

namespace {

// ダブルクリック選択時の文字種カテゴリ。同じカテゴリが連続する code point を 1 単語として扱う。
enum class CharCategory : uint8_t {
    // 英数字・_ とラテン文字・ギリシャ文字・キリル文字・ハングル。空白で語を区切る文字体系なので、
    // UAX#29 と同じく混ざっても 1 語にする (「API를」「café」)。
    Word,
    Hiragana,
    Katakana,
    Han,
    FullwidthAlnum,
    Other,
};

constexpr CharCategory CategorizeCodePoint(uint32_t cp) noexcept
{
    if (cp < 0x80) {
        return ascii_util::IsAsciiWordChar(static_cast<char>(cp)) ? CharCategory::Word : CharCategory::Other;
    }
    // ラテン文字・IPA・結合文字・ギリシャ文字・キリル文字・ラテン拡張追加 (ベトナム語)。
    // 結合文字を含めるのは NFD (e + U+0301) の語を切らないため。× ÷ とギリシャ文字の ; · は記号なので除く。
    if (((cp >= 0xC0 && cp <= 0x2AF) || (cp >= 0x300 && cp <= 0x52F) || (cp >= 0x1E00 && cp <= 0x1EFF)) &&
        cp != 0xD7 && cp != 0xF7 && cp != 0x37E && cp != 0x387) {
        return CharCategory::Word;
    }
    // 漢字の繰り返し記号など (々〆〇) は漢字と同じ語にする。
    if (cp == 0x3005 || cp == 0x3006 || cp == 0x3007) {
        return CharCategory::Han;
    }
    if (cp >= 0x3041 && cp <= 0x309F) {
        return CharCategory::Hiragana;
    }
    if ((cp >= 0x30A0 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0xFF65 && cp <= 0xFF9F)) {
        return CharCategory::Katakana;
    }
    if ((cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FFFF)) {
        return CharCategory::Han;
    }
    // ハングルの音節・字母・互換字母・半角字母。
    if ((cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3131 && cp <= 0x318E) ||
        (cp >= 0xA960 && cp <= 0xA97C) || (cp >= 0xD7B0 && cp <= 0xD7FB) || (cp >= 0xFFA0 && cp <= 0xFFDC)) {
        return CharCategory::Word;
    }
    if ((cp >= 0xFF10 && cp <= 0xFF19) || (cp >= 0xFF21 && cp <= 0xFF3A) || (cp >= 0xFF41 && cp <= 0xFF5A)) {
        return CharCategory::FullwidthAlnum;
    }
    return CharCategory::Other;
}

template <typename SV>
WordBoundary FindWordBoundariesImpl(SV text, uint32_t pos) noexcept
{
    WordBoundary result;
    if (text.empty()) {
        return result;
    }
    if (pos >= text.size()) {
        pos = static_cast<uint32_t>(text.size()) - 1;
    }
    pos = utf8_codec::SnapToCpStart(text, pos);

    const auto here = utf8_codec::DecodeAt(text, pos);
    const auto cat = CategorizeCodePoint(here.cp);
    if (cat == CharCategory::Other) {
        return result;
    }

    uint32_t start = pos;
    while (start > 0) {
        const auto prev = utf8_codec::DecodePrev(text, start);
        if (CategorizeCodePoint(prev.cp) != cat) {
            break;
        }
        start -= prev.len;
    }

    uint32_t end = pos + here.len;
    while (end < text.size()) {
        const auto next = utf8_codec::DecodeAt(text, end);
        if (CategorizeCodePoint(next.cp) != cat) {
            break;
        }
        end += next.len;
    }

    result.start = start;
    result.end = end;
    return result;
}

} // namespace

WordBoundary FindWordBoundaries(std::string_view text, uint32_t pos) noexcept
{
    return FindWordBoundariesImpl(text, pos);
}

WordBoundary FindWordBoundaries(std::wstring_view text, uint32_t pos) noexcept
{
    return FindWordBoundariesImpl(text, pos);
}

namespace {
// runs は start 昇順で重ならない。
const TextRun* RunContaining(std::span<const TextRun> runs, uint32_t pos) noexcept
{
    // pos を含みうるのは start <= pos の最後の run だけ。
    const auto it = std::ranges::upper_bound(runs, pos, {}, &TextRun::start);
    if (it == runs.begin()) {
        return nullptr;
    }
    const TextRun& run = *std::prev(it);
    return pos < run.start + run.length ? &run : nullptr;
}

} // namespace

std::string_view TextWithoutImages(const Node& heading, std::string& scratch)
{
    if (!heading.has_images()) {
        return heading.GetText();
    }
    scratch.clear();
    ForEachTextOutsideImages(heading.GetText(), heading.runs(), [&](std::string_view part) {
        scratch.append(part);
        return true;
    });
    return scratch;
}

std::string_view TocHeadingText(const Node& heading, std::string& scratch)
{
    if (!heading.has_images() && !heading.GetText().contains('\n')) {
        return heading.GetText();
    }
    scratch.clear();
    ForEachTextOutsideImages(heading.GetText(), heading.runs(), [&](std::string_view part) {
        if (scratch.empty() || scratch.back() == ' ') {
            part.remove_prefix(std::min(part.find_first_not_of(' '), part.size()));
        }
        scratch.append(part);
        return true;
    });
    std::ranges::replace(scratch, '\n', ' ');
    while (!scratch.empty() && scratch.back() == ' ') {
        scratch.pop_back();
    }
    return scratch;
}

namespace {

// node の pos を含む run。表はセルごとに run を持ち、pos は linearized 形式 (concat_text) の offset。
// base は run の start を node のテキストの位置に直す差 (表のセルの開始位置)。無ければ (セルの区切り文字も) run は null。
struct NodeRunHit {
    const TextRun* run = nullptr;
    uint32_t base = 0;
};

NodeRunHit FindRunAt(const Node& node, uint32_t pos) noexcept
{
    const auto* tbl = node.table_data();
    if (!tbl) {
        return { RunContaining(node.runs(), pos), 0 };
    }
    const size_t idx = tbl->CellIndexAt(pos);
    if (idx >= tbl->CellCount()) {
        return {};
    }
    const uint32_t base = tbl->cell_text_starts[idx];
    // 区切り文字の位置は前のセルに当たるので、セルの終端で外す。
    if (pos - base >= tbl->CellLength(idx)) {
        return {};
    }
    return { RunContaining(tbl->CellRuns(idx), pos - base), base };
}

} // namespace

std::optional<LinkHit> FindLinkHitAtPosition(const Node& node, uint32_t text_pos)
{
    const auto link_urls = node.view_link_urls();
    const TextRun* run = FindRunAt(node, text_pos).run;
    if (!run || !run->has_link() || static_cast<size_t>(run->link_url_index) >= link_urls.size()) {
        return std::nullopt;
    }
    const auto index = static_cast<uint32_t>(run->link_url_index);
    return LinkHit{ link_urls[index], index };
}

std::optional<ImageHit> FindImageHitAtPosition(const Node& node, uint32_t text_pos)
{
    const auto [run, base] = FindRunAt(node, text_pos);
    if (!run || !run->image()) {
        return std::nullopt;
    }
    return ImageHit{ node.image_src(*run), ImageAlt(node.GetText().substr(base), *run), base + run->start };
}

NodeWordRange FindNodeWordBoundaries(std::span<const Node> nodes, size_t node, uint32_t pos) noexcept
{
    // インライン数式と画像は 1 つの塊として描くので、どこを指しても範囲全体を選ぶ。
    if (const auto [run, base] = FindRunAt(nodes[node], pos); run && (run->math() || run->image())) {
        const uint32_t start = base + run->start;
        return { node, start, node, start + run->length };
    }
    const std::string_view text = nodes[node].GetText();
    const auto wb = FindWordBoundaries(text, pos);
    if (!wb.found()) {
        return {};
    }
    const auto category = CategorizeCodePoint(utf8_codec::DecodeAt(text, wb.start).cp);
    NodeWordRange r{ node, wb.start, node, wb.end };
    // 空白の無い長い語 (base64 など) は 2 つ以上の継ぎ目をまたぐ。
    while (r.start == 0 && r.start_node > 0 && JoinsPrevInline(nodes[r.start_node])) {
        const std::string_view prev = nodes[r.start_node - 1].GetText();
        if (prev.empty() || CategorizeCodePoint(utf8_codec::DecodePrev(prev, static_cast<uint32_t>(prev.size())).cp) != category) {
            break;
        }
        --r.start_node;
        r.start = FindWordBoundaries(prev, static_cast<uint32_t>(prev.size()) - 1).start;
    }
    while (r.end == nodes[r.end_node].GetText().size() && JoinsNextInline(nodes, r.end_node)) {
        const std::string_view next = nodes[r.end_node + 1].GetText();
        if (next.empty() || CategorizeCodePoint(utf8_codec::DecodeAt(next, 0).cp) != category) {
            break;
        }
        ++r.end_node;
        r.end = FindWordBoundaries(next, 0).end;
    }
    return r;
}

WordBoundary FindLineBoundaries(const Node& node, uint32_t pos) noexcept
{
    const std::string_view text = node.GetText();
    size_t begin = 0;
    size_t end = text.size();
    if (const auto* tbl = node.table_data()) {
        const size_t cell = tbl->CellIndexAt(pos);
        if (cell >= tbl->CellCount()) {
            return {};
        }
        begin = tbl->cell_text_starts[cell];
        end = begin + tbl->CellLength(cell);
    }
    const size_t at = std::clamp<size_t>(pos, begin, end);
    if (const size_t before = text.substr(begin, at - begin).rfind('\n'); before != std::string_view::npos) {
        begin += before + 1;
    }
    if (const size_t after = text.substr(at, end - at).find('\n'); after != std::string_view::npos) {
        end = at + after;
    }
    return { static_cast<uint32_t>(begin), static_cast<uint32_t>(end) };
}

namespace {

// text_equal は、テキスト (表なら NodeTableData を除く) が一致すると分かっているとき true。
bool NodeContentEquals(const Node& a, const Node& b, bool text_equal = false) noexcept
{
    if (a.type != b.type || a.alert_type != b.alert_type || a.quote_depth != b.quote_depth ||
        a.quote_outer_indent != b.quote_outer_indent || a.indent_level != b.indent_level || a.line_count != b.line_count ||
        a.heading_level != b.heading_level || a.code_language != b.code_language || a.flags_ != b.flags_ ||
        a.list_number() != b.list_number()) {
        return false;
    }
    const auto* at = a.table_data();
    // 表のテキストは concat_text そのものなので、NodeTableData の比較に任せて 2 回比べない
    return (at ? *at == *b.table_data() : text_equal || a.GetText() == b.GetText()) && std::ranges::equal(a.runs(), b.runs()) &&
           std::ranges::equal(a.view_link_urls(), b.view_link_urls()) && std::ranges::equal(a.image_srcs(), b.image_srcs());
}

} // namespace

UnchangedEnds FindUnchangedEnds(std::span<const Node> old_nodes, std::span<const Node> new_nodes, const RawCommonPrefix& prefix) noexcept
{
    UnchangedEnds ends{ .old_count = old_nodes.size(), .new_count = new_nodes.size() };
    const size_t common = std::min(ends.old_count, ends.new_count);
    const auto in_common_prefix = [&prefix](const Node& a, const Node& b) noexcept {
        const std::string_view ta = a.GetText();
        const std::string_view tb = b.GetText();
        if (ta.size() != tb.size() || !IsSubrangeOf(ta, prefix.old_raw) || !IsSubrangeOf(tb, prefix.new_raw)) {
            return false;
        }
        const auto offset = static_cast<size_t>(ta.data() - prefix.old_raw.data());
        return offset == static_cast<size_t>(tb.data() - prefix.new_raw.data()) && offset + ta.size() <= prefix.length;
    };
    while (ends.head < common && NodeContentEquals(old_nodes[ends.head], new_nodes[ends.head], in_common_prefix(old_nodes[ends.head], new_nodes[ends.head]))) {
        ++ends.head;
    }
    while (ends.head + ends.tail < common &&
           NodeContentEquals(old_nodes[ends.old_count - 1 - ends.tail], new_nodes[ends.new_count - 1 - ends.tail])) {
        ++ends.tail;
    }
    return ends;
}

std::vector<std::pair<size_t, size_t>> PairChangedDiagrams(std::span<const Node> old_nodes, std::span<const Node> new_nodes, const UnchangedEnds& ends)
{
    const auto diagrams_in = [](std::span<const Node> nodes, size_t begin, size_t end) static {
        std::vector<size_t> indices;
        std::ranges::copy_if(std::views::iota(begin, end), std::back_inserter(indices), [nodes](size_t i) { return nodes[i].type == NodeType::Diagram; });
        return indices;
    };
    const auto old_diagrams = diagrams_in(old_nodes, ends.head, ends.OldTailBegin());
    const auto new_diagrams = diagrams_in(new_nodes, ends.head, ends.NewTailBegin());
    if (old_diagrams.size() != new_diagrams.size()) {
        return {};
    }
    return std::views::zip(old_diagrams, new_diagrams) | std::ranges::to<std::vector<std::pair<size_t, size_t>>>();
}

int MapDiagramAcrossReload(std::span<const Node> old_nodes, std::span<const Node> new_nodes, const UnchangedEnds& ends, size_t old_index)
{
    if (const auto mapped = ends.MapUnchanged(old_index)) {
        return static_cast<int>(*mapped);
    }
    const auto pairs = PairChangedDiagrams(old_nodes, new_nodes, ends);
    const auto it = std::ranges::find(pairs, old_index, &std::pair<size_t, size_t>::first);
    return it != pairs.end() ? static_cast<int>(it->second) : -1;
}

int FindNodeBySourceOffset(std::span<const Node> nodes, size_t diff_offset) noexcept
{
    // 本文の位置を持たないノードは前のノードの位置を受け継いでいるので、同じ位置の先頭のノードを返す。
    const auto it = std::ranges::upper_bound(nodes, diff_offset, {}, &Node::SourceOffset);
    if (it == nodes.begin()) {
        return -1;
    }
    return static_cast<int>(std::ranges::lower_bound(nodes, std::prev(it)->SourceOffset(), {}, &Node::SourceOffset) - nodes.begin());
}

namespace {

// nuls は s の NUL の数。
void ReplaceNulls(std::string& s, size_t nuls)
{
    if (nuls == 0) {
        return;
    }
    // U+FFFD は 3 byte なので、伸ばしてから後ろから詰める。
    constexpr std::string_view kFffd = utf8_codec::kReplacementUtf8;
    size_t src = s.size();
    s.resize(src + nuls * (kFffd.size() - 1));
    char* const data = s.data();
    for (size_t dst = s.size(); src > 0;) {
        const char c = data[--src];
        if (c != '\0') {
            data[--dst] = c;
            continue;
        }
        dst -= kFffd.size();
        std::memcpy(data + dst, kFffd.data(), kFffd.size());
    }
}

// CRLF と CR を LF 1 つにし、NUL の数を返す。CR と NUL を 16 バイトずつ一緒に探して 1 回の走査で済ませる
// (行ごとに探して詰める形より速い。BM_NormalizeSource/crlf が 20.2 → 13.7ms)。CR と NUL は UTF-8 の途中のバイトと衝突しない。
size_t NormalizeNewlines(std::string& s)
{
    // 最初の CR か NUL までは find_first_of で飛ばす (LF だけの文書は下の走査より速い。BM_NormalizeSource/lf が 7.8 → 6.8ms)
    const size_t first = std::string_view{ s }.find_first_of(std::string_view{ "\r\0", 2 });
    if (first == std::string_view::npos) {
        return 0;
    }
    const size_t n = s.size();
    char* const data = s.data();
    size_t src = first;
    size_t dst = first;
    size_t nuls = 0;
    // src の before バイト後の CR までを詰めて LF を置く。CR の後の LF は捨てる。
    const auto take_cr = [&](size_t before) {
        std::memmove(data + dst, data + src, before);
        src += before + 1;
        dst += before;
        data[dst++] = '\n';
        if (src < n && data[src] == '\n') {
            ++src;
        }
    };
    const __m128i cr = _mm_set1_epi8('\r');
    const __m128i zero = _mm_setzero_si128();
    while (n - src >= 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + src));
        const auto cr_mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr)));
        const auto nul_mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, zero)));
        if (cr_mask == 0) {
            nuls += static_cast<size_t>(std::popcount(nul_mask));
            if (dst != src) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(data + dst), v);
            }
            src += 16;
            dst += 16;
            continue;
        }
        // 数えるのは詰めた分だけ (CR の後ろは次に読む 16 バイトで数える)。
        const auto before = static_cast<size_t>(std::countr_zero(cr_mask));
        nuls += static_cast<size_t>(std::popcount(nul_mask & ((1u << before) - 1)));
        take_cr(before);
    }
    while (src < n) {
        if (data[src] == '\r') {
            take_cr(0);
            continue;
        }
        nuls += data[src] == '\0' ? 1 : 0;
        data[dst++] = data[src++];
    }
    s.resize(dst);
    return nuls;
}

} // namespace

void NormalizeSource(std::string& s)
{
    MENDO_PROFILE("NormalizeSource");
    ReplaceNulls(s, NormalizeNewlines(s));
}

bool IsSafeUrlScheme(std::string_view url) noexcept
{
    return ascii_util::istarts_with(url, "http://") || ascii_util::istarts_with(url, "https://") || ascii_util::istarts_with(url, "mailto:");
}

std::string PercentDecode(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned int byte = 0;
        if (s[i] == '%' && i + 2 < s.size() && std::from_chars(s.data() + i + 1, s.data() + i + 3, byte, 16).ptr == s.data() + i + 3) {
            out += static_cast<char>(byte);
            i += 2;
            continue;
        }
        out += s[i];
    }
    return out;
}

namespace {

template <typename Str>
void AppendPercentEncoded(Str& out, unsigned char b)
{
    constexpr char kHex[] = "0123456789ABCDEF";
    out += '%';
    out += kHex[b >> 4];
    out += kHex[b & 0x0F];
}

std::string EncodeShellUnsafeChars(std::string_view url)
{
    std::string out;
    out.reserve(url.size());
    for (const char ch : url) {
        const auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c == 0x7F || c == '"') {
            AppendPercentEncoded(out, c);
        }
        else {
            out += ch;
        }
    }
    return out;
}

// 幅を持たずに見た目だけを変える文字。双方向の上書き (U+202E など) は並びを入れ替えて別の行き先に見せられる。
constexpr bool IsInvisibleFormatChar(uint32_t cp) noexcept
{
    return cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) || cp == 0xAD || cp == 0x061C || cp == 0x180E || (cp >= 0x200B && cp <= 0x200F) ||
           (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF || (cp >= 0xFFF9 && cp <= 0xFFFB) ||
           (cp >= 0xE0000 && cp <= 0xE007F);
}

void AppendWithInvisibleEncoded(std::wstring& out, std::wstring_view text)
{
    for (uint32_t pos = 0; pos < text.size();) {
        const auto [cp, len] = utf8_codec::DecodeAt(text, pos);
        if (IsInvisibleFormatChar(cp)) {
            char utf8[4];
            for (const char ch : std::string_view(utf8, utf8_codec::EncodeCp(cp, utf8))) {
                AppendPercentEncoded(out, static_cast<unsigned char>(ch));
            }
        }
        else {
            out.append(text.substr(pos, len));
        }
        pos += len;
    }
}

} // namespace

std::wstring ToDisplayUrl(std::wstring_view text)
{
    std::wstring out;
    // %XX にしても短くはならないので、長い入力は中を切って残る両端の分だけを見る。
    if (text.size() > MAX_DISPLAY_URL_LEN * 2) {
        out.reserve(MAX_DISPLAY_URL_LEN * 2);
        AppendWithInvisibleEncoded(out, text.substr(0, MAX_DISPLAY_URL_LEN));
        AppendWithInvisibleEncoded(out, text.substr(text.size() - MAX_DISPLAY_URL_LEN));
    }
    else {
        AppendWithInvisibleEncoded(out, text);
    }
    if (out.size() > MAX_DISPLAY_URL_LEN) {
        constexpr auto kHalf = static_cast<uint32_t>(MAX_DISPLAY_URL_LEN / 2);
        const uint32_t head = utf8_codec::SnapToCpStart(out, kHalf);
        const uint32_t tail = utf8_codec::SnapToCpStart(out, static_cast<uint32_t>(out.size()) - (kHalf - 1));
        out.replace(head, tail - head, L"…");
    }
    return out;
}

LinkClickResult ClassifyLinkClick(std::string_view url, std::wstring_view doc_path)
{
    LinkClickResult result;
    if (url.empty()) {
        return result;
    }
    if (url[0] == '#') {
        result.type = LinkClickResult::Type::Anchor;
        result.target = PercentDecode(url.substr(1));
        return result;
    }
    if (IsEmbeddedPath(url)) {
        result.type = LinkClickResult::Type::Embedded;
        result.path = string_convert::Utf8ToWide(url);
        return result;
    }
    if (IsSafeUrlScheme(url)) {
        result.type = LinkClickResult::Type::ExternalUrl;
        result.target = EncodeShellUnsafeChars(url);
        return result;
    }
    // 埋め込みの文書には文書のフォルダが無い。res/ の元のファイルからの相対パスで書いたライセンスへのリンクだけを読み替える。
    if (IsEmbeddedPath(doc_path)) {
        if (url == LICENSES_LINK_IN_EMBEDDED) {
            result.type = LinkClickResult::Type::Embedded;
            result.path = LICENSES_PATH;
        }
        return result;
    }
    if (doc_path.empty()) {
        return result;
    }
    // ローカルのファイルは Markdown だけを mendo で開く。ShellExecute に渡すと実行ファイルも起動できてしまう。
    const auto hash = url.find('#');
    auto path = ResolveLocalPath(url.substr(0, hash), path_util::ParentDirectory(doc_path));
    if (path.empty() || !path_util::IsMarkdownFile(path)) {
        return result;
    }
    std::string anchor = hash == std::string_view::npos ? std::string{} : PercentDecode(url.substr(hash + 1));
    // 開き直すとリロードになり履歴も積まれるので、同じ文書なら見出しへ飛ぶだけにする。
    if (path_util::iequal(path, std::filesystem::path(doc_path).lexically_normal().native())) {
        if (!anchor.empty()) {
            result.type = LinkClickResult::Type::Anchor;
            result.target = std::move(anchor);
        }
        return result;
    }
    result.type = LinkClickResult::Type::LocalFile;
    result.target = std::move(anchor);
    result.path = std::move(path);
    return result;
}

LinkDestination DescribeLinkDestination(std::string_view url, std::wstring_view doc_path)
{
    using Type = LinkClickResult::Type;
    auto result = ClassifyLinkClick(url, doc_path);
    const auto describe = [&]() -> LinkDestination {
        switch (result.type) {
        case Type::None:
        case Type::ExternalUrl:
            return { string_convert::Utf8ToWide(url), result.type == Type::ExternalUrl };
        case Type::Anchor:
            return { L"#" + string_convert::Utf8ToWide(result.target), true };
        case Type::Embedded:
        case Type::LocalFile:
            if (!result.target.empty()) {
                result.path += L'#';
                result.path += string_convert::Utf8ToWide(result.target);
            }
            return { std::move(result.path), true };
        }
        std::unreachable();
    };
    auto dest = describe();
    dest.text = ToDisplayUrl(dest.text);
    return dest;
}

std::wstring ResolveLocalPath(std::string_view src, std::wstring_view doc_dir)
{
    if (src.contains("://")) {
        return {};
    }
    // "my%20images/a.png" のようなエンコード済みの記述も多いので、デコードしてから引く。
    // "a.png?raw=true" や "guide.md?plain=1" の ? から後ろは GitHub への指定で、ファイル名には使えない文字なので外す。
    const auto decoded = PercentDecode(src.substr(0, src.find('?')));
    // 制御文字は Windows のファイル名に使えない
    if (std::ranges::any_of(decoded, [](char c) { return static_cast<unsigned char>(c) < 0x20; })) {
        return {};
    }
    std::filesystem::path local_path(string_convert::Utf8ToWide(decoded));
    if (!path_util::IsLocalPath(local_path.native())) {
        return {};
    }
    if (local_path.is_relative()) {
        // \\?\ 付きの文書フォルダのまま結合すると、.. で \\?\UNC\host へ抜けられる。
        auto base = path_util::ToWin32Path(doc_dir);
        if (!base) {
            return {};
        }
        local_path = std::filesystem::path(std::move(*base)) / local_path;
    }
    // canonical() は symlink の解決でファイルシステムを叩くので、UI 同期パスでは absolute() + lexically_normal() を使う。
    std::error_code ec;
    const auto abs_path = std::filesystem::absolute(local_path, ec);
    if (ec) {
        return {};
    }
    auto resolved = abs_path.lexically_normal().wstring();
    // ドライブ名のほかのコロンは、スキーム (javascript: など) か NTFS の代替データストリーム。
    if (resolved.find(L':', 2) != std::wstring::npos) {
        return {};
    }
    return resolved;
}
