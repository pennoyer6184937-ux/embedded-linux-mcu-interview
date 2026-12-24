#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

#include "bounded_queue.hpp"
#include "camera_service.hpp"
#include "epoll_reactor.hpp"
#include "event_exporter.hpp"
#include "protocol.hpp"
#include "s05_verify.hpp"
#include "s06_verify.hpp"
#include "serial_ingest.hpp"
#include "storage_sqlite.hpp"
#include "v4l2_camera.hpp"
#include "v4l2_ring_buffer.hpp"

namespace {

int64_t now_mono_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

std::atomic<bool> g_cli_stop{false};

void cli_sig_handler(int) {
    g_cli_stop.store(true, std::memory_order_relaxed);
}

int run_offline_replay(const std::string& bin_path, const std::string& db_path) {
    using namespace edge;

    std::ifstream fin(bin_path, std::ios::binary);
    if (!fin) {
        std::fprintf(stderr, "[replay] cannot open binary file: %s\n", bin_path.c_str());
        return 1;
    }

    StorageSqlite db;
    if (!db.open(db_path)) {
        std::fprintf(stderr, "[replay] failed to open sqlite db: %s\n", db_path.c_str());
        return 1;
    }

    const uint64_t session_id = db.allocate_next_session_id();
    db.record_session_start(session_id, bin_path, now_mono_ns());

    BoundedRingQueue<ImuSample> sample_queue(2048);
    std::atomic<uint64_t> db_failed{0};

    std::thread db_thread([&]() {
        std::vector<ImuSample> batch;
        batch.reserve(100);
        while (!sample_queue.stopped_and_empty()) {
            size_t n = sample_queue.pop_batch(batch, 100, std::chrono::milliseconds(50));
            if (n > 0) {
                size_t committed = db.insert_samples_batch(batch);
                if (committed < n) {
                    db_failed.fetch_add(n - committed, std::memory_order_relaxed);
                }
            }
        }
    });

    FrameParser parser;
    SeqTracker16 seq_tracker;
    std::vector<RawFrame> frames;
    uint8_t chunk[173];

    uint64_t accepted = 0;
    uint64_t queue_drop = 0;
    uint64_t tilt_events = 0;
    uint64_t shock_frames = 0;
    bool prev_tilt = false;

    const auto t0 = std::chrono::steady_clock::now();
    while (fin) {
        fin.read(reinterpret_cast<char*>(chunk), sizeof(chunk));
        std::streamsize got = fin.gcount();
        if (got <= 0) break;

        frames.clear();
        parser.feed(chunk, static_cast<size_t>(got), frames);
        for (const auto& rf : frames) {
            if (rf.type != MsgType::kImuSample) continue;
            ImuSample sample;
            if (!decode_imu_sample(rf, now_mono_ns(), sample)) continue;
            sample.session_id = session_id;

            const SeqResult sr = seq_tracker.update(sample.seq);
            if (sr.status == SeqStatus::kDuplicate) continue;

            bool cur_tilt = (sample.alert_flags & 0x02U) != 0;
            if (cur_tilt && !prev_tilt) {
                ++tilt_events;
                std::printf("  [TILT #%llu] seq=%u tick=%u ms P=%.2f R=%.2f alert=0x%02X\n",
                            static_cast<unsigned long long>(tilt_events),
                            sample.seq, sample.mcu_tick_ms,
                            sample.pitch_cdeg / 100.0, sample.roll_cdeg / 100.0,
                            sample.alert_flags);
            } else if (!cur_tilt && prev_tilt) {
                std::printf("  [RECOVER]   seq=%u tick=%u ms P=%.2f R=%.2f alert=0x%02X\n",
                            sample.seq, sample.mcu_tick_ms,
                            sample.pitch_cdeg / 100.0, sample.roll_cdeg / 100.0,
                            sample.alert_flags);
            }
            prev_tilt = cur_tilt;
            if ((sample.alert_flags & 0x01U) != 0) ++shock_frames;

            ++accepted;
            if (!sample_queue.push_blocking(sample)) {
                ++queue_drop;
            }
        }
    }

    sample_queue.stop();
    db_thread.join();
    db.record_session_end(session_id, now_mono_ns(), accepted, seq_tracker.gaps(),
                          parser.crc_errors(), seq_tracker.wraparounds());
    const uint64_t committed = db.committed_samples();
    const uint64_t failed = db_failed.load();
    db.close();

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    const bool conservation_ok = (accepted == queue_drop + committed + failed);

    std::printf("\n=== RK3568 C++17 Offline Replay Report ===\n");
    std::printf("session_id      : %llu\n", static_cast<unsigned long long>(session_id));
    std::printf("accepted_frames : %llu\n", static_cast<unsigned long long>(accepted));
    std::printf("crc_errors      : %llu\n", static_cast<unsigned long long>(parser.crc_errors()));
    std::printf("seq_gaps        : %llu\n", static_cast<unsigned long long>(seq_tracker.gaps()));
    std::printf("seq_wraparounds : %llu\n", static_cast<unsigned long long>(seq_tracker.wraparounds()));
    std::printf("tilt_events     : %llu\n", static_cast<unsigned long long>(tilt_events));
    std::printf("queue_drop      : %llu\n", static_cast<unsigned long long>(queue_drop));
    std::printf("db_committed    : %llu\n", static_cast<unsigned long long>(committed));
    std::printf("db_failed       : %llu\n", static_cast<unsigned long long>(failed));
    std::printf("conservation_ok : %s\n", conservation_ok ? "YES" : "NO");
    std::printf("elapsed_ms      : %lld ms\n", static_cast<long long>(elapsed_ms));
    return conservation_ok ? 0 : 2;
}

int run_live_serial(const std::string& dev_path, int baud_rate, int duration_sec,
                    const std::string& db_path) {
    using namespace edge;

    g_cli_stop.store(false);
    ::signal(SIGINT, cli_sig_handler);
    ::signal(SIGTERM, cli_sig_handler);

    StorageSqlite db;
    if (!db.open(db_path)) {
        std::fprintf(stderr, "[serial] failed to open sqlite db: %s\n", db_path.c_str());
        return 1;
    }

    BoundedRingQueue<ImuSample> sample_queue(2048);
    std::atomic<uint64_t> db_failed{0};

    std::thread db_thread([&]() {
        std::vector<ImuSample> batch;
        batch.reserve(100);
        while (!sample_queue.stopped_and_empty()) {
            size_t n = sample_queue.pop_batch(batch, 100, std::chrono::milliseconds(200));
            if (n > 0) {
                size_t committed = db.insert_samples_batch(batch);
                if (committed < n) {
                    db_failed.fetch_add(n - committed, std::memory_order_relaxed);
                }
            }
        }
    });

    SerialIngestCallbacks cb;
    cb.alloc_session_id = [&]() { return db.allocate_next_session_id(); };
    cb.on_session_start = [&](uint64_t sid, const std::string& dev, int64_t mono_ns) {
        db.record_session_start(sid, dev, mono_ns);
    };
    cb.on_session_end = [&](const SerialSessionSummary& s) {
        db.record_session_end(s.session_id, s.ended_mono_ns, s.accepted_frames,
                              s.seq_gaps, s.crc_errors, s.seq_wraparounds);
    };

    std::printf("=== S04 Live Serial Ingest (%s @ %d, duration=%ds, db=%s) ===\n",
                dev_path.c_str(), baud_rate, duration_sec, db_path.c_str());
    std::fflush(stdout);

    auto sessions = run_serial_ingest(dev_path, baud_rate, duration_sec, g_cli_stop, sample_queue, cb);

    sample_queue.stop();
    db_thread.join();
    const uint64_t committed = db.committed_samples();
    const uint64_t failed = db_failed.load();
    db.close();

    uint64_t total_accepted = 0;
    uint64_t total_drop = 0;
    uint64_t total_crc = 0;
    uint64_t total_gaps = 0;
    uint64_t total_wraps = 0;
    uint64_t total_tilts = 0;
    for (const auto& s : sessions) {
        total_accepted += s.accepted_frames;
        total_drop += s.queue_drop;
        total_crc += s.crc_errors;
        total_gaps += s.seq_gaps;
        total_wraps += s.seq_wraparounds;
        total_tilts += s.tilt_events;
    }
    const bool conservation_ok = (total_accepted == total_drop + committed + failed);

    std::printf("\n=== S04 Live Serial Summary ===\n");
    std::printf("sessions_count  : %zu\n", sessions.size());
    std::printf("total_accepted  : %llu\n", static_cast<unsigned long long>(total_accepted));
    std::printf("total_crc_err   : %llu\n", static_cast<unsigned long long>(total_crc));
    std::printf("total_seq_gaps  : %llu\n", static_cast<unsigned long long>(total_gaps));
    std::printf("total_wraps     : %llu\n", static_cast<unsigned long long>(total_wraps));
    std::printf("total_tilts     : %llu\n", static_cast<unsigned long long>(total_tilts));
    std::printf("total_drop      : %llu\n", static_cast<unsigned long long>(total_drop));
    std::printf("db_committed    : %llu\n", static_cast<unsigned long long>(committed));
    std::printf("db_failed       : %llu\n", static_cast<unsigned long long>(failed));
    std::printf("conservation_ok : %s (accepted == drop + committed + failed)\n",
                conservation_ok ? "YES" : "NO");
    return conservation_ok ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
    using namespace edge;

    bool test_seq16 = false;
    bool test_s05 = false;
    bool bench_sqlite = false;
    bool test_flush = false;
    bool test_s08_unit = false;
    bool test_s10_crash = false;
    bool run_fusion = false;
    std::string replay_path;
    std::string serial_dev;
    std::string serial_daemon_dev;
    std::string cam_dev;
    std::string s08_cam_dev;
    std::string out_jpg = "./data/s07_ov8858.jpg";
    std::string out_dir = "./data/s08_event_demo";
    std::string export_dir = "./data/events";
    std::string db_path = "./edge_recorder.db";
    int baud_rate = 115200;
    int duration_sec = 0;
    int cam_frames = 300;
    int max_events = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--test-seq16") == 0) {
            test_seq16 = true;
        } else if (std::strcmp(argv[i], "--test-s05") == 0) {
            test_s05 = true;
        } else if (std::strcmp(argv[i], "--bench-sqlite") == 0) {
            bench_sqlite = true;
        } else if (std::strcmp(argv[i], "--test-flush") == 0) {
            test_flush = true;
        } else if (std::strcmp(argv[i], "--test-s08-unit") == 0) {
            test_s08_unit = true;
        } else if (std::strcmp(argv[i], "--test-s10-crash") == 0) {
            test_s10_crash = true;
        } else if (std::strcmp(argv[i], "--test-s08-cam") == 0 && i + 1 < argc) {
            s08_cam_dev = argv[++i];
        } else if (std::strcmp(argv[i], "--run-fusion") == 0) {
            run_fusion = true;
        } else if (std::strcmp(argv[i], "--export-dir") == 0 && i + 1 < argc) {
            export_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--max-events") == 0 && i + 1 < argc) {
            max_events = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--replay") == 0 && i + 1 < argc) {
            replay_path = argv[++i];
        } else if (std::strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
            serial_dev = argv[++i];
        } else if (std::strcmp(argv[i], "--serial-daemon") == 0 && i + 1 < argc) {
            serial_daemon_dev = argv[++i];
        } else if (std::strcmp(argv[i], "--capture-cam") == 0 && i + 1 < argc) {
            cam_dev = argv[++i];
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            cam_frames = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--out-jpg") == 0 && i + 1 < argc) {
            out_jpg = argv[++i];
        } else if (std::strcmp(argv[i], "--baud") == 0 && i + 1 < argc) {
            baud_rate = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            duration_sec = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--db") == 0 && i + 1 < argc) {
            db_path = argv[++i];
        }
    }

    if (test_seq16) {
        return run_seq16_unit_tests();
    }
    if (test_s05) {
        return run_s05_conservation_tests();
    }
    if (bench_sqlite) {
        return run_s06_sqlite_benchmark("./data");
    }
    if (test_flush) {
        return run_s06_flush_tests("./data/s06_flush_test.db");
    }
    if (test_s08_unit) {
        return run_s08_pool_unit_tests();
    }
    if (test_s10_crash) {
        return run_s10_crash_recovery_tests("./data/s10_crash_test");
    }
    if (!s08_cam_dev.empty()) {
        return run_s08_live_event_test(s08_cam_dev, out_dir);
    }
    if (run_fusion) {
        const std::string sdev = serial_dev.empty() ? "/dev/ttyACM0" : serial_dev;
        const std::string cdev = cam_dev.empty() ? "/dev/video0" : cam_dev;
        return run_s09_fusion_daemon(sdev, baud_rate, cdev, db_path, export_dir, max_events);
    }
    if (!replay_path.empty()) {
        return run_offline_replay(replay_path, db_path);
    }
    if (!serial_dev.empty()) {
        return run_live_serial(serial_dev, baud_rate, duration_sec, db_path);
    }
    if (!serial_daemon_dev.empty()) {
        return run_s06_signalfd_daemon(serial_daemon_dev, baud_rate, db_path);
    }
    if (!cam_dev.empty()) {
        return run_s07_camera_capture(cam_dev, 640, 480,
                                      static_cast<uint32_t>(cam_frames > 0 ? cam_frames : 300),
                                      out_jpg);
    }

    // 关键：必须在创建任何工作线程之前屏蔽信号，确保子线程自动继承屏蔽集合
    ::signal(SIGPIPE, SIG_IGN);
    sigset_t sigmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGINT);
    sigaddset(&sigmask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &sigmask, nullptr) != 0) {
        std::fprintf(stderr, "[main] failed to block signals\n");
        return 1;
    }

    StorageSqlite db;
    if (!db.open(db_path)) {
        std::fprintf(stderr, "[main] failed to open sqlite db\n");
        return 1;
    }

    BoundedRingQueue<ImuSample> sample_queue(1024);
    PreEventFramePool frame_pool(/*capacity=*/18, /*max_frame_bytes=*/640 * 480 * 3 / 2);

    std::thread db_thread([&]() {
        std::vector<ImuSample> batch;
        batch.reserve(100);
        while (!sample_queue.stopped_and_empty()) {
            size_t n = sample_queue.pop_batch(batch, 100, std::chrono::milliseconds(500));
            if (n > 0) {
                db.insert_samples_batch(1, batch);
            }
        }
        std::fprintf(stderr, "[db] flushed and exited cleanly. total_committed=%llu\n",
                     static_cast<unsigned long long>(db.committed_samples()));
    });

    EpollReactor reactor(/*port=*/9002, /*export_dir=*/"./exports", /*max_conns=*/32);
    if (!reactor.init()) {
        std::fprintf(stderr, "[main] reactor init failed\n");
        sample_queue.stop();
        db_thread.join();
        return 1;
    }

    std::fprintf(stderr, "[main] RK3568 edge_recorder started on port 9002\n");
    reactor.run();

    sample_queue.stop();
    db_thread.join();
    db.close();
    return 0;
}
