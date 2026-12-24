#include "event_exporter.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <poll.h>
#include <sstream>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "serial_ingest.hpp"

namespace edge {

namespace {

int64_t mono_now_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

bool ensure_dir_recursive(const std::string& path) {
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

bool path_exists(const std::string& path) {
    struct stat st {};
    return (::stat(path.c_str(), &st) == 0);
}

bool is_nonempty_file(const std::string& path) {
    struct stat st {};
    return (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
}

bool fsync_file_path(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    bool ok = (::fsync(fd) == 0);
    ::close(fd);
    return ok;
}

bool fsync_dir_path(const std::string& dir_path) {
    int fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return false;
    bool ok = (::fsync(fd) == 0);
    ::close(fd);
    return ok;
}

// 递归将临时目录下所有普通文件与子目录全部 fsync 落进 eMMC 闪存
bool fsync_tree(const std::string& dir_path) {
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return false;
    bool all_ok = true;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string child = dir_path + "/" + ent->d_name;
        struct stat st {};
        if (::lstat(child.c_str(), &st) != 0) {
            all_ok = false;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!fsync_tree(child)) all_ok = false;
        } else if (S_ISREG(st.st_mode)) {
            if (!fsync_file_path(child)) all_ok = false;
        }
    }
    ::closedir(dir);
    if (!fsync_dir_path(dir_path)) all_ok = false;
    return all_ok;
}

bool remove_tree_recursive(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return (errno == ENOENT);
    }
    if (!S_ISDIR(st.st_mode)) {
        return (::unlink(path.c_str()) == 0 || errno == ENOENT);
    }
    DIR* dir = ::opendir(path.c_str());
    if (!dir) return false;
    bool ok = true;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string child = path + "/" + ent->d_name;
        if (!remove_tree_recursive(child)) ok = false;
    }
    ::closedir(dir);
    if (::rmdir(path.c_str()) != 0 && errno != ENOENT) ok = false;
    return ok;
}

bool is_complete_bundle_dir(const std::string& final_dir) {
    return is_nonempty_file(final_dir + "/manifest.json") &&
           is_nonempty_file(final_dir + "/imu_window.csv") &&
           is_nonempty_file(final_dir + "/frames/frames_index.csv");
}

bool atomic_publish_bundle_dir(const std::string& tmp_dir,
                               const std::string& final_dir,
                               const std::string& parent_dir) {
    if (!fsync_tree(tmp_dir)) {
        std::fprintf(stderr, "[atomic] fsync_tree(%s) failed\n", tmp_dir.c_str());
        return false;
    }
    if (::rename(tmp_dir.c_str(), final_dir.c_str()) != 0) {
        std::fprintf(stderr, "[atomic] rename(%s -> %s) failed: %s\n",
                     tmp_dir.c_str(), final_dir.c_str(), std::strerror(errno));
        return false;
    }
    if (!fsync_dir_path(parent_dir)) {
        std::fprintf(stderr, "[atomic] fsync parent dir(%s) failed\n", parent_dir.c_str());
        return false;
    }
    return true;
}

