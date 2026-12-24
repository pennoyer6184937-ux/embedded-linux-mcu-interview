#include "db_writer.hpp"

#include <algorithm>

namespace edge {

DbWriter::DbWriter(StorageSqlite& db, size_t queue_capacity, size_t batch_size,
                   std::chrono::milliseconds flush_interval)
    : db_(db),
      ring_(queue_capacity),
      cap_(queue_capacity),
      batch_size_(batch_size),
      flush_interval_(flush_interval) {}

DbWriter::~DbWriter() { stop_and_drain(); }

void DbWriter::start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (started_) return;
    stopped_ = false;
    started_ = true;
    worker_ = std::thread(&DbWriter::worker_loop, this);
}

void DbWriter::stop_and_drain() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_) return;
        stopped_ = true;
    }
    cv_consumer_.notify_all();
    cv_not_full_.notify_all();
    cv_flush_done_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lk(mu_);
    started_ = false;
}

bool DbWriter::try_enqueue(ImuSample sample) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopped_ || count_ == cap_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ++enqueued_seq_;
        ring_[tail_].order_seq = enqueued_seq_;
        ring_[tail_].sample = std::move(sample);
        tail_ = (tail_ + 1) % cap_;
        ++count_;
        if (count_ >= batch_size_) {
            notify = true;
        }
    }
    if (notify) {
        cv_consumer_.notify_one();
    }
    return true;
}

bool DbWriter::enqueue_blocking(ImuSample sample) {
    bool notify = false;
    {
        std::unique_lock<std::mutex> lk(mu_);
        cv_not_full_.wait(lk, [&]() { return stopped_ || count_ < cap_; });
        if (stopped_) return false;
        ++enqueued_seq_;
        ring_[tail_].order_seq = enqueued_seq_;
        ring_[tail_].sample = std::move(sample);
        tail_ = (tail_ + 1) % cap_;
        ++count_;
        if (count_ >= batch_size_) {
            notify = true;
        }
    }
    if (notify) {
        cv_consumer_.notify_one();
    }
    return true;
}

uint64_t DbWriter::flush_and_wait() {
    std::unique_lock<std::mutex> lk(mu_);
    const uint64_t target = enqueued_seq_;
    if (target <= flushed_seq_) {
        return db_.committed_samples();
    }
    flush_target_seq_ = std::max(flush_target_seq_, target);
    lk.unlock();
    cv_consumer_.notify_one();

    lk.lock();
    cv_flush_done_.wait(lk, [&]() {
        return flushed_seq_ >= target || (stopped_ && count_ == 0);
    });
    return db_.committed_samples();
}

void DbWriter::worker_loop() {
    std::vector<ImuSample> batch;
    batch.reserve(batch_size_);

    while (true) {
        batch.clear();
        uint64_t batch_max_seq = 0;

        {
            std::unique_lock<std::mutex> lk(mu_);
            const auto deadline = std::chrono::steady_clock::now() + flush_interval_;

            while (!stopped_ &&
                   count_ < batch_size_ &&
                   !(flush_target_seq_ > flushed_seq_ && count_ > 0)) {
                if (cv_consumer_.wait_until(lk, deadline) == std::cv_status::timeout) {
                    break;
                }
            }

            if (count_ == 0) {
                if (stopped_) {
                    flushed_seq_ = enqueued_seq_;
                    lk.unlock();
                    cv_flush_done_.notify_all();
                    break;
                }
                continue;
            }

            while (count_ > 0 && batch.size() < batch_size_) {
                batch_max_seq = ring_[head_].order_seq;
                batch.push_back(std::move(ring_[head_].sample));
                head_ = (head_ + 1) % cap_;
                --count_;
            }
        }
        cv_not_full_.notify_all();

        // 在锁外执行 SQLite 批量事务提交，绝不阻塞串口入队！
        const size_t n = batch.size();
        const size_t committed = db_.insert_samples_batch(batch);
        if (committed < n) {
            failed_.fetch_add(n - committed, std::memory_order_relaxed);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (batch_max_seq > flushed_seq_) {
                flushed_seq_ = batch_max_seq;
            }
        }
        cv_flush_done_.notify_all();
    }
}

}  // namespace edge
