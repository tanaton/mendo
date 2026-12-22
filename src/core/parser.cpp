#include "parser.h"
#include "ascii_util.h"
#include "emoji_shortcode_table.h"
#include "syntax.h"
#include "profiler.h"
#include "utility.h"
#include "utf8_codec.h"
#include "md4c.h"
#include <cassert>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <bit>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace {

// 装飾 span が付ける TextRun のフラグ。装飾でない span は 0。
constexpr uint8_t RunFlagOf(MD_SPANTYPE type) noexcept
{
    switch (type) {
    case MD_SPAN_STRONG:
        return TextRun::kBold;
    case MD_SPAN_EM:
        return TextRun::kItalic;
    case MD_SPAN_CODE:
        return TextRun::kCode;
    case MD_SPAN_DEL:
        return TextRun::kStrikethrough;
    case MD_SPAN_LATEXMATH:
        return TextRun::kMath;
    case MD_SPAN_LATEXMATH_DISPLAY:
        return TextRun::kMathDoubleDollar;
    default:
        return 0;
    }
}

// Node の深さ系フィールドは int8_t なので、極端に深い入れ子は最大値で頭打ちにする。
constexpr int8_t SaturateToInt8(int value) noexcept
{
    return static_cast<int8_t>(std::min(value, int{ std::numeric_limits<int8_t>::max() }));
}

// 裸の URL は空白か < まで続き、末尾の文の句読点と強調の記号、対になっていない ) を外す (cmark-gfm と同じ)。
constexpr std::string_view kBareUrlTerminators = " \t\n\v\f\r<";
constexpr std::string_view kBareUrlTrailers = "?!.,:;*_~'\")";

constexpr std::string_view TrimBareUrl(std::string_view url) noexcept
{
    auto unmatched = std::ranges::count(url, ')') - std::ranges::count(url, '(');
    while (!url.empty()) {
        const char last = url.back();
        if (last == ')' ? unmatched-- <= 0 : !kBareUrlTrailers.contains(last)) {
            break;
        }
        url.remove_suffix(1);
    }
    return url;
}

// "://" の後ろがホスト名で始まるか。GitHub と同じく、末尾の 2 つのラベルに _ のある名前は URL にしない。
constexpr bool StartsWithUrlHost(std::string_view rest) noexcept
{
    const auto is_host_char = [](char c) static noexcept {
        return ascii_util::IsAsciiWordChar(c) || c == '-' || c == '.' || static_cast<unsigned char>(c) >= 0x80;
    };
    const std::string_view host = rest.substr(0, static_cast<size_t>(std::ranges::find_if_not(rest, is_host_char) - rest.begin()));
    const size_t last_dot = host.rfind('.');
    const size_t second_dot = last_dot == std::string_view::npos || last_dot == 0 ? std::string_view::npos : host.rfind('.', last_dot - 1);
    return !host.empty() && host.front() != '.' && host.front() != '-' && !host.substr(second_dot == std::string_view::npos ? 0 : second_dot).contains('_');
}

// text の colon の ':' を含む裸の URL (begin より後ろで始まるもの)。無ければ空。md4c は点の無いホスト名・ポート・ASCII でない文字・
// 括弧などを含む裸の URL を途中までのリンクにもしないので、残ったものを GFM の規則で拾う (続く和文も GitHub と同じく含める)。
constexpr std::string_view FindBareUrl(std::string_view text, size_t begin, size_t colon) noexcept
{
    if (colon >= text.size() || !text.substr(colon).starts_with("://")) {
        return {};
    }
    size_t url_begin = colon;
    while (url_begin > begin && ascii_util::IsAsciiAlpha(text[url_begin - 1])) {
        --url_begin;
    }
    const std::string_view scheme = text.substr(url_begin, colon - url_begin);
    if ((!ascii_util::IEquals(scheme, "http") && !ascii_util::IEquals(scheme, "https")) || !StartsWithUrlHost(text.substr(colon + 3))) {
        return {};
    }
    const size_t end = std::min(text.find_first_of(kBareUrlTerminators, colon), text.size());
    return TrimBareUrl(text.substr(url_begin, end - url_begin));
}

// 絵文字の短縮名に使う文字 (:+1: や :e-mail:)。
constexpr bool IsShortcodeChar(char c) noexcept
{
    return ascii_util::IsAsciiLower(c) || ascii_util::IsAsciiDigit(c) || c == '_' || c == '+' || c == '-';
}

// GitHub が残す属性付き (<br clear="all">) も改行にする。
constexpr bool IsBrTag(std::string_view tag) noexcept
{
    return tag.size() > 3 && ascii_util::istarts_with(tag, "<br") && std::string_view{ " \t/>" }.contains(tag[3]);
}

// nodes・arena・tables・indices (NodeStorage) は、そのまま Document に渡す。
struct ParseContext : NodeStorage {
    std::stop_token stop_token;
    // md4c コールバックは 100MB 入力で 50 万回以上呼ばれるので、stop_requested() (atomic load) は 1024 回に 1 度見る。
    // 検知が最大 1024 回分遅れても、parse 全体に比べて無視できるので許容する。
    uint32_t cancel_check_counter = 0;
    bool cancel_requested = false;
    // コールバックで投げた例外。md_parse の後で投げ直す (NoThrowCallback)。
    std::exception_ptr callback_error;

    bool ShouldCancel() noexcept
    {
        if (cancel_requested) {
            return true;
        }
        if ((++cancel_check_counter & 0x3FFu) != 0u) {
            return false;
        }
        cancel_requested = stop_token.stop_requested();
        return cancel_requested;
    }

    // [id - 1] が脚注 id への参照数。md4c の ref_id はテーブル行の判定でも数えられて飛ぶので自前で数える。
    std::vector<uint32_t> footnote_ref_counts;
    // 最後に記録したソース位置。ノードの位置を単調非減少に保つ (本文の位置を持たないノードはこれを受け継ぐ)。
    size_t last_source_offset = 0;
    // 現在ノードの本文の位置を記録した。していなければ本文を原文と突き合わせられない。
    bool source_offset_recorded = false;

    // 装飾 span のネスト追跡は md4c 推奨のカウンタ方式。md4c は強調の入れ子に上限が無いので 8bit では数えない。
    // [std::countr_zero(RunFlagOf(type))] が span の種別ごとの深さ (フラグは uint8_t なので添字は 8 未満)。
    std::array<uint32_t, 8> span_depths{};
    // span_depths を TextRun のフラグビットに射影したキャッシュ。MakeRun のたびに 6 回
    // ビット操作するのではなく、span enter/leave のときだけ 1 回ビット OR/AND を更新する。
    // 不変式: kImage 以外の bit X が立っている <=> 対応する span_depths > 0 (kImage は BeginImage / EndImage が立てて消す)。
    uint8_t current_run_flags = 0;
    // 現在の <a> span に対応する current_link_urls のインデックス。-1 = リンク外。
    // CommonMark で <a> はネスト禁止のため leave までこの値が安定する。
    int16_t current_link_url_index = -1;

    // 現在ノード用のテキストと runs の蓄積スクラッチ。FinalizeCurrentNode で DocumentData::raw を
    // 指すか arena へコピーされる。runs は伸長のたびに確保し直さないよう、ここに貯めて 1 回だけコピーする。
    ReservedArray<char> current_text;
    std::vector<TextRun> current_runs;
    // 表の全セルの本文 (NodeTableData::concat_text) を組む置き場。表を閉じたら arena へ写し、空にして次の表で使い回す。
    ReservedArray<char> table_text;
    // 表の全セルの run (NodeTableData::all_runs) を組む置き場。表を閉じたら table_text と同じく arena へ写す。
    ReservedArray<TextRun> table_runs;
    // 文字参照を解いた href / src (AttributeText)。
    std::string attr_scratch;

    // active_text_buffer 内の「未確定 TextRun」の開始位置。同じ span 状態で連続する AppendDoc は 1 つにまとめ、
    // span 切替 / ブロック退出時に FlushPendingRun で確定する。
    uint32_t pending_run_start = 0;
    bool has_pending_run = false;

    int indent_level = 0;
    int blockquote_depth = 0;
    int blockquote_group_counter = 0; // 最外側 blockquote に入るたびに進める group ID（ネスト中は共有）
    int outermost_quote_indent = 0;   // 最外側 blockquote 進入時の indent_level（描画時のバー起点）
    size_t quote_first_node = 0;      // 最外側 blockquote の最初のノード番号（ノードを作らない引用では後続のノードを指す）

    // リスト追跡: 順序なしリストは -1、順序ありリストは次の番号 (0 以上)。
    std::vector<int> list_counter;

    Node* current_node = nullptr;

