/* Day 2 + Day 3 升级版：200Hz DRDY 中断采样 + 400kHz I2C + 开机零偏校准 + 一阶互补滤波 + 冲击/倾角越限检测 */
#include "app.h"
#include "board.h"
#include "imu_filter_alert.h"
#include "i2c_bus_recover.h"
#include "protocol_crc16.h"
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define APP_ENABLE_IWDG       1
#define APP_BINARY_STREAM     1        /* 1: 30B 二进制 CRC16 全速 200Hz 上行; 0: 调试文本 */
#define DEFAULT_RATE_HZ       200U
#define CAL_SAMPLE_COUNT      200U     /* 开机静置 1 秒（200 帧）做陀螺仪零偏校准 */
#define ACCEL_LSB_PER_G       4096.0f  /* ±8g 量程 (ACCEL_CONFIG = 0x10) */
#define GYRO_LSB_PER_DPS      32.8f    /* ±1000°/s 量程 (GYRO_CONFIG = 0x10) */
#define TEXT_PRINT_DECIMATION 10U      /* 仅文本调试模式下每 10 帧打印 1 次 */

/* 软硬协同看门狗：多任务原子心跳位图（所有核心任务均报有效进展才允许喂 IWDG） */
#define HB_BIT_ACQ_TASK       (1U << 0)
#define HB_BIT_COMM_TASK      (1U << 1)
#define HB_ALL_REQUIRED       (HB_BIT_ACQ_TASK | HB_BIT_COMM_TASK)

typedef enum {
    ACQ_STARTING = 0,
    ACQ_CALIBRATING,
    ACQ_RUNNING,
    ACQ_PAUSED,
    ACQ_FAULT
} AcqMode;

typedef struct {
    AcqMode mode;
    bool comm_ready;
    bool sample_seen;
    bool watchdog_started;
    TickType_t acq_checked;
    TickType_t comm_checked;
    TickType_t sample_tick;
    TickType_t run_since;
} HealthState;

typedef struct {
    uint32_t seq;
    TickType_t read_tick;
    int16_t ax, ay, az;
    int16_t gx, gy, gz;
    int16_t pitch_cdeg;   /* 0.01° 定点单位，例：1234 表示 12.34° */
    int16_t roll_cdeg;
    uint8_t alert_flags;  /* bit0=冲击越限, bit1=倾角越限 */
    uint8_t dt_ms;        /* 与上一帧的实际时间间隔 (ms) */
} Sample;

typedef enum {
    CMD_STATUS,
    CMD_START,
    CMD_STOP,
    CMD_RATE
} CommandKind;

typedef struct {
    CommandKind Kind;
    uint16_t rate_hz;
} Command;

typedef struct {
    CommandKind Kind;
    bool ok;
    bool running;
    uint16_t rate_hz;
    uint32_t seq;
    uint32_t read_fail;
    uint32_t queue_drop;
    uint32_t wait_timeout;
    uint8_t min_dt_ms;
    uint8_t max_dt_ms;
} Reply;

static HealthState health_state;
static TaskHandle_t comm_task;
static TaskHandle_t health_task;
static QueueHandle_t sample_queue;
static TaskHandle_t acq_task;
static QueueHandle_t cmd_queue;
static QueueHandle_t reply_queue;
static I2C_HandleTypeDef hi2c1;

static char command_line[32];
static size_t command_used;
static bool discard_line;
static bool waiting_reply;
static bool output_enabled = true;
static volatile uint32_t g_i2c_recover_cnt;
static volatile uint32_t g_diag_read_fail;
static volatile uint32_t g_diag_wait_timeout;
static volatile uint32_t g_diag_seq;
static volatile uint32_t g_hb_mask;
static volatile uint32_t g_iwdg_feeds;
static volatile bool g_req_i2c_recover;
static volatile bool g_sim_acq_hang;
static const char *const command_names[] = {"STATUS", "START", "STOP", "RATE"};

void AppTask(void *argument);
static void CommTask(void *argument);
static void HealthTask(void *argument);
static void Health_ReportAcquisition(AcqMode mode, bool sampled);
static void Health_ReportCommunication(void);
static bool Health_IsHealthy(const HealthState *s, TickType_t now);