std::string format_event_dir(const std::string& export_root, int64_t event_id) {
    char name[64];
    std::snprintf(name, sizeof(name), "event_%04lld", static_cast<long long>(event_id));
    return export_root + "/" + name;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool write_imu_csv(const std::string& csv_path,
                   int64_t trigger_mono_ns,
                   const std::vector<ImuSample>& rows) {
    std::ofstream out(csv_path);
    if (!out) return false;

    out << "session_id,seq,mcu_tick_ms,host_mono_ns,rel_ms,"
           "ax,ay,az,gx,gy,gz,pitch_deg,roll_deg,alert_flags\n";
    out << std::fixed << std::setprecision(2);
    for (const auto& s : rows) {
        const int64_t rel_ms = (s.host_mono_ns - trigger_mono_ns) / 1000000LL;
        out << s.session_id << ","
            << s.seq << ","
            << s.mcu_tick_ms << ","
            << s.host_mono_ns << ","
            << rel_ms << ","
            << s.ax << "," << s.ay << "," << s.az << ","
            << s.gx << "," << s.gy << "," << s.gz << ","
            << (s.pitch_cdeg / 100.0) << ","
            << (s.roll_cdeg / 100.0) << ","
            << static_cast<unsigned>(s.alert_flags) << "\n";
    }
    out.flush();
    return out.good();
}

bool write_manifest_json(const std::string& manifest_path,
                         int64_t event_id,
                         const EventTrigger& trig,
                         int64_t pre_ms,
                         int64_t post_ms,
                         const EventVideoWindow& win,
                         const JpegExportSummary& jpg,
                         const std::vector<ImuSample>& imu_rows,
                         double flush_ms) {
    std::ofstream out(manifest_path);
    if (!out) return false;

    const int64_t imu_first_rel = imu_rows.empty()
        ? 0 : (imu_rows.front().host_mono_ns - trig.trigger_mono_ns) / 1000000LL;
    const int64_t imu_last_rel = imu_rows.empty()
        ? 0 : (imu_rows.back().host_mono_ns - trig.trigger_mono_ns) / 1000000LL;
    const int64_t vid_first_rel = jpg.files.empty() ? 0 : jpg.files.front().rel_ms;
    const int64_t vid_last_rel = jpg.files.empty() ? 0 : jpg.files.back().rel_ms;

    out << std::fixed << std::setprecision(2);
    out << "{\n";
    out << "  \"event_id\": " << event_id << ",\n";
    out << "  \"session_id\": " << trig.session_id << ",\n";
    out << "  \"reason\": \"" << trig.reason << "\",\n";
    out << "  \"trigger\": {\n";
    out << "    \"seq\": " << trig.trigger_seq << ",\n";
    out << "    \"mcu_tick_ms\": " << trig.mcu_tick_ms << ",\n";
    out << "    \"host_mono_ns\": " << trig.trigger_mono_ns << ",\n";
    out << "    \"pitch_deg\": " << (trig.pitch_cdeg / 100.0) << ",\n";
    out << "    \"roll_deg\": " << (trig.roll_cdeg / 100.0) << ",\n";
    out << "    \"alert_flags\": " << static_cast<unsigned>(trig.alert_flags) << "\n";
    out << "  },\n";
    out << "  \"window_config\": {\n";
    out << "    \"pre_ms\": " << pre_ms << ",\n";
    out << "    \"post_ms\": " << post_ms << "\n";
    out << "  },\n";
    out << "  \"imu\": {\n";
    out << "    \"csv_file\": \"imu_window.csv\",\n";
    out << "    \"row_count\": " << imu_rows.size() << ",\n";
    out << "    \"first_rel_ms\": " << imu_first_rel << ",\n";
    out << "    \"last_rel_ms\": " << imu_last_rel << ",\n";
    out << "    \"db_flush_ms\": " << flush_ms << "\n";
    out << "  },\n";
    out << "  \"video\": {\n";
    out << "    \"frames_dir\": \"frames\",\n";
    out << "    \"index_csv\": \"frames/frames_index.csv\",\n";
    out << "    \"pre_frames\": " << win.pre_count << ",\n";
    out << "    \"post_frames\": " << win.post_count << ",\n";
    out << "    \"exported_jpegs\": " << jpg.exported_count << ",\n";
    out << "    \"failed_jpegs\": " << jpg.failed_count << ",\n";
    out << "    \"total_jpeg_bytes\": " << jpg.total_bytes << ",\n";
    out << "    \"first_rel_ms\": " << vid_first_rel << ",\n";
    out << "    \"last_rel_ms\": " << vid_last_rel << ",\n";
    out << "    \"jpeg_encode_ms\": " << jpg.encode_total_ms << ",\n";
    out << "    \"frames\": [\n";
    for (size_t i = 0; i < jpg.files.size(); ++i) {
        const auto& f = jpg.files[i];
        out << "      {\"index\": " << f.index
            << ", \"seq\": " << f.frame_seq
            << ", \"rel_ms\": " << f.rel_ms
            << ", \"file\": \"frames/" << f.filename << "\""
            << ", \"bytes\": " << f.jpeg_bytes << "}";
        if (i + 1 < jpg.files.size()) out << ",";
        out << "\n";
    }
    out << "    ]\n";
    out << "  }\n";
    out << "}\n";
    out.flush();
    return out.good();
}

}  // namespace

