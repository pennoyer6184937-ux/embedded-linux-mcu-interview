/* Existing F411RE board support: HSI 16MHz, LD2 PA5, USART2 PA2/PA3 115200. */
#include "board.h"
#include "uart_dma_idle_rb.h"
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>
#include <stdbool.h>
#include "queue.h"

#define UART_RX_DMA_BUF_SIZE 64U

static UART_HandleTypeDef uart2;
static IWDG_HandleTypeDef iwdg;         /* 保存独立看门狗配置 */
static uint32_t reset_flags;            /* 保存本次启动的原始复位标志快照 */
static DMA_HandleTypeDef uart2_tx_dma;  /* USART2_TX: DMA1_Stream6 Ch4 (Normal) */
static DMA_HandleTypeDef uart2_rx_dma;  /* USART2_RX: DMA1_Stream5 Ch4 (Circular) */
static TaskHandle_t tx_task;            /* 保存当前等待发送完成的任务句柄 */
static uint8_t rx_dma_buf[UART_RX_DMA_BUF_SIZE];
static spsc_ringbuf_t rx_rb;
static size_t rx_dma_last_pos;
static volatile uint32_t rx_idle_irqs;
static volatile uint32_t rx_ht_tc_irqs;
static volatile bool rx_gap;
const char * volatile board_error_reason;

void Board_Fatal(const char *reason)
{
    /* Safe observable stop, also used from hooks: no UART or HAL_Delay here. */
    board_error_reason = reason;
    __disable_irq();
    __HAL_RCC_GPIOA_CLK_ENABLE();
    GPIOA->MODER = (GPIOA->MODER & ~(3UL << 10U)) | (1UL << 10U);
    GPIOA->BSRR = GPIO_PIN_5;
    for (;;) { __NOP(); }
}

static void Clock_Init(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_ClkInitTypeDef clk = {0};
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    osc.HSIState = RCC_HSI_ON;
    osc.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    osc.PLL.PLLState = RCC_PLL_OFF;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) Board_Fatal("clock source");
    clk.ClockType = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK |
                    RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_HSI;
    clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV1;
    clk.APB2CLKDivider = RCC_HCLK_DIV1;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_0) != HAL_OK) Board_Fatal("clock bus");
}
static void UartTxDma_Init(void){
    __HAL_RCC_DMA1_CLK_ENABLE();

    uart2_tx_dma.Instance = DMA1_Stream6;
    uart2_tx_dma.Init.Channel = DMA_CHANNEL_4;
    uart2_tx_dma.Init.Direction = DMA_MEMORY_TO_PERIPH;
    uart2_tx_dma.Init.PeriphInc = DMA_PINC_DISABLE; //外设地址固定
    uart2_tx_dma.Init.MemInc = DMA_MINC_ENABLE;  //内存地址递增
    uart2_tx_dma.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    uart2_tx_dma.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    uart2_tx_dma.Init.Mode = DMA_NORMAL;  //本次指定的字节搬完就结束；下一帧再启动
    uart2_tx_dma.Init.Priority = DMA_PRIORITY_LOW;
    uart2_tx_dma.Init.FIFOMode = DMA_FIFOMODE_DISABLE;

    if(HAL_DMA_Init(&uart2_tx_dma) != HAL_OK){
        Board_Fatal("UART DMA init failed");
    }
    __HAL_LINKDMA(&uart2, hdmatx, uart2_tx_dma);

    HAL_NVIC_SetPriority(DMA1_Stream6_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(DMA1_Stream6_IRQn);

    /* USART2_RX: DMA1_Stream5 Channel 4 Circular 循环模式 + HT/TC/IDLE 增量搬运 */
    uart2_rx_dma.Instance = DMA1_Stream5;
    uart2_rx_dma.Init.Channel = DMA_CHANNEL_4;
    uart2_rx_dma.Init.Direction = DMA_PERIPH_TO_MEMORY;
    uart2_rx_dma.Init.PeriphInc = DMA_PINC_DISABLE;
    uart2_rx_dma.Init.MemInc = DMA_MINC_ENABLE;
    uart2_rx_dma.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    uart2_rx_dma.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    uart2_rx_dma.Init.Mode = DMA_CIRCULAR;
    uart2_rx_dma.Init.Priority = DMA_PRIORITY_MEDIUM;
    uart2_rx_dma.Init.FIFOMode = DMA_FIFOMODE_DISABLE;

    if (HAL_DMA_Init(&uart2_rx_dma) != HAL_OK) {
        Board_Fatal("UART RX DMA init failed");
    }
    __HAL_LINKDMA(&uart2, hdmarx, uart2_rx_dma);

    HAL_NVIC_SetPriority(DMA1_Stream5_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(DMA1_Stream5_IRQn);
}
void Board_Init(void)
{
    reset_flags = RCC->CSR;
    __HAL_RCC_CLEAR_RESET_FLAGS();
    if (HAL_Init() != HAL_OK) Board_Fatal("HAL init");
    Clock_Init();
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();

    GPIO_InitTypeDef led = {0};
    led.Pin = GPIO_PIN_5; /* NUCLEO-F411RE LD2, active high. */
    led.Mode = GPIO_MODE_OUTPUT_PP;
    led.Pull = GPIO_NOPULL;
    led.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOA, &led);
    HAL_GPIO_WritePin(GPIOA, GPIO_PIN_5, GPIO_PIN_RESET);

    GPIO_InitTypeDef pins = {0};
    pins.Pin = GPIO_PIN_2 | GPIO_PIN_3; /* USART2 -> ST-Link virtual COM. */
    pins.Mode = GPIO_MODE_AF_PP;
    pins.Pull = GPIO_PULLUP;
    pins.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    pins.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &pins);
    uart2.Instance = USART2;
    uart2.Init.BaudRate = 115200U;
    uart2.Init.WordLength = UART_WORDLENGTH_8B;
    uart2.Init.StopBits = UART_STOPBITS_1;
    uart2.Init.Parity = UART_PARITY_NONE;
    uart2.Init.Mode = UART_MODE_TX_RX;
    uart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    uart2.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&uart2) != HAL_OK) Board_Fatal("UART init");
    UartTxDma_Init();

    /* 配置传感器INT连接的PA10，即开发板D2。 */

    /* 先保持中断通道关闭，等采集任务准备好再开启。 */
    HAL_NVIC_DisableIRQ(EXTI15_10_IRQn);

    GPIO_InitTypeDef imu_int = {0};

    imu_int.Pin = GPIO_PIN_10;
    imu_int.Mode = GPIO_MODE_IT_RISING;
    imu_int.Pull = GPIO_NOPULL;

    HAL_GPIO_Init(GPIOA, &imu_int);

    /* 抢占优先级6，子优先级0。 */
    HAL_NVIC_SetPriority(EXTI15_10_IRQn, 6U, 0U);

}