void App_Start(void)
{
    /* 200Hz 下把样本队列从 8 扩大到 32，抗通信抖动 */
    sample_queue = xQueueCreate(32U, sizeof(Sample));
    cmd_queue    = xQueueCreate(1U, sizeof(Command));
    reply_queue  = xQueueCreate(1U, sizeof(Reply));
    if (sample_queue == NULL || cmd_queue == NULL || reply_queue == NULL) {
        Board_Fatal("queue creation failed");
    }

    /* 优先级重构：AppTask(3 最高) > CommTask(2) > HealthTask(1 最低，顺带感知 CPU 饿死) */
    BaseType_t st = xTaskCreate(AppTask, "acquire", 512U, NULL, 3U, &acq_task);
    if (st != pdPASS) Board_Fatal("acquire task creation failed");

    st = xTaskCreate(CommTask, "comm", 512U, NULL, 2U, &comm_task);
    if (st != pdPASS) Board_Fatal("comm task creation failed");

    st = xTaskCreate(HealthTask, "health", 256U, NULL, 1U, &health_task);
    if (st != pdPASS) Board_Fatal("health task creation failed");
}

static HAL_StatusTypeDef Imu_SetDivider(uint8_t divider)
{
    return HAL_I2C_Mem_Write(
        &hi2c1, 0x68U << 1, 0x19U, I2C_MEMADD_SIZE_8BIT,
        &divider, 1U, 20U);
}

static uint8_t RateToDivider(uint16_t rate_hz)
{
    /* DLPF=3 时陀螺仪内部基准速率 = 1000Hz，SampleRate = 1000 / (1 + div) */
    switch (rate_hz) {
        case 200U: return 4U;
        case 100U: return 9U;
        case 50U:  return 19U;
        case 10U:  return 99U;
        case 5U:   return 199U;
        default:   return 4U;
    }
}

static void Imu_Init(void)
{
    uint8_t value;
    HAL_StatusTypeDef st;

    /* 1. 复位 MPU6050 */
    value = 0x80U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x6BU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU reset failed");
    vTaskDelay(pdMS_TO_TICKS(100U));

    /* 2. 唤醒并选择陀螺仪 X 轴 PLL 作为时钟源 */
    value = 0x01U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x6BU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU wake failed");
    vTaskDelay(pdMS_TO_TICKS(50U));

    /* 3. 使能全部六轴 */
    value = 0x00U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x6CU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU axes config failed");

    /* 4. 先关闭中断，配完量程和采样率再开启 */
    value = 0x00U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x38U, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU interrupt disable failed");

    /* 5. 配置 DLPF = 3 (约 44Hz 低通，内部基准 1kHz) */
    value = 0x03U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1AU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU DLPF config failed");

    /* 6. 分频 = 4 → 1000 / (1 + 4) = 200Hz */
    st = Imu_SetDivider(RateToDivider(DEFAULT_RATE_HZ));
    if (st != HAL_OK) Board_Fatal("IMU 200Hz divider failed");

    /* 7. 陀螺仪量程 ±1000°/s (0x10) */
    value = 0x10U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1BU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU gyro config failed");

    /* 8. 加速度计量程 ±8g (0x10)，避免冲击告警在 ±2g 下饱和 */
    value = 0x10U;
    st = HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1CU, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U);
    if (st != HAL_OK) Board_Fatal("IMU accel config failed");
}

static void ImuBus_Init(void)
{
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_I2C1_CLK_ENABLE();

    GPIO_InitTypeDef pins = {0};
    pins.Pin = GPIO_PIN_8 | GPIO_PIN_9;
    pins.Mode = GPIO_MODE_AF_OD;
    pins.Pull = GPIO_NOPULL;
    pins.Speed = GPIO_SPEED_FREQ_HIGH;
    pins.Alternate = GPIO_AF4_I2C1;
    HAL_GPIO_Init(GPIOB, &pins);

    hi2c1.Instance = I2C1;
    /* 飞线稳态 200kHz Fast Mode：14B 读取仅 ~0.8ms (远小于 5ms)，抗长杜邦线电容干扰裕量翻倍 */
    hi2c1.Init.ClockSpeed = 200000U;
    hi2c1.Init.DutyCycle = I2C_DUTYCYCLE_2;
    hi2c1.Init.OwnAddress1 = 0U;
    hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
    hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    hi2c1.Init.OwnAddress2 = 0U;
    hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;

    if (HAL_I2C_Init(&hi2c1) != HAL_OK) {
        Board_Fatal("I2C init failed");
    }
}