    // AppendDoc / FlushPendingRun のターゲットバッファのキャッシュ。本文を足すたびに通る hot path なので、
    // 毎回セル内かを判定せず、状態遷移点 (BeginNode / TD/TH 進入 / current_node clear) で更新したポインタを直接使う。
    // &current_text 以外を指すのはテーブルセル内 (table_text) のときだけ。
    ReservedArray<char>* active_text_buffer = nullptr;

    // 1 ノードの URL (リンク先か画像の src) の並び。各 URL は DocumentData::raw か arena 上にあり、FinalizeCurrentNode で配列だけ
    // arena へコピーする。数は典型的に 8 個以下で、そこではハッシュマップより線形 memcmp の方が速い。数が増えたノード
    // (表は全セルで 1 ノードのため数万 URL になりうる) だけ索引に切り替え、O(n^2) になるのを防ぐ。
    struct UrlList {
        static constexpr size_t kLinearScanMax = 8;
        std::vector<std::string_view> urls;
        std::unordered_map<std::string_view, uint32_t, StringTransparentHash> lookup;

        std::optional<size_t> Find(std::string_view url)
        {
            const size_t n = urls.size();
            if (n <= kLinearScanMax) {
                const auto it = std::ranges::find(urls, url);
                return it != urls.end() ? std::optional<size_t>{ static_cast<size_t>(it - urls.begin()) } : std::nullopt;
            }
            if (lookup.empty()) {
                for (size_t i = 0; i < n; ++i) {
                    lookup.emplace(urls[i], static_cast<uint32_t>(i));
                }
            }
            const auto it = lookup.find(url);
            return it != lookup.end() ? std::optional<size_t>{ it->second } : std::nullopt;
        }
        // url は Find で見つからなかったもの (InternUrl 済み)。番号を返す。
        size_t Add(std::string_view url)
        {
            urls.push_back(url);
            if (!lookup.empty()) {
                lookup.emplace(url, static_cast<uint32_t>(urls.size() - 1));
            }
            return urls.size() - 1;
        }
        void Clear() noexcept
        {
            urls.clear();
            lookup.clear();
        }
    };
    UrlList current_link_urls;

    // ネスト画像 (![a ![b](inner)](outer)) では最外側の src を採用するため深度を追跡する。
    int image_span_depth = 0;
    // 現在ノードの画像の src (image_slot の順)。FinalizeCurrentNode でリンク URL の後ろに続けて arena へコピーする。
    UrlList current_image_srcs;
    // 開いている最外側の画像の image_slot と、その範囲の始まり (active_text_buffer での位置)。
    // 画像の範囲は current_run_flags の kImage で示す。
    uint8_t current_image_slot = 0;
    size_t open_image_start = 0;

    // HTML ブロックの中。中身は出さない。
    bool in_html_block = false;
    // 直前が <br> の改行。HTML と同じく、続く空白と原文の改行は出さず、ブロックの末尾の改行も出さない。
    bool after_br_tag = false;

    // 今の見出しで置き換えた絵文字の短縮名 (HeadingAnchorText)。
    struct ReplacedShortcode {
        size_t pos;           // current_text での絵文字の位置
        size_t length;        // 絵文字のバイト数
        std::string_view raw; // 置き換える前の ":rocket:"
    };
    std::vector<ReplacedShortcode> heading_shortcodes;

    // 入力の全体。source_offset 計算と、md4c が渡すポインタが原文を指すかの判定に使う。
    std::string_view markdown;

    // 改行の位置で区切ると決めたが、まだ区切っていない。後に本文が続くときだけ区切り、末尾に空のノードを作らない。
    // 改行は足さずに数えて待ち、区切るときは 1 個を継ぎ目として取り除き、残り (空行) を続きの頭に置く。
    // 区切らずにブロックが終わったら前のノードに戻す。SOFTBR は代わりの空白を前のノードに足してから待つ。
    uint32_t pending_newlines = 0;
    bool pending_joined = false;

    // 現在ノードのテキストと runs のスクラッチを Node に確定してクリアする。BeginNode と EndNode から呼ぶ。
    // スクラッチの capacity は保持して次ノードで再利用する (確保回数削減のため)。
    void FinalizeCurrentNode()
    {
        CancelPendingSplit();
        FlushPendingRun();
        if (current_node) {
            if (!current_text.empty()) {
                // 原文とバイト一致するノードは arena にコピーせず DocumentData::raw を指す。span の記号や文字参照、
                // BR/SOFTBR を含むノードは一致しないが、比較は最初の違いで止まる。
                const std::string_view raw = source_offset_recorded ? markdown.substr(current_node->SourceOffset(), current_text.size()) : std::string_view{};
                current_node->SetText(raw == current_text ? raw : arena.CopyText(current_text.view()));
                current_node->line_count = static_cast<int32_t>(std::ranges::count(current_text, '\n'));
            }
            if (std::ranges::any_of(current_runs, &TextRun::math)) {
                indices.math_indices.push_back(CurrentNodeIndex());
            }
            if (!current_image_srcs.urls.empty()) {
                indices.image_indices.push_back(CurrentNodeIndex());
            }
            if (!current_runs.empty() || !current_link_urls.urls.empty() || !current_image_srcs.urls.empty()) {
                current_node->SetRefs(arena.CopyRefs(current_link_urls.urls, current_image_srcs.urls, current_runs));
            }
        }
        current_text.clear();
        current_runs.clear();
        current_link_urls.Clear();
        current_image_srcs.Clear();
    }

    // ノードを追加するのは BeginNode だけなので、最後に始めたノードは常に末尾にある。
    size_t CurrentNodeIndex() const noexcept
    {
        return nodes.size() - 1;
    }

    // current_node と active_text_buffer は対で管理する不変式があるため一括で nullptr に倒す。
    void EndNode()
    {
        FinalizeCurrentNode();
        current_node = nullptr;
        active_text_buffer = nullptr;
    }

    void BeginNode(NodeType type)
    {
        // UL/OL/QUOTE の進入はノードを閉じないので、LI の中の最初の子ブロックが始まる時点ではまだ LI が開いている。
        // テキストを持つ LI (tight な項目の入れ子のリストなど) には立てない (立つのは loose の項目と空の枠だけ)。
        if (current_node && IsListItem(*current_node) && current_text.empty()) {
            current_node->set_has_child_blocks();
        }
        FinalizeCurrentNode();
        current_node = &nodes.emplace_back();
        active_text_buffer = &current_text;
        current_node->type = type;
        current_node->indent_level = SaturateToInt8(indent_level);
        if (blockquote_depth > 0) {
            current_node->blockquote_group = blockquote_group_counter;
            current_node->quote_depth = SaturateToInt8(blockquote_depth);
            current_node->quote_outer_indent = SaturateToInt8(outermost_quote_indent);
        }
        current_node->SetSourceOffset(last_source_offset);
        source_offset_recorded = false;
    }

    // 区切るのは段落 (引用の中も含む)・コードブロック (図と ```math を除く) だけ。見出しやリスト項目は区切ると記号や下線が増え、
    // 図と数式は 1 つのコードから描く。
    bool CanSplitCurrentNode() const noexcept
    {
        // 画像の途中で区切ると、1 つの画像が前後のノードに 1 つずつ出る。
        if (active_text_buffer != &current_text || InImageRun()) {
            return false;
        }
        switch (current_node->type) {
        case NodeType::Paragraph:
            return true;
        // loose の項目は吸った段落を区切る。続きは段落にするので記号は増えない。tight な項目は余白が段落と違うので区切らない。
        case NodeType::ListItem:
        case NodeType::TaskListItem:
            return current_node->has_child_blocks();
        case NodeType::CodeBlock:
            return !IsDiagramLanguage(current_node->code_language) && current_node->code_language != SyntaxLanguage::LatexMath;
        default:
            return false;
        }
    }

    // 現在のノードをここで閉じ、同じ種別 (loose の項目なら段落) の続きのノードを始める。開いている装飾とリンクは続きにも掛ける。
    void SplitCurrentNode(bool newline_before)
    {
        const std::string_view link_url = OpenLinkUrl();
        const NodeType type = current_node->type;
        const SyntaxLanguage language = current_node->code_language;
        current_node->set_continues_next();
        BeginNode(IsListItem(*current_node) ? NodeType::Paragraph : type);
        current_node->code_language = language;
        current_node->set_continues_prev(newline_before);
        ResolveLinkUrlIndex(link_url);
    }

    bool HasPendingSplit() const noexcept
    {
        return pending_newlines > 0 || pending_joined;
    }

    // 続きの頭に置く空行が目安の長さを超えると、そこでまた区切りを待つので、待ちが無くなるまで繰り返す。
    void ApplyPendingSplit()
    {
        while (HasPendingSplit()) {
            const uint32_t newlines = std::exchange(pending_newlines, 0);
            pending_joined = false;
            SplitCurrentNode(newlines > 0);
            for (uint32_t k = 1; k < newlines; ++k) {
                AppendLineBreak("\n");
            }
        }
    }