uint32_t Board_GetResetFlags(void){
    return reset_flags;
}

void Board_WatchdogStart(void){
    iwdg.Instance = IWDG;
    iwdg.Init.Prescaler = IWDG_PRESCALER_64;
    iwdg.Init.Reload = 999U;
    if(HAL_IWDG_Init(&iwdg) != HAL_OK){
        Board_Fatal("IWDG init failed");
    }
}

void Board_WatchdogFeed(void){
    (void)HAL_IWDG_Refresh(&iwdg);
}
/* 二进制安全 DMA 发送：显式传入 length，避免 strlen 遇到 0x00 截断 */
void Board_WriteBytes(const uint8_t *data, size_t length)
{
    if (data == NULL || length == 0U) return;
    if (length > UINT16_MAX) Board_Fatal("UART message too long");

    tx_task = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0U);

    if (HAL_UART_Transmit_DMA(&uart2, data, (uint16_t)length) != HAL_OK) {
        Board_Fatal("UART DMA start failed");
    }

    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100U)) == 0U) {
        (void)HAL_UART_AbortTransmit(&uart2);
        Board_Fatal("UART DMA completion timeout");
    }

    if (HAL_UART_GetError(&uart2) != HAL_UART_ERROR_NONE) {
        Board_Fatal("UART TX DMA error");
    }
}

void Board_Write(const char *message)
{
    if (message == NULL) return;
    Board_WriteBytes((const uint8_t *)message, strlen(message));
}

/* 串行化增量排水：将 DMA Circular 新到字节推入无锁 SPSC RingBuffer，防 HT/TC 与 IDLE 重入 */
static void UartRxDma_DrainFromIsr(bool from_idle)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (from_idle) {
        ++rx_idle_irqs;
    } else {
        ++rx_ht_tc_irqs;
    }
    size_t remaining = (size_t)__HAL_DMA_GET_COUNTER(&uart2_rx_dma);
    (void)uart_rx_dma_process_isr(&rx_rb, rx_dma_buf, sizeof(rx_dma_buf),
                                  &rx_dma_last_pos, remaining);
    __set_PRIMASK(primask);
}

