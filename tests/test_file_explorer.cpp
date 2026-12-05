#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#include "file_explorer.h"
#include "test_helpers.h"
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

class FileExplorerTest : public TempDirTestBase {
protected:
    void CreateDir(const std::wstring& name)
    {
        fs::create_directories(temp_dir_ / name);
    }

    // 列挙を始めてから (lister が無ければその場で列挙して) 今の一覧を返す。
    const std::vector<FileEntry>& Entries()
    {
        explorer_.EnsureListed();
        return explorer_.GetEntries();
    }

    const std::vector<FileEntry>& ListTempDir()
    {
        explorer_.SetDirectory(temp_dir_.wstring());
        return Entries();
    }

    // ".." を除いた表示名を並び順のまま返す。
    std::vector<std::wstring> ListedNames()
    {
        std::vector<std::wstring> names;
        for (const auto& e : Entries()) {
            if (!e.is_parent) {
                names.emplace_back(e.GetDisplayName());
            }
        }
        return names;
    }

    const FileEntry* FindEntry(std::wstring_view name)
    {
        const auto& entries = Entries();
        const auto it = std::ranges::find(entries, name, &FileEntry::GetDisplayName);
        return it != entries.end() ? &*it : nullptr;
    }

    size_t CountCurrent()
    {
        return static_cast<size_t>(std::ranges::count_if(Entries(), &FileEntry::is_current));
    }

    FileExplorer explorer_;
};

TEST_F(FileExplorerTest, CurrentFileSurvivesRefreshAndDirectoryChange)
{
    WriteTempFile(L"a.md");
    CreateDir(L"sub");

    explorer_.SetCurrentFile((temp_dir_ / L"a.md").wstring());
    ListTempDir();
    EXPECT_EQ(CountCurrent(), 1u);

    explorer_.SetDirectory((temp_dir_ / L"sub").wstring());
    EXPECT_EQ(CountCurrent(), 0u);

    ListTempDir();
    EXPECT_EQ(CountCurrent(), 1u);

    explorer_.Refresh();
    EXPECT_EQ(CountCurrent(), 1u);
}

TEST_F(FileExplorerTest, EmptyDirectoryHasParentOnly)
{
    const auto& entries = ListTempDir();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_TRUE(entries[0].is_parent);
    EXPECT_EQ(entries[0].GetDisplayName(), L"..");
}

TEST_F(FileExplorerTest, SetDirectoryDefersListingUntilEnsureListed)
{
    explorer_.SetCurrentFile((temp_dir_ / L"a.md").wstring());
    explorer_.SetDirectory(temp_dir_.wstring());
    WriteTempFile(L"a.md");

    ASSERT_EQ(Entries().size(), 2u);
    EXPECT_TRUE(Entries()[1].is_current);
}

// 列挙を別スレッドに任せると、結果が届くまで前の一覧のまま待つ。古い要求の結果は捨てる。
TEST_F(FileExplorerTest, AsyncListerKeepsPreviousEntriesUntilApplied)
{
    WriteTempFile(L"a.md");
    EXPECT_EQ(ListTempDir().size(), 2u);
    const uint32_t generation = explorer_.GetGeneration();

    std::vector<std::pair<std::wstring, uint32_t>> requests;
    explorer_.SetAsyncLister([&requests](std::wstring dir, uint32_t request) {
        requests.emplace_back(std::wstring{ dir }, request);
    });
    WriteTempFile(L"b.md");
    explorer_.Refresh();
    EXPECT_EQ(Entries().size(), 2u) << "届くまで前の一覧を見せる";
    Entries();
    ASSERT_EQ(requests.size(), 1u) << "待っている間は列挙し直さない";
    EXPECT_TRUE(explorer_.IsListing());

    explorer_.Refresh();
    Entries();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_FALSE(explorer_.ApplyListing(requests[0].second, FileExplorer::List(requests[0].first)));

    EXPECT_TRUE(explorer_.ApplyListing(requests[1].second, FileExplorer::List(requests[1].first)));
    EXPECT_FALSE(explorer_.IsListing());
    EXPECT_EQ(Entries().size(), 3u);
    EXPECT_NE(explorer_.GetGeneration(), generation);
}

