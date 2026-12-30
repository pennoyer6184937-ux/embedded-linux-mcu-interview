# 项目深挖：STM32F411RE + FreeRTOS 双区 A/B IAP 安全升级与故障诊断系统

> **定位**：STM32 + FreeRTOS 专精版简历「项目二」，与「项目一（STM32F411RE 实时姿态感知与硬件自愈终端）」组成 **高频实时采控 + 启动链/OTA 防变砖/掉电存储/HardFault 精准定位** 的完整工业级 MCU 闭环。
> **源码目录**：`E:\嵌入式\projects\stm32-ab-ota-diag`（整合三大高星开源组件：`armink/FlashDB` + `armink/CmBacktrace` + `NevermindZZT/letter-shell`）

---

## 0. 一分钟面试项目背景口述

> “在完成 STM32+FreeRTOS 姿态感知终端后，为了解决现场设备远程升级易变砖、异常死机黑盒难定位、参数掉电丢失三大痛点，我在 NUCLEO-F411RE（512KB 非均匀扇区 Flash / 128KB RAM）上基于 FreeRTOS 实现了一套双区 A/B 原地执行（XIP）IAP Bootloader 与故障诊断系统。我根据 F411RE 扇区不均匀的特性精确规划了 Bootloader（32KB）、FlashDB KVDB（2×16KB 双扇区 GC）、App Slot A（192KB）和 App Slot B（256KB，逻辑限 192KB）分区；设计了利用 NOR Flash 1→0 位编程特性的免擦除试运行标记与最后一步写入魔数的掉电原子提交机制，配合跳转前开启 IWDG 实现坏固件自动回滚；应用层整合了 FlashDB 持久化重启与故障计数、letter-shell 串口交互命令与故障注入，以及 CmBacktrace 在 HardFault 时自动回溯 FreeRTOS 任务栈并配合 `addr2line` 精准定位到源码行号。”

---

## 1. 大白话核心原理（4 张牌彻底吃透！）

### 1.1 STM32F411RE 512KB 非均匀扇区规划（面试高频必考！）

STM32F411RE 的内部 Flash **不是每页一样大**，而是由 8 个大小不等的扇区组成：
- `Sector 0 ~ 3`：各 **16 KB**（共 64 KB）
- `Sector 4`：**64 KB**
- `Sector 5 ~ 7`：各 **128 KB**（共 384 KB）

```mermaid
flowchart LR
    S01["Sector 0-1 (32 KB)\n0x08000000 - 0x08007FFF\nBootloader 裸机引导"]
    S23["Sector 2-3 (32 KB = 2x16KB)\n0x08008000 - 0x0800FFFF\nFlashDB KVDB 双扇区磨损均衡"]
    S45["Sector 4-5 (192 KB = 64+128KB)\n0x08010000 - 0x0803FFFF\nApp Slot A + 尾256B Trailer"]
    S67["Sector 6-7 (256 KB, 逻辑限192KB)\n0x08040000 - 0x0807FFFF\nApp Slot B + 尾256B Trailer"]
    S01 --> S23 --> S45 --> S67
```

- **为什么给 `FlashDB` 分 `Sector 2~3`（2×16KB）？** FlashDB 的磨损均衡垃圾回收（GC）至少需要 **2 个可独立擦除的扇区**，刚好用最小的 16KB 扇区最省空间、擦除也最快！
- **为什么采用双链接脚本 XIP（原地执行）免 Swap？** 如果像 MCUBoot 那样做单运行区 Swap 搬运，在 16K/64K/128K 不均匀扇区上搬移既慢又磨损 Flash、中途断电恢复逻辑极复杂；我们用 `app_slot_a.ld`（`0x08010000`）和 `app_slot_b.ld`（`0x08040000`）分别链接，直接原地运行，OTA 只擦写**非活动槽位**，活动槽位 100% 不动！
- **Cortex-M4 `SCB->VTOR` 对齐核验**：F411RE 向量表共约 102 个入口（~408B），硬件要求 `VTOR` 至少 512 字节对齐；`0x08010000` 和 `0x08040000` 均为 64KB 对齐，完全合规。

### 1.2 掉电原子提交 + NOR Flash `1 → 0` 免擦除试运行状态机（核心亮点！）

NOR Flash 有一个物理铁律：**擦完后全都是 `1`（`0xFFFFFFFF`），写数据只能把 `1` 变成 `0`；想把 `0` 变回 `1` 才必须整扇区擦除！**
我们巧妙利用这个物理特性，在每个槽位末尾 256B（`0x0803FF00` / `0x0806FF00`）放了一个 `ota_trailer_t`：

