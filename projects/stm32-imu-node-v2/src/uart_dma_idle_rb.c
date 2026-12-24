#include "uart_dma_idle_rb.h"

void spsc_rb_init(spsc_ringbuf_t *rb)
{
    rb->head = 0U;
    rb->tail = 0U;
    rb->overflow_bytes = 0U;
}

size_t spsc_rb_push_from_isr(spsc_ringbuf_t *rb, const uint8_t *src, size_t len)
{
    size_t pushed = 0U;
    uint32_t tail = rb->tail;
    uint32_t head = rb->head;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    for (size_t i = 0U; i < len; ++i) {
        uint32_t next_tail = (tail + 1U) & UART_RB_MASK;
        if (next_tail == head) {
            rb->overflow_bytes += (uint32_t)(len - i);
            break;
        }
        rb->buf[tail] = src[i];
        tail = next_tail;
        ++pushed;
    }

    if (pushed > 0U) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        rb->tail = tail;
    }
    return pushed;
}

size_t spsc_rb_pop(spsc_ringbuf_t *rb, uint8_t *dst, size_t max_len)
{
    size_t popped = 0U;
    uint32_t head = rb->head;
    uint32_t tail = rb->tail;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    while (popped < max_len && head != tail) {
        dst[popped++] = rb->buf[head];
        head = (head + 1U) & UART_RB_MASK;
    }

    if (popped > 0U) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        rb->head = head;
    }
    return popped;
}

size_t uart_rx_dma_process_isr(spsc_ringbuf_t *rb,
                               const uint8_t *dma_buf, size_t dma_buf_size,
                               size_t *last_pos, size_t dma_remaining_cnt)
{
    if (dma_buf_size == 0U || dma_remaining_cnt > dma_buf_size) {
        return 0U;
    }
    size_t cur_pos = dma_buf_size - dma_remaining_cnt;
    if (cur_pos == dma_buf_size) {
        cur_pos = 0U;
    }
    if (cur_pos == *last_pos) {
        return 0U;
    }

    size_t pushed = 0U;
    if (cur_pos > *last_pos) {
        /* 线性连续新数据：[last_pos, cur_pos) */
        pushed += spsc_rb_push_from_isr(rb, &dma_buf[*last_pos], cur_pos - *last_pos);
    } else {
        /* DMA Circular 发生回绕：先拷贝尾部 [last_pos, dma_buf_size)，再拷贝头部 [0, cur_pos) */
        pushed += spsc_rb_push_from_isr(rb, &dma_buf[*last_pos], dma_buf_size - *last_pos);
        if (cur_pos > 0U) {
            pushed += spsc_rb_push_from_isr(rb, &dma_buf[0], cur_pos);
        }
    }
    *last_pos = cur_pos;
    return pushed;
}
