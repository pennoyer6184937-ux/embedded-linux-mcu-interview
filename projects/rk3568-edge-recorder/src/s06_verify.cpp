#include "s06_verify.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <poll.h>
#include <string>
#include <sys/signalfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "db_writer.hpp"
#include "protocol.hpp"
#include "serial_ingest.hpp"
#include "storage_sqlite.hpp"

namespace edge {

namespace {

ImuSample make_sample(uint64_t sid, uint16_t seq) {
    ImuSample s;
    s.session_id = sid;
    s.seq = seq;
    s.mcu_tick_ms = static_cast<uint32_t>(seq) * 5U;
    s.host_mono_ns = static_cast<int64_t>(seq) * 5000000LL;
    s.ax = 12;
    s.ay = -18;
    s.az = 4096;
    return s;
}

void unlink_db(const std::string& p) {
    ::unlink(p.c_str());
    ::unlink((p + "-wal").c_str());
    ::unlink((p + "-shm").c_str());
    ::unlink((p + "-journal").c_str());
}

struct BenchRow {
    const char* name;
    size_t rows;
    size_t batch_size;
    double elapsed_ms;
    double rows_per_sec;
    double ms_per_row;
};

BenchRow run_one_bench(const char* name, const std::string& db_path,
                       const std::string& journal_mode, const std::string& sync_mode,
                       size_t total_rows, size_t batch_size) {
    unlink_db(db_path);
    StorageSqlite db;
    assert(db.open_with_pragmas(db_path, journal_mode, sync_mode));

    std::vector<ImuSample> batch;
    batch.reserve(batch_size);

    const auto t0 = std::chrono::steady_clock::now();
    size_t done = 0;
    while (done < total_rows) {
        batch.clear();
        const size_t n = std::min(batch_size, total_rows - done);
        for (size_t i = 0; i < n; ++i) {
            batch.push_back(make_sample(1, static_cast<uint16_t>((done + i + 1) & 0xFFFFU)));
        }
        size_t ok = db.insert_samples_batch(batch);
        assert(ok == n);
        done += n;
    }
    const auto t1 = std::chrono::steady_clock::now();
    assert(db.count_samples_in_db() == total_rows);
    db.close();
    unlink_db(db_path);

    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double rps = (elapsed_ms > 0.0) ? (static_cast<double>(total_rows) * 1000.0 / elapsed_ms) : 0.0;
    return BenchRow{name, total_rows, batch_size, elapsed_ms, rps, elapsed_ms / static_cast<double>(total_rows)};
}

}  // namespace

int run_s06_sqlite_benchmark(const std::string& dir) {
    std::printf("=== S06 Real-eMMC SQLite Single vs Batch Transaction Benchmark ===\n");
    std::printf("Directory: %s\n", dir.c_str());
    std::fflush(stdout);

    std::vector<BenchRow> rows;
    // 1. 默认 SQLite 基线：DELETE + FULL 单条提交（200 条防止 eMMC 耗时过长）
    rows.push_back(run_one_bench("DELETE + FULL   | single (1/tx)",
                                 dir + "/s06_b1.db", "DELETE", "FULL", 200, 1));
    // 2. WAL + NORMAL 单条提交（1,000 条）
    rows.push_back(run_one_bench("WAL    + NORMAL | single (1/tx)",
                                 dir + "/s06_b2.db", "WAL", "NORMAL", 1000, 1));
    // 3. WAL + NORMAL 100 条批量提交（1,000 条）
    rows.push_back(run_one_bench("WAL    + NORMAL | batch (100/tx)",
                                 dir + "/s06_b3.db", "WAL", "NORMAL", 1000, 100));
    // 4. WAL + NORMAL 100 条批量持续压测（10,000 条）
    rows.push_back(run_one_bench("WAL    + NORMAL | batch (100/tx) 10k",
                                 dir + "/s06_b4.db", "WAL", "NORMAL", 10000, 100));

    std::printf("\n%-38s | %6s | %9s | %10s | %12s\n",
                "Mode", "Rows", "Total(ms)", "Throughput", "Amort(ms/row)");
    std::printf("---------------------------------------+--------+-----------+------------+-------------\n");
    for (const auto& r : rows) {
        std::printf("%-38s | %6zu | %9.2f | %8.0f/s | %11.4f\n",
                    r.name, r.rows, r.elapsed_ms, r.rows_per_sec, r.ms_per_row);
    }

    const double speedup_vs_def = rows[2].rows_per_sec / rows[0].rows_per_sec;
    const double speedup_vs_wal1 = rows[2].rows_per_sec / rows[1].rows_per_sec;
    std::printf("\nSpeedup (WAL+NORMAL 100/tx vs DELETE+FULL 1/tx): %.1fx throughput\n", speedup_vs_def);
    std::printf("Speedup (WAL+NORMAL 100/tx vs WAL+NORMAL 1/tx) : %.1fx throughput\n", speedup_vs_wal1);
    std::printf("NOTE: Batch commit increases throughput & lowers amortized flush cost (at trade-off of batch visibility delay).\n");
    return 0;
}

int run_s06_flush_tests(const std::string& db_path) {
    std::printf("=== S06 DbWriter Ordered Flush Confirmation Tests ===\n");
    unlink_db(db_path);

    StorageSqlite db;
    assert(db.open(db_path));

    // 故意设超长 5000ms 超时：证明 flush_and_wait() 是靠有序栅栏立即唤醒，而不是傻等超时！
    DbWriter writer(db, /*cap=*/2048, /*batch_size=*/100, std::chrono::milliseconds(5000));
    writer.start();

    // Case 1: 写入 37 条（< 100 批阈值），调用 flush_and_wait() 应毫秒级立即落盘！
    for (uint16_t i = 1; i <= 37; ++i) {
        assert(writer.enqueue_blocking(make_sample(1, i)));
    }
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t c1 = writer.flush_and_wait();
    const double ms1 = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    const uint64_t sql1 = db.count_samples_in_db();
    assert(c1 == 37 && sql1 == 37 && ms1 < 1000.0);
    std::printf("[PASS] Case 1 (partial batch 37 < 100): flush_ms=%.2f ms, committed=%llu, sql=%llu\n",
                ms1, static_cast<unsigned long long>(c1), static_cast<unsigned long long>(sql1));

    // Case 2: 再写入 145 条（跨 100 + 45 两批），flush_and_wait() 后应精确 182 条！
    for (uint16_t i = 38; i <= 182; ++i) {
        assert(writer.enqueue_blocking(make_sample(1, i)));
    }
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t c2 = writer.flush_and_wait();
    const double ms2 = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t1).count();
    const uint64_t sql2 = db.count_samples_in_db();
    assert(c2 == 182 && sql2 == 182 && ms2 < 1000.0);
    std::printf("[PASS] Case 2 (multi-batch 100+45):    flush_ms=%.2f ms, committed=%llu, sql=%llu\n",
                ms2, static_cast<unsigned long long>(c2), static_cast<unsigned long long>(sql2));

