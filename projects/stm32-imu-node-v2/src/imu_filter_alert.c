#include "imu_filter_alert.h"

#include <math.h>

#define RAD_TO_DEG 57.2957795f

/* 把角度差折叠到 (-180, +180]，避免 +179° 与 -179° 跨界被算成 -358° */
static float wrap_deg180(float deg)
{
    while (deg > 180.0f)  deg -= 360.0f;
    while (deg <= -180.0f) deg += 360.0f;
    return deg;
}

void imu_filter_init(imu_filter_t *f, float alpha, float shock_g,
                     float enter_deg, float exit_deg,
                     uint32_t enter_ms, uint32_t exit_ms)
{
    f->pitch_deg = 0.0f;
    f->roll_deg = 0.0f;
    f->gx_bias_dps = 0.0f;
    f->gy_bias_dps = 0.0f;
    f->gz_bias_dps = 0.0f;
    f->alpha = alpha;
    f->shock_thresh_g = shock_g;
    f->tilt_enter_deg = enter_deg;
    f->tilt_exit_deg = exit_deg;
    f->enter_hold_ms = enter_ms;
    f->exit_hold_ms = exit_ms;

    f->filter_initialized = 0u;
    f->tilt_state = TILT_STATE_UNINIT;
    f->enter_cand_active = 0u;
    f->enter_cand_start_ms = 0u;
    f->exit_cand_active = 0u;
    f->exit_cand_start_ms = 0u;
}

void imu_filter_set_gyro_bias(imu_filter_t *f, float gx_bias, float gy_bias, float gz_bias)
{
    f->gx_bias_dps = gx_bias;
    f->gy_bias_dps = gy_bias;
    f->gz_bias_dps = gz_bias;
}

void imu_tilt_fsm_reset_candidate(imu_filter_t *f)
{
    f->enter_cand_active = 0u;
    f->exit_cand_active = 0u;
}

uint8_t imu_tilt_fsm_step(imu_filter_t *f, float pitch_deg, float roll_deg, uint32_t now_ms)
{
    float ap = fabsf(pitch_deg);
    float ar = fabsf(roll_deg);

    /* 铁律：任一轴 >= 45° 视为超进入门槛；必须两轴均 <= 35° 才视为满足恢复条件 */
    uint8_t over_enter = (ap >= f->tilt_enter_deg || ar >= f->tilt_enter_deg) ? 1u : 0u;
    uint8_t under_exit = (ap <= f->tilt_exit_deg  && ar <= f->tilt_exit_deg)  ? 1u : 0u;

    /* 首次观测（开机校准后第一帧）：若已处于倾倒，单标 BOOT_ABNORMAL，绝不伪造正常上升沿 */
    if (f->tilt_state == TILT_STATE_UNINIT) {
        imu_tilt_fsm_reset_candidate(f);
        if (over_enter) {
            f->tilt_state = TILT_STATE_BOOT_ABNORMAL;
        } else {
            f->tilt_state = TILT_STATE_NORMAL;
        }
    } else if (f->tilt_state == TILT_STATE_NORMAL) {
        f->exit_cand_active = 0u;
        if (over_enter) {
            if (!f->enter_cand_active) {
                f->enter_cand_active = 1u;
                f->enter_cand_start_ms = now_ms;
            } else if ((uint32_t)(now_ms - f->enter_cand_start_ms) >= f->enter_hold_ms) {
                f->tilt_state = TILT_STATE_CONFIRMED;
                f->enter_cand_active = 0u;
            }
        } else {
            f->enter_cand_active = 0u;
        }
    } else {
        /* TILT_STATE_CONFIRMED 或 TILT_STATE_BOOT_ABNORMAL：必须两轴均 <= 35° 持续 500ms 才恢复 */
        f->enter_cand_active = 0u;
        if (under_exit) {
            if (!f->exit_cand_active) {
                f->exit_cand_active = 1u;
                f->exit_cand_start_ms = now_ms;
            } else if ((uint32_t)(now_ms - f->exit_cand_start_ms) >= f->exit_hold_ms) {
                f->tilt_state = TILT_STATE_NORMAL;
                f->exit_cand_active = 0u;
            }
        } else {
            f->exit_cand_active = 0u;
        }
    }

    if (f->tilt_state == TILT_STATE_CONFIRMED) {
        return IMU_ALERT_TILT;
    }
    if (f->tilt_state == TILT_STATE_BOOT_ABNORMAL) {
        return IMU_ALERT_BOOT_TILT;
    }
    return 0u;
}

uint8_t imu_filter_update(imu_filter_t *f,
                          float ax_g, float ay_g, float az_g,
                          float gx_dps, float gy_dps, float gz_dps,
                          float dt_sec, uint32_t now_ms)
{
    (void)gz_dps;

    /* 1. 加速度计低频倾角（假设芯片水平正放时 Z 轴朝上 ≈ +1g） */
    float acc_roll  = atan2f(ay_g, az_g) * RAD_TO_DEG;
    float acc_pitch = atan2f(-ax_g, sqrtf(ay_g * ay_g + az_g * az_g)) * RAD_TO_DEG;
    float acc_norm  = sqrtf(ax_g * ax_g + ay_g * ay_g + az_g * az_g);

    if (!f->filter_initialized) {
        f->pitch_deg = acc_pitch;
        f->roll_deg  = acc_roll;
        f->filter_initialized = 1u;
    } else {
        float gyro_x = gx_dps - f->gx_bias_dps;
        float gyro_y = gy_dps - f->gy_bias_dps;

        float pred_roll  = wrap_deg180(f->roll_deg  + gyro_x * dt_sec);
        float pred_pitch = wrap_deg180(f->pitch_deg + gyro_y * dt_sec);

        /* 强运动加速度/冲击时（合加速度显著偏离 1g）降低加速度修正权重，防动态扰动 */
        float accel_weight = (fabsf(acc_norm - 1.0f) > 0.35f) ? 0.0f : (1.0f - f->alpha);

        f->roll_deg  = wrap_deg180(pred_roll  + accel_weight * wrap_deg180(acc_roll  - pred_roll));
        f->pitch_deg = wrap_deg180(pred_pitch + accel_weight * wrap_deg180(acc_pitch - pred_pitch));
    }

    /* 2. 迟滞倾倒状态机（bit1=确认倾倒, bit2=开机异常） */
    uint8_t flags = imu_tilt_fsm_step(f, f->pitch_deg, f->roll_deg, now_ms);

    /* 3. 独立冲击检测（bit0），倾倒期间仍可独立报冲击 */
    if (acc_norm >= f->shock_thresh_g) {
        flags |= IMU_ALERT_SHOCK;
    }
    return flags;
}
