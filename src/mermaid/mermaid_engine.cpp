#include "mermaid_engine.h"
#include "diagram_raster.h"
#include "string_convert.h"
#include "task_scheduler.h"
#include "utility.h"
#include <windows.h>
#include <quickjs.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>

using namespace std::literals;

namespace {

// QuickJS に使わせる C スタックの上限。KaTeX は入れ子が深いほど C スタックを使い、512KB (スタックが 1MB だった頃の半分) では
// 分数 3 段・行列 2 段までしか描けなかった。4MB で分数 38 段・行列 28 段。mermaid は入れ子を 100 段で止め (maxDepth)、
// 上限いっぱいの subgraph と mindmap も 4MB に収まる。
// スレッドのスタックは 8MB にしてある (CMakeLists.txt の /STACK)。使ったスタックはスレッドが終わるまでコミットされたまま
// なので、上限まで使う式を描いたワーカーは 1 本あたり 4MB 残る。
constexpr size_t kJsStackBytes = 4 * 1024 * 1024;
// JS の中から呼ぶ測定器の DirectWrite に残す分。JS を出た後の配置 (LayoutKatexHtml の再帰) は JS が使う量より
// ずっと少ないので、JS の上限が配置の深さも抑える。
constexpr size_t kNativeStackBytes = 512 * 1024;

// このスレッドで JS に使わせるスタック。スタックの小さいスレッド (/STACK を付けずに組んだ exe など) でも本物の
// スタックオーバーフローにせず、描けない式・図として返させる。
size_t JsStackBudget() noexcept
{
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const size_t free_bytes = reinterpret_cast<ULONG_PTR>(&high) - low;
    // 0 は QuickJS では上限なしになるので渡さない。
    return std::clamp<size_t>(free_bytes > kNativeStackBytes ? free_bytes - kNativeStackBytes : 0, 1, kJsStackBytes);
}

// 壊れたコードで止まらずに確保し続けても、プロセスを道連れにしない。
constexpr size_t kJsMemoryBytes = 256 * 1024 * 1024;

// ランタイムごとの専用ヒープの確保。プロセスのヒープで捨てたランタイムは、2 個捨てても commit が 1 個分ほどしか戻らなかった
// ので、ランタイムを捨てた後に HeapDestroy でまとめて返す。usable_size には opaque が来ないので、確保の頭に大きさを書く
// (16 バイトで境界を保つ)。
constexpr size_t kJsHeapHeader = 16;

// HeapAlloc / HeapReAlloc の結果 base の頭に大きさを書き、使う側の先頭を返す。base が null なら null。
void* StampJsHeapSize(void* base, size_t size) noexcept
{
    if (!base) {
        return nullptr;
    }
    *static_cast<size_t*>(base) = size;
    return static_cast<std::byte*>(base) + kJsHeapHeader;
}

void* JsHeapAlloc(void* heap, size_t size, DWORD flags) noexcept
{
    return size > SIZE_MAX - kJsHeapHeader ? nullptr : StampJsHeapSize(HeapAlloc(heap, flags, size + kJsHeapHeader), size);
}

std::byte* JsHeapBase(void* ptr) noexcept
{
    return static_cast<std::byte*>(ptr) - kJsHeapHeader;
}

void* JsCalloc(void* heap, size_t count, size_t size) noexcept
{
    if (size != 0 && count > SIZE_MAX / size) {
        return nullptr;
    }
    return JsHeapAlloc(heap, count * size, HEAP_ZERO_MEMORY);
}

void* JsMalloc(void* heap, size_t size) noexcept
{
    return JsHeapAlloc(heap, size, 0);
}

void JsFree(void* heap, void* ptr) noexcept
{
    if (ptr) {
        HeapFree(heap, 0, JsHeapBase(ptr));
    }
}

void* JsRealloc(void* heap, void* ptr, size_t size) noexcept
{
    if (!ptr) {
        return JsMalloc(heap, size);
    }
    return size > SIZE_MAX - kJsHeapHeader ? nullptr : StampJsHeapSize(HeapReAlloc(heap, 0, JsHeapBase(ptr), size + kJsHeapHeader), size);
}

size_t JsUsableSize(const void* ptr) noexcept
{
    return ptr ? *reinterpret_cast<const size_t*>(static_cast<const std::byte*>(ptr) - kJsHeapHeader) : 0;
}

constexpr JSMallocFunctions kJsHeapFunctions{ JsCalloc, JsMalloc, JsFree, JsRealloc, JsUsableSize };

// 本文と同じ書体で組み、Segoe UI に無い文字はロケールで決まるフォントにする。mermaid は書体を theme の fontFamily で
// 受け取り、ラベルのコード (`...`) だけは総称の monospace で書く。
constexpr std::wstring_view kJaFonts = L"\"Segoe UI\", \"Yu Gothic UI\"";
constexpr std::wstring_view kZhHansFonts = L"\"Segoe UI\", \"Microsoft YaHei UI\"";
constexpr std::wstring_view kZhHantFonts = L"\"Segoe UI\", \"Microsoft JhengHei UI\"";
constexpr std::wstring_view kKoFonts = L"\"Segoe UI\", \"Malgun Gothic\"";

std::wstring_view FontsFor(std::wstring_view locale) noexcept
{
    if (locale == L"zh-cn"sv) {
        return kZhHansFonts;
    }
    if (locale == L"zh-tw"sv || locale == L"zh-hk"sv) {
        return kZhHantFonts;
    }
    if (locale == L"ko-kr"sv) {
        return kKoFonts;
    }
    return kJaFonts;
}

JSValue NewString(JSContext* ctx, std::wstring_view s)
{
    return JS_NewStringUTF16(ctx, reinterpret_cast<const uint16_t*>(s.data()), s.size());
}

// mermaid の文言は 2 行目から原文の抜き出しと位置の印 (^) が続き、1 行に畳む表示 (SanitizeErrorMessage) では読めないので、
// 位置と要約の 1 行目だけを使う。Error でない理由は、文字列ならそのまま使い、ほかは汎用の文言にする。
std::wstring ErrorText(JSContext* ctx, JSValueConst error)
{
    // message はオブジェクトからだけ引く (undefined などから引くと TypeError が残る)。
    JSValue message = JS_IsObject(error) ? JS_GetPropertyStr(ctx, error, "message") : JS_DupValue(ctx, error);
    size_t length = 0;
    const char* s = JS_IsString(message) ? JS_ToCStringLen(ctx, &length, message) : nullptr;
    const std::string_view text = s ? std::string_view{ s, length } : std::string_view{};
    std::wstring out = string_convert::Utf8ToWide(text.substr(0, text.find('\n')));
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, message);
    return out.empty() ? L"mermaid error"s : out;
}

} // namespace