static HAL_StatusTypeDef Imu_ReadRaw(Sample *out)
{
    uint8_t bytes[14];
    HAL_StatusTypeDef st = HAL_I2C_Mem_Read(
        &hi2c1, 0x68U << 1, 0x3BU, I2C_MEMADD_SIZE_8BIT,
        bytes, sizeof(bytes), 10U);
    if (st != HAL_OK) {
        return st;
    }

    out->ax = (int16_t)(((uint16_t)bytes[0]  << 8) | bytes[1]);
    out->ay = (int16_t)(((uint16_t)bytes[2]  << 8) | bytes[3]);
    out->az = (int16_t)(((uint16_t)bytes[4]  << 8) | bytes[5]);
    /* bytes[6..7] 为温度字段，跳过 */
    out->gx = (int16_t)(((uint16_t)bytes[8]  << 8) | bytes[9]);
    out->gy = (int16_t)(((uint16_t)bytes[10] << 8) | bytes[11]);
    out->gz = (int16_t)(((uint16_t)bytes[12] << 8) | bytes[13]);
    return HAL_OK;
}

static HAL_StatusTypeDef Imu_ReadRawRetry(Sample *out)
{
    HAL_StatusTypeDef st = HAL_ERROR;
    for (uint32_t attempt = 0U; attempt < 3U; ++attempt) {
        st = Imu_ReadRaw(out);
        if (st == HAL_OK) {
            return HAL_OK;
        }
        if (attempt < 2U) {
            vTaskDelay(pdMS_TO_TICKS(1U));
        }
    }
    return st;
}

static bool Imu_RecoverAndReinit(uint16_t rate_hz)
{
    ++g_i2c_recover_cnt;
    HAL_NVIC_DisableIRQ(EXTI15_10_IRQn);
    (void)HAL_I2C_DeInit(&hi2c1);
    (void)i2c1_bus_recover_9scl(1U);
    ImuBus_Init();

    uint8_t val;
    /* 唤醒 + 选 X 轴 PLL */
    val = 0x01U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x6BU, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10U));
    val = 0x00U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x6CU, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    val = 0x03U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1AU, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    if (Imu_SetDivider(RateToDivider(rate_hz)) != HAL_OK) return false;
    val = 0x10U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1BU, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    val = 0x10U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x1CU, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    val = 0x00U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x37U, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    uint8_t int_st = 0U;
    if (HAL_I2C_Mem_Read(&hi2c1, 0x68U << 1, 0x3AU, I2C_MEMADD_SIZE_8BIT, &int_st, 1U, 20U) != HAL_OK) return false;

    __HAL_GPIO_EXTI_CLEAR_IT(GPIO_PIN_10);
    HAL_NVIC_ClearPendingIRQ(EXTI15_10_IRQn);
    HAL_NVIC_EnableIRQ(EXTI15_10_IRQn);

    val = 0x01U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x38U, I2C_MEMADD_SIZE_8BIT, &val, 1U, 20U) != HAL_OK) return false;
    (void)ulTaskNotifyTake(pdTRUE, 0U);
    return true;
}