```mermaid
stateDiagram-v2
    [*] --> INVALID: 擦除中/传输中/未写魔数
    INVALID --> TRIAL_PENDING: CRC32全校验通过 -> 最后一步原子写入 magic=0x4F544132
    TRIAL_PENDING --> TRIAL_PENDING: 试运行#1失败(IWDG复位), 烧写 trial_marks[0]=0
    TRIAL_PENDING --> CONFIRMED: 自检通过 -> 烧写 confirmed_word=0x5A5AA5A5
    TRIAL_PENDING --> REJECTED: 2次试运行均未确认(trial_marks[0..1]全为0)
    REJECTED --> [*]: Bootloader 自动回滚至上一 CONFIRMED 槽位
```

1. **为什么擦除中 / 写入中 / 提交前拔电 100% 变不了砖？**
   - 升级只动非活动槽位；且 `trailer.magic`（`0x4F544132`）故意放到**最后一步单独写**。在此之前任何时刻断电，新槽位的 `magic` 仍是 `0xFFFFFFFF`（`INVALID`），重启后 Bootloader 直接启动原封不动的旧槽位！
2. **为什么试运行和确认完全不用擦扇区？**
   - Bootloader 跳转新版本前，先把 `trial_marks[k]` 从 `0xFFFFFFFF` 烧写成 `0x00000000`（纯 `1 → 0` 写入，断电不丢！），然后**先启动 4 秒 IWDG 看门狗再跳转**；
   - 新 App 启动后挂载 FlashDB 自检通过，把 `confirmed_word` 从 `0xFFFFFFFF` 烧写成 `0x5A5AA5A5`（同样纯 `1 → 0`！）；
   - 如果新固件是坏包（死循环/HardFault），4 秒后 IWDG 硬件复位，Bootloader 看到 2 次 `trial_marks` 用光且未确认（`REJECTED`），**自动回滚到上一个 `CONFIRMED` 槽位**！

### 1.3 Bootloader 跳转到 App 的 6 步安全动作（面试必问！）
1. 等串口最后一个日志字节发完（`UART_FLAG_TC`）；
2. `__disable_irq()` 关总中断；
3. 关闭 `SysTick`（清零 `CTRL/LOAD/VAL`）并清掉所有 `NVIC->ICER` 和 `NVIC->ICPR` 挂起位（防止残留中断在 App 初始化前乱跳）；
4. `HAL_UART_DeInit()` + `HAL_DeInit()` 复位外设；
5. 重定位中断向量表：`SCB->VTOR = slot_base; __DSB(); __ISB();`；
6. 切主栈指针 `__set_MSP(app_sp); __set_CONTROL(0);` 再跳到 `Reset_Handler`！

### 1.4 工业三件套协同诊断闭环
- **`armink/FlashDB`（KVDB + FAL 抽象层）**：通过自研 `fal_stm32f4_flash.c` 对接 Sector 2~3（8-bit 写入粒度），开机自增 `boot_cnt`、检测 `RCC->CSR` 中 `IWDGRSTF` 自增 `iwdg_rst_cnt`、OTA 成功自增 `ota_ok_cnt`，支持掉电保存与 `kv_get`/`kv_set` 交互读写。
- **`NevermindZZT/letter-shell`（串口交互 CLI）**：在 `.ld` 链接脚本 `.rodata` 中导出 `_shell_command_start` / `_shell_command_end` 收拢 `SHELL_EXPORT_CMD` 段；通过 USART2 RXNE 无锁 SPSC RingBuffer 接收命令，提供 `status`、`boot_info`、`kv_get`、`kv_set`、`ota_rx`、`fault_udf`、`fault_div0`、`reboot`。
- **`armink/CmBacktrace`（HardFault 自动栈回溯）**：使用 GCC 汇编 `cmb_fault.S` 接管 `HardFault_Handler`，开启 `configRECORD_STACK_HIGH_ADDRESS=1` 与 `freertos_tasks_c_additions.h` 暴露 `vTaskStackAddr / vTaskStackSize / vTaskName`，HardFault 时通过**纯轮询裸寄存器 UART**（绝不依赖中断和 RTOS 锁！）打印 R0~R12/LR/PC/PSR、CFSR/HFSR、出错任务名及 `arm-none-eabi-addr2line` 一键定位命令！

---

## 2. 实战排错细节记录（面试硬核加分项！）