struct MermaidContext {
    MermaidEngine* engine = nullptr;
    // 図を描く JS を動かす間だけ持つ。
    MermaidEngine::StaleWhen stale;
    // rt の確保はすべてここから取る (kJsHeapFunctions)。
    HANDLE heap = nullptr;
    JSRuntime* rt = nullptr;
    JSContext* ctx = nullptr;
    // mermaid を読んだら (code, dark, katexHtml) → SVG の Promise
    JSValue render = JS_UNDEFINED;
    // KaTeX を読んだら (tex) → HTML
    JSValue katex = JS_UNDEFINED;
    // 測定器が受け取る font の名前。測るたびに文字列から作らない。
    JSAtom family_atom = JS_ATOM_NULL;
    JSAtom size_atom = JS_ATOM_NULL;
    JSAtom weight_atom = JS_ATOM_NULL;
    // 最後に測った font.family (UTF-8) と、それを読み替えたもの。図の中ではほとんど変わらない。
    std::string family_utf8;
    std::wstring family;
    // 図を描くときに作る (数式だけのランタイムは測定器を使わない)。
    std::optional<DiagramTextMeasurer> measurer;
    // 描いている図のラベルの数式。数式の箱 (layoutMath) が足し、DrawingFromMermaidSvg が読む。
    std::vector<DiagramMathLabel> labels;
    // 中の状態が分からない (読み込めない・割り込みで止めた・確定しない Promise がある)。Release は使い回さずに捨てる。
    bool broken = false;

    bool Stopped() const noexcept
    {
        return engine->Stopped(stale);
    }

    MermaidContext() = default;
    MermaidContext(const MermaidContext&) = delete;
    MermaidContext& operator=(const MermaidContext&) = delete;
    // JS_FreeRuntime は省かない。省いても HeapDestroy で全部返り、捨てる時間も大きく減るが、公式資料が認めていない作りに頼ると
    // QuickJS-ng の更新のたびに中身を確かめ直すことになるので、公式資料が認めるまでは呼ぶほうを選んだ。
    ~MermaidContext()
    {
        if (ctx) {
            JS_FreeValue(ctx, render);
            JS_FreeValue(ctx, katex);
            for (const JSAtom atom : { family_atom, size_atom, weight_atom }) {
                JS_FreeAtom(ctx, atom);
            }
            JS_FreeContext(ctx);
        }
        if (rt) {
            JS_FreeRuntime(rt);
        }
        if (heap) {
            HeapDestroy(heap);
        }
    }
};

