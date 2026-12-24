#include "camera_service.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sys/stat.h>
#include <time.h>

namespace edge {

namespace {

int64_t mono_now_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

bool ensure_dir_exists(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/" || cur == ".") continue;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

size_t get_file_size(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return 0;
    return static_cast<size_t>(st.st_size);
}

void update_atomic_max(std::atomic<uint64_t>& target, uint64_t val) {
    uint64_t prev = target.load(std::memory_order_relaxed);
    while (val > prev &&
           !target.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {
    }
}

}  // namespace

CameraCaptureService::CameraCaptureService(size_t pool_slots,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t target_pool_fps)
    : req_width_(width),
      req_height_(height),
      pool_interval_ns_(target_pool_fps > 0 ? (1000000000LL / target_pool_fps) : 200000000LL),
      pool_(pool_slots, static_cast<size_t>(width) * height * 3 / 2) {}

CameraCaptureService::~CameraCaptureService() {
    stop();
}

bool CameraCaptureService::start(const std::string& dev_path) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!cam_.open_and_start(dev_path, req_width_, req_height_, /*req_buf_count=*/4)) {
        return false;
    }
    raw_frames_.store(0, std::memory_order_relaxed);
    pool_frames_.store(0, std::memory_order_relaxed);
    poll_timeouts_.store(0, std::memory_order_relaxed);
    max_callback_us_.store(0, std::memory_order_relaxed);
    stop_req_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&CameraCaptureService::capture_loop, this);
    return true;
}

void CameraCaptureService::stop() {
    stop_req_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    cam_.stop_and_close();
    running_.store(false, std::memory_order_release);
}

void CameraCaptureService::capture_loop() {
    int64_t next_push_ns = 0;

    while (!stop_req_.load(std::memory_order_acquire)) {
        int rc = cam_.grab_frame(200, [&](const CameraFrameView& fv) {
            const int64_t cb_start = mono_now_ns();
            raw_frames_.fetch_add(1, std::memory_order_relaxed);

            // 5fps 降频锚点：每 200ms 取 1 帧进入 18 槽预录池（避免 33.3ms 抖动引起漂移）
            if (next_push_ns == 0 || fv.mono_ns >= next_push_ns) {
                if (pool_.push_frame(fv.seq, fv.mono_ns, fv.width, fv.height,
                                     fv.y_plane, fv.stride_y, fv.uv_plane, fv.stride_uv)) {
                    pool_frames_.fetch_add(1, std::memory_order_relaxed);
                }
                if (next_push_ns == 0) {
                    next_push_ns = fv.mono_ns + pool_interval_ns_;
                } else {
                    next_push_ns += pool_interval_ns_;
                    if (next_push_ns < fv.mono_ns) {
                        next_push_ns = fv.mono_ns + pool_interval_ns_;
                    }
                }
            }

            const uint64_t cb_us = static_cast<uint64_t>((mono_now_ns() - cb_start) / 1000LL);
            update_atomic_max(max_callback_us_, cb_us);
        });

        if (rc == 0) {
            poll_timeouts_.fetch_add(1, std::memory_order_relaxed);
        } else if (rc < 0) {
            break;
        }
    }
}