// 列挙を待つ間に別のフォルダへ移ると、前のフォルダの結果と保留していた表示を捨てる。
TEST_F(FileExplorerTest, AsyncListerDropsResultAndRevealAfterDirectoryChange)
{
    CreateDir(L"sub");
    std::vector<std::pair<std::wstring, uint32_t>> requests;
    explorer_.SetAsyncLister([&requests](std::wstring dir, uint32_t request) {
        requests.emplace_back(std::wstring{ dir }, request);
    });
    explorer_.SetDirectory(temp_dir_.wstring());
    Entries();
    ASSERT_EQ(requests.size(), 1u);
    explorer_.DeferReveal();

    explorer_.SetDirectory((temp_dir_ / L"sub").wstring());
    EXPECT_FALSE(explorer_.ApplyListing(requests[0].second, FileExplorer::List(requests[0].first))) << "移動先を列挙し直す前に届いた前のフォルダの結果";
    EXPECT_FALSE(explorer_.TakeDeferredReveal());

    Entries();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_TRUE(explorer_.ApplyListing(requests[1].second, FileExplorer::List(requests[1].first)));
}

TEST_F(FileExplorerTest, ListedOnceUntilRefresh)
{
    EXPECT_EQ(ListTempDir().size(), 1u);
    const uint32_t generation = explorer_.GetGeneration();

    WriteTempFile(L"new.md");
    EXPECT_EQ(Entries().size(), 1u);
    EXPECT_EQ(explorer_.GetGeneration(), generation);

    explorer_.Refresh();
    EXPECT_EQ(Entries().size(), 2u);
    EXPECT_NE(explorer_.GetGeneration(), generation);
}

// 末尾の区切りだけが違う同じディレクトリは列挙し直さず、full_path に二重の区切りを作らない (Bug #23)。
TEST_F(FileExplorerTest, TrailingBackslashNormalized)
{
    WriteTempFile(L"hello.md");

    explorer_.SetDirectory(temp_dir_.wstring() + L"\\");
    EXPECT_EQ(std::wstring_view{ explorer_.GetDirectory() }, temp_dir_.wstring());
    const auto* entry = FindEntry(L"hello.md");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(std::wstring_view{ entry->full_path }, temp_dir_.wstring() + L"\\hello.md");

    const uint32_t generation = explorer_.GetGeneration();
    explorer_.SetDirectory(temp_dir_.wstring());
    EXPECT_EQ(Entries().size(), 2u);
    EXPECT_EQ(explorer_.GetGeneration(), generation);
}

// .md / .markdown / .mkd (大文字小文字無視) とディレクトリだけを、ディレクトリを先にして並べる。
// 名前も大文字小文字を無視して並べる (区別すると Readme.md が aaa.md より前に来る)。
TEST_F(FileExplorerTest, ListsMarkdownFilesAndDirectoriesOnly)
{
    for (const auto* name : { L"aaa.md", L"Readme.md", L"doc.markdown", L"doc.mkd", L"upper.MD", L"image.png", L"data.json", L"script.py" }) {
        WriteTempFile(name);
    }
    CreateDir(L"zzz_dir");

    ListTempDir();
    ASSERT_EQ(ListedNames(), (std::vector<std::wstring>{ L"zzz_dir", L"aaa.md", L"doc.markdown", L"doc.mkd", L"Readme.md", L"upper.MD" }));
    EXPECT_TRUE(FindEntry(L"zzz_dir")->is_directory);
    EXPECT_FALSE(FindEntry(L"aaa.md")->is_directory);
}

TEST_F(FileExplorerTest, SetCurrentFileMarksEntry)
{
    WriteTempFile(L"a.md");
    WriteTempFile(L"b.md");

    ListTempDir();
    EXPECT_EQ(CountCurrent(), 0u);
    explorer_.SetCurrentFile((temp_dir_ / L"b.md").wstring());

    const auto* entry = FindEntry(L"b.md");
    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(entry->is_current);
    EXPECT_EQ(CountCurrent(), 1u);
}

TEST_F(FileExplorerTest, SetCurrentFileDoesNotMarkDirectories)
{
    CreateDir(L"subdir");

    ListTempDir();
    explorer_.SetCurrentFile((temp_dir_ / L"subdir").wstring());
    EXPECT_EQ(CountCurrent(), 0u);
}