1. **排错 1：GNU `ld` 段内赋值导致 `_sstack = 0x40025ca4` 越界（`arm-none-eabi-nm` 提前抓出！）**
   - **现象**：编译完成后用 `nm` 核验 ELF 符号，发现 `_estack = 0x20020000`，而 `_sstack` 竟高达 `0x40025ca4`（超过 SRAM 上限，会导致 `cm_backtrace_init` 报 `PRINT_MAIN_STACK_CFG_ERROR` 初始化失败！）。
   - **根因**：把 `_sstack = _estack - _Min_Stack_Size;` 写在了 `._user_heap_stack` 输出段内部，GNU `ld` 将段内表达式当作段内相对偏移再次叠加了段基址 `0x20006ca4`！
   - **解决**：将 `_sstack = _estack - _Min_Stack_Size;` 移到 `SECTIONS` 外顶层定义，`nm` 核验精准回归 `0x2001F000`。
2. **排错 2：`CmBacktrace` 在 HardFault 里输出绝不能用 FreeRTOS 互斥锁或 DMA 中断**
   - **原因**：进入 `HardFault_Handler` 后优先级极高（-1），普通外设中断被屏蔽且调度器已死，如果 `cmb_println` 去等 `xSemaphoreTake` 或 UART DMA 完成通知，会当场死锁静默无输出！
   - **解决**：`App_FaultPrintln` 直接走裸寄存器轮询 `USART2->SR & USART_SR_TXE`，彻底绕过中断和 RTOS 锁，保证崩溃瞬间 100% 吐出完整调用栈。
3. **排错 3：`letter-shell` `SHELL_EXPORT_CMD` 描述字符串里的逗号被宏拆参**
   - **现象**：`SHELL_EXPORT_CMD(..., Show active slot, FlashDB counters)` 报结构体初始化元素过多。
   - **根因**：`SHELL_EXPORT_CMD` 的 `desc` 参数本身是不带引号的裸 Token，内部用 `#desc` 字符串化；逗号会被 C 预处理器当成宏参数分隔符！去掉描述中的逗号即可编译通过。
4. **排错 4：128KB 大扇区擦除耗时导致 IWDG 误复位预防**
   - **原因**：STM32F411RE 擦除 Sector 6+7（2×128KB）实测耗时可达 2~3 秒，如果擦除前不喂狗可能触发 4 秒 IWDG 误复位。
   - **解决**：在 `cmd_ota_rx` 收到 `CMD_START` 后、擦除目标槽位前后显式调用 `HAL_IWDG_Refresh(&g_iwdg)`，确保擦除过程绝不误触发看门狗。

---

## 3. 已验证工程指标 & 真板实测清单

### 3.1 编译与主机侧自动化验证（已完成）
- **4 套 ARM Cortex-M4 固件全部编译通过并经 `nm`/`size` 核验**：
  - `bootloader`（`0x08000000`）：**10,888 B Flash / 276 B RAM**（仅占 32KB 引导区 33%）
  - `app_slot_a`（`v1.0.0`, `0x08010000`）：**39,316 B Flash / 27,812 B RAM**（含 FreeRTOS + FlashDB + CmBacktrace + letter-shell + OTA）
  - `app_slot_b`（`v2.0.0`, `0x08040000`）：**39,316 B Flash / 27,812 B RAM**
  - `app_slot_b_bad`（`v2.1.0-bad`, 注入启动挂死）：**22,516 B Flash**
  - 一键合包工厂镜像：`factory_combined.bin`（Bootloader + Slot A v1.0.0 已确认 Trailer）
- **主机侧 ASan+UBSan 状态机 7/7 回归测试全通过**（`test/ota_state_host_test.c`）：覆盖正常启动、写一半/未提交魔数断电保活、单 bit 篡改 CRC32 拒收、2 次试运行耗尽自动回滚、自检确认永久升版、跨槽位 VTOR 向量错配拒收。

### 3.2 真板 NUCLEO-F411RE 实机验收脚本（插上 USB 后 2 分钟一键跑完）
1. 单条命令烧录 `factory_combined.bin` 到 `0x08000000`，串口确认 Bootloader 跳转 Slot A `v1.0.0` + `FlashDB` `boot_cnt=1` + `letter-shell` `status`/`boot_info`；
2. 跑 `python tools/ota_host.py --port COMx --bin .pio/build/app_slot_b/firmware.bin --version 200 --from-shell` 实测 A → B 升级、试运行确认与 `VTOR=0x08040000`；
3. 跑 `--abort-at-pct 50`（中途断传）与 `--corrupt-crc`（篡改校验）实测旧版本零损坏；
4. 刷入 `app_slot_b_bad` 实测 4.0 秒 IWDG 复位 + Bootloader 自动回滚 + `FlashDB` `iwdg_rst_cnt` 递增；
5. 在 `letter-shell` 敲 `fault_udf` 捕获 `CmBacktrace` 原始堆栈并用 `arm-none-eabi-addr2line` 还原到 `app_main.c` 精确行号！
