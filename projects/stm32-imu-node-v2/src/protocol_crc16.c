#include "protocol_crc16.h"

static void put_u16_le(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

uint16_t proto_crc16_ccitt(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

size_t proto_pack_imu_frame(uint16_t seq, uint32_t tick_ms,
                            const imu_payload_t *p, uint8_t *out_buf, size_t out_cap) {
    /* 帧格式：[AA][55][ver|type][len=18][seq(2)][tick(4)][payload(18)][crc16(2)] = 30B */
    const size_t total_len = 30u;
    if (!p || !out_buf || out_cap < total_len) {
        return 0u;
    }

    out_buf[0] = PROTO_HEAD0;
    out_buf[1] = PROTO_HEAD1;
    out_buf[2] = (uint8_t)((PROTO_VERSION << 4) | (PROTO_MSG_IMU & 0x0Fu));
    out_buf[3] = 18u;
    put_u16_le(&out_buf[4], seq);
    put_u32_le(&out_buf[6], tick_ms);

    put_u16_le(&out_buf[10], (uint16_t)p->ax);
    put_u16_le(&out_buf[12], (uint16_t)p->ay);
    put_u16_le(&out_buf[14], (uint16_t)p->az);
    put_u16_le(&out_buf[16], (uint16_t)p->gx);
    put_u16_le(&out_buf[18], (uint16_t)p->gy);
    put_u16_le(&out_buf[20], (uint16_t)p->gz);
    put_u16_le(&out_buf[22], (uint16_t)p->pitch_cdeg);
    put_u16_le(&out_buf[24], (uint16_t)p->roll_cdeg);
    out_buf[26] = p->alert_flags;
    out_buf[27] = p->reserved;

    uint16_t crc = proto_crc16_ccitt(&out_buf[2], 26u);
    put_u16_le(&out_buf[28], crc);
    return total_len;
}