    // 区切らずにブロックが終わるので、待っていた改行を前のノードに戻す。
    void CancelPendingSplit()
    {
        for (; pending_newlines > 0; --pending_newlines) {
            AppendDoc("\n");
        }
        pending_joined = false;
    }

    // chunk を先頭から target バイト付近で区切る位置 (target < chunk.size())。前後 kTextChunkWindow にある最後の空白の
    // 直後で区切り、空白が無ければ target の手前の文字の境目で区切る。
    // 語の途中で区切ると、見た目も語の途中で改行し、検索や語の選択も継ぎ目をつながないと切れる。後ろに必ず 1 バイト以上残す。
    static size_t FindChunkCut(std::string_view chunk, size_t target) noexcept
    {
        const size_t lo = target > kTextChunkWindow ? target - kTextChunkWindow : 0;
        const size_t hi = std::min(chunk.size() - 1, target + kTextChunkWindow);
        if (const size_t space = chunk.substr(lo, hi - lo).find_last_of(" \t"); space != std::string_view::npos) {
            return lo + space + 1;
        }
        // 文字の境目まで戻れないほど壊れた UTF-8 でも、区切りが進むよう target で切る。
        const size_t cut = utf8_codec::SnapToCpStart(chunk, static_cast<uint32_t>(target));
        return cut > 0 ? cut : target;
    }

    // 本文を足す。区切りを待っているか目安の長さを大きく超えるときだけ区切る。
    // 100MB の入力で数百万回呼ばれるので、ほとんどの呼び出しは比較だけで AppendDoc に進める
    // (表のセル内では current_text を使わないが、比べても結果は CanSplitCurrentNode で弾かれる)。
    [[msvc::forceinline]] void AppendSplittable(std::string_view chunk)
    {
        if (current_text.size() + chunk.size() > kTextChunkTarget + kTextChunkWindow || HasPendingSplit()) [[unlikely]] {
            chunk = SplitBeforeAppend(chunk);
        }
        AppendDoc(chunk);
    }

    // ':' を含む本文を、裸の URL をリンクに、絵文字の短縮名を絵文字に置き換えて足す。
    __declspec(noinline) void AppendProseWithColon(std::string_view chunk)
    {
        const std::string_view url_range = chunk.contains("://") ? BareUrlRange(chunk) : std::string_view{};
        size_t done = 0; // ここまで足した
        const auto append_until = [&](size_t end) {
            if (done < end) {
                AppendSplittable(chunk.substr(done, end - done));
            }
            done = end;
        };
        for (size_t colon = chunk.find(':'); colon != std::string_view::npos; colon = chunk.find(':', std::max(colon + 1, done))) {
            if (const std::string_view url = FindBareUrl(url_range, done, colon); !url.empty()) {
                append_until(static_cast<size_t>(url.data() - chunk.data()));
                AppendBareUrl(url);
                done += url.size();
                continue;
            }
            // 本文の ':' の後ろはたいてい短縮名でなく、すぐ終わる。文字の集合を渡す find_first_not_of は 1 回ごとの準備のほうが
            // 高くつく (BM_ParseLongLine/colons)。
            size_t close = colon + 1;
            while (close < chunk.size() && IsShortcodeChar(chunk[close])) {
                ++close;
            }
            if (close == chunk.size() || chunk[close] != ':') {
                continue;
            }
            if (const auto emoji = EmojiShortcodeTable::Find(chunk.substr(colon + 1, close - colon - 1))) {
                append_until(colon);
                if (current_node->type == NodeType::Heading) {
                    heading_shortcodes.push_back({ current_text.size(), emoji->size(), chunk.substr(colon, close + 1 - colon) });
                }
                AppendSplittable(*emoji);
                done = close + 1;
            }
        }
        append_until(chunk.size());
    }

    // chunk のうち裸の URL を拾う範囲。リンクの中と、chunk の後ろへ続く URL は除く (途中に強調や文字参照のある URL は chunk が
    // 分かれて届き、一部だけのリンクになる)。
    std::string_view BareUrlRange(std::string_view chunk) const noexcept
    {
        if (current_link_url_index >= 0 || !IsSubrangeOf(chunk, markdown)) {
            return {};
        }
        // 後ろに続くのが閉じの強調記号など、末尾から外す文字だけなら、URL は chunk で終わっている。
        const std::string_view rest = markdown.substr(static_cast<size_t>(chunk.data() - markdown.data()) + chunk.size());
        const size_t next = rest.find_first_not_of(kBareUrlTrailers);
        if (next == std::string_view::npos || kBareUrlTerminators.contains(rest[next]) || (rest[next] == '|' && active_text_buffer == &table_text)) {
            return chunk;
        }
        const size_t last_end = chunk.find_last_of(kBareUrlTerminators);
        return chunk.substr(0, last_end == std::string_view::npos ? 0 : last_end);
    }

    void AppendBareUrl(std::string_view url)
    {
        FlushPendingRun();
        // リンク先は今のノードに登録するので、入る前に区切る。
        if (HasPendingSplit()) {
            ApplyPendingSplit();
            RecordSourceOffset(url);
        }
        ResolveLinkUrlIndex(url);
        AppendSplittable(url);
        FlushPendingRun();
        current_link_url_index = -1;
    }

    // ブロックの末尾の <br> は、HTML の表示と同じく行を増やさない。装飾を閉じた後なら run が覆っているので残す。
    void DropBreakAtBlockEnd()
    {
        if (!std::exchange(after_br_tag, false)) {
            return;
        }
        if (pending_newlines > 0) {
            --pending_newlines;
        }
        else if (has_pending_run && active_text_buffer->view().ends_with('\n')) {
            active_text_buffer->pop_back();
        }
    }

    // 区切ってから、現在のノードに足す chunk の残りを返す。
    __declspec(noinline) std::string_view SplitBeforeAppend(std::string_view chunk)
    {
        if (HasPendingSplit()) {
            ApplyPendingSplit();
            RecordSourceOffset(chunk);
        }
        // 区切る処理は 1 か所にまとめる。コードの区切りを別の関数にして区切りの補助関数を呼ぶと、段落の長い 1 行の
        // 区切りが遅くなる (呼ばない関数として置くだけなら変わらないので、展開のされ方による)。
        std::string indent;
        while (current_text.size() + chunk.size() > kTextChunkTarget + kTextChunkWindow && CanSplitCurrentNode()) {
            const size_t line_begin = CodeLineBeginToMove(chunk);
            const bool move_line = line_begin != std::string_view::npos;
            size_t cut = 0;
            if (move_line) {
                // 行の頭に積んだ字下げは続きのノードへ移す。コードには run が無いので、テキストだけ直せばよい。
                FlushPendingRun();
                indent.assign(current_text.view().substr(line_begin));
                current_text.truncate(line_begin - 1);
            }
            else {
                cut = FindChunkCut(chunk, kTextChunkTarget - std::min(current_text.size(), kTextChunkTarget));
                AppendDoc(chunk.substr(0, cut));
            }
            SplitCurrentNode(move_line);
            if (!indent.empty()) {
                AppendDoc(indent);
                indent.clear();
            }
            chunk.remove_prefix(cut);
            RecordSourceOffset(chunk);
        }
        return chunk;
    }

    // コードブロックで、chunk を足す行がノード 1 つに収まるなら、その行の頭 (current_text での位置)。そうでなければ npos で、
    // 行の途中で区切る。前のノードが空になるときも、区切っても行の途中で区切るのと変わらないので npos。
    size_t CodeLineBeginToMove(std::string_view chunk) const noexcept
    {
        if (current_node->type != NodeType::CodeBlock) {
            return std::string_view::npos;
        }
        const size_t newline = current_text.view().rfind('\n');
        if (newline == std::string_view::npos || newline == 0) {
            return std::string_view::npos;
        }
        const size_t line_begin = newline + 1;
        return current_text.size() - line_begin + chunk.size() <= kTextChunkTarget + kTextChunkWindow ? line_begin : std::string_view::npos;
    }

    // 改行 ("\n" か、SOFTBR の代わりの " ") を足す。区切りの目安に近ければ、ここを区切りの候補にする。
    void AppendLineBreak(std::string_view text)
    {
        if (current_text.size() + kTextChunkWindow < kTextChunkTarget && !HasPendingSplit()) [[likely]] {
            AppendDoc(text);
            return;
        }
        AppendLineBreakNearSplit(text);
    }

    __declspec(noinline) void AppendLineBreakNearSplit(std::string_view text)
    {
        if (pending_newlines > 0 && text == "\n") {
            ++pending_newlines;
            return;
        }
        ApplyPendingSplit();
        if (current_text.size() + kTextChunkWindow < kTextChunkTarget || !CanSplitCurrentNode()) {
            AppendDoc(text);
            return;
        }
        if (text == "\n") {
            pending_newlines = 1;
            return;
        }
        AppendDoc(text);
        pending_joined = true;
    }

