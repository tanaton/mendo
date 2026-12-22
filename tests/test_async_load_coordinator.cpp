#include <gtest/gtest.h>
#include "async_load_coordinator.h"
#include "task_scheduler.h"
#include "test_helpers.h"
#include "theme.h"
#include <condition_variable>
#include <future>
#include <random>
#include <vector>

namespace {

// scheduler はテストごとに作る。Shutdown すると使い直せないので、スイートで共有すると --gtest_repeat の 2 周目から失敗する。
// worker は Post まで起動せず COM も要るまで初期化しないので、テストごとに作っても軽い。
class AsyncLoadCoordinatorTest : public TempDirTestBase {
protected:
    TaskScheduler scheduler_{ 1 };
};

// Start が積むタスクは 1 つだけなので、scheduler を空にすれば結果が出ている。
std::optional<AsyncLoadOutcome> WaitForOutcome(TaskScheduler& scheduler, AsyncLoadCoordinator& c)
{
    EXPECT_TRUE(DrainScheduler(scheduler));
    return c.Take();
}

} // namespace

TEST_F(AsyncLoadCoordinatorTest, IdleHasNoOutcomeAndCancelIsSafe)
{
    AsyncLoadCoordinator c{ scheduler_ };
    EXPECT_FALSE(c.IsActive());
    EXPECT_FALSE(c.Take().has_value());
    c.Cancel();
    EXPECT_FALSE(c.IsActive());
    EXPECT_FALSE(c.Take().has_value());
}

// worker でメモリ確保に失敗しても terminate せず、大きすぎて読めなかった扱いで返す。
TEST_F(AsyncLoadCoordinatorTest, BadAllocInWorkerProducesTooLargeError)
{
    AsyncLoadCoordinator c{ scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        throw std::bad_alloc{};
    } };
    c.Start(std::wstring(L"unused.md"), GetLightTheme());

    auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome.has_value());
    ASSERT_FALSE(outcome->has_value());
    EXPECT_EQ(outcome->error(), FileLoadError::TooLarge);
}

// ---- リロード (reload_base 指定) ----

namespace {

std::optional<AsyncLoadResult> RunReload(TaskScheduler& scheduler, const std::filesystem::path& tmp, std::string_view old_text)
{
    std::shared_ptr<const DocumentData> base = Document::FromMarkdown(std::string(old_text), L"old.md").ShareData();
    AsyncLoadCoordinator c{ scheduler };
    c.Start(tmp.native(), GetLightTheme(), 0.0f, ReloadBase{ base });
    auto outcome = WaitForOutcome(scheduler, c);
    std::optional<AsyncLoadResult> result;
    if (outcome && outcome->has_value()) {
        result = std::move(**outcome);
    }
    if (result && result->reload) {
        EXPECT_EQ(result->reload->base.lock(), base);
    }
    return result;
}

} // namespace

// 変更が無ければパースしない。CRLF で保存し直されただけのファイルも、LF 正規化後の比較で変更なしになる (issue #273)。
TEST_F(AsyncLoadCoordinatorTest, ReloadJudgesDiffOnWorker)
{
    struct Case {
        const wchar_t* file;
        std::string_view new_text;
        ReloadOp op;
        size_t diff_pos;
    };
    const Case kCases[] = {
        { L"aload_reload_same",   "# Title\n\nbody\n",       ReloadOp::NoChange, 0 },
        { L"aload_reload_crlf",   "# Title\r\n\r\nbody\r\n", ReloadOp::NoChange, 0 },
        { L"aload_reload_change", "# Title\n\nchanged\n",    ReloadOp::Replace,  9 },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(::testing::PrintToString(std::wstring{ c.file }));
        const auto tmp = WriteTempFile(c.file, c.new_text);
        auto result = RunReload(scheduler_, tmp, "# Title\n\nbody\n");
        ASSERT_TRUE(result.has_value());
        ASSERT_TRUE(result->reload.has_value());
        EXPECT_EQ(result->reload->decision.op, c.op);
        if (c.op == ReloadOp::NoChange) {
            EXPECT_TRUE(result->doc.IsEmpty()) << "変更なしならパースしない";
            continue;
        }
        EXPECT_EQ(result->reload->decision.diff_pos, c.diff_pos);
        EXPECT_FALSE(result->doc.IsEmpty());
        EXPECT_EQ(result->cache.size(), result->doc.GetNodes().size());
        EXPECT_GT(result->cache.Top(0), 0.0f);
    }
}

