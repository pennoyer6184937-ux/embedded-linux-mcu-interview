#ifndef PROTOCOL_CRC16_H
#define PROTOCOL_CRC16_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROTO_HEAD0      0xAAu
#define PROTO_HEAD1      0x55u
#define PROTO_VERSION    0x01u
#define PROTO_MSG_IMU    0x01u
#define PROTO_MSG_CMD    0x02u
#define PROTO_MSG_ACK    0x03u

#define IMU_ALERT_SHOCK  (1u << 0)
#define IMU_ALERT_TILT   (1u << 1)

typedef struct {
    int16_t ax, ay, az;
    int16_t gx, gy, gz;
    int16_t pitch_cdeg;   /* 0.01 deg */
    int16_t roll_cdeg;    /* 0.01 deg */
    uint8_t alert_flags;
    uint8_t reserved;
} imu_payload_t;

uint16_t proto_crc16_ccitt(const uint8_t *data, size_t len);

/* 将一帧惯导数据按小端序打包到 out_buf（固定 30 字节），返回总长度 */
size_t proto_pack_imu_frame(uint16_t seq, uint32_t tick_ms,
                            const imu_payload_t *p, uint8_t *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif
