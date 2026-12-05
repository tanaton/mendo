#pragma once
#include "document.h"
#include "document_utils.h"
#include "file_io.h"
#include "file_watcher.h"
#include "layout_cache.h"
#include "worker_latch.h"
#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <windows.h>

// 同一ファイルのリロード判定。旧/新の UTF-8 テキストを比べてリロード方針と差分位置 (UTF-8 byte オフセット) を決める。

// 新旧コンテンツの最初の差分 UTF-8 byte 位置を返す。同一なら npos。
// 前提: 両テキストとも LF 正規化済み (old は DocumentData::raw、new は LoadFile 由来。issue #273)。
size_t FindFirstDifference(std::string_view old_text, std::string_view new_text) noexcept;

// 同一ファイルのリロード時に取るべき操作を示す。
enum class ReloadOp : uint8_t {
    NoChange,          // 差分なし。リロード不要。
    DeferPrefixShrink, // prefix-only shrink。truncate→rewrite の前半として defer。
    Replace,           // 再パースした文書に差し替え、差分位置へスクロールする。
    StillGrowing,      // 読み終えた後もファイルが伸びている (エディタの書き込み途中)。読み直す。
    Locked,            // 共有を許さずに書き込んでいる間で開けなかった (FileLoadError::Locked)。読み直す。
};

struct ReloadDecision {
    ReloadOp op;
    size_t diff_pos; // NoChange のとき std::string_view::npos、それ以外は差分開始位置。
};

// リロード方針を決める純粋関数。accept_prefix_shrink なら prefix shrink も defer せず Replace にする (defer の上限後)。
ReloadDecision AnalyzeReloadDiff(std::string_view old_text, std::string_view new_text, bool accept_prefix_shrink) noexcept;

struct Theme;
class TaskScheduler;

// LoadFile が返す UTF-8 ドキュメントテキスト (BOM 除去・LF 正規化済) + 元の UTF-8 バイト数 (BOM 込み)。
// byte_size はリロード時の二段階保存検出 (IsFileLargerThan) の参照用。
struct LoadedFileDoc {
    std::string text;
    size_t byte_size = 0;
};

// ファイルを ReadFile で string バッファへ直接読み込み、UTF-8 BOM を除去して LF に正規化して返す。
// Document とリロード diff はこの出力が LF-only であることを前提にする (issue #273)。
// stop_token は AsyncLoadCoordinator::LoadFileFn に合わせて受けるだけで、読み込みの途中では止めない。
std::expected<LoadedFileDoc, FileLoadError> LoadFile(const std::wstring& path, const std::stop_token& stop_token);

// 表示中のファイルを読み直すとき (開き直しを含む) に worker に渡す旧文書。原文はパース前の差分判定に、
// ノードはパース後に変わらなかったノードを数えるのに使う。空ならリロードとして扱わない。
struct ReloadBase {
    std::shared_ptr<const DocumentData> data;
    // prefix shrink も defer せずにパースする (defer の上限後)。
    bool accept_prefix_shrink = false;
    // 読み終えた後に伸びていても StillGrowing にせず、読めたところまでで差し替える (書き続けられているファイル)。
    bool accept_growing = false;
};

// 同一ファイルのリロードで、worker がパース前に差分判定まで済ませた結果。NoChange / DeferPrefixShrink /
// StillGrowing / Locked はパースせずに返す (doc は空)。ただし StillGrowing はパースの間に伸びたときも付ける。
struct ReloadCheck {
    // UI スレッドはファイルに触れない (ネットワーク上のファイルで止まる) ので、書き込み途中かは結果を出す直前に worker で確かめる。
    ReloadDecision decision{ ReloadOp::NoChange, std::string_view::npos };
    // 判定に使った旧文書。UI 側の文書がこれと同一のときだけ decision と ends を信用できる (同一ならパスも同じ)。
    // 弱参照なので、判定後に UI が文書を差し替えれば旧文書はその時点で解放される。
    std::weak_ptr<const DocumentData> base;
    // 旧文書のノードと比べて変わらなかった先頭と末尾のノード数 (Replace のとき)。大きな文書で UI を止めないよう worker で数える。
    // 数えられないのはパース中に UI が旧文書を手放したときだけなので、base が UI の文書と同一なら必ず数えてある。
    UnchangedEnds ends;
};

