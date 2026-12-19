#include "diagram_raster.h"
#include "d2d_util.h"
#include "doc_dwrite_bridge.h"
#include "ascii_util.h"
#include "string_convert.h"
#include "theme_palette.h"
#include "ui_constants.h"
#include "utf8_codec.h"
#include "utility.h"
#include "wic_util.h"
#include <d2d1_3.h>
#include <dwrite_3.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <numbers>
#include <numeric>
#include <ranges>
#include <span>
#include <string>
#include <unordered_map>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;
using Microsoft::WRL::ComPtr;

namespace {

constexpr std::wstring_view kDefaultFamily = L"Segoe UI"sv;
constexpr std::string_view kDefaultFamilyUtf8 = "Segoe UI"sv;
static_assert(std::ranges::equal(kDefaultFamily, kDefaultFamilyUtf8));

// 総称は本文 (Theme) と同じ書体に読み替える。等幅は Theme と同じく候補から入っているものを選ぶ。
constexpr std::pair<std::wstring_view, std::wstring_view> kGenericFamilies[]{
    { L"sans-serif"sv, kDefaultFamily       },
    { L"system-ui"sv,  kDefaultFamily       },
    { L"serif"sv,      L"Times New Roman"sv },
};

bool HasFamily(IDWriteFontCollection* fonts, const wchar_t* name) noexcept
{
    UINT32 index = 0;
    BOOL exists = FALSE;
    return fonts && SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists;
}

template <class Char>
std::basic_string_view<Char> Trim(std::basic_string_view<Char> s) noexcept
{
    static constexpr Char kSpace[]{ Char(' '), Char('\t'), Char('\r'), Char('\n') };
    constexpr std::basic_string_view<Char> spaces(kSpace, std::size(kSpace));
    const auto first = s.find_first_not_of(spaces);
    if (first == s.npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(spaces) - first + 1);
}

// 両端の同じ引用符を外す。
template <class Char>
std::basic_string_view<Char> Unquote(std::basic_string_view<Char> s) noexcept
{
    if (s.size() >= 2 && (s.front() == Char('"') || s.front() == Char('\'')) && s.back() == s.front()) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

struct FamilyChain {
    std::wstring primary;
    ComPtr<IDWriteFontFallback> fallback; // 2 番目以降の候補 → システム。候補が 1 つなら null
};

FamilyChain ChainFor(IDWriteFactory* dw, std::wstring_view css_family)
{
    static std::mutex mutex;
    // 終了時に DirectWrite のオブジェクトを解放させない (解放の順が決まらない)。
    static auto* const chains = new std::unordered_map<std::wstring, FamilyChain, StringTransparentHash, std::equal_to<>>();
    const std::lock_guard lock(mutex);
    if (const auto it = chains->find(css_family); it != chains->end()) {
        return it->second;
    }
    ComPtr<IDWriteFontCollection> fonts;
    dw->GetSystemFontCollection(&fonts);
    const auto families = ResolveFontFamilies(fonts.Get(), css_family);
    FamilyChain chain{ .primary = families.empty() ? std::wstring{ kDefaultFamily } : families.front() };
    if (families.size() > 1) {
        auto rest = families | std::views::drop(1) | std::views::transform([](const std::wstring& f) static noexcept { return f.c_str(); }) |
                    std::ranges::to<std::vector>();
        constexpr DWRITE_UNICODE_RANGE kAll{ 0, 0x10FFFF };
        ComPtr<IDWriteFactory2> dw2;
        ComPtr<IDWriteFontFallbackBuilder> builder;
        ComPtr<IDWriteFontFallback> system;
        if (SUCCEEDED(dw->QueryInterface(IID_PPV_ARGS(&dw2))) && SUCCEEDED(dw2->CreateFontFallbackBuilder(&builder)) &&
            SUCCEEDED(dw2->GetSystemFontFallback(&system)) &&
            SUCCEEDED(builder->AddMapping(&kAll, 1, rest.data(), static_cast<UINT32>(rest.size()))) && SUCCEEDED(builder->AddMappings(system.Get()))) {
            builder->CreateFontFallback(&chain.fallback);
        }
    }
    return chains->emplace(std::wstring{ css_family }, std::move(chain)).first->second;
}

ComPtr<IDWriteTextFormat> CreateDiagramFormat(IDWriteFactory* dw, const DiagramFont& font, const wchar_t* locale)
{
    const FamilyChain chain = ChainFor(dw, font.family);
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dw->CreateTextFormat(chain.primary.c_str(), nullptr, static_cast<DWRITE_FONT_WEIGHT>(font.weight),
                                    font.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, font.size,
                                    locale, &format))) {
        return nullptr;
    }
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextFormat1> format1;
    if (chain.fallback && SUCCEEDED(format.As(&format1))) {
        format1->SetFontFallback(chain.fallback.Get());
    }
    return format;
}

D2D1::Matrix3x2F ToD2D(const std::array<float, 6>& m) noexcept
{
    return D2D1::Matrix3x2F(m[0], m[1], m[2], m[3], m[4], m[5]);
}

// at の変換を base に重ね、筆を at の色にする。
void Place(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, const D2D1::Matrix3x2F& base, const mermaid_util::DrawingPlacement& at)
{
    dc->SetTransform(ToD2D(at.transform) * base);
    brush->SetColor(D2D1::ColorF(at.rgb, at.alpha));
}

// 文字の並びを 1 行の layout に組む。整形 (GetLineMetrics) まで済ませる。空か組めなければ layout は null。
DiagramTextLayouts::Run LayoutRun(IDWriteFactory* dw, DiagramTextMeasurer& formats, const mermaid_util::DiagramDrawing& drawing,
                                 const mermaid_util::DrawingText& t)
{
    const std::wstring_view text = drawing.Chars(t.text);
    if (text.empty()) {
        return {};
    }
    IDWriteTextFormat* format = formats.Format({ .family = drawing.Chars(t.family), .size = t.at.font_size, .weight = t.weight, .italic = t.italic });
    ComPtr<IDWriteTextLayout> layout;
    if (!format || FAILED(dw->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format, 1.0e6f, 1.0e6f, &layout))) {
        return {};
    }
    const DWRITE_TEXT_RANGE all{ 0, static_cast<UINT32>(text.size()) };
    if (t.decoration & mermaid_util::kTextUnderline) {
        layout->SetUnderline(TRUE, all);
    }
    if (t.decoration & mermaid_util::kTextLineThrough) {
        layout->SetStrikethrough(TRUE, all);
    }
    // 文字の並びは 1 行ずつなので、ベースラインは最初の行のものを使う。
    DWRITE_LINE_METRICS line{};
    UINT32 lines = 0;
    layout->GetLineMetrics(&line, 1, &lines);
    if (lines == 0) {
        return {};
    }
    return { std::move(layout), line.baseline };
}

void AppendFontKey(std::wstring& key, const DiagramFont& font)
{
    const auto bits = std::bit_cast<uint32_t>(font.size);
    key.append(font.family);
    key.push_back(L'\0');
    key.push_back(static_cast<wchar_t>(bits & 0xFFFFu));
    key.push_back(static_cast<wchar_t>(bits >> 16));
    key.push_back(static_cast<wchar_t>(font.weight));
    key.push_back(font.italic ? L'i' : L'n');
}

// ---------------------------------------------------------------------------------------------------------------
// mermaid の SVG の解決。ブラウザなら getComputedStyle などで求まる値を自分で求める。mermaid の SVG は許可した要素と属性
// (packages/core/src/svg/allowlist.ts) だけで書かれ、色は値で書かせる (cssVariables: false) ので、CSS の変数と計算は解かない。

constexpr std::string_view kSpaces = " \t\r\n"sv;

// class 属性の語を順に f に渡す。f が true を返したらやめて true を返す。
template <class F>
bool AnyClass(std::string_view classes, F&& f)
{
    while (!classes.empty()) {
        const size_t sp = classes.find(' ');
        if (f(classes.substr(0, sp))) {
            return true;
        }
        if (sp == std::string_view::npos) {
            break;
        }
        classes.remove_prefix(sp + 1);
    }
    return false;
}

bool HasClass(std::string_view classes, std::string_view name) noexcept
{
    return AnyClass(classes, [name](std::string_view c) { return c == name; });
}

using ascii_util::IEquals;

bool IsSpace(char c) noexcept
{
    return kSpaces.contains(c);
}

void SkipSeparators(std::string_view& s) noexcept
{
    while (!s.empty() && (IsSpace(s[0]) || s[0] == ',')) {
        s.remove_prefix(1);
    }
}

// 先頭の数を読み、s をその後ろへ進める。
bool TakeNumber(std::string_view& s, double& out) noexcept
{
    const size_t skip = !s.empty() && s[0] == '+' ? 1 : 0;
    const auto [ptr, ec] = std::from_chars(s.data() + skip, s.data() + s.size(), out);
    if (ec != std::errc{} || !std::isfinite(out)) {
        return false;
    }
    s.remove_prefix(static_cast<size_t>(ptr - s.data()));
    return true;
}

// 数か百分率。百分率は percent_scale を 100% とする。
bool ParseNumberOrPercent(std::string_view t, double percent_scale, double& out) noexcept
{
    if (!TakeNumber(t, out)) {
        return false;
    }
    if (t == "%") {
        out = out / 100.0 * percent_scale;
        return true;
    }
    return t.empty();
}

bool ParseNumberOrPercent(std::string_view t, float percent_scale, float& out) noexcept
{
    double v = 0.0;
    if (!ParseNumberOrPercent(t, double{ percent_scale }, v)) {
        return false;
    }
    const auto f = static_cast<float>(v);
    if (!std::isfinite(f)) {
        return false;
    }
    out = f;
    return true;
}

// 空白とカンマで区切った数を順に f に渡す。読めない字句があるか f が false を返したら false。
template <class F>
bool ForEachNumber(std::string_view s, F&& f)
{
    for (;;) {
        SkipSeparators(s);
        if (s.empty()) {
            return true;
        }
        double v = 0.0;
        if (!TakeNumber(s, v) || !f(v)) {
            return false;
        }
    }
}

// 空白とカンマで区切った数の並びを out に読み、数を返す。out に収まらないか読めなければ nullopt。
std::optional<size_t> ParseNumbers(std::string_view s, std::span<double> out)
{
    size_t n = 0;
    const bool ok = ForEachNumber(s, [&](double v) {
        if (n >= out.size()) {
            return false;
        }
        out[n++] = v;
        return true;
    });
    return ok ? std::optional{ n } : std::nullopt;
}

// separator の位置。括弧と引用符の中は見ない。無ければ npos。
size_t FindTopLevel(std::string_view s, char separator) noexcept
{
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            quote = c == quote ? 0 : quote;
        }
        else if (c == '"' || c == '\'') {
            quote = c;
        }
        else if (c == '(') {
            ++depth;
        }
        else if (c == ')') {
            // 対応の無い ) は入れ子に数えない (CSS と同じく、その宣言だけが無効になる)。
            depth = std::max(depth - 1, 0);
        }
        else if (c == separator && depth == 0) {
            return i;
        }
    }
    return std::string_view::npos;
}

// separator で分けた部分を順に f に渡す (空でも 1 つは渡す)。f が false を返したらやめて false を返す。
template <class F>
bool ForEachTopLevel(std::string_view s, char separator, F&& f)
{
    for (;;) {
        const size_t end = FindTopLevel(s, separator);
        if (!f(s.substr(0, end))) {
            return false;
        }
        if (end == std::string_view::npos) {
            return true;
        }
        s.remove_prefix(end + 1);
    }
}

// style 属性の宣言 (name: value) を順に f(name, value) へ渡す。コロンの無い宣言は飛ばす。
template <class F>
bool ForEachDeclaration(std::string_view style, F&& f)
{
    return ForEachTopLevel(style, ';', [&](std::string_view decl) {
        const size_t colon = decl.find(':');
        return colon == std::string_view::npos || f(Trim(decl.substr(0, colon)), Trim(decl.substr(colon + 1)));
    });
}

// 長さの単位。per_em は font-size に掛ける。
struct LengthUnit {
    std::string_view name;
    double scale;
    bool per_em = false;
};
constexpr LengthUnit kLengthUnits[]{
    { "px", 1.0 },
    { "em", 1.0, true },
    { "ex", 0.5, true },
    { "pt", 96.0 / 72.0 },
    { "pc", 16.0 },
    { "in", 96.0 },
    { "cm", 96.0 / 2.54 },
    { "mm", 96.0 / 25.4 },
    // 根の要素の文字の大きさ。ブラウザでは図を置く html の既定の 16px になる。
    { "rem", 16.0 },
};

// 長さ。単位なしと px は CSS px。% は相手が要るので読めない扱い。
std::optional<float> ParseLength(std::string_view v, float font_size)
{
    v = Trim(v);
    double n = 0.0;
    if (!TakeNumber(v, n)) {
        return std::nullopt;
    }
    double scale = 1.0;
    if (!v.empty()) {
        const auto unit = std::ranges::find_if(kLengthUnits, [v](const LengthUnit& u) { return IEquals(v, u.name); });
        if (unit == std::end(kLengthUnits)) {
            return std::nullopt;
        }
        scale = unit->per_em ? unit->scale * font_size : unit->scale;
    }
    const auto out = static_cast<float>(n * scale);
    return std::isfinite(out) ? std::optional{ out } : std::nullopt;
}

// 長さか、percent_base を 100% とする百分率。
std::optional<float> ParseLengthOrPercent(std::string_view v, float font_size, float percent_base)
{
    v = Trim(v);
    if (!v.ends_with('%')) {
        return ParseLength(v, font_size);
    }
    float out = 0.0f;
    return ParseNumberOrPercent(v, percent_base, out) ? std::optional{ out } : std::nullopt;
}

// SVG の matrix(a b c d e f)。点 (x, y) を (a x + c y + e, b x + d y + f) に移す。DOMMatrix と同じく double で合成する。
struct Mat {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, e = 0.0, f = 0.0;

    std::pair<double, double> Apply(double x, double y) const noexcept
    {
        return { a * x + c * y + e, b * x + d * y + f };
    }
    std::array<double, 6> Values() const noexcept
    {
        return { a, b, c, d, e, f };
    }
};

std::array<float, 6> ToArray(const Mat& m) noexcept
{
    return {
        static_cast<float>(m.a),
        static_cast<float>(m.b),
        static_cast<float>(m.c),
        static_cast<float>(m.d),
        static_cast<float>(m.e),
        static_cast<float>(m.f),
    };
}

// m の後に n を先に当てる (m ∘ n)。子の変換は Compose(親, 子)。
Mat Compose(const Mat& m, const Mat& n) noexcept
{
    return { m.a * n.a + m.c * n.b, m.b * n.a + m.d * n.b, m.a * n.c + m.c * n.d,
             m.b * n.c + m.d * n.d, m.a * n.e + m.c * n.f + m.e, m.b * n.e + m.d * n.f + m.f };
}

bool ParseTransform(std::string_view s, Mat& out)
{
    constexpr double kDeg = std::numbers::pi / 180.0;
    out = {};
    std::array<double, 6> v{};
    for (;;) {
        SkipSeparators(s);
        if (s.empty()) {
            return true;
        }
        const auto open = s.find('(');
        const auto close = s.find(')');
        const auto count = open == std::string_view::npos || close == std::string_view::npos || close < open
                               ? std::nullopt
                               : ParseNumbers(s.substr(open + 1, close - open - 1), v);
        if (!count) {
            return false;
        }
        const size_t n = *count;
        const auto name = Trim(s.substr(0, open));
        s.remove_prefix(close + 1);
        Mat m;
        if (name == "matrix" && n == 6) {
            m = { v[0], v[1], v[2], v[3], v[4], v[5] };
        }
        else if (name == "translate" && (n == 1 || n == 2)) {
            m.e = v[0];
            m.f = n == 2 ? v[1] : 0.0;
        }
        else if (name == "scale" && (n == 1 || n == 2)) {
            m.a = v[0];
            m.d = n == 2 ? v[1] : v[0];
        }
        else if (name == "rotate" && (n == 1 || n == 3)) {
            const double cs = std::cos(v[0] * kDeg);
            const double sn = std::sin(v[0] * kDeg);
            m = { cs, sn, -sn, cs, 0.0, 0.0 };
            if (n == 3) {
                m = Compose(Compose(Mat{ .e = v[1], .f = v[2] }, m), Mat{ .e = -v[1], .f = -v[2] });
            }
        }
        else if (name == "skewX" && n == 1) {
            m.c = std::tan(v[0] * kDeg);
        }
        else if (name == "skewY" && n == 1) {
            m.b = std::tan(v[0] * kDeg);
        }
        else {
            return false;
        }
        out = Compose(out, m);
    }
}

struct Bounds {
    double left = std::numeric_limits<double>::infinity();
    double top = std::numeric_limits<double>::infinity();
    double right = -std::numeric_limits<double>::infinity();
    double bottom = -std::numeric_limits<double>::infinity();

    void Add(double x, double y) noexcept
    {
        left = std::min(left, x);
        top = std::min(top, y);
        right = std::max(right, x);
        bottom = std::max(bottom, y);
    }
    bool Empty() const noexcept
    {
        return !(left <= right && top <= bottom);
    }
    Bounds Transformed(const Mat& m) const noexcept
    {
        Bounds out;
        if (Empty()) {
            return out;
        }
        for (const auto& [x, y] : { m.Apply(left, top), m.Apply(right, top), m.Apply(left, bottom), m.Apply(right, bottom) }) {
            out.Add(x, y);
        }
        return out;
    }
    Bounds Padded(double pad) const noexcept
    {
        return Empty() ? *this : Bounds{ left - pad, top - pad, right + pad, bottom + pad };
    }
    bool Overlaps(const Bounds& o) const noexcept
    {
        return left < o.right && o.left < right && top < o.bottom && o.top < bottom;
    }
};

// 楕円弧の、楕円全体の外接矩形 (SVG 仕様の F.6.5 で中心を求める)。層を分ける判断に使うので大きめでよい。
void AddArcBounds(Bounds& out, double x1, double y1, double rx, double ry, double rotation, bool large, bool sweep, double x2, double y2)
{
    out.Add(x2, y2);
    rx = std::abs(rx);
    ry = std::abs(ry);
    if (rx == 0.0 || ry == 0.0) {
        return;
    }
    const double phi = rotation * std::numbers::pi / 180.0;
    const double cs = std::cos(phi);
    const double sn = std::sin(phi);
    const double dx = (x1 - x2) / 2.0;
    const double dy = (y1 - y2) / 2.0;
    const double xp = cs * dx + sn * dy;
    const double yp = -sn * dx + cs * dy;
    const double lambda = xp * xp / (rx * rx) + yp * yp / (ry * ry);
    if (lambda > 1.0) {
        rx *= std::sqrt(lambda);
        ry *= std::sqrt(lambda);
    }
    const double num = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp;
    const double den = rx * rx * yp * yp + ry * ry * xp * xp;
    const double coef = (den > 0.0 ? std::sqrt(std::max(0.0, num / den)) : 0.0) * (large == sweep ? -1.0 : 1.0);
    const double cxp = coef * rx * yp / ry;
    const double cyp = -coef * ry * xp / rx;
    const double cx = cs * cxp - sn * cyp + (x1 + x2) / 2.0;
    const double cy = sn * cxp + cs * cyp + (y1 + y2) / 2.0;
    const double hx = std::sqrt(rx * rx * cs * cs + ry * ry * sn * sn);
    const double hy = std::sqrt(rx * rx * sn * sn + ry * ry * cs * cs);
    out.Add(cx - hx, cy - hy);
    out.Add(cx + hx, cy + hy);
}

// path の d を、絶対座標の区間にして visitor に順に渡す
template <class Visitor>
bool WalkPath(std::string_view d, Visitor& visitor)
{
    double x = 0.0, y = 0.0, start_x = 0.0, start_y = 0.0;
    double ctrl_x = 0.0, ctrl_y = 0.0; // 直前の C/S・Q/T の制御点
    char command = 0, last = 0;
    const auto number = [&](double& v) {
        SkipSeparators(d);
        return TakeNumber(d, v);
    };
    const auto numbers = [&](double* v, int n) {
        return std::ranges::all_of(v, v + n, number);
    };
    const auto flag = [&](bool& v) {
        SkipSeparators(d);
        if (d.empty() || (d[0] != '0' && d[0] != '1')) {
            return false;
        }
        v = d[0] == '1';
        d.remove_prefix(1);
        return true;
    };
    for (;;) {
        SkipSeparators(d);
        if (d.empty()) {
            return true;
        }
        if (ascii_util::IsAsciiAlpha(d[0])) {
            command = d[0];
            d.remove_prefix(1);
        }
        else if (command == 0) {
            return false;
        }
        const bool rel = command >= 'a';
        const double ox = rel ? x : 0.0;
        const double oy = rel ? y : 0.0;
        const char upper = static_cast<char>(command & ~0x20);
        double v[6]{};
        switch (upper) {
        case 'Z':
            visitor.Close();
            x = start_x;
            y = start_y;
            command = 0;
            last = 'Z';
            continue;
        case 'M':
            if (!numbers(v, 2)) {
                return false;
            }
            x = start_x = ox + v[0];
            y = start_y = oy + v[1];
            visitor.Move(x, y);
            command = rel ? 'l' : 'L';
            last = 'M';
            continue;
        case 'L':
            if (!numbers(v, 2)) {
                return false;
            }
            x = ox + v[0];
            y = oy + v[1];
            visitor.Line(x, y);
            break;
        case 'H':
        case 'V':
            if (!numbers(v, 1)) {
                return false;
            }
            (upper == 'H' ? x : y) = (upper == 'H' ? ox : oy) + v[0];
            visitor.Line(x, y);
            break;
        case 'C':
        case 'S': {
            const bool smooth = upper == 'S';
            const int n = smooth ? 4 : 6;
            if (!numbers(v, n)) {
                return false;
            }
            const bool reflect = last == 'C' || last == 'S';
            const double c1x = !smooth ? ox + v[0] : reflect ? 2 * x - ctrl_x
                                                             : x;
            const double c1y = !smooth ? oy + v[1] : reflect ? 2 * y - ctrl_y
                                                             : y;
            ctrl_x = ox + v[n - 4];
            ctrl_y = oy + v[n - 3];
            x = ox + v[n - 2];
            y = oy + v[n - 1];
            visitor.Cubic(c1x, c1y, ctrl_x, ctrl_y, x, y);
            break;
        }
        case 'Q':
        case 'T': {
            const bool smooth = upper == 'T';
            const int n = smooth ? 2 : 4;
            if (!numbers(v, n)) {
                return false;
            }
            const bool reflect = last == 'Q' || last == 'T';
            ctrl_x = !smooth ? ox + v[0] : reflect ? 2 * x - ctrl_x
                                                   : x;
            ctrl_y = !smooth ? oy + v[1] : reflect ? 2 * y - ctrl_y
                                                   : y;
            x = ox + v[n - 2];
            y = oy + v[n - 1];
            visitor.Quad(ctrl_x, ctrl_y, x, y);
            break;
        }
        case 'A': {
            bool large = false;
            bool sweep = false;
            if (!number(v[0]) || !number(v[1]) || !number(v[2]) || !flag(large) || !flag(sweep) || !number(v[3]) || !number(v[4])) {
                return false;
            }
            const double x1 = x;
            const double y1 = y;
            x = ox + v[3];
            y = oy + v[4];
            visitor.Arc(x1, y1, v[0], v[1], v[2], large, sweep, x, y);
            break;
        }
        default:
            return false;
        }
        last = upper;
    }
}

// path の d の外接矩形 (曲線は制御点を含める)。読めないところで止め、そこまでの範囲を返す。
Bounds PathBounds(std::string_view d)
{
    struct Visitor {
        Bounds out;
        void Move(double x, double y)
        {
            out.Add(x, y);
        }
        void Line(double x, double y)
        {
            out.Add(x, y);
        }
        void Cubic(double x1, double y1, double x2, double y2, double x, double y)
        {
            out.Add(x1, y1);
            out.Add(x2, y2);
            out.Add(x, y);
        }
        void Quad(double x1, double y1, double x, double y)
        {
            out.Add(x1, y1);
            out.Add(x, y);
        }
        void Arc(double x1, double y1, double rx, double ry, double rotation, bool large, bool sweep, double x2, double y2)
        {
            AddArcBounds(out, x1, y1, rx, ry, rotation, large, sweep, x2, y2);
        }
        void Close()
        {}
    } visitor;
    WalkPath(d, visitor);
    return visitor.out;
}

// polygon・polyline の points の外接矩形。読めなければ空 (層を分ける判断に使わない)。
Bounds PointsBounds(std::string_view points)
{
    Bounds out;
    std::optional<double> x;
    const bool ok = ForEachNumber(points, [&](double v) {
        if (x) {
            out.Add(*x, v);
            x.reset();
        }
        else {
            x = v;
        }
        return true;
    });
    return ok ? out : Bounds{};
}