// 別のファイルなら監視の準備 (短縮名・親フォルダ・最初の読み取り) も worker で済ませる。リロードは今の監視を続けるので作らない。
TEST_F(AsyncLoadCoordinatorTest, PreparesFileWatchOnlyForNewDocument)
{
    const auto tmp = WriteTempFile(L"aload_watch", "# Title\n\nbody\n");
    AsyncLoadCoordinator c{ scheduler_ };
    c.Start(tmp.native(), GetLightTheme());
    const auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    EXPECT_TRUE((*outcome)->watch.read);
    EXPECT_EQ((*outcome)->watch.filename, path_util::FilenameView(tmp.native()));

    auto reload = RunReload(scheduler_, tmp, "# Title\n\nold\n");
    ASSERT_TRUE(reload.has_value());
    EXPECT_FALSE(reload->watch.read);
}

// 監視が途切れていれば、中身が同じでも開き直して返す (F5 で自動更新が戻る)。
TEST_F(AsyncLoadCoordinatorTest, ReloadReopensLostFileWatch)
{
    const auto tmp = WriteTempFile(L"aload_rewatch", "# Title\n\nbody\n");
    for (const char* old_text : { "# Title\n\nbody\n", "# Title\n\nold\n" }) {
        SCOPED_TRACE(old_text);
        const auto old_doc = Document::FromMarkdown(std::string(old_text), tmp.native());
        AsyncLoadCoordinator c{ scheduler_ };
        c.Start(tmp.native(), GetLightTheme(), 0.0f, ReloadBase{ .data = old_doc.ShareData(), .rewatch = true });
        const auto outcome = WaitForOutcome(scheduler_, c);
        ASSERT_TRUE(outcome.has_value());
        ASSERT_TRUE(outcome->has_value());
        EXPECT_TRUE((*outcome)->reload);
        EXPECT_TRUE((*outcome)->watch.read);
    }
}

// 旧文書のノードを渡すと、変わらなかったノードを worker で数えて返す。UI が旧文書を手放していれば数えない。
TEST_F(AsyncLoadCoordinatorTest, ReloadCountsUnchangedNodesOnWorker)
{
    const auto tmp = WriteTempFile(L"aload_reload_ends", "# Title\n\nchanged\n\ntail\n");
    for (const bool keep_old : { true, false }) {
        SCOPED_TRACE(keep_old ? "keep_old" : "released");
        auto old_doc = std::make_optional(Document::FromMarkdown(std::string("# Title\n\nbody\n\ntail\n"), L"old.md"));
        ReloadBase base{ old_doc->ShareData() };
        // worker は差分判定の後に旧文書を手放すので、残りの参照はこの old_doc だけになる。
        if (!keep_old) {
            old_doc.reset();
        }
        AsyncLoadCoordinator c{ scheduler_ };
        c.Start(tmp.native(), GetLightTheme(), 0.0f, std::move(base));
        const auto outcome = WaitForOutcome(scheduler_, c);
        ASSERT_TRUE(outcome.has_value());
        ASSERT_TRUE(outcome->has_value());
        const auto& reload = (*outcome)->reload;
        ASSERT_TRUE(reload.has_value());
        ASSERT_EQ(reload->decision.op, ReloadOp::Replace);
        if (keep_old) {
            EXPECT_EQ(reload->ends.head, 1u);
            EXPECT_EQ(reload->ends.tail, 1u);
        }
        else {
            // 数えていない。旧文書が無いので UI は判定ごと捨てて読み直す (PlanParseComplete の Retry)。
            EXPECT_EQ(reload->ends.new_count, 0u);
            EXPECT_TRUE(reload->base.expired());
        }
    }
}