// ワーカースレッドでのパース結果。cache は doc 向けに EstimateNodeHeights 済み。
struct AsyncLoadResult {
    Document doc;
    LayoutCache cache;
    std::optional<ReloadCheck> reload;
    // 開いた文書の変更の監視に使う。リロードは今の監視を続けるので作らない。
    FileWatchTarget watch;
};

using AsyncLoadOutcome = std::expected<AsyncLoadResult, FileLoadError>;

// stop_token による cancellation、mutex 保護の結果 sink、in_flight フラグを 1 クラスに閉じる。
// 全 public API は UI スレッドからのみ呼ぶ前提 (in_flight_ は非 atomic)。
// worker は自分の stop_token のチェックと、mutex 経由の outcome_ sink への書き込みのみ行う。
// Start と Cancel は必ず旧 source に request_stop するので、停止を要求された token を持つ worker が古い worker。
class AsyncLoadCoordinator {
public:
    using LoadFileFn = std::expected<LoadedFileDoc, FileLoadError> (*)(const std::wstring& path, const std::stop_token& stop_token);

    // load_file はテストが worker を読み込み中で止め、Cancel / 再 Start との競合を決定的に再現するための差し替え口。
    explicit AsyncLoadCoordinator(TaskScheduler& scheduler, LoadFileFn load_file = &LoadFile) noexcept : scheduler_(scheduler), load_file_(load_file)
    {}
    // dtor で走行中 worker の完了を待つ。OnDestroy を経ない経路でも UAF を起こさないため。
    ~AsyncLoadCoordinator();
    AsyncLoadCoordinator(const AsyncLoadCoordinator&) = delete;
    AsyncLoadCoordinator& operator=(const AsyncLoadCoordinator&) = delete;

    bool IsActive() const noexcept
    {
        return in_flight_;
    }

    void Start(std::wstring path, Theme theme, float content_width = 0.0f, ReloadBase reload_base = {});
    // 幅を知らずに始めた読み込み (起動の先読み) に、窓を置いた後で本文の幅を渡す。worker が推定を始める前に届けば、
    // 開いたときに UI で全ノードを推定し直さない (間に合わなければ今までどおり)。
    void SetContentWidth(float content_width) noexcept
    {
        late_content_width_.store(content_width, std::memory_order_relaxed);
    }
    // 結果が出たら wake を呼ばせる。もう出ていればここで呼ぶ。worker でも呼ぶので、UI スレッドに Take を呼ばせるだけにする。
    bool Attach(WorkerWake wake);
    std::optional<AsyncLoadOutcome> Take() noexcept;

    void Cancel() noexcept
    {
        stop_source_.request_stop();
        in_flight_ = false;
        ResetSinks();
    }

private:
    // worker スレッド本体。I/O → リロード差分判定 → Parse → Estimate の各段で stop を確認する。
    void RunWorker(const std::wstring& path, const Theme& theme, float content_width,
                   const std::stop_token& stop_token, ReloadBase reload_base);
    // sink 書き込みは Cancel との直列化のため lock 内で stop を再確認してから行う。
    void Publish(const std::stop_token& stop_token, AsyncLoadOutcome outcome);
    void NotifyLocked() const noexcept;

    // sink を swap-out して mutex の外で破棄する。結果の文書は worker で捨てる。
    void ResetSinks() noexcept;

    // worker の完了を待つ (latch_) ので coordinator より長く生きる。
    TaskScheduler& scheduler_;
    LoadFileFn load_file_;
    // SetContentWidth で後から渡した幅。Start で 0 に戻す。
    std::atomic<float> late_content_width_{ 0.0f };
    bool in_flight_ = false;
    std::mutex mutex_;
    std::optional<AsyncLoadOutcome> outcome_;
    // 結果の通知先。worker が Publish で読むので mutex_ で守る。
    WorkerWake wake_;