// ---- XML ----

constexpr uint32_t kNoNode = UINT32_MAX;

// 値と文字は、実体参照が無ければ元の SVG を指し、あれば XmlDoc::decoded を指す。
struct XmlAttr {
    std::string_view name;
    std::string_view value;
};

// name が空の節は文字。attrs と children は XmlDoc の配列を指す。
struct XmlNode {
    std::string_view name;
    std::string_view text;
    std::span<const XmlAttr> attrs;
    std::span<const uint32_t> children;
    uint32_t parent = kNoNode;

    std::optional<std::string_view> Attr(std::string_view n) const noexcept
    {
        const auto it = std::ranges::find(attrs, n, &XmlAttr::name);
        return it == attrs.end() ? std::nullopt : std::optional{ it->value };
    }
};

// 根の要素は nodes[0]。名前は元の SVG を指すので、SVG は XmlDoc より長く生かす。
// 節ごとに vector を持つと要素ごとに 2 回確保するので、属性と子は文書で 1 つの配列に詰める。節がそれを指すので写さない。
struct XmlDoc {
    std::vector<XmlNode> nodes;
    std::vector<XmlAttr> attrs;
    std::vector<uint32_t> children; // 親ごとに文書の順
    std::deque<std::string> decoded;

    XmlDoc() = default;
    XmlDoc(const XmlDoc&) = delete;
    XmlDoc& operator=(const XmlDoc&) = delete;
};

std::optional<std::string_view> DecodeXmlText(std::string_view in, XmlDoc& doc)
{
    if (!in.contains('&')) {
        return in;
    }
    std::string& out = doc.decoded.emplace_back();
    out.reserve(in.size());
    for (;;) {
        const auto amp = in.find('&');
        out.append(in.substr(0, amp));
        if (amp == std::string_view::npos) {
            return out;
        }
        const auto semi = in.find(';', amp);
        if (semi == std::string_view::npos || semi - amp > 12) {
            return std::nullopt;
        }
        const auto name = in.substr(amp + 1, semi - amp - 1);
        if (name == "amp") {
            out += '&';
        }
        else if (name == "lt") {
            out += '<';
        }
        else if (name == "gt") {
            out += '>';
        }
        else if (name == "quot") {
            out += '"';
        }
        else if (name == "apos") {
            out += '\'';
        }
        else if (name.size() > 1 && name[0] == '#') {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const auto digits = name.substr(hex ? 2 : 1);
            uint32_t cp = 0;
            char buf[4];
            const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
            const uint32_t len = cp > 0 && cp <= 0x10FFFF ? utf8_codec::EncodeCp(cp, buf) : 0;
            if (digits.empty() || ec != std::errc{} || ptr != digits.data() + digits.size() || len == 0) {
                return std::nullopt;
            }
            out.append(buf, len);
        }
        else {
            return std::nullopt;
        }
        in.remove_prefix(semi + 1);
    }
}

// 要素・属性・文字だけの XML。
bool ParseXml(std::string_view s, XmlDoc& doc)
{
    constexpr auto npos = std::string_view::npos;
    auto& nodes = doc.nodes;
    std::vector<uint32_t> open;
    std::vector<uint32_t> attr_ends; // 節ごとの doc.attrs の終わり
    const auto add = [&](XmlNode&& node) {
        const auto index = static_cast<uint32_t>(nodes.size());
        node.parent = open.empty() ? kNoNode : open.back();
        nodes.push_back(std::move(node));
        attr_ends.push_back(static_cast<uint32_t>(doc.attrs.size()));
        return index;
    };
    const auto add_text = [&](std::string_view text) {
        if (!open.empty() && !text.empty()) {
            add(XmlNode{ .text = text });
        }
    };
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '<') {
            const size_t end = std::min(s.find('<', i), s.size());
            const auto text = DecodeXmlText(s.substr(i, end - i), doc);
            if (!text) {
                return false;
            }
            add_text(*text);
            i = end;
            continue;
        }
        const auto rest = s.substr(i);
        const auto skip_past = [&](std::string_view terminator) {
            const size_t e = s.find(terminator, i);
            i = e == npos ? npos : e + terminator.size();
            return e != npos;
        };
        if (rest.starts_with("<!--")) {
            if (!skip_past("-->")) {
                return false;
            }
            continue;
        }
        if (rest.starts_with("<![CDATA[")) {
            const size_t e = s.find("]]>", i);
            if (e == npos) {
                return false;
            }
            add_text(s.substr(i + 9, e - i - 9));
            i = e + 3;
            continue;
        }
        if (rest.starts_with("<?") || rest.starts_with("<!")) {
            if (!skip_past(rest[1] == '?' ? "?>"sv : ">"sv)) {
                return false;
            }
            continue;
        }
        if (rest.starts_with("</")) {
            const size_t e = s.find('>', i);
            if (e == npos || open.empty() || nodes[open.back()].name != Trim(s.substr(i + 2, e - i - 2))) {
                return false;
            }
            open.pop_back();
            i = e + 1;
            continue;
        }
        size_t p = i + 1;
        const size_t name_end = s.find_first_of(" \t\r\n/>", p);
        if (name_end == npos || name_end == p) {
            return false;
        }
        XmlNode element{ .name = s.substr(p, name_end - p) };
        p = name_end;
        bool closed = false;
        for (;;) {
            p = s.find_first_not_of(kSpaces, p);
            if (p == npos) {
                return false;
            }
            if (s[p] == '>') {
                ++p;
                break;
            }
            if (s[p] == '/') {
                if (p + 1 >= s.size() || s[p + 1] != '>') {
                    return false;
                }
                p += 2;
                closed = true;
                break;
            }
            const size_t eq = s.find_first_of("= \t\r\n/>", p);
            if (eq == npos || eq == p) {
                return false;
            }
            const auto name = s.substr(p, eq - p);
            p = s.find_first_not_of(kSpaces, eq);
            if (p == npos || s[p] != '=') {
                return false;
            }
            p = s.find_first_not_of(kSpaces, p + 1);
            if (p == npos || (s[p] != '"' && s[p] != '\'')) {
                return false;
            }
            const size_t close = s.find(s[p], p + 1);
            const auto value = close == npos ? std::nullopt : DecodeXmlText(s.substr(p + 1, close - p - 1), doc);
            if (!value) {
                return false;
            }
            doc.attrs.push_back({ name, *value });
            p = close + 1;
        }
        if (open.empty() && !nodes.empty()) {
            return false;
        }
        const auto index = add(std::move(element));
        if (!closed) {
            open.push_back(index);
        }
        i = p;
    }
    if (!open.empty() || nodes.empty()) {
        return false;
    }
    // 子を親ごとにまとめる (数えて詰める)。詰め終えると starts[p] は p の子の終わり、starts[p - 1] は始まりになる。
    std::vector<uint32_t> starts(nodes.size() + 1, 0);
    for (const XmlNode& n : nodes) {
        if (n.parent != kNoNode) {
            ++starts[n.parent + 1];
        }
    }
    std::partial_sum(starts.begin(), starts.end(), starts.begin());
    doc.children.resize(starts.back());
    for (uint32_t k = 0; k < nodes.size(); ++k) {
        if (nodes[k].parent != kNoNode) {
            doc.children[starts[nodes[k].parent]++] = k;
        }
    }
    const std::span<const XmlAttr> attrs{ doc.attrs };
    const std::span<const uint32_t> children{ doc.children };
    uint32_t attr_begin = 0;
    for (uint32_t k = 0; k < nodes.size(); ++k) {
        nodes[k].attrs = attrs.subspan(attr_begin, attr_ends[k] - attr_begin);
        attr_begin = attr_ends[k];
        const uint32_t child_begin = k == 0 ? 0 : starts[k - 1];
        nodes[k].children = children.subspan(child_begin, starts[k] - child_begin);
    }
    return true;
}

// ---- 色 ----

struct Rgba {
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f; // 0〜1
};

struct NamedColor {
    std::string_view name;
    uint32_t rgb;
};

// CSS Color 4 の色名。二分探索するので名前の順に並べる。
constexpr NamedColor kNamedColors[]{
    { "aliceblue",            0xf0f8ff },
    { "antiquewhite",         0xfaebd7 },
    { "aqua",                 0x00ffff },
    { "aquamarine",           0x7fffd4 },
    { "azure",                0xf0ffff },
    { "beige",                0xf5f5dc },
    { "bisque",               0xffe4c4 },
    { "black",                0x000000 },
    { "blanchedalmond",       0xffebcd },
    { "blue",                 0x0000ff },
    { "blueviolet",           0x8a2be2 },
    { "brown",                0xa52a2a },
    { "burlywood",            0xdeb887 },
    { "cadetblue",            0x5f9ea0 },
    { "chartreuse",           0x7fff00 },
    { "chocolate",            0xd2691e },
    { "coral",                0xff7f50 },
    { "cornflowerblue",       0x6495ed },
    { "cornsilk",             0xfff8dc },
    { "crimson",              0xdc143c },
    { "cyan",                 0x00ffff },
    { "darkblue",             0x00008b },
    { "darkcyan",             0x008b8b },
    { "darkgoldenrod",        0xb8860b },
    { "darkgray",             0xa9a9a9 },
    { "darkgreen",            0x006400 },
    { "darkgrey",             0xa9a9a9 },
    { "darkkhaki",            0xbdb76b },
    { "darkmagenta",          0x8b008b },
    { "darkolivegreen",       0x556b2f },
    { "darkorange",           0xff8c00 },
    { "darkorchid",           0x9932cc },
    { "darkred",              0x8b0000 },
    { "darksalmon",           0xe9967a },
    { "darkseagreen",         0x8fbc8f },
    { "darkslateblue",        0x483d8b },
    { "darkslategray",        0x2f4f4f },
    { "darkslategrey",        0x2f4f4f },
    { "darkturquoise",        0x00ced1 },
    { "darkviolet",           0x9400d3 },
    { "deeppink",             0xff1493 },
    { "deepskyblue",          0x00bfff },
    { "dimgray",              0x696969 },
    { "dimgrey",              0x696969 },
    { "dodgerblue",           0x1e90ff },
    { "firebrick",            0xb22222 },
    { "floralwhite",          0xfffaf0 },
    { "forestgreen",          0x228b22 },
    { "fuchsia",              0xff00ff },
    { "gainsboro",            0xdcdcdc },
    { "ghostwhite",           0xf8f8ff },
    { "gold",                 0xffd700 },
    { "goldenrod",            0xdaa520 },
    { "gray",                 0x808080 },
    { "green",                0x008000 },
    { "greenyellow",          0xadff2f },
    { "grey",                 0x808080 },
    { "honeydew",             0xf0fff0 },
    { "hotpink",              0xff69b4 },
    { "indianred",            0xcd5c5c },
    { "indigo",               0x4b0082 },
    { "ivory",                0xfffff0 },
    { "khaki",                0xf0e68c },
    { "lavender",             0xe6e6fa },
    { "lavenderblush",        0xfff0f5 },
    { "lawngreen",            0x7cfc00 },
    { "lemonchiffon",         0xfffacd },
    { "lightblue",            0xadd8e6 },
    { "lightcoral",           0xf08080 },
    { "lightcyan",            0xe0ffff },
    { "lightgoldenrodyellow", 0xfafad2 },
    { "lightgray",            0xd3d3d3 },
    { "lightgreen",           0x90ee90 },
    { "lightgrey",            0xd3d3d3 },
    { "lightpink",            0xffb6c1 },
    { "lightsalmon",          0xffa07a },
    { "lightseagreen",        0x20b2aa },
    { "lightskyblue",         0x87cefa },
    { "lightslategray",       0x778899 },
    { "lightslategrey",       0x778899 },
    { "lightsteelblue",       0xb0c4de },
    { "lightyellow",          0xffffe0 },
    { "lime",                 0x00ff00 },
    { "limegreen",            0x32cd32 },
    { "linen",                0xfaf0e6 },
    { "magenta",              0xff00ff },
    { "maroon",               0x800000 },
    { "mediumaquamarine",     0x66cdaa },
    { "mediumblue",           0x0000cd },
    { "mediumorchid",         0xba55d3 },
    { "mediumpurple",         0x9370db },
    { "mediumseagreen",       0x3cb371 },
    { "mediumslateblue",      0x7b68ee },
    { "mediumspringgreen",    0x00fa9a },
    { "mediumturquoise",      0x48d1cc },
    { "mediumvioletred",      0xc71585 },
    { "midnightblue",         0x191970 },
    { "mintcream",            0xf5fffa },
    { "mistyrose",            0xffe4e1 },
    { "moccasin",             0xffe4b5 },
    { "navajowhite",          0xffdead },
    { "navy",                 0x000080 },
    { "oldlace",              0xfdf5e6 },
    { "olive",                0x808000 },
    { "olivedrab",            0x6b8e23 },
    { "orange",               0xffa500 },
    { "orangered",            0xff4500 },
    { "orchid",               0xda70d6 },
    { "palegoldenrod",        0xeee8aa },
    { "palegreen",            0x98fb98 },
    { "paleturquoise",        0xafeeee },
    { "palevioletred",        0xdb7093 },
    { "papayawhip",           0xffefd5 },
    { "peachpuff",            0xffdab9 },
    { "peru",                 0xcd853f },
    { "pink",                 0xffc0cb },
    { "plum",                 0xdda0dd },
    { "powderblue",           0xb0e0e6 },
    { "purple",               0x800080 },
    { "rebeccapurple",        0x663399 },
    { "red",                  0xff0000 },
    { "rosybrown",            0xbc8f8f },
    { "royalblue",            0x4169e1 },
    { "saddlebrown",          0x8b4513 },
    { "salmon",               0xfa8072 },
    { "sandybrown",           0xf4a460 },
    { "seagreen",             0x2e8b57 },
    { "seashell",             0xfff5ee },
    { "sienna",               0xa0522d },
    { "silver",               0xc0c0c0 },
    { "skyblue",              0x87ceeb },
    { "slateblue",            0x6a5acd },
    { "slategray",            0x708090 },
    { "slategrey",            0x708090 },
    { "snow",                 0xfffafa },
    { "springgreen",          0x00ff7f },
    { "steelblue",            0x4682b4 },
    { "tan",                  0xd2b48c },
    { "teal",                 0x008080 },
    { "thistle",              0xd8bfd8 },
    { "tomato",               0xff6347 },
    { "turquoise",            0x40e0d0 },
    { "violet",               0xee82ee },
    { "wheat",                0xf5deb3 },
    { "white",                0xffffff },
    { "whitesmoke",           0xf5f5f5 },
    { "yellow",               0xffff00 },
    { "yellowgreen",          0x9acd32 },
};
static_assert(std::ranges::is_sorted(kNamedColors, {}, &NamedColor::name));

Rgba FromRgb(uint32_t rgb) noexcept
{
    return { ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f };
}

bool ParseHexColor(std::string_view hex, Rgba& out) noexcept
{
    uint32_t v = 0;
    const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), v, 16);
    if (ec != std::errc{} || ptr != hex.data() + hex.size()) {
        return false;
    }
    const auto nibble = [v](int i) { return static_cast<float>((v >> (i * 4)) & 0xF) * 17.0f / 255.0f; };
    const auto byte = [v](int i) { return static_cast<float>((v >> (i * 8)) & 0xFF) / 255.0f; };
    switch (hex.size()) {
    case 3:
        out = { nibble(2), nibble(1), nibble(0), 1.0f };
        return true;
    case 4:
        out = { nibble(3), nibble(2), nibble(1), nibble(0) };
        return true;
    case 6:
        out = { byte(2), byte(1), byte(0), 1.0f };
        return true;
    case 8:
        out = { byte(3), byte(2), byte(1), byte(0) };
        return true;
    default:
        return false;
    }
}

// 関数の引数を、空白・カンマ・/ で区切った字句にする。/ はそれ自体も字句にする (rgb(r g b / a))。
std::vector<std::string_view> FunctionTokens(std::string_view s)
{
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < s.size()) {
        if (IsSpace(s[i]) || s[i] == ',') {
            ++i;
            continue;
        }
        if (s[i] == '/') {
            out.push_back(s.substr(i, 1));
            ++i;
            continue;
        }
        const size_t end = std::min(s.find_first_of(" \t\r\n,/", i), s.size());
        out.push_back(s.substr(i, end - i));
        i = end;
    }
    return out;
}

// CSS Color 4 の色空間。成分は仕様の基準の範囲で持つ (RGB と XYZ は 0〜1、hsl・hwb の S・L・W・B と lab・lch の L は
// 0〜100、oklab・oklch の L は 0〜1、色相は度)。
enum class ColorSpace : uint8_t {
    Srgb,
    SrgbLinear,
    DisplayP3,
    DisplayP3Linear,
    A98Rgb,
    ProPhotoRgb,
    Rec2020,
    XyzD50,
    XyzD65,
    Hsl,
    Hwb,
    Lab,
    Lch,
    Oklab,
    Oklch,
};

// 別の空間で補間するときに、欠けた成分 (none) を引き継ぐ相手 (CSS Color 4 の analogous components)。
enum class Analog : uint8_t {
    None,
    Red,
    Green,
    Blue,
    Lightness,
    Colorfulness,
    Hue,
    OpponentA,
    OpponentB,
};

struct ColorSpaceInfo {
    std::string_view name; // color() と color-mix() の in に書く名前
    std::array<Analog, 3> analogs;
};

constexpr std::array kRgbAnalogs{ Analog::Red, Analog::Green, Analog::Blue };
constexpr std::array kLabAnalogs{ Analog::Lightness, Analog::OpponentA, Analog::OpponentB };
constexpr std::array kLchAnalogs{ Analog::Lightness, Analog::Colorfulness, Analog::Hue };

// ColorSpace の順。
constexpr ColorSpaceInfo kColorSpaces[]{
    { "srgb",              kRgbAnalogs                                              },
    { "srgb-linear",       kRgbAnalogs                                              },
    { "display-p3",        kRgbAnalogs                                              },
    { "display-p3-linear", kRgbAnalogs                                              },
    { "a98-rgb",           kRgbAnalogs                                              },
    { "prophoto-rgb",      kRgbAnalogs                                              },
    { "rec2020",           kRgbAnalogs                                              },
    { "xyz-d50",           kRgbAnalogs                                              },
    { "xyz-d65",           kRgbAnalogs                                              },
    { "hsl",               { Analog::Hue, Analog::Colorfulness, Analog::Lightness } },
    { "hwb",               { Analog::Hue, Analog::None, Analog::None }              },
    { "lab",               kLabAnalogs                                              },
    { "lch",               kLchAnalogs                                              },
    { "oklab",             kLabAnalogs                                              },
    { "oklch",             kLchAnalogs                                              },
};
static_assert(std::size(kColorSpaces) == std::to_underlying(ColorSpace::Oklch) + 1);

constexpr const ColorSpaceInfo& Info(ColorSpace space) noexcept
{
    return kColorSpaces[std::to_underlying(space)];
}

// 色相の成分の位置。極座標でない空間は -1。
constexpr int HueIndex(ColorSpace space) noexcept
{
    const auto& analogs = Info(space).analogs;
    const auto it = std::ranges::find(analogs, Analog::Hue);
    return it == analogs.end() ? -1 : static_cast<int>(it - analogs.begin());
}

// name の色空間を last までから探す (color() に書けるのは XYZ まで)。xyz は xyz-d65。
std::optional<ColorSpace> FindColorSpace(std::string_view name, ColorSpace last) noexcept
{
    if (ascii_util::iequal(name, "xyz")) {
        return ColorSpace::XyzD65;
    }
    for (uint8_t i = 0; i <= std::to_underlying(last); ++i) {
        if (IEquals(name, kColorSpaces[i].name)) {
            return static_cast<ColorSpace>(i);
        }
    }
    return std::nullopt;
}

using Vec3 = std::array<double, 3>;
using Matrix3 = std::array<Vec3, 3>;

// 色。欠けた成分 (none) は値を 0 にして missing に印を付ける (補間の外では 0 として働く)。
struct CssColor {
    ColorSpace space = ColorSpace::Srgb;
    Vec3 c{};
    double alpha = 1.0;
    uint8_t missing = 0; // bit 0〜2 が c、kMissingAlpha が alpha
};
constexpr uint8_t kMissingAlpha = 1 << 3;

CssColor FromRgba(const Rgba& c) noexcept
{
    return {
        .c = { c.r, c.g, c.b },
        .alpha = c.a
    };
}

Vec3 Multiply(const Matrix3& m, const Vec3& v) noexcept
{
    Vec3 out{};
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
    }
    return out;
}

// 以下の変換の行列と式は CSS Color 4 の見本のコード (conversions.js) のもの。XYZ は prophoto-rgb と lab が D50、ほかは D65。
constexpr Matrix3 kLinearSrgbToXyz{
    {
     { 506752.0 / 1228815.0, 87881.0 / 245763.0, 12673.0 / 70218.0 },
     { 87098.0 / 409605.0, 175762.0 / 245763.0, 12673.0 / 175545.0 },
     { 7918.0 / 409605.0, 87881.0 / 737289.0, 1001167.0 / 1053270.0 },
     }
};
constexpr Matrix3 kXyzToLinearSrgb{
    {
     { 12831.0 / 3959.0, -329.0 / 214.0, -1974.0 / 3959.0 },
     { -851781.0 / 878810.0, 1648619.0 / 878810.0, 36519.0 / 878810.0 },
     { 705.0 / 12673.0, -2585.0 / 12673.0, 705.0 / 667.0 },
     }
};
constexpr Matrix3 kLinearP3ToXyz{
    {
     { 608311.0 / 1250200.0, 189793.0 / 714400.0, 198249.0 / 1000160.0 },
     { 35783.0 / 156275.0, 247089.0 / 357200.0, 198249.0 / 2500400.0 },
     { 0.0, 32229.0 / 714400.0, 5220557.0 / 5000800.0 },
     }
};
constexpr Matrix3 kXyzToLinearP3{
    {
     { 446124.0 / 178915.0, -333277.0 / 357830.0, -72051.0 / 178915.0 },
     { -14852.0 / 17905.0, 63121.0 / 35810.0, 423.0 / 17905.0 },
     { 11844.0 / 330415.0, -50337.0 / 660830.0, 316169.0 / 330415.0 },
     }
};
constexpr Matrix3 kLinearA98ToXyz{
    {
     { 573536.0 / 994567.0, 263643.0 / 1420810.0, 187206.0 / 994567.0 },
     { 591459.0 / 1989134.0, 6239551.0 / 9945670.0, 374412.0 / 4972835.0 },
     { 53769.0 / 1989134.0, 351524.0 / 4972835.0, 4929758.0 / 4972835.0 },
     }
};
constexpr Matrix3 kXyzToLinearA98{
    {
     { 1829569.0 / 896150.0, -506331.0 / 896150.0, -308931.0 / 896150.0 },
     { -851781.0 / 878810.0, 1648619.0 / 878810.0, 36519.0 / 878810.0 },
     { 16779.0 / 1248040.0, -147721.0 / 1248040.0, 1266979.0 / 1248040.0 },
     }
};
constexpr Matrix3 kLinearProPhotoToXyzD50{
    {
     { 0.79776664490064230, 0.13518129740053308, 0.03134773412839220 },
     { 0.28807482881940130, 0.71183523424187300, 0.00008993693872564 },
     { 0.0, 0.0, 0.82510460251046020 },
     }
};
constexpr Matrix3 kXyzD50ToLinearProPhoto{
    {
     { 1.34578688164715830, -0.25557208737979464, -0.05110186497554526 },
     { -0.54463070512490190, 1.50824774284514680, 0.02052744743642139 },
     { 0.0, 0.0, 1.21196754563894520 },
     }
};
constexpr Matrix3 kLinearRec2020ToXyz{
    {
     { 63426534.0 / 99577255.0, 20160776.0 / 139408157.0, 47086771.0 / 278816314.0 },
     { 26158966.0 / 99577255.0, 472592308.0 / 697040785.0, 8267143.0 / 139408157.0 },
     { 0.0, 19567812.0 / 697040785.0, 295819943.0 / 278816314.0 },
     }
};
constexpr Matrix3 kXyzToLinearRec2020{
    {
     { 30757411.0 / 17917100.0, -6372589.0 / 17917100.0, -4539589.0 / 17917100.0 },
     { -19765991.0 / 29648200.0, 47925759.0 / 29648200.0, 467509.0 / 29648200.0 },
     { 792561.0 / 44930125.0, -1921689.0 / 44930125.0, 42328811.0 / 44930125.0 },
     }
};
// 白色点を移す (Bradford)。
constexpr Matrix3 kD65ToD50{
    {
     { 1.0479297925449969, 0.022946870601609652, -0.05019226628920524 },
     { 0.02962780877005599, 0.9904344267538799, -0.017073799063418826 },
     { -0.009243040646204504, 0.015055191490298152, 0.7518742814281371 },
     }
};
constexpr Matrix3 kD50ToD65{
    {
     { 0.955473421488075, -0.02309845494876471, 0.06325924320057072 },
     { -0.0283697093338637, 1.0099953980813041, 0.021041441191917323 },
     { 0.012314014864481998, -0.020507649298898964, 1.330365926242124 },
     }
};
constexpr Matrix3 kXyzToLms{
    {
     { 0.8190224379967030, 0.3619062600528904, -0.1288737815209879 },
     { 0.0329836539323885, 0.9292868615863434, 0.0361446663506424 },
     { 0.0481771893596242, 0.2642395317527308, 0.6335478284694309 },
     }
};
constexpr Matrix3 kLmsToOklab{
    {
     { 0.2104542683093140, 0.7936177747023054, -0.0040720430116193 },
     { 1.9779985324311684, -2.4285922420485799, 0.4505937096174110 },
     { 0.0259040424655478, 0.7827717124575296, -0.8086757549230774 },
     }
};
constexpr Matrix3 kOklabToLms{
    {
     { 1.0, 0.3963377773761749, 0.2158037573099136 },
     { 1.0, -0.1055613458156586, -0.0638541728258133 },
     { 1.0, -0.0894841775298119, -1.2914855480194092 },
     }
};
constexpr Matrix3 kLmsToXyz{
    {
     { 1.2268798758459243, -0.5578149944602171, 0.2813910456659647 },
     { -0.0405757452148008, 1.1122868032803170, -0.0717110580655164 },
     { -0.0763729366746601, -0.4214933324022432, 1.5869240198367816 },
     }
};
constexpr Vec3 kD50White{ 0.3457 / 0.3585, 1.0, (1.0 - 0.3457 - 0.3585) / 0.3585 };
constexpr double kLabEpsilon = 216.0 / 24389.0;
constexpr double kLabKappa = 24389.0 / 27.0;

