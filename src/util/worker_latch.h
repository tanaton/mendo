#pragma once
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

// worker が仕事の終わりを UI スレッドへ知らせる関数。PostedInbox は取り出しを挟むと空の箱に入る 1 件目が続くので、
// 複数の worker が同時に呼ぶ。そのため const で呼ぶ。
using WorkerWake = std::move_only_function<void() const>;

// worker の結果を UI スレッドへ渡す受け箱。空のときに入った 1 件目だけ wake で知らせ、まとめて回収させる。
// 1 件ずつ投函すると、投函メッセージは描画・入力より先に取り出されるので、時間で区切った回収が間を空けずに続いてしまう。
template <class T>
class PostedInbox {
public:
    // 結果が溜まり始めたら、入れた worker で wake を呼ばせる (空なら呼ばない)。worker を動かす前に UI スレッドで呼ぶ。
    void SetWake(WorkerWake wake)
    {
        wake_ = std::move(wake);
    }

    // worker から呼ぶ。知らせない 2 件目からは、通知済みの回収か空き時間の回収が拾う。
    void Push(T item)
    {
        bool first = false;
        {
            const std::lock_guard lock(mutex_);
            items_.push_back(std::move(item));
            first = items_.size() == 1;
        }
        if (first && wake_) {
            wake_();
        }
    }

    // UI スレッドから呼ぶ。先頭から deadline まで apply する。必ず進むよう 1 件目は期限を見ない。
    // 残りは先頭へ戻し、HasLeftover が真になる。
    template <class Apply>
    void Drain(std::chrono::steady_clock::time_point deadline, Apply&& apply)
    {
        std::vector<T> items = TakeAll();
        size_t done = 0;
        for (; done < items.size(); ++done) {
            if (done > 0 && std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            apply(items[done]);
        }
        leftover_ = done < items.size();
        if (leftover_) {
            const auto rest = items.begin() + static_cast<std::ptrdiff_t>(done);
            const std::lock_guard lock(mutex_);
            items_.insert(items_.begin(), std::make_move_iterator(rest), std::make_move_iterator(items.end()));
        }
    }

    // 未回収の結果を捨てる。解放は lock の外 (戻り値の破棄) で行う。UI スレッド専用。
    std::vector<T> TakeAll()
    {
        std::vector<T> items;
        {
            const std::lock_guard lock(mutex_);
            items.swap(items_);
        }
        leftover_ = false;
        return items;
    }

    // 新しい結果は投函で知らせるので、続きが要るのは時間切れで残したときだけ。UI スレッド専用。
    bool HasLeftover() const noexcept
    {
        return leftover_;
    }

private:
    std::mutex mutex_;
    std::vector<T> items_;
    WorkerWake wake_;
    bool leftover_ = false;
};

// 共有 TaskScheduler に Post した worker のライフタイムを所有者が join できるようにする latch。
// 利用パターン:
//   auto guard = latch_.Acquire();        // Post 直前 (UI スレッド)
//   scheduler.Post([this, g = std::move(guard)] { /* worker body */ });
//   ...
//   ~Owner() { latch_.Wait(); }            // 既に Post 済みの worker 完了を待つ
//
// Wait は worker が cv/mutex に触り終えるまで待つ。lock-free fast-path を持つと「Wait が抜けた直後に latch 破棄 →
// worker が破棄済み cv/mutex を触る」破棄レースになるので、判定は常に mutex 下で行う。
class WorkerLatch {
    struct Release {
        void operator()(WorkerLatch* latch) const noexcept
        {
            // デクリメントと notify を同一 mutex 区間で完結させ、Wait が抜けた後に cv/mutex を触らない。
            const std::lock_guard lock(latch->mutex_);
            if (--latch->in_flight_ == 0) {
                latch->cv_.notify_all();
            }
        }
    };

public:
    using Guard = std::unique_ptr<WorkerLatch, Release>;

    WorkerLatch() = default;
    WorkerLatch(const WorkerLatch&) = delete;
    WorkerLatch& operator=(const WorkerLatch&) = delete;

    [[nodiscard]] Guard Acquire() noexcept
    {
        const std::lock_guard lock(mutex_);
        ++in_flight_;
        return Guard{ this };
    }

    void Wait() noexcept
    {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] {
            return in_flight_ == 0;
        });
    }

private:
    int in_flight_ = 0;
    std::mutex mutex_;
    std::condition_variable cv_;
};