EventExporter::EventExporter(CameraCaptureService& cam_svc,
                             DbWriter& db_writer,
                             StorageSqlite& db,
                             std::string export_root,
                             int64_t pre_ms,
                             int64_t post_ms)
    : cam_svc_(cam_svc),
      db_writer_(db_writer),
      db_(db),
      export_root_(std::move(export_root)),
      pre_ms_(pre_ms),
      post_ms_(post_ms) {}

EventExporter::~EventExporter() {
    stop_and_join();
}

void EventExporter::set_on_event_exported(std::function<void(const ExportedEventResult&)> cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_exported_ = std::move(cb);
}

void EventExporter::start() {
    stop_req_.store(false, std::memory_order_release);
    worker_ = std::thread(&EventExporter::worker_loop, this);
}

void EventExporter::stop_and_join() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_req_.store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool EventExporter::enqueue_trigger(const EventTrigger& trig) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_req_.load(std::memory_order_acquire)) return false;
        if (queue_.size() >= 16) return false;  // 有界防爆
        queue_.push_back(trig);
    }
    cv_.notify_one();
    return true;
}

std::vector<ExportedEventResult> EventExporter::results() const {
    std::lock_guard<std::mutex> lk(mu_);
    return results_;
}

void EventExporter::worker_loop() {
    while (true) {
        EventTrigger trig;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() {
                return stop_req_.load(std::memory_order_acquire) || !queue_.empty();
            });
            if (queue_.empty()) {
                if (stop_req_.load(std::memory_order_acquire)) break;
                continue;
            }
            trig = std::move(queue_.front());
            queue_.pop_front();
        }

        ExportedEventResult res = process_one(trig);
        std::function<void(const ExportedEventResult&)> cb_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            results_.push_back(res);
            cb_copy = on_exported_;
        }
        if (res.ok) {
            completed_.fetch_add(1, std::memory_order_release);
        }
        if (cb_copy) {
            cb_copy(res);
        }
    }
}

ExportedEventResult EventExporter::process_one(const EventTrigger& trig) {
    ExportedEventResult res;
    res.session_id = trig.session_id;
    res.trigger_seq = trig.trigger_seq;
    res.trigger_mono_ns = trig.trigger_mono_ns;

    // 1. 在 SQLite events 表先落 PENDING 记录，拿到单调 event_id
    res.event_id = db_.create_pending_event(trig.session_id, trig.trigger_mono_ns,
                                            trig.trigger_seq, trig.reason);
    if (res.event_id < 0) {
        std::fprintf(stderr, "[exporter] failed to create PENDING event row\n");
        return res;
    }

    res.bundle_dir = format_event_dir(export_root_, res.event_id);
    const std::string tmp_dir = res.bundle_dir + ".tmp";
    const std::string tmp_frames_dir = tmp_dir + "/frames";

    std::printf("\n[exporter] >>> EVENT #%lld TRIGGERED! seq=%u pitch=%.2f deg roll=%.2f deg\n",
                static_cast<long long>(res.event_id), trig.trigger_seq,
                trig.pitch_cdeg / 100.0, trig.roll_cdeg / 100.0);
    std::printf("[exporter] Step 1/4: Freezing pre-window (-%lldms) & collecting post-window (+%lldms)...\n",
                static_cast<long long>(pre_ms_), static_cast<long long>(post_ms_));
    std::fflush(stdout);

    // 2. T0 立刻冻结前窗并续采后窗（1.0s）
    auto win = cam_svc_.capture_event_window(trig.trigger_mono_ns, pre_ms_, post_ms_, stop_req_);

    // 3. 后窗采集完毕后，立刻调用有序 Flush 栅栏，把尾巴里未满 100 条的 IMU 样本全部刷进 SQLite！
    const auto f0 = std::chrono::steady_clock::now();
    db_writer_.flush_and_wait();
    const auto f_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - f0).count();
    res.flush_ms = static_cast<double>(f_us) / 1000.0;

    // 4. 从 SQLite 查询同一时间窗 [T0 - pre_ms, T0 + post_ms] 的全部 200Hz IMU 波形
    const int64_t win_start = trig.trigger_mono_ns - pre_ms_ * 1000000LL;
    const int64_t win_end = trig.trigger_mono_ns + post_ms_ * 1000000LL;
    auto imu_rows = db_.query_samples_window(trig.session_id, win_start, win_end);

    std::printf("[exporter] Step 2/4: DbWriter flushed in %.2f ms -> queried %zu IMU rows\n",
                res.flush_ms, imu_rows.size());
    std::fflush(stdout);

    // 5. 两阶段原子发布（Phase 1: 全部写入 .tmp 临时目录 -> fsync 全树；Phase 2: 原子 rename -> fsync 父目录）
    remove_tree_recursive(tmp_dir);
    ensure_dir_recursive(tmp_frames_dir);
    auto jpg = CameraCaptureService::export_frames_to_jpegs(win, tmp_frames_dir, /*quality=*/85);
    bool csv_ok = write_imu_csv(tmp_dir + "/imu_window.csv", trig.trigger_mono_ns, imu_rows);
    bool man_ok = write_manifest_json(tmp_dir + "/manifest.json",
                                      res.event_id, trig, pre_ms_, post_ms_,
                                      win, jpg, imu_rows, res.flush_ms);

    bool publish_ok = false;
    if (csv_ok && man_ok && (jpg.failed_count == 0) && (jpg.exported_count > 0)) {
        publish_ok = atomic_publish_bundle_dir(tmp_dir, res.bundle_dir, export_root_);
    } else {
        remove_tree_recursive(tmp_dir);
    }

    res.video_frames = jpg.exported_count;
    res.video_pre_frames = win.pre_count;
    res.video_post_frames = win.post_count;
    res.imu_rows = imu_rows.size();
    res.jpeg_encode_ms = jpg.encode_total_ms;
    res.ok = publish_ok;

    db_.update_event_status(res.event_id, res.ok ? "READY" : "FAILED",
                            res.ok ? res.bundle_dir : "", "");

    std::printf("[exporter] >>> EVENT #%lld %s! bundle=%s (two-phase atomic published)\n",
                static_cast<long long>(res.event_id),
                res.ok ? "READY" : "FAILED",
                res.bundle_dir.c_str());
    std::printf("           video=%zu frames (pre=%zu + post=%zu, jpeg=%.2f ms) | imu=%zu rows (flush=%.2f ms)\n",
                res.video_frames, res.video_pre_frames, res.video_post_frames,
                res.jpeg_encode_ms, res.imu_rows, res.flush_ms);
    std::fflush(stdout);
    return res;
}