// 読み終えた後もファイルが伸びている (書き込み途中) なら、差分判定もパースもせずに返す。
TEST_F(AsyncLoadCoordinatorTest, ReloadWhileFileStillGrowingSkipsParse)
{
    const auto tmp = WriteTempFile(L"aload_reload_growing", std::string(256, 'x'));
    std::shared_ptr<const DocumentData> base = Document::FromMarkdown(std::string("# Title\n\nbody\n"), L"old.md").ShareData();
    // 実ファイルより短い先頭だけを読んだ状態を再現する。
    AsyncLoadCoordinator c(scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        return LoadedFileDoc{ std::string("# Title\n\nchanged\n"), 17 };
    });
    c.Start(tmp.native(), GetLightTheme(), 0.0f, ReloadBase{ base });
    const auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    const auto& result = **outcome;
    ASSERT_TRUE(result.reload.has_value());
    EXPECT_EQ(result.reload->decision.op, ReloadOp::StillGrowing);
    EXPECT_EQ(result.reload->base.lock(), base);
    EXPECT_TRUE(result.doc.IsEmpty());
}

// 書き続けられているファイル (accept_growing) は、伸びていても読めたところまでで差し替える。
TEST_F(AsyncLoadCoordinatorTest, ReloadAcceptingGrowthReplacesWithReadPart)
{
    const auto tmp = WriteTempFile(L"aload_reload_follow", std::string(256, 'x'));
    std::shared_ptr<const DocumentData> base = Document::FromMarkdown(std::string("# Title\n\nbody\n"), L"old.md").ShareData();
    AsyncLoadCoordinator c(scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        return LoadedFileDoc{ std::string("# Title\n\nchanged\n"), 17 };
    });
    c.Start(tmp.native(), GetLightTheme(), 0.0f, ReloadBase{ .data = base, .accept_growing = true });
    const auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    const auto& result = **outcome;
    ASSERT_TRUE(result.reload.has_value());
    EXPECT_EQ(result.reload->decision.op, ReloadOp::Replace);
    EXPECT_EQ(result.doc.GetRawText(), "# Title\n\nchanged\n");
}

// 表示中のファイルが共有を許さずに開かれていれば、失敗にせず読み直させる。表示中でないファイルは失敗として返す。
TEST_F(AsyncLoadCoordinatorTest, LockedFileIsRetriedOnlyForReload)
{
    std::shared_ptr<const DocumentData> base = Document::FromMarkdown(std::string("# Title\n"), L"note.md").ShareData();
    AsyncLoadCoordinator c(scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        return std::unexpected(FileLoadError::Locked);
    });

    c.Start((temp_dir_ / L"note.md").native(), GetLightTheme(), 0.0f, ReloadBase{ base });
    const auto reload = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(reload.has_value());
    ASSERT_TRUE(reload->has_value());
    ASSERT_TRUE((*reload)->reload.has_value());
    EXPECT_EQ((*reload)->reload->decision.op, ReloadOp::Locked);
    EXPECT_EQ((*reload)->reload->base.lock(), base);
    EXPECT_TRUE((*reload)->doc.IsEmpty());

    c.Start((temp_dir_ / L"other.md").native(), GetLightTheme());
    const auto open = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(open.has_value());
    ASSERT_FALSE(open->has_value());
    EXPECT_EQ(open->error(), FileLoadError::Locked);
}

// 表示中でないファイルは伸びていても開く (リロードの判定を付けない)。
TEST_F(AsyncLoadCoordinatorTest, LoadWithoutBaseOpensEvenWhileGrowing)
{
    const auto tmp = WriteTempFile(L"aload_growing", std::string(256, 'x'));
    AsyncLoadCoordinator c(scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        return LoadedFileDoc{ std::string("# Title\n\nchanged\n"), 17 };
    });
    c.Start(tmp.native(), GetLightTheme());
    const auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    EXPECT_FALSE((*outcome)->reload.has_value());
    EXPECT_FALSE((*outcome)->doc.IsEmpty());
}