namespace {

// mermaid の measurer の style の bit (Style) と、下付き・上付きを測る大きさの比 (SMALLER)。
constexpr int32_t kStyleBold = 1;
constexpr int32_t kStyleItalic = 2;
constexpr int32_t kStyleMono = 4;
constexpr int32_t kStyleSubSup = 8 | 16;
constexpr double kSmaller = 1.2;

// measurer が受け取る font ({family, size, weight}) と style を図の文字の書式にする。SVG には太字を bold、コードを monospace、
// 下付き・上付きを 1.2 で割った大きさで書くので、描くときの書式と同じになる。読めなければ nullopt (例外が残る)。
std::optional<DiagramFont> FontArg(JSContext* ctx, MermaidContext& context, JSValueConst font, int32_t style)
{
    JSValue family = JS_GetProperty(ctx, font, context.family_atom);
    JSValue size = JS_GetProperty(ctx, font, context.size_atom);
    JSValue weight = JS_GetProperty(ctx, font, context.weight_atom);
    size_t length = 0;
    const char* f = JS_ToCStringLen(ctx, &length, family);
    double px = 0.0;
    double w = 400.0;
    const bool ok = f && JS_ToFloat64(ctx, &px, size) == 0 && JS_ToFloat64(ctx, &w, weight) == 0;
    if (f && std::string_view{ f, length } != context.family_utf8) {
        context.family_utf8.assign(f, length);
        context.family = string_convert::Utf8ToWide(context.family_utf8);
    }
    JS_FreeCString(ctx, f);
    for (const JSValue v : { family, size, weight }) {
        JS_FreeValue(ctx, v);
    }
    if (!ok) {
        return std::nullopt;
    }
    return DiagramFont{
        .family = (style & kStyleMono) ? L"monospace"sv : std::wstring_view{ context.family },
        .size = static_cast<float>((style & kStyleSubSup) ? px / kSmaller : px),
        .weight = static_cast<uint16_t>((style & kStyleBold) ? 700.0 : std::clamp(w, 1.0, 1000.0)),
        .italic = (style & kStyleItalic) != 0,
    };
}

// mermaid の measurer.width(text, font, style)。length 3 で登録するので、引数は 3 つそろって届く。
JSValue MeasureWidth(JSContext* ctx, JSValueConst, int, JSValueConst* argv)
{
    auto& context = *static_cast<MermaidContext*>(JS_GetContextOpaque(ctx));
    int32_t style = 0;
    if (JS_ToInt32(ctx, &style, argv[2]) < 0) {
        return JS_EXCEPTION;
    }
    const auto font = FontArg(ctx, context, argv[1], style);
    size_t length = 0;
    const uint16_t* text = font ? JS_ToCStringLenUTF16(ctx, &length, argv[0]) : nullptr;
    if (!text) {
        return JS_EXCEPTION;
    }
    const float width = context.measurer->Width({ reinterpret_cast<const wchar_t*>(text), length }, *font);
    JS_FreeCStringUTF16(ctx, text);
    return JS_NewFloat64(ctx, width);
}

// mermaid の measurer.metrics(font) → {ascent, descent, lineHeight}。行の高さはブラウザの normal と同じく上下の和。
JSValue MeasureMetrics(JSContext* ctx, JSValueConst, int, JSValueConst* argv)
{
    auto& context = *static_cast<MermaidContext*>(JS_GetContextOpaque(ctx));
    const auto font = FontArg(ctx, context, argv[0], 0);
    if (!font) {
        return JS_EXCEPTION;
    }
    const auto [ascent, descent] = context.measurer->Extent(*font);
    const char* names[]{ "ascent", "descent", "lineHeight" };
    JSValue values[]{ JS_NewFloat64(ctx, ascent), JS_NewFloat64(ctx, descent), JS_NewFloat64(ctx, ascent + descent) };
    return JS_NewObjectFromStr(ctx, 3, names, values);
}

// 数式の箱 (wrapper の box) から呼ぶ layoutMath(tex, html, size)。html は先に KaTeX で作っておいたもの。
// 描けた数式は [番号, 幅, ベースラインより上, 下] を返し、箱の中身には番号だけを書く (DrawingFromMermaidSvg が置き換える)。
// 描けなければ undefined で、mermaid は TeX をそのまま文字で書く。
JSValue MathLabel(JSContext* ctx, JSValueConst, int, JSValueConst* argv)
{
    auto& context = *static_cast<MermaidContext*>(JS_GetContextOpaque(ctx));
    size_t tex_length = 0;
    size_t html_length = 0;
    const char* tex = JS_ToCStringLen(ctx, &tex_length, argv[0]);
    const char* html = tex ? JS_ToCStringLen(ctx, &html_length, argv[1]) : nullptr;
    double size = 0.0;
    JSValue out = JS_EXCEPTION;
    if (html && JS_ToFloat64(ctx, &size, argv[2]) == 0) {
        out = JS_UNDEFINED;
        if (auto math = context.engine->LayoutHtml({ html, html_length }, static_cast<float>(size))) {
            out = JS_NewArray(ctx);
            const double values[]{ static_cast<double>(context.labels.size()), math->width, math->height, math->depth };
            for (uint32_t i = 0; i < std::size(values); ++i) {
                JS_SetPropertyUint32(ctx, out, i, JS_NewFloat64(ctx, values[i]));
            }
            context.labels.push_back({
                .tex = std::string{ tex, tex_length },
                .font_size = static_cast<float>(size),
                .drawing = std::move(math),
            });
        }
    }
    JS_FreeCString(ctx, html);
    JS_FreeCString(ctx, tex);
    return out;
}

// 描く前に最上位で呼ぶ katexHtml(tex)。ラベルの TeX の KaTeX の HTML を返し、描けない TeX は null。インライン数式と同じく
// 覚えた HTML を使い、無ければ KaTeX で作って覚える (テーマを切り替えて描き直すときは KaTeX を動かさない)。
JSValue LabelHtml(JSContext* ctx, JSValueConst, int, JSValueConst* argv)
{
    auto& context = *static_cast<MermaidContext*>(JS_GetContextOpaque(ctx));
    // KaTeX は描く前に読んでおく (RenderSvg)。読めなかったら TeX のまま書かせる。
    if (!JS_IsFunction(ctx, context.katex)) {
        return JS_NULL;
    }
    size_t length = 0;
    const char* tex = JS_ToCStringLen(ctx, &length, argv[0]);
    if (!tex) {
        return JS_EXCEPTION;
    }
    const auto html = context.engine->KatexHtml(context, { tex, length });
    JS_FreeCString(ctx, tex);
    if (!html) {
        // 止めたときは割り込みの例外をそのまま伝える。ほかの失敗は TeX のまま書かせる。
        return JS_HasException(ctx) ? JS_EXCEPTION : JS_NULL;
    }
    return *html ? JS_NewStringLen(ctx, (*html)->data(), (*html)->size()) : JS_NULL;
}

// JS が一定の命令を進めるごとに呼ばれ、1 を返すと止める。
int CheckCancel(JSContext*, void* context)
{
    return static_cast<const MermaidContext*>(context)->Stopped() ? 1 : 0;
}

// value (Promise ならその確定まで) を待つ。ジョブを全部流してから、値か、例外・拒否の理由を unexpected で返す。
// 割り込み (取り消し) はジョブの中で捕まえられずに JS_ExecutePendingJob から出てくるので、それも理由として返す。
// 割り込みで止めたときと、ジョブを流し切っても確定しない Promise が残ったとき (理由は undefined) は、JS が途中のまま
// (finally も走らない) なので、ランタイムに壊れた印を付ける。
std::expected<JSValue, JSValue> Await(MermaidContext& context, JSValue value)
{
    JSContext* ctx = context.ctx;
    if (JS_IsException(value)) {
        JSValue e = JS_GetException(ctx);
        context.broken |= JS_IsUncatchableError(e);
        return std::unexpected(e);
    }
    JSValue thrown = JS_UNDEFINED;
    bool threw = false;
    for (JSContext* job_ctx = nullptr; const int r = JS_ExecutePendingJob(context.rt, &job_ctx);) {
        if (r < 0) {
            JSValue e = JS_GetException(job_ctx);
            if (threw) {
                JS_FreeValue(ctx, e);
            }
            else {
                thrown = e;
                threw = true;
            }
        }
    }
    if (!JS_IsPromise(value) && !threw) {
        return value;
    }
    const JSPromiseStateEnum state = JS_IsPromise(value) ? JS_PromiseState(ctx, value) : JS_PROMISE_REJECTED;
    context.broken |= threw || state == JS_PROMISE_PENDING;
    std::expected<JSValue, JSValue> out = std::unexpected(JS_UNDEFINED);
    if (threw) {
        out = std::unexpected(thrown);
    }
    else if (state == JS_PROMISE_FULFILLED) {
        out = JS_PromiseResult(ctx, value);
    }
    else if (state == JS_PROMISE_REJECTED) {
        out = std::unexpected(JS_PromiseResult(ctx, value));
    }
    JS_FreeValue(ctx, value);
    return out;
}

// ビルド時にバイトコードにした大域のスクリプト (mermaid.min.js・katex.min.js) を読んで走らせる。
bool RunBytecode(MermaidContext& context, std::span<const std::byte> bytecode)
{
    if (bytecode.empty()) {
        return false;
    }
    JSContext* ctx = context.ctx;
    JSValue script = JS_ReadObject(ctx, reinterpret_cast<const uint8_t*>(bytecode.data()), bytecode.size(), JS_READ_OBJ_BYTECODE);
    if (JS_IsException(script)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return false;
    }
    auto settled = Await(context, JS_EvalFunction(ctx, script));
    JS_FreeValue(ctx, settled ? *settled : settled.error());
    return settled.has_value();
}

// mermaid を設定して拡張を登録し、描く関数を返す。(mermaid, measurer, layoutMath, katexHtml, fontFamily) → Promise<描く関数>。
// securityLevel strict: 図からの遷移先を http・https・mailto に限る (mendo はリンクを辿らない)。
// cssVariables false: 色を CSS 変数にせず値で書かせる (SVG の CSS を解かずに済む)。
// 図の大きさは mermaid が描いたまま (availableWidth を渡さない)。狭いときに向きを変えたり詰めたりせず、本文に収まらない図は
// 縮めて描き、拡大表示で見る。テーマは classic と classic-dark (GitHub と同じ mermaid 12 までの見た目)。
// ラベルの $$...$$ は数式の箱 (inline の拡張) で KaTeX で描く。KaTeX は JS のスタックを深く使い、mermaid の配置の奥 (box) で
// 動かすと mermaid の分だけ描ける入れ子の段数が減るので、ラベルと同じ区切りでコードから TeX を拾い、最上位で HTML にしてから
// 描かせる。mermaid が切り出した TeX が拾ったものと違えば (文字参照を解いたものなど)、その TeX も HTML にしてもう一度描く。
// HTML は次の図まで持ち続けないよう、描き終えたら捨てる。
constexpr std::string_view kWrapper = R"js(async (mermaid, measurer, layoutMath, katexHtml, fontFamily) => {
  mermaid.initialize({
    startOnLoad: false,
    securityLevel: 'strict',
    theme: 'classic',
    themeVariables: { fontFamily },
    measurer,
    output: { cssVariables: false },
  });
  const htmls = new Map();
  const missed = new Set();
  const box = (tex, request) => {
    if (!htmls.has(tex)) {
      missed.add(tex);
      return undefined;
    }
    const html = htmls.get(tex);
    const m = html === null ? undefined : layoutMath(tex, html, request.font.size);
    return m && { width: m[1], height: m[2] + m[3], baseline: m[2], node: { tag: 'g', attrs: { class: 'mendo-math', 'data-id': String(m[0]) } } };
  };
  await mermaid.registerPlugins([{ id: 'mendo-math', inline: [{ open: '$$', close: '$$', box }] }]);
  const draw = async (code, options) => {
    await mermaid.prepare(code, options);
    return mermaid.renderSync(code, options).svg;
  };
  const prepare = tex => {
    if (!htmls.has(tex)) {
      htmls.set(tex, katexHtml(tex));
    }
  };
  return async (code, dark) => {
    try {
      for (const m of code.matchAll(/\$\$(.+?)\$\$/g)) {
        prepare(m[1]);
      }
      const options = { config: { theme: dark ? 'classic-dark' : 'classic' } };
      const svg = await draw(code, options);
      if (missed.size === 0) {
        return svg;
      }
      missed.forEach(prepare);
      return await draw(code, options);
    } finally {
      htmls.clear();
      missed.clear();
    }
  };
})js";

} // namespace

