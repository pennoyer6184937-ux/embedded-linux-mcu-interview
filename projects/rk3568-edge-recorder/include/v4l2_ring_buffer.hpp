#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace edge {

struct VideoFrameSlot {
    uint64_t frame_seq = 0;
    int64_t  mono_ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> nv12_data;  // 启动期预分配复用缓冲，运行期零高频 malloc/free
};

struct PreEventPoolStats {
    size_t capacity = 0;
    size_t slot_bytes = 0;
    size_t preallocated_bytes = 0;
    size_t valid_count = 0;
    uint64_t total_pushed = 0;
    uint64_t overwritten = 0;
};

// Pre-Event 定长视频环形预录缓冲池（例如 5fps × 18 槽 ≈ 8.29 MB，覆盖近 3.4 秒）
class PreEventFramePool {
public:
    PreEventFramePool(size_t capacity, size_t max_frame_bytes);

    // V4L2 采集线程写入：按实际 bytesperline 逐行去 padding 拷贝进预分配槽，然后立刻归还驱动 QBUF
    bool push_frame(uint64_t seq, int64_t mono_ns, uint32_t w, uint32_t h,
                    const uint8_t* src_y, uint32_t stride_y,
                    const uint8_t* src_uv, uint32_t stride_uv);

    // 事件触发时快照时间窗内的历史帧：锁内仅做最小化槽位拷贝，排序完全放在锁外！
    std::vector<VideoFrameSlot> snapshot_window(int64_t start_mono_ns, int64_t end_mono_ns) const;

    PreEventPoolStats stats() const;

private:
    std::vector<VideoFrameSlot> slots_;
    size_t slot_bytes_ = 0;
    size_t write_idx_ = 0;
    size_t valid_count_ = 0;
    uint64_t total_pushed_ = 0;
    uint64_t overwritten_ = 0;
    mutable std::mutex mu_;
};

// 原子事件包发布辅助：临时文件 -> fsync(file) -> rename -> fsync(dir)
bool atomic_publish_file(const std::string& tmp_path, const std::string& final_path);

}  // namespace edge