// 表示中のファイルを開き直すと (ReloadBaseFor)、worker の差分判定を UI がそのまま使う。
// 末尾を削っただけの内容も、縮んだ内容に差し替える。
TEST_F(AsyncLoadCoordinatorTest, ReopeningShownFileIsJudgedOnWorker)
{
    const auto tmp = WriteTempFile(L"aload_reopen", "# Title\n");
    const Document current = Document::FromMarkdown(std::string("# Title\n\nbody\n"), tmp.native());
    {
        AsyncLoadCoordinator c{ scheduler_ };
        c.Start(tmp.native(), GetLightTheme(), 0.0f, ReloadBaseFor(current, tmp.native(), false));
        const auto outcome = WaitForOutcome(scheduler_, c);
        ASSERT_EQ(PlanParseComplete(outcome, current), ParseCompleteStep::ApplyReload);
        const auto& decision = (*outcome)->reload->decision;
        EXPECT_EQ(decision.op, ReloadOp::Replace);
        EXPECT_EQ(decision.diff_pos, 8u);
        EXPECT_EQ((*outcome)->doc.GetNodes().size(), 1u);
        EXPECT_EQ((*outcome)->reload->ends.head, 1u);
        EXPECT_EQ((*outcome)->reload->ends.old_count, 2u);
    }
    // 別のファイルはリロードとして扱わない。
    const auto other = WriteTempFile(L"aload_reopen_other", "# Title\n");
    AsyncLoadCoordinator c{ scheduler_ };
    c.Start(other.native(), GetLightTheme(), 0.0f, ReloadBaseFor(current, other.native(), false));
    EXPECT_EQ(PlanParseComplete(WaitForOutcome(scheduler_, c), current), ParseCompleteStep::ReplaceWithResult);
}

// ---- 世代 / キャンセルの決定的検証 ----
// 単一 worker の scheduler を塞いで Start / Cancel を「worker 未着手」のまま積む、または
// 差し替えローダで worker を読み込み途中に止めることで、競合の順序をテスト側で固定する。

namespace {

// AsyncLoadCoordinator に差し込むローダ。1 回目の呼び出しだけ Open まで worker を止めて
// 指定結果を返し、2 回目以降は実ファイルを読む。関数ポインタで渡すため状態は static に置く。
struct LoaderGateState {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::stop_token> tokens;
    bool open = true;
    std::expected<LoadedFileDoc, FileLoadError> first_result = std::unexpected(FileLoadError::ReadFailed);
};

LoaderGateState& LoaderGate()
{
    static LoaderGateState state;
    return state;
}

std::expected<LoadedFileDoc, FileLoadError> GatedLoad(const std::wstring& path, const std::stop_token& stop_token)
{
    auto& g = LoaderGate();
    std::unique_lock lock(g.mutex);
    g.tokens.push_back(stop_token);
    g.cv.notify_all();
    if (g.tokens.size() > 1) {
        lock.unlock();
        return LoadFile(path, stop_token);
    }
    g.cv.wait_for(lock, std::chrono::seconds(5), [&] { return g.open; });
    return g.first_result;
}

// coordinator より後に宣言すること。先に破棄されてゲートを開くので、coordinator の dtor が
// 止まった worker を待ってデッドロックしない。
class ArmedLoaderGate {
public:
    explicit ArmedLoaderGate(std::expected<LoadedFileDoc, FileLoadError> first_result)
    {
        auto& g = LoaderGate();
        const std::lock_guard lock(g.mutex);
        g.tokens.clear();
        g.open = false;
        g.first_result = std::move(first_result);
    }
    ~ArmedLoaderGate()
    {
        Open();
    }
    ArmedLoaderGate(const ArmedLoaderGate&) = delete;
    ArmedLoaderGate& operator=(const ArmedLoaderGate&) = delete;

