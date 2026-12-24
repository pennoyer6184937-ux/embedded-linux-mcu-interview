#include "v4l2_ring_buffer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace edge {

PreEventFramePool::PreEventFramePool(size_t capacity, size_t max_frame_bytes)
    : slots_(capacity), slot_bytes_(max_frame_bytes) {
    // 启动期一次性预分配，运行期零动态堆内存分配，消除长期运行内存碎片
    for (auto& slot : slots_) {
        slot.nv12_data.resize(max_frame_bytes);
    }
}

bool PreEventFramePool::push_frame(uint64_t seq, int64_t mono_ns, uint32_t w, uint32_t h,
                                   const uint8_t* src_y, uint32_t stride_y,
                                   const uint8_t* src_uv, uint32_t stride_uv) {
    if (slots_.empty() || !src_y || !src_uv || w == 0 || h == 0 || (h % 2) != 0) {
        return false;
    }
    const size_t y_bytes = static_cast<size_t>(w) * h;
    const size_t uv_bytes = y_bytes / 2;
    if (stride_y < w || stride_uv < w) {
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    auto& slot = slots_[write_idx_];
    if (y_bytes + uv_bytes > slot.nv12_data.size()) {
        return false;  // 先校验容量再改写元数据，防止越界或留下脏元数据
    }

    if (valid_count_ == slots_.size()) {
        ++overwritten_;
    }

    slot.frame_seq = seq;
    slot.mono_ns = mono_ns;
    slot.width = w;
    slot.height = h;
    slot.stride = w;

    // 关键实战点：按硬件步幅 bytesperline 逐行去 padding 拷贝，避免画面斜切花屏
    uint8_t* dst = slot.nv12_data.data();
    if (stride_y == w) {
        std::memcpy(dst, src_y, y_bytes);
    } else {
        for (uint32_t row = 0; row < h; ++row) {
            std::memcpy(dst + row * w, src_y + row * stride_y, w);
        }
    }

    uint8_t* dst_uv = dst + y_bytes;
    if (stride_uv == w) {
        std::memcpy(dst_uv, src_uv, uv_bytes);
    } else {
        for (uint32_t row = 0; row < h / 2; ++row) {
            std::memcpy(dst_uv + row * w, src_uv + row * stride_uv, w);
        }
    }

    write_idx_ = (write_idx_ + 1) % slots_.size();
    if (valid_count_ < slots_.size()) {
        ++valid_count_;
    }
    ++total_pushed_;
    return true;
}

std::vector<VideoFrameSlot> PreEventFramePool::snapshot_window(int64_t start_mono_ns,
                                                               int64_t end_mono_ns) const {
    std::vector<VideoFrameSlot> res;
    res.reserve(slots_.size());

    // 锁内只做最小化窗口匹配拷贝，绝不把排序/压图/落盘带进临界区！
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (size_t i = 0; i < valid_count_; ++i) {
            const auto& slot = slots_[i];
            if (slot.mono_ns >= start_mono_ns && slot.mono_ns <= end_mono_ns) {
                res.push_back(slot);
            }
        }
    }

    // 锁外按单调时间戳升序排列
    std::sort(res.begin(), res.end(), [](const VideoFrameSlot& a, const VideoFrameSlot& b) {
        if (a.mono_ns != b.mono_ns) return a.mono_ns < b.mono_ns;
        return a.frame_seq < b.frame_seq;
    });
    return res;
}

PreEventPoolStats PreEventFramePool::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    PreEventPoolStats s;
    s.capacity = slots_.size();
    s.slot_bytes = slot_bytes_;
    s.preallocated_bytes = slots_.size() * slot_bytes_;
    s.valid_count = valid_count_;
    s.total_pushed = total_pushed_;
    s.overwritten = overwritten_;
    return s;
}

bool atomic_publish_file(const std::string& tmp_path, const std::string& final_path) {
    // 1. 刷盘临时文件内容与元数据
    int fd = ::open(tmp_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    bool ok = (::fsync(fd) == 0);
    ::close(fd);
    if (!ok) return false;

    // 2. 同目录 POSIX 原子重命名
    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        return false;
    }

    // 3. 刷盘父目录项 dentry，确保断电后文件名可见，并严格检查返回值
    auto slash = final_path.find_last_of('/');
    std::string dir_path = (slash == std::string::npos) ? "." : final_path.substr(0, slash);
    int dir_fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) return false;
    bool dir_ok = (::fsync(dir_fd) == 0);
    ::close(dir_fd);
    return dir_ok;
}

}  // namespace edge