/* 启动 USART2 RX DMA Circular + HT/TC + IDLE 不定长接收 */
void Board_StartRx(void)
{
    spsc_rb_init(&rx_rb);
    rx_dma_last_pos = 0U;
    rx_idle_irqs = 0U;
    rx_ht_tc_irqs = 0U;
    rx_gap = false;

    /* 清除启动前遗留的 ORE/IDLE 标志 */
    volatile uint32_t sr_tmp = USART2->SR;
    volatile uint32_t dr_tmp = USART2->DR;
    (void)sr_tmp;
    (void)dr_tmp;

    HAL_NVIC_SetPriority(USART2_IRQn, 6U, 0U);
    HAL_NVIC_ClearPendingIRQ(USART2_IRQn);

    if (HAL_UART_Receive_DMA(&uart2, rx_dma_buf, (uint16_t)sizeof(rx_dma_buf)) != HAL_OK) {
        Board_Fatal("UART RX DMA start failed");
    }
    /* 关闭 HAL 默认开启的错误中断以免噪声误中止 Circular DMA；由 USART2_IRQHandler 统一处理 IDLE 与 TC */
    USART2->CR3 &= ~USART_CR3_EIE;
    __HAL_UART_ENABLE_IT(&uart2, UART_IT_IDLE);
    HAL_NVIC_EnableIRQ(USART2_IRQn);
}

void USART2_IRQHandler(void)
{
    uint32_t status = USART2->SR;
    const uint32_t errors = USART_SR_ORE | USART_SR_FE | USART_SR_NE | USART_SR_PE;

    if ((status & errors) != 0U) {
        volatile uint32_t dr_clear = USART2->DR;
        (void)dr_clear;
        rx_gap = true;
    }

    if ((status & USART_SR_IDLE) != 0U && (USART2->CR1 & USART_CR1_IDLEIE) != 0U) {
        volatile uint32_t dr_clear = USART2->DR;
        (void)dr_clear;
        UartRxDma_DrainFromIsr(true);
    }

    if ((USART2->SR & USART_SR_TC) != 0U && (USART2->CR1 & USART_CR1_TCIE) != 0U) {
        uint32_t rx_cr1 = USART2->CR1 & (USART_CR1_IDLEIE | USART_CR1_RXNEIE | USART_CR1_PEIE);
        uint32_t rx_cr3 = USART2->CR3 & USART_CR3_EIE;
        USART2->CR1 &= ~(USART_CR1_IDLEIE | USART_CR1_RXNEIE | USART_CR1_PEIE);
        USART2->CR3 &= ~USART_CR3_EIE;
        HAL_UART_IRQHandler(&uart2);
        USART2->CR1 |= rx_cr1;
        USART2->CR3 |= rx_cr3;
    }
}

int Board_ReadByte(uint8_t *out)
{
    if (rx_gap) {
        rx_gap = false;
        return -1;
    }
    if (spsc_rb_pop(&rx_rb, out, 1U) == 1U) {
        return 1;
    }
    return 0;
}

void Board_GetRxDmaStats(uint32_t *overflow_bytes, uint32_t *idle_irqs, uint32_t *ht_tc_irqs)
{
    if (overflow_bytes != NULL) *overflow_bytes = rx_rb.overflow_bytes;
    if (idle_irqs != NULL)      *idle_irqs = rx_idle_irqs;
    if (ht_tc_irqs != NULL)     *ht_tc_irqs = rx_ht_tc_irqs;
}

void xPortSysTickHandler(void);
void SysTick_Handler(void)
{
    /* HAL time works before and after RTOS startup. Never call the port early. */
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        xPortSysTickHandler();
    }
}
void DMA1_Stream5_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&uart2_rx_dma);
}

void DMA1_Stream6_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&uart2_tx_dma);
}

void HAL_UART_RxHalfCpltCallback(UART_HandleTypeDef *uart)
{
    if (uart->Instance == USART2) {
        UartRxDma_DrainFromIsr(false);
    }
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *uart)
{
    if (uart->Instance == USART2) {
        UartRxDma_DrainFromIsr(false);
    }
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *uart)
{
    if(uart->Instance == USART2){
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(tx_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}
void vApplicationMallocFailedHook(void)
{
    Board_Fatal("FreeRTOS heap allocation failed");
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    (void)name;
    Board_Fatal("task stack overflow detected");
}