double SignedPow(double v, double e) noexcept
{
    return std::copysign(std::pow(std::abs(v), e), v);
}

double SrgbToLinear(double v) noexcept
{
    const double a = std::abs(v);
    return a <= 0.04045 ? v / 12.92 : std::copysign(std::pow((a + 0.055) / 1.055, 2.4), v);
}

double LinearToSrgb(double v) noexcept
{
    const double a = std::abs(v);
    return a > 0.0031308 ? std::copysign(1.055 * std::pow(a, 1.0 / 2.4) - 0.055, v) : 12.92 * v;
}

double ProPhotoToLinear(double v) noexcept
{
    return std::abs(v) <= 16.0 / 512.0 ? v / 16.0 : SignedPow(v, 1.8);
}

double LinearToProPhoto(double v) noexcept
{
    return std::abs(v) >= 1.0 / 512.0 ? SignedPow(v, 1.0 / 1.8) : 16.0 * v;
}

double Linear(double v) noexcept
{
    return v;
}

constexpr Matrix3 kIdentity{
    {
     { 1.0, 0.0, 0.0 },
     { 0.0, 1.0, 0.0 },
     { 0.0, 0.0, 1.0 },
     }
};

// 線形の値にして行列を掛けると XYZ になる空間 (RGB と XYZ)。
struct MatrixSpace {
    Matrix3 to_xyz;
    Matrix3 from_xyz;
    double (*to_linear)(double) = Linear;
    double (*from_linear)(double) = Linear;
    bool d50 = false; // 行列の XYZ が D50
};

// ColorSpace の Srgb から XyzD65 までの順。
constexpr MatrixSpace kMatrixSpaces[]{
    { kLinearSrgbToXyz, kXyzToLinearSrgb, SrgbToLinear, LinearToSrgb },
    { kLinearSrgbToXyz, kXyzToLinearSrgb },
    { kLinearP3ToXyz, kXyzToLinearP3, SrgbToLinear, LinearToSrgb },
    { kLinearP3ToXyz, kXyzToLinearP3 },
    { kLinearA98ToXyz, kXyzToLinearA98, [](double v) { return SignedPow(v, 563.0 / 256.0); }, [](double v) { return SignedPow(v, 256.0 / 563.0); } },
    { kLinearProPhotoToXyzD50, kXyzD50ToLinearProPhoto, ProPhotoToLinear, LinearToProPhoto, true },
    { kLinearRec2020ToXyz, kXyzToLinearRec2020, [](double v) { return SignedPow(v, 2.4); }, [](double v) { return SignedPow(v, 1.0 / 2.4); } },
    { .to_xyz = kIdentity, .from_xyz = kIdentity, .d50 = true },
    { .to_xyz = kIdentity, .from_xyz = kIdentity },
};
static_assert(std::size(kMatrixSpaces) == std::to_underlying(ColorSpace::XyzD65) + 1);

double NormalizeHue(double h) noexcept
{
    return std::fmod(std::fmod(h, 360.0) + 360.0, 360.0);
}

Vec3 HslToSrgb(const Vec3& hsl) noexcept
{
    const double h = NormalizeHue(hsl[0]);
    const double s = hsl[1] / 100.0;
    const double l = hsl[2] / 100.0;
    const auto channel = [&](double n) {
        const double k = std::fmod(n + h / 30.0, 12.0);
        return l - s * std::min(l, 1.0 - l) * std::max(-1.0, std::min({ k - 3.0, 9.0 - k, 1.0 }));
    };
    return { channel(0.0), channel(8.0), channel(4.0) };
}

Vec3 HwbToSrgb(const Vec3& hwb) noexcept
{
    const double w = hwb[1] / 100.0;
    const double b = hwb[2] / 100.0;
    if (w + b >= 1.0) {
        const double gray = w / (w + b);
        return { gray, gray, gray };
    }
    Vec3 rgb = HslToSrgb({ hwb[0], 100.0, 50.0 });
    for (double& v : rgb) {
        v = v * (1.0 - w - b) + w;
    }
    return rgb;
}

Vec3 SrgbToHsl(const Vec3& rgb) noexcept
{
    const auto [lo, hi] = std::minmax({ rgb[0], rgb[1], rgb[2] });
    const double l = (lo + hi) / 2.0;
    const double d = hi - lo;
    double h = 0.0;
    double s = 0.0;
    if (d != 0.0) {
        s = l == 0.0 || l == 1.0 ? 0.0 : (hi - l) / std::min(l, 1.0 - l);
        if (hi == rgb[0]) {
            h = (rgb[1] - rgb[2]) / d + (rgb[1] < rgb[2] ? 6.0 : 0.0);
        }
        else if (hi == rgb[1]) {
            h = (rgb[2] - rgb[0]) / d + 2.0;
        }
        else {
            h = (rgb[0] - rgb[1]) / d + 4.0;
        }
        h *= 60.0;
    }
    // 色域から大きく外れた色は彩度が負になるので、色相を半周回して正にする。
    if (s < 0.0) {
        h += 180.0;
        s = -s;
    }
    return { NormalizeHue(h), s * 100.0, l * 100.0 };
}

Vec3 SrgbToHwb(const Vec3& rgb) noexcept
{
    const auto [lo, hi] = std::minmax({ rgb[0], rgb[1], rgb[2] });
    return { SrgbToHsl(rgb)[0], lo * 100.0, (1.0 - hi) * 100.0 };
}

Vec3 XyzD50ToLab(const Vec3& xyz) noexcept
{
    Vec3 f{};
    for (size_t i = 0; i < f.size(); ++i) {
        const double v = xyz[i] / kD50White[i];
        f[i] = v > kLabEpsilon ? std::cbrt(v) : (kLabKappa * v + 16.0) / 116.0;
    }
    return { 116.0 * f[1] - 16.0, 500.0 * (f[0] - f[1]), 200.0 * (f[1] - f[2]) };
}

Vec3 LabToXyzD50(const Vec3& lab) noexcept
{
    const double f1 = (lab[0] + 16.0) / 116.0;
    const auto component = [](double f) {
        const double cube = f * f * f;
        return cube > kLabEpsilon ? cube : (116.0 * f - 16.0) / kLabKappa;
    };
    const double y = lab[0] > kLabKappa * kLabEpsilon ? f1 * f1 * f1 : lab[0] / kLabKappa;
    return { component(f1 + lab[1] / 500.0) * kD50White[0], y * kD50White[1], component(f1 - lab[2] / 200.0) * kD50White[2] };
}

// (L, a, b) と (L, C, H) の行き来。
Vec3 ToPolar(const Vec3& lab) noexcept
{
    return { lab[0], std::hypot(lab[1], lab[2]), NormalizeHue(std::atan2(lab[2], lab[1]) * 180.0 / std::numbers::pi) };
}

Vec3 FromPolar(const Vec3& lch) noexcept
{
    const double h = lch[2] * std::numbers::pi / 180.0;
    return { lch[0], lch[1] * std::cos(h), lch[1] * std::sin(h) };
}

Vec3 XyzToOklab(const Vec3& xyz) noexcept
{
    Vec3 lms = Multiply(kXyzToLms, xyz);
    for (double& v : lms) {
        v = std::cbrt(v);
    }
    return Multiply(kLmsToOklab, lms);
}

Vec3 OklabToXyz(const Vec3& lab) noexcept
{
    Vec3 lms = Multiply(kOklabToLms, lab);
    for (double& v : lms) {
        v = v * v * v;
    }
    return Multiply(kLmsToXyz, lms);
}

// 色空間の値を XYZ (D65) にする。hsl・hwb は渡さない (Convert が sRGB にしてから渡す)。
Vec3 ToXyz(ColorSpace space, const Vec3& c) noexcept
{
    switch (space) {
    case ColorSpace::Lab:
        return Multiply(kD50ToD65, LabToXyzD50(c));
    case ColorSpace::Lch:
        return ToXyz(ColorSpace::Lab, FromPolar(c));
    case ColorSpace::Oklab:
        return OklabToXyz(c);
    case ColorSpace::Oklch:
        return OklabToXyz(FromPolar(c));
    default:
        break;
    }
    const MatrixSpace& m = kMatrixSpaces[std::to_underlying(space)];
    Vec3 linear = c;
    for (double& v : linear) {
        v = m.to_linear(v);
    }
    const Vec3 xyz = Multiply(m.to_xyz, linear);
    return m.d50 ? Multiply(kD50ToD65, xyz) : xyz;
}

// XYZ (D65) を色空間の値にする。hsl・hwb は渡さない (Convert が sRGB から移す)。
Vec3 FromXyz(ColorSpace space, const Vec3& xyz) noexcept
{
    switch (space) {
    case ColorSpace::Lab:
        return XyzD50ToLab(Multiply(kD65ToD50, xyz));
    case ColorSpace::Lch:
        return ToPolar(FromXyz(ColorSpace::Lab, xyz));
    case ColorSpace::Oklab:
        return XyzToOklab(xyz);
    case ColorSpace::Oklch:
        return ToPolar(XyzToOklab(xyz));
    default:
        break;
    }
    const MatrixSpace& m = kMatrixSpaces[std::to_underlying(space)];
    Vec3 out = Multiply(m.from_xyz, m.d50 ? Multiply(kD65ToD50, xyz) : xyz);
    for (double& v : out) {
        v = m.from_linear(v);
    }
    return out;
}

// from の値を to の値にする。hsl・hwb は sRGB の上の空間なので sRGB を通して移す (sRGB・hsl・hwb の間は XYZ を通らず、
// 図の色のほとんどはこの間で、行き来で値がずれない)。
Vec3 Convert(ColorSpace from, ColorSpace to, const Vec3& c) noexcept
{
    if (from == to) {
        return c;
    }
    const auto base = [](ColorSpace s) { return s == ColorSpace::Hsl || s == ColorSpace::Hwb ? ColorSpace::Srgb : s; };
    Vec3 v = from == ColorSpace::Hsl ? HslToSrgb(c) : from == ColorSpace::Hwb ? HwbToSrgb(c)
                                                                              : c;
    if (base(from) != base(to)) {
        v = FromXyz(base(to), ToXyz(base(from), v));
    }
    return to == ColorSpace::Hsl ? SrgbToHsl(v) : to == ColorSpace::Hwb ? SrgbToHwb(v)
                                                                        : v;
}

// 色相が決まらない (無彩色の) 値か。ε は CSS Color 4 の powerless の表のもの。
bool HueIsPowerless(ColorSpace space, const Vec3& c) noexcept
{
    switch (space) {
    case ColorSpace::Hsl:
        return c[1] <= 0.001;
    case ColorSpace::Hwb:
        return c[1] + c[2] >= 99.999;
    case ColorSpace::Lch:
        return c[1] <= 0.0015;
    case ColorSpace::Oklch:
        return c[1] <= 0.000004;
    default:
        return false;
    }
}

// 補間する空間へ移す。CSS Color 4 の補間の手順のとおり、移す前に決まらない色相を欠けたことにし、欠けた成分を対応する成分へ
// 引き継ぎ (対応の無い成分の組は、組が全部欠けていたら相手の組へ)、移して決まらなくなった色相も欠けたことにする。
CssColor ToInterpolationSpace(const CssColor& color, ColorSpace space) noexcept
{
    if (color.space == space) {
        return color;
    }
    const ColorSpaceInfo& from = Info(color.space);
    const ColorSpaceInfo& to = Info(space);
    uint8_t missing = color.missing;
    if (HueIsPowerless(color.space, color.c)) {
        missing |= static_cast<uint8_t>(1 << HueIndex(color.space));
    }
    CssColor out{
        .space = space,
        .c = Convert(color.space, space, color.c),
        .alpha = color.alpha,
        .missing = static_cast<uint8_t>(missing & kMissingAlpha),
    };
    uint8_t rest_from = 0;
    uint8_t rest_to = 0b111;
    for (size_t i = 0; i < from.analogs.size(); ++i) {
        const auto match = std::ranges::find(to.analogs, from.analogs[i]);
        if (from.analogs[i] == Analog::None || match == to.analogs.end()) {
            rest_from |= static_cast<uint8_t>(1 << i);
            continue;
        }
        const auto j = match - to.analogs.begin();
        rest_to &= static_cast<uint8_t>(~(1 << j));
        if (missing & (1 << i)) {
            out.missing |= static_cast<uint8_t>(1 << j);
        }
    }
    if (rest_from && (missing & rest_from) == rest_from) {
        out.missing |= rest_to;
    }
    if (HueIsPowerless(space, out.c)) {
        out.missing |= static_cast<uint8_t>(1 << HueIndex(space));
    }
    for (size_t i = 0; i < out.c.size(); ++i) {
        if (out.missing & (1 << i)) {
            out.c[i] = 0.0;
        }
    }
    return out;
}

enum class HueMethod : uint8_t {
    Shorter,
    Longer,
    Increasing,
    Decreasing,
};

// 色相の差が回り方に合うように、どちらかに 1 周足す。
void FixHues(double& h1, double& h2, HueMethod method) noexcept
{
    h1 = NormalizeHue(h1);
    h2 = NormalizeHue(h2);
    const double d = h2 - h1;
    switch (method) {
    case HueMethod::Shorter:
        if (d > 180.0) {
            h1 += 360.0;
        }
        else if (d < -180.0) {
            h2 += 360.0;
        }
        break;
    case HueMethod::Longer:
        if (d > 0.0 && d < 180.0) {
            h1 += 360.0;
        }
        else if (d > -180.0 && d <= 0.0) {
            h2 += 360.0;
        }
        break;
    case HueMethod::Increasing:
        if (d < 0.0) {
            h2 += 360.0;
        }
        break;
    case HueMethod::Decreasing:
        if (d > 0.0) {
            h1 += 360.0;
        }
        break;
    }
}

// 同じ空間の a と b を t (b の割合) で混ぜる。欠けた成分は相手の値を使い、両方欠けたら欠けたまま。乗算済みで混ぜる
// (色相は掛けない)。
CssColor Interpolate(const CssColor& a, const CssColor& b, double t, HueMethod method) noexcept
{
    std::array x{ a.c[0], a.c[1], a.c[2], a.alpha };
    std::array y{ b.c[0], b.c[1], b.c[2], b.alpha };
    CssColor out{ .space = a.space };
    for (size_t i = 0; i < x.size(); ++i) {
        const auto bit = static_cast<uint8_t>(1 << i);
        if (a.missing & b.missing & bit) {
            out.missing |= bit;
        }
        else if (a.missing & bit) {
            x[i] = y[i];
        }
        else if (b.missing & bit) {
            y[i] = x[i];
        }
    }
    const int hue = HueIndex(a.space);
    if (hue >= 0 && !(out.missing & (1 << hue))) {
        FixHues(x[hue], y[hue], method);
    }
    const bool premultiply = !(out.missing & kMissingAlpha);
    out.alpha = std::lerp(x[3], y[3], t);
    for (int i = 0; i < 3; ++i) {
        if (i == hue || !premultiply) {
            out.c[i] = std::lerp(x[i], y[i], t);
            continue;
        }
        const double v = std::lerp(x[i] * x[3], y[i] * y[3], t);
        out.c[i] = out.alpha != 0.0 ? v / out.alpha : v;
    }
    if (hue >= 0) {
        out.c[hue] = NormalizeHue(out.c[hue]);
    }
    return out;
}

// 関数の成分 1 つの読み方。
struct ComponentRule {
    double percent = 1.0; // 100% にあたる値。0 なら色相 (数か角度)
    double min = -std::numeric_limits<double>::infinity();
    double max = std::numeric_limits<double>::infinity();
};

struct ColorFunction {
    std::string_view name;
    ColorSpace space;
    std::array<ComponentRule, 3> rules;
    bool legacy = false; // カンマで区切る古い書き方も読む
};

// 百分率の基準と、読んだときに収める範囲は CSS Color 4 のもの。rgb() の成分は 0〜255 で、整数に丸めて持つ。
constexpr ComponentRule kRgbRule{ 255.0, 0.0, 255.0 };
constexpr ComponentRule kHueRule{ 0.0 };
constexpr ComponentRule kPercentRule{ 100.0, 0.0, 100.0 }; // hsl の S・L と lab・lch の L
constexpr ComponentRule kUnitRule{ 1.0, 0.0, 1.0 };        // oklab・oklch の L と不透明度
constexpr ColorFunction kColorFunctions[]{
    { "rgb", ColorSpace::Srgb, { kRgbRule, kRgbRule, kRgbRule }, true },
    { "rgba", ColorSpace::Srgb, { kRgbRule, kRgbRule, kRgbRule }, true },
    { "hsl", ColorSpace::Hsl, { kHueRule, kPercentRule, kPercentRule }, true },
    { "hsla", ColorSpace::Hsl, { kHueRule, kPercentRule, kPercentRule }, true },
    { "hwb", ColorSpace::Hwb, { kHueRule, { 100.0 }, { 100.0 } } },
    { "lab", ColorSpace::Lab, { kPercentRule, { 125.0 }, { 125.0 } } },
    { "lch", ColorSpace::Lch, { kPercentRule, { 150.0, 0.0 }, kHueRule } },
    { "oklab", ColorSpace::Oklab, { kUnitRule, { 0.4 }, { 0.4 } } },
    { "oklch", ColorSpace::Oklch, { kUnitRule, { 0.4, 0.0 }, kHueRule } },
};

// 成分 1 つ (数・百分率・角度・none)。none は 0 にして missing に bit を立てる。
bool ParseComponent(std::string_view t, const ComponentRule& rule, uint8_t bit, double& v, uint8_t& missing) noexcept
{
    if (ascii_util::iequal(t, "none")) {
        v = 0.0;
        missing |= bit;
        return true;
    }
    if (rule.percent == 0.0) {
        if (!TakeNumber(t, v)) {
            return false;
        }
        // 角度の単位 (CSS Values 4)。単位なしは度。
        constexpr std::pair<std::string_view, double> kAngleUnits[]{
            { "",     1.0                      },
            { "deg",  1.0                      },
            { "grad", 0.9                      },
            { "rad",  180.0 / std::numbers::pi },
            { "turn", 360.0                    },
        };
        const auto unit = std::ranges::find_if(kAngleUnits, [t](const auto& u) { return IEquals(t, u.first); });
        if (unit == std::end(kAngleUnits)) {
            return false;
        }
        v *= unit->second;
    }
    else if (!ParseNumberOrPercent(t, rule.percent, v)) {
        return false;
    }
    v = std::clamp(v, rule.min, rule.max);
    return std::isfinite(v);
}

// 成分 3 つと、/ (古い書き方ではカンマ) の後ろの不透明度。out は空間だけを決めておく。
bool ParseComponents(std::span<const std::string_view> t, const std::array<ComponentRule, 3>& rules, CssColor& out) noexcept
{
    if (!(t.size() == 3 || (t.size() == 4 && t[3] != "/") || (t.size() == 5 && t[3] == "/"))) {
        return false;
    }
    for (size_t i = 0; i < rules.size(); ++i) {
        if (!ParseComponent(t[i], rules[i], static_cast<uint8_t>(1 << i), out.c[i], out.missing)) {
            return false;
        }
    }
    return t.size() == 3 || ParseComponent(t.back(), kUnitRule, kMissingAlpha, out.alpha, out.missing);
}

// rgb()・hsl()・hwb()・lab()・lch()・oklab()・oklch()・color()。
bool ParseColorFunction(std::string_view name, std::string_view args, CssColor& out)
{
    if (ascii_util::iequal(name, "color")) {
        // color(<空間> c1 c2 c3 [/ a])。百分率は 100% が 1。カンマでは区切れない。
        const auto tokens = FunctionTokens(args);
        const auto space = tokens.empty() ? std::nullopt : FindColorSpace(tokens[0], ColorSpace::XyzD65);
        if (!space || args.contains(',')) {
            return false;
        }
        out = { .space = *space };
        return ParseComponents(std::span{ tokens }.subspan(1), {}, out);
    }
    // カンマで区切れるのは rgb()・hsl() だけ (後から入った関数では誤り)。
    const auto f = std::ranges::find_if(kColorFunctions, [name](const ColorFunction& f) { return IEquals(name, f.name); });
    if (f == std::end(kColorFunctions) || (!f->legacy && args.contains(','))) {
        return false;
    }
    const auto tokens = FunctionTokens(args);
    out = { .space = f->space };
    if (!ParseComponents(tokens, f->rules, out)) {
        return false;
    }
    // rgb()
    if (f->space == ColorSpace::Srgb) {
        for (double& v : out.c) {
            v = std::round(v) / 255.0;
        }
    }
    return true;
}

// color-mix() と light-dark() の入れ子をたどる深さの上限 (シーケンス図の rect などは書いた色をそのまま SVG に書く)
constexpr int kMaxColorNesting = 16;

bool ParseCssColor(std::string_view v, const Rgba& current, bool dark, CssColor& out, int depth);

// in <空間> [<回り方> hue]
bool ParseInterpolationMethod(std::string_view s, ColorSpace& space, HueMethod& method)
{
    const auto t = FunctionTokens(s);
    const auto found = t.size() >= 2 && ascii_util::iequal(t[0], "in") ? FindColorSpace(t[1], ColorSpace::Oklch) : std::nullopt;
    if (!found) {
        return false;
    }
    space = *found;
    if (t.size() == 2) {
        return true;
    }
    constexpr std::string_view kMethods[]{ "shorter", "longer", "increasing", "decreasing" };
    const auto it = std::ranges::find_if(kMethods, [&](std::string_view m) { return IEquals(t[2], m); });
    if (t.size() != 4 || HueIndex(space) < 0 || it == std::end(kMethods) || !ascii_util::iequal(t[3], "hue")) {
        return false;
    }
    method = static_cast<HueMethod>(it - std::begin(kMethods));
    return true;
}

// color-mix([<補間の空間>,] A [p%], B [q%])。空間を省くと oklab (CSS Color 5)。
bool ParseColorMix(std::string_view args, const Rgba& current, bool dark, CssColor& out, int depth)
{
    std::string_view parts[3];
    size_t n = 0;
    ForEachTopLevel(args, ',', [&](std::string_view part) {
        if (n < std::size(parts)) {
            parts[n] = part;
        }
        return ++n <= std::size(parts);
    });
    ColorSpace space = ColorSpace::Oklab;
    HueMethod method = HueMethod::Shorter;
    if (n < 2 || n > std::size(parts) || (n == 3 && !ParseInterpolationMethod(parts[0], space, method))) {
        return false;
    }
    const auto percentage = [](std::string_view t) -> std::optional<float> {
        float v = 0.0f;
        return t.ends_with('%') && ParseNumberOrPercent(t, 100.0f, v) ? std::optional{ v } : std::nullopt;
    };
    CssColor c[2];
    std::optional<float> p[2];
    for (size_t i = 0; i < 2; ++i) {
        std::string_view part = Trim(parts[n - 2 + i]);
        // 百分率は色の前でも後ろでもよい。
        if (const size_t last_space = part.find_last_of(kSpaces); last_space != std::string_view::npos) {
            const size_t first_space = part.find_first_of(kSpaces);
            if (const auto after = percentage(part.substr(last_space + 1))) {
                p[i] = after;
                part = Trim(part.substr(0, last_space));
            }
            else if (const auto before = percentage(part.substr(0, first_space))) {
                p[i] = before;
                part = Trim(part.substr(first_space + 1));
            }
        }
        if ((p[i] && (*p[i] < 0.0f || *p[i] > 100.0f)) || !ParseCssColor(part, current, dark, c[i], depth + 1)) {
            return false;
        }
        c[i] = ToInterpolationSpace(c[i], space);
    }
    // 書かなかった割合は残りを回し、どちらも無ければ半々。
    const float p0 = p[0].value_or(p[1] ? 100.0f - *p[1] : 50.0f);
    const float p1 = p[1].value_or(100.0f - p0);
    const float sum = p0 + p1;
    if (!(sum > 0.0f)) {
        return false;
    }
    out = Interpolate(c[0], c[1], p1 / sum, method);
    // 足して 100% に満たない分は透かす。
    out.alpha *= std::min(sum, 100.0f) / 100.0f;
    return true;
}