    // Case 3: 并发生产 500 条中途插入 flush_and_wait()，验证返回瞬间已提交 >= 目标且最终全齐 682！
    std::atomic<bool> mid_checked{false};
    std::thread prod([&]() {
        for (uint16_t i = 183; i <= 682; ++i) {
            assert(writer.enqueue_blocking(make_sample(1, i)));
            if (i == 350) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    const uint64_t c_mid = writer.flush_and_wait();
    const uint64_t sql_mid = db.count_samples_in_db();
    assert(sql_mid >= c_mid);
    mid_checked.store(true);
    prod.join();

    const uint64_t c3 = writer.flush_and_wait();
    const uint64_t sql3 = db.count_samples_in_db();
    assert(mid_checked.load() && c3 == 682 && sql3 == 682);
    std::printf("[PASS] Case 3 (concurrent stream + mid flush): mid=%llu(sql=%llu), final=%llu(sql=%llu)\n",
                static_cast<unsigned long long>(c_mid), static_cast<unsigned long long>(sql_mid),
                static_cast<unsigned long long>(c3), static_cast<unsigned long long>(sql3));

    writer.stop_and_drain();
    db.close();
    unlink_db(db_path);
    std::printf("ALL 3 S06 ORDERED FLUSH TESTS PASSED!\n");
    return 0;
}

int run_s06_signalfd_daemon(const std::string& dev_path, int baud_rate,
                            const std::string& db_path) {
    // 铁律：在创建任何工作线程之前屏蔽 SIGINT/SIGTERM，让所有子线程自动继承屏蔽集！
    ::signal(SIGPIPE, SIG_IGN);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
        std::fprintf(stderr, "[s06] pthread_sigmask failed\n");
        return 1;
    }

    int sfd = ::signalfd(-1, &mask, SFD_CLOEXEC);
    if (sfd < 0) {
        std::fprintf(stderr, "[s06] signalfd failed\n");
        return 1;
    }

    StorageSqlite db;
    if (!db.open(db_path)) {
        std::fprintf(stderr, "[s06] failed to open db: %s\n", db_path.c_str());
        ::close(sfd);
        return 1;
    }

    DbWriter writer(db, /*cap=*/2048, /*batch_size=*/100, std::chrono::milliseconds(500));
    writer.start();

    std::atomic<bool> stop_flag{false};
    std::vector<SerialSessionSummary> sessions;

    SerialIngestCallbacks cb;
    cb.alloc_session_id = [&]() { return db.allocate_next_session_id(); };
    cb.on_session_start = [&](uint64_t sid, const std::string& dev, int64_t mono_ns) {
        db.record_session_start(sid, dev, mono_ns);
    };
    cb.on_session_end = [&](const SerialSessionSummary& s) {
        db.record_session_end(s.session_id, s.ended_mono_ns, s.accepted_frames,
                              s.seq_gaps, s.crc_errors, s.seq_wraparounds);
    };

    std::printf("=== S06 signalfd Graceful Shutdown Daemon (pid=%d, dev=%s, db=%s) ===\n",
                static_cast<int>(::getpid()), dev_path.c_str(), db_path.c_str());
    std::fflush(stdout);

    std::thread serial_thread([&]() {
        sessions = run_serial_ingest_fn(
            dev_path, baud_rate, /*duration_sec=*/0, stop_flag,
            [&](ImuSample s) { return writer.try_enqueue(std::move(s)); }, cb);
    });

    // 主线程同步阻塞等待 signalfd（绝不使用不安全的异步信号回调！）
    struct pollfd pfd {};
    pfd.fd = sfd;
    pfd.events = POLLIN;
    while (true) {
        int ret = ::poll(&pfd, 1, -1);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            struct signalfd_siginfo si {};
            ssize_t n = ::read(sfd, &si, sizeof(si));
            if (n == sizeof(si)) {
                std::printf("[s06] received signal %u (%s) via signalfd -> starting strict reverse shutdown!\n",
                            si.ssi_signo, si.ssi_signo == SIGTERM ? "SIGTERM" : "SIGINT");
                std::fflush(stdout);
                break;
            }
        }
    }

    // 严格逆序优雅停机：1. 停串口采集并回收 -> 2. 排空最后未满 100 条尾批落库并回收 -> 3. 对账关库关 FD
    stop_flag.store(true, std::memory_order_relaxed);
    if (serial_thread.joinable()) {
        serial_thread.join();
    }
    writer.stop_and_drain();

    uint64_t total_accepted = 0;
    uint64_t total_crc = 0;
    uint64_t total_gaps = 0;
    for (const auto& s : sessions) {
        total_accepted += s.accepted_frames;
        total_crc += s.crc_errors;
        total_gaps += s.seq_gaps;
    }
    const uint64_t q_drop = writer.dropped_count();
    const uint64_t committed = writer.committed_count();
    const uint64_t failed = writer.failed_count();
    const uint64_t sql_rows = db.count_samples_in_db();
    const bool conservation_ok = (total_accepted == q_drop + committed + failed) && (sql_rows >= committed);

    db.close();
    ::close(sfd);

    std::printf("\n=== S06 Graceful Shutdown Report ===\n");
    std::printf("accepted_frames : %llu\n", static_cast<unsigned long long>(total_accepted));
    std::printf("crc_errors      : %llu\n", static_cast<unsigned long long>(total_crc));
    std::printf("seq_gaps        : %llu\n", static_cast<unsigned long long>(total_gaps));
    std::printf("queue_drop      : %llu\n", static_cast<unsigned long long>(q_drop));
    std::printf("db_committed    : %llu (sql_rows=%llu)\n",
                static_cast<unsigned long long>(committed),
                static_cast<unsigned long long>(sql_rows));
    std::printf("db_failed       : %llu\n", static_cast<unsigned long long>(failed));
    std::printf("conservation_ok : %s\n", conservation_ok ? "YES" : "NO");
    std::printf("exit_code       : %d\n", conservation_ok ? 0 : 2);
    std::fflush(stdout);
    return conservation_ok ? 0 : 2;
}

}  // namespace edge