MermaidEngine::MermaidEngine(std::span<const std::byte> mermaid, std::span<const std::byte> katex,
                             std::vector<std::span<const std::byte>> katex_fonts, IDWriteFactory* dw, std::wstring locale)
    : mermaid_bytecode_(mermaid), katex_bytecode_(katex), katex_fonts_(std::move(katex_fonts)), dw_(dw), locale_(std::move(locale))
{
}

MermaidEngine::~MermaidEngine() = default;

std::unique_ptr<MermaidContext> MermaidEngine::Acquire()
{
    {
        const std::lock_guard lock(mutex_);
        if (!idle_.empty()) {
            auto context = std::move(idle_.back());
            idle_.pop_back();
            // 前に別のスレッドで使ったランタイムでも、このスレッドのスタックで上限を測らせる。
            if (context->rt) {
                JS_UpdateStackTop(context->rt);
                JS_SetMaxStackSize(context->rt, JsStackBudget());
            }
            return context;
        }
    }
    auto context = std::make_unique<MermaidContext>();
    context->engine = this;
    return context;
}

// HTML を覚えた数式 (見出しと本文の同じ式・開き直した文書の式) は配置しか使わないので、ランタイムは JS を動かすときに作る。
bool MermaidEngine::EnsureRuntime(MermaidContext& context)
{
    if (context.ctx) {
        return true;
    }
    if (!context.rt) {
        // HEAP_NO_SERIALIZE は付けない (付けると LFH が効かない)。
        if (!context.heap && !(context.heap = HeapCreate(0, 0, 0))) {
            return false;
        }
        context.rt = JS_NewRuntime2(&kJsHeapFunctions, context.heap);
        if (!context.rt) {
            return false;
        }
        JS_SetMaxStackSize(context.rt, JsStackBudget());
        JS_SetMemoryLimit(context.rt, kJsMemoryBytes);
        JS_SetInterruptHandler(context.rt, CheckCancel, &context);
    }
    context.ctx = JS_NewContext(context.rt);
    if (!context.ctx) {
        return false;
    }
    JS_SetContextOpaque(context.ctx, &context);
    return true;
}

