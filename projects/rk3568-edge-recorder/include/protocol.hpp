#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace edge {

// 端边统一紧凑二进制协议帧：
// [0xAA][0x55][ver_type(1B)][len(1B)][seq(2B LE)][tick_ms(4B LE)][payload(len B)][crc16(2B LE)]
constexpr uint8_t kFrameHead0 = 0xAA;
constexpr uint8_t kFrameHead1 = 0x55;
constexpr uint8_t kProtoVer   = 0x01;
constexpr size_t  kMaxPayload = 128;

enum class MsgType : uint8_t {
    kImuSample = 0x01,  // STM32 -> RK3568 200Hz 惯导+姿态+事件告警
    kCmdReq    = 0x02,  // RK3568 -> STM32 控制命令 (START/STOP/RATE/SAVE_CFG/RES)
    kCmdAck    = 0x03,  // STM32 -> RK3568 命令应答
};

// 惯导样本载荷（小端序序列化，固定 18 字节载荷，整帧固定 30 字节）
struct ImuSample {
    uint64_t session_id = 0;    // 所属连接会话 ID（每次重连严格递增）
    uint16_t seq = 0;
    uint32_t mcu_tick_ms = 0;
    int64_t  host_mono_ns = 0;  // RK3568 接收时的 CLOCK_MONOTONIC 时间戳
    int16_t  ax = 0, ay = 0, az = 0;
    int16_t  gx = 0, gy = 0, gz = 0;
    int16_t  pitch_cdeg = 0;    // 0.01 度单位，避免浮点跨端对齐问题
    int16_t  roll_cdeg  = 0;
    uint8_t  alert_flags = 0;   // bit0: 冲击越限, bit1: 倾角越限
    uint8_t  reserved    = 0;
};

struct RawFrame {
    uint8_t  ver = kProtoVer;
    MsgType  type = MsgType::kImuSample;
    uint16_t seq = 0;
    uint32_t mcu_tick_ms = 0;
    std::vector<uint8_t> payload;
};

// CRC16-CCITT (poly 0x1021, init 0xFFFF)
uint16_t crc16_ccitt(const uint8_t* data, size_t len);

// 抗粘包、半包、载荷撞帧头重同步的流式状态机解析器
class FrameParser {
public:
    void feed(const uint8_t* data, size_t len, std::vector<RawFrame>& out_frames);
    void reset() { buf_.clear(); }
    uint64_t crc_errors() const { return crc_errors_; }
    uint64_t length_errors() const { return length_errors_; }

private:
    std::vector<uint8_t> buf_;
    uint64_t crc_errors_ = 0;
    uint64_t length_errors_ = 0;
};

bool decode_imu_sample(const RawFrame& frame, int64_t host_mono_ns, ImuSample& out);

}  // namespace edge
