#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <vector>

namespace edge {

// 线程安全有界环形队列（支持实时非阻塞入队 + 满队丢弃计数 + 超时批量出队）
template <typename T>
class BoundedRingQueue {
public:
    explicit BoundedRingQueue(size_t capacity)
        : buf_(capacity), cap_(capacity) {}

    // 采集线程调用：绝不阻塞串口，队列满时记录 drop 并返回 false
    bool try_push(T item) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopped_ || count_ == cap_) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            buf_[tail_] = std::move(item);
            tail_ = (tail_ + 1) % cap_;
            ++count_;
        }
        cv_.notify_one();
        return true;
    }

    // 离线回放/阻塞生产模式：队列满时等待消费者腾出空间，保证回放零丢帧
    bool push_blocking(T item) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_not_full_.wait(lk, [&]() { return stopped_ || count_ < cap_; });
            if (stopped_) return false;
            buf_[tail_] = std::move(item);
            tail_ = (tail_ + 1) % cap_;
            ++count_;
        }
        cv_.notify_one();
        return true;
    }

    // 落盘线程调用：攒满 max_batch 条或达到 timeout 超时即批量返回（供 SQLite 批量事务使用）
    size_t pop_batch(std::vector<T>& out, size_t max_batch, std::chrono::milliseconds timeout) {
        out.clear();
        std::unique_lock<std::mutex> lk(mu_);
        auto deadline = std::chrono::steady_clock::now() + timeout;

        // while 防止虚假唤醒；要么攒够一批、要么超时且有数据、要么收到停机信号
        while (!stopped_ && count_ < max_batch) {
            if (cv_.wait_until(lk, deadline) == std::cv_status::timeout) {
                break;
            }
        }
        while (count_ > 0 && out.size() < max_batch) {
            out.push_back(std::move(buf_[head_]));
            head_ = (head_ + 1) % cap_;
            --count_;
        }
        if (!out.empty()) {
            cv_not_full_.notify_all();
        }
        return out.size();
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopped_ = true;
        }
        cv_.notify_all();
        cv_not_full_.notify_all();
    }

    bool stopped_and_empty() const {
        std::lock_guard<std::mutex> lk(mu_);
        return stopped_ && count_ == 0;
    }

    uint64_t dropped_count() const { return dropped_.load(std::memory_order_relaxed); }

private:
    std::vector<T> buf_;
    const size_t cap_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    bool stopped_ = false;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable cv_not_full_;
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace edge