    // md4c は MD_TEXT_NULLCHAR / MD_TEXT_BR / MD_TEXT_SOFTBR や、CODE/LATEXMATH/HTML の改行・空白置換で
    // _T(""), _T("\n"), _T(" ") といった内部静的リテラルを text として渡すことがある。
    // 範囲外 (静的リテラル) なら記録せず、後続の実体テキストで設定する。脚注定義のように原文の途中から文書末尾へ
    // 移るノードは、ソース位置の単調増加 (FindNodeBySourceOffset の二分探索の前提) を崩すので記録しない。
    void RecordSourceOffset(std::string_view chunk) noexcept
    {
        if (!IsSubrangeOf(chunk, markdown)) {
            return;
        }
        auto offset = static_cast<size_t>(chunk.data() - markdown.data());
        // コードの字下げは静的な空白で届くので、1 行目が字下げされたコードでは本文が原文と突き合わず
        // arena へコピーになる。先に積んだ字下げが直前の原文と同じなら、そこから記録する。
        const size_t pending = active_text_buffer == &current_text ? current_text.size() : 0;
        if (pending > 0 && offset >= last_source_offset + pending && markdown.compare(offset - pending, pending, current_text.view()) == 0) {
            offset -= pending;
        }
        if (offset < last_source_offset) {
            return;
        }
        current_node->SetSourceOffset(offset);
        last_source_offset = offset;
        source_offset_recorded = true;
    }

    // md4c は tight list の LI 直下の段落を MD_BLOCK_P で囲まないため、LI 内で見出し / HR /
    // フェンス等の後に続く本文は current_node 無しで届く。loose list と同じ段落ノードを補って受け止める。
    void EnsureNodeForListItemText()
    {
        if (!current_node) {
            // 本文と span はリーフブロックの中でしか届かず、脚注定義の中身は行内要素だけなので、ここは必ず tight な LI の中。
            assert(!list_counter.empty());
            BeginNode(NodeType::Paragraph);
        }
    }

    TextRun MakeRun(uint32_t start, uint32_t length) const noexcept
    {
        return { .start = start, .length = length, .link_url_index = current_link_url_index, .flags = current_run_flags, .image_slot = current_image_slot };
    }

    // ノードを閉じても続きのノードへ登録し直せるよう、開いているリンクの URL を返す。無ければ空。
    std::string_view OpenLinkUrl() const noexcept
    {
        return current_link_url_index >= 0 ? std::string_view{ current_link_urls.urls[static_cast<size_t>(current_link_url_index)] } : std::string_view{};
    }

    // url を current_link_urls に登録し、インデックスを current_link_url_index にキャッシュする。
    void ResolveLinkUrlIndex(std::string_view url)
    {
        assert(current_node);
        const auto index = !url.empty() ? FindOrAddUrl(current_link_urls, url, kMaxLinkUrls) : std::nullopt;
        current_link_url_index = index ? static_cast<int16_t>(*index) : int16_t{ -1 };
    }

    // 同じ URL は 1 つの番号にまとめる (表のアイコンの画像など)。max_count を超えたら nullopt。
    std::optional<size_t> FindOrAddUrl(UrlList& list, std::string_view url, size_t max_count)
    {
        if (const auto found = list.Find(url)) {
            return found;
        }
        if (list.urls.size() >= max_count) {
            return std::nullopt;
        }
        return list.Add(InternUrl(url));
    }

    // md4c の href / 画像 src は原文を指すことが多いのでそのまま使う。参照定義の展開や脚注 URL のように
    // 原文の外にあるものだけ arena へコピーする。
    std::string_view InternUrl(std::string_view url)
    {
        return IsSubrangeOf(url, markdown) ? url : arena.CopyText(url);
    }

    // 最外側の画像に入る。中の文字 (alt) を画像の範囲にする。src が空か登録できない画像は alt を文字のまま出す。
    void BeginImage(const MD_SPAN_IMG_DETAIL& img)
    {
        const std::string_view src = AttributeText(img.src);
        if (src.empty()) {
            return;
        }
        const auto slot = FindOrAddUrl(current_image_srcs, src, kMaxImageSlots);
        if (!slot) {
            return;
        }
        current_image_slot = static_cast<uint8_t>(*slot);
        open_image_start = active_text_buffer->size();
        current_run_flags |= TextRun::kImage;
    }

    // alt を画像の run にしている最中か。src の無い画像の中は含まない (alt を装飾付きの文字として出す)。
    bool InImageRun() const noexcept
    {
        return current_run_flags & TextRun::kImage;
    }

    // 画像の範囲を閉じる前に呼ぶ。alt が空なら置き換える文字を置き、範囲を空にしない (空の範囲には画像を置けない)。
    void EndImageText()
    {
        if (InImageRun() && active_text_buffer->size() == open_image_start) {
            AppendDoc(kImagePlaceholder);
        }
    }

    void EndImage() noexcept
    {
        current_run_flags &= static_cast<uint8_t>(~TextRun::kImage);
        current_image_slot = 0;
    }

    // md4c は属性 (href / src / コードブロックの言語) の中の文字参照を解かずに MD_TEXT_ENTITY の部分として渡すので、ここで解く
    // (解かないと [a](?x=1&amp;y=2) が "&amp;" のまま開かれる)。文字参照の無い属性はそのまま返す。
    // 戻り値は次の呼び出しまで有効なので、残すなら InternUrl を通す。
    std::string_view AttributeText(const MD_ATTRIBUTE& attr)
    {
        const std::string_view whole{ attr.text, attr.size };
        if (whole.empty() || (attr.substr_types[0] == MD_TEXT_NORMAL && attr.substr_offsets[1] == attr.size)) {
            return whole;
        }
        attr_scratch.clear();
        for (size_t k = 0; attr.substr_offsets[k] < attr.size; ++k) {
            const auto sub = whole.substr(attr.substr_offsets[k], attr.substr_offsets[k + 1] - attr.substr_offsets[k]);
            char entity_buf[4];
            switch (attr.substr_types[k]) {
            case MD_TEXT_ENTITY:
                attr_scratch.append(ResolveHtmlEntity(sub, entity_buf));
                break;
            case MD_TEXT_NULLCHAR:
                break;
            default:
                attr_scratch.append(sub);
                break;
            }
        }
        return attr_scratch;
    }

    // テキストを現在のノードまたはセル (active_text_buffer) に追加する。
    // セル内の pending_run_start は table_text での位置で、FlushPendingRun が現在セルの開始 offset を引いて cell-local にする。
    void AppendDoc(std::string_view text)
    {
        ReservedArray<char>* const target = active_text_buffer;
        assert(target);
        // md4c は size 0 の text コールバックを発生させない契約 (md4c.c の MD_TEXT マクロで size > 0 ガード済) なので empty 判定は省く。
        if (!has_pending_run) {
            pending_run_start = static_cast<uint32_t>(target->size());
            has_pending_run = true;
        }
        target->append(text);
    }

    // DirectWrite は書式を付けるたびに範囲の並びを作り直すので、1 レイアウトに数万の装飾があると計測と描画が二乗で
    // 遅くなる。普通の文書が届かない数で打ち切り、残りは装飾なしのテキストにする。
    static constexpr size_t kMaxRunsPerText = 4096;

    // 未確定 TextRun を確定して runs に push する。装飾もリンクも無い run は出さない。runs の隙間は既定スタイル。
    // span 状態が変わる直前 (OnEnterSpan / OnLeaveSpan) と OnLeaveBlock の冒頭 (セルの終わりも含む) で呼ぶ。
    void FlushPendingRun()
    {
        if (!std::exchange(has_pending_run, false)) {
            return;
        }
        ReservedArray<char>* const buf = active_text_buffer;
        assert(buf);
        const bool plain = current_run_flags == 0 && current_link_url_index < 0;
        if (plain || buf->size() <= pending_run_start) {
            return;
        }
        const uint32_t length = static_cast<uint32_t>(buf->size() - pending_run_start);
        if (buf == &current_text) {
            if (current_runs.size() < kMaxRunsPerText) {
                current_runs.push_back(MakeRun(pending_run_start, length));
            }
            return;
        }
        // セル内: cell_text_starts / cell_run_starts の back() は TD/TH 進入時に積んだ現在セルの開始位置。
        auto* const tbl = current_node->table_data();
        if (table_runs.size() - tbl->cell_run_starts.back() < kMaxRunsPerText) {
            table_runs.push_back(MakeRun(pending_run_start - tbl->cell_text_starts.back(), length));
        }
    }
};

