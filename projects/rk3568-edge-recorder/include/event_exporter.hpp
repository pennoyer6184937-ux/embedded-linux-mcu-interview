#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "camera_service.hpp"
#include "db_writer.hpp"
#include "protocol.hpp"
#include "storage_sqlite.hpp"

namespace edge {

struct EventTrigger {
    uint64_t session_id = 0;
    int64_t trigger_mono_ns = 0;
    uint16_t trigger_seq = 0;
    uint32_t mcu_tick_ms = 0;
    int16_t pitch_cdeg = 0;
    int16_t roll_cdeg = 0;
    uint8_t alert_flags = 0;
    std::string reason = "TILT_RISING_EDGE";
};

struct ExportedEventResult {
    int64_t event_id = -1;
    uint64_t session_id = 0;
    uint16_t trigger_seq = 0;
    int64_t trigger_mono_ns = 0;
    std::string bundle_dir;
    size_t video_frames = 0;
    size_t video_pre_frames = 0;
    size_t video_post_frames = 0;
    size_t imu_rows = 0;
    double flush_ms = 0.0;
    double jpeg_encode_ms = 0.0;
    bool ok = false;
};

// 后台异步事件打包线程（慢路径）：
// 接收串口线程 1us 投递的倾倒触发事件 -> 立刻冻结前窗 + 续采后窗 -> DbWriter::flush_and_wait()
// -> 查询 SQLite 同时间窗 200Hz IMU 波形 -> 锁外压多帧 JPEG + 写 imu_window.csv + manifest.json！
class EventExporter {
public:
    EventExporter(CameraCaptureService& cam_svc,
                  DbWriter& db_writer,
                  StorageSqlite& db,
                  std::string export_root,
                  int64_t pre_ms = 3600,
                  int64_t post_ms = 1000);
    ~EventExporter();

    EventExporter(const EventExporter&) = delete;
    EventExporter& operator=(const EventExporter&) = delete;

    void set_on_event_exported(std::function<void(const ExportedEventResult&)> cb);
    void start();
    void stop_and_join();

    // 串口线程调用（微秒级非阻塞）：投递一次倾倒触发事件，绝不阻塞 200Hz 串口采集！
    bool enqueue_trigger(const EventTrigger& trig);

    uint64_t completed_events() const { return completed_.load(std::memory_order_acquire); }
    std::vector<ExportedEventResult> results() const;

private:
    void worker_loop();
    ExportedEventResult process_one(const EventTrigger& trig);

    CameraCaptureService& cam_svc_;
    DbWriter& db_writer_;
    StorageSqlite& db_;
    std::string export_root_;
    int64_t pre_ms_;
    int64_t post_ms_;

    std::atomic<bool> stop_req_{false};
    std::atomic<uint64_t> completed_{0};
    std::thread worker_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<EventTrigger> queue_;
    std::vector<ExportedEventResult> results_;
    std::function<void(const ExportedEventResult&)> on_exported_;
};

struct EventRecoveryReport {
    size_t pending_scanned = 0;
    size_t promoted_ready = 0;       // 崩溃点 2：rename 已完成但 DB 未改 READY -> 幂等补正 READY
    size_t aborted_incomplete = 0;   // 崩溃点 1：.tmp 未转正即崩溃 -> 清理 .tmp 并标 ABORTED_INCOMPLETE
    size_t orphan_tmps_cleaned = 0;  // 崩溃点 3：磁盘残留孤儿 *.tmp 目录 -> 自动清扫
};

// S10 启动自愈：幂等恢复上次崩溃/掉电遗留的 PENDING 事件与孤儿 *.tmp 目录
EventRecoveryReport recover_pending_events(StorageSqlite& db, const std::string& export_root);

// S10 真实 eMMC 三类崩溃点（写图中 / 改名后 / READY 后残骸）+ 双重重启幂等验收
int run_s10_crash_recovery_tests(const std::string& test_root);

// S09 双板多模态合龙主入口（4 线程联动 + signalfd 优雅停机）：
// max_events > 0 时，抓满指定次数真实倾倒事故包后自动优雅退出；max_events == 0 则常驻直到 SIGINT/SIGTERM
int run_s09_fusion_daemon(const std::string& serial_dev,
                          int baud_rate,
                          const std::string& cam_dev,
                          const std::string& db_path,
                          const std::string& export_root,
                          int max_events);

}  // namespace edge