void MermaidEngine::Release(std::unique_ptr<MermaidContext> context)
{
    if (context->broken) {
        return;
    }
    const std::lock_guard lock(mutex_);
    idle_.push_back(std::move(context));
}

bool MermaidEngine::EnsureMermaid(MermaidContext& context)
{
    if (!EnsureRuntime(context)) {
        return false;
    }
    if (JS_IsFunction(context.ctx, context.render)) {
        return true;
    }
    // IIFE の mermaid.min.js は、globalThis の mermaid に入る。
    if (!RunBytecode(context, mermaid_bytecode_)) {
        return false;
    }
    JSContext* ctx = context.ctx;
    if (context.family_atom == JS_ATOM_NULL) {
        context.family_atom = JS_NewAtom(ctx, "family");
        context.size_atom = JS_NewAtom(ctx, "size");
        context.weight_atom = JS_NewAtom(ctx, "weight");
    }
    JSValue wrapper = JS_Eval(ctx, kWrapper.data(), kWrapper.size(), "mermaid-wrapper.js", JS_EVAL_TYPE_GLOBAL);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue args[5] = { JS_GetPropertyStr(ctx, global, "mermaid"), JS_NewObject(ctx), JS_NewCFunction(ctx, MathLabel, "layoutMath", 3),
                        JS_NewCFunction(ctx, LabelHtml, "katexHtml", 1), NewString(ctx, FontsFor(locale_)) };
    JS_FreeValue(ctx, global);
    JS_SetPropertyStr(ctx, args[1], "id", JS_NewString(ctx, "mendo"));
    JS_SetPropertyStr(ctx, args[1], "width", JS_NewCFunction(ctx, MeasureWidth, "width", 3));
    JS_SetPropertyStr(ctx, args[1], "metrics", JS_NewCFunction(ctx, MeasureMetrics, "metrics", 1));
    auto render = Await(context, JS_IsException(wrapper) ? JS_EXCEPTION : JS_Call(ctx, wrapper, JS_UNDEFINED, 5, args));
    for (JSValue& arg : args) {
        JS_FreeValue(ctx, arg);
    }
    JS_FreeValue(ctx, wrapper);
    if (!render || !JS_IsFunction(ctx, *render)) {
        JS_FreeValue(ctx, render ? *render : render.error());
        return false;
    }
    context.render = *render;
    return true;
}