    // request_stop 後は再使用不可なので Start 毎にフレッシュな source へ差し替える。
    std::stop_source stop_source_;

    WorkerLatch latch_;
};

// 非同期ロード完了 (PARSE_COMPLETE) 時の分岐判定。App::OnParseComplete は Win32/描画に依存して
// 単体テストできないため、どの処理を取るかの決定だけを純粋関数に切り出し、App は計画を実行するだけにする。

// path を読むときに worker に渡す旧文書。表示中のファイルなら開き直しも含めてリロードとして扱い、
// 差分判定を worker に任せる (UI スレッドで取ると止まる)。
[[nodiscard]] inline ReloadBase ReloadBaseFor(const Document& current, std::wstring_view path, bool accept_prefix_shrink, bool accept_growing)
{
    if (!path_util::iequal(path, current.GetFilePath())) {
        return {};
    }
    return { current.ShareData(), accept_prefix_shrink, accept_growing };
}

enum class ParseCompleteStep : uint8_t {
    // 結果もエラーも無い = Start の ResetSinks か Cancel で捨てた読み込みの古い通知。後始末は捨てた側
    // (Start は次の読み込み、Cancel の呼び出し元) が済ませているので、アニメーションや FileWatcher に触らない。
    IgnoreStale,
    Fail,
    // 読み直す。worker の差分判定の後に表示文書が差し替わって判定の前提が崩れた。
    Retry,
    // 書き込みの途中を読んだ (読み込み後にファイルが伸びている)。読み直し、伸び続けるなら読めたところまでで差し替える
    // (ReloadScheduler::kGrowingRetriesBeforeFollow)。
    RetryGrowing,
    // 共有を許さずに書き込んでいる間で開けなかった。開けるまで読み直し、長引けば知らせる (ReloadScheduler::kLockedRetriesBeforeNotice)。
    RetryLocked,
    // 同一ファイルを読み直したが中身が変わっていなかった。
    ReloadUnchanged,
    // エディタの保存途中 (truncate→rewrite の前半) を読んだ。文書はそのままにして読み直す。
    DeferPrefixShrink,
    // 同一ファイルの新しい版に差し替える。判定は AsyncLoadResult::reload に入る。
    ApplyReload,
    // 別ファイルとして結果の文書を開く。
    ReplaceWithResult,
};

// outcome は AsyncLoadCoordinator::Take の戻り値。
// 表示中のファイルの読み直しには必ず ReloadBase を付ける (ReloadBaseFor) ので、同じファイルかは worker の判定結果の有無で分かる。
[[nodiscard]] inline ParseCompleteStep PlanParseComplete(const std::optional<AsyncLoadOutcome>& outcome, const Document& current)
{
    if (!outcome) {
        return ParseCompleteStep::IgnoreStale;
    }
    if (!*outcome) {
        return ParseCompleteStep::Fail;
    }
    if ((*outcome)->reload) {
        // worker がパース前に差分判定を済ませている (NoChange 等は doc が空)。
        const auto& rc = *(*outcome)->reload;
        // ポインタでなく所有者で比べる。解放済みの base も制御ブロックを持つので、文書が無い (ShareData が空) ときに一致しない。
        const auto& data = current.ShareData();
        const bool same_doc = !rc.base.owner_before(data) && !data.owner_before(rc.base);
        if (!same_doc) {
            return ParseCompleteStep::Retry;
        }
        switch (rc.decision.op) {
        case ReloadOp::NoChange:
            return ParseCompleteStep::ReloadUnchanged;
        case ReloadOp::DeferPrefixShrink:
            return ParseCompleteStep::DeferPrefixShrink;
        case ReloadOp::Replace:
            return ParseCompleteStep::ApplyReload;
        case ReloadOp::StillGrowing:
            return ParseCompleteStep::RetryGrowing;
        case ReloadOp::Locked:
            return ParseCompleteStep::RetryLocked;
        }
        std::unreachable();
    }
    return ParseCompleteStep::ReplaceWithResult;
}