void AppTask(void *argument)
{
    (void)argument;

    /* 上电先执行一次 9-SCL 总线自愈，防止 MCU 意外复位时 MPU6050 仍拉低 SDA */
    (void)i2c1_bus_recover_9scl(1U);
    ImuBus_Init();
    Imu_Init();

    /* 配置 INT：高有效、推挽输出、50us 脉冲模式 */
    uint8_t value = 0x00U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x37U, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U) != HAL_OK) {
        Board_Fatal("IMU INT pin config failed");
    }

    uint8_t int_status = 0U;
    if (HAL_I2C_Mem_Read(&hi2c1, 0x68U << 1, 0x3AU, I2C_MEMADD_SIZE_8BIT, &int_status, 1U, 20U) != HAL_OK) {
        Board_Fatal("IMU INT status read failed");
    }

    __HAL_GPIO_EXTI_CLEAR_IT(GPIO_PIN_10);
    HAL_NVIC_ClearPendingIRQ(EXTI15_10_IRQn);
    HAL_NVIC_EnableIRQ(EXTI15_10_IRQn);

    /* 开启 MPU6050 DATA_RDY_EN 中断 */
    value = 0x01U;
    if (HAL_I2C_Mem_Write(&hi2c1, 0x68U << 1, 0x38U, I2C_MEMADD_SIZE_8BIT, &value, 1U, 20U) != HAL_OK) {
        Board_Fatal("IMU data-ready enable failed");
    }

    /* 初始化一阶互补滤波器 + 迟滞倾倒状态机：alpha=0.98, 冲击=2.5g, 进入=45°/200ms, 恢复=35°/500ms */
    imu_filter_t filter;
    imu_filter_init(&filter, 0.98f, 2.5f, 45.0f, 35.0f, 200U, 500U);

    /* 开机静置 1 秒（200 帧）陀螺仪零偏校准 */
    Health_ReportAcquisition(ACQ_CALIBRATING, false);
    float sum_gx = 0.0f, sum_gy = 0.0f, sum_gz = 0.0f;
    uint32_t cal_ok = 0U;
    Sample item = {0};
    while (cal_ok < CAL_SAMPLE_COUNT) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50U)) > 0U) {
            if (Imu_ReadRawRetry(&item) == HAL_OK) {
                sum_gx += (float)item.gx / GYRO_LSB_PER_DPS;
                sum_gy += (float)item.gy / GYRO_LSB_PER_DPS;
                sum_gz += (float)item.gz / GYRO_LSB_PER_DPS;
                ++cal_ok;
            }
        }
        Health_ReportAcquisition(ACQ_CALIBRATING, false);
    }
    imu_filter_set_gyro_bias(&filter,
                             sum_gx / (float)CAL_SAMPLE_COUNT,
                             sum_gy / (float)CAL_SAMPLE_COUNT,
                             sum_gz / (float)CAL_SAMPLE_COUNT);

    uint32_t seq = 0U;
    uint32_t read_fail = 0U;
    uint32_t queue_drop = 0U;
    uint32_t wait_timeout = 0U;
    uint32_t consecutive_bad_rounds = 0U;
    bool running = true;
    bool imu_fault = false;
    uint16_t rate_hz = DEFAULT_RATE_HZ;
    TickType_t prev_tick = 0U;
    uint8_t min_dt_ms = 255U;
    uint8_t max_dt_ms = 0U;

    Command received_cmd;
    Reply status_reply;

    Health_ReportAcquisition(ACQ_RUNNING, false);

    for (;;) {
        if (g_sim_acq_hang) {
            /* 诊断模式：模拟采集任务卡死（不上报 HB_BIT_ACQ_TASK），验证单任务挂起必然触发 IWDG 复位 */
            vTaskDelay(pdMS_TO_TICKS(100U));
            continue;
        }

        if (g_req_i2c_recover) {
            g_req_i2c_recover = false;
            imu_tilt_fsm_reset_candidate(&filter);
            (void)Imu_RecoverAndReinit(rate_hz);
            consecutive_bad_rounds = 0U;
            prev_tick = 0U;
        }

        if (xQueueReceive(cmd_queue, &received_cmd, 0U) == pdPASS) {
            status_reply.Kind = received_cmd.Kind;
            status_reply.ok = true;

            switch (received_cmd.Kind) {
                case CMD_STATUS:
                    status_reply.ok = !imu_fault;
                    break;
                case CMD_STOP:
                    running = false;
                    imu_tilt_fsm_reset_candidate(&filter);
                    xQueueReset(sample_queue);
                    break;
                case CMD_START:
                    if (imu_fault) {
                        status_reply.ok = false;
                        break;
                    }
                    (void)ulTaskNotifyTake(pdTRUE, 0U);
                    consecutive_bad_rounds = 0U;
                    imu_tilt_fsm_reset_candidate(&filter);
                    prev_tick = 0U;
                    min_dt_ms = 255U;
                    max_dt_ms = 0U;
                    running = true;
                    break;
                case CMD_RATE: {
                    if (imu_fault) {
                        status_reply.ok = false;
                        break;
                    }
                    HAL_StatusTypeDef rate_st = Imu_SetDivider(RateToDivider(received_cmd.rate_hz));
                    if (rate_st == HAL_OK) {
                        rate_hz = received_cmd.rate_hz;
                        imu_tilt_fsm_reset_candidate(&filter);
                        prev_tick = 0U;
                        min_dt_ms = 255U;
                        max_dt_ms = 0U;
                    } else {
                        status_reply.ok = false;
                        ++read_fail;
                    }
                    break;
                }
            }

            status_reply.running = running;
            status_reply.rate_hz = rate_hz;
            status_reply.seq = seq;
            status_reply.read_fail = read_fail;
            status_reply.queue_drop = queue_drop;
            status_reply.wait_timeout = wait_timeout;
            status_reply.min_dt_ms = (min_dt_ms == 255U) ? 0U : min_dt_ms;
            status_reply.max_dt_ms = max_dt_ms;
            if (xQueueSend(reply_queue, &status_reply, 0U) != pdPASS) {
                Board_Fatal("reply queue full");
            }
            Health_ReportAcquisition(
                imu_fault ? ACQ_FAULT : (running ? ACQ_RUNNING : ACQ_PAUSED),
                false);
        }

        uint32_t wait_ms = (rate_hz >= 50U) ? 50U : 300U;
        uint32_t n = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        if (!running) {
            Health_ReportAcquisition(imu_fault ? ACQ_FAULT : ACQ_PAUSED, false);
            continue;
        }

        bool sample_ok = false;
        if (n == 0U) {
            ++wait_timeout;
            g_diag_wait_timeout = wait_timeout;
        } else {
            /* 直接连读 14 字节，200Hz 下省去多一次 INT_STATUS I2C 事务，进一步降低总线耗时 */
            if (Imu_ReadRawRetry(&item) == HAL_OK) {
                sample_ok = true;
            } else {
                ++read_fail;
                g_diag_read_fail = read_fail;
            }
        }

        if (!sample_ok) {
            imu_tilt_fsm_reset_candidate(&filter);
            ++consecutive_bad_rounds;
            if (consecutive_bad_rounds >= 3U) {
                /* 触发 I2C 9-SCL 总线自愈并重配 MPU6050，避免单次干扰/飞线抖动永久锁死 */
                (void)Imu_RecoverAndReinit(rate_hz);
                consecutive_bad_rounds = 0U;
                prev_tick = 0U;
            }
            Health_ReportAcquisition(ACQ_RUNNING, false);
            continue;
        }

        consecutive_bad_rounds = 0U;
        TickType_t now_tick = xTaskGetTickCount();
        uint8_t dt_ms = 0U;
        if (prev_tick != 0U) {
            TickType_t diff = now_tick - prev_tick;
            dt_ms = (diff > 250U) ? 250U : (uint8_t)diff;
            if (dt_ms < min_dt_ms) min_dt_ms = dt_ms;
            if (dt_ms > max_dt_ms) max_dt_ms = dt_ms;
        }
        prev_tick = now_tick;

        /* 200Hz 边缘姿态解算 + 迟滞倾倒状态机 + 独立冲击检测 */
        float dt_sec = 1.0f / (float)rate_hz;
        float ax_g   = (float)item.ax / ACCEL_LSB_PER_G;
        float ay_g   = (float)item.ay / ACCEL_LSB_PER_G;
        float az_g   = (float)item.az / ACCEL_LSB_PER_G;
        float gx_dps = (float)item.gx / GYRO_LSB_PER_DPS;
        float gy_dps = (float)item.gy / GYRO_LSB_PER_DPS;
        float gz_dps = (float)item.gz / GYRO_LSB_PER_DPS;

        item.alert_flags = imu_filter_update(&filter, ax_g, ay_g, az_g,
                                             gx_dps, gy_dps, gz_dps,
                                             dt_sec, (uint32_t)now_tick);
        item.pitch_cdeg  = (int16_t)(filter.pitch_deg * 100.0f);
        item.roll_cdeg   = (int16_t)(filter.roll_deg  * 100.0f);
        item.seq         = ++seq;
        g_diag_seq       = seq;
        item.read_tick   = now_tick;
        item.dt_ms       = dt_ms;

        if (xQueueSend(sample_queue, &item, 0U) != pdPASS) {
            ++queue_drop;
        }

        Health_ReportAcquisition(ACQ_RUNNING, true);
    }
}

