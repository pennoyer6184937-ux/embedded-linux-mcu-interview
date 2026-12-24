#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "v4l2_camera.hpp"
#include "v4l2_ring_buffer.hpp"

namespace edge {

struct CameraServiceStats {
    uint64_t raw_frames = 0;        // V4L2 底层实采总帧数 (~30fps)
    uint64_t pool_frames = 0;       // 降频写入预录池总帧数 (~5fps)
    uint64_t poll_timeouts = 0;
    uint64_t max_callback_us = 0;   // DQBUF->拷贝->归还前回调最大耗时(微秒)
    PreEventPoolStats pool{};
};

struct EventVideoWindow {
    int64_t trigger_mono_ns = 0;
    std::vector<VideoFrameSlot> frames;  // 已去重并按 mono_ns 升序排列的前窗 + 后窗完整序列
    size_t pre_count = 0;
    size_t post_count = 0;
    int64_t pre_snapshot_us = 0;
    int64_t post_snapshot_us = 0;
};

struct ExportedFrameMeta {
    size_t index = 0;
    uint64_t frame_seq = 0;
    int64_t mono_ns = 0;
    int64_t rel_ms = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string filename;
    size_t jpeg_bytes = 0;
};

struct JpegExportSummary {
    size_t exported_count = 0;
    size_t failed_count = 0;
    size_t total_bytes = 0;
    double encode_total_ms = 0.0;
    double encode_avg_ms = 0.0;
    std::vector<ExportedFrameMeta> files;
};

// 后台 V4L2 采集服务：独立采集线程 30fps 采流 -> 5fps 写入预分配 18 槽循环池；
// 事件触发时在锁外冻结前窗、续采后窗并批量压 JPEG，绝不阻塞 V4L2 采集！
class CameraCaptureService {
public:
    CameraCaptureService(size_t pool_slots = 18,
                         uint32_t width = 640,
                         uint32_t height = 480,
                         uint32_t target_pool_fps = 5);
    ~CameraCaptureService();

    CameraCaptureService(const CameraCaptureService&) = delete;
    CameraCaptureService& operator=(const CameraCaptureService&) = delete;

    bool start(const std::string& dev_path);
    void stop();

    // 关键两段式抓窗：
    // 1) 触发时刻 T0 立刻冻结前窗 [T0 - pre_ms, T0]，防止被后续新帧覆写；
    // 2) 等待 post_ms 后再快照后窗 (T0, T0 + post_ms] 并合并排序！
    EventVideoWindow capture_event_window(int64_t trigger_mono_ns,
                                          int64_t pre_ms,
                                          int64_t post_ms,
                                          const std::atomic<bool>& stop_flag) const;

    // 锁外多帧 JPEG 批量导出 + frames_index.csv 生成
    static JpegExportSummary export_frames_to_jpegs(const EventVideoWindow& window,
                                                    const std::string& out_dir,
                                                    int quality = 85);

    CameraServiceStats stats() const;
    const CameraFormatInfo& format() const { return cam_.format(); }
    bool is_running() const { return running_.load(std::memory_order_acquire); }

private:
    void capture_loop();

    uint32_t req_width_;
    uint32_t req_height_;
    int64_t pool_interval_ns_;
    V4L2Camera cam_;
    PreEventFramePool pool_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_req_{false};
    std::thread worker_;

    std::atomic<uint64_t> raw_frames_{0};
    std::atomic<uint64_t> pool_frames_{0};
    std::atomic<uint64_t> poll_timeouts_{0};
    std::atomic<uint64_t> max_callback_us_{0};
};

// S08 单元验证：步幅去 padding + 18 槽环形覆写 + T0 前窗冻结防覆写
int run_s08_pool_unit_tests();

// S08 鲁班猫真机验收：OV8858 30fps -> 5fps×18 槽预录 -> 模拟触发冻结前窗+续采后窗 -> 锁外压图验证不丢帧
int run_s08_live_event_test(const std::string& dev_path, const std::string& out_dir);

}  // namespace edge