EventRecoveryReport recover_pending_events(StorageSqlite& db, const std::string& export_root) {
    EventRecoveryReport rep;
    ensure_dir_recursive(export_root);

    // 1. 扫描 SQLite 中所有上次崩溃遗留的 PENDING 记录
    const auto pendings = db.list_events_by_status("PENDING");
    rep.pending_scanned = pendings.size();
    for (const auto& ev : pendings) {
        const std::string final_dir = format_event_dir(export_root, ev.event_id);
        const std::string tmp_dir = final_dir + ".tmp";

        if (is_complete_bundle_dir(final_dir)) {
            // 崩溃点 2：原子 rename 已成功转正，但还没来得及 UPDATE READY 就掉电 -> 幂等补正 READY！
            if (path_exists(tmp_dir)) {
                remove_tree_recursive(tmp_dir);
            }
            db.update_event_status(ev.event_id, "READY", final_dir, "");
            ++rep.promoted_ready;
        } else {
            // 崩溃点 1：写 .tmp 到一半掉电（未 rename）-> 删除半截 .tmp 并标 ABORTED_INCOMPLETE！
            if (path_exists(tmp_dir)) {
                remove_tree_recursive(tmp_dir);
            }
            db.update_event_status(ev.event_id, "ABORTED_INCOMPLETE", "", "");
            ++rep.aborted_incomplete;
        }
    }

    // 2. 崩溃点 3：清扫磁盘上所有未转正的孤儿 *.tmp 残骸目录，保证磁盘干净无半截包
    DIR* dir = ::opendir(export_root.c_str());
    if (dir) {
        std::vector<std::string> orphans;
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            if (ends_with(name, ".tmp")) {
                orphans.push_back(export_root + "/" + name);
            }
        }
        ::closedir(dir);
        for (const auto& p : orphans) {
            if (remove_tree_recursive(p)) {
                ++rep.orphan_tmps_cleaned;
            }
        }
        if (!orphans.empty()) {
            fsync_dir_path(export_root);
        }
    }
    return rep;
}

