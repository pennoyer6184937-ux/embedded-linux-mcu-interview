#ifndef UART_DMA_IDLE_RB_H
#define UART_DMA_IDLE_RB_H

#include <stddef.h>
#include <stdint.h>

/* 无锁单生产单消费环形缓冲区（SPSC RingBuffer，容量必须为 2 的幂） */
#define UART_RB_SIZE  512U
#define UART_RB_MASK  (UART_RB_SIZE - 1U)

typedef struct {
    uint8_t  buf[UART_RB_SIZE];
    volatile uint32_t head;           /* 仅 CommTask 消费者修改 */
    volatile uint32_t tail;           /* 仅 RX DMA HT/TC + UART IDLE 生产者修改 */
    volatile uint32_t overflow_bytes; /* 满队丢弃字节统计 */
} spsc_ringbuf_t;

void   spsc_rb_init(spsc_ringbuf_t *rb);
size_t spsc_rb_push_from_isr(spsc_ringbuf_t *rb, const uint8_t *src, size_t len);
size_t spsc_rb_pop(spsc_ringbuf_t *rb, uint8_t *dst, size_t max_len);

/*
 * 统一增量排水函数（在 UART IDLE 与 DMA RX HT/TC 中断回调中均调用，调用方须串行化防重入）：
 * 根据 dma_buf_size - dma_remaining_cnt 计算新到达区间并处理 Circular 回绕。
 * 返回本次新推入 RingBuffer 的字节数。
 */
size_t uart_rx_dma_process_isr(spsc_ringbuf_t *rb,
                               const uint8_t *dma_buf, size_t dma_buf_size,
                               size_t *last_pos, size_t dma_remaining_cnt);

#endif