bool MermaidEngine::EnsureKatex(MermaidContext& context)
{
    if (!EnsureRuntime(context)) {
        return false;
    }
    if (JS_IsFunction(context.ctx, context.katex)) {
        return true;
    }
    // UMD の katex.min.js は、最上位の this (globalThis) の katex に入る。
    if (!RunBytecode(context, katex_bytecode_)) {
        return false;
    }
    JSContext* ctx = context.ctx;
    // displayMode: $...$ も文中の $$...$$ も大きい形式で描く (分数が読みにくいので)。
    // trust は既定の false のまま (\href・\includegraphics・\htmlClass などを描かない)。
    // 描けない TeX (KaTeX の ParseError) は null。スタックやメモリが足りないなどのほかの例外は TeX の誤りではないので投げ直す。
    constexpr std::string_view kKatexWrapper = R"js(tex => {
  try {
    return katex.renderToString(tex, { throwOnError: true, displayMode: true, output: 'html' });
  } catch (e) {
    if (e instanceof katex.ParseError) {
      return null;
    }
    throw e;
  }
})js";
    context.katex = JS_Eval(ctx, kKatexWrapper.data(), kKatexWrapper.size(), "katex-wrapper.js", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsFunction(ctx, context.katex)) {
        JS_FreeValue(ctx, context.katex);
        JS_FreeValue(ctx, JS_GetException(ctx));
        context.katex = JS_UNDEFINED;
        return false;
    }
    return true;
}

