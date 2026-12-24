#ifndef IMU_TERMINAL_BOARD_H
#include <stddef.h>
#include <stdint.h>
#define IMU_TERMINAL_BOARD_H
/* Hardware initialization and UART DMA helpers. */
void Board_Init(void);
void Board_Write(const char *message);
void Board_WriteBytes(const uint8_t *data, size_t length);
void Board_Fatal(const char *reason);
extern const char * volatile board_error_reason;
void Board_StartRx(void);
int Board_ReadByte(uint8_t *out);
void Board_GetRxDmaStats(uint32_t *overflow_bytes, uint32_t *idle_irqs, uint32_t *ht_tc_irqs);
uint32_t Board_GetResetFlags(void);
void Board_WatchdogStart(void);
void Board_WatchdogFeed(void);
#endif
