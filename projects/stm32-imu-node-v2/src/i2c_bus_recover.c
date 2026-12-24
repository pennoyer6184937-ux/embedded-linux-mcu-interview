#include "i2c_bus_recover.h"
#include "stm32f4xx_hal.h"

static void tiny_delay_10us(void)
{
    /* HSI 16MHz 下约 10us（恢复时钟约 50kHz，兼顾长飞线边沿与逻辑分析仪观测） */
    for (volatile uint32_t i = 0U; i < 24U; ++i) {
        __NOP();
    }
}

uint8_t i2c1_bus_recover_9scl(uint8_t force_9_clocks)
{
    __HAL_RCC_GPIOB_CLK_ENABLE();

    /* 1. 将 PB8(SCL) 与 PB9(SDA) 临时切为通用开漏输出 + 上拉 */
    GPIO_InitTypeDef gpio = {0};
    gpio.Pin   = GPIO_PIN_8 | GPIO_PIN_9;
    gpio.Mode  = GPIO_MODE_OUTPUT_OD;
    gpio.Pull  = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOB, &gpio);

    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8 | GPIO_PIN_9, GPIO_PIN_SET);
    tiny_delay_10us();

    /* 2. 输出最多 9 个 SCL 时钟脉冲，把从机移位寄存器剩余位推完释放 SDA */
    for (int i = 0; i < 9; ++i) {
        if (!force_9_clocks && HAL_GPIO_ReadPin(GPIOB, GPIO_PIN_9) == GPIO_PIN_SET) {
            break;
        }
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_RESET);
        tiny_delay_10us();
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_SET);
        tiny_delay_10us();
    }

    /* 3. 生成 STOP 条件：SCL 高电平时 SDA 由低变高 */
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_RESET);
    tiny_delay_10us();
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_RESET);
    tiny_delay_10us();
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_SET);
    tiny_delay_10us();
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_SET);
    tiny_delay_10us();

    uint8_t sda_ok = (HAL_GPIO_ReadPin(GPIOB, GPIO_PIN_9) == GPIO_PIN_SET) ? 1U : 0U;

    /* 4. 硬件强制复位 I2C1 外设（清除 STM32F4 内部锁死的 BUSY/BERR 标志） */
    __HAL_RCC_I2C1_FORCE_RESET();
    tiny_delay_10us();
    __HAL_RCC_I2C1_RELEASE_RESET();

    return sda_ok;
}
