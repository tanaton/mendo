#pragma once
// 名前と、それを置き換える UTF-8 の組の表 (文字参照・絵文字の短縮名)。
// 要素ごとに文字列を指すと数千件のポインタが再配置で private ページになるため、名前と UTF-8 を 1 本の文字列に続けて並べ、
// オフセットで引く。文字列と索引は組の並びからコンパイル時に作り、組そのものは実行時の像に残らない。
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace packed_name_table {

struct Source {
    std::string_view name;
    std::string_view utf8;
};

struct Entry {
    uint16_t offset; // 文字列の中の名前の先頭。UTF-8 は名前の直後に続く
    uint8_t name_len;
    uint8_t utf8_len;
};

// Names::Get() は名前のバイト順の Source の配列を返す consteval 関数。
template <class Names>
struct Table {
    static constexpr auto kData = [] {
        constexpr size_t size = [] {
            size_t n = 0;
            for (const auto& s : Names::Get()) {
                n += s.name.size() + s.utf8.size();
            }
            return n;
        }();
        std::array<char, size> out{};
        auto it = out.begin();
        for (const auto& s : Names::Get()) {
            it = std::ranges::copy(s.name, it).out;
            it = std::ranges::copy(s.utf8, it).out;
        }
        return out;
    }();
    static_assert(kData.size() <= UINT16_MAX);

    static constexpr auto kEntries = [] {
        constexpr auto sources = Names::Get();
        std::array<Entry, sources.size()> out{};
        uint16_t offset = 0;
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& s = sources[i];
            out[i] = { offset, static_cast<uint8_t>(s.name.size()), static_cast<uint8_t>(s.utf8.size()) };
            offset += static_cast<uint16_t>(s.name.size() + s.utf8.size());
        }
        return out;
    }();

    static constexpr std::string_view Name(const Entry& e) noexcept
    {
        return { kData.data() + e.offset, e.name_len };
    }
    static constexpr std::optional<std::string_view> Find(std::string_view name) noexcept
    {
        static_assert(std::ranges::is_sorted(kEntries, {}, Name));
        const auto it = std::ranges::lower_bound(kEntries, name, {}, Name);
        if (it == kEntries.end() || Name(*it) != name) {
            return std::nullopt;
        }
        return std::string_view{ kData.data() + it->offset + it->name_len, it->utf8_len };
    }
};

} // namespace packed_name_table