bool ParseCssColor(std::string_view v, const Rgba& current, bool dark, CssColor& out, int depth)
{
    if (depth > kMaxColorNesting) {
        return false;
    }
    v = Trim(v);
    if (v.empty()) {
        return false;
    }
    if (v[0] == '#') {
        Rgba rgba;
        if (!ParseHexColor(v.substr(1), rgba)) {
            return false;
        }
        out = FromRgba(rgba);
        return true;
    }
    if (ascii_util::iequal(v, "currentcolor")) {
        out = FromRgba(current);
        return true;
    }
    if (ascii_util::iequal(v, "transparent")) {
        out = { .alpha = 0.0 };
        return true;
    }
    const auto paren = v.find('(');
    if (paren == std::string_view::npos) {
        char buffer[32];
        if (v.size() > std::size(buffer)) {
            return false;
        }
        std::ranges::transform(v, buffer, ascii_util::ToLowerAscii);
        const std::string_view lower{ buffer, v.size() };
        const auto it = std::ranges::lower_bound(kNamedColors, lower, {}, &NamedColor::name);
        if (it == std::end(kNamedColors) || it->name != lower) {
            return false;
        }
        out = FromRgba(FromRgb(it->rgb));
        return true;
    }
    if (v.back() != ')') {
        return false;
    }
    const auto name = Trim(v.substr(0, paren));
    const auto args = v.substr(paren + 1, v.size() - paren - 2);
    if (ascii_util::iequal(name, "color-mix")) {
        return ParseColorMix(args, current, dark, out, depth);
    }
    if (ascii_util::iequal(name, "light-dark")) {
        // light-dark(<明るいときの色>, <暗いときの色>) (CSS Color 5)。図のテーマで選ぶ。
        const size_t comma = FindTopLevel(args, ',');
        CssColor colors[2];
        if (comma == std::string_view::npos || !ParseCssColor(args.substr(0, comma), current, dark, colors[0], depth + 1) ||
            !ParseCssColor(args.substr(comma + 1), current, dark, colors[1], depth + 1)) {
            return false;
        }
        out = colors[dark ? 1 : 0];
        return true;
    }
    return ParseColorFunction(name, args, out);
}

// CSS の色を sRGB にする。current は currentcolor の色、dark は light-dark() で暗いときの色を選ぶか。
bool ParseColor(std::string_view v, const Rgba& current, bool dark, Rgba& out)
{
    CssColor color;
    if (!ParseCssColor(v, current, dark, color, 0)) {
        return false;
    }
    // sRGB の外は成分ごとに切る。仕様は色域の写像を定めているが、ブラウザはどれも成分ごとに切っている。NaN は 0 にする。
    const Vec3 rgb = Convert(color.space, ColorSpace::Srgb, color.c);
    const auto clip = [](double x) { return static_cast<float>(x > 0.0 ? std::min(x, 1.0) : 0.0); };
    out = { clip(rgb[0]), clip(rgb[1]), clip(rgb[2]), clip(color.alpha) };
    return true;
}