// ReloadScheduler の遷移に伴って App が行うこと。
struct ReloadCommand {
    // 0 でなければ FILE_RELOAD タイマーをこの間隔で掛け直す。
    UINT set_timer_ms = 0;
    bool kill_timer = false;
    bool start_reload = false;
    bool apply_result = false;
    bool notify_locked = false;
    // 別の文書の読み込みを、文書を差し替えずに抜けた。読み始めに捨てて止めていた、表示を続ける文書の画像と図を頼み直す。
    bool resume_resources = false;
};

// 表示中のファイルの読み直しを、変更の通知・FILE_RELOAD タイマー・読み込みの開始と結果で進める。FILE_RELOAD タイマーは
// Waiting の間だけ掛かる。読み込み中 (Reloading / LoadingOther) は AsyncLoadCoordinator が読み込み中なのと一致する。
class ReloadScheduler {
public:
    // 末尾を削っただけの保存は何度読み直しても prefix shrink になるので、defer がこの回数に達したら縮んだ内容を受け入れる。
    static constexpr int kMaxPrefixShrinkDefers = 10;
    // 共有を許さずに開かれている間は開けるまで読み直す。諦めると、最後の変更通知を読み直しの前に捨てているので
    // 次の保存まで古い内容のままになる。短い間隔で 50 回 (約 3 秒) 開けなければ一度知らせ、以後は間隔を空ける。
    static constexpr int kLockedRetriesBeforeNotice = 50;
    // 保存の書き込みの途中を読んだのなら、短い間隔の読み直しで揃う。この回数続けて伸びていたら書き続けられている
    // (ログの追記など) とみなし、揃うのを待たずに読めたところまでで差し替える。待ち続けると表示が更新されないまま
    // 読み直しを続けるので、差し替えの後も書き込みが続く間は間隔を空けて (kGrowingIntervalPerReadTime) 読み直して追う。
    // 読んでいる間に書き込みが来なければ、窓 (Wait::WriteGap) の間だけ次を待ってから普段の読み直しに戻す。
    static constexpr int kGrowingRetriesBeforeFollow = 3;
    // 追っている間は、前の読み直しにかかった時間のこの倍だけ間を空けて次を読む (下限 FILE_RELOAD_GROWING_MS)。
    // 読み直すたびに全体を読んでパースし直すので、大きなログを追い続けても読み直しを全体の 1 割ほどに抑える。
    static constexpr UINT kGrowingIntervalPerReadTime = 9;

    enum class Wait : uint8_t {
        // 変更の通知を受けた。続けて保存されても最初の通知から数える。
        Debounce,
        // 書き込みの途中を読んだか、テキスト選択のドラッグの途中。差し替えると選択の途中でドラッグが終わる。
        Retry,
        // 共有を許さずに開かれたまま長引いている。
        Locked,
        // 書き続けられているファイルを、間隔を空けて追う。
        Growing,
        // 追っているファイルの書き込みが、読んでいる間に来なかった。窓の間に来れば追い続け、来なければ書き終えたとみなす。
        // 書き込みが続くのを確かめるまでは短い窓にして、書き終えたファイルを早く普段に戻す。
        WriteGap,
    };
    // 読み直しを続ける間 (Waiting と Reloading) だけ持ち越す回数。
    struct Attempts {
        int prefix_shrink_defers = 0;
        // 続けて開けなかった回数。
        int locked_retries = 0;
        // 読み終えた後に伸びていた回数。kGrowingRetriesBeforeFollow に達したら、書き込みが止まるまで数え直さない。
        int growing_retries = 0;
        // 追い始めた後に、書き込みが続くのを確かめた。Wait::WriteGap の窓を長くする。
        bool writes_confirmed = false;
        // 前の読み直しにかかった時間 (読み始めてから結果を受け取るまで)。Wait::Growing の間隔を決める。
        UINT read_ms = 0;