    [[nodiscard]] bool WaitForCalls(size_t n)
    {
        auto& g = LoaderGate();
        std::unique_lock lock(g.mutex);
        return g.cv.wait_for(lock, std::chrono::seconds(5), [&] { return g.tokens.size() >= n; });
    }
    std::stop_token Token(size_t i)
    {
        auto& g = LoaderGate();
        const std::lock_guard lock(g.mutex);
        return i < g.tokens.size() ? g.tokens[i] : std::stop_token{};
    }
    size_t Calls()
    {
        auto& g = LoaderGate();
        const std::lock_guard lock(g.mutex);
        return g.tokens.size();
    }
    void Open()
    {
        auto& g = LoaderGate();
        {
            const std::lock_guard lock(g.mutex);
            g.open = true;
        }
        g.cv.notify_all();
    }
};

std::wstring_view ResultPath(const std::optional<AsyncLoadOutcome>& r)
{
    return r && r->has_value() ? std::wstring_view{ (*r)->doc.GetFilePath() } : std::wstring_view{};
}

} // namespace

TEST_F(AsyncLoadCoordinatorTest, RestartWhileQueuedPublishesOnlySecondLoad)
{
    const auto tmp1 = WriteTempFile(L"aload_first", "# first\n");
    const auto tmp2 = WriteTempFile(L"aload_second", "# second\n");
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    c.Attach(w.Fn());
    {
        WorkerGate gate(scheduler_);
        c.Start(tmp1.native(), GetLightTheme());
        c.Start(tmp2.native(), GetLightTheme());
        EXPECT_TRUE(c.IsActive());
    }
    ASSERT_TRUE(DrainScheduler(scheduler_));

    // 旧世代の worker が publish すると通知が 2 通になり、App は OnParseComplete を 2 回走らせる。
    EXPECT_EQ(w.Take(), 1);
    auto outcome = c.Take();
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    EXPECT_EQ(ResultPath(outcome), tmp2.native());
    EXPECT_FALSE(c.Take().has_value());
    EXPECT_FALSE(c.IsActive());
}

TEST_F(AsyncLoadCoordinatorTest, CancelWhileQueuedPublishesNothing)
{
    const auto tmp = WriteTempFile(L"aload_cancel", "# heading\n\nparagraph\n");
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    c.Attach(w.Fn());
    {
        WorkerGate gate(scheduler_);
        c.Start(tmp.native(), GetLightTheme());
        c.Cancel();
        EXPECT_FALSE(c.IsActive());
    }
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_EQ(w.Take(), 0);
    EXPECT_FALSE(c.Take().has_value());
}

// worker が入口の stop チェックを通過した後 (読み込み中) に Cancel された場合、エラーの publish は
// lock 内の stop 再確認でしか弾けない。
TEST_F(AsyncLoadCoordinatorTest, CancelDuringLoadDiscardsLateError)
{
    WakeCounter w;
    AsyncLoadCoordinator c(scheduler_, &GatedLoad);
    ArmedLoaderGate gate{ std::unexpected(FileLoadError::NotFound) };
    c.Attach(w.Fn());

    c.Start(std::wstring(L"gated.md"), GetLightTheme());
    ASSERT_TRUE(gate.WaitForCalls(1));
    EXPECT_FALSE(gate.Token(0).stop_requested());
    c.Cancel();
    EXPECT_TRUE(gate.Token(0).stop_requested()) << "Cancel は走行中 worker の stop_token を要求する";
    gate.Open();
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_EQ(w.Take(), 0);
    EXPECT_FALSE(c.Take().has_value());
    EXPECT_FALSE(c.IsActive());
}

TEST_F(AsyncLoadCoordinatorTest, RestartDuringLoadStopsPreviousWorkerAndDiscardsItsError)
{
    const auto tmp2 = WriteTempFile(L"aload_restart_second", "# second\n");
    WakeCounter w;
    AsyncLoadCoordinator c(scheduler_, &GatedLoad);
    ArmedLoaderGate gate{ std::unexpected(FileLoadError::ReadFailed) };
    c.Attach(w.Fn());

    c.Start(std::wstring(L"gated.md"), GetLightTheme());
    ASSERT_TRUE(gate.WaitForCalls(1));
    c.Start(tmp2.native(), GetLightTheme());
    // 前 worker の parse / Estimate を協調キャンセルできるよう、キャプチャ済み token に停止が届く。
    EXPECT_TRUE(gate.Token(0).stop_requested());
    gate.Open();
    ASSERT_TRUE(DrainScheduler(scheduler_));

    ASSERT_EQ(gate.Calls(), 2u);
    EXPECT_FALSE(gate.Token(1).stop_requested()) << "新しい worker の token は作り直した source 由来";
    EXPECT_EQ(w.Take(), 1);
    auto outcome = c.Take();
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value()) << "旧世代のエラーが漏れると App は失敗トーストを出す";
    EXPECT_EQ(ResultPath(outcome), tmp2.native());
}