uint32_t ColorByte(float v) noexcept
{
    return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

uint32_t ToRgb(const Rgba& c) noexcept
{
    return (ColorByte(c.r) << 16) | (ColorByte(c.g) << 8) | ColorByte(c.b);
}

// 描ける置き方か。色と不透明度は作るときに範囲へ丸めてあるので見ない。
bool IsDrawable(const mermaid_util::DrawingPlacement& p) noexcept
{
    return std::ranges::all_of(p.transform, [](float v) static { return std::isfinite(v); }) && std::isfinite(p.x) && std::isfinite(p.y) &&
           p.font_size > 0.0f && p.font_size <= mermaid_util::kMaxFontSize;
}

// 描ける図の大きさか。
bool IsDrawableSize(float width, float height) noexcept
{
    return width > 0.0f && height > 0.0f && std::isfinite(width) && std::isfinite(height);
}

// CSS の font-weight の数の値域。この外の指定は読まない。
constexpr uint16_t kMinFontWeight = 1;
constexpr uint16_t kMaxFontWeight = 1000;

// 書き出す値 (小数 3 桁)。
double RoundNum(double v) noexcept
{
    const double r = std::round(v * 1000.0) / 1000.0;
    return r == 0.0 ? 0.0 : r;
}

// 小数 3 桁に丸めて短く書く。
void AppendNum(std::string& out, double v)
{
    std::format_to(std::back_inserter(out), "{}", RoundNum(v));
}

template <class F>
void AppendAttrWith(std::string& out, std::string_view name, F&& write_value)
{
    out += ' ';
    out += name;
    out += "=\"";
    write_value();
    out += '"';
}

void AppendAttr(std::string& out, std::string_view name, double v)
{
    AppendAttrWith(out, name, [&] { AppendNum(out, v); });
}

void AppendAttr(std::string& out, std::string_view name, std::string_view v)
{
    AppendAttrWith(out, name, [&] { ascii_util::AppendHtmlEscaped(out, v); });
}

void AppendAttr(std::string& out, std::string_view name, const Rgba& c)
{
    AppendAttrWith(out, name, [&] { ascii_util::AppendHexColor(out, ToRgb(c)); });
}

// 書き出す SVG は根の <svg> の直下に要素を平らに並べ、継承する値が無いので、SVG の初期値と同じ値は書かない。
void AppendAttrUnlessInitial(std::string& out, std::string_view name, double v, double initial)
{
    if (RoundNum(v) != initial) {
        AppendAttr(out, name, v);
    }
}

// transform 属性。平行移動だけなら translate、単位行列なら書かない (初期値)。
template <class T>
void AppendTransform(std::string& out, const std::array<T, 6>& m)
{
    const auto r = [&m](size_t i) { return RoundNum(m[i]); };
    if (r(0) == 1.0 && r(1) == 0.0 && r(2) == 0.0 && r(3) == 1.0) {
        if (r(4) != 0.0 || r(5) != 0.0) {
            std::format_to(std::back_inserter(out), " transform=\"translate({} {})\"", r(4), r(5));
        }
        return;
    }
    std::format_to(std::back_inserter(out), " transform=\"matrix({} {} {} {} {} {})\"", r(0), r(1), r(2), r(3), r(4), r(5));
}

void AppendSvgHead(std::string& out, const mermaid_util::DiagramDrawing& drawing)
{
    out += "<svg xmlns=\"http://www.w3.org/2000/svg\"";
    AppendAttr(out, "width", drawing.width);
    AppendAttr(out, "height", drawing.height);
    std::format_to(std::back_inserter(out), " viewBox=\"0 0 {} {}\">", RoundNum(drawing.width), RoundNum(drawing.height));
    if (!drawing.defs.empty()) {
        out += "<defs>";
        out += drawing.defs;
        out += "</defs>";
    }
}

// ---- スタイル ----

struct Paint {
    enum class Kind : uint8_t {
        None,
        Color,
        CurrentColor,
        Url
    };
    Kind kind = Kind::None;
    Rgba color{};
    std::string_view url;      // Url のときの id
    bool has_fallback = false; // Url の後ろの色。無ければ none
};

bool ParsePaint(std::string_view v, const Rgba& current, bool dark, Paint& out)
{
    v = Trim(v);
    if (ascii_util::iequal(v, "none")) {
        out = {};
        return true;
    }
    if (ascii_util::iequal(v, "currentcolor")) {
        out = { .kind = Paint::Kind::CurrentColor };
        return true;
    }
    if (ascii_util::istarts_with(v, "url(")) {
        const auto close = v.find(')');
        if (close == std::string_view::npos) {
            return false;
        }
        const auto ref = Unquote(Trim(v.substr(4, close - 4)));
        if (ref.empty() || ref[0] != '#') {
            return false;
        }
        Paint paint{ .kind = Paint::Kind::Url, .url = ref.substr(1) };
        const auto fallback = Trim(v.substr(close + 1));
        if (!fallback.empty() && !ascii_util::iequal(fallback, "none")) {
            if (!ParseColor(fallback, current, dark, paint.color)) {
                return false;
            }
            paint.has_fallback = true;
        }
        out = paint;
        return true;
    }
    Rgba c;
    if (!ParseColor(v, current, dark, c)) {
        return false;
    }
    out = { .kind = Paint::Kind::Color, .color = c };
    return true;
}

bool ParseOpacityValue(std::string_view v, float& out) noexcept
{
    if (!ParseNumberOrPercent(Trim(v), 1.0f, out)) {
        return false;
    }
    out = std::clamp(out, 0.0f, 1.0f);
    return true;
}

// 並びは当てる順。color は currentColor を使う塗りより、font-size は em を使う長さより先に当てる。
enum class Prop : uint8_t {
    Color,
    FontSize,
    Fill,
    Stroke,
    FillOpacity,
    StrokeOpacity,
    StrokeWidth,
    StrokeDasharray,
    StrokeDashoffset,
    StrokeLinecap,
    StrokeLinejoin,
    StrokeMiterlimit,
    FillRule,
    Opacity,
    FontFamily,
    FontWeight,
    FontStyle,
    TextAnchor,
    TextDecoration,
    DominantBaseline,
    Rx,
    Ry,
    StopColor,
    StopOpacity,
    Count,
};
constexpr size_t kPropCount = static_cast<size_t>(Prop::Count);

constexpr std::pair<std::string_view, Prop> kPropNames[]{
    { "color",             Prop::Color            },
    { "font-size",         Prop::FontSize         },
    { "fill",              Prop::Fill             },
    { "stroke",            Prop::Stroke           },
    { "fill-opacity",      Prop::FillOpacity      },
    { "stroke-opacity",    Prop::StrokeOpacity    },
    { "stroke-width",      Prop::StrokeWidth      },
    { "stroke-dasharray",  Prop::StrokeDasharray  },
    { "stroke-dashoffset", Prop::StrokeDashoffset },
    { "stroke-linecap",    Prop::StrokeLinecap    },
    { "stroke-linejoin",   Prop::StrokeLinejoin   },
    { "stroke-miterlimit", Prop::StrokeMiterlimit },
    { "fill-rule",         Prop::FillRule         },
    { "opacity",           Prop::Opacity          },
    { "font-family",       Prop::FontFamily       },
    { "font-weight",       Prop::FontWeight       },
    { "font-style",        Prop::FontStyle        },
    { "text-anchor",       Prop::TextAnchor       },
    { "text-decoration",   Prop::TextDecoration   },
    { "dominant-baseline", Prop::DominantBaseline },
    { "rx",                Prop::Rx               },
    { "ry",                Prop::Ry               },
    { "stop-color",        Prop::StopColor        },
    { "stop-opacity",      Prop::StopOpacity      },
};

std::optional<Prop> PropOf(std::string_view name) noexcept
{
    for (const auto& [n, p] : kPropNames) {
        if (IEquals(n, name)) {
            return p;
        }
    }
    return std::nullopt;
}

// dominant-baseline。y に合わせる基準線。
enum class Baseline : uint8_t {
    Alphabetic, // auto も
    Middle,
    Central,
    Hanging,
    TextBeforeEdge,
};

struct Style {
    // 継承する
    Paint fill{ .kind = Paint::Kind::Color };
    Paint stroke{};
    Rgba color{};
    float fill_opacity = 1.0f;
    float stroke_opacity = 1.0f;
    float stroke_width = 1.0f;
    float dash_offset = 0.0f;
    float miter_limit = 4.0f;
    std::string_view dash_array; // 空は none。数を空白で区切って正規化したもの
    std::string_view line_cap = "butt";
    std::string_view line_join = "miter";
    bool even_odd = false;
    bool preserve_space = false;
    std::wstring_view font_family = L"sans-serif";
    float font_size = 16.0f;
    uint16_t weight = 400;
    bool italic = false;
    uint8_t anchor = 0; // 0 start、1 middle、2 end
    Baseline baseline = Baseline::Alphabetic;
    // 継承しない。Compute が要素ごとに初期値へ戻す。
    struct Own {
        float opacity = 1.0f;
        uint8_t decoration = 0;  // mermaid_util::kTextUnderline・kTextLineThrough
        std::optional<float> rx; // nullopt は auto
        std::optional<float> ry;
        Rgba stop_color{};
        float stop_opacity = 1.0f;
    } own;

    DiagramFont Font() const noexcept
    {
        return { .family = font_family, .size = font_size, .weight = weight, .italic = italic };
    }
};

// 単色の塗り。グラデーションと none は nullopt。
std::optional<Rgba> SolidColor(const Paint& paint, const Style& s) noexcept
{
    switch (paint.kind) {
    case Paint::Kind::Color:
        return paint.color;
    case Paint::Kind::CurrentColor:
        return s.color;
    default:
        return std::nullopt;
    }
}

uint16_t RelativeWeight(std::string_view v, uint16_t parent) noexcept
{
    if (ascii_util::iequal(v, "bolder")) {
        return parent < 350 ? 400 : parent < 550 ? 700
                                                 : 900;
    }
    if (ascii_util::iequal(v, "lighter")) {
        return parent < 550 ? 100 : parent < 750 ? 400
                                                 : 700;
    }
    return 0;
}

// font-size。smaller・larger は Chromium と同じく 1.2 倍 (mermaid の measurer の下付き・上付きも 1.2 で割る)。
std::optional<float> ParseFontSize(std::string_view v, float parent)
{
    constexpr std::pair<std::string_view, float> kKeywords[]{
        { "xx-small", 9.0f  },
        { "x-small",  10.0f },
        { "small",    13.0f },
        { "medium",   16.0f },
        { "large",    18.0f },
        { "x-large",  24.0f },
        { "xx-large", 32.0f },
    };
    v = Trim(v);
    if (ascii_util::iequal(v, "smaller")) {
        return parent / 1.2f;
    }
    if (ascii_util::iequal(v, "larger")) {
        return parent * 1.2f;
    }
    for (const auto& [name, size] : kKeywords) {
        if (IEquals(v, name)) {
            return size;
        }
    }
    const auto size = ParseLengthOrPercent(v, parent, parent);
    return size && *size >= 0.0f ? size : std::nullopt;
}

// 属性の長さ。無いか読めなければ nullopt (ブラウザは読めない値を初期値の 0 にする)。
std::optional<float> AttrLength(const XmlNode& el, std::string_view name, float font_size)
{
    const auto attr = el.Attr(name);
    return attr ? ParseLength(*attr, font_size) : std::nullopt;
}

// viewBox と preserveAspectRatio による、(x, y, width, height) の枠への変換。根と入れ子の svg に使う。
bool ViewportTransform(const XmlNode& el, double x, double y, double width, double height, Mat& out)
{
    out = { .e = x, .f = y };
    const auto view_box = el.Attr("viewBox");
    if (!view_box) {
        return true;
    }
    std::array<double, 4> vb{};
    if (ParseNumbers(*view_box, vb) != vb.size() || !(vb[2] > 0.0 && vb[3] > 0.0)) {
        return false;
    }
    double sx = width / vb[2];
    double sy = height / vb[3];
    std::string_view align = "xMidYMid";
    bool slice = false;
    if (const auto par = el.Attr("preserveAspectRatio")) {
        const auto v = Trim(*par);
        const auto space = v.find(' ');
        align = v.substr(0, space);
        slice = space != std::string_view::npos && Trim(v.substr(space)) == "slice";
    }
    double tx = 0.0;
    double ty = 0.0;
    if (align != "none") {
        sx = sy = slice ? std::max(sx, sy) : std::min(sx, sy);
        const double fx = align.contains("xMid") ? 0.5 : align.contains("xMax") ? 1.0
                                                                                : 0.0;
        const double fy = align.contains("YMid") ? 0.5 : align.contains("YMax") ? 1.0
                                                                                : 0.0;
        tx = (width - vb[2] * sx) * fx;
        ty = (height - vb[3] * sy) * fy;
    }
    out = { sx, 0.0, 0.0, sy, x + tx - vb[0] * sx, y + ty - vb[1] * sy };
    return true;
}

class SvgResolver {
public:
    SvgResolver(const XmlDoc& doc, DiagramTextMeasurer& measurer, std::span<const DiagramMathLabel> maths, bool dark)
        : nodes_(doc.nodes), measurer_(measurer), maths_(maths), dark_(dark)
    {
    }

    std::optional<mermaid_util::DiagramDrawing> Run();

private:
    // 要素に書いた位置。x・y は塊の始まりの位置で、dx・dy は置く前に今の位置をずらす (後ろの文字にも効く)。
    struct Position {
        std::optional<float> x;
        std::optional<float> y;
        float dx = 0.0f;
        float dy = 0.0f;
    };
    struct Piece {
        std::string_view raw;
        Style style;
        float opacity = 1.0f;
        uint8_t decoration = 0; // 祖先の text-decoration の線も重ねる (CSS の装飾の伝播)
        Position at;
        std::wstring text; // 空白を畳んだ後
        float width = 0.0f;
        float left = 0.0f;
        float top = 0.0f; // 塊の y (ずらす前のベースライン)
    };

    Style Compute(const Style& parent, const XmlNode& el);
    // CSS として読めた (正しい値だった) か。読めない値では s を書き換えない。
    bool Apply(Style& s, const Style& parent, Prop prop, std::string_view value);
    bool Walk(uint32_t index, const Style& parent, const Mat& ctm, float opacity);
    bool Shape(const XmlNode& el, const Style& s, const Mat& ctm, float opacity);
    bool Text(uint32_t index, const Style& s, const Mat& ctm, float opacity);
    bool MathLabel(const XmlNode& el, const Style& s, const Mat& ctm, float opacity);
    // pending は位置を書いた要素の後で、まだ文字に付けていない位置。
    bool CollectText(uint32_t index, const Style& s, float opacity, uint8_t decoration, std::vector<Piece>& pieces, Position& pending);
    void AppendPaint(std::string& out, std::string_view name, const Paint& paint, const Style& s, float paint_opacity);
    std::string_view GradientRef(std::string_view id, float alpha);
    float BaselineOffset(const Style& s);

    // 図形を書く層。図形は今の層の文字に重なるときだけ次の層へ送り、文書の順の重なりを保つ。
    // 範囲 (bounds()) は今の層に文字があるときだけ求める (path の範囲は d を読み直すので)。
    template <class F>
    std::string& ShapesFor(F&& bounds)
    {
        if (!text_bounds_.empty()) {
            const Bounds b = bounds();
            if (std::ranges::any_of(text_bounds_, [&](const Bounds& t) { return b.Overlaps(t); })) {
                layers_.emplace_back();
                text_bounds_.clear();
            }
        }
        return layers_.back().shapes;
    }

    const std::vector<XmlNode>& nodes_;
    DiagramTextMeasurer& measurer_;
    std::span<const DiagramMathLabel> maths_;
    const bool dark_; // 図のテーマ。light-dark() で暗いときの色を選ぶ
    std::deque<std::string> strings_;
    std::deque<std::wstring> wide_strings_;
    std::vector<std::pair<Prop, std::string_view>> declared_;                   // Compute の宣言の並び。要素ごとに確保しないよう使い回す
    std::unordered_map<std::string_view, uint32_t, StringTransparentHash> ids_; // GradientRef が初めて引くときに作る
    bool ids_ready_ = false;
    std::vector<std::pair<std::string, std::string>> gradients_; // (id|alpha, 名前。空は塗れない参照)
    std::string defs_;
    std::vector<mermaid_util::DrawingLayer> layers_{ 1 };
    // DiagramDrawing::chars と、その中に置いた書体 (図に 2〜3 通りなので探す)。
    std::wstring chars_;
    std::vector<mermaid_util::DrawingChars> families_;
    mermaid_util::DrawingChars FamilyChars(std::wstring_view family)
    {
        for (const auto range : families_) {
            if (range.In(chars_) == family) {
                return range;
            }
        }
        return families_.emplace_back(mermaid_util::AppendChars(chars_, family));
    }
    std::vector<Bounds> text_bounds_; // 今の層の文字と数式
    Style root_style_;
};

bool SvgResolver::Apply(Style& s, const Style& parent, Prop prop, std::string_view value)
{
    value = Trim(value);
    // 末尾の !important だけを切る。値の中の ! (書体名など) では切らない。
    if (const size_t bang = value.rfind('!'); bang != std::string_view::npos && ascii_util::iequal(Trim(value.substr(bang + 1)), "important")) {
        value = Trim(value.substr(0, bang));
    }
    if (value.empty()) {
        return false;
    }
    if (ascii_util::iequal(value, "inherit")) {
        // 継承するものは既に親の値。継承しないものは親から写す。
        switch (prop) {
        case Prop::Opacity:
            s.own.opacity = parent.own.opacity;
            break;
        case Prop::Rx:
            s.own.rx = parent.own.rx;
            break;
        case Prop::Ry:
            s.own.ry = parent.own.ry;
            break;
        case Prop::StopColor:
            s.own.stop_color = parent.own.stop_color;
            break;
        case Prop::StopOpacity:
            s.own.stop_opacity = parent.own.stop_opacity;
            break;
        default:
            break;
        }
        return true;
    }
    // keywords のうち value と一致したもの (大文字小文字は無視) を set に渡す。無ければ読めない値。
    const auto keyword = [value](std::initializer_list<std::string_view> keywords, auto&& set) {
        const auto it = std::ranges::find_if(keywords, [value](std::string_view k) { return IEquals(value, k); });
        if (it == keywords.end()) {
            return false;
        }
        set(*it);
        return true;
    };
    // 長さが min 以上なら out に入れる。
    const auto length = [&](auto& out, float min = -std::numeric_limits<float>::infinity()) {
        const auto f = ParseLength(value, s.font_size);
        if (!f || *f < min) {
            return false;
        }
        out = *f;
        return true;
    };
    switch (prop) {
    case Prop::Color:
        return ParseColor(value, parent.color, dark_, s.color);
    case Prop::FontSize:
        // 計算値で丸めるので、文字の幅も描く大きさで測り、子の em も丸めた値から求める。
        if (const auto f = ParseFontSize(value, parent.font_size)) {
            s.font_size = std::min(*f, mermaid_util::kMaxFontSize);
            return true;
        }
        return false;
    case Prop::Fill:
    case Prop::Stroke: {
        Paint& paint = prop == Prop::Fill ? s.fill : s.stroke;
        if (!ParsePaint(value, s.color, dark_, paint)) {
            return false;
        }
        return true;
    }
    case Prop::FillOpacity:
        return ParseOpacityValue(value, s.fill_opacity);
    case Prop::StrokeOpacity:
        return ParseOpacityValue(value, s.stroke_opacity);
    case Prop::Opacity:
        return ParseOpacityValue(value, s.own.opacity);
    case Prop::StopOpacity:
        return ParseOpacityValue(value, s.own.stop_opacity);
    case Prop::StopColor:
        return ParseColor(value, s.color, dark_, s.own.stop_color);
    case Prop::StrokeWidth:
        return length(s.stroke_width, 0.0f);
    case Prop::StrokeDashoffset:
        return length(s.dash_offset);
    case Prop::StrokeMiterlimit:
        return length(s.miter_limit, 1.0f);
    case Prop::StrokeDasharray: {
        if (ascii_util::iequal(value, "none")) {
            s.dash_array = {};
            return true;
        }
        std::string normalized;
        bool any = false;
        for (const auto part : FunctionTokens(value)) {
            const auto f = ParseLength(part, s.font_size);
            if (!f || *f < 0.0f) {
                return false;
            }
            any = any || *f > 0.0f;
            if (!normalized.empty()) {
                normalized += ' ';
            }
            AppendNum(normalized, *f);
        }
        if (normalized.empty()) {
            return false;
        }
        s.dash_array = any ? std::string_view{ strings_.emplace_back(std::move(normalized)) } : std::string_view{};
        return true;
    }
    case Prop::StrokeLinecap:
        return keyword({ "butt", "round", "square" }, [&](std::string_view k) { s.line_cap = k; });
    case Prop::StrokeLinejoin:
        return keyword({ "miter", "round", "bevel" }, [&](std::string_view k) { s.line_join = k; });
    case Prop::FillRule:
        return keyword({ "nonzero", "evenodd" }, [&](std::string_view k) { s.even_odd = k == "evenodd"; });
    case Prop::FontFamily:
        s.font_family = wide_strings_.emplace_back(string_convert::Utf8ToWide(value));
        return true;
    case Prop::FontWeight: {
        std::string_view rest = value;
        double w = 0.0;
        if (ascii_util::iequal(value, "normal")) {
            s.weight = 400;
        }
        else if (ascii_util::iequal(value, "bold")) {
            s.weight = 700;
        }
        else if (const uint16_t relative = RelativeWeight(value, parent.weight)) {
            s.weight = relative;
        }
        else if (TakeNumber(rest, w) && rest.empty() && w >= kMinFontWeight && w <= kMaxFontWeight) {
            s.weight = static_cast<uint16_t>(w);
        }
        else {
            return false;
        }
        return true;
    }
    case Prop::FontStyle:
        if (ascii_util::istarts_with(value, "oblique")) {
            s.italic = true;
            return true;
        }
        return keyword({ "normal", "italic" }, [&](std::string_view k) { s.italic = k != "normal"; });
    case Prop::TextAnchor:
        return keyword({ "start", "middle", "end" }, [&](std::string_view k) { s.anchor = k == "middle" ? 1 : k == "end" ? 2
                                                                                                                         : 0; });
    case Prop::TextDecoration:
        // 線の種類のほかに色・太さ・線の形も書けるので、読み分けはせず線の種類だけを拾う。
        s.own.decoration = (value.contains("underline") ? mermaid_util::kTextUnderline : 0) |
                           (value.contains("line-through") ? mermaid_util::kTextLineThrough : 0);
        return true;
    case Prop::DominantBaseline:
        return keyword({ "auto", "alphabetic", "middle", "central", "hanging", "text-before-edge" }, [&](std::string_view k) {
            s.baseline = k == "middle" ? Baseline::Middle : k == "central"        ? Baseline::Central
                                                        : k == "hanging"          ? Baseline::Hanging
                                                        : k == "text-before-edge" ? Baseline::TextBeforeEdge
                                                                                  : Baseline::Alphabetic;
        });
    case Prop::Rx:
    case Prop::Ry: {
        auto& r = prop == Prop::Rx ? s.own.rx : s.own.ry;
        if (ascii_util::iequal(value, "auto")) {
            r = std::nullopt;
            return true;
        }
        return length(r, 0.0f);
    }
    case Prop::Count:
        break;
    }
    return false;
}

Style SvgResolver::Compute(const Style& parent, const XmlNode& el)
{
    Style s = parent;
    s.own = {};

    // 表示の属性 < style 属性。style の中では後の宣言が勝つ。読めない宣言は CSS と同じく捨て、同じ性質の前の宣言 (無ければ
    // 表示の属性、それも無ければ継承した値か初期値) を使う。
    declared_.clear();
    std::array<bool, kPropCount> has{};
    const auto set = [&](Prop p, std::string_view v) {
        declared_.emplace_back(p, v);
        has[static_cast<size_t>(p)] = true;
    };
    std::optional<std::string_view> style;
    for (const auto& attr : el.attrs) {
        if (attr.name == "xml:space") {
            s.preserve_space = attr.value == "preserve";
        }
        else if (attr.name == "style") {
            style = style ? style : attr.value;
        }
        else if (const auto p = PropOf(attr.name)) {
            set(*p, attr.value);
        }
    }
    if (style) {
        ForEachDeclaration(*style, [&](std::string_view name, std::string_view value) {
            if (const auto p = PropOf(name)) {
                set(*p, value);
            }
            return true;
        });
    }
    // 性質は Prop の順に当てる (color と font-size を先に)。
    for (size_t i = 0; i < kPropCount; ++i) {
        if (!has[i]) {
            continue;
        }
        const auto prop = static_cast<Prop>(i);
        for (const auto& [p, value] : declared_ | std::views::reverse) {
            if (p == prop && Apply(s, parent, prop, value)) {
                break;
            }
        }
    }
    return s;
}

// 塗りの属性。D2D の SVG はグラデーションで塗るときの fill-opacity / stroke-opacity を無視するので、止まりの不透明度に掛ける。
void SvgResolver::AppendPaint(std::string& out, std::string_view name, const Paint& paint, const Style& s, float paint_opacity)
{
    std::optional<Rgba> color = SolidColor(paint, s);
    if (paint.kind == Paint::Kind::Url) {
        if (const auto gradient = GradientRef(paint.url, paint_opacity); !gradient.empty()) {
            AppendAttrWith(out, name, [&] {
                out += "url(#";
                out += gradient;
                out += ')';
            });
            return;
        }
        if (paint.has_fallback) {
            color = paint.color;
        }
    }
    if (!color) {
        AppendAttr(out, name, "none"sv);
        return;
    }
    AppendAttr(out, name, *color);
    AppendAttrUnlessInitial(out, name == "fill" ? "fill-opacity"sv : "stroke-opacity"sv, color->a * paint_opacity, 1.0);
}

std::string_view SvgResolver::GradientRef(std::string_view id, float alpha)
{
    std::string key = std::format("{}|{}", id, RoundNum(alpha));
    if (const auto it = std::ranges::find(gradients_, key, &std::pair<std::string, std::string>::first); it != gradients_.end()) {
        return it->second;
    }
    if (!std::exchange(ids_ready_, true)) {
        for (uint32_t i = 0; i < nodes_.size(); ++i) {
            if (const auto node_id = nodes_[i].Attr("id")) {
                ids_.emplace(*node_id, i);
            }
        }
    }
    const auto found = ids_.find(id);
    const XmlNode* g = found == ids_.end() ? nullptr : &nodes_[found->second];
    if (!g || (g->name != "linearGradient" && g->name != "radialGradient")) {
        gradients_.emplace_back(std::move(key), std::string{});
        return {};
    }
    std::string name = "g" + std::to_string(gradients_.size());
    defs_ += '<';
    defs_ += g->name;
    AppendAttr(defs_, "id", name);
    for (const std::string_view attr : { "gradientUnits"sv, "gradientTransform"sv, "spreadMethod"sv, "x1"sv, "y1"sv, "x2"sv, "y2"sv, "cx"sv,
                                         "cy"sv, "r"sv, "fx"sv, "fy"sv }) {
        if (const auto value = g->Attr(attr)) {
            AppendAttr(defs_, attr, *value);
        }
    }
    defs_ += '>';
    for (const uint32_t child : g->children) {
        const XmlNode& stop = nodes_[child];
        if (stop.name != "stop") {
            continue;
        }
        const Style ss = Compute(root_style_, stop);
        defs_ += "<stop";
        AppendAttr(defs_, "offset", stop.Attr("offset").value_or("0"));
        AppendAttr(defs_, "stop-color", ss.own.stop_color);
        AppendAttr(defs_, "stop-opacity", ss.own.stop_color.a * ss.own.stop_opacity * alpha);
        defs_ += "/>";
    }
    defs_ += "</";
    defs_ += g->name;
    defs_ += '>';
    gradients_.emplace_back(std::move(key), std::move(name));
    return gradients_.back().second;
}

bool SvgResolver::Shape(const XmlNode& el, const Style& s, const Mat& ctm, float opacity)
{
    const auto length = [&](std::string_view name) { return AttrLength(el, name, s.font_size).value_or(0.0f); };
    // rx・ry の auto はもう片方の値になる。
    const std::optional<float> rx = s.own.rx ? s.own.rx : s.own.ry;
    const std::optional<float> ry = s.own.ry ? s.own.ry : s.own.rx;
    const bool path = el.name == "path";
    Bounds local; // path と polygon は ShapesFor が要るときに求める
    std::array<std::pair<std::string_view, float>, 4> numbers{};
    size_t count = 0;
    std::optional<std::string_view> raw; // path の d・polygon の points
    if (path) {
        raw = el.Attr("d").value_or("");
    }
    else if (el.name == "rect") {
        const float x = length("x"), y = length("y"), w = length("width"), h = length("height");
        if (!(w > 0.0f && h > 0.0f)) {
            return true;
        }
        numbers = {
            { { "x", x }, { "y", y }, { "width", w }, { "height", h } }
        };
        count = 4;
        local.Add(x, y);
        local.Add(x + w, y + h);
    }
    else if (el.name == "circle") {
        const float cx = length("cx"), cy = length("cy"), r = length("r");
        if (!(r > 0.0f)) {
            return true;
        }
        numbers = {
            { { "cx", cx }, { "cy", cy }, { "r", r } }
        };
        count = 3;
        local.Add(cx - r, cy - r);
        local.Add(cx + r, cy + r);
    }
    else if (el.name == "ellipse") {
        const float cx = length("cx"), cy = length("cy");
        if (!(rx.value_or(0.0f) > 0.0f && ry.value_or(0.0f) > 0.0f)) {
            return true;
        }
        numbers = {
            { { "cx", cx }, { "cy", cy }, { "rx", *rx }, { "ry", *ry } }
        };
        count = 4;
        local.Add(cx - *rx, cy - *ry);
        local.Add(cx + *rx, cy + *ry);
    }
    else if (el.name == "line") {
        numbers = {
            { { "x1", length("x1") }, { "y1", length("y1") }, { "x2", length("x2") }, { "y2", length("y2") } }
        };
        count = 4;
        local.Add(numbers[0].second, numbers[1].second);
        local.Add(numbers[2].second, numbers[3].second);
    }
    else {
        raw = el.Attr("points").value_or("");
    }

    std::string& out = ShapesFor([&] {
        const Bounds b = !raw ? local : path ? PathBounds(*raw)
                                             : PointsBounds(*raw);
        return b.Transformed(ctm).Padded(s.stroke_width);
    });
    out += '<';
    out += el.name;
    for (size_t i = 0; i < count; ++i) {
        AppendAttr(out, numbers[i].first, numbers[i].second);
    }
    if (raw) {
        AppendAttr(out, path ? "d"sv : "points"sv, *raw);
    }
    if (el.name == "rect" && rx) {
        AppendAttr(out, "rx", *rx);
        AppendAttr(out, "ry", *ry);
    }
    AppendTransform(out, ctm.Values());
    AppendPaint(out, "fill", s.fill, s, s.fill_opacity);
    if (s.even_odd) {
        out += " fill-rule=\"evenodd\"";
    }
    if (s.stroke.kind != Paint::Kind::None) {
        AppendPaint(out, "stroke", s.stroke, s, s.stroke_opacity);
        AppendAttrUnlessInitial(out, "stroke-width", s.stroke_width, 1.0);
        if (s.line_cap != "butt") {
            AppendAttr(out, "stroke-linecap", s.line_cap);
        }
        if (s.line_join != "miter") {
            AppendAttr(out, "stroke-linejoin", s.line_join);
        }
        AppendAttrUnlessInitial(out, "stroke-miterlimit", s.miter_limit, 4.0);
        if (!s.dash_array.empty()) {
            AppendAttr(out, "stroke-dasharray", s.dash_array);
            AppendAttrUnlessInitial(out, "stroke-dashoffset", s.dash_offset, 0.0);
        }
    }
    if (opacity < 1.0f) {
        AppendAttr(out, "opacity", opacity);
    }
    out += "/>";
    return true;
}

// dominant-baseline の基準線を y に置くための、アルファベットのベースラインのずらし (下が正)。Chromium と同じく <text> の
// 書体で求め、middle は x の高さの半分、hanging は上端までの 8 割にする。
float SvgResolver::BaselineOffset(const Style& s)
{
    switch (s.baseline) {
    case Baseline::Alphabetic:
        return 0.0f;
    case Baseline::Middle:
        return measurer_.XHeight(s.Font()) / 2.0f;
    case Baseline::Central: {
        const auto [ascent, descent] = measurer_.Extent(s.Font());
        return (ascent - descent) / 2.0f;
    }
    case Baseline::Hanging:
        return measurer_.Extent(s.Font()).first * 0.8f;
    case Baseline::TextBeforeEdge:
        return measurer_.Extent(s.Font()).first;
    }
    return 0.0f;
}

bool SvgResolver::CollectText(uint32_t index, const Style& s, float opacity, uint8_t decoration, std::vector<Piece>& pieces, Position& pending)
{
    const XmlNode& el = nodes_[index];
    // 文字ごとの位置と回転は DirectWrite の 1 行では置けない。
    for (const std::string_view unsupported : { "rotate"sv, "textLength"sv }) {
        if (el.Attr(unsupported)) {
            return false;
        }
    }
    // 値が 1 つだけのものを読む (値の並びは文字ごとの位置)。dx・dy は長さ (mermaid は下付き・上付きを dy でずらす)。
    const auto position = [&](std::string_view name, bool length, std::optional<float>& out) {
        const auto v = el.Attr(name);
        if (!v) {
            return true;
        }
        if (length) {
            out = ParseLength(*v, s.font_size);
            return out.has_value();
        }
        std::array<double, 1> number{};
        const auto count = ParseNumbers(*v, number);
        if (!count) {
            return false;
        }
        if (*count == 1) {
            out = static_cast<float>(number[0]);
        }
        return true;
    };
    std::optional<float> own_x;
    std::optional<float> own_y;
    std::optional<float> own_dx;
    std::optional<float> own_dy;
    if (!position("x", false, own_x) || !position("y", false, own_y) || !position("dx", true, own_dx) || !position("dy", true, own_dy)) {
        return false;
    }
    // 祖先の位置がまだどの文字にも付いていなければ、この要素に書いていない値はそれを引き継ぐ (内側に書いた値が勝つ)。
    const Position outer = pending;
    const size_t first = pieces.size();
    pending = {
        .x = own_x ? own_x : pending.x,
        .y = own_y ? own_y : pending.y,
        .dx = own_dx.value_or(pending.dx),
        .dy = own_dy.value_or(pending.dy),
    };
    for (const uint32_t child : el.children) {
        const XmlNode& node = nodes_[child];
        if (node.name.empty()) {
            pieces.push_back({ .raw = node.text, .style = s, .opacity = opacity, .decoration = decoration, .at = std::exchange(pending, {}) });
            continue;
        }
        if (node.name == "title" || node.name == "desc") {
            continue;
        }
        if (node.name != "tspan") {
            return false;
        }
        const Style ts = Compute(s, node);
        if (!CollectText(child, ts, opacity * ts.own.opacity, decoration | ts.own.decoration, pieces, pending)) {
            return false;
        }
    }
    // 文字の無い要素の位置は捨て (位置は文字に付く)、祖先のまだ付いていない位置を後ろの文字へ残す。
    if (pieces.size() == first) {
        pending = outer;
    }
    return true;
}

bool SvgResolver::Text(uint32_t index, const Style& s, const Mat& ctm, float opacity)
{
    std::vector<Piece> pieces;
    Position pending;
    if (!CollectText(index, s, opacity, s.own.decoration, pieces, pending)) {
        return false;
    }
    bool after_space = true;
    std::string folded;
    for (Piece& piece : pieces) {
        folded.clear();
        for (const char c : piece.raw) {
            if (piece.style.preserve_space) {
                folded += IsSpace(c) ? ' ' : c;
                after_space = false;
            }
            else if (!IsSpace(c)) {
                folded += c;
                after_space = false;
            }
            else if (!after_space) {
                folded += ' ';
                after_space = true;
            }
        }
        piece.text = string_convert::Utf8ToWide(folded);
    }
    for (auto it = pieces.rbegin(); it != pieces.rend() && !it->style.preserve_space; ++it) {
        while (!it->text.empty() && it->text.back() == L' ') {
            it->text.pop_back();
        }
        if (!it->text.empty()) {
            break;
        }
    }
    // 空になった並びの位置は次の並びへ送る (x・y は次の並びに書いたほうが勝ち、ずらす量は足す)。
    for (size_t i = 0; i + 1 < pieces.size(); ++i) {
        if (pieces[i].text.empty()) {
            const Position& empty = pieces[i].at;
            Position& next = pieces[i + 1].at;
            next.x = next.x ? next.x : empty.x;
            next.y = next.y ? next.y : empty.y;
            next.dx += empty.dx;
            next.dy += empty.dy;
        }
    }
    std::erase_if(pieces, [](const Piece& p) { return p.text.empty(); });

    // 塊 (x か y が指定された文字から次の指定まで) ごとに、text-anchor で幅の分だけ戻す。塊の先頭の dx は基準の位置ごと
    // ずらす (SVG 2 の文字の配置の手順では、基準は先頭の文字の dx を足した位置)。
    double x = 0.0;
    double y = 0.0;
    size_t chunk_start = 0;
    double chunk_left = 0.0;
    const auto finish_chunk = [&](size_t end) {
        if (chunk_start >= end) {
            return;
        }
        const uint8_t anchor = pieces[chunk_start].style.anchor;
        const double dx = anchor == 1 ? -(x - chunk_left) / 2.0 : anchor == 2 ? -(x - chunk_left)
                                                                              : 0.0;
        for (size_t k = chunk_start; k < end; ++k) {
            pieces[k].left = static_cast<float>(pieces[k].left + dx);
        }
        x += dx;
    };
    for (size_t i = 0; i < pieces.size(); ++i) {
        Piece& piece = pieces[i];
        if (i == 0 || piece.at.x || piece.at.y) {
            finish_chunk(i);
            x = piece.at.x.value_or(static_cast<float>(x));
            y = piece.at.y.value_or(static_cast<float>(y));
            chunk_start = i;
            chunk_left = x + piece.at.dx;
        }
        x += piece.at.dx;
        y += piece.at.dy;
        piece.width = measurer_.Width(piece.text, piece.style.Font());
        piece.left = static_cast<float>(x);
        piece.top = static_cast<float>(y);
        x += piece.width;
    }
    finish_chunk(pieces.size());

    const auto transform = ToArray(ctm);
    const float baseline = BaselineOffset(s);
    for (Piece& piece : pieces) {
        const Style& ps = piece.style;
        const auto color = SolidColor(ps.fill, ps);
        if (piece.text.find_first_not_of(L' ') == std::wstring::npos || piece.opacity <= 0.0f || !color) {
            continue;
        }
        const mermaid_util::DrawingPlacement at{
            .transform = transform,
            .x = piece.left,
            .y = piece.top + baseline,
            .font_size = ps.font_size,
            .rgb = ToRgb(*color),
            .alpha = std::clamp(color->a * ps.fill_opacity * piece.opacity, 0.0f, 1.0f),
        };
        // 大きさ 0 の文字や、変換と位置が float に収まらない文字は描けない。
        if (!IsDrawable(at)) {
            continue;
        }
        const auto [ascent, descent] = measurer_.Extent(ps.Font());
        Bounds box;
        box.Add(at.x, at.y - ascent);
        box.Add(at.x + piece.width, at.y + descent);
        text_bounds_.push_back(box.Transformed(ctm));
        layers_.back().texts.push_back({
            .at = at,
            .weight = ps.weight,
            .italic = ps.italic,
            .decoration = piece.decoration,
            .family = FamilyChars(ps.font_family),
            .text = mermaid_util::AppendChars(chars_, piece.text),
        });
    }
    return true;
}

// 数式の箱 <g class="mendo-math" data-id="番号"/>。箱の左上が原点で、色は文字と同じく受け継いだ fill。
bool SvgResolver::MathLabel(const XmlNode& el, const Style& s, const Mat& ctm, float opacity)
{
    const auto attr = el.Attr("data-id");
    size_t number = 0;
    if (!attr || std::from_chars(attr->data(), attr->data() + attr->size(), number).ec != std::errc{} || number >= maths_.size() ||
        !maths_[number].drawing) {
        return false;
    }
    const DiagramMathLabel& label = maths_[number];
    const MathDrawing& math = *label.drawing;
    const Rgba color = SolidColor(s.fill, s).value_or(s.color);
    const mermaid_util::DrawingPlacement at{
        .transform = ToArray(ctm),
        .x = 0.0f,
        .y = math.height,
        .font_size = label.font_size,
        .rgb = ToRgb(color),
        .alpha = std::clamp(color.a * s.fill_opacity * opacity, 0.0f, 1.0f),
    };
    // 文字と同じく、描けない置き方の数式は描かない。
    if (!IsDrawable(at)) {
        return true;
    }
    Bounds box;
    box.Add(0.0f, 0.0f);
    box.Add(math.width, math.height + math.depth);
    text_bounds_.push_back(box.Transformed(ctm));
    layers_.back().maths.push_back({
        .at = at,
        .tex = label.tex,
        .drawing = label.drawing,
    });
    return true;
}

bool SvgResolver::Walk(uint32_t index, const Style& parent, const Mat& ctm, float opacity)
{
    const XmlNode& el = nodes_[index];
    const std::string_view tag = el.name;
    // 描かないもの。image: 外の画像は読みに行かず (文書を開いただけで外と通信しない)、場所を空けたまま描く。
    // style: cssVariables が false なら、段ごとに動く辺のアニメーションを止める規則しか書かれない。animate も動きなので描かない。
    if (tag.empty() || tag == "defs" || tag == "title" || tag == "desc" || tag == "linearGradient" || tag == "image" || tag == "style" ||
        tag == "animate" || tag == "animateMotion") {
        return true;
    }
    const bool shape = tag == "path" || tag == "rect" || tag == "circle" || tag == "ellipse" || tag == "line" || tag == "polyline" || tag == "polygon";
    const bool container = tag == "g" || tag == "svg" || tag == "a";
    if (!shape && !container && tag != "text") {
        // 許可された要素のほかは来ないはずだが、一部だけ描いた図は誤解を招くので、図ごと描かない。
        return false;
    }
    const Style s = Compute(parent, el);
    const float own_opacity = opacity * s.own.opacity;
    if (own_opacity <= 0.0f) {
        return true;
    }
    Mat m = ctm;
    if (const auto transform = el.Attr("transform")) {
        Mat t;
        if (ParseTransform(*transform, t)) {
            m = Compose(m, t);
        }
    }
    if (tag == "g" && el.Attr("class") == "mendo-math"sv) {
        return MathLabel(el, s, m, own_opacity);
    }
    if (tag == "svg") {
        const auto w = AttrLength(el, "width", s.font_size);
        const auto h = AttrLength(el, "height", s.font_size);
        Mat viewport;
        if (!w || !h ||
            !ViewportTransform(el, AttrLength(el, "x", s.font_size).value_or(0.0f), AttrLength(el, "y", s.font_size).value_or(0.0f), *w, *h, viewport)) {
            return false;
        }
        m = Compose(m, viewport);
    }
    if (container) {
        return std::ranges::all_of(el.children, [&](uint32_t child) { return Walk(child, s, m, own_opacity); });
    }
    if (tag == "text") {
        return Text(index, s, m, own_opacity);
    }
    return Shape(el, s, m, own_opacity);
}

std::optional<mermaid_util::DiagramDrawing> SvgResolver::Run()
{
    const XmlNode& root = nodes_[0];
    if (root.name != "svg") {
        return std::nullopt;
    }
    root_style_ = Compute(Style{}, root);
    const Style& rs = root_style_;
    // mermaid の根は width="100%" (幅の上限まで縮める) と viewBox で、縮めない大きさ (style の max-width) は viewBox の大きさ。
    // それを描画命令の大きさにする。
    std::array<double, 4> vb{};
    const auto view_box = root.Attr("viewBox");
    const bool has_view_box = view_box && ParseNumbers(*view_box, vb) == vb.size();
    const auto attr_w = AttrLength(root, "width", rs.font_size);
    const auto attr_h = AttrLength(root, "height", rs.font_size);
    const float w = std::floor(attr_w.value_or(has_view_box ? static_cast<float>(vb[2]) : 0.0f) * 64.0f) / 64.0f;
    const float h = std::floor(attr_h.value_or(has_view_box ? static_cast<float>(vb[3]) : 0.0f) * 64.0f) / 64.0f;
    // 1/64 px に切り捨てて 0 になる大きさと、64 倍で float に収まらない大きさの図は描かない (切り上げても変わらない)。
    if (!IsDrawableSize(w, h)) {
        return std::nullopt;
    }
    Mat root_ctm;
    if (!ViewportTransform(root, 0.0, 0.0, w, h, root_ctm)) {
        return std::nullopt;
    }
    if (!std::ranges::all_of(root.children, [&](uint32_t child) { return Walk(child, rs, root_ctm, rs.own.opacity); })) {
        return std::nullopt;
    }
    return mermaid_util::DiagramDrawing{
        .width = std::ceil(w),
        .height = std::ceil(h),
        .background = dark_ ? kDiagramDarkBackground : kDiagramLightBackground,
        .defs = std::move(defs_),
        .layers = std::move(layers_),
        .chars = std::move(chars_),
    };
}

// ---------------------------------------------------------------------------------------------------------------
// KaTeX の HTML 出力の配置。katex.css が使う範囲の CSS (vlist の表・inline-block・相対位置・絶対位置の SVG) だけを解く。
// KaTeX は縦の位置 (vlist の top と pstrut) と高さを自分で決めて em で書くので、ここで求めるのは横の並びと字幅。
// KaTeX の書体は GSUB・GPOS・kern の表を持たないので、字幅は hmtx の送り幅の和になる (Chrome の HarfBuzz と同じ)。

enum class KFamily : uint8_t {
    Main,
    Math,
    AMS,
    Caligraphic,
    Fraktur,
    SansSerif,
    Script,
    Size1,
    Size2,
    Size3,
    Size4,
    Typewriter
};

struct KFont {
    KFamily family = KFamily::Main;
    bool bold = false;
    bool italic = false;
};

// kKatexFontFiles と同じ順。
constexpr KFont kKatexFaces[]{
    { KFamily::AMS,         false, false },
    { KFamily::Caligraphic, true,  false },
    { KFamily::Caligraphic, false, false },
    { KFamily::Fraktur,     true,  false },
    { KFamily::Fraktur,     false, false },
    { KFamily::Main,        true,  false },
    { KFamily::Main,        true,  true  },
    { KFamily::Main,        false, true  },
    { KFamily::Main,        false, false },
    { KFamily::Math,        true,  true  },
    { KFamily::Math,        false, true  },
    { KFamily::SansSerif,   true,  false },
    { KFamily::SansSerif,   false, true  },
    { KFamily::SansSerif,   false, false },
    { KFamily::Script,      false, false },
    { KFamily::Size1,       false, false },
    { KFamily::Size2,       false, false },
    { KFamily::Size3,       false, false },
    { KFamily::Size4,       false, false },
    { KFamily::Typewriter,  false, false },
};
static_assert(std::size(kKatexFaces) == std::size(kKatexFontFiles));

// CSS の書体の選び方。字形の傾きを先に合わせ、無ければ斜体を合成する。太さが無ければ太字を合成する。
// 斜体しか無い書体 (KaTeX_Math) に立体を求めたときは、合成せずに斜体を使う。
std::pair<size_t, uint32_t> MatchKatexFace(const KFont& font) noexcept
{
    const auto has = [&](bool italic) {
        return std::ranges::any_of(kKatexFaces, [&](const KFont& e) { return e.family == font.family && e.italic == italic; });
    };
    const bool style_found = has(font.italic);
    const bool italic = style_found ? font.italic : !font.italic;
    uint32_t sim = font.italic && !style_found ? DWRITE_FONT_SIMULATIONS_OBLIQUE : 0;
    size_t best = std::size(kKatexFaces);
    for (size_t i = 0; i < std::size(kKatexFaces); ++i) {
        const auto& e = kKatexFaces[i];
        if (e.family != font.family || e.italic != italic) {
            continue;
        }
        if (best == std::size(kKatexFaces) || e.bold == font.bold) {
            best = i;
        }
    }
    if (best == std::size(kKatexFaces)) {
        return { 8, 0 }; // Main-Regular
    }
    if (font.bold && !kKatexFaces[best].bold) {
        sim |= DWRITE_FONT_SIMULATIONS_BOLD;
    }
    return { best, sim };
}

enum class KAlign : uint8_t {
    Left,
    Center,
    Right
};

struct KInherit {
    float font_size = 16.0f;
    KFont font;
    KAlign align = KAlign::Center;
    std::optional<std::pair<float, float>> shadow; // text-shadow の x, y
    MathDrawing::Color color;
};

struct KLen {
    float v = 0.0f;
    bool pct = false; // v は 0〜1
};

enum class KDisplay : uint8_t {
    Inline,
    InlineBlock,
    Block
};
enum class KPosition : uint8_t {
    Static,
    Relative,
    Absolute
};

// 継承しない値。長さは CSS px に直してある (% を除く)。
struct KOwn {
    KDisplay display = KDisplay::Inline;
    KPosition position = KPosition::Static;
    std::optional<KLen> width;
    std::optional<float> height;
    std::optional<float> min_width;
    float min_height = 0.0f;
    float margin_l = 0.0f, margin_r = 0.0f;
    float padding_l = 0.0f, padding_r = 0.0f;
    std::array<float, 4> border{}; // top, right, bottom, left
    std::array<bool, 4> dashed{};
    bool border_box = false;
    std::optional<float> vertical_align; // 上向きが正
    std::optional<KLen> top, left, right, bottom;
    bool reflect = false;
    MathDrawing::Color background, border_color; // border_color が無ければ color (currentColor)
};

// 要素の計算値。inh は子が継ぐ値、own はその要素だけの値。
struct KStyle {
    KInherit inh;
    KOwn own;
};

constexpr float kKatexSizes[]{ 0.5f, 0.6f, 0.7f, 0.8f, 0.9f, 1.0f, 1.2f, 1.44f, 1.728f, 2.074f, 2.488f };

struct KBox {
    float w = 0.0f;
    float asc = 0.0f;
    float desc = 0.0f;
    bool has_content = false; // 行の中身 (文字・inline-block) がある。無い inline-block のベースラインは下端
    bool pct = false;         // 含む塊の幅に依る。幅が決まってから置き直す
    std::vector<MathDrawing::Item> items;
};

// 百分率の基準。nullopt は「まだ決まっていない」(列の幅を求める 1 回目)。
struct KCtx {
    std::optional<float> cb_w;     // 含む塊の幅
    std::optional<float> pos_cb_w; // 位置指定した祖先の幅 (絶対位置の SVG の width:100%)
};

void TranslateItems(std::vector<MathDrawing::Item>& items, float dx, float dy)
{
    if (dx == 0.0f && dy == 0.0f) {
        return;
    }
    for (auto& item : items) {
        std::visit(
            [&](auto& it) {
            using T = std::decay_t<decltype(it)>;
            if constexpr (std::is_same_v<T, MathDrawing::Path>) {
                it.transform[4] += dx;
                it.transform[5] += dy;
                it.clip[0] += dx;
                it.clip[1] += dy;
                it.clip[2] += dx;
                it.clip[3] += dy;
            }
            else {
                it.x += dx;
                it.y += dy;
            }
        },
            item);
    }
}

void AppendItems(KBox& out, KBox&& box, float dx, float dy)
{
    TranslateItems(box.items, dx, dy);
    if (out.items.empty()) {
        out.items = std::move(box.items);
    }
    else {
        out.items.append_range(box.items | std::views::as_rvalue);
    }
}

bool HasAnyClass(std::string_view classes, std::initializer_list<std::string_view> names) noexcept
{
    return AnyClass(classes, [names](std::string_view c) { return std::ranges::contains(names, c); });
}

// "reset-size6" や "size3" の番号。無ければ 0。
int SizeClass(std::string_view classes, std::string_view prefix) noexcept
{
    int found = 0;
    AnyClass(classes, [&](std::string_view c) {
        int n = 0;
        const auto digits = c.substr(std::min(prefix.size(), c.size()));
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
        if (!c.starts_with(prefix) || ec != std::errc{} || ptr != digits.data() + digits.size() || n < 1 || n > 11) {
            return false;
        }
        found = n;
        return true;
    });
    return found;
}

// 長さか百分率。em は font_size、% は KLen::pct (0〜1)。
std::optional<KLen> ParseKLen(std::string_view v, float font_size)
{
    v = Trim(v);
    if (const auto out = ParseLengthOrPercent(v, font_size, 1.0f)) {
        return KLen{ *out, v.ends_with('%') };
    }
    return std::nullopt;
}

// 足す順を変えない (std::reduce は順を決めないので、字の位置が前と変わりうる)。
float RunWidth(const MathDrawing::Glyphs& g) noexcept
{
    return std::accumulate(g.advances.begin(), g.advances.end(), 0.0f);
}

float AlignOffset(KAlign align, float slack) noexcept
{
    return slack <= 0.0f ? 0.0f : align == KAlign::Center ? slack / 2
                              : align == KAlign::Right    ? slack
                                                          : 0.0f;
}

// 箱を行の右に gap 空けて足す。
void AppendInline(KBox& row, KBox&& box, float gap = 0.0f)
{
    row.asc = std::max(row.asc, box.asc);
    row.desc = std::max(row.desc, box.desc);
    row.has_content |= box.has_content;
    row.pct |= box.pct;
    const float x = row.w + gap;
    row.w = x + box.w;
    AppendItems(row, std::move(box), x, 0.0f);
}

// 隣り合う字形の並びのうち、同じ書体・大きさ・ベースラインで左から右へ続くものを 1 本にする
void MergeGlyphRuns(std::vector<MathDrawing::Item>& items)
{
    size_t kept = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        auto* g = std::get_if<MathDrawing::Glyphs>(&items[i]);
        auto* prev = kept == 0 ? nullptr : std::get_if<MathDrawing::Glyphs>(&items[kept - 1]);
        if (g && prev && !g->mirror && !prev->mirror && prev->face == g->face && prev->size == g->size && prev->y == g->y && prev->color == g->color &&
            !prev->advances.empty()) {
            const float gap = g->x - (prev->x + RunWidth(*prev));
            if (gap >= -0.01f) {
                prev->advances.back() += std::max(gap, 0.0f);
                prev->glyphs.append_range(g->glyphs);
                prev->advances.append_range(g->advances);
                continue;
            }
        }
        if (kept != i) {
            items[kept] = std::move(items[i]);
        }
        ++kept;
    }
    // 詰め直し (shrink_to_fit) はしない (返るものは小さい)。
    items.erase(items.begin() + static_cast<std::ptrdiff_t>(kept), items.end());
}

