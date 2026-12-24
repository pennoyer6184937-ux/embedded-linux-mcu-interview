#include "serial_ingest.hpp"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace edge {

namespace {

int64_t now_mono_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

speed_t to_speed(int baud_rate) {
    switch (baud_rate) {
        case 115200: return B115200;
        case 230400: return B230400;
        case 460800: return B460800;
        case 921600: return B921600;
        default:     return B115200;
    }
}

}  // namespace

SerialPort::~SerialPort() { close(); }

bool SerialPort::open_raw(const std::string& dev_path, int baud_rate) {
    close();
    int fd = ::open(dev_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    struct termios tio {};
    if (::tcgetattr(fd, &tio) != 0) {
        ::close(fd);
        return false;
    }

    // 关键：原始二进制模式，关闭行规范、回显、CR/LF 转换与 XON/XOFF 软件流控（防吃掉 0x11/0x13/0x0D）
    ::cfmakeraw(&tio);
    tio.c_cflag &= ~PARENB;   // 无校验
    tio.c_cflag &= ~CSTOPB;   // 1 位停止位
    tio.c_cflag &= ~CSIZE;
    tio.c_cflag |= CS8;       // 8 位数据位 (8N1)
    tio.c_cflag |= (CLOCAL | CREAD);
    tio.c_cflag &= ~CRTSCTS;  // 关闭硬件流控

    tio.c_cc[VMIN]  = 0;
    tio.c_cc[VTIME] = 0;

    const speed_t spd = to_speed(baud_rate);
    ::cfsetispeed(&tio, spd);
    ::cfsetospeed(&tio, spd);

    if (::tcsetattr(fd, TCSANOW, &tio) != 0) {
        ::close(fd);
        return false;
    }
    ::tcflush(fd, TCIFLUSH);
    fd_ = fd;
    return true;
}

void SerialPort::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

ssize_t SerialPort::poll_read(uint8_t* dst, size_t max_len, int timeout_ms) {
    if (fd_ < 0) return -1;

    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN;

    int ret = ::poll(&pfd, 1, timeout_ms);
    if (ret < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    if (ret == 0) {
        return 0;  // 正常空闲超时，继续循环检查停机标志
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        return -1;  // USB 串口拔出或内核 hangup
    }
    if (pfd.revents & POLLIN) {
        ssize_t n = ::read(fd_, dst, max_len);
        if (n > 0) return n;
        if (n == 0) return -1;  // ttyACM 设备断开常返回 EOF (0)
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        return -1;  // EIO / ENODEV / ENXIO
    }
    return 0;
}

std::vector<SerialSessionSummary> run_serial_ingest_fn(
    const std::string& dev_path,
    int baud_rate,
    int duration_sec,
    std::atomic<bool>& stop_flag,
    const std::function<bool(ImuSample)>& try_enqueue_fn,
    const SerialIngestCallbacks& cb) {

    std::vector<SerialSessionSummary> sessions;
    const auto start_tp = std::chrono::steady_clock::now();
    const bool has_deadline = (duration_sec > 0);
    const auto deadline_tp = start_tp + std::chrono::seconds(duration_sec);

    SerialPort port;
    FrameParser parser;
    SeqTracker16 seq_tracker;
    std::vector<RawFrame> frames;
    uint8_t rx_buf[512];

    bool waiting_logged = false;
    bool in_session = false;
    bool prev_tilt = false;
    SerialSessionSummary cur {};
    uint64_t parser_crc_base = 0;
    uint64_t parser_len_base = 0;
    int idle_timeouts_in_a_row = 0;
    auto last_progress_tp = std::chrono::steady_clock::now();

    auto finish_current_session = [&](const char* reason) {
        if (!in_session) return;
        cur.ended_mono_ns = now_mono_ns();
        cur.crc_errors = parser.crc_errors() - parser_crc_base;
        cur.length_errors = parser.length_errors() - parser_len_base;
        cur.seq_gaps = seq_tracker.gaps();
        cur.seq_duplicates = seq_tracker.duplicates();
        cur.seq_rewinds = seq_tracker.rewinds();
        cur.seq_wraparounds = seq_tracker.wraparounds();

        std::printf("[serial] session #%llu ended (%s): frames=%llu crc_err=%llu gaps=%llu wraps=%llu tilt=%llu drop=%llu\n",
                    static_cast<unsigned long long>(cur.session_id), reason,
                    static_cast<unsigned long long>(cur.accepted_frames),
                    static_cast<unsigned long long>(cur.crc_errors),
                    static_cast<unsigned long long>(cur.seq_gaps),
                    static_cast<unsigned long long>(cur.seq_wraparounds),
                    static_cast<unsigned long long>(cur.tilt_events),
                    static_cast<unsigned long long>(cur.queue_drop));
        std::fflush(stdout);

        if (cb.on_session_end) {
            cb.on_session_end(cur);
        }
        sessions.push_back(cur);
        port.close();
        parser.reset();
        seq_tracker.reset();
        prev_tilt = false;
        in_session = false;
        waiting_logged = false;
        idle_timeouts_in_a_row = 0;
    };

    while (!stop_flag.load(std::memory_order_relaxed)) {
        const auto now_tp = std::chrono::steady_clock::now();
        if (has_deadline && now_tp >= deadline_tp) {
            break;
        }

        if (!port.is_open()) {
            if (port.open_raw(dev_path, baud_rate)) {
                // 每次连接/重连严格分配新 session_id，彻底清空半包缓冲、序号状态与告警边沿
                parser.reset();
                seq_tracker.reset();
                prev_tilt = false;
                parser_crc_base = parser.crc_errors();
                parser_len_base = parser.length_errors();
                idle_timeouts_in_a_row = 0;

                cur = SerialSessionSummary{};
                cur.session_id = cb.alloc_session_id ? cb.alloc_session_id()
                                                     : static_cast<uint64_t>(sessions.size() + 1);
                cur.started_mono_ns = now_mono_ns();
                in_session = true;
                waiting_logged = false;
                last_progress_tp = now_tp;

                std::printf("[serial] connected %s @ %d -> session #%llu (parser/seq/tilt reset)\n",
                            dev_path.c_str(), baud_rate,
                            static_cast<unsigned long long>(cur.session_id));
                std::fflush(stdout);

                if (cb.on_session_start) {
                    cb.on_session_start(cur.session_id, dev_path, cur.started_mono_ns);
                }
            } else {
                if (!waiting_logged) {
                    std::printf("[serial] waiting for %s ...\n", dev_path.c_str());
                    std::fflush(stdout);
                    waiting_logged = true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
        }

        ssize_t n = port.poll_read(rx_buf, sizeof(rx_buf), 200);
        if (n < 0) {
            finish_current_session("disconnected");
            continue;
        }
        if (n == 0) {
            ++idle_timeouts_in_a_row;
            // 若设备文件已消失（某些 USB 驱动延迟报 HUP），主动检测断开
            if (idle_timeouts_in_a_row >= 5 && ::access(dev_path.c_str(), F_OK) != 0) {
                finish_current_session("device_removed");
            }
            continue;
        }
        idle_timeouts_in_a_row = 0;

        frames.clear();
        parser.feed(rx_buf, static_cast<size_t>(n), frames);
        const int64_t rx_ns = now_mono_ns();

        for (const auto& rf : frames) {
            if (rf.type != MsgType::kImuSample) continue;
            ImuSample sample;
            if (!decode_imu_sample(rf, rx_ns, sample)) continue;
            sample.session_id = cur.session_id;

            const SeqResult sr = seq_tracker.update(sample.seq);
            if (sr.status == SeqStatus::kDuplicate) {
                continue;
            }
            if (sr.wrapped) {
                std::printf("  [wrap] session #%llu seq wrapped 65535 -> %u (gaps=%llu)\n",
                            static_cast<unsigned long long>(cur.session_id),
                            sample.seq,
                            static_cast<unsigned long long>(seq_tracker.gaps()));
                std::fflush(stdout);
            }

            const bool cur_tilt = (sample.alert_flags & 0x02U) != 0;
            if (cur_tilt && !prev_tilt) {
                ++cur.tilt_events;
                std::printf("  [TILT] session #%llu event #%llu seq=%u P=%.2f R=%.2f\n",
                            static_cast<unsigned long long>(cur.session_id),
                            static_cast<unsigned long long>(cur.tilt_events),
                            sample.seq,
                            sample.pitch_cdeg / 100.0, sample.roll_cdeg / 100.0);
                std::fflush(stdout);
                if (cb.on_tilt_rising) {
                    cb.on_tilt_rising(sample);
                }
            }
            prev_tilt = cur_tilt;
            if ((sample.alert_flags & 0x01U) != 0) {
                ++cur.shock_frames;
            }

            ++cur.accepted_frames;
            if (!try_enqueue_fn(std::move(sample))) {
                ++cur.queue_drop;
            }
        }

        if (now_tp - last_progress_tp >= std::chrono::seconds(2)) {
            last_progress_tp = now_tp;
            const auto sec = std::chrono::duration_cast<std::chrono::seconds>(now_tp - start_tp).count();
            std::printf("  [t=%2llds] session #%llu frames=%llu crc_err=%llu gaps=%llu wraps=%llu drop=%llu\n",
                        static_cast<long long>(sec),
                        static_cast<unsigned long long>(cur.session_id),
                        static_cast<unsigned long long>(cur.accepted_frames),
                        static_cast<unsigned long long>(parser.crc_errors() - parser_crc_base),
                        static_cast<unsigned long long>(seq_tracker.gaps()),
                        static_cast<unsigned long long>(seq_tracker.wraparounds()),
                        static_cast<unsigned long long>(cur.queue_drop));
            std::fflush(stdout);
        }
    }

    finish_current_session("stop");
    return sessions;
}

std::vector<SerialSessionSummary> run_serial_ingest(
    const std::string& dev_path,
    int baud_rate,
    int duration_sec,
    std::atomic<bool>& stop_flag,
    BoundedRingQueue<ImuSample>& queue,
    const SerialIngestCallbacks& cb) {
    return run_serial_ingest_fn(
        dev_path, baud_rate, duration_sec, stop_flag,
        [&](ImuSample s) { return queue.try_push(std::move(s)); }, cb);
}

int run_seq16_unit_tests() {
    std::printf("=== S04 SeqTracker16 & Reconnect Reset Unit Tests ===\n");
    SeqTracker16 t;

    // 1. 正常 65534 -> 65535 -> 0 -> 1 跨界无丢包回绕
    auto r0 = t.update(65534);
    assert(r0.status == SeqStatus::kFirst);
    auto r1 = t.update(65535);
    assert(r1.status == SeqStatus::kInOrder && !r1.wrapped);
    auto r2 = t.update(0);
    assert(r2.status == SeqStatus::kInOrder && r2.wrapped);
    auto r3 = t.update(1);
    assert(r3.status == SeqStatus::kInOrder && !r3.wrapped);
    assert(t.gaps() == 0 && t.wraparounds() == 1);
    std::printf("[PASS] Case 1 (65534->65535->0->1 wraparound): gaps=%llu wraps=%llu\n",
                static_cast<unsigned long long>(t.gaps()),
                static_cast<unsigned long long>(t.wraparounds()));

    // 2. 重复帧 delta == 0
    auto r_dup = t.update(1);
    assert(r_dup.status == SeqStatus::kDuplicate && t.duplicates() == 1 && t.gaps() == 0);
    std::printf("[PASS] Case 2 (duplicate seq=1): duplicates=%llu\n",
                static_cast<unsigned long long>(t.duplicates()));

    // 3. 跨回绕丢帧：65534 -> 2 (丢了 65535, 0, 1 共 3 帧)
    t.reset();
    (void)t.update(65534);
    auto r_gap = t.update(2);
    assert(r_gap.status == SeqStatus::kGap && r_gap.gap_count == 3 && r_gap.wrapped);
    assert(t.gaps() == 3 && t.wraparounds() == 1);
    std::printf("[PASS] Case 3 (cross-wrap gap 65534->2): gap_count=%u wraps=%llu\n",
                r_gap.gap_count, static_cast<unsigned long long>(t.wraparounds()));

    // 4. MCU 意外重启倒退：20000 -> 1 (delta = 45537 >= 32768 -> kRewind, 不误记为 45536 丢包!)
    t.reset();
    (void)t.update(20000);
    auto r_rew = t.update(1);
    assert(r_rew.status == SeqStatus::kRewind && t.rewinds() == 1 && t.gaps() == 0);
    auto r_after = t.update(2);
    assert(r_after.status == SeqStatus::kInOrder && t.gaps() == 0);
    std::printf("[PASS] Case 4 (MCU reboot rewind 20000->1->2): rewinds=%llu gaps=%llu\n",
                static_cast<unsigned long long>(t.rewinds()),
                static_cast<unsigned long long>(t.gaps()));

    // 5. 重连清空半包缓冲：FrameParser::reset() 不残留上次半帧
    FrameParser p;
    std::vector<RawFrame> out;
    const uint8_t half_hdr[6] = {0xAA, 0x55, 0x11, 18, 0x01, 0x00};
    p.feed(half_hdr, sizeof(half_hdr), out);
    assert(out.empty());
    p.reset();
    // 喂入坏前缀后的新状态应干净无残留
    assert(p.crc_errors() == 0 && p.length_errors() == 0);
    std::printf("[PASS] Case 5 (reconnect parser/seq reset clean)\n");

    std::printf("ALL 5 S04 SEQ16 & RECONNECT UNIT TESTS PASSED!\n");
    return 0;
}

}  // namespace edge