        // 書き続けられているとみなし、読めたところまでで差し替えて追っている。
        constexpr bool FollowingGrowth() const noexcept
        {
            return growing_retries >= kGrowingRetriesBeforeFollow;
        }
    };
    struct Idle {};
    struct Waiting {
        Wait wait = Wait::Debounce;
        Attempts attempts;
    };
    // changed: 読み始めた後に変更が届いた。読み終えたら読み直す。
    struct Reloading {
        Attempts attempts;
        bool changed = false;
    };
    // 文書を差し替えずに終わったら (失敗・取り消し)、changed (表示中のファイルの変更か、取りやめた読み直し) を読み直す。
    struct LoadingOther {
        bool changed = false;
    };
    using State = std::variant<Idle, Waiting, Reloading, LoadingOther>;

    [[nodiscard]] ReloadCommand OnFileChanged();
    // selecting はテキスト選択のドラッグ中。LButtonUp の処理中に文書を差し替えないよう、終わった直後も次のタイマーまで待つ。
    [[nodiscard]] ReloadCommand OnTimer(bool selecting);
    // F5。読み込み中なら何もしない (読み終えた後の変更は通知で届く)。
    [[nodiscard]] ReloadCommand OnReloadRequested(bool selecting);
    // ファイルを開き始めた (起動時の読み込みを含む)。表示中のファイルの開き直し (same_file) は読み直しとして進む。
    [[nodiscard]] ReloadCommand OnLoadStarted(bool same_file);
    // 読み込みの結果を取り出した。IgnoreStale では呼ばない。read_ms は読み始めてから結果を受け取るまでの時間。
    [[nodiscard]] ReloadCommand OnLoadFinished(ParseCompleteStep step, bool selecting, UINT read_ms = 0);
    [[nodiscard]] ReloadCommand OnOtherLoadCancelled();
    // 別の文書 (ヘルプを含む) を開いた。監視は新しい文書で始め直すので、前の文書の読み直しはやめる。
    [[nodiscard]] ReloadCommand OnDocumentReplaced()
    {
        return Enter(Idle{});
    }

    const State& GetState() const noexcept
    {
        return state_;
    }
    bool IsLoadingOther() const noexcept
    {
        return std::holds_alternative<LoadingOther>(state_);
    }
    // 次の読み直しで、縮んだ内容を defer せずに受け入れる。
    bool AcceptPrefixShrink() const noexcept
    {
        const auto* r = std::get_if<Reloading>(&state_);
        return r && r->attempts.prefix_shrink_defers >= kMaxPrefixShrinkDefers;
    }
    // 次の読み直しで、読み終えた後に伸びていても読めたところまでで差し替える。
    bool AcceptGrowing() const noexcept
    {
        const auto* r = std::get_if<Reloading>(&state_);
        return r && r->attempts.FollowingGrowth();
    }

private:
    // タイマーは前後の段階の待ち時間から決める (Win32 のタイマーは繰り返すので、同じ間隔で待ち続けるなら掛け直さない)。
    ReloadCommand Enter(State next);
    // 読み終えた。読み始めた後の変更があれば最初の通知として待ち直す。
    static State SettledState(bool changed)
    {
        return changed ? State{ Waiting{} } : State{ Idle{} };
    }
    ReloadCommand Settle(bool changed)
    {
        return Enter(SettledState(changed));
    }
    ReloadCommand StartReload(Attempts attempts);
    // 読み直しを終えた (差し替えたか、変わっていなかった)。書き続けられているファイルは、変更の通知から数え直すと
    // また短い間隔の読み直しから始まるので追い続ける。読んでいる間に書き込みが来ていれば (changed) 間隔を空けて次を
    // 読み、来ていなければ窓の間だけ次を待つ。
    ReloadCommand FinishRead(const Attempts& attempts, bool changed);
    bool InWriteGap() const noexcept
    {
        const auto* w = std::get_if<Waiting>(&state_);
        return w && w->wait == Wait::WriteGap;
    }
    // 別の文書の読み込みを、文書を差し替えずに抜ける。
    ReloadCommand LeaveOtherLoad(State next)
    {
        ReloadCommand cmd = Enter(std::move(next));
        cmd.resume_resources = true;
        return cmd;
    }

    State state_;
};