void BeginListItem(ParseContext* ctx, const MD_BLOCK_LI_DETAIL* li)
{
    const bool is_task = li->is_task;
    ctx->BeginNode(is_task ? NodeType::TaskListItem : NodeType::ListItem);
    if (is_task && (li->task_mark == 'x' || li->task_mark == 'X')) {
        ctx->current_node->set_task_checked();
    }
    // OL は start>=0、UL は番兵 -1。md4c は LI を UL/OL の直下にしか置かない。
    assert(!ctx->list_counter.empty());
    if (ctx->list_counter.back() >= 0) {
        ctx->current_node->set_list_number(ctx->list_counter.back()++);
    }
}

void BeginTable(ParseContext* ctx, const MD_BLOCK_TABLE_DETAIL* detail)
{
    ctx->BeginNode(NodeType::Table);
    ctx->indices.table_indices.emplace_back(ctx->CurrentNodeIndex());
    // Table ノードは必ず表を持つ (Node::table_data)。
    auto* const tbl = ctx->tables.emplace_back(std::make_unique<NodeTableData>()).get();
    ctx->current_node->set_table_data(tbl);
    // md4c から正確なテーブルサイズが渡されるので、要素数が決まる配列は一度に reserve して
    // 余りを持たせない。セル本文の長さは分からないので、table_text (入力の長さまで予約してある) に組む。
    const size_t total_rows = static_cast<size_t>(detail->head_row_count) + detail->body_row_count;
    // md4c は列数を 16 bit で持ち、各行をちょうどその数のセルで出す。
    tbl->col_count = static_cast<uint16_t>(detail->col_count);
    const size_t total_cells = total_rows * tbl->col_count;
    tbl->cell_text_starts.reserve(total_cells + 1);
    tbl->cell_run_starts.reserve(total_cells + 1);
    tbl->aligns.reserve(tbl->col_count);
}

void BeginTableCell(ParseContext* ctx, const MD_BLOCK_TD_DETAIL* detail)
{
    // セルの中身は行内要素だけなので、表の中では current_node は表ノードのまま。md4c は TH/TD を TR の中にしか置かない。
    auto* const cn = ctx->current_node;
    assert(cn && cn->type == NodeType::Table);
    auto* const tbl = cn->table_data();
    assert(tbl->row_count > 0);
    const size_t col = tbl->cell_text_starts.size() - static_cast<size_t>(tbl->row_count - 1) * tbl->col_count;
    assert(col < tbl->col_count);
    const bool first_row = (tbl->row_count == 1);
    if (col > 0) {
        ctx->table_text.push_back('\t');
    }
    else if (!first_row) {
        ctx->table_text.push_back('\n');
    }
    tbl->cell_text_starts.push_back(static_cast<uint32_t>(ctx->table_text.size()));
    tbl->cell_run_starts.push_back(static_cast<uint32_t>(ctx->table_runs.size()));
    ctx->active_text_buffer = &ctx->table_text;

    // 列単位の align は header 行 (1 行目) で決まる。col_count は BeginTable で確定済み。
    if (first_row) {
        tbl->aligns.push_back(static_cast<TableAlign>(detail->align));
    }
}

void LeaveTable(ParseContext* ctx)
{
    auto* const cn = ctx->current_node;
    assert(cn && cn->has_table());
    auto* const tbl = cn->table_data();
    // 番兵を積む。セルは md4c が全部出しているので、埋めるものは無い。
    assert(tbl->cell_text_starts.size() == tbl->CellCount());
    tbl->cell_text_starts.push_back(static_cast<uint32_t>(ctx->table_text.size()));
    tbl->cell_run_starts.push_back(static_cast<uint32_t>(ctx->table_runs.size()));
    // 組んだ本文と run を arena に詰めて写し、置き場は空にして使い回す (表ごとにページ単位でコミットすると、小さな表の多い文書で
    // commit が増える)。大きな表も写す。置き場ごと引き取らせればパース中に表を 2 つ持たずに済むが、1MB を超える表でしか効かない。
    tbl->concat_text = ctx->arena.CopyText(ctx->table_text.view());
    tbl->all_runs = ctx->arena.Copy(ctx->table_runs);
    ctx->table_text.clear();
    ctx->table_runs.clear();
    if (std::ranges::any_of(tbl->all_runs, &TextRun::math)) {
        ctx->indices.math_indices.push_back(ctx->CurrentNodeIndex());
    }
    cn->SetText(tbl->concat_text);
}

// md4c は参照の中身をテキストで渡さないので、GitHub と同じく脚注番号を定義へのリンクとして補う。
void AppendFootnoteRef(ParseContext* ctx, const MD_SPAN_FOOTNOTE_REF_DETAIL* ref)
{
    assert(ctx->current_node);
    if (ref->id > ctx->footnote_ref_counts.size()) {
        ctx->footnote_ref_counts.resize(ref->id, 0);
    }
    const uint32_t ref_id = ++ctx->footnote_ref_counts[ref->id - 1];
    ctx->indices.footnote_refs.push_back({ ref->id, ref_id, static_cast<int32_t>(ctx->CurrentNodeIndex()) });
    // リンク文字列内の参照でも外側のリンクが続くよう戻す。
    const int16_t outer_link = ctx->current_link_url_index;
    ctx->ResolveLinkUrlIndex(FootnoteDefUrl(ref->id));
    ctx->AppendDoc(std::format("[{}]", ref->id));
    ctx->FlushPendingRun();
    ctx->current_link_url_index = outer_link;
}

// 脚注定義は文書末尾で番号付きリストの項目にする。md4c は中身を MD_BLOCK_P 無しで、脚注番号順に渡す。
void BeginFootnoteDef(ParseContext* ctx, const MD_BLOCK_FOOTNOTE_DEF_DETAIL* def)
{
    ctx->BeginNode(NodeType::ListItem);
    ctx->current_node->set_list_number(static_cast<int32_t>(def->id));
    ctx->indices.footnote_def_indices.push_back(static_cast<int32_t>(ctx->CurrentNodeIndex()));
}

// GitHub と同じく、定義の末尾に参照へ戻るリンク "↩" (2 回目以降は "↩2" ...) を参照の数だけ付ける。
// 後の定義の中の参照は前の定義を閉じた後に届くので、パースを終えてからまとめて付ける。
void AppendFootnoteBackrefs(std::span<Node> nodes, TextArena& arena, std::span<const int32_t> def_indices, std::span<const uint32_t> ref_counts)
{
    std::string text;
    std::vector<TextRun> runs;
    std::vector<std::string_view> urls;
    for (size_t i = 0; i < def_indices.size() && i < ref_counts.size(); ++i) {
        const auto id = static_cast<uint32_t>(i + 1);
        auto& node = nodes[static_cast<size_t>(def_indices[i])];
        text = node.GetText();
        runs.assign_range(node.runs());
        urls.assign_range(node.view_link_urls());
        for (uint32_t ref_id = 1; ref_id <= ref_counts[i] && urls.size() < kMaxLinkUrls; ++ref_id) {
            if (!text.empty()) {
                text += ' ';
            }
            urls.push_back(arena.CopyText(FootnoteRefUrl(id, ref_id)));
            const auto link_start = static_cast<uint32_t>(text.size());
            text += "↩";
            if (ref_id > 1) {
                std::format_to(std::back_inserter(text), "{}", ref_id);
            }
            runs.push_back({
                .start = link_start,
                .length = static_cast<uint32_t>(text.size()) - link_start,
                .link_url_index = static_cast<int16_t>(urls.size() - 1),
            });
        }
        node.SetText(arena.CopyText(text));
        // 画像の src はリンク URL の後ろに続くので、足したリンク URL の後ろへ移す。
        node.SetRefs(arena.CopyRefs(urls, node.image_srcs(), runs));
    }
}

void LeaveCodeBlock(ParseContext* ctx)
{
    auto* const cn = ctx->current_node;
    assert(cn && cn->type == NodeType::CodeBlock);
    // md4c はコード各行を改行付きで渡すので、最終行の改行を落とす (区切りを待って取り除いた改行は戻してから)。
    // コード内には装飾もリンクも付かないので run は無く、調整は要らない。
    ctx->CancelPendingSplit();
    ctx->FlushPendingRun();
    assert(ctx->current_runs.empty());
    if (ctx->current_text.view().ends_with('\n')) {
        ctx->current_text.pop_back();
    }
    // ```math は $$..$$ だけの段落と同じく、段落の中にディスプレイ形式の数式として描く。テキストを $$ で囲んで
    // kMathDoubleDollar の run にし、選択・コピー・検索も段落の数式と同じに扱う。
    if (cn->code_language == SyntaxLanguage::LatexMath && !ctx->current_text.empty()) {
        ctx->current_text.insert(0, "$$");
        ctx->current_text.append("$$");
        ctx->current_runs.push_back({ .length = static_cast<uint32_t>(ctx->current_text.size()), .flags = TextRun::kMathDoubleDollar });
        cn->type = NodeType::Paragraph;
        cn->code_language = SyntaxLanguage::None;
    }
    else if (IsDiagramLanguage(cn->code_language)) {
        cn->type = NodeType::Diagram;
        ctx->indices.diagram_indices.emplace_back(ctx->CurrentNodeIndex());
    }
}

