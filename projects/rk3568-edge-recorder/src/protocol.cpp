#include "protocol.hpp"

#include <cstring>

namespace edge {

static uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static int16_t read_i16_le(const uint8_t* p) {
    return static_cast<int16_t>(read_u16_le(p));
}

static uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t crc16_ccitt(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000) {
                crc = static_cast<uint16_t>((crc << 1) ^ 0x1021);
            } else {
                crc = static_cast<uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

void FrameParser::feed(const uint8_t* data, size_t len, std::vector<RawFrame>& out_frames) {
    buf_.insert(buf_.end(), data, data + len);

    // 帧结构：[AA][55][ver_type][len][seq(2)][tick(4)][payload(len)][crc16(2)]
    // 最小帧长度 = 2 + 1 + 1 + 2 + 4 + 0 + 2 = 12 字节
    constexpr size_t kMinFrameBytes = 12;

    size_t pos = 0;
    while (buf_.size() - pos >= kMinFrameBytes) {
        if (buf_[pos] != kFrameHead0 || buf_[pos + 1] != kFrameHead1) {
            ++pos;
            continue;
        }

        const uint8_t ver_type = buf_[pos + 2];
        const uint8_t ver = (ver_type >> 4) & 0x0F;
        const uint8_t msg_type = ver_type & 0x0F;
        const uint8_t payload_len = buf_[pos + 3];

        if (ver != kProtoVer || payload_len > kMaxPayload) {
            ++length_errors_;
            ++pos;  // 假帧头：只滑动 1 字节重同步，不丢弃后续有效字节
            continue;
        }

        const size_t total_len = kMinFrameBytes + payload_len;
        if (buf_.size() - pos < total_len) {
            break;  // 半包：等待下一次 read() 补齐
        }

        const uint16_t calc_crc = crc16_ccitt(&buf_[pos + 2], total_len - 4);
        const uint16_t recv_crc = read_u16_le(&buf_[pos + total_len - 2]);
        if (calc_crc != recv_crc) {
            ++crc_errors_;
            ++pos;  // 校验失败：滑动 1 字节重同步
            continue;
        }

        RawFrame frame;
        frame.ver = ver;
        frame.type = static_cast<MsgType>(msg_type);
        frame.seq = read_u16_le(&buf_[pos + 4]);
        frame.mcu_tick_ms = read_u32_le(&buf_[pos + 6]);
        frame.payload.assign(buf_.begin() + pos + 10, buf_.begin() + pos + 10 + payload_len);
        out_frames.push_back(std::move(frame));

        pos += total_len;
    }

    if (pos > 0) {
        buf_.erase(buf_.begin(), buf_.begin() + pos);
    }
}

bool decode_imu_sample(const RawFrame& frame, int64_t host_mono_ns, ImuSample& out) {
    if (frame.type != MsgType::kImuSample || frame.payload.size() != 18) {
        return false;
    }
    const uint8_t* p = frame.payload.data();
    out.seq = frame.seq;
    out.mcu_tick_ms = frame.mcu_tick_ms;
    out.host_mono_ns = host_mono_ns;
    out.ax = read_i16_le(p + 0);
    out.ay = read_i16_le(p + 2);
    out.az = read_i16_le(p + 4);
    out.gx = read_i16_le(p + 6);
    out.gy = read_i16_le(p + 8);
    out.gz = read_i16_le(p + 10);
    out.pitch_cdeg = read_i16_le(p + 12);
    out.roll_cdeg  = read_i16_le(p + 14);
    out.alert_flags = p[16];
    out.reserved    = p[17];
    return true;
}

}  // namespace edge
