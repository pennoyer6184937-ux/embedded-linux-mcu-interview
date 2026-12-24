#include "s05_verify.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "bounded_queue.hpp"
#include "protocol.hpp"
#include "storage_sqlite.hpp"

namespace edge {

namespace {

ImuSample make_dummy_sample(uint64_t sid, uint16_t seq) {
    ImuSample s;
    s.session_id = sid;
    s.seq = seq;
    s.mcu_tick_ms = static_cast<uint32_t>(seq) * 5U;
    s.host_mono_ns = static_cast<int64_t>(seq) * 5000000LL;
    s.az = 4096;
    return s;
}

void remove_db_files(const std::string& path) {
    ::unlink(path.c_str());
    ::unlink((path + "-wal").c_str());
    ::unlink((path + "-shm").c_str());
}

}  // namespace

int run_s05_conservation_tests(const std::string& db_prefix) {
    std::printf("=== S05 BoundedRingQueue + SQLite WAL Conservation Tests ===\n");

    // ------------------------------------------------------------------
    // Case 1: 队列满丢弃背压测试（小容量 64 + 慢速消费者 + 高速非阻塞 try_push）
    // ------------------------------------------------------------------
    {
        const std::string db_path = db_prefix + "_case1_drop.db";
        remove_db_files(db_path);

        StorageSqlite db;
        assert(db.open(db_path));

        BoundedRingQueue<ImuSample> queue(64);
        std::atomic<uint64_t> db_failed{0};

        std::thread consumer([&]() {
            std::vector<ImuSample> batch;
            batch.reserve(32);
            while (!queue.stopped_and_empty()) {
                size_t n = queue.pop_batch(batch, 32, std::chrono::milliseconds(20));
                if (n > 0) {
                    // 故意模拟 eMMC 瞬时抖动 8ms，制造真实队列满背压
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                    size_t committed = db.insert_samples_batch(batch);
                    if (committed < n) {
                        db_failed.fetch_add(n - committed, std::memory_order_relaxed);
                    }
                }
            }
        });

        constexpr uint64_t kTotal = 2000;
        uint64_t accepted = 0;
        uint64_t dropped_by_caller = 0;
        for (uint64_t i = 0; i < kTotal; ++i) {
            ++accepted;
            if (!queue.try_push(make_dummy_sample(1, static_cast<uint16_t>(i + 1)))) {
                ++dropped_by_caller;
            }
            if ((i % 25) == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }

        queue.stop();
        consumer.join();

        const uint64_t q_drop = queue.dropped_count();
        const uint64_t committed = db.committed_samples();
        const uint64_t failed = db_failed.load();
        const uint64_t sql_rows = db.count_samples_in_db();
        db.close();

        assert(q_drop == dropped_by_caller);
        assert(q_drop > 0);  // 确认确实触发了满队非阻塞丢弃
        assert(committed == sql_rows);
        assert(accepted == q_drop + committed + failed);

        std::printf("[PASS] Case 1 (Queue-Full Backpressure Drop): accepted=%llu drop=%llu committed=%llu(sql=%llu) failed=%llu -> CONSERVED!\n",
                    static_cast<unsigned long long>(accepted),
                    static_cast<unsigned long long>(q_drop),
                    static_cast<unsigned long long>(committed),
                    static_cast<unsigned long long>(sql_rows),
                    static_cast<unsigned long long>(failed));
    }

    // ------------------------------------------------------------------
    // Case 2: SQLite 批写中途故障注入 + 原子 ROLLBACK（零半批脏数据！）
    // ------------------------------------------------------------------
    {
        const std::string db_path = db_prefix + "_case2_rollback.db";
        remove_db_files(db_path);

        StorageSqlite db;
        assert(db.open(db_path));
        // 故意在第 3 批与第 7 批写到一半时注入失败并 ROLLBACK
        db.set_fail_batch_numbers({3, 7});

        BoundedRingQueue<ImuSample> queue(2048);
        std::atomic<uint64_t> db_failed{0};

        std::thread consumer([&]() {
            std::vector<ImuSample> batch;
            batch.reserve(100);
            while (!queue.stopped_and_empty()) {
                size_t n = queue.pop_batch(batch, 100, std::chrono::milliseconds(30));
                if (n > 0) {
                    size_t committed = db.insert_samples_batch(batch);
                    if (committed < n) {
                        db_failed.fetch_add(n - committed, std::memory_order_relaxed);
                    }
                }
            }
        });

        constexpr uint64_t kTotal = 1000;  // 恰好 10 批 × 100 条
        uint64_t accepted = 0;
        for (uint64_t i = 0; i < kTotal; ++i) {
            ++accepted;
            bool ok = queue.push_blocking(make_dummy_sample(2, static_cast<uint16_t>(i + 1)));
            assert(ok);
        }

        queue.stop();
        consumer.join();

        const uint64_t q_drop = queue.dropped_count();
        const uint64_t committed = db.committed_samples();
        const uint64_t failed = db_failed.load();
        const uint64_t sql_rows = db.count_samples_in_db();
        const uint64_t fail_batches = db.failed_batches();
        db.close();

        assert(q_drop == 0);
        assert(fail_batches == 2);
        assert(failed == 200);
        assert(committed == 800);
        assert(sql_rows == 800);  // 关键证明：失败批次整批原子回滚，零半批残留！
        assert(accepted == q_drop + committed + failed);

        std::printf("[PASS] Case 2 (SQLite Mid-Batch Fail & Atomic Rollback): accepted=%llu drop=%llu committed=%llu(sql=%llu) failed=%llu(batches=%llu) -> CONSERVED!\n",
                    static_cast<unsigned long long>(accepted),
                    static_cast<unsigned long long>(q_drop),
                    static_cast<unsigned long long>(committed),
                    static_cast<unsigned long long>(sql_rows),
                    static_cast<unsigned long long>(failed),
                    static_cast<unsigned long long>(fail_batches));
    }

    // ------------------------------------------------------------------
    // Case 3: 组合地狱模式（同时触发队列满丢弃 + 批写失败回滚 + 尾批不满 100 条优雅排空）
    // ------------------------------------------------------------------
    {
        const std::string db_path = db_prefix + "_case3_combined.db";
        remove_db_files(db_path);

        StorageSqlite db;
        assert(db.open(db_path));
        db.set_fail_batch_numbers({2, 5, 9});

        BoundedRingQueue<ImuSample> queue(128);
        std::atomic<uint64_t> db_failed{0};

        std::thread consumer([&]() {
            std::vector<ImuSample> batch;
            batch.reserve(100);
            while (!queue.stopped_and_empty()) {
                size_t n = queue.pop_batch(batch, 100, std::chrono::milliseconds(15));
                if (n > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    size_t committed = db.insert_samples_batch(batch);
                    if (committed < n) {
                        db_failed.fetch_add(n - committed, std::memory_order_relaxed);
                    }
                }
            }
        });

        constexpr uint64_t kTotal = 2537;  // 非 100 整数倍，验证不满 100 的尾批排空
        uint64_t accepted = 0;
        for (uint64_t i = 0; i < kTotal; ++i) {
            ++accepted;
            (void)queue.try_push(make_dummy_sample(3, static_cast<uint16_t>(i + 1)));
            if ((i % 40) == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(300));
            }
        }

        queue.stop();
        consumer.join();

        const uint64_t q_drop = queue.dropped_count();
        const uint64_t committed = db.committed_samples();
        const uint64_t failed = db_failed.load();
        const uint64_t sql_rows = db.count_samples_in_db();
        db.close();

        assert(q_drop > 0);
        assert(failed > 0);
        assert(committed == sql_rows);
        assert(accepted == q_drop + committed + failed);

        std::printf("[PASS] Case 3 (Combined Drop + Rollback + Partial Tail Drain): accepted=%llu drop=%llu committed=%llu(sql=%llu) failed=%llu -> CONSERVED!\n",
                    static_cast<unsigned long long>(accepted),
                    static_cast<unsigned long long>(q_drop),
                    static_cast<unsigned long long>(committed),
                    static_cast<unsigned long long>(sql_rows),
                    static_cast<unsigned long long>(failed));
    }

    std::printf("ALL 3 S05 CONSERVATION & FAULT-INJECTION TESTS PASSED!\n");
    return 0;
}

}  // namespace edge
