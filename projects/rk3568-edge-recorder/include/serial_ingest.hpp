#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "bounded_queue.hpp"
#include "protocol.hpp"

namespace edge {

enum class SeqStatus : uint8_t {
    kFirst = 0,
    kInOrder,
    kDuplicate,
    kGap,
    kRewind,
};

struct SeqResult {
    SeqStatus status = SeqStatus::kFirst;
    uint16_t gap_count = 0;
    bool wrapped = false;
};

// 16 位无符号序号跟踪器：严格使用模 65536 差值判定，无缝处理 65535 -> 0 回绕
class SeqTracker16 {
public:
    void reset() {
        has_last_ = false;
        last_seq_ = 0;
        gaps_ = 0;
        duplicates_ = 0;
        rewinds_ = 0;
        wraparounds_ = 0;
    }

    SeqResult update(uint16_t seq) {
        SeqResult r;
        if (!has_last_) {
            has_last_ = true;
            last_seq_ = seq;
            r.status = SeqStatus::kFirst;
            return r;
        }

        const uint16_t delta = static_cast<uint16_t>(seq - last_seq_);
        if (delta == 0) {
            ++duplicates_;
            r.status = SeqStatus::kDuplicate;
            return r;
        }
        if (delta == 1) {
            if (seq < last_seq_) {  // 65535 -> 0 正常回绕
                ++wraparounds_;
                r.wrapped = true;
            }
            last_seq_ = seq;
            r.status = SeqStatus::kInOrder;
            return r;
        }
        if (delta < 32768U) {
            const uint16_t missing = static_cast<uint16_t>(delta - 1U);
            if (seq < last_seq_) {  // 跨过 65535 回绕但中间丢了帧
                ++wraparounds_;
                r.wrapped = true;
            }
            gaps_ += missing;
            last_seq_ = seq;
            r.status = SeqStatus::kGap;
            r.gap_count = missing;
            return r;
        }

        // delta >= 32768：判定为倒退 / MCU 意外重启，重置跟踪基准
        ++rewinds_;
        last_seq_ = seq;
        r.status = SeqStatus::kRewind;
        return r;
    }

    uint64_t gaps() const { return gaps_; }
    uint64_t duplicates() const { return duplicates_; }
    uint64_t rewinds() const { return rewinds_; }
    uint64_t wraparounds() const { return wraparounds_; }

private:
    bool has_last_ = false;
    uint16_t last_seq_ = 0;
    uint64_t gaps_ = 0;
    uint64_t duplicates_ = 0;
    uint64_t rewinds_ = 0;
    uint64_t wraparounds_ = 0;
};

// Linux termios Raw 模式 + O_NONBLOCK + poll() 串口封装（RAII）
class SerialPort {
public:
    SerialPort() = default;
    ~SerialPort();

    SerialPort(const SerialPort&) = delete;
    SerialPort& operator=(const SerialPort&) = delete;

    bool open_raw(const std::string& dev_path, int baud_rate = 115200);
    void close();
    bool is_open() const { return fd_ >= 0; }

    // 返回：>0 实际读到字节数；0 超时无数据；-1 设备断开/出错（POLLHUP/POLLERR/EOF/EIO）
    ssize_t poll_read(uint8_t* dst, size_t max_len, int timeout_ms);

private:
    int fd_ = -1;
};

struct SerialSessionSummary {
    uint64_t session_id = 0;
    int64_t started_mono_ns = 0;
    int64_t ended_mono_ns = 0;
    uint64_t accepted_frames = 0;
    uint64_t crc_errors = 0;
    uint64_t length_errors = 0;
    uint64_t seq_gaps = 0;
    uint64_t seq_duplicates = 0;
    uint64_t seq_rewinds = 0;
    uint64_t seq_wraparounds = 0;
    uint64_t tilt_events = 0;
    uint64_t shock_frames = 0;
    uint64_t queue_drop = 0;
};

struct SerialIngestCallbacks {
    std::function<uint64_t()> alloc_session_id;
    std::function<void(uint64_t session_id, const std::string& dev, int64_t mono_ns)> on_session_start;
    std::function<void(const SerialSessionSummary& summary)> on_session_end;
    std::function<void(const ImuSample& sample)> on_tilt_rising;
};

// 热拔插自动重连串口采集主循环：支持传入自定义入队函数（如 DbWriter::try_enqueue）
std::vector<SerialSessionSummary> run_serial_ingest_fn(
    const std::string& dev_path,
    int baud_rate,
    int duration_sec,
    std::atomic<bool>& stop_flag,
    const std::function<bool(ImuSample)>& try_enqueue_fn,
    const SerialIngestCallbacks& cb);

// 兼容重载：直接接入 BoundedRingQueue<ImuSample>
std::vector<SerialSessionSummary> run_serial_ingest(
    const std::string& dev_path,
    int baud_rate,
    int duration_sec,
    std::atomic<bool>& stop_flag,
    BoundedRingQueue<ImuSample>& queue,
    const SerialIngestCallbacks& cb);

// S04 16 位序号回绕与重连重置单元测试
int run_seq16_unit_tests();

}  // namespace edge
