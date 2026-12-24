#ifndef I2C_BUS_RECOVER_H
#define I2C_BUS_RECOVER_H

#include <stdint.h>

/*
 * I2C1 总线死锁自愈模块（NUCLEO-F411RE: PB8=SCL, PB9=SDA）
 * 1) 临时将 PB8/PB9 切为通用开漏输出（GPIO_MODE_OUTPUT_OD）；
 * 2) 输出最多 9 个 SCL 脉冲释放被从机拉低的 SDA；
 * 3) 生成 STOP 条件复位从机内部状态机；
 * 4) 硬件强制复位 I2C1 外设清除内部锁死的 BUSY/BERR 状态。
 *
 * 参数 force_9_clocks: 1=强制发满 9 个脉冲（便于逻辑分析仪留证与彻底清从机）；0=SDA 变高即停。
 * 返回：1 表示 SDA 已释放为高电平，0 表示物理短路/仍被拉低。
 */
uint8_t i2c1_bus_recover_9scl(uint8_t force_9_clocks);

#endif