// "[!" + 最長の名前 + "]"。マーカー判定はソフト改行ごとに走るので、']' を段落全体から探さない。
constexpr size_t kMaxMarkerLength = 3 + std::ranges::max(kAlertLabels | std::views::transform([](const AlertLabel& e) static { return e.label.size(); }));

struct AlertMarker {
    AlertType type = AlertType::None; // マーカーでなければ None
    size_t end = 0;                   // マーカー直後の改行を含む終端位置
};

// テキスト先頭の [!TYPE] パターンを検出する。
// Alert マーカーは GitHub 仕様で ASCII 固定なので大小無視 ASCII 比較でよい。
AlertMarker DetectAlertMarker(std::string_view text)
{
    if (text.size() < 3 || text[0] != '[' || text[1] != '!') {
        return {};
    }
    const auto close = text.substr(0, kMaxMarkerLength).find(']');
    if (close == std::string_view::npos || close <= 2) {
        return {};
    }

    const auto type_str = text.substr(2, close - 2);
    const auto it = std::ranges::find_if(kAlertLabels, [type_str](const AlertLabel& e) noexcept { return ascii_util::IEquals(type_str, e.label); });
    if (it == std::end(kAlertLabels)) {
        return {};
    }
    // kAlertLabels は AlertColorIndex 順。
    const auto type = static_cast<AlertType>(it - std::begin(kAlertLabels) + 1);

    // GitHub に合わせ、マーカーと本文や画像が同じ行にある "[!NOTE] 本文" は Alert にしない
    // (fe1ae552 で同じ行の画像を Alert にし、db6320d7 で戻した)。表示を GitHub と食い違わせない。
    // 行末の空白は md4c が落とすので、マーカー直後は改行か終端だけを見ればよい。
    const size_t end = close + 1;
    if (end == text.size()) {
        return { type, end };
    }
    if (text[end] == '\n') {
        return { type, end + 1 };
    }
    return {};
}

// マーカーを除去しアイコン+ラベルを挿入する。TextRunも調整する。
// テキスト構造: "[icon] Label" (コンテンツなし) または "[icon] Label\n[content]" (コンテンツあり)
void TransformAlertNode(Node& node, TextArena& arena, AlertType type, size_t marker_end)
{
    const auto [icon, label] = kAlertLabels[AlertColorIndex(type)];
    const std::string_view current_text = node.GetText();
    const bool has_content = (marker_end < current_text.size());

    const size_t full_label_len = AlertLabelLength(type); // "icon Label"
    const auto content_start = static_cast<uint32_t>(full_label_len + (has_content ? 1 : 0));
    std::string new_text;
    new_text.reserve(full_label_len + 1 + (has_content ? current_text.size() - marker_end : 0));
    new_text.append(icon);
    new_text += ' ';
    new_text.append(label);
    if (has_content) {
        new_text += '\n';
        new_text.append(current_text.substr(marker_end));
    }

    std::vector<TextRun> new_runs;
    new_runs.reserve(node.runs().size() + 1);
    // アイコン絵文字は太字にしない (スペース + ラベルテキストのみ太字)。
    new_runs.push_back({
        .start = static_cast<uint32_t>(icon.size()),
        .length = static_cast<uint32_t>(full_label_len - icon.size()),
        .flags = TextRun::kBold,
    });

    // マーカー部分を除外し、残りを新しい本文開始位置へ平行移動する。
    const auto marker = static_cast<uint32_t>(marker_end);
    for (TextRun adjusted : node.runs()) {
        const uint32_t run_end = adjusted.start + adjusted.length;
        if (run_end <= marker) {
            continue;
        }
        if (adjusted.start < marker) {
            adjusted.start = marker;
            adjusted.length = run_end - marker;
        }
        adjusted.start = content_start + (adjusted.start - marker);
        new_runs.emplace_back(adjusted);
    }

    node.SetText(arena.CopyText(new_text));
    node.line_count = static_cast<int32_t>(std::ranges::count(new_text, '\n'));
    node.SetRefs(arena.CopyRefs(node.view_link_urls(), node.image_srcs(), new_runs));
    node.alert_type = type;
    node.set_has_alert_label();
}

// nodes[i] が Alert マーカーを持ちうる位置 (最外側 blockquote の先頭段落) か。
// GitHub 仕様: Alert は最外側 blockquote (quote_depth==1) でのみ認識し、ネスト内 (`> > [!NOTE]`) とリストの中は通常の引用。
// マーカーは blockquote の先頭でのみ有効で、"> intro" の後に続く段落の [!NOTE] は通常の引用。
bool IsAlertHeadCandidate(const ParseContext& ctx, size_t i) noexcept
{
    const auto& node = ctx.nodes[i];
    return i == ctx.quote_first_node && node.type == NodeType::Paragraph && node.quote_depth == 1 && node.quote_outer_indent == 1;
}

// 閉じた最外側の引用の先頭の段落で Alert マーカーを検出・適用し、引用の残りのノードに alert_type を伝播する。
void DetectAlert(ParseContext* ctx)
{
    const size_t head = ctx->quote_first_node;
    if (head >= ctx->nodes.size() || !IsAlertHeadCandidate(*ctx, head)) {
        return;
    }
    auto& node = ctx->nodes[head];
    const auto [type, marker_end] = DetectAlertMarker(node.GetText());
    if (type == AlertType::None) {
        return;
    }
    TransformAlertNode(node, ctx->arena, type, marker_end);

    // 引用の後ろのノードはまだ無いので、ノード種別に依存せず末尾まで (リスト等も含む)。
    for (Node& n : std::span{ ctx->nodes }.subspan(head + 1)) {
        n.alert_type = type;
    }
}

// 閉じた見出しに絵文字の短縮名があれば、置き換える前の文字を残す。
void RecordHeadingAnchorText(ParseContext* ctx)
{
    if (ctx->heading_shortcodes.empty()) {
        return;
    }
    const Node& heading = ctx->nodes[ctx->CurrentNodeIndex()];
    const std::string_view text = heading.GetText();
    std::string anchor;
    // 画像の中の短縮名は置き換えないので、画像を除いた部分に出現順に並ぶ。
    auto code = ctx->heading_shortcodes.begin();
    ForEachTextOutsideImages(text, heading.runs(), [&](std::string_view part) {
        auto pos = static_cast<size_t>(part.data() - text.data());
        const size_t end = pos + part.size();
        for (; code != ctx->heading_shortcodes.end() && code->pos < end; ++code) {
            anchor.append(text.substr(pos, code->pos - pos)).append(code->raw);
            pos = code->pos + code->length;
        }
        anchor.append(text.substr(pos, end - pos));
        return true;
    });
    ctx->indices.heading_anchor_texts.push_back({ static_cast<int32_t>(ctx->CurrentNodeIndex()), ctx->arena.CopyText(anchor) });
    ctx->heading_shortcodes.clear();
}