// Start / Cancel のランダム列を worker 未着手のまま積み、最後の操作だけが観測されることを確かめる。
TEST_F(AsyncLoadCoordinatorTest, RandomStartCancelSequencesExposeOnlyLastLoad)
{
    const auto ok1 = WriteTempFile(L"aload_rand_one", "# one\n");
    const auto ok2 = WriteTempFile(L"aload_rand_two", "# two\n\nbody\n");
    const std::wstring missing(L"C:\\__mendo_no_such_file_rand__.md");
    const std::shared_ptr<const DocumentData> ok1_base = Document::FromMarkdown(std::string("# one\n"), L"old.md").ShareData();

    enum class Expect : uint8_t {
        None,
        Ok1,
        Ok2,
        Missing,
        Ok1NoChange
    };
    constexpr std::string_view kOpNames[] = { "Start(ok1)", "Start(ok2)", "Start(missing)", "Start(ok1,reload)", "Cancel" };

    WakeCounter w;
    for (const uint32_t seed : { 1u, 7u, 42u, 2024u }) {
        std::mt19937 rng(seed);
        AsyncLoadCoordinator c{ scheduler_ };
        c.Attach(w.Fn());
        for (int burst = 0; burst < 25; ++burst) {
            std::string ops;
            Expect expect = Expect::None;
            {
                WorkerGate gate(scheduler_);
                const int n = std::uniform_int_distribution<int>(1, 4)(rng);
                for (int i = 0; i < n; ++i) {
                    const int op = std::uniform_int_distribution<int>(0, 4)(rng);
                    ops += kOpNames[op];
                    ops += ' ';
                    switch (op) {
                    case 0:
                        c.Start(ok1.native(), GetLightTheme());
                        expect = Expect::Ok1;
                        break;
                    case 1:
                        c.Start(ok2.native(), GetLightTheme());
                        expect = Expect::Ok2;
                        break;
                    case 2:
                        c.Start(missing, GetLightTheme());
                        expect = Expect::Missing;
                        break;
                    case 3:
                        c.Start(ok1.native(), GetLightTheme(), 0.0f, ReloadBase{ ok1_base });
                        expect = Expect::Ok1NoChange;
                        break;
                    default:
                        c.Cancel();
                        expect = Expect::None;
                        break;
                    }
                    EXPECT_EQ(c.IsActive(), expect != Expect::None) << ops;
                }
                // worker 未着手なので、どの世代の結果もまだ見えてはいけない。
                EXPECT_FALSE(c.Take().has_value()) << ops;
            }
            SCOPED_TRACE(::testing::Message() << "seed=" << seed << " burst=" << burst << " ops=" << ops);
            ASSERT_TRUE(DrainScheduler(scheduler_));

            EXPECT_EQ(w.Take(), expect == Expect::None ? 0 : 1);
            auto outcome = c.Take();
            switch (expect) {
            case Expect::None:
                EXPECT_FALSE(outcome.has_value());
                break;
            case Expect::Ok1:
            case Expect::Ok2:
                ASSERT_TRUE(outcome.has_value());
                ASSERT_TRUE(outcome->has_value());
                EXPECT_FALSE((*outcome)->reload.has_value());
                EXPECT_EQ(ResultPath(outcome), (expect == Expect::Ok1 ? ok1 : ok2).native());
                break;
            case Expect::Missing:
                ASSERT_TRUE(outcome.has_value());
                ASSERT_FALSE(outcome->has_value());
                EXPECT_EQ(outcome->error(), FileLoadError::NotFound);
                break;
            case Expect::Ok1NoChange:
                ASSERT_TRUE(outcome.has_value());
                ASSERT_TRUE(outcome->has_value());
                ASSERT_TRUE((*outcome)->reload.has_value());
                EXPECT_EQ((*outcome)->reload->decision.op, ReloadOp::NoChange);
                EXPECT_EQ((*outcome)->reload->base.lock(), ok1_base);
                break;
            }
            EXPECT_FALSE(c.IsActive());
        }
    }
}

