#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

// テキストラン: 同一スタイル（下の flags とリンク・数式・画像）を持つ連続テキスト範囲。
// 守る規則 (start 昇順で重ならない、テキストに収まる) は run の並びに対するものなので、1 つの run には
// 隠す状態を持たせず集成体にする。flags は下の定数の OR。
struct TextRun {
    static constexpr uint8_t kBold = 0x01;
    static constexpr uint8_t kItalic = 0x02;
    static constexpr uint8_t kCode = 0x04;
    static constexpr uint8_t kStrikethrough = 0x08;
    // インライン数式。範囲は前後の "$" を含み、テキストは原文のまま残してレイアウトでだけ数式に置き換える。
    static constexpr uint8_t kMath = 0x10;
    // $$...$$ と ```math。範囲は前後の "$$" を含む (```math はパーサが "$$" で囲む)。
    static constexpr uint8_t kMathDoubleDollar = 0x20;
    // 画像。範囲は alt (空ならパーサが置く kImagePlaceholder) で、レイアウトで画像に置き換える。
    // 画像 1 つが run 1 つで、alt は平文 (中の装飾・リンク・数式は run を分けない)。
    static constexpr uint8_t kImage = 0x40;

    uint32_t start = 0;
    uint32_t length = 0;
    int16_t link_url_index = -1; // -1 = リンクなし, >= 0 = Node::view_link_urls() へのインデックス
    uint8_t flags = 0;
    // kImage の run の src。Node::image_src で引く。TextRun の詰め物の 1 バイトを使うので、1 ノードの画像は kMaxImageSlots まで。
    uint8_t image_slot = 0;

    constexpr bool bold() const noexcept
    {
        return flags & kBold;
    }
    constexpr bool italic() const noexcept
    {
        return flags & kItalic;
    }
    constexpr bool code() const noexcept
    {
        return flags & kCode;
    }
    constexpr bool strikethrough() const noexcept
    {
        return flags & kStrikethrough;
    }
    // $...$ か $$...$$。
    constexpr bool math() const noexcept
    {
        return flags & (kMath | kMathDoubleDollar);
    }
    constexpr bool double_dollar_math() const noexcept
    {
        return flags & kMathDoubleDollar;
    }
    constexpr bool image() const noexcept
    {
        return flags & kImage;
    }
    constexpr bool has_link() const noexcept
    {
        return link_url_index >= 0;
    }

    bool operator==(const TextRun&) const = default;
};
// 文書の run は数百万になるので、image_slot は詰め物の中に置いて大きさを変えない。
static_assert(sizeof(TextRun) == 12);

// ノードのリンク URL・画像の src と TextRun (TextArena::CopyRefs が 1 つの塊に置き、Node::SetRefs が受け取る)。
// urls は先頭 link_count 個がリンク URL、残りが画像の src (image_slot の順)。
struct NodeRefs {
    std::span<const std::string_view> urls;
    size_t link_count = 0;
    std::span<const TextRun> runs;
};

// 1 ノードの画像の src の数。Node が数を 1 バイトで持つので 255 まで。超えた画像は alt を文字のまま出す。
inline constexpr size_t kMaxImageSlots = 255;
// alt の空な画像の範囲に置く文字 (U+FFFC OBJECT REPLACEMENT CHARACTER)。レイアウトで画像に置き換え、コピーと目次では外す。
inline constexpr std::string_view kImagePlaceholder = "\xEF\xBF\xBC";

// 画像の run の alt。置き換え文字なら空。
constexpr std::string_view ImageAlt(std::string_view text, const TextRun& image) noexcept
{
    const std::string_view alt = text.substr(image.start, image.length);
    return alt == kImagePlaceholder ? std::string_view{} : alt;
}

// text を runs の画像の範囲で区切り、画像でない部分を順に visit へ渡す。visit が false を返したら、そこで止めて false を返す。
template <class Visit>
bool ForEachTextOutsideImages(std::string_view text, std::span<const TextRun> runs, Visit&& visit)
{
    uint32_t pos = 0;
    for (const auto& r : runs) {
        if (r.image()) {
            if (!visit(text.substr(pos, r.start - pos))) {
                return false;
            }
            pos = r.start + r.length;
        }
    }
    return visit(text.substr(pos));
}

// 数式の run の前後にある区切り ($ か $$、GitHub の $`…`$ ならバッククォートも) の長さ。数式は区切りの内側 (TeX) だけを描いてコピーする。
// 数式でない run と、区切りがそろっていない run (長い本文を区切って片側の $$ が無いもの) は 0 で、原文のまま扱う。
constexpr uint32_t MathDelimiterLength(std::string_view text, const TextRun& run) noexcept
{
    if (!run.math()) {
        return 0;
    }
    const std::string_view whole = text.substr(run.start, run.length);
    const auto enclosed = [whole](std::string_view open, std::string_view close) noexcept {
        return whole.size() > open.size() + close.size() && whole.starts_with(open) && whole.ends_with(close);
    };
    if (run.double_dollar_math()) {
        return enclosed("$$", "$$") ? 2 : 0;
    }
    if (enclosed("$`", "`$")) {
        return 2;
    }
    return enclosed("$", "$") ? 1 : 0;
}

// テキスト選択: 位置は (ノード番号, ノードのテキストでの UTF-8 byte オフセット) の組で表す。
struct TextSelection {
    int start_node = -1;
    uint32_t start_pos = 0;
    int end_node = -1;
    uint32_t end_pos = 0;

    // 空でない範囲を選んでいる。
    constexpr bool active() const noexcept
    {
        return start_node != end_node || start_pos != end_pos;
    }

    struct NodeRange {
        uint32_t start;
        uint32_t end;
    };

    // node_index に対応する選択範囲 [start, end)。end は text_size でクランプ済み。
    constexpr NodeRange ClampedRange(int node_index, size_t text_size) const noexcept
    {
        uint32_t start = 0;
        uint32_t end = static_cast<uint32_t>(text_size);
        if (node_index == start_node) {
            start = start_pos;
        }
        if (node_index == end_node) {
            end = end_pos;
        }
        if (end > text_size) {
            end = static_cast<uint32_t>(text_size);
        }
        return { start, end };
    }

    // ClampedRange に加え、非アクティブや範囲外のノードでは空範囲を返す。
    constexpr NodeRange RangeIn(int node_index, size_t text_size) const noexcept
    {
        if (!active() || node_index < start_node || node_index > end_node) {
            return { 0, 0 };
        }
        return ClampedRange(node_index, text_size);
    }

    friend constexpr bool operator==(const TextSelection&, const TextSelection&) noexcept = default;

    constexpr void Clear() noexcept
    {
        *this = {};
    }

    // アンカー/キャレットをドキュメント順で start <= end に正規化する
    static constexpr TextSelection MakeOrdered(int node_a, uint32_t pos_a, int node_b, uint32_t pos_b) noexcept
    {
        if (std::pair{ node_b, pos_b } < std::pair{ node_a, pos_a }) {
            return { node_b, pos_b, node_a, pos_a };
        }
        return { node_a, pos_a, node_b, pos_b };
    }
};