// 初回起動で cwd を表示した後、ファイルのあるディレクトリに切り替える。
TEST_F(FileExplorerTest, SetDirectoryThenSetDirectoryAgainSwitches)
{
    WriteTempFile(L"test.md");
    CreateDir(L"other");
    WriteTempFile(L"other/other.md");
    const fs::path other_dir = temp_dir_ / L"other";

    ListTempDir();
    EXPECT_EQ(std::wstring_view{ explorer_.GetDirectory() }, temp_dir_.wstring());

    explorer_.SetDirectory(other_dir.wstring());
    EXPECT_EQ(std::wstring_view{ explorer_.GetDirectory() }, other_dir.wstring());
    EXPECT_EQ(ListedNames(), (std::vector<std::wstring>{ L"other.md" }));
}

// ---- AsyncFileLister ----

namespace {

// 列挙を "blocked" のフォルダで止め、呼ばれた順と結果の通知を記録する。スレッドがテストより長生きしても触れるよう共有で持つ。
struct ListerProbe {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::wstring> calls;
    int wakes = 0;
    bool released = false;

    // pred が成り立つまで待つ。成り立たないまま時間切れなら false。
    template <class Pred>
    bool WaitFor(Pred pred)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(10), pred);
    }
    void Release()
    {
        const std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }
};

std::shared_ptr<AsyncFileLister> MakeLister(const std::shared_ptr<ListerProbe>& probe)
{
    auto wake = [probe] {
        const std::lock_guard lock(probe->mutex);
        ++probe->wakes;
        probe->cv.notify_all();
    };
    auto list = [probe](std::wstring_view dir) {
        std::unique_lock lock(probe->mutex);
        probe->calls.emplace_back(dir);
        probe->cv.notify_all();
        if (dir == L"blocked") {
            probe->cv.wait(lock, [&] { return probe->released; });
        }
        return std::vector<FileEntry>{ FileEntry{ .full_path = std::wstring(dir) } };
    };
    return std::make_shared<AsyncFileLister>(std::move(wake), std::move(list));
}

} // namespace

// 同じフォルダの列挙が止まっている間に更新を繰り返しても、スレッドを増やさず、終わってから最新の要求で 1 回だけ列挙し直す。
TEST(AsyncFileListerTest, CoalescesRequestsForRunningDirectory)
{
    const auto probe = std::make_shared<ListerProbe>();
    const auto lister = MakeLister(probe);
    lister->Request(L"blocked", 1);
    ASSERT_TRUE(probe->WaitFor([&] { return probe->calls.size() == 1; }));
    // 大文字小文字だけ違うパスも同じフォルダ。
    lister->Request(L"BLOCKED", 2);
    lister->Request(L"blocked", 3);

    probe->Release();
    ASSERT_TRUE(probe->WaitFor([&] { return probe->wakes == 1; }));
    const auto result = lister->Take();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, 3u) << "止まっていた間の古い結果は出さない";
    const std::lock_guard lock(probe->mutex);
    EXPECT_EQ(probe->calls, (std::vector<std::wstring>{ L"blocked", L"blocked" }));
}

// ほかのフォルダは止まった列挙を待たずに列挙する。終わったフォルダはまた頼めば列挙し直す。
TEST(AsyncFileListerTest, OtherDirectoryDoesNotWaitForStalledListing)
{
    const auto probe = std::make_shared<ListerProbe>();
    const auto lister = MakeLister(probe);
    lister->Request(L"blocked", 1);
    ASSERT_TRUE(probe->WaitFor([&] { return probe->calls.size() == 1; }));

    lister->Request(L"local", 2);
    ASSERT_TRUE(probe->WaitFor([&] { return probe->wakes == 1; }));
    auto result = lister->Take();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, 2u);
    ASSERT_EQ(result->second.size(), 1u);
    EXPECT_EQ(result->second[0].full_path, L"local");

    lister->Request(L"local", 3);
    ASSERT_TRUE(probe->WaitFor([&] { return probe->wakes == 2; }));
    result = lister->Take();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, 3u);

    // 止まっていた列挙は、新しい結果を取り出した後に終われば出す (古い要求なので FileExplorer::ApplyListing が捨てる)。
    probe->Release();
    ASSERT_TRUE(probe->WaitFor([&] { return probe->wakes == 3; }));
    result = lister->Take();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, 1u);
}