KatexAssets* MermaidEngine::Assets()
{
    std::call_once(assets_created_, [&] { assets_ = std::make_unique<KatexAssets>(dw_, katex_fonts_, locale_); });
    return assets_->ok() ? assets_.get() : nullptr;
}

void MermaidEngine::Trim(TaskScheduler* scheduler, size_t keep)
{
    std::vector<std::unique_ptr<MermaidContext>> doomed;
    {
        const std::lock_guard lock(mutex_);
        if (idle_.size() <= keep) {
            return;
        }
        // Acquire は後ろから取るので、読んだライブラリの多いものを後ろへ寄せて残す。
        std::ranges::stable_sort(idle_, {}, [](const std::unique_ptr<MermaidContext>& c) {
            return c->ctx ? int{ JS_IsFunction(c->ctx, c->render) } + int{ JS_IsFunction(c->ctx, c->katex) } : 0;
        });
        const auto cut = idle_.end() - static_cast<ptrdiff_t>(keep);
        doomed.assign(std::make_move_iterator(idle_.begin()), std::make_move_iterator(cut));
        idle_.erase(idle_.begin(), cut);
    }
    if (scheduler) {
        DisposeOnWorker(*scheduler, std::move(doomed));
    }
}

size_t MermaidEngine::IdleRuntimes()
{
    const std::lock_guard lock(mutex_);
    return idle_.size();
}

std::shared_ptr<const MathDrawing> MermaidEngine::LayoutHtml(std::string_view html, float font_size)
{
    KatexAssets* assets = Assets();
    auto math = assets ? LayoutKatexHtml(html, font_size, *assets) : std::nullopt;
    return math ? std::make_shared<const MathDrawing>(std::move(*math)) : nullptr;
}

std::optional<std::shared_ptr<const std::string>> MermaidEngine::KatexHtml(MermaidContext& context, std::string_view tex)
{
    const uint64_t key = RapidHash(tex);
    if (auto known = FindHtml(key)) {
        return known;
    }
    if (!EnsureKatex(context)) {
        return std::nullopt;
    }
    JSContext* ctx = context.ctx;
    JSValue arg = JS_NewStringLen(ctx, tex.data(), tex.size());
    JSValue html = JS_Call(ctx, context.katex, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, arg);
    if (JS_IsException(html)) {
        // 止めた・スタックやメモリが足りなかった式は TeX の誤りではないので覚えない。止めたときは割り込みの例外を残す。
        if (!context.Stopped()) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        return std::nullopt;
    }
    if (JS_IsNull(html)) {
        StoreHtml(key, nullptr);
        return std::shared_ptr<const std::string>{};
    }
    std::optional<std::shared_ptr<const std::string>> out;
    size_t length = 0;
    if (const char* s = JS_ToCStringLen(ctx, &length, html)) {
        out = std::make_shared<const std::string>(s, length);
        JS_FreeCString(ctx, s);
        StoreHtml(key, *out);
    }
    JS_FreeValue(ctx, html);
    return out;
}

std::shared_ptr<const MathDrawing> MermaidEngine::LayoutMath(MermaidContext& context, std::string_view tex, float font_size)
{
    const auto html = KatexHtml(context, tex);
    if (!html) {
        // 止めた式の例外は、JS の外なのでここで捨てる。
        if (context.ctx && JS_HasException(context.ctx)) {
            JS_FreeValue(context.ctx, JS_GetException(context.ctx));
        }
        return nullptr;
    }
    return *html ? LayoutHtml(**html, font_size) : nullptr;
}