// UTF-8 の文字の並びを 1 文字ずつ。
template <class F>
void ForEachCp(std::string_view text, F&& f)
{
    for (uint32_t i = 0; i < text.size();) {
        const auto d = utf8_codec::DecodeAt(text, i);
        f(d.cp);
        i += std::max<uint32_t>(d.len, 1);
    }
}

ComPtr<ID2D1PathGeometry> BuildPathGeometry(ID2D1Factory* d2d, std::string_view d)
{
    ComPtr<ID2D1PathGeometry> geometry;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2d->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) {
        return nullptr;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    struct Visitor {
        ID2D1GeometrySink* sink;
        D2D1_POINT_2F at{};
        bool open = false;

        static D2D1_POINT_2F Pt(double x, double y)
        {
            return D2D1::Point2F(static_cast<float>(x), static_cast<float>(y));
        }
        void Begin()
        {
            if (!open) {
                sink->BeginFigure(at, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
            }
        }
        void End(D2D1_FIGURE_END end)
        {
            if (open) {
                sink->EndFigure(end);
                open = false;
            }
        }
        void Move(double x, double y)
        {
            End(D2D1_FIGURE_END_OPEN);
            at = Pt(x, y);
        }
        void Line(double x, double y)
        {
            Begin();
            sink->AddLine(at = Pt(x, y));
        }
        void Cubic(double x1, double y1, double x2, double y2, double x, double y)
        {
            Begin();
            sink->AddBezier(D2D1::BezierSegment(Pt(x1, y1), Pt(x2, y2), at = Pt(x, y)));
        }
        void Quad(double x1, double y1, double x, double y)
        {
            Begin();
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(Pt(x1, y1), at = Pt(x, y)));
        }
        void Arc(double, double, double rx, double ry, double rotation, bool large, bool sweep, double x2, double y2)
        {
            Begin();
            sink->AddArc(D2D1::ArcSegment(at = Pt(x2, y2), D2D1::SizeF(static_cast<float>(std::abs(rx)), static_cast<float>(std::abs(ry))),
                                          static_cast<float>(rotation), sweep ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                          large ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        }
        void Close()
        {
            End(D2D1_FIGURE_END_CLOSED);
        }
    } visitor{ sink.Get() };
    const bool ok = WalkPath(d, visitor);
    visitor.End(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close()) || !ok) {
        return nullptr;
    }
    return geometry;
}

class KatexLayout {
public:
    KatexLayout(const XmlDoc& doc, KatexAssets& assets) : doc_(doc), assets_(assets)
    {
        eqn_number_.assign(doc.nodes.size(), 0);
        // 自動の式番号 (.eqn-num::before の CSS カウンタ)。数式ごとに 1 から、文書の順に振る
        uint32_t eqn = 0;
        for (uint32_t i = 0; i < doc.nodes.size(); ++i) {
            if (HasClass(Classes(i), "eqn-num")) {
                eqn_number_[i] = ++eqn;
            }
        }
    }

    std::optional<MathDrawing> Run(float font_size);

private:
    std::string_view Classes(uint32_t i) const noexcept
    {
        return i == kNoNode ? std::string_view{} : doc_.nodes[i].Attr("class").value_or(std::string_view{});
    }
    KStyle Compute(uint32_t i, const KInherit& parent);
    KBox Element(uint32_t i, const KInherit& parent, const KCtx& ctx, bool force_inline_block = false);
    void Flow(uint32_t i, const KInherit& inh, const KCtx& ctx, KBox& out, std::vector<uint32_t>& absolutes);
    KBox VList(uint32_t i, const KInherit& inh);
    void Text(std::string_view text, const KInherit& inh, KBox& out);
    void Svg(uint32_t i, const KInherit& inh, float x, float y, float w, std::optional<float> h, KBox& out);
    bool IsAbsolute(uint32_t i) const noexcept;
    void Fail()
    {
        failed_ = true;
    }

    const XmlDoc& doc_;
    KatexAssets& assets_;
    std::vector<uint32_t> eqn_number_;
    bool failed_ = false;
};

bool KatexLayout::IsAbsolute(uint32_t i) const noexcept
{
    const auto& n = doc_.nodes[i];
    if (n.name == "svg") {
        return true;
    }
    return HasAnyClass(
        Classes(i),
        {
            "halfarrow-left",
            "halfarrow-right",
            "brace-left",
            "brace-center",
            "brace-right",
            "katex-inner",
            "cd-label-left",
            "cd-label-right",
        });
}

KStyle KatexLayout::Compute(uint32_t i, const KInherit& parent)
{
    KStyle result{ .inh = parent };
    auto& [inh, own] = result;
    const auto c = Classes(i);
    const uint32_t p = doc_.nodes[i].parent;
    const auto pc = Classes(p);
    const auto has = [&](std::string_view name) { return HasClass(c, name); };
    const auto any = [&](std::initializer_list<std::string_view> names) { return HasAnyClass(c, names); };

    // 文字の大きさ (.katex-sizing.reset-sizeA.sizeB)。em は親の大きさ。
    if (has("katex-sizing") || has("fontsize-ensurer")) {
        const int from = SizeClass(c, "reset-size");
        const int to = SizeClass(c, "size");
        if (from && to) {
            inh.font_size = parent.font_size * kKatexSizes[to - 1] / kKatexSizes[from - 1];
        }
    }
    // 書体 (katex.css の順。後の規則が勝つ)。
    struct FontRule {
        std::string_view cls;
        std::optional<KFamily> family;
        std::optional<bool> bold;
        std::optional<bool> italic;
    };
    static constexpr FontRule kFontRules[]{
        { "textbf",       {},                   true, {}    },
        { "textit",       {},                   {},   true  },
        { "textrm",       KFamily::Main,        {},   {}    },
        { "textsf",       KFamily::SansSerif,   {},   {}    },
        { "texttt",       KFamily::Typewriter,  {},   {}    },
        { "mathnormal",   KFamily::Math,        {},   true  },
        { "mathit",       KFamily::Main,        {},   true  },
        { "mathrm",       {},                   {},   false },
        { "mathbf",       KFamily::Main,        true, {}    },
        { "boldsymbol",   KFamily::Math,        true, true  },
        { "amsrm",        KFamily::AMS,         {},   {}    },
        { "mathbb",       KFamily::AMS,         {},   {}    },
        { "textbb",       KFamily::AMS,         {},   {}    },
        { "mathcal",      KFamily::Caligraphic, {},   {}    },
        { "mathfrak",     KFamily::Fraktur,     {},   {}    },
        { "textfrak",     KFamily::Fraktur,     {},   {}    },
        { "mathboldfrak", KFamily::Fraktur,     true, {}    },
        { "textboldfrak", KFamily::Fraktur,     true, {}    },
        { "mathtt",       KFamily::Typewriter,  {},   {}    },
        { "mathscr",      KFamily::Script,      {},   {}    },
        { "textscr",      KFamily::Script,      {},   {}    },
        { "mathsf",       KFamily::SansSerif,   {},   {}    },
        { "mathboldsf",   KFamily::SansSerif,   true, {}    },
        { "textboldsf",   KFamily::SansSerif,   true, {}    },
        { "mathsfit",     KFamily::SansSerif,   {},   true  },
        { "mathitsf",     KFamily::SansSerif,   {},   true  },
        { "textitsf",     KFamily::SansSerif,   {},   true  },
        { "mainrm",       KFamily::Main,        {},   false },
    };
    for (const auto& r : kFontRules) {
        if (has(r.cls)) {
            inh.font.family = r.family.value_or(inh.font.family);
            inh.font.bold = r.bold.value_or(inh.font.bold);
            inh.font.italic = r.italic.value_or(inh.font.italic);
        }
    }
    // 詳細度の高い規則 (.delimsizing.size1 など)。
    if (has("delimsizing")) {
        if (const int n = SizeClass(c, "size"); n >= 1 && n <= 4) {
            inh.font.family = static_cast<KFamily>(static_cast<int>(KFamily::Size1) + n - 1);
        }
    }
    if (has("op-symbol")) {
        if (has("small-op")) {
            inh.font.family = KFamily::Size1;
        }
        else if (has("large-op")) {
            inh.font.family = KFamily::Size2;
        }
    }
    if (doc_.nodes[i].name == "span" && (HasClass(pc, "delim-size1") || HasClass(pc, "delim-size4"))) {
        inh.font.family = HasClass(pc, "delim-size1") ? KFamily::Size1 : KFamily::Size4;
    }

    // text-align (継承する)。
    if (any({ "msupsub", "svg-align", "cd-label-left" })) {
        inh.align = KAlign::Left;
    }
    if (any({ "x-arrow", "mover", "munder" })) {
        inh.align = KAlign::Center;
    }
    if (has("cd-label-right")) {
        inh.align = KAlign::Right;
    }
    if (has("vlist-t")) {
        if (HasAnyClass(pc, { "op-limits", "katex-accent", "col-align-c" })) {
            inh.align = KAlign::Center;
        }
        else if (HasClass(pc, "col-align-l")) {
            inh.align = KAlign::Left;
        }
        else if (HasClass(pc, "col-align-r")) {
            inh.align = KAlign::Right;
        }
    }
    if (has("vlist-r") && p != kNoNode && HasClass(Classes(doc_.nodes[p].parent), "mfrac")) {
        inh.align = KAlign::Center; // .mfrac > span > span
    }

    const float em = inh.font_size;
    if (any({ "katex-base", "katex-strut", "mspace", "frac-line", "nulldelimiter", "katex-rule", "overline-line", "underline-line",
              "katex-hline", "katex-hdashline", "vertical-separator", "arraycolsep", "katex-fix", "reflectbox", "cd-vert-arrow", "katex-vbox",
              "katex-thinbox", "llap", "rlap", "clap" })) {
        own.display = KDisplay::InlineBlock;
    }
    if (any({ "katex-overlay", "katex-stretchy", "katex-newline" })) {
        own.display = KDisplay::Block;
    }
    if (any({ "katex-base", "delimcenter", "op-symbol", "accent-body", "katex-rule", "llap", "rlap", "clap", "cd-vert-arrow", "katex-stretchy",
              "hide-tail" })) {
        own.position = KPosition::Relative;
    }
    if (IsAbsolute(i)) {
        own.position = KPosition::Absolute;
        own.display = KDisplay::Block;
    }
    // .vlist > span は位置指定した塊。
    if (HasClass(pc, "vlist") && doc_.nodes[i].name == "span") {
        own.position = KPosition::Relative;
    }
    if (has("nulldelimiter")) {
        own.width = KLen{ 0.12f * em };
    }
    if (any({ "katex-thinbox", "llap", "rlap", "clap" }) || (has("accent-body") && !has("accent-full"))) {
        own.width = KLen{ 0.0f };
    }
    if (any({ "frac-line", "overline-line", "underline-line", "katex-hline", "katex-hdashline" })) {
        own.width = KLen{ 1.0f, true };
        own.min_height = 1.0f;
        own.dashed[2] = has("katex-hdashline");
    }
    if (has("vertical-separator")) {
        own.min_width = 1.0f;
    }
    if (has("katex-stretchy") || has("hide-tail")) {
        own.width = KLen{ 1.0f, true };
    }
    if (has("halfarrow-left") || has("halfarrow-right")) {
        own.width = KLen{ 0.502f, true };
        (has("halfarrow-left") ? own.left : own.right) = KLen{ 0.0f };
    }
    if (has("brace-left") || has("brace-right")) {
        own.width = KLen{ 0.251f, true };
        (has("brace-left") ? own.left : own.right) = KLen{ 0.0f };
    }
    if (has("brace-center")) {
        own.width = KLen{ 0.5f, true };
        own.left = KLen{ 0.25f, true };
    }
    if (has("katex-root") && HasClass(pc, "sqrt")) {
        own.margin_l = 0.2777777778f * em;
        own.margin_r = -0.5555555556f * em;
    }
    if (has("x-arrow-pad")) {
        own.padding_l = own.padding_r = 0.5f * em;
    }
    if (has("cd-arrow-pad")) {
        own.padding_l = 0.27778f * em;
        own.padding_r = 0.55556f * em;
    }
    if (has("boxpad")) {
        own.padding_l = own.padding_r = 0.3f * em;
    }
    if (has("cancel-pad")) {
        own.padding_l = own.padding_r = 0.2f * em;
    }
    if (has("anglpad")) {
        own.padding_l = own.padding_r = 0.03889f * em;
    }
    if (has("fbox") || has("fcolorbox")) {
        own.border_box = true;
        own.border.fill(0.04f * em);
    }
    if (has("cancel-lap")) {
        own.margin_l = own.margin_r = -0.2f * em;
    }
    if (has("katex-sout")) {
        own.border[2] = 0.08f * em;
    }
    if (has("angl")) {
        own.border_box = true;
        own.border[0] = own.border[1] = 0.049f * em;
        own.margin_r = 0.03889f * em;
    }
    own.reflect = has("reflectbox");

    const auto style = doc_.nodes[i].Attr("style");
    if (!style) {
        return result;
    }
    ForEachDeclaration(*style, [&](std::string_view name, std::string_view value) {
        bool ok = true;
        const auto px = [&](float& out) {
            const auto v = ParseLength(value, em);
            ok = v.has_value();
            out = v.value_or(out);
        };
        if (name == "height") {
            float h = 0.0f;
            px(h);
            own.height = h;
        }
        else if (name == "width" || name == "min-width") {
            const auto v = ParseKLen(value, em);
            ok = v.has_value();
            if (v && name == "width") {
                own.width = v;
            }
            else if (v && !v->pct) {
                own.min_width = v->v;
            }
        }
        else if (name == "vertical-align") {
            float v = 0.0f;
            px(v);
            own.vertical_align = v;
        }
        else if (name == "top" || name == "left" || name == "right" || name == "bottom") {
            const auto v = ParseKLen(value, em);
            ok = v.has_value();
            (name == "top" ? own.top : name == "left" ? own.left
                                   : name == "right"  ? own.right
                                                      : own.bottom) = v;
        }
        else if (name == "margin-left") {
            px(own.margin_l);
        }
        else if (name == "margin-right") {
            px(own.margin_r);
        }
        else if (name == "margin") {
            std::array<float, 4> v{};
            size_t n = 0;
            ForEachTopLevel(value, ' ', [&](std::string_view part) {
                if (!Trim(part).empty()) {
                    const auto len = ParseLength(part, em);
                    ok = ok && len.has_value();
                    if (n < v.size()) {
                        v[n] = len.value_or(0.0f);
                    }
                    ++n;
                }
                return true;
            });
            if (ok && n > 0) {
                own.margin_r = n >= 2 ? v[1] : v[0];
                own.margin_l = n >= 4 ? v[3] : own.margin_r;
            }
        }
        else if (name == "padding-left") {
            px(own.padding_l);
        }
        else if (name == "border-bottom-width") {
            px(own.border[2]);
        }
        else if (name == "border-right-width") {
            px(own.border[1]);
        }
        else if (name == "border-top-width") {
            px(own.border[0]);
        }
        else if (name == "border-width") {
            float w = 0.0f;
            px(w);
            own.border.fill(w);
        }
        else if (name == "border-right-style") {
            own.dashed[1] = value == "dashed";
        }
        else if (name == "border-style") {
            own.dashed.fill(value == "dashed");
        }
        else if (name == "position") {
            own.position = value == "absolute" ? KPosition::Absolute : value == "relative" ? KPosition::Relative
                                                                                           : KPosition::Static;
        }
        else if (name == "color" || name == "background-color" || name == "border-color") {
            // 数式の配置はテーマによらないので、light-dark() は明るいときの色を選ぶ。
            if (Rgba rgba; ParseColor(value, Rgba{}, false, rgba)) {
                const uint32_t packed = ToRgb(rgba) << 8 | ColorByte(rgba.a);
                (name == "color" ? inh.color : name == "background-color" ? own.background
                                                                          : own.border_color) = packed;
            }
        }
        else if (name == "text-shadow") {
            std::array<float, 2> v{};
            size_t n = 0;
            ForEachTopLevel(value, ' ', [&](std::string_view part) {
                if (const auto len = ParseLength(part, em)) {
                    v[n++] = *len;
                }
                return n < v.size();
            });
            if (n == v.size()) {
                inh.shadow = std::pair{ v[0], v[1] };
            }
        }
        else {
            ok = false;
        }
        if (!ok) {
            Fail();
        }
        return true;
    });
    return result;
}

void KatexLayout::Text(std::string_view text, const KInherit& inh, KBox& out)
{
    const auto [file, sim] = MatchKatexFace(inh.font);
    IDWriteFontFace* primary = assets_.Face(file, sim);
    if (!primary) {
        Fail();
        return;
    }
    DWRITE_FONT_METRICS pm{};
    primary->GetMetrics(&pm);
    const float size = inh.font_size;
    out.asc = std::max(out.asc, pm.ascent * size / pm.designUnitsPerEm);
    out.desc = std::max(out.desc, pm.descent * size / pm.designUnitsPerEm);
    MathDrawing::Glyphs* run = nullptr;
    float x = out.w;
    bool prev_space = false;
    ForEachCp(text, [&](uint32_t cp) {
        if (cp == 0x200B) {
            return;
        }
        // white-space: nowrap は続く空白を 1 つにまとめる。
        const bool space = cp == ' ' || cp == '\t' || cp == '\n';
        if (space && prev_space) {
            return;
        }
        prev_space = space;
        cp = space ? ' ' : cp;
        IDWriteFontFace* face = primary;
        UINT16 glyph = 0;
        face->GetGlyphIndices(&cp, 1, &glyph);
        if (glyph == 0 && cp == 0xA0) {
            const UINT32 sp = ' ';
            face->GetGlyphIndices(&sp, 1, &glyph);
        }
        if (glyph == 0) {
            if (IDWriteFontFace* fb = assets_.Fallback(cp, inh.font.bold, inh.font.italic)) {
                UINT16 g = 0;
                fb->GetGlyphIndices(&cp, 1, &g);
                if (g != 0) {
                    face = fb;
                    glyph = g;
                }
            }
        }
        DWRITE_FONT_METRICS fm = pm;
        if (face != primary) {
            face->GetMetrics(&fm);
        }
        DWRITE_GLYPH_METRICS gm{};
        face->GetDesignGlyphMetrics(&glyph, 1, &gm, FALSE);
        const float advance = gm.advanceWidth * size / fm.designUnitsPerEm;
        if (!run || run->face.Get() != face) {
            run = &std::get<MathDrawing::Glyphs>(
                out.items.emplace_back(MathDrawing::Glyphs{ .face = face, .size = size, .x = x, .color_font = IsColorFont(face), .color = inh.color }));
        }
        run->glyphs.push_back(glyph);
        run->advances.push_back(advance);
        x += advance;
    });
    if (inh.shadow) {
        // \pmb は少しずらした写しで太く見せる。写しは元の後ろに足す (CSS の影は先に描くが、同じ色なので重ねる順で見た目は変わらない)。
        const auto [sx, sy] = *inh.shadow;
        for (size_t k = 0, n = out.items.size(); k < n; ++k) {
            if (const auto* g = std::get_if<MathDrawing::Glyphs>(&out.items[k]); g && g->x >= out.w) {
                auto copy = *g;
                copy.x += sx;
                copy.y += sy;
                out.items.emplace_back(std::move(copy));
            }
        }
    }
    out.w = x;
    out.has_content = true;
}

void KatexLayout::Svg(uint32_t i, const KInherit& inh, float x0, float y0, float w, std::optional<float> h, KBox& out)
{
    const auto& n = doc_.nodes[i];
    const float em = inh.font_size;
    if (!h) {
        h = AttrLength(n, "height", em);
    }
    // viewBox が無ければ利用者の座標は CSS px。
    Mat m;
    if (!h || !ViewportTransform(n, x0, y0, w, *h, m)) {
        Fail();
        return;
    }
    const std::array<float, 4> clip{ x0, y0, x0 + w, y0 + *h };
    for (const uint32_t c : n.children) {
        const auto& child = doc_.nodes[c];
        if (child.name == "path") {
            const auto d = child.Attr("d");
            if (!d) {
                Fail();
                return;
            }
            out.items.emplace_back(MathDrawing::Path{ .shape = assets_.Shape(*d), .transform = ToArray(m), .clip = clip, .color = inh.color });
        }
        else if (child.name == "line") {
            // 座標の % はビューポートに対して。viewBox の無い SVG だけで使われる。
            const auto coord = [&](std::string_view attr, float full) {
                const auto a = child.Attr(attr);
                const auto v = a ? ParseKLen(*a, em) : std::optional{ KLen{} };
                return !v ? 0.0f : v->pct ? v->v * full
                                          : v->v;
            };
            const float x1 = coord("x1", w), y1 = coord("y1", *h), x2 = coord("x2", w), y2 = coord("y2", *h);
            const float stroke = AttrLength(child, "stroke-width", em).value_or(1.0f);
            const std::string d = std::format("M{} {}L{} {}", RoundNum(x1), RoundNum(y1), RoundNum(x2), RoundNum(y2));
            out.items.emplace_back(
                MathDrawing::Path{
                    .shape = assets_.Shape(d), .transform = { 1.0f, 0.0f, 0.0f, 1.0f, x0, y0 },
                         .clip = clip, .stroke = stroke, .color = inh.color
            });
        }
        else {
            Fail();
            return;
        }
    }
}

KBox KatexLayout::VList(uint32_t i, const KInherit& inh)
{
    KBox out;
    const auto& rows = doc_.nodes[i].children;
    if (rows.empty()) {
        return out;
    }
    struct Row {
        KBox box;
        float ml = 0.0f, mr = 0.0f, y = 0.0f;
        uint32_t content = kNoNode;
        KInherit wrap_inh;
    };
    std::vector<Row> placed;
    for (size_t r = 0; r < rows.size(); ++r) {
        const uint32_t row = rows[r];
        const KInherit row_inh = Compute(row, inh).inh;
        for (const uint32_t cell : doc_.nodes[row].children) {
            if (HasClass(Classes(cell), "vlist-s")) {
                continue;
            }
            const auto [cell_inh, cell_own] = Compute(cell, row_inh);
            const float h = cell_own.height.value_or(0.0f);
            if (r == 0) {
                out.asc = h;
            }
            else {
                out.desc = h;
                continue;
            }
            for (const uint32_t wrap : doc_.nodes[cell].children) {
                const auto& wn = doc_.nodes[wrap];
                if (wn.children.empty()) {
                    continue;
                }
                Row placed_row;
                const auto [wrap_inh, wrap_own] = Compute(wrap, cell_inh);
                placed_row.wrap_inh = wrap_inh;
                float pstrut = 0.0f;
                for (const uint32_t c : wn.children) {
                    if (HasClass(Classes(c), "pstrut")) {
                        pstrut = Compute(c, placed_row.wrap_inh).own.height.value_or(0.0f);
                    }
                    else if (placed_row.content == kNoNode) {
                        placed_row.content = c;
                    }
                    else {
                        Fail();
                    }
                }
                if (placed_row.content == kNoNode) {
                    continue;
                }
                const float top = wrap_own.top && !wrap_own.top->pct ? wrap_own.top->v : 0.0f;
                placed_row.y = top + pstrut;
                placed_row.ml = wrap_own.margin_l;
                placed_row.mr = wrap_own.margin_r;
                placed_row.box = Element(placed_row.content, placed_row.wrap_inh, KCtx{}, true);
                placed.push_back(std::move(placed_row));
            }
        }
    }
    float col = 0.0f;
    for (const auto& row : placed) {
        col = std::max(col, row.ml + row.box.w + row.mr);
    }
    for (auto& row : placed) {
        const float avail = col - row.ml - row.mr;
        if (row.box.pct) {
            row.box = Element(row.content, row.wrap_inh, KCtx{ avail, avail }, true);
        }
        const float x = row.ml + AlignOffset(row.wrap_inh.align, avail - row.box.w);
        AppendItems(out, std::move(row.box), x, row.y);
    }
    out.w = col;
    out.has_content = true;
    return out;
}

void KatexLayout::Flow(uint32_t i, const KInherit& inh, const KCtx& ctx, KBox& out, std::vector<uint32_t>& absolutes)
{
    for (const uint32_t c : doc_.nodes[i].children) {
        const auto& n = doc_.nodes[c];
        if (n.name.empty()) {
            Text(n.text, inh, out);
            continue;
        }
        if (IsAbsolute(c)) {
            absolutes.push_back(c);
            continue;
        }
        AppendInline(out, Element(c, inh, ctx));
    }
}

KBox KatexLayout::Element(uint32_t i, const KInherit& parent, const KCtx& ctx, bool force_inline_block)
{
    const auto& n = doc_.nodes[i];
    if (n.name != "span") {
        Fail();
        return {};
    }
    auto [inh, own] = Compute(i, parent);
    const auto c = Classes(i);
    // .vlist > span > span の inline-block は .katex-stretchy の block にも勝つ。
    if (force_inline_block) {
        own.display = KDisplay::InlineBlock;
    }
    const bool vlist = HasClass(c, "vlist-t");
    if (HasClass(c, "katex-newline")) {
        Fail();
        return {};
    }

    // 幅 (inline-block と block)。
    std::optional<float> width;
    bool pct = false;
    if (own.display != KDisplay::Inline && own.width) {
        if (!own.width->pct) {
            width = own.width->v;
        }
        else if (ctx.cb_w) {
            width = own.width->v * *ctx.cb_w;
        }
        else {
            pct = true;
        }
    }
    const float bl = own.border[3], br = own.border[1], bt = own.border[0], bb = own.border[2];
    const float edge_l = own.margin_l + bl + own.padding_l;
    const float edge_r = own.padding_r + br + own.margin_r;
    const float frame_w = bl + br + own.padding_l + own.padding_r; // 枠と詰め物の横幅
    std::optional<float> content_w = width;
    if (content_w && own.border_box) {
        content_w = std::max(0.0f, *content_w - frame_w);
    }

    KBox content;
    std::vector<uint32_t> absolutes;
    if (vlist) {
        content = VList(i, inh);
    }
    else {
        if (const uint32_t eqn = eqn_number_[i]) {
            Text("(" + std::to_string(eqn) + ")", inh, content);
        }
        KCtx inner{ content_w, ctx.pos_cb_w };
        Flow(i, inh, inner, content, absolutes);
    }
    KBox out;
    out.pct = pct || (own.display == KDisplay::Inline && content.pct);
    using Side = MathDrawing::Rect::Side;
    const MathDrawing::Color border_color = own.border_color ? own.border_color : inh.color;

    float cw = content.w;
    float top = 0.0f, bottom = 0.0f; // 内容の箱 (ベースラインからの y)
    const float cb_x = own.margin_l + bl;
    if (own.display == KDisplay::Inline) {
        out.w = edge_l + content.w + edge_r;
        out.asc = content.asc;
        out.desc = content.desc;
        out.has_content = content.has_content || out.w != 0.0f;
        top = -content.asc;
        bottom = content.desc;
        const float outer_w = content.w + frame_w;
        if (own.background) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, top, outer_w, bottom - top + bb, Side::Fill, false, own.background });
        }
        if (bb > 0.0f) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, bottom, outer_w, bb, Side::Bottom, own.dashed[2], border_color });
        }
        AppendItems(out, std::move(content), edge_l, 0.0f);
    }
    else {
        cw = content_w.value_or(content.w);
        if (own.min_width) {
            cw = std::max(cw, *own.min_width - (own.border_box ? frame_w : 0.0f));
        }
        const bool flow_content = content.has_content || vlist;
        float h = 0.0f;
        if (own.height) {
            h = own.border_box ? std::max(0.0f, *own.height - bt - bb) : *own.height;
        }
        else if (flow_content) {
            h = content.asc + content.desc;
        }
        h = std::max(h, own.min_height);
        if (flow_content) {
            top = -content.asc;
            bottom = top + h;
        }
        else {
            bottom = -bb;
            top = bottom - h;
        }
        float va = own.vertical_align.value_or(0.0f);
        out.w = own.margin_l + bl + own.padding_l + cw + own.padding_r + br + own.margin_r;
        out.asc = -(top - bt) + va;
        out.desc = bottom + bb - va;
        out.has_content = true;
        top -= va;
        bottom -= va;
        const float pad_w = own.padding_l + cw + own.padding_r;
        const float outer_top = top - bt;
        const float outer_w = bl + pad_w + br;
        const float outer_h = bt + (bottom - top) + bb;
        // 背景は枠の下まで塗る (background-clip: border-box)。
        if (own.background) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, outer_top, outer_w, outer_h, Side::Fill, false, own.background });
        }
        // 枠は外側の端に合わせる (MathDrawing::Rect の rule)。
        if (bt > 0.0f) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, outer_top, outer_w, bt, Side::Top, own.dashed[0], border_color });
        }
        if (bb > 0.0f) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, bottom, outer_w, bb, Side::Bottom, own.dashed[2], border_color });
        }
        if (bl > 0.0f) {
            out.items.emplace_back(MathDrawing::Rect{ own.margin_l, outer_top, bl, outer_h, Side::Left, own.dashed[3], border_color });
        }
        if (br > 0.0f) {
            out.items.emplace_back(MathDrawing::Rect{ cb_x + pad_w, outer_top, br, outer_h, Side::Right, own.dashed[1], border_color });
        }
        AppendItems(out, std::move(content), edge_l + AlignOffset(inh.align, cw - content.w), -va);
    }

    // 絶対位置の子。位置指定した要素なら自分の詰め物の箱、そうでなければ祖先の箱の幅を基準に、自分の内容の左上から置く。
    const bool positioned = own.position != KPosition::Static;
    const float cb_w = own.padding_l + cw + own.padding_r;
    for (const uint32_t a : absolutes) {
        const auto& an = doc_.nodes[a];
        const std::optional<float> abs_cb = positioned ? std::optional{ cb_w } : ctx.pos_cb_w;
        if (an.name == "svg") {
            const auto [si, so] = Compute(a, inh);
            float w = so.width && !so.width->pct ? so.width->v : abs_cb.value_or(0.0f) * (so.width ? so.width->v : 1.0f);
            if (!abs_cb && !(so.width && !so.width->pct)) {
                out.pct = true;
            }
            // height: inherit。親の高さが auto なら属性の高さ。
            const std::optional<float> h = own.height ? std::optional{ own.border_box ? *own.height - bt - bb : *own.height } : std::nullopt;
            Svg(a, si, positioned ? cb_x : edge_l, top, w, h, out);
            continue;
        }
        const KOwn ao = Compute(a, inh).own;
        const auto resolve = [&](const std::optional<KLen>& v) -> std::optional<float> {
            if (!v) {
                return std::nullopt;
            }
            return v->pct ? std::optional{ v->v * abs_cb.value_or(0.0f) } : std::optional{ v->v };
        };
        const bool inner = HasClass(Classes(a), "katex-inner");
        KCtx actx{ abs_cb, abs_cb };
        if (ao.width && ao.width->pct && !abs_cb) {
            out.pct = true;
        }
        KBox box = Element(a, inh, actx, !inner);
        if (inner) {
            // \rlap などの中身。ベースラインをそろえ、llap は右端、clap は中央を 0 に置く。
            float x = edge_l;
            if (HasClass(c, "llap")) {
                x -= box.w;
            }
            else if (HasClass(c, "clap")) {
                x -= box.w / 2;
            }
            AppendItems(out, std::move(box), x, 0.0f);
            continue;
        }
        float x = cb_x;
        if (const auto left = resolve(ao.left)) {
            x = cb_x + *left;
        }
        else if (const auto right = resolve(ao.right)) {
            x = cb_x + cb_w - box.w - *right;
        }
        float y = top + box.asc; // 箱の上端を内容の上端に
        if (const auto b = resolve(ao.bottom)) {
            y = bottom - box.desc - *b;
        }
        AppendItems(out, std::move(box), x, y);
    }

    // 相対位置。箱は動かさず、描く物だけをずらす。
    if (own.position == KPosition::Relative) {
        float dx = 0.0f, dy = 0.0f;
        if (own.left && !own.left->pct) {
            dx = own.left->v;
        }
        else if (own.right && !own.right->pct) {
            dx = -own.right->v;
        }
        if (own.top && !own.top->pct) {
            dy = own.top->v;
        }
        else if (own.bottom && !own.bottom->pct) {
            dy = -own.bottom->v;
        }
        TranslateItems(out.items, dx, dy);
    }
    if (own.reflect) {
        for (auto& item : out.items) {
            if (auto* g = std::get_if<MathDrawing::Glyphs>(&item)) {
                g->x = out.w - g->x - RunWidth(*g);
                g->mirror = !g->mirror;
            }
        }
    }
    return out;
}