// 取り消し済みのロードが worker で bad_alloc になっても、結果を出さない。
// stop の確認を通らずに書くと、取り消したファイルが「大きすぎます」として表示される。
TEST_F(AsyncLoadCoordinatorTest, BadAllocAfterCancelProducesNoOutcome)
{
    // ローダーは関数ポインタなので、解放の合図は static で渡す。
    static std::shared_future<void> released;
    std::promise<void> release;
    released = release.get_future().share();
    AsyncLoadCoordinator c{ scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        released.wait();
        throw std::bad_alloc{};
    } };
    c.Start(std::wstring(L"unused.md"), GetLightTheme());
    c.Cancel();
    release.set_value();

    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_FALSE(c.Take().has_value());
    EXPECT_FALSE(c.IsActive());
}

// ---- 起動時の読み込み (通知先を後から渡す) ----

TEST_F(AsyncLoadCoordinatorTest, AttachReturnsFalseWhenNotStarted)
{
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    EXPECT_FALSE(c.Attach(w.Fn()));
    EXPECT_EQ(w.Take(), 0);
}

// 起動時に読み込まなくても、Attach で渡した通知先へ以後の読み込みの結果を送る。
TEST_F(AsyncLoadCoordinatorTest, AttachWhenIdleNotifiesLaterStarts)
{
    const auto tmp = WriteTempFile(L"coord_attach_idle", "# later\n");
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    ASSERT_FALSE(c.Attach(w.Fn()));
    c.Start(tmp.native(), GetLightTheme());
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_EQ(w.Take(), 1);
    EXPECT_EQ(ResultPath(c.Take()), tmp.native());
}

// 起動時の結果が出ていても、取り込む前に次の読み込みを始めたらそちらの結果だけを返す。
// 先に送った通知は、結果を取り出せない古い通知になる (PlanParseComplete の IgnoreStale)。
TEST_F(AsyncLoadCoordinatorTest, StartAfterAttachReplacesPreloadResult)
{
    const auto preload_file = WriteTempFile(L"coord_preload", "# preload doc\n");
    const auto new_file = WriteTempFile(L"coord_newload", "# new doc\n");
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    c.Start(preload_file.native(), GetLightTheme());
    ASSERT_TRUE(DrainScheduler(scheduler_));
    ASSERT_TRUE(c.Attach(w.Fn()));

    c.Start(new_file.native(), GetLightTheme());
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_EQ(w.Take(), 2);
    EXPECT_EQ(ResultPath(c.Take()), new_file.native());
    EXPECT_FALSE(c.Take().has_value());
}

// 通知先なしで始めて結果が先に出たら、Attach がその場で通知を送る。
TEST_F(AsyncLoadCoordinatorTest, AttachAfterOutcomeNotifiesAtOnce)
{
    const auto tmp = WriteTempFile(L"coord_preload_sync", "# attach after done\n");
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_ };
    c.Start(tmp.native(), GetLightTheme());
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_TRUE(c.Attach(w.Fn()));
    EXPECT_EQ(w.Take(), 1);
    auto outcome = c.Take();
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    const AsyncLoadResult& result = **outcome;
    // cache は worker で推定済みの状態で渡る。
    ASSERT_EQ(result.cache.size(), result.doc.GetNodes().size());
    EXPECT_GT(result.cache[0].height, 0.0f);
    EXPECT_FALSE(c.IsActive());
}