std::optional<std::shared_ptr<const std::string>> MermaidEngine::FindHtml(uint64_t key)
{
    const std::lock_guard lock(html_mutex_);
    const auto it = htmls_.find(key);
    return it == htmls_.end() ? std::nullopt : std::optional{ it->second };
}

void MermaidEngine::StoreHtml(uint64_t key, std::shared_ptr<const std::string> html)
{
    const size_t bytes = kHtmlEntryBytes + (html ? html->size() : 0);
    const std::lock_guard lock(html_mutex_);
    // 古い順を持たずに全部捨てる。上限は文書 1 つの数式が収まる大きさなので、超えるのは文書を渡り歩いた後。
    if (html_bytes_ + bytes > kMaxHtmlBytes) {
        htmls_.clear();
        html_bytes_ = 0;
    }
    if (htmls_.insert_or_assign(key, std::move(html)).second) {
        html_bytes_ += bytes;
    }
}

std::vector<std::shared_ptr<const MathDrawing>> MermaidEngine::RenderMaths(std::span<const MathSource> maths)
{
    std::vector<std::shared_ptr<const MathDrawing>> out(maths.size());
    if (Cancelled()) {
        return out;
    }
    auto context = Acquire();
    for (size_t i = 0; i < maths.size() && !Cancelled(); ++i) {
        out[i] = LayoutMath(*context, maths[i].tex, maths[i].font_size);
    }
    Release(std::move(context));
    return out;
}

MermaidOutcome MermaidEngine::Render(std::string_view code, bool dark, StaleWhen stale)
{
    using Status = MermaidOutcome::Status;
    // 割り込みはときどきしか届かず、短い図は届く前に描き終えるので、始める前にも確かめる。
    if (Stopped(stale)) {
        return { .status = Status::Cancelled };
    }
    auto context = Acquire();
    if (!context->measurer) {
        context->measurer.emplace(dw_, locale_);
    }
    MermaidOutcome out;
    if (auto svg = RenderSvg(*context, code, dark, stale); !svg) {
        out = std::move(svg.error());
    }
    else {
        auto drawing = DrawingFromMermaidSvg(*svg, dark, *context->measurer, context->labels);
        out.status = drawing ? Status::Drawn : Status::Unsupported;
        if (drawing) {
            out.drawing = std::move(*drawing);
        }
    }
    // 使い回すランタイムには、次の図のために空にして返す。
    context->labels.clear();
    Release(std::move(context));
    return out;
}

std::expected<std::string, MermaidOutcome> MermaidEngine::RenderSvg(MermaidContext& context, std::string_view code, bool dark, StaleWhen stale)
{
    using Status = MermaidOutcome::Status;
    if (!EnsureMermaid(context)) {
        context.broken = true;
        return std::unexpected(MermaidOutcome{});
    }
    JSContext* ctx = context.ctx;
    // ラベルの数式の KaTeX は描く前に読む。描いている JS の中で読むと、読み込みの確定を待つためにジョブを流してしまう。
    if (code.contains("$$")) {
        EnsureKatex(context);
    }
    JSValue args[2] = { JS_NewStringLen(ctx, code.data(), code.size()), JS_NewBool(ctx, dark) };
    // バイトコードの読み込み (EnsureMermaid) は止めない (途中で止めるとランタイムを使えなくなる)。
    context.stale = stale;
    auto svg = Await(context, JS_Call(ctx, context.render, JS_UNDEFINED, 2, args));
    const bool stopped = context.Stopped();
    context.stale = {};
    for (JSValue& arg : args) {
        JS_FreeValue(ctx, arg);
    }
    std::expected<std::string, MermaidOutcome> out = std::unexpected(MermaidOutcome{});
    if (!svg) {
        // 止めた図はコードの誤りではないので、エラーとして確定させない。描き終わらない図はエンジンの失敗にする。
        if (stopped) {
            out.error().status = Status::Cancelled;
        }
        else if (!context.broken) {
            out.error().error = ErrorText(ctx, svg.error());
        }
        JS_FreeValue(ctx, svg.error());
        return out;
    }
    size_t length = 0;
    if (const char* s = JS_ToCStringLen(ctx, &length, *svg)) {
        out = std::string{ s, length };
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, *svg);
    return out;
}