int run_s10_crash_recovery_tests(const std::string& test_root) {
    std::printf("=== S10 Two-Phase Atomic Publish & 3 Crash-Point Recovery Tests ===\n");
    std::printf("test_root : %s\n", test_root.c_str());

    remove_tree_recursive(test_root);
    if (!ensure_dir_recursive(test_root)) {
        std::fprintf(stderr, "[s10] failed to create test_root: %s\n", test_root.c_str());
        return 1;
    }

    const std::string db_path = test_root + "/s10_crash.db";
    const std::string events_dir = test_root + "/events";
    ensure_dir_recursive(events_dir);

    auto write_dummy_file = [](const std::string& p, const std::string& content) -> bool {
        std::ofstream f(p, std::ios::binary);
        if (!f) return false;
        f << content;
        f.flush();
        return f.good();
    };

    int passed = 0;
    const int total = 3;

    // -------------------------------------------------------------------------
    // Crash Point 1: 写 .tmp 到一半突然崩溃（未 rename，缺 manifest/csv）
    // -------------------------------------------------------------------------
    {
        StorageSqlite db;
        if (!db.open(db_path)) return 1;
        int64_t id1 = db.create_pending_event(1, 1000000000LL, 100, "TILT_CRASH1");
        const std::string final1 = format_event_dir(events_dir, id1);
        const std::string tmp1 = final1 + ".tmp";
        ensure_dir_recursive(tmp1 + "/frames");
        write_dummy_file(tmp1 + "/frames/frame_00_partial.jpg", "HALF_WRITTEN_JPEG");
        // 模拟突然掉电/kill -9：不调 rename，直接关库重启！
        db.close();

        // 重启后第 1 次恢复
        StorageSqlite db_r1;
        db_r1.open(db_path);
        auto r1 = recover_pending_events(db_r1, events_dir);
        // 重启后第 2 次恢复（验证严格幂等！）
        auto r2 = recover_pending_events(db_r1, events_dir);
        auto evs = db_r1.list_all_events();
        db_r1.close();

        bool ok = (id1 == 1) &&
                  (r1.pending_scanned == 1 && r1.aborted_incomplete == 1 && r1.promoted_ready == 0) &&
                  (r2.pending_scanned == 0 && r2.aborted_incomplete == 0 && r2.orphan_tmps_cleaned == 0) &&
                  (!path_exists(tmp1) && !path_exists(final1)) &&
                  (evs.size() == 1 && evs[0].status == "ABORTED_INCOMPLETE");
        std::printf("  [Crash 1] Mid-write .tmp crash (before rename) -> clean & ABORTED : %s\n",
                    ok ? "PASS" : "FAIL");
        if (ok) ++passed;
    }

    // -------------------------------------------------------------------------
    // Crash Point 2: rename + 父目录 fsync 刚成功，但在 UPDATE READY 前瞬间崩溃！
    // -------------------------------------------------------------------------
    {
        StorageSqlite db;
        if (!db.open(db_path)) return 1;
        int64_t id2 = db.create_pending_event(1, 2000000000LL, 200, "TILT_CRASH2");
        const std::string final2 = format_event_dir(events_dir, id2);
        const std::string tmp2 = final2 + ".tmp";
        ensure_dir_recursive(tmp2 + "/frames");
        write_dummy_file(tmp2 + "/frames/frame_00.jpg", "VALID_JPEG_BYTES");
        write_dummy_file(tmp2 + "/frames/frames_index.csv", "index,file\n0,frame_00.jpg\n");
        write_dummy_file(tmp2 + "/imu_window.csv", "seq,pitch\n200,-50.0\n");
        write_dummy_file(tmp2 + "/manifest.json", "{\"event_id\":2,\"status\":\"complete\"}\n");
        bool pub = atomic_publish_bundle_dir(tmp2, final2, events_dir);
        // 模拟在 rename 之后、db.update_event_status("READY") 之前瞬间崩溃！
        db.close();

        // 重启后第 1 次恢复 & 第 2 次恢复（验证幂等！）
        StorageSqlite db_r2;
        db_r2.open(db_path);
        auto r1 = recover_pending_events(db_r2, events_dir);
        auto r2 = recover_pending_events(db_r2, events_dir);
        auto evs = db_r2.list_all_events();
        db_r2.close();

        bool ok = pub && (id2 == 2) &&
                  (r1.pending_scanned == 1 && r1.promoted_ready == 1 && r1.aborted_incomplete == 0) &&
                  (r2.pending_scanned == 0 && r2.promoted_ready == 0 && r2.orphan_tmps_cleaned == 0) &&
                  (!path_exists(tmp2) && is_complete_bundle_dir(final2)) &&
                  (evs.size() == 2 && evs[1].status == "READY" && evs[1].bundle_path == final2);
        std::printf("  [Crash 2] Post-rename crash (before DB READY)  -> promote READY   : %s\n",
                    ok ? "PASS" : "FAIL");
        if (ok) ++passed;
    }

    // -------------------------------------------------------------------------
    // Crash Point 3: 正常 READY 发布后，磁盘角落残留孤儿 *.tmp 目录 -> 自动清扫且不伤正式包
    // -------------------------------------------------------------------------
    {
        StorageSqlite db;
        if (!db.open(db_path)) return 1;
        int64_t id3 = db.create_pending_event(1, 3000000000LL, 300, "TILT_READY3");
        const std::string final3 = format_event_dir(events_dir, id3);
        const std::string tmp3 = final3 + ".tmp";
        ensure_dir_recursive(tmp3 + "/frames");
        write_dummy_file(tmp3 + "/frames/frame_00.jpg", "VALID_JPEG_BYTES_3");
        write_dummy_file(tmp3 + "/frames/frames_index.csv", "index,file\n0,frame_00.jpg\n");
        write_dummy_file(tmp3 + "/imu_window.csv", "seq,pitch\n300,-52.0\n");
        write_dummy_file(tmp3 + "/manifest.json", "{\"event_id\":3,\"status\":\"complete\"}\n");
        bool pub = atomic_publish_bundle_dir(tmp3, final3, events_dir);
        db.update_event_status(id3, "READY", final3, "");

        // 故意植入一个无主孤儿残骸目录 event_9999.tmp
        const std::string orphan = events_dir + "/event_9999.tmp";
        ensure_dir_recursive(orphan + "/frames");
        write_dummy_file(orphan + "/frames/junk.jpg", "ORPHAN_DEBRIS");
        db.close();

        // 重启后第 1 次恢复 & 第 2 次恢复（验证双重启幂等！）
        StorageSqlite db_r3;
        db_r3.open(db_path);
        auto r1 = recover_pending_events(db_r3, events_dir);
        auto r2 = recover_pending_events(db_r3, events_dir);
        auto evs = db_r3.list_all_events();
        db_r3.close();

        bool ok = pub && (id3 == 3) &&
                  (r1.pending_scanned == 0 && r1.orphan_tmps_cleaned == 1) &&
                  (r2.pending_scanned == 0 && r2.orphan_tmps_cleaned == 0) &&
                  (!path_exists(orphan) && is_complete_bundle_dir(final3)) &&
                  (evs.size() == 3 &&
                   evs[0].status == "ABORTED_INCOMPLETE" &&
                   evs[1].status == "READY" &&
                   evs[2].status == "READY");
        std::printf("  [Crash 3] Post-READY + orphan .tmp debris      -> sweep & intact  : %s\n",
                    ok ? "PASS" : "FAIL");
        if (ok) ++passed;
    }

    std::printf("=== S10 Crash Recovery Summary: %d / %d PASSED (All double-restart idempotent!) ===\n",
                passed, total);
    return (passed == total) ? 0 : 1;
}

