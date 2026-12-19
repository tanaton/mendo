#pragma once
#include "mermaid_util.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class KatexAssets;
class TaskScheduler;
struct IDWriteFactory;
struct MathDrawing;
struct MermaidContext;

struct MermaidOutcome {
    enum class Status : uint8_t {
        Drawn,
        // コードの誤りなら error に mermaid の文言。エンジンを用意できない・描き終わらないときは error が空で、図のせいにしない。
        Error,
        Unsupported, // 描画命令にできない要素がある
        Cancelled,
    };
    Status status = Status::Error;
    mermaid_util::DiagramDrawing drawing;
    std::wstring error;
};

// mermaid と KaTeX を QuickJS-ng で動かす。図は mermaid の SVG を DrawingFromMermaidSvg で、数式は KaTeX の HTML を
// LayoutKatexHtml で描画命令にする。どのメソッドもどのスレッドからでも同時に呼べ、同時に動く数だけランタイムを作って使い回す。
// 各ランタイムは使うときにバイトコードを読む。
class MermaidEngine {
public:
    // mermaid と katex は mermaid.min.js と katex.min.js をビルドの時にコンパイルしたバイトコード (js_compile)、katex_fonts は
    // KaTeX の書体の woff2 (kKatexFontFiles の順)。どれもこのオブジェクトより長く生かす (埋め込みリソース)。
    // locale は本文のロケールで、日本語などのフォールバック先を決める。プロセスの間は変わらない (i18n::TextLocale)。
    MermaidEngine(std::span<const std::byte> mermaid, std::span<const std::byte> katex, std::vector<std::span<const std::byte>> katex_fonts,
                  IDWriteFactory* dw, std::wstring locale);
    ~MermaidEngine();
    MermaidEngine(const MermaidEngine&) = delete;
    MermaidEngine& operator=(const MermaidEngine&) = delete;

    // 描画命令は mermaid が描いた大きさのままで、本文の幅に依らない。幅に合わせて縮めるのは描くとき (DiagramRect・
    // FittedDiagramSize)。ラベルの $$...$$ は KaTeX で描く。mermaid の出力 (SVG) はテーマごとに違うので、テーマを切り替えると
    // JS で描き直す。
    // stale があれば、*generation が value から変わっていれば描かずに、描いている間に変われば割り込みで止めて Cancelled で
    // 返す (テーマ・位置が変わって古くなった表示用の描画に、ワーカーを使い続けない)。割り込みが届く前に描き終えた図は
    // そのまま返す。
    struct StaleWhen {
        const std::atomic<uint32_t>* generation = nullptr;
        uint32_t value = 0;

        bool Changed() const noexcept
        {
            return generation && generation->load(std::memory_order_relaxed) != value;
        }
    };
    MermaidOutcome Render(std::string_view code, bool dark, StaleWhen stale = {});

    struct MathSource {
        std::string_view tex;
        float font_size = 0.0f; // 数式を置く場所の文字の大きさ (CSS px)
    };
    // インライン数式をまとめて描く。同じ順で返し、KaTeX が描けない数式 (TeX の誤り) と取り消した後の数式は null。
    std::vector<std::shared_ptr<const MathDrawing>> RenderMaths(std::span<const MathSource> maths);
    // KaTeX の HTML を配置する。JS を動かさないので、mermaid の配置の途中 (ラベルの数式の箱) からも呼べる。
    std::shared_ptr<const MathDrawing> LayoutHtml(std::string_view html, float font_size);
    // tex の KaTeX の HTML。覚えていればそれを、無ければ context で KaTeX を動かして覚える。KaTeX が描けない TeX は null。
    // KaTeX を動かせないか、止めたかスタックやメモリが足りなかったときは nullopt で覚えない。止めたときの割り込みの例外は
    // context に残す (JS から呼んだら伝える)。
    // KaTeX は JS のスタックを深く使うので、mermaid の配置の途中では呼ばない。
    std::optional<std::shared_ptr<const std::string>> KatexHtml(MermaidContext& context, std::string_view tex);

    // 描画中のものを止め、以後の Render と RenderMaths を Cancelled・null で返す。終了時に、描き終わりを待つ前に呼ぶ。
    void Cancel() noexcept
    {
        cancel_.store(true, std::memory_order_relaxed);
    }
    bool Cancelled() const noexcept
    {
        return cancel_.load(std::memory_order_relaxed);
    }
    // 終了で取り消したか、描く図が古くなった。
    bool Stopped(const StaleWhen& stale) const noexcept
    {
        return Cancelled() || stale.Changed();
    }
    // 使っていないランタイムを keep 個まで捨てる。残すのは読んだライブラリの多いもので、捨てたものは次にバイトコードから
    // 作り直す。捨てる処理は全オブジェクトをたどって重いので、
    // scheduler があればその worker で行う。
    void Trim(TaskScheduler* scheduler = nullptr, size_t keep = 0);
    // 使っていないランタイムの数 (テスト用)。
    size_t IdleRuntimes();

private:
    // 数式 1 つを KaTeX の HTML にして配置する。
    std::shared_ptr<const MathDrawing> LayoutMath(MermaidContext& context, std::string_view tex, float font_size);
    std::unique_ptr<MermaidContext> Acquire();
    void Release(std::unique_ptr<MermaidContext> context);
    bool EnsureRuntime(MermaidContext& context);
    bool EnsureMermaid(MermaidContext& context);
    bool EnsureKatex(MermaidContext& context);
    KatexAssets* Assets();
    // ラベルの数式は context.labels に残る。
    std::expected<std::string, MermaidOutcome> RenderSvg(MermaidContext& context, std::string_view code, bool dark, StaleWhen stale);
    // 覚えていなければ nullopt。KaTeX が描けなかった TeX は null を覚えている。
    std::optional<std::shared_ptr<const std::string>> FindHtml(uint64_t key);
    void StoreHtml(uint64_t key, std::shared_ptr<const std::string> html);

    // KaTeX の HTML を覚える上限。溢れると全部捨てるので効かなくなる。2MB では根号や行列の多い式が約 840 個で溢れるので、
    // メモリは増えるが 4MB (同じ式で約 1700 個) を選んだ (選んだときはズームのたびにここから組み直していた)。
    static constexpr size_t kMaxHtmlBytes = 4u * 1024 * 1024;
    // 表の節・文字列の本体・共有の管理ブロックの見込み。描けない TeX (HTML なし) だけでも表が膨らみ続けないように数える。
    static constexpr size_t kHtmlEntryBytes = 128;

    std::span<const std::byte> mermaid_bytecode_;
    std::span<const std::byte> katex_bytecode_;
    std::vector<std::span<const std::byte>> katex_fonts_;
    IDWriteFactory* dw_;
    const std::wstring locale_;
    std::atomic<bool> cancel_{ false };
    std::once_flag assets_created_;
    std::unique_ptr<KatexAssets> assets_;
    std::mutex mutex_;
    std::vector<std::unique_ptr<MermaidContext>> idle_;
    // TeX のハッシュ → KaTeX の HTML (インライン数式と図のラベルの数式で共有)。KaTeX に渡すのは TeX だけで、文字の大きさは
    // 配置にしか使わないので、見出しと本文の同じ式や、文書を開き直したときは JS を走らせずに配置だけをやり直す
    // (根号や行列の多い 707 式で 650 → 32ms。BM_MathRender)。
    std::mutex html_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<const std::string>> htmls_;
    size_t html_bytes_ = 0;
};
