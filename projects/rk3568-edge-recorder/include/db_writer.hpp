#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "protocol.hpp"
#include "storage_sqlite.hpp"

namespace edge {

// 单写者 SQLite 异步落盘服务：
// - 实时串口非阻塞 try_enqueue() 防背压，离线/测试支持 blocking enqueue
// - 攒满 batch_size 或 flush_interval_ms 打包单事务提交
// - 支持有序 Flush 确认接口 flush_and_wait()：保证在此之前入队的所有样本已 COMMIT 落盘后才返回（供 S09 事件打包调用）
class DbWriter {
public:
    DbWriter(StorageSqlite& db, size_t queue_capacity = 2048,
             size_t batch_size = 100,
             std::chrono::milliseconds flush_interval = std::chrono::milliseconds(500));
    ~DbWriter();

    DbWriter(const DbWriter&) = delete;
    DbWriter& operator=(const DbWriter&) = delete;

    void start();
    void stop_and_drain();

    bool try_enqueue(ImuSample sample);
    bool enqueue_blocking(ImuSample sample);

    // 有序 Flush 栅栏：立即唤醒写线程将此前所有已入队样本提交落盘，并返回当前总提交条数
    uint64_t flush_and_wait();

    uint64_t dropped_count() const { return dropped_.load(std::memory_order_relaxed); }
    uint64_t failed_count() const { return failed_.load(std::memory_order_relaxed); }
    uint64_t committed_count() const { return db_.committed_samples(); }

private:
    struct QueueItem {
        uint64_t order_seq = 0;
        ImuSample sample;
    };

    void worker_loop();

    StorageSqlite& db_;
    std::vector<QueueItem> ring_;
    const size_t cap_;
    const size_t batch_size_;
    const std::chrono::milliseconds flush_interval_;

    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    uint64_t enqueued_seq_ = 0;
    uint64_t flushed_seq_ = 0;
    uint64_t flush_target_seq_ = 0;
    bool stopped_ = false;
    bool started_ = false;

    mutable std::mutex mu_;
    std::condition_variable cv_consumer_;
    std::condition_variable cv_not_full_;
    std::condition_variable cv_flush_done_;

    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> failed_{0};
    std::thread worker_;
};

}  // namespace edge