std::optional<MathDrawing> KatexLayout::Run(float font_size)
{
    uint32_t html = kNoNode;
    for (uint32_t i = 0; i < doc_.nodes.size(); ++i) {
        if (HasClass(Classes(i), "katex-html")) {
            html = i;
            break;
        }
    }
    if (html == kNoNode) {
        return std::nullopt;
    }
    KInherit root;
    root.font_size = font_size * 1.21f;
    KBox body;
    std::vector<uint32_t> tags;
    for (const uint32_t c : doc_.nodes[html].children) {
        if (HasClass(Classes(c), "katex-tag")) {
            tags.push_back(c);
            continue;
        }
        if (doc_.nodes[c].name.empty()) {
            Text(doc_.nodes[c].text, root, body);
            continue;
        }
        AppendInline(body, Element(c, root, KCtx{}));
    }
    // 式番号は本体の右に 1em 空けて置く。
    for (const uint32_t t : tags) {
        AppendInline(body, Element(t, root, KCtx{}), root.font_size);
    }
    if (failed_) {
        return std::nullopt;
    }
    MergeGlyphRuns(body.items);
    return MathDrawing{ .width = body.w, .height = body.asc, .depth = body.desc, .items = std::move(body.items) };
}

} // namespace

struct KatexAssets::Impl {
    ComPtr<IDWriteFactory5> dw;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    std::array<std::span<const std::byte>, std::size(kKatexFontFiles)> woff2;
    // 使う書体だけを初めて使うときに展開する (数式の文書でも使うのは 20 個のうち数個)。
    std::array<ComPtr<IDWriteFontFile>, std::size(kKatexFontFiles)> files;
    std::wstring locale;
    std::mutex mutex;
    std::array<std::array<ComPtr<IDWriteFontFace>, 4>, std::size(kKatexFontFiles)> faces;
    std::unordered_map<uint64_t, ComPtr<IDWriteFontFace>> fallback_faces;
    // KaTeX の path は決まった形 (根号・矢印・括弧) の組み合わせなので、種類は数十に収まる。
    std::unordered_map<std::string, std::shared_ptr<const MathDrawing::Shape>, StringTransparentHash, std::equal_to<>> shapes;

    ~Impl()
    {
        if (dw && loader) {
            dw->UnregisterFontFileLoader(loader.Get());
        }
    }
};

KatexAssets::KatexAssets(IDWriteFactory* dw, std::span<const std::span<const std::byte>> woff2, std::wstring locale) : impl_(std::make_unique<Impl>())
{
    auto& m = *impl_;
    m.locale = std::move(locale);
    if (!dw || woff2.size() != std::size(kKatexFontFiles) || FAILED(dw->QueryInterface(IID_PPV_ARGS(&m.dw))) ||
        FAILED(m.dw->CreateInMemoryFontFileLoader(&m.loader))) {
        return;
    }
    if (FAILED(m.dw->RegisterFontFileLoader(m.loader.Get()))) {
        m.loader.Reset();
        return;
    }
    std::ranges::copy(woff2, m.woff2.begin());
    ok_ = true;
}

KatexAssets::~KatexAssets() = default;

IDWriteFontFace* KatexAssets::Face(size_t file, uint32_t simulations)
{
    auto& m = *impl_;
    if (!ok_ || file >= m.files.size() || simulations > 3) {
        return nullptr;
    }
    const std::lock_guard lock(m.mutex);
    auto& face = m.faces[file][simulations];
    if (face) {
        return face.Get();
    }
    if (!m.files[file]) {
        // 断片は ReleaseFileFragment までしか使えないので、持ち主を渡さずに DirectWrite に写させてから手放す。ストリームの中身は
        // ここで消えるので、残るのは写しだけになる。
        ComPtr<IDWriteFontFileStream> stream;
        UINT64 size = 0;
        const void* data = nullptr;
        void* context = nullptr;
        const auto woff2 = m.woff2[file];
        if (FAILED(m.dw->UnpackFontFile(DWRITE_CONTAINER_TYPE_WOFF2, woff2.data(), static_cast<UINT32>(woff2.size()), &stream)) ||
            FAILED(stream->GetFileSize(&size)) || FAILED(stream->ReadFileFragment(&data, 0, size, &context))) {
            return nullptr;
        }
        const HRESULT hr = m.loader->CreateInMemoryFontFileReference(m.dw.Get(), data, static_cast<UINT32>(size), nullptr, &m.files[file]);
        stream->ReleaseFileFragment(context);
        if (FAILED(hr)) {
            return nullptr;
        }
    }
    m.dw->CreateFontFace(DWRITE_FONT_FACE_TYPE_TRUETYPE, 1, m.files[file].GetAddressOf(), 0, static_cast<DWRITE_FONT_SIMULATIONS>(simulations), &face);
    return face.Get();
}

IDWriteFontFace* KatexAssets::Fallback(uint32_t cp, bool bold, bool italic)
{
    auto& m = *impl_;
    if (!ok_) {
        return nullptr;
    }
    const uint64_t key = (static_cast<uint64_t>(cp) << 2) | (bold ? 1u : 0u) | (italic ? 2u : 0u);
    const std::lock_guard lock(m.mutex);
    if (const auto it = m.fallback_faces.find(key); it != m.fallback_faces.end()) {
        return it->second.Get();
    }
    ComPtr<IDWriteFontFace> face;
    if (const auto font = MapSystemFallback(m.dw.Get(), cp, kDefaultFamily.data(), bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                            italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, m.locale.c_str())) {
        font->CreateFontFace(&face);
    }
    return m.fallback_faces.emplace(key, std::move(face)).first->second.Get();
}

std::shared_ptr<const MathDrawing::Shape> KatexAssets::Shape(std::string_view d)
{
    auto& m = *impl_;
    const std::lock_guard lock(m.mutex);
    if (const auto it = m.shapes.find(d); it != m.shapes.end()) {
        return it->second;
    }
    auto shape = std::make_shared<const MathDrawing::Shape>(MathDrawing::Shape{ .d = std::string{ d } });
    m.shapes.emplace(shape->d, shape);
    return shape;
}

std::optional<MathDrawing> LayoutKatexHtml(std::string_view html, float font_size, KatexAssets& assets)
{
    XmlDoc doc;
    if (!assets.ok() || !ParseXml(html, doc)) {
        return std::nullopt;
    }
    return KatexLayout(doc, assets).Run(font_size);
}

namespace {

void PaintPath(ID2D1RenderTarget* rt, ID2D1PathGeometry* geometry, const std::array<float, 6>& transform, const D2D1_RECT_F& clip, float stroke,
               const D2D1::Matrix3x2F& box_to_target, ID2D1Brush* brush)
{
    rt->SetTransform(box_to_target);
    rt->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTransform(ToD2D(transform) * box_to_target);
    if (stroke > 0.0f) {
        rt->DrawGeometry(geometry, brush, stroke);
    }
    else {
        rt->FillGeometry(geometry, brush);
    }
    rt->SetTransform(box_to_target);
    rt->PopAxisAlignedClip();
}

} // namespace

struct MathMaskCache::Impl {
    // 箱の左上を原点にした形。数式の中の箱の位置は含めないので、同じ形を同じ大きさで使う数式の間で共有する。
    struct Key {
        // 数式を捨てると形も消えうる。アドレスが別の形に使い回されないよう、キーが持つ。
        std::shared_ptr<const MathDrawing::Shape> shape;
        std::array<float, 6> transform{};
        float width = 0.0f;
        float height = 0.0f;
        float stroke = 0.0f;
        float scale_x = 0.0f;
        float scale_y = 0.0f;

        bool operator==(const Key&) const = default;
    };
    struct Entry {
        Key key;
        // 作れなかった形は null のまま残し、毎フレーム作り直さない (呼び出し側が形を塗る)。
        ComPtr<ID2D1Bitmap1> bitmap;
        UINT width = 0;
        UINT height = 0;
        uint64_t last_frame = 0;

        // 小さな A8 の描画先でも 1 枚ごとに一定の private が増えるので、下限を付けて数える。
        size_t Bytes() const noexcept
        {
            return bitmap ? std::max<size_t>(static_cast<size_t>(width) * height, 14 * 1024) : 0;
        }
    };

    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1SolidColorBrush> opaque;
    std::unordered_map<uint64_t, Entry> entries;
    size_t bytes = 0;
    uint64_t frame = 0;