EventVideoWindow CameraCaptureService::capture_event_window(
    int64_t trigger_mono_ns,
    int64_t pre_ms,
    int64_t post_ms,
    const std::atomic<bool>& stop_flag) const {
    EventVideoWindow win;
    win.trigger_mono_ns = trigger_mono_ns;

    const int64_t pre_start = trigger_mono_ns - pre_ms * 1000000LL;
    const int64_t post_end = trigger_mono_ns + post_ms * 1000000LL;

    // 第 1 步：触发瞬间 T0 立刻冻结前窗，绝不让后续 1s 新帧把最老的事故前画面覆写掉！
    const int64_t t_pre0 = mono_now_ns();
    auto pre_frames = pool_.snapshot_window(pre_start, trigger_mono_ns);
    win.pre_snapshot_us = (mono_now_ns() - t_pre0) / 1000LL;
    win.pre_count = pre_frames.size();

    // 第 2 步：等待后窗到达（留 80ms 裕量确保边界帧落池，期间响应 stop_flag 可优雅打断）
    const int64_t wait_until = post_end + 80000000LL;
    while (!stop_flag.load(std::memory_order_acquire) && mono_now_ns() < wait_until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // 第 3 步：快照后窗 (T0, T0 + post_ms]
    const int64_t t_post0 = mono_now_ns();
    auto post_frames = pool_.snapshot_window(trigger_mono_ns + 1, post_end);
    win.post_snapshot_us = (mono_now_ns() - t_post0) / 1000LL;
    win.post_count = post_frames.size();

    // 第 4 步：合并去重（按 frame_seq）并按单调时间升序
    win.frames.reserve(pre_frames.size() + post_frames.size());
    for (auto& f : pre_frames) {
        win.frames.push_back(std::move(f));
    }
    for (auto& f : post_frames) {
        bool dup = false;
        for (const auto& existing : win.frames) {
            if (existing.frame_seq == f.frame_seq) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            win.frames.push_back(std::move(f));
        }
    }
    std::sort(win.frames.begin(), win.frames.end(),
              [](const VideoFrameSlot& a, const VideoFrameSlot& b) {
                  if (a.mono_ns != b.mono_ns) return a.mono_ns < b.mono_ns;
                  return a.frame_seq < b.frame_seq;
              });
    return win;
}

JpegExportSummary CameraCaptureService::export_frames_to_jpegs(const EventVideoWindow& window,
                                                               const std::string& out_dir,
                                                               int quality) {
    JpegExportSummary summary;
    if (!ensure_dir_exists(out_dir)) {
        summary.failed_count = window.frames.size();
        return summary;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::ofstream csv(out_dir + "/frames_index.csv");
    if (csv) {
        csv << "index,frame_seq,mono_ns,rel_ms,width,height,filename,bytes\n";
    }

    for (size_t i = 0; i < window.frames.size(); ++i) {
        const auto& f = window.frames[i];
        const int64_t rel_ms = (f.mono_ns - window.trigger_mono_ns) / 1000000LL;

        char fname[96];
        std::snprintf(fname, sizeof(fname), "frame_%02zu_t%+05lldms.jpg",
                      i, static_cast<long long>(rel_ms));
        const std::string full_path = out_dir + "/" + fname;

        if (save_compact_nv12_to_jpeg(f.nv12_data.data(), f.width, f.height, full_path, quality)) {
            const size_t fbytes = get_file_size(full_path);
            ++summary.exported_count;
            summary.total_bytes += fbytes;

            ExportedFrameMeta meta;
            meta.index = i;
            meta.frame_seq = f.frame_seq;
            meta.mono_ns = f.mono_ns;
            meta.rel_ms = rel_ms;
            meta.width = f.width;
            meta.height = f.height;
            meta.filename = fname;
            meta.jpeg_bytes = fbytes;
            summary.files.push_back(meta);

            if (csv) {
                csv << i << "," << f.frame_seq << "," << f.mono_ns << "," << rel_ms << ","
                    << f.width << "," << f.height << "," << fname << "," << fbytes << "\n";
            }
        } else {
            ++summary.failed_count;
        }
    }

    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    summary.encode_total_ms = static_cast<double>(elapsed_us) / 1000.0;
    if (summary.exported_count > 0) {
        summary.encode_avg_ms = summary.encode_total_ms / static_cast<double>(summary.exported_count);
    }
    return summary;
}

CameraServiceStats CameraCaptureService::stats() const {
    CameraServiceStats s;
    s.raw_frames = raw_frames_.load(std::memory_order_relaxed);
    s.pool_frames = pool_frames_.load(std::memory_order_relaxed);
    s.poll_timeouts = poll_timeouts_.load(std::memory_order_relaxed);
    s.max_callback_us = max_callback_us_.load(std::memory_order_relaxed);
    s.pool = pool_.stats();
    return s;
}

int run_s08_pool_unit_tests() {
    std::printf("=== S08 PreEventFramePool Unit Tests ===\n");
    int passed = 0;
    const int total = 3;

    // Test 1: 硬件步幅 bytesperline=672 (32B padding) 逐行剥离验证
    {
        constexpr uint32_t W = 640, H = 480, STRIDE = 672;
        PreEventFramePool pool(/*capacity=*/18, static_cast<size_t>(W) * H * 3 / 2);
        std::vector<uint8_t> src_y(STRIDE * H, 0xEE);          // 行尾 padding 全填 0xEE 毒药字节
        std::vector<uint8_t> src_uv(STRIDE * (H / 2), 0xDD);   // UV 行尾 padding 全填 0xDD
        for (uint32_t r = 0; r < H; ++r) {
            std::memset(src_y.data() + r * STRIDE, static_cast<int>((r + 1) & 0x7F), W);
        }
        for (uint32_t r = 0; r < H / 2; ++r) {
            std::memset(src_uv.data() + r * STRIDE, static_cast<int>(0x80 + (r & 0x3F)), W);
        }

        bool ok = pool.push_frame(1, 1000000000LL, W, H, src_y.data(), STRIDE, src_uv.data(), STRIDE);
        auto snap = pool.snapshot_window(0, 2000000000LL);
        bool pixels_clean = ok && snap.size() == 1 && snap[0].stride == W;
        if (pixels_clean) {
            const uint8_t* y = snap[0].nv12_data.data();
            const uint8_t* uv = y + static_cast<size_t>(W) * H;
            for (uint32_t r = 0; r < H && pixels_clean; ++r) {
                uint8_t expected = static_cast<uint8_t>((r + 1) & 0x7F);
                if (y[r * W] != expected || y[r * W + (W - 1)] != expected) {
                    pixels_clean = false;
                }
            }
            for (uint32_t r = 0; r < H / 2 && pixels_clean; ++r) {
                uint8_t expected = static_cast<uint8_t>(0x80 + (r & 0x3F));
                if (uv[r * W] != expected || uv[r * W + (W - 1)] != expected) {
                    pixels_clean = false;
                }
            }
        }
        std::printf("  [Test 1] Stride padding strip (672->640)    : %s\n",
                    pixels_clean ? "PASS" : "FAIL");
        if (pixels_clean) ++passed;
    }

    // Test 2: 18 槽环形覆写计数与预分配内存核算
    {
        constexpr uint32_t W = 640, H = 480;
        const size_t frame_bytes = static_cast<size_t>(W) * H * 3 / 2;
        PreEventFramePool pool(/*capacity=*/18, frame_bytes);
        std::vector<uint8_t> dummy_y(W * H, 128);
        std::vector<uint8_t> dummy_uv(W * H / 2, 128);

        for (uint64_t seq = 1; seq <= 30; ++seq) {
            pool.push_frame(seq, static_cast<int64_t>(seq) * 200000000LL,
                            W, H, dummy_y.data(), W, dummy_uv.data(), W);
        }
        auto st = pool.stats();
        auto all = pool.snapshot_window(0, 100000000000LL);
        bool ok = (st.preallocated_bytes == 18 * frame_bytes) &&
                  (st.valid_count == 18) &&
                  (st.total_pushed == 30) &&
                  (st.overwritten == 12) &&
                  (all.size() == 18) &&
                  (all.front().frame_seq == 13) &&
                  (all.back().frame_seq == 30);
        std::printf("  [Test 2] 18-slot ring wrap (30->18, ovw=12) : %s (mem=%zu B, seq=%llu..%llu)\n",
                    ok ? "PASS" : "FAIL", st.preallocated_bytes,
                    all.empty() ? 0ULL : static_cast<unsigned long long>(all.front().frame_seq),
                    all.empty() ? 0ULL : static_cast<unsigned long long>(all.back().frame_seq));
        if (ok) ++passed;
    }

    // Test 3: T0 前窗冻结防覆写（18 槽池实现 23 帧 4.4s 连续前后窗）
    {
        constexpr uint32_t W = 64, H = 48;  // 轻量化验证边界逻辑
        PreEventFramePool pool(/*capacity=*/18, static_cast<size_t>(W) * H * 3 / 2);
        std::vector<uint8_t> dummy_y(W * H, 64);
        std::vector<uint8_t> dummy_uv(W * H / 2, 128);

        // 0..20 帧（200ms 间隔），T0 设在第 20 帧（4.0s）
        for (uint64_t seq = 1; seq <= 20; ++seq) {
            pool.push_frame(seq, static_cast<int64_t>(seq) * 200000000LL,
                            W, H, dummy_y.data(), W, dummy_uv.data(), W);
        }
        const int64_t t0 = 20 * 200000000LL;
        // T0 立刻冻结前窗 [T0-3.4s, T0] -> seq 3..20 共 18 帧
        auto pre = pool.snapshot_window(t0 - 3400000000LL, t0);

        // 继续推入 5 帧后窗 (seq 21..25)，此时池内 seq 3..7 已被覆写！
        for (uint64_t seq = 21; seq <= 25; ++seq) {
            pool.push_frame(seq, static_cast<int64_t>(seq) * 200000000LL,
                            W, H, dummy_y.data(), W, dummy_uv.data(), W);
        }
        auto post = pool.snapshot_window(t0 + 1, t0 + 1000000000LL);
        auto unfreezed_late = pool.snapshot_window(t0 - 3400000000LL, t0 + 1000000000LL);

        bool ok = (pre.size() == 18 && pre.front().frame_seq == 3 && pre.back().frame_seq == 20) &&
                  (post.size() == 5 && post.front().frame_seq == 21 && post.back().frame_seq == 25) &&
                  (unfreezed_late.size() == 18 && unfreezed_late.front().frame_seq == 8);
        std::printf("  [Test 3] Freeze-at-T0 avoids overwrite      : %s (pre=%zu + post=%zu = %zu frames vs late=%zu)\n",
                    ok ? "PASS" : "FAIL", pre.size(), post.size(),
                    pre.size() + post.size(), unfreezed_late.size());
        if (ok) ++passed;
    }

    std::printf("=== S08 Unit Test Summary: %d / %d PASSED ===\n", passed, total);
    return (passed == total) ? 0 : 1;
}

int run_s08_live_event_test(const std::string& dev_path, const std::string& out_dir) {
    std::printf("=== S08 Live OV8858 5fps x 18-Slot Pre-Event + Post-Event Test ===\n");
    std::printf("device  : %s\n", dev_path.c_str());
    std::printf("out_dir : %s\n", out_dir.c_str());

    CameraCaptureService cam_svc(/*pool_slots=*/18, /*width=*/640, /*height=*/480, /*target_pool_fps=*/5);
    if (!cam_svc.start(dev_path)) {
        std::fprintf(stderr, "[s08] failed to start CameraCaptureService on %s\n", dev_path.c_str());
        return 1;
    }

    const auto& fmt = cam_svc.format();
    std::printf("negotiated : %ux%u NV12, stride_y=%u, preallocated_pool=%zu B (%.2f MiB)\n",
                fmt.width, fmt.height, fmt.stride_y,
                cam_svc.stats().pool.preallocated_bytes,
                static_cast<double>(cam_svc.stats().pool.preallocated_bytes) / (1024.0 * 1024.0));

    // 预热 4.5s：既让 OV8858 ISP 3A 完全稳态，又让 18 槽循环池完整填满并发生环形覆写！
    std::printf("[s08] warming up 4.5s to fill & wrap 18-slot 5fps circular pool...\n");
    std::fflush(stdout);
    const auto warm_t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(4500));

    const auto pre_trig_stats = cam_svc.stats();
    const int64_t t0_ns = mono_now_ns();
    std::printf("[s08] >>> SIMULATED EVENT TRIGGER @ T0! (raw_frames=%llu, pool_pushed=%llu, overwritten=%llu)\n",
                static_cast<unsigned long long>(pre_trig_stats.raw_frames),
                static_cast<unsigned long long>(pre_trig_stats.pool.total_pushed),
                static_cast<unsigned long long>(pre_trig_stats.pool.overwritten));
    std::fflush(stdout);

    std::atomic<bool> stop_flag{false};
    // 抓取 [T0 - 3.6s, T0] 前窗（冻结） + (T0, T0 + 1.0s] 后窗
    auto window = cam_svc.capture_event_window(t0_ns, /*pre_ms=*/3600, /*post_ms=*/1000, stop_flag);

    // 重点验证：在 V4L2 采集线程持续 30fps 运行的同时，在主线程完全锁外批量压 JPEG！
    const uint64_t raw_before_jpg = cam_svc.stats().raw_frames;
    auto exp = CameraCaptureService::export_frames_to_jpegs(window, out_dir, /*quality=*/85);
    const uint64_t raw_after_jpg = cam_svc.stats().raw_frames;

    const auto total_sec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - warm_t0).count();
    const auto final_stats = cam_svc.stats();
    cam_svc.stop();

    const double raw_fps = total_sec > 0.0 ? static_cast<double>(final_stats.raw_frames) / total_sec : 0.0;
    const int64_t span_ms = window.frames.size() >= 2
        ? (window.frames.back().mono_ns - window.frames.front().mono_ns) / 1000000LL
        : 0;

    std::printf("\n=== S08 Live Pre+Post Event Summary ===\n");
    std::printf("pool_prealloc_bytes  : %zu B (%.2f MiB, 18 slots x 460800 B)\n",
                final_stats.pool.preallocated_bytes,
                static_cast<double>(final_stats.pool.preallocated_bytes) / (1024.0 * 1024.0));
    std::printf("total_raw_cam_frames : %llu (avg %.2f fps over %.2fs, timeouts=%llu)\n",
                static_cast<unsigned long long>(final_stats.raw_frames), raw_fps, total_sec,
                static_cast<unsigned long long>(final_stats.poll_timeouts));
    std::printf("max_dqbuf_cb_us      : %llu us (stride copy inside capture thread)\n",
                static_cast<unsigned long long>(final_stats.max_callback_us));
    std::printf("pool_pushed_total    : %llu (overwritten=%llu)\n",
                static_cast<unsigned long long>(final_stats.pool.total_pushed),
                static_cast<unsigned long long>(final_stats.pool.overwritten));
    std::printf("event_window_frames  : pre=%zu + post=%zu -> merged=%zu frames (span=%lld ms)\n",
                window.pre_count, window.post_count, window.frames.size(),
                static_cast<long long>(span_ms));
    std::printf("snapshot_lock_us     : pre=%lld us, post=%lld us\n",
                static_cast<long long>(window.pre_snapshot_us),
                static_cast<long long>(window.post_snapshot_us));
    std::printf("jpeg_export          : %zu OK / %zu FAIL, total=%zu B\n",
                exp.exported_count, exp.failed_count, exp.total_bytes);
    std::printf("jpeg_encode_time     : total=%.2f ms, avg=%.2f ms/frame\n",
                exp.encode_total_ms, exp.encode_avg_ms);
    std::printf("cam_frames_in_export : +%llu raw frames captured concurrently during JPEG encode\n",
                static_cast<unsigned long long>(raw_after_jpg - raw_before_jpg));

    if (!exp.files.empty()) {
        std::printf("first_frame          : %s (%zu B, rel=%+lld ms)\n",
                    exp.files.front().filename.c_str(), exp.files.front().jpeg_bytes,
                    static_cast<long long>(exp.files.front().rel_ms));
        std::printf("last_frame           : %s (%zu B, rel=%+lld ms)\n",
                    exp.files.back().filename.c_str(), exp.files.back().jpeg_bytes,
                    static_cast<long long>(exp.files.back().rel_ms));
    }

    const bool ok = (window.pre_count >= 15) && (window.post_count >= 4) &&
                    (exp.failed_count == 0) && (exp.exported_count == window.frames.size()) &&
                    (final_stats.pool.overwritten >= 1);
    std::printf("s08_verdict          : %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 2;
}

}  // namespace edge