int OnEnterBlock(ParseContext* ctx, MD_BLOCKTYPE type, void* detail)
{
    ctx->DropBreakAtBlockEnd();

    switch (type) {
    case MD_BLOCK_H: {
        auto* const h = static_cast<MD_BLOCK_H_DETAIL*>(detail);
        ctx->BeginNode(NodeType::Heading);
        ctx->current_node->heading_level = static_cast<int8_t>(h->level);
        break;
    }

    case MD_BLOCK_P:
        // loose list の項目の最初の段落は LI 自身が受け持つ (IsLooseListItem)。2 つ目からの段落は別のノード。
        // 吸うのは段落が LI の直下 (LI と同じ indent_level) にあるときだけ。LI の中の引用 (md4c は tight なリストでも引用の中は
        // 段落で包む) の段落は吸わない。LI の indent_level は int8_t で頭打ちになるが、そこまで深ければ吸わずに別のノードにする。
        if (ctx->current_node && IsListItem(*ctx->current_node) && ctx->current_text.empty() && ctx->indent_level == ctx->current_node->indent_level) {
            ctx->current_node->set_has_child_blocks();
            break;
        }
        ctx->BeginNode(NodeType::Paragraph);
        break;

    case MD_BLOCK_CODE: {
        ctx->BeginNode(NodeType::CodeBlock);
        auto* const code_detail = static_cast<MD_BLOCK_CODE_DETAIL*>(detail);
        if (code_detail->lang.text && code_detail->lang.size > 0) {
            ctx->current_node->code_language = DetectLanguage(ctx->AttributeText(code_detail->lang));
        }
        break;
    }

    case MD_BLOCK_QUOTE:
        if (ctx->blockquote_depth == 0) {
            ++ctx->blockquote_group_counter;
            ctx->outermost_quote_indent = ctx->indent_level + 1;
            ctx->quote_first_node = ctx->nodes.size();
        }
        ctx->blockquote_depth++;
        ctx->indent_level++;
        break;

    case MD_BLOCK_UL:
        ctx->list_counter.push_back(-1); // unordered の番兵 (ordered の start は 0 以上)
        ctx->indent_level++;
        break;

    case MD_BLOCK_OL: {
        auto* const ol = static_cast<MD_BLOCK_OL_DETAIL*>(detail);
        ctx->list_counter.push_back(static_cast<int>(ol->start));
        ctx->indent_level++;
        break;
    }

    case MD_BLOCK_LI:
        BeginListItem(ctx, static_cast<const MD_BLOCK_LI_DETAIL*>(detail));
        break;

    case MD_BLOCK_HR:
        ctx->BeginNode(NodeType::HorizontalRule);
        break;

    case MD_BLOCK_TABLE:
        BeginTable(ctx, static_cast<const MD_BLOCK_TABLE_DETAIL*>(detail));
        break;

    case MD_BLOCK_TR:
        assert(ctx->current_node && ctx->current_node->type == NodeType::Table);
        ++ctx->current_node->table_data()->row_count;
        break;

    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
        BeginTableCell(ctx, static_cast<const MD_BLOCK_TD_DETAIL*>(detail));
        break;

    case MD_BLOCK_FOOTNOTE_DEF_SECTION:
        ctx->BeginNode(NodeType::HorizontalRule);
        ctx->EndNode();
        ctx->indent_level++;
        break;

    case MD_BLOCK_FOOTNOTE_DEF:
        BeginFootnoteDef(ctx, static_cast<const MD_BLOCK_FOOTNOTE_DEF_DETAIL*>(detail));
        break;

    case MD_BLOCK_HTML:
        ctx->in_html_block = true;
        break;

    default:
        break;
    }

    return 0;
}

// md4c は enter/leave が常にバランスするので、enter で積んだ深さやスタックは無条件に戻す。
// キャンセル後は enter も leave も何もしないので、途中で止めても釣り合いは崩れない。
int OnLeaveBlock(ParseContext* ctx, MD_BLOCKTYPE type, void* /*detail*/)
{
    ctx->DropBreakAtBlockEnd();
    ctx->FlushPendingRun();

    switch (type) {
    case MD_BLOCK_CODE:
        LeaveCodeBlock(ctx);
        // 他のリーフブロックと同様に leave で閉じる。残すと tight list でフェンス直後に
        // MD_BLOCK_P 無しで届く本文がコードに混入する。
        ctx->EndNode();
        break;

    case MD_BLOCK_QUOTE:
        --ctx->blockquote_depth;
        --ctx->indent_level;
        if (ctx->blockquote_depth == 0) {
            DetectAlert(ctx);
        }
        break;

    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        ctx->list_counter.pop_back();
        --ctx->indent_level;
        break;

    case MD_BLOCK_TABLE:
        LeaveTable(ctx);
        ctx->EndNode();
        break;

    case MD_BLOCK_H:
        // 見出しの中身は行内要素だけで、見出しは区切らないので current_node は見出しのまま。
        assert(ctx->current_node && ctx->current_node->type == NodeType::Heading);
        ctx->indices.toc_entries.emplace_back(static_cast<int>(ctx->CurrentNodeIndex()));
        ctx->EndNode();
        RecordHeadingAnchorText(ctx);
        break;

    case MD_BLOCK_P:
    case MD_BLOCK_LI:
    case MD_BLOCK_HR:
    case MD_BLOCK_FOOTNOTE_DEF:
        ctx->EndNode();
        break;

    case MD_BLOCK_FOOTNOTE_DEF_SECTION:
        --ctx->indent_level;
        break;

    case MD_BLOCK_HTML:
        ctx->in_html_block = false;
        break;

    default:
        break;
    }

    return 0;
}

// 今の段落が Alert の先頭候補で、テキストが Alert マーカー ([!TYPE] と直後の改行) だけからなるか。
bool IsAlertMarkerOnlyHead(const ParseContext* ctx)
{
    if (!ctx->current_node || !IsAlertHeadCandidate(*ctx, ctx->CurrentNodeIndex())) {
        return false;
    }
    const auto [type, end] = DetectAlertMarker(ctx->current_text.view());
    return type != AlertType::None && end == ctx->current_text.size();
}

// 元の "$" / "$$" を戻して数式の run (kMath / kMathDoubleDollar) に含める。描画待ちの間は原文を出し、コピーでは外す (MathDelimiterLength)。
constexpr std::string_view MathDelimiterOf(MD_SPANTYPE type) noexcept
{
    return type == MD_SPAN_LATEXMATH ? "$" : type == MD_SPAN_LATEXMATH_DISPLAY ? "$$"
                                                                               : "";
}

int OnEnterSpan(ParseContext* ctx, MD_SPANTYPE type, void* detail)
{
    ctx->EnsureNodeForListItemText();
    // 入れ子の画像は alt の文字になるので深さだけ数える。
    const bool enters_image = type == MD_SPAN_IMG && ctx->image_span_depth++ == 0;
    // Chrome と同じく alt は平文にし、画像 1 つを run 1 つにする。
    if (ctx->InImageRun()) {
        return 0;
    }
    ctx->FlushPendingRun();
    // span が自分で足す文字 ("$" や脚注番号、画像の置き換え文字) は、待っている区切りの後ろに入れる。
    // 画像は src を今のノードに登録するので、入る前に区切る (画像の中では区切らない)。
    const std::string_view math_delimiter = MathDelimiterOf(type);
    if (!math_delimiter.empty() || type == MD_SPAN_FOOTNOTE_REF || enters_image) {
        ctx->ApplyPendingSplit();
    }

    if (const uint8_t flag = RunFlagOf(type); flag != 0) {
        ++ctx->span_depths[std::countr_zero(flag)];
        ctx->current_run_flags |= flag;
    }
    switch (type) {
    case MD_SPAN_A: {
        auto* const a = static_cast<MD_SPAN_A_DETAIL*>(detail);
        ctx->ResolveLinkUrlIndex(ctx->AttributeText(a->href));
        break;
    }
    case MD_SPAN_IMG:
        if (enters_image) {
            ctx->BeginImage(*static_cast<const MD_SPAN_IMG_DETAIL*>(detail));
        }
        break;
    case MD_SPAN_LATEXMATH:
    case MD_SPAN_LATEXMATH_DISPLAY:
        ctx->AppendDoc(math_delimiter);
        break;
    case MD_SPAN_FOOTNOTE_REF:
        AppendFootnoteRef(ctx, static_cast<const MD_SPAN_FOOTNOTE_REF_DETAIL*>(detail));
        break;
    default:
        break;
    }

    return 0;
}

int OnLeaveSpan(ParseContext* ctx, MD_SPANTYPE type, void* /*detail*/)
{
    const bool leaves_image = type == MD_SPAN_IMG && --ctx->image_span_depth == 0;
    if (ctx->InImageRun() && !leaves_image) {
        return 0;
    }
    // 閉じの "$" / "$$" や画像の置き換え文字も、その run に含めるため run を確定する前に足す。
    if (const std::string_view d = MathDelimiterOf(type); !d.empty()) {
        ctx->AppendDoc(d);
    }
    if (leaves_image) {
        ctx->EndImageText();
    }
    ctx->FlushPendingRun();

    // md4c は enter/leave が常にバランスする契約なのでアンダーフローは起きない。
    if (const uint8_t flag = RunFlagOf(type); flag != 0 && --ctx->span_depths[std::countr_zero(flag)] == 0) {
        ctx->current_run_flags &= static_cast<uint8_t>(~flag);
    }
    switch (type) {
    case MD_SPAN_A:
        ctx->current_link_url_index = -1;
        break;
    case MD_SPAN_IMG:
        if (leaves_image) {
            ctx->EndImage();
        }
        break;
    default:
        break;
    }

    return 0;
}