    // Key は shared_ptr を含みバイト列のまま渡せないので、形のアドレスを seed にして値の部分だけを並べる。
    static uint64_t Hash(const Key& key) noexcept
    {
        const auto& t = key.transform;
        const std::array<float, 11> v{ t[0], t[1], t[2], t[3], t[4], t[5], key.width, key.height, key.stroke, key.scale_x, key.scale_y };
        return rapidhash_withSeed(v.data(), sizeof(v), std::bit_cast<uintptr_t>(key.shape.get()));
    }

    bool EnsureContext()
    {
        if (dc) {
            return true;
        }
        if (!device || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)) ||
            FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &opaque))) {
            dc.Reset();
            return false;
        }
        dc->SetDpi(DEFAULT_DPI, DEFAULT_DPI);
        return true;
    }

    // 装置の画素を 1 単位として形を塗る。
    Entry Make(const Key& key, ID2D1PathGeometry* geometry)
    {
        Entry e{ .key = key,
                 .width = static_cast<UINT>(std::ceil(key.width * key.scale_x)),
                 .height = static_cast<UINT>(std::ceil(key.height * key.scale_y)) };
        if (e.width == 0 || e.height == 0 || !EnsureContext() || std::max(e.width, e.height) > dc->GetMaximumBitmapSize()) {
            return e;
        }
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> bitmap;
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(e.width, e.height), nullptr, 0, &props, &bitmap))) {
            return e;
        }
        dc->SetTarget(bitmap.Get());
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        PaintPath(dc.Get(), geometry, key.transform, D2D1::RectF(0.0f, 0.0f, key.width, key.height), key.stroke,
                  D2D1::Matrix3x2F::Scale(key.scale_x, key.scale_y), opaque.Get());
        const HRESULT hr = dc->EndDraw();
        dc->SetTarget(nullptr);
        if (SUCCEEDED(hr)) {
            e.bitmap = std::move(bitmap);
        }
        return e;
    }
};

MathMaskCache::MathMaskCache() : impl_(std::make_unique<Impl>())
{}
MathMaskCache::~MathMaskCache() = default;

void MathMaskCache::Reset(ID2D1Device* device) noexcept
{
    auto& m = *impl_;
    m.entries.clear();
    m.bytes = 0;
    m.dc.Reset();
    m.opaque.Reset();
    m.device = device;
}

void MathMaskCache::EndFrame(size_t budget_bytes)
{
    auto& m = *impl_;
    if (m.bytes > budget_bytes) {
        std::vector<std::pair<uint64_t, uint64_t>> stale;
        for (const auto& [hash, e] : m.entries) {
            if (e.last_frame != m.frame) {
                stale.emplace_back(e.last_frame, hash);
            }
        }
        std::ranges::sort(stale);
        for (const auto& [frame, hash] : stale) {
            if (m.bytes <= budget_bytes) {
                break;
            }
            const auto it = m.entries.find(hash);
            m.bytes -= it->second.Bytes();
            m.entries.erase(it);
        }
    }
    ++m.frame;
}

bool MathMaskCache::Fill(ID2D1RenderTarget* rt, const MathDrawing::Path& path, ID2D1PathGeometry* geometry, float left, float top, float scale_x,
                         float scale_y, ID2D1Brush* brush)
{
    auto& m = *impl_;
    if (!m.device || !(scale_x > 0.0f) || !(scale_y > 0.0f)) {
        return false;
    }
    const auto& t = path.transform;
    const auto& c = path.clip;
    const Impl::Key key{
        .shape = path.shape,
        .transform = { t[0], t[1], t[2], t[3], t[4] - c[0], t[5] - c[1] },
        .width = c[2] - c[0],
        .height = c[3] - c[1],
        .stroke = path.stroke,
        .scale_x = scale_x,
        .scale_y = scale_y,
    };
    auto& entry = m.entries[Impl::Hash(key)];
    if (entry.key != key) {
        m.bytes -= entry.Bytes();
        entry = m.Make(key, geometry);
        m.bytes += entry.Bytes();
    }
    entry.last_frame = m.frame;
    if (!entry.bitmap) {
        return false;
    }
    const auto w = static_cast<float>(entry.width);
    const auto h = static_cast<float>(entry.height);
    const D2D1_RECT_F dest = D2D1::RectF(left, top, left + w / scale_x, top + h / scale_y);
    const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, w, h);
    // FillOpacityMask は ALIASED のときしか描かない。
    const D2D1_ANTIALIAS_MODE mode = rt->GetAntialiasMode();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    rt->FillOpacityMask(entry.bitmap.Get(), brush, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dest, &src);
    rt->SetAntialiasMode(mode);
    return true;
}

size_t MathMaskCache::Count() const noexcept
{
    return impl_->entries.size();
}

size_t MathMaskCache::Bytes() const noexcept
{
    return impl_->bytes;
}

void DrawMath(ID2D1RenderTarget* rt, const MathDrawing& math, float x, float y, ID2D1Brush* brush, MathMaskCache* masks)
{
    D2D1::Matrix3x2F base;
    rt->GetTransform(&base);
    ComPtr<ID2D1Factory> factory;
    rt->GetFactory(&factory);
    // 装置の画素に合わせる。描く先の変換は拡大と平行移動だけ (図とインライン数式の縮小) とみなす。
    const D2D1::Matrix3x2F device = DeviceTransform(rt);
    const float scale_x = device._11, scale_y = device._22;
    const float offset_x = device._31, offset_y = device._32;
    const auto snap_x = [&](float v) { return scale_x > 0.0f ? (std::round(v * scale_x + offset_x) - offset_x) / scale_x : v; };
    const auto snap_y = [&](float v) { return scale_y > 0.0f ? (std::round(v * scale_y + offset_y) - offset_y) / scale_y : v; };
    // 罫線の太さ。Chrome の border と同じく CSS px に切り捨て、1px 未満は 1px にする (分数の線 0.04em は DPR 1.5 で 1.5 画素)。
    const auto thickness = [](float v) { return v < 1.0f ? 1.0f : std::floor(v + 1e-3f); };
    // 色を指定した部分のブラシ。色の無い数式では作らない。
    ComPtr<ID2D1SolidColorBrush> colored;
    const auto brush_for = [&](const MathDrawing::Color& color) -> ID2D1Brush* {
        if (!color) {
            return brush;
        }
        const D2D1::ColorF c(*color >> 8, static_cast<float>(*color & 0xFF) / 255.0f);
        if (!colored && FAILED(rt->CreateSolidColorBrush(c, &colored))) {
            return brush;
        }
        colored->SetColor(c);
        colored->SetOpacity(brush->GetOpacity());
        return colored.Get();
    };
    // 色の指定の無い単色のグリフ (絵文字でないもの) は、書体と大きさごとに 1 つの run にまとめる。
    thread_local GlyphRunMerger merger;
    for (const auto& item : math.items) {
        const auto* g = std::get_if<MathDrawing::Glyphs>(&item);
        // 色を指定した部分 (\colorbox の背景など) や絵文字との重なりの順を保つ。
        if ((g && g->color_font) || std::visit([](const auto& it) noexcept { return it.color.has_value(); }, item)) {
            merger.Flush(rt);
        }
        if (g) {
            // ベースラインは装置の画素に合わせ、横は合わせない (Chrome と同じ。横も合わせると Chrome の絵から離れた)。
            const float gy = snap_y(y + g->y);
            const DWRITE_GLYPH_RUN run{
                .fontFace = g->face.Get(),
                .fontEmSize = g->size,
                .glyphCount = static_cast<UINT32>(g->glyphs.size()),
                .glyphIndices = g->glyphs.data(),
                .glyphAdvances = g->advances.data(),
            };
            if (!g->color && !g->mirror && !g->color_font) {
                merger.Add(x + g->x, gy, run, brush, DWRITE_MEASURING_MODE_NATURAL);
                continue;
            }
            if (g->mirror) {
                rt->SetTransform(D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(x + g->x + RunWidth(*g) / 2, gy)) * base);
            }
            const D2D1_POINT_2F origin = D2D1::Point2F(x + g->x, gy);
            ID2D1Brush* const fill = brush_for(g->color);
            // 絵文字は本文と同じくフォントの色で描く。層の無い字形 (国旗の地域指示子など) は単色。
            if (!g->color_font || !DrawColorGlyphRun(rt, origin, DWRITE_MEASURING_MODE_NATURAL, run, nullptr, fill)) {
                rt->DrawGlyphRun(origin, &run, fill, DWRITE_MEASURING_MODE_NATURAL);
            }
            if (g->mirror) {
                rt->SetTransform(base);
            }
        }
        else if (const auto* r = std::get_if<MathDrawing::Rect>(&item)) {
            using Side = MathDrawing::Rect::Side;
            float left = snap_x(x + r->x), right = snap_x(x + r->x + r->w);
            float top = snap_y(y + r->y), bottom = snap_y(y + r->y + r->h);
            switch (r->side) {
            case Side::Top:
                bottom = top + thickness(r->h);
                break;
            case Side::Bottom:
                top = bottom - thickness(r->h);
                break;
            case Side::Left:
                right = left + thickness(r->w);
                break;
            case Side::Right:
                left = right - thickness(r->w);
                break;
            case Side::Fill:
                break;
            }
            if (right <= left || bottom <= top) {
                continue;
            }
            ID2D1Brush* const rect_brush = brush_for(r->color);
            if (!r->dashed) {
                rt->FillRectangle(D2D1::RectF(left, top, right, bottom), rect_brush);
                continue;
            }
            // Chrome の破線に近い、太さの 3 倍の線と隙間。
            const bool horizontal = right - left >= bottom - top;
            const float t = horizontal ? bottom - top : right - left;
            const float len = horizontal ? right - left : bottom - top;
            for (float p = 0.0f; p < len; p += t * 6) {
                const float e = std::min(len, p + t * 3);
                rt->FillRectangle(horizontal ? D2D1::RectF(left + p, top, left + e, bottom) : D2D1::RectF(left, top + p, right, top + e), rect_brush);
            }
        }
        else if (const auto* p = std::get_if<MathDrawing::Path>(&item)) {
            const auto& shape = *p->shape;
            ComPtr<ID2D1PathGeometry> geometry = shape.geometry;
            // 形は作ったファクトリの描画先でしか描けない
            if (shape.factory != factory) {
                geometry = BuildPathGeometry(factory.Get(), shape.d);
                if (geometry) {
                    shape.factory = factory;
                    shape.geometry = geometry;
                }
            }
            if (!geometry) {
                continue;
            }
            // SVG の箱は Chrome と同じく左上を装置の画素に合わせる (\xlongequal の線が 0.7 画素ずれた)。
            const float left = snap_x(x + p->clip[0]);
            const float top = snap_y(y + p->clip[1]);
            ID2D1Brush* const path_brush = brush_for(p->color);
            if (masks && masks->Fill(rt, *p, geometry.Get(), left, top, scale_x, scale_y, path_brush)) {
                continue;
            }
            PaintPath(rt, geometry.Get(), p->transform, D2D1::RectF(p->clip[0], p->clip[1], p->clip[2], p->clip[3]), p->stroke,
                      D2D1::Matrix3x2F::Translation(left - p->clip[0], top - p->clip[1]) * base, path_brush);
            rt->SetTransform(base);
        }
    }
    merger.Flush(rt);
}

std::vector<std::wstring> ResolveFontFamilies(IDWriteFontCollection* fonts, std::wstring_view css_family)
{
    std::vector<std::wstring> out;
    const auto add = [&out](std::wstring_view name) {
        if (std::ranges::find(out, name) == out.end()) {
            out.emplace_back(name);
        }
    };
    while (!css_family.empty()) {
        const auto comma = css_family.find(L',');
        const std::wstring_view name = Unquote(Trim(css_family.substr(0, comma)));
        css_family = comma == std::wstring_view::npos ? std::wstring_view{} : css_family.substr(comma + 1);
        if (name.empty()) {
            continue;
        }
        // CSS の総称名は大文字小文字を区別しない。
        if (ascii_util::iequal(name, L"monospace")) {
            const auto mono = std::ranges::find_if(theme_palette::kMonospaceFontCandidates, [&](const wchar_t* f) { return HasFamily(fonts, f); });
            if (mono != std::end(theme_palette::kMonospaceFontCandidates)) {
                add(*mono);
            }
            continue;
        }
        const auto generic = std::ranges::find_if(kGenericFamilies, [name](const auto& g) {
            return std::ranges::equal(name, g.first, {}, ascii_util::ToLowerAscii);
        });
        if (generic != std::end(kGenericFamilies)) {
            add(generic->second);
        }
        else if (std::wstring candidate{ name }; HasFamily(fonts, candidate.c_str())) {
            add(candidate);
        }
    }
    return out;
}

DiagramTextMeasurer::DiagramTextMeasurer(IDWriteFactory* dw, std::wstring locale) : dw_(dw), locale_(std::move(locale))
{}

DiagramTextMeasurer::~DiagramTextMeasurer() = default;

DiagramTextMeasurer::FontEntry& DiagramTextMeasurer::Entry(const DiagramFont& font)
{
    key_.clear();
    AppendFontKey(key_, font);
    auto it = entries_.find(key_);
    if (it == entries_.end()) {
        it = entries_.emplace(key_, FontEntry{ .format = dw_ ? CreateDiagramFormat(dw_.Get(), font, locale_.c_str()) : nullptr }).first;
    }
    return it->second;
}

IDWriteTextFormat* DiagramTextMeasurer::Format(const DiagramFont& font)
{
    return Entry(font).format.Get();
}

float DiagramTextMeasurer::Width(std::wstring_view text, const DiagramFont& font)
{
    // 図の文字は数千種類なので、長く使っても膨らみ続けないよう上限で捨てる。
    constexpr size_t kMaxWidths = 20000;
    key_.clear();
    AppendFontKey(key_, font);
    key_.push_back(L'\0');
    key_.append(text);
    if (const auto it = widths_.find(key_); it != widths_.end()) {
        return it->second;
    }
    std::wstring key = std::move(key_);
    float width = 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    IDWriteTextFormat* format = text.empty() ? nullptr : Format(font);
    if (format && SUCCEEDED(dw_->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format, 1.0e6f, 1.0e6f, &layout))) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) {
            width = metrics.widthIncludingTrailingWhitespace;
        }
    }
    if (widths_.size() >= kMaxWidths) {
        widths_.clear();
    }
    widths_.emplace(std::move(key), width);
    return width;
}

std::pair<float, float> DiagramTextMeasurer::Extent(const DiagramFont& font)
{
    FontEntry& entry = Entry(font);
    if (!entry.extent) {
        entry.extent = std::pair{ font.size * 0.9f, font.size * 0.3f };
        ComPtr<IDWriteTextLayout> layout;
        DWRITE_LINE_METRICS line{};
        UINT32 lines = 0;
        if (entry.format && SUCCEEDED(dw_->CreateTextLayout(L"x", 1, entry.format.Get(), 1.0e6f, 1.0e6f, &layout)) &&
            SUCCEEDED(layout->GetLineMetrics(&line, 1, &lines)) && lines == 1) {
            entry.extent = std::pair{ line.baseline, line.height - line.baseline };
        }
    }
    return *entry.extent;
}

float DiagramTextMeasurer::XHeight(const DiagramFont& font)
{
    FontEntry& entry = Entry(font);
    if (!entry.x_height) {
        // 書体が読めなければ、よくある書体の値 (Segoe UI は 0.5em) にする。
        entry.x_height = font.size * 0.5f;
        ComPtr<IDWriteFontCollection> fonts;
        UINT32 index = 0;
        BOOL exists = FALSE;
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteFont> face;
        wchar_t name[LF_FACESIZE]{};
        if (entry.format && SUCCEEDED(entry.format->GetFontCollection(&fonts)) && fonts &&
            SUCCEEDED(entry.format->GetFontFamilyName(name, static_cast<UINT32>(std::size(name)))) &&
            SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists && SUCCEEDED(fonts->GetFontFamily(index, &family)) &&
            SUCCEEDED(family->GetFirstMatchingFont(entry.format->GetFontWeight(), entry.format->GetFontStretch(), entry.format->GetFontStyle(), &face))) {
            DWRITE_FONT_METRICS metrics{};
            face->GetMetrics(&metrics);
            if (metrics.designUnitsPerEm > 0) {
                entry.x_height = font.size * metrics.xHeight / metrics.designUnitsPerEm;
            }
        }
    }
    return *entry.x_height;
}

std::string DrawingToSvg(const mermaid_util::DiagramDrawing& drawing)
{
    std::string out;
    AppendSvgHead(out, drawing);
    // 文字の並びと数式で共通の <text の属性。この後に字体の属性と >本文</text> を続ける。
    const auto open_text = [&out](const mermaid_util::DrawingPlacement& at, std::string_view family) {
        out += "<text";
        AppendTransform(out, at.transform);
        AppendAttr(out, "x", at.x);
        AppendAttr(out, "y", at.y);
        AppendAttr(out, "font-family", family);
        AppendAttr(out, "font-size", at.font_size);
    };
    const auto fill = [&out](const mermaid_util::DrawingPlacement& at) {
        AppendAttr(out, "fill", FromRgb(at.rgb));
        AppendAttrUnlessInitial(out, "fill-opacity", at.alpha, 1.0);
        out += " xml:space=\"preserve\">";
    };
    for (const auto& layer : drawing.layers) {
        out += layer.shapes;
        for (const auto& t : layer.texts) {
            open_text(t.at, string_convert::WideToUtf8(drawing.Chars(t.family)));
            AppendAttrUnlessInitial(out, "font-weight", t.weight, 400.0);
            if (t.italic) {
                out += " font-style=\"italic\"";
            }
            if (t.decoration != 0) {
                constexpr std::string_view kLines[] = { "", "underline", "line-through", "underline line-through" };
                static_assert(std::size(kLines) == mermaid_util::kTextDecorationBits + 1);
                AppendAttr(out, "text-decoration", kLines[t.decoration & mermaid_util::kTextDecorationBits]);
            }
            fill(t.at);
            ascii_util::AppendHtmlEscaped(out, string_convert::WideToUtf8(drawing.Chars(t.text)));
            out += "</text>";
        }
        // 数式は Office や Inkscape で読めるよう、ラベルに書いたとおりの $$TeX$$ にする。書体は総称の読み替えと同じ本文の書体。
        for (const auto& m : layer.maths) {
            open_text(m.at, kDefaultFamilyUtf8);
            fill(m.at);
            out += "$$";
            ascii_util::AppendHtmlEscaped(out, m.tex);
            out += "$$</text>";
        }
    }
    out += "</svg>";
    return out;
}

std::optional<mermaid_util::DiagramDrawing> DrawingFromMermaidSvg(
    std::string_view svg, bool dark, DiagramTextMeasurer& measurer,
    std::span<const DiagramMathLabel> maths)
{
    XmlDoc doc;
    if (!ParseXml(svg, doc)) {
        return std::nullopt;
    }
    auto drawing = SvgResolver(doc, measurer, maths, dark).Run();
    if (drawing) {
        // 画面外の図もこのまま覚えるので、書き足しで伸ばした余りを持たない。
        mermaid_util::ShrinkToFit(*drawing);
    }
    return drawing;
}

ComPtr<ID2D1DeviceContext5> CreateRecordContext(ID2D1RenderTarget* target)
{
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> record;
    ComPtr<ID2D1DeviceContext5> out;
    if (target && SUCCEEDED(target->QueryInterface(IID_PPV_ARGS(&dc)))) {
        dc->GetDevice(&device);
        if (device && SUCCEEDED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &record))) {
            record.As(&out);
        }
    }
    return out;
}

namespace {

// dc の今の変換に重ねて、図の左上を原点とする CSS px で、背景から描く。BeginDraw と EndDraw の間で呼ぶ
bool DrawDiagram(
    ID2D1DeviceContext5* dc, IDWriteFactory* dw, IWICImagingFactory* wic, const mermaid_util::DiagramDrawing& drawing,
    const wchar_t* locale, const DiagramTextLayouts* texts)
{
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(drawing.background), &brush))) {
        return false;
    }
    D2D1::Matrix3x2F base;
    dc->GetTransform(&base);
    // 縮めて描くことがあるので、ClearType の色にじみを持ち込まない。
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, drawing.width, drawing.height), brush.Get());
    std::optional<DiagramTextLayouts> laid_out;
    if (!texts) {
        texts = &laid_out.emplace(LayoutDiagramTexts(dw, drawing, locale));
    }
    size_t run = 0;
    // 層の図形は <svg> の中身だけなので、どの層にも同じ頭と <defs> を付けて 1 枚の SVG にする。
    std::string svg;
    AppendSvgHead(svg, drawing);
    const size_t head_size = svg.size();
    bool ok = true;
    for (const auto& layer : drawing.layers) {
        if (!layer.shapes.empty()) {
            svg.resize(head_size);
            svg += layer.shapes;
            svg += "</svg>";
            const std::span bytes{ reinterpret_cast<const uint8_t*>(svg.data()), svg.size() };
            const auto stream = wic_util::CreateStreamOnMemory(wic, bytes);
            ComPtr<ID2D1SvgDocument> doc;
            if (!stream || FAILED(dc->CreateSvgDocument(stream.Get(), D2D1::SizeF(drawing.width, drawing.height), &doc))) {
                ok = false;
                break;
            }
            dc->SetTransform(base);
            dc->DrawSvgDocument(doc.Get());
        }
        for (const auto& t : layer.texts) {
            const auto* laid = run < texts->runs.size() ? &texts->runs[run] : nullptr;
            ++run;
            if (laid && laid->layout) {
                Place(dc, brush.Get(), base, t.at);
                DrawTextLayoutWithColorLayers(dc, D2D1::Point2F(t.at.x, t.at.y - laid->baseline), laid->layout.Get(), brush.Get());
            }
        }
        for (const auto& m : layer.maths) {
            Place(dc, brush.Get(), base, m.at);
            DrawMath(dc, *m.drawing, m.at.x, m.at.y, brush.Get());
        }
    }
    dc->SetTransform(base);
    return ok;
}

} // namespace

DiagramTextLayouts LayoutDiagramTexts(IDWriteFactory* dw, const mermaid_util::DiagramDrawing& drawing, const wchar_t* locale)
{
    DiagramTextLayouts out;
    if (!dw) {
        return out;
    }
    DiagramTextMeasurer formats(dw, locale);
    for (const auto& layer : drawing.layers) {
        for (const auto& t : layer.texts) {
            out.runs.push_back(LayoutRun(dw, formats, drawing, t));
        }
    }
    return out;
}

ComPtr<ID2D1CommandList> RecordDiagram(
    ID2D1DeviceContext5* record_dc, IDWriteFactory* dw, IWICImagingFactory* wic,
    const mermaid_util::DiagramDrawing& drawing, const wchar_t* locale, const DiagramTextLayouts* texts)
{
    ComPtr<ID2D1CommandList> commands;
    if (!record_dc || !dw || FAILED(record_dc->CreateCommandList(&commands))) {
        return nullptr;
    }
    record_dc->SetTarget(commands.Get());
    record_dc->BeginDraw();
    record_dc->SetTransform(D2D1::Matrix3x2F::Identity());
    const bool ok = DrawDiagram(record_dc, dw, wic, drawing, locale, texts);
    const HRESULT hr = record_dc->EndDraw();
    record_dc->SetTarget(nullptr);
    if (!ok || FAILED(hr) || FAILED(commands->Close())) {
        return nullptr;
    }
    return commands;
}

Microsoft::WRL::ComPtr<IWICBitmap> RasterizeDiagram(
    ID2D1Factory* d2d, IDWriteFactory* dw, IWICImagingFactory* wic,
    const mermaid_util::DiagramDrawing& drawing, mermaid_util::DiagramSize size, float dpr, const wchar_t* locale)
{
    const auto width = static_cast<UINT>(std::ceil(size.width * dpr));
    const auto height = static_cast<UINT>(std::ceil(size.height * dpr));
    if (!d2d || !dw || !wic || width == 0 || height == 0 || !(drawing.width > 0.0f && drawing.height > 0.0f)) {
        return nullptr;
    }
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap))) {
        return nullptr;
    }
    const float dpi = DEFAULT_DPI * dpr;
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1DeviceContext5> dc;
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt)) || FAILED(rt.As(&dc))) {
        return nullptr;
    }
    dc->BeginDraw();
    // 画素数は切り上げるので、先に面ごと背景で塗る。図の大きさの矩形 (DrawDiagram) だけでは、端数の乗る右端と下端の画素が
    // 半透明になる。記録するコマンドリストは範囲が無限になるので Clear しない。
    dc->Clear(D2D1::ColorF(drawing.background));
    dc->SetTransform(D2D1::Matrix3x2F::Scale(size.width / drawing.width, size.height / drawing.height));
    const bool ok = DrawDiagram(dc.Get(), dw, wic, drawing, locale, nullptr);
    if (FAILED(dc->EndDraw()) || !ok) {
        return nullptr;
    }
    return bitmap;
}