static uint8_t FrameXor(const char *body, size_t length)
{
    uint8_t sum = 0U;
    for (size_t i = 0U; i < length; ++i) {
        sum ^= (uint8_t)body[i];
    }
    return sum;
}

static int HexDigit(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

static char *Frame_ReadCommand(char *frame)
{
    if (strncmp(frame, "@1,C,", 5U) != 0 || strchr(frame + 1, '@') != NULL) {
        return NULL;
    }
    char *star = strchr(frame, '*');
    if (star == NULL || strlen(star + 1) != 2U) {
        return NULL;
    }
    int high = HexDigit(star[1]);
    int low  = HexDigit(star[2]);
    if (high < 0 || low < 0) {
        return NULL;
    }
    uint8_t expected = (uint8_t)((high << 4) | low);
    size_t length = (size_t)(star - (frame + 1));
    if (FrameXor(frame + 1, length) != expected) {
        return NULL;
    }
    *star = '\0';
    return frame + 5;
}

static void Frame_Write(const char *body)
{
    char frame[160];
    size_t length = strlen(body);
    int used = snprintf(frame, sizeof(frame), "@%s*%02X\n", body, (unsigned)FrameXor(body, length));
    if (used < 0 || (size_t)used >= sizeof(frame)) {
        Board_Fatal("frame format failed");
    }
    Board_Write(frame);
}

static void Comm_PrintResources(void)
{
    taskENTER_CRITICAL();
    HealthState snapshot = health_state;
    TickType_t now = xTaskGetTickCount();
    uint32_t feeds = g_iwdg_feeds;
    taskEXIT_CRITICAL();

    uint32_t rx_ovf = 0U, rx_idle = 0U, rx_httc = 0U;
    Board_GetRxDmaStats(&rx_ovf, &rx_idle, &rx_httc);

    uint32_t flags = Board_GetResetFlags();
    char body[150];
    int used = snprintf(
        body, sizeof(body),
        "1,R,OK,RES,%08lX,%u,%lu,%lu,%lu,%lu,%lu,%u,%u,s=%lu,rf=%lu,rec=%lu,ovf=%lu,id=%lu,ht=%lu,wd=%lu",
        (unsigned long)flags, (unsigned)((flags & RCC_CSR_IWDGRSTF) != 0U),
        (unsigned long)uxTaskGetStackHighWaterMark(acq_task),
        (unsigned long)uxTaskGetStackHighWaterMark(comm_task),
        (unsigned long)uxTaskGetStackHighWaterMark(health_task),
        (unsigned long)xPortGetFreeHeapSize(),
        (unsigned long)xPortGetMinimumEverFreeHeapSize(),
        (unsigned)snapshot.watchdog_started,
        (unsigned)Health_IsHealthy(&snapshot, now),
        (unsigned long)g_diag_seq,
        (unsigned long)g_diag_read_fail,
        (unsigned long)g_i2c_recover_cnt,
        (unsigned long)rx_ovf,
        (unsigned long)rx_idle,
        (unsigned long)rx_httc,
        (unsigned long)feeds);
    if (used < 0 || (size_t)used >= sizeof(body)) {
        Board_Fatal("resource format failed");
    }
    Frame_Write(body);
}

static void Command_ReceiveByte(uint8_t byte)
{
    if (byte == '\n') {
        if (discard_line) {
            Frame_Write("1,R,ERR,LINE");
        } else {
            if (command_used > 0U && command_line[command_used - 1U] == '\r') {
                --command_used;
            }
            command_line[command_used] = '\0';

            char *command_text = Frame_ReadCommand(command_line);
            if (command_text == NULL) {
                Frame_Write("1,R,ERR,FRAME");
                command_used = 0U;
                discard_line = false;
                return;
            }
            if (strcmp(command_text, "RES") == 0) {
                Comm_PrintResources();
                command_used = 0U;
                discard_line = false;
                return;
            }
            if (strcmp(command_text, "RECOVER") == 0) {
                g_req_i2c_recover = true;
                Frame_Write("1,R,OK,RECOVER");
                command_used = 0U;
                discard_line = false;
                return;
            }
            if (strcmp(command_text, "FAULT_WDT") == 0) {
                g_sim_acq_hang = true;
                Frame_Write("1,R,OK,FAULT_WDT");
                command_used = 0U;
                discard_line = false;
                return;
            }

            Command request = {0};
            bool recognized = true;
            if (strcmp(command_text, "STATUS") == 0) {
                request.Kind = CMD_STATUS;
            } else if (strcmp(command_text, "STOP") == 0) {
                request.Kind = CMD_STOP;
            } else if (strcmp(command_text, "START") == 0) {
                request.Kind = CMD_START;
            } else if (strcmp(command_text, "RATE,5") == 0) {
                request.Kind = CMD_RATE; request.rate_hz = 5U;
            } else if (strcmp(command_text, "RATE,10") == 0) {
                request.Kind = CMD_RATE; request.rate_hz = 10U;
            } else if (strcmp(command_text, "RATE,50") == 0) {
                request.Kind = CMD_RATE; request.rate_hz = 50U;
            } else if (strcmp(command_text, "RATE,100") == 0) {
                request.Kind = CMD_RATE; request.rate_hz = 100U;
            } else if (strcmp(command_text, "RATE,200") == 0) {
                request.Kind = CMD_RATE; request.rate_hz = 200U;
            } else {
                recognized = false;
            }

            if (!recognized) {
                Frame_Write("1,R,ERR,COMMAND");
            } else if (waiting_reply) {
                Frame_Write("1,R,ERR,BUSY");
            } else if (xQueueSend(cmd_queue, &request, 0U) == pdPASS) {
                waiting_reply = true;
                output_enabled = false;
            } else {
                Frame_Write("1,R,ERR,BUSY");
            }
        }
        command_used = 0U;
        discard_line = false;
        return;
    }

    if (discard_line) return;
    if ((command_used > 0U && command_line[command_used - 1U] == '\r') ||
        (byte != '\r' && (byte < 32U || byte > 126U)) ||
        command_used >= sizeof(command_line) - 1U) {
        discard_line = true;
        return;
    }
    command_line[command_used++] = (char)byte;
}

static void CommTask(void *argument)
{
    (void)argument;

    Board_StartRx();
#if !APP_BINARY_STREAM
    Frame_Write("1,B,NODE_V2,200HZ");
#endif
    Health_ReportCommunication();

    Sample rx;
    Reply received_reply;
    char line[112];
    static uint8_t tx_bin_buf[30]; /* 静态发送槽：单缓冲等待 DMA 完成回调释放后再复用 */

    for (;;) {
        for (unsigned count = 0U; count < 32U; ++count) {
            uint8_t byte;
            int result = Board_ReadByte(&byte);
            if (result == 0) break;
            if (result < 0) {
                command_used = 0U;
                discard_line = true;
                continue;
            }
            Command_ReceiveByte(byte);
        }

        if (xQueueReceive(reply_queue, &received_reply, 0U) == pdPASS) {
#if !APP_BINARY_STREAM
            snprintf(
                line, sizeof(line),
                "1,R,%s,%s,%u,%u,%lu,%lu,%lu,%lu,%u,%u",
                received_reply.ok ? "OK" : "ERR",
                command_names[received_reply.Kind],
                (unsigned)received_reply.running,
                (unsigned)received_reply.rate_hz,
                (unsigned long)received_reply.seq,
                (unsigned long)received_reply.read_fail,
                (unsigned long)received_reply.queue_drop,
                (unsigned long)received_reply.wait_timeout,
                (unsigned)received_reply.min_dt_ms,
                (unsigned)received_reply.max_dt_ms);
            Frame_Write(line);
#else
            (void)line;
            (void)command_names;
#endif
            output_enabled = received_reply.running;
            waiting_reply = false;
        }

        if (xQueueReceive(sample_queue, &rx, pdMS_TO_TICKS(10U)) == pdPASS) {
            if (!output_enabled) {
                Health_ReportCommunication();
                continue;
            }

#if APP_BINARY_STREAM
            imu_payload_t payload;
            payload.ax = rx.ax;
            payload.ay = rx.ay;
            payload.az = rx.az;
            payload.gx = rx.gx;
            payload.gy = rx.gy;
            payload.gz = rx.gz;
            payload.pitch_cdeg = rx.pitch_cdeg;
            payload.roll_cdeg  = rx.roll_cdeg;
            payload.alert_flags = rx.alert_flags;
            payload.reserved = 0U;

            size_t nbytes = proto_pack_imu_frame(
                (uint16_t)(rx.seq & 0xFFFFU),
                (uint32_t)rx.read_tick,
                &payload,
                tx_bin_buf,
                sizeof(tx_bin_buf));
            if (nbytes == 30U) {
                Board_WriteBytes(tx_bin_buf, nbytes);
            }
#else
            if ((rx.seq % TEXT_PRINT_DECIMATION) == 0U || rx.alert_flags != 0U) {
                int p_abs = (rx.pitch_cdeg < 0) ? -rx.pitch_cdeg : rx.pitch_cdeg;
                int r_abs = (rx.roll_cdeg  < 0) ? -rx.roll_cdeg  : rx.roll_cdeg;
                snprintf(
                    line, sizeof(line),
                    "1,D,%lu,%lu,dt=%u,P=%s%d.%02d,R=%s%d.%02d,A=%u",
                    (unsigned long)rx.seq,
                    (unsigned long)rx.read_tick,
                    (unsigned)rx.dt_ms,
                    (rx.pitch_cdeg < 0) ? "-" : "", p_abs / 100, p_abs % 100,
                    (rx.roll_cdeg  < 0) ? "-" : "", r_abs / 100, r_abs % 100,
                    (unsigned)rx.alert_flags);
                Frame_Write(line);
            }
#endif
        }
        Health_ReportCommunication();
    }
}

void EXTI15_10_IRQHandler(void)
{
    if (__HAL_GPIO_EXTI_GET_IT(GPIO_PIN_10) != RESET) {
        __HAL_GPIO_EXTI_CLEAR_IT(GPIO_PIN_10);

        BaseType_t higher_woken = pdFALSE;
        vTaskNotifyGiveFromISR(acq_task, &higher_woken);
        portYIELD_FROM_ISR(higher_woken);
    }
}

static void Health_ReportAcquisition(AcqMode mode, bool sampled)
{
    taskENTER_CRITICAL();
    TickType_t now = xTaskGetTickCount();
    if (mode == ACQ_RUNNING && health_state.mode != ACQ_RUNNING) {
        health_state.run_since = now;
    }
    health_state.mode = mode;
    health_state.acq_checked = now;
    if (sampled) {
        health_state.sample_seen = true;
        health_state.sample_tick = now;
        g_hb_mask |= HB_BIT_ACQ_TASK;
    } else if (mode == ACQ_PAUSED) {
        g_hb_mask |= HB_BIT_ACQ_TASK;
    }
    taskEXIT_CRITICAL();
}

static void Health_ReportCommunication(void)
{
    taskENTER_CRITICAL();
    health_state.comm_ready = true;
    health_state.comm_checked = xTaskGetTickCount();
    g_hb_mask |= HB_BIT_COMM_TASK;
    taskEXIT_CRITICAL();
}

static bool Health_IsHealthy(const HealthState *s, TickType_t now)
{
    if (s->mode == ACQ_STARTING || s->mode == ACQ_CALIBRATING || !s->comm_ready || !s->sample_seen) {
        return false;
    }
    bool acq_recent    = (TickType_t)(now - s->acq_checked)  <= pdMS_TO_TICKS(1000U);
    bool comm_recent   = (TickType_t)(now - s->comm_checked) <= pdMS_TO_TICKS(1000U);
    bool sample_recent = (TickType_t)(now - s->sample_tick)  <= pdMS_TO_TICKS(1500U);
    bool run_grace     = (TickType_t)(now - s->run_since)    <= pdMS_TO_TICKS(1500U);

    return acq_recent && comm_recent && (s->mode != ACQ_RUNNING || sample_recent || run_grace);
}

static void HealthTask(void *argument)
{
    (void)argument;
    bool started = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100U));
        taskENTER_CRITICAL();
        HealthState snapshot = health_state;
        TickType_t now = xTaskGetTickCount();
        bool all_beats = ((g_hb_mask & HB_ALL_REQUIRED) == HB_ALL_REQUIRED);
        if (all_beats) {
            g_hb_mask &= ~HB_ALL_REQUIRED;
        }
        taskEXIT_CRITICAL();

        bool healthy = Health_IsHealthy(&snapshot, now);
        if (!APP_ENABLE_IWDG) {
            continue;
        }
        if (!started) {
            if (!healthy || !all_beats) {
                continue;
            }
            Board_WatchdogStart();
            started = true;
            taskENTER_CRITICAL();
            health_state.watchdog_started = true;
            ++g_iwdg_feeds;
            taskEXIT_CRITICAL();
            continue;
        }
        /* 仅当所有核心任务均上报有效心跳位图且健康检查通过时，才允许喂狗 */
        if (healthy && all_beats) {
            Board_WatchdogFeed();
            taskENTER_CRITICAL();
            ++g_iwdg_feeds;
            taskEXIT_CRITICAL();
        }
    }
}