int run_s09_fusion_daemon(const std::string& serial_dev,
                          int baud_rate,
                          const std::string& cam_dev,
                          const std::string& db_path,
                          const std::string& export_root,
                          int max_events) {
    // 第 1 步（signalfd 铁律）：在创建任何子线程之前先屏蔽 SIGINT/SIGTERM 并忽略 SIGPIPE！
    ::signal(SIGPIPE, SIG_IGN);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
        std::fprintf(stderr, "[s09] pthread_sigmask failed\n");
        return 1;
    }
    int sfd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) {
        std::fprintf(stderr, "[s09] signalfd failed: %s\n", std::strerror(errno));
        return 1;
    }

    ensure_dir_recursive(export_root);

    StorageSqlite db;
    if (!db.open(db_path)) {
        std::fprintf(stderr, "[s09] failed to open sqlite db: %s\n", db_path.c_str());
        ::close(sfd);
        return 1;
    }

    // S10 开机第一件事：幂等自愈上次崩溃/断电遗留的 PENDING 记录与孤儿 *.tmp 目录
    const auto rec = recover_pending_events(db, export_root);
    if (rec.pending_scanned > 0 || rec.orphan_tmps_cleaned > 0) {
        std::printf("[recovery] startup reconciled: pending=%zu (promoted_ready=%zu, aborted=%zu), orphan_tmp=%zu\n",
                    rec.pending_scanned, rec.promoted_ready, rec.aborted_incomplete,
                    rec.orphan_tmps_cleaned);
    }

    // 线程 1：OV8858 30fps -> 5fps x 18 槽预录循环池
    CameraCaptureService cam_svc(/*pool_slots=*/18, /*width=*/640, /*height=*/480, /*target_pool_fps=*/5);
    if (!cam_svc.start(cam_dev)) {
        std::fprintf(stderr, "[s09] failed to start camera on %s\n", cam_dev.c_str());
        db.close();
        ::close(sfd);
        return 1;
    }

    // 线程 2：SQLite WAL 单写者异步批量提交 + 有序 Flush 栅栏
    DbWriter writer(db, /*queue_capacity=*/2048, /*batch_size=*/100, std::chrono::milliseconds(500));
    writer.start();

    // 线程 4：异步事故打包线程
    EventExporter exporter(cam_svc, writer, db, export_root, /*pre_ms=*/3600, /*post_ms=*/1000);
    std::atomic<bool> stop_flag{false};
    if (max_events > 0) {
        exporter.set_on_event_exported([&](const ExportedEventResult& r) {
            if (r.ok && static_cast<int>(exporter.completed_events()) >= max_events) {
                std::printf("[s09] Reached target max_events=%d, initiating graceful shutdown...\n",
                            max_events);
                std::fflush(stdout);
                stop_flag.store(true, std::memory_order_release);
            }
        });
    }
    exporter.start();

    std::printf("=== S09 Dual-Board Multimodal Edge Recorder (PID=%d) ===\n", static_cast<int>(::getpid()));
    std::printf("serial      : %s @ %d\n", serial_dev.c_str(), baud_rate);
    std::printf("camera      : %s (640x480 NV12 -> 5fps x 18 slots)\n", cam_dev.c_str());
    std::printf("db_path     : %s\n", db_path.c_str());
    std::printf("export_root : %s\n", export_root.c_str());
    std::printf("max_events  : %d (0=run until SIGINT/SIGTERM)\n", max_events);
    std::printf("[s09] Warming up 4.0s to fill 18-slot pre-event video buffer...\n");
    std::fflush(stdout);

    // 线程 3：STM32 200Hz 串口接收线程 + 倾倒上升沿微秒级触发投递
    std::vector<SerialSessionSummary> sessions;
    const int64_t arm_mono_ns = mono_now_ns() + 4000000000LL;  // 预热 4 秒后允许触发，确保前窗满 18 帧
    std::atomic<bool> armed_printed{false};

    std::thread serial_thread([&]() {
        SerialIngestCallbacks cb;
        cb.alloc_session_id = [&]() { return db.allocate_next_session_id(); };
        cb.on_session_start = [&](uint64_t sid, const std::string& dev, int64_t ts) {
            db.record_session_start(sid, dev, ts);
        };
        cb.on_session_end = [&](const SerialSessionSummary& s) {
            db.record_session_end(s.session_id, s.ended_mono_ns, s.accepted_frames,
                                  s.seq_gaps, s.crc_errors, s.seq_wraparounds);
        };
        cb.on_tilt_rising = [&](const ImuSample& sample) {
            if (sample.host_mono_ns < arm_mono_ns) {
                std::printf("[s09] (tilt ignored during 4s pre-event warm-up)\n");
                std::fflush(stdout);
                return;
            }
            EventTrigger trig;
            trig.session_id = sample.session_id;
            trig.trigger_mono_ns = sample.host_mono_ns;
            trig.trigger_seq = sample.seq;
            trig.mcu_tick_ms = sample.mcu_tick_ms;
            trig.pitch_cdeg = sample.pitch_cdeg;
            trig.roll_cdeg = sample.roll_cdeg;
            trig.alert_flags = sample.alert_flags;
            trig.reason = "TILT_RISING_EDGE";
            exporter.enqueue_trigger(trig);
        };

        sessions = run_serial_ingest_fn(
            serial_dev, baud_rate, /*duration_sec=*/0, stop_flag,
            [&](ImuSample s) {
                if (!armed_printed.load(std::memory_order_relaxed) && s.host_mono_ns >= arm_mono_ns) {
                    armed_printed.store(true, std::memory_order_relaxed);
                    std::printf("\n>>> [READY!] 18-slot pre-event video buffer FULL! TILT STM32 (>45 deg) NOW! <<<\n");
                    std::fflush(stdout);
                }
                return writer.try_enqueue(std::move(s));
            },
            cb);
    });

    // 主线程：signalfd + poll 等待 SIGINT/SIGTERM 或 max_events 达成
    int got_sig = 0;
    while (!stop_flag.load(std::memory_order_acquire)) {
        struct pollfd pfd {};
        pfd.fd = sfd;
        pfd.events = POLLIN;
        int ret = ::poll(&pfd, 1, 100);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            struct signalfd_siginfo info {};
            if (::read(sfd, &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info))) {
                got_sig = static_cast<int>(info.ssi_signo);
                std::printf("\n[s09] received signal %d -> graceful shutdown...\n", got_sig);
                std::fflush(stdout);
                stop_flag.store(true, std::memory_order_release);
                break;
            }
        }
    }

    // 严格逆序优雅停机：停串口 -> join 串口 -> 等打包线程收尾 -> 排空 DbWriter -> 停摄像头 -> 关库关 FD
    if (serial_thread.joinable()) serial_thread.join();
    exporter.stop_and_join();
    writer.stop_and_drain();
    const auto cam_stats = cam_svc.stats();
    cam_svc.stop();

    const uint64_t committed = writer.committed_count();
    const uint64_t failed = writer.failed_count();
    const uint64_t db_rows = db.count_samples_in_db();
    db.close();
    ::close(sfd);

    uint64_t total_accepted = 0, total_drop = 0, total_crc = 0, total_gaps = 0, total_tilts = 0;
    for (const auto& s : sessions) {
        total_accepted += s.accepted_frames;
        total_drop += s.queue_drop;
        total_crc += s.crc_errors;
        total_gaps += s.seq_gaps;
        total_tilts += s.tilt_events;
    }
    const bool conservation_ok = (total_accepted == total_drop + committed + failed);

    std::printf("\n=== S09 Dual-Board Multimodal Summary ===\n");
    std::printf("exit_signal     : %d\n", got_sig);
    std::printf("events_exported : %llu\n", static_cast<unsigned long long>(exporter.completed_events()));
    std::printf("imu_accepted    : %llu (crc_err=%llu, seq_gaps=%llu, tilts=%llu)\n",
                static_cast<unsigned long long>(total_accepted),
                static_cast<unsigned long long>(total_crc),
                static_cast<unsigned long long>(total_gaps),
                static_cast<unsigned long long>(total_tilts));
    std::printf("imu_drop        : %llu | db_committed=%llu | db_failed=%llu | db_rows=%llu\n",
                static_cast<unsigned long long>(total_drop),
                static_cast<unsigned long long>(committed),
                static_cast<unsigned long long>(failed),
                static_cast<unsigned long long>(db_rows));
    std::printf("cam_raw_frames  : %llu | pool_pushed=%llu | max_cb_us=%llu us\n",
                static_cast<unsigned long long>(cam_stats.raw_frames),
                static_cast<unsigned long long>(cam_stats.pool_frames),
                static_cast<unsigned long long>(cam_stats.max_callback_us));
    std::printf("conservation_ok : %s\n", conservation_ok ? "YES" : "NO");
    if (max_events > 0) {
        return (conservation_ok && static_cast<int>(exporter.completed_events()) >= max_events) ? 0 : 2;
    }
    return conservation_ok ? 0 : 2;
}

}  // namespace edge