int OnText(ParseContext* ctx, MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size)
{
    if (!ctx->current_node) [[unlikely]] {
        if (type == MD_TEXT_HTML || type == MD_TEXT_NULLCHAR) {
            return 0;
        }
        ctx->EnsureNodeForListItemText();
    }

    std::string_view chunk{ text, static_cast<size_t>(size) };

    if (ctx->after_br_tag) [[unlikely]] {
        ctx->after_br_tag = false;
        if (type == MD_TEXT_NORMAL) {
            chunk.remove_prefix(std::min(chunk.find_first_not_of(" \t"), chunk.size()));
        }
        if (type == MD_TEXT_SOFTBR || chunk.empty()) {
            ctx->after_br_tag = true;
            return 0;
        }
    }

    if (!ctx->source_offset_recorded) [[unlikely]] {
        ctx->RecordSourceOffset(chunk);
    }

    switch (type) {
    case MD_TEXT_NORMAL:
    case MD_TEXT_CODE:
        // コードの行末は単独の "\n" で届く。
        if (type == MD_TEXT_CODE && chunk == "\n") {
            ctx->AppendLineBreak(chunk);
        }
        // 裸の URL と絵文字の短縮名はどちらも ':' を含む。
        else if (type == MD_TEXT_NORMAL && chunk.contains(':') && !ctx->InImageRun()) {
            ctx->AppendProseWithColon(chunk);
        }
        else {
            ctx->AppendSplittable(chunk);
        }
        break;

    case MD_TEXT_HTML:
        // 行内の HTML は <br> だけを改行にし、ほかのタグは出さない。
        if (IsBrTag(chunk) && !ctx->in_html_block && !ctx->InImageRun()) {
            // "[!NOTE]<br>本文" は Alert になる改行した形と区別し、空白を挟む。
            const bool beside_marker = IsAlertMarkerOnlyHead(ctx) && !ctx->current_text.view().ends_with('\n');
            ctx->AppendLineBreak(beside_marker ? " \n" : "\n");
            ctx->after_br_tag = true;
        }
        break;

    case MD_TEXT_LATEXMATH:
        // インライン数式は 1 つのノードに収める。区切ると $ が片側にしかない数式ができる。
        // $$..$$ は区切る。区切れた $$..$$ は片側に $$ が無いので、原文のまま組む (MathDelimiterLength)。
        if (ctx->current_run_flags & TextRun::kMath) {
            ctx->AppendDoc(chunk);
        }
        else {
            ctx->AppendSplittable(chunk);
        }
        break;

    case MD_TEXT_ENTITY: {
        char entity_buf[4];
        ctx->AppendSplittable(ResolveHtmlEntity(chunk, entity_buf));
        break;
    }

    case MD_TEXT_BR:
        ctx->AppendLineBreak("\n");
        break;

    case MD_TEXT_SOFTBR:
        // Alert マーカーだけの先頭行の後ろは改行のまま残す。空白にすると、GitHub が Alert にしない
        // 同じ行の "[!NOTE] 本文" と区別できない。
        ctx->AppendLineBreak(IsAlertMarkerOnlyHead(ctx) ? "\n" : " ");
        break;

    default:
        break;
    }

    return 0;
}

// ノード配列は入力 2 byte に 1 個の上限でアドレスだけを予約し、使う分だけコミットする (ReservedArray)。ノードは 2 byte 以上の
// 入力から作られる (空のリスト項目 "-\n" や見出し "#\n")。超えたら倍を予約し直す。std::vector の頃は予約の大きさで 128 と
// 256 を 2 往復し、広げるときと詰めるときに全ノードを写していたので、予約したアドレス空間に置く形を選んだ。
// current_text と表の本文の置き場も同じく予約する。arena はチャンクを積み足し、インデックス配列は件数が少ないので予約しない。
constexpr size_t kInputBytesPerNode = 2;

void ReserveForInput(ParseContext& ctx)
{
    ctx.current_text = ReservedArray<char>(ctx.markdown.size() + 64);
    ctx.table_text = ReservedArray<char>(ctx.markdown.size() + 64);
    // run は装飾の記号を伴うので、入力 4 byte に 1 個を超えない (超えたら予約し直す)。
    ctx.table_runs = ReservedArray<TextRun>(ctx.markdown.size() / 4 + 64);
    ctx.nodes = ReservedArray<Node>(ctx.markdown.size() / kInputBytesPerNode + 64);
    ctx.list_counter.reserve(8);
}

// 先頭の YAML の front matter を YAML のコードブロックにし、続きの本文の位置を返す。無ければ 0。CommonMark では罫線と大きな
// 見出しになり、目次にも載ってしまう。水平線で始まる文書と見分けるため、2 行目が "key:" の形のときだけ front matter とみなす。
size_t ParseFrontMatter(ParseContext* ctx)
{
    const std::string_view md = ctx->markdown;
    if (!md.starts_with("---")) {
        return 0;
    }
    // pos の行 (改行を含まない) と、次の行の頭。
    const auto line_at = [md](size_t pos) noexcept {
        const size_t end = std::min(md.find('\n', pos), md.size());
        return std::pair{ md.substr(pos, end - pos), std::min(end + 1, md.size()) };
    };
    const auto is_fence = [](std::string_view line, std::string_view fence) static noexcept {
        return line.starts_with(fence) && line.find_first_not_of(" \t", fence.size()) == std::string_view::npos;
    };
    const auto [open, body] = line_at(0);
    const std::string_view key_line = line_at(body).first;
    const size_t colon = key_line.find_first_of(": \t");
    if (!is_fence(open, "---") || colon == 0 || colon == std::string_view::npos || key_line[colon] != ':' ||
        (colon + 1 < key_line.size() && key_line[colon + 1] != ' ')) {
        return 0;
    }
    size_t close = body;
    for (;;) {
        if (close == md.size()) {
            return 0;
        }
        const auto [line, next] = line_at(close);
        if (is_fence(line, "---") || is_fence(line, "...")) {
            break;
        }
        close = next;
    }
    ctx->BeginNode(NodeType::CodeBlock);
    ctx->current_node->code_language = SyntaxLanguage::Yaml;
    // md4c がコードを渡すときと同じく、行と改行に分けて足す。
    for (size_t pos = body; pos < close;) {
        const auto [line, next] = line_at(pos);
        if (!line.empty()) {
            OnText(ctx, MD_TEXT_CODE, line.data(), static_cast<MD_SIZE>(line.size()));
        }
        OnText(ctx, MD_TEXT_CODE, "\n", 1);
        pos = next;
    }
    LeaveCodeBlock(ctx);
    ctx->EndNode();
    return line_at(close).second;
}

// md4c のコールバック (userdata は最後の引数) を、ParseContext を先頭で受ける関数につなぐ。取り消されていれば呼ばずに止め、
// コールバックの例外 (ノードやテキストの置き場の確保の失敗など) は md4c の C のフレームに通さない。
template <auto Callback>
struct NoThrowCallback;

template <class... Args, int (*Callback)(ParseContext*, Args...)>
struct NoThrowCallback<Callback> {
    static int Call(Args... args, void* userdata) noexcept
    {
        auto* const ctx = static_cast<ParseContext*>(userdata);
        try {
            return ctx->ShouldCancel() ? 1 : Callback(ctx, args...);
        } catch (...) {
            ctx->callback_error = std::current_exception();
            return 1;
        }
    }
};

} // namespace

NodeStorage ParseMarkdown(std::string_view markdown_text, std::stop_token stop_token)
{
    MENDO_PROFILE("ParseMarkdown");
    ParseContext ctx;
    ctx.stop_token = std::move(stop_token);
    ctx.markdown = markdown_text;
    ReserveForInput(ctx);

    MD_PARSER parser{};
    // Alert は引用の先頭の段落から自前で検出する。md4c の admonitions はネストした引用でも認識する等、GitHub と挙動が違うので外す。
    parser.flags = (MD_DIALECT_GITHUB & ~MD_FLAG_ADMONITIONS) | MD_FLAG_LATEXMATHSPANS;
    parser.enter_block = NoThrowCallback<OnEnterBlock>::Call;
    parser.leave_block = NoThrowCallback<OnLeaveBlock>::Call;
    parser.enter_span = NoThrowCallback<OnEnterSpan>::Call;
    parser.leave_span = NoThrowCallback<OnLeaveSpan>::Call;
    parser.text = NoThrowCallback<OnText>::Call;

    {
        MENDO_PROFILE("md_parse");
        const std::string_view body = markdown_text.substr(ParseFrontMatter(&ctx));
        const int ret = md_parse(body.data(), static_cast<MD_SIZE>(body.size()), &parser, &ctx);
        if (ctx.callback_error) {
            std::rethrow_exception(ctx.callback_error);
        }
        // キャンセル時は中途半端な nodes の後処理 (脚注の戻りリンク・詰め) を飛ばし、
        // 呼び出し側がチェックしやすいよう空の NodeStorage を返す。
        if (ctx.cancel_requested) {
            return {};
        }
        // ほかの失敗は md4c の確保の失敗 (行の並びの大きさを int で持ち、短い行が数百 MB 続くと溢れる)。途中までのノードでは
        // 文書が黙って欠けるので投げる。
        if (ret != 0) {
            throw std::bad_alloc();
        }
        assert(!ctx.current_node);
    }

    AppendFootnoteBackrefs(ctx.nodes, ctx.arena, ctx.indices.footnote_def_indices, ctx.footnote_ref_counts);

    // コミットを足したときの余り (最大 1/4) を写さずに外す。表・構文トークンなどの配列は効きが小さいので詰めない。
    ctx.nodes.shrink_to_fit();

    return std::move(static_cast<NodeStorage&>(ctx));
}