TEST_F(AsyncLoadCoordinatorTest, AttachBeforeOutcomeNotifiesLater)
{
    static std::shared_future<void> released;
    std::promise<void> release;
    released = release.get_future().share();
    WakeCounter w;
    AsyncLoadCoordinator c{ scheduler_, [](const std::wstring&, const std::stop_token&) static -> std::expected<LoadedFileDoc, FileLoadError> {
        released.wait();
        return LoadedFileDoc{ .text = std::string{ "# late\n" }, .byte_size = 7 };
    } };
    c.Start(std::wstring(L"unused.md"), GetLightTheme());
    EXPECT_TRUE(c.Attach(w.Fn()));
    EXPECT_EQ(w.Take(), 0);
    release.set_value();
    ASSERT_TRUE(DrainScheduler(scheduler_));

    EXPECT_EQ(w.Take(), 1);
    auto outcome = c.Take();
    ASSERT_TRUE(outcome.has_value());
    EXPECT_TRUE(outcome->has_value());
}

// 推定は渡したテーマ (ズーム適用済み) の寸法で行う。
TEST_F(AsyncLoadCoordinatorTest, EstimatesWithGivenThemeZoom)
{
    const auto tmp = WriteTempFile(L"coord_preload_zoom", "# heading\n\nbody\n");
    const auto estimated_top = [&](float zoom) {
        Theme theme = GetLightTheme();
        theme.ApplyZoom(zoom);
        AsyncLoadCoordinator c{ scheduler_ };
        c.Start(tmp.native(), theme);
        EXPECT_TRUE(DrainScheduler(scheduler_));
        auto outcome = c.Take();
        const bool ok = outcome && outcome->has_value();
        EXPECT_TRUE(ok);
        return ok ? (*outcome)->cache.Top(1) : 0.0;
    };
    EXPECT_DOUBLE_EQ(estimated_top(2.0f), estimated_top(1.0f) * 2.0);
}

// 幅を知らずに始めた先読みでも、推定の前に幅が届けばその幅で推定する (開いたときに UI で推定し直さない)。
TEST_F(AsyncLoadCoordinatorTest, EstimatesWithLateContentWidth)
{
    const auto tmp = WriteTempFile(L"coord_late_width", "# heading\n\nbody\n");
    AsyncLoadCoordinator c{ scheduler_, GatedLoad };
    ArmedLoaderGate gate(LoadFile(tmp.native(), {}));
    c.Start(tmp.native(), GetLightTheme());
    ASSERT_TRUE(gate.WaitForCalls(1));
    c.SetContentWidth(640.0f);
    gate.Open();
    auto outcome = WaitForOutcome(scheduler_, c);
    ASSERT_TRUE(outcome && outcome->has_value());
    EXPECT_FLOAT_EQ((*outcome)->cache.GetEstimateBasis().content_width, 640.0f);
}

class LoadFileTest : public TempDirTestBase {};

// BOM を除き改行を LF に揃える。byte_size は BOM 込み・正規化前のディスク上サイズのまま (部分書き込みの検出に使うため)。
TEST_F(LoadFileTest, LoadsTextWithoutBomAndWithLfNewlines)
{
    struct Case {
        const char* label;
        std::string_view content;
        std::string_view text;
    };
    constexpr Case kCases[] = {
        { "Ascii",     "Hello, World!",             "Hello, World!"         },
        { "Multiline", "line1\nline2\nline3",       "line1\nline2\nline3"   },
        { "CrlfAndCr", "line1\r\nline2\rline3\r\n", "line1\nline2\nline3\n" },
        { "Bom",       "\xEF\xBB\xBF"
                 "Hello",
         "Hello"                                                            },
        { "BomOnly",   "\xEF\xBB\xBF",              ""                      },
        { "Empty",     "",                          ""                      },
        { "Japanese",  "日本語テスト",              "日本語テスト"          },
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.label);
        const auto path = WriteTempFile(L"test.md", c.content);
        const auto result = LoadFile(path.native(), {});
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->text, c.text);
        EXPECT_EQ(result->byte_size, c.content.size());
    }
}

TEST_F(LoadFileTest, NonExistentFileReturnsError)
{
    const auto result = LoadFile(std::wstring{ L"C:\\nonexistent_file_12345.md" }, {});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), FileLoadError::NotFound);
}
