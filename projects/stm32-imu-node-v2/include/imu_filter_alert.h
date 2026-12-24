#ifndef IMU_FILTER_ALERT_H
#define IMU_FILTER_ALERT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 沿用 30B 二进制帧 alert_flags (1 字节位图，帧长不变) */
#define IMU_ALERT_SHOCK      (1u << 0)  /* bit0: 独立瞬时冲击 (acc_norm >= shock_thresh_g) */
#define IMU_ALERT_TILT       (1u << 1)  /* bit1: 已确认倾倒状态 (持续保持直到恢复，上升沿触发事件) */
#define IMU_ALERT_BOOT_TILT  (1u << 2)  /* bit2: 开机校准完成时即处于倾倒状态 (恢复前不触发新事件) */

typedef enum {
    TILT_STATE_UNINIT = 0,
    TILT_STATE_NORMAL,
    TILT_STATE_CONFIRMED,
    TILT_STATE_BOOT_ABNORMAL
} tilt_state_t;

typedef struct {
    float pitch_deg;
    float roll_deg;
    float gx_bias_dps;
    float gy_bias_dps;
    float gz_bias_dps;
    float alpha;                /* 一阶互补滤波系数，200Hz 建议 0.98f */
    float shock_thresh_g;       /* 独立冲击阈值，例如 2.5f */
    float tilt_enter_deg;       /* 倾倒进入门槛，默认 45.0f */
    float tilt_exit_deg;        /* 倾倒恢复门槛，默认 35.0f */
    uint32_t enter_hold_ms;     /* 确认进入持续时间，默认 200 ms */
    uint32_t exit_hold_ms;      /* 确认恢复持续时间，默认 500 ms */

    uint8_t filter_initialized;
    tilt_state_t tilt_state;
    uint8_t enter_cand_active;
    uint32_t enter_cand_start_ms;
    uint8_t exit_cand_active;
    uint32_t exit_cand_start_ms;
} imu_filter_t;

void imu_filter_init(imu_filter_t *f, float alpha, float shock_g,
                     float enter_deg, float exit_deg,
                     uint32_t enter_ms, uint32_t exit_ms);

void imu_filter_set_gyro_bias(imu_filter_t *f, float gx_bias, float gy_bias, float gz_bias);

/* 采样超时、读失败、STOP、RATE 变频时清除候选计时，防止跨断层误累计 */
void imu_tilt_fsm_reset_candidate(imu_filter_t *f);

/* 纯状态机步进（便于实验 A 合成角度序列直接单元测试，无符号 Tick 差计时） */
uint8_t imu_tilt_fsm_step(imu_filter_t *f, float pitch_deg, float roll_deg, uint32_t now_ms);

/* 200Hz 周期更新：互补滤波(含 ±180° 短方向角差) + 迟滞倾倒状态机 + 独立冲击检测 */
uint8_t imu_filter_update(imu_filter_t *f,
                          float ax_g, float ay_g, float az_g,
                          float gx_dps, float gy_dps, float gz_dps,
                          float dt_sec, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
