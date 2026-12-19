#include "mermaid_util.h"
#include "utf8_codec.h"
#include "utility.h"
#include <algorithm>
#include <cmath>

namespace {

// 描画命令の可変長の置き場をどれも visit に渡す (数える所と詰める所でそろえる)。構造化束縛で受けるので、メンバーを足すと
// コンパイルが止まる。
template <class Drawing, class Visit>
void ForEachBuffer(Drawing& drawing, Visit&& visit)
{
    auto& [width, height, background, defs, layers, chars] = drawing;
    visit(defs);
    visit(chars);
    visit(layers);
    for (auto& layer : layers) {
        auto& [shapes, texts, maths] = layer;
        visit(shapes);
        visit(texts);
        visit(maths);
        for (auto& math : maths) {
            auto& [at, tex, math_drawing] = math;
            visit(tex);
        }
    }
}

} // namespace

mermaid_util::DrawingChars mermaid_util::AppendChars(std::wstring& chars, std::wstring_view s)
{
    const DrawingChars range{ static_cast<uint32_t>(chars.size()), static_cast<uint32_t>(s.size()) };
    chars.append(s);
    return range;
}

void mermaid_util::ShrinkToFit(DiagramDrawing& drawing)
{
    ForEachBuffer(drawing, [](auto& buffer) static { buffer.shrink_to_fit(); });
}

size_t mermaid_util::DrawingBytes(const DiagramDrawing& drawing) noexcept
{
    size_t bytes = sizeof(drawing);
    ForEachBuffer(drawing, [&bytes](const auto& buffer) noexcept { bytes += buffer.size() * sizeof(*buffer.data()); });
    return bytes;
}

mermaid_util::DiagramSize mermaid_util::FittedDiagramSize(const DiagramDrawing& drawing, float max_width) noexcept
{
    float w = drawing.width;
    float h = drawing.height;
    if (!(max_width > 0.0f && w > max_width)) {
        return { w, h };
    }
    h = h * max_width / w;
    w = max_width;
    return { std::ceil(std::floor(w * 64.0f) / 64.0f), std::ceil(std::floor(h * 64.0f) / 64.0f) };
}

std::wstring mermaid_util::SanitizeErrorMessage(std::wstring_view msg, size_t max_len)
{
    std::wstring result;
    result.reserve(std::min(msg.size(), max_len));
    bool prev_space = true; // 先頭の空白は落とす
    bool truncated = false;
    for (size_t i = 0; i < msg.size(); ++i) {
        const wchar_t c = msg[i];
        // 改行・タブに加え、mermaid の文言に入る制御文字 (豆腐表示になる) も空白に潰す。
        if (c <= L' ') {
            if (!prev_space) {
                result += L' ';
                prev_space = true;
            }
            continue;
        }
        prev_space = false;
        result += c;
        if (result.size() >= max_len) {
            // 残りが空白のみなら実質切り詰め無しなので省略記号を付けない。
            const auto rest = msg.substr(i + 1);
            truncated = std::ranges::any_of(rest, [](wchar_t r) static noexcept { return r > L' '; });
            break;
        }
    }
    while (!result.empty() && result.back() == L' ') {
        result.pop_back();
    }
    if (truncated && !result.empty()) {
        // サロゲートペアの後半だけを置き換えると前半が孤立して豆腐になるので、ペアごと省く。
        result.resize(utf8_codec::SnapToCpStart(result, static_cast<uint32_t>(result.size() - 1)));
        result += L'…';
    }
    return result;
}

uint64_t mermaid_util::DiagramRequestHash(std::string_view code, bool dark_mode) noexcept
{
    return RapidHash(code) ^ (static_cast<uint64_t>(dark_mode) * 2654435761ULL); // Knuth multiplicative
}
