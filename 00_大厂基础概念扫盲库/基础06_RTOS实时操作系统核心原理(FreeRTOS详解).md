---
tags: [大厂基础, RTOS, FreeRTOS, 任务调度, PendSV, 优先级反转, 临界区, heap_4, 看门狗]
category: 大厂基础概念扫盲库
---

> [!tip] 导航
> 上一篇：[[基础05_嵌入式底层与Linux排障命令]] · 返回 [[00_八股文总控台(MOC)]] · 进阶题库：[[模块四_STM32硬件外设与FreeRTOS背诵]]

# 基础 06 · RTOS 实时操作系统核心原理（FreeRTOS 深度详解）

## 零、先认名词（1 分钟大白话扫盲！）

| 名词                          | 一句话大白话解释                                                                                 | 怎么和其他概念连起来？                                            |
| --------------------------- | ---------------------------------------------------------------------------------------- | ------------------------------------------------------ |
| **RTOS（实时操作系统）**            | 跑在单片机（MCU）上的轻量级操作系统（如 FreeRTOS、RT-Thread），核心本事是**把一个 CPU 切分给多个并发任务，并保证高优先级任务在确定时间内立刻响应** | 解决裸机 `while(1)` 多模块互相卡死的痛点                             |
| **任务 (Task)**               | RTOS 里的独立执行流（类似 Linux 的线程，就是一个永不返回的 `for(;;)` 函数），有自己的**优先级**和**独立任务栈**                  | 你 STM32 里跑了 `AppTask(3)`、`CommTask(2)`、`HealthTask(1)` |
| **TCB（任务控制块）**              | 内核给每个任务建的“个人档案袋”，里面记着它的**栈顶指针、优先级、当前状态、内置通知值**                                           | 切任务本质就是换一张 TCB 档案袋和栈指针                                 |
| **滴答时钟 (`SysTick` / Tick)** | 芯片自带的定时节拍器（通常每 **1 ms** 响一次中断），是 RTOS 的“心跳钟表”                                            | 延时 `vTaskDelay`、超时唤醒、时间片轮转全靠它计数                        |
| **抢占 (Preemption) & 时间片**   | **抢占**：高优先级任务一就绪，立刻一脚踢开正在跑的低优先级任务霸占 CPU；**时间片**：同优先级任务每人轮流跑 1 个 Tick                     | FreeRTOS 默认开启抢占式优先级调度                                  |
| **`MSP` vs `PSP` 双栈**       | Cortex-M4 有两个栈指针：**`MSP`（主栈）**专门给内核和硬件中断用；**`PSP`（进程栈）**每个业务任务独享一份，互不干扰                  | 切任务时由 `PendSV` 切换 `PSP`，中断来时硬件自动切回 `MSP`               |
| **临界区 (Critical Section)**  | 一小段**绝不能被打断**的共享数据操作代码，靠临时关中断或挂起调度器来保护                                                   | 比如多任务同时修改心跳位图 `g_hb_mask` 必须包在临界区里                     |

---

> [!info] 为什么大疆、拓竹、小米、宇树、华为、车企都深挖 RTOS？
> RTOS 是 MCU 固件工程的骨架。面试官不只问“你会调哪些 API”，更爱追问 **实时性本质、任务状态与 TCB、`PendSV` 切换汇编细节、优先级反转、临界区区别、`heap_1~5`、`FromISR` 与 `BASEPRI` 铁律**！

---

## 一、什么是 RTOS？裸机前后台 vs RTOS vs Linux

- **实时性的本质（宇树 / 大疆必考！）**：不是“平均运行速度有多快”，而是 **确定性（Deterministic）**——关键任务必须在**严格确定的最坏截止时间（WCET）**内响应并完成！
  - **硬实时（Hard Real-Time）**：错过截止时间即系统失效（如无人机飞控姿态环、电机 FOC、安全停机）；
  - **软实时（Soft Real-Time）**：偶尔延迟几毫秒可接受，注重吞吐与功能丰富（如音视频录播、网络服务）。

| 维度 | 裸机（超级循环 + 中断） | **RTOS（FreeRTOS / RT-Thread）** | 嵌入式 Linux（RK3568） |
|---|---|---|---|
| **架构** | `while(1)` 轮询 + ISR 置标志 | 多任务并发、抢占式优先级调度 | 多进程/多线程、MMU 虚拟内存 |
| **实时确定性** | 简单任务好，任务一多相互阻塞崩盘 | **硬实时（微秒级确定性切换）** | 软实时（毫秒级抖动），高吞吐 |
| **内存与体积** | 极小，无任务栈开销 | KB 级（你 STM32 仅占 ~18KB RAM） | MB~GB 级 DDR + eMMC |
| **核心价值** | 极简小外设 | **模块解耦 + 实时抢占 + 异常隔离** | 完整生态（V4L2/SQLite/Epoll/Qt） |

---

## 二、任务（Task）全生命周期、TCB 与空闲任务

### 1. 任务 4 大状态转换图（必画！）
```mermaid
stateDiagram-v2
    [*] --> 就绪Ready: xTaskCreate() 创建
    就绪Ready --> 运行Running: 调度器选中最高优先级
    运行Running --> 就绪Ready: 被更高优先级抢占 / 同级时间片用完
    运行Running --> 阻塞Blocked: 等延时(vTaskDelay) / 等队列 / 等信号量 / 等通知
    阻塞Blocked --> 就绪Ready: 超时到期 / 收到数据或通知
    运行Running --> 挂起Suspended: vTaskSuspend()
    就绪Ready --> 挂起Suspended: vTaskSuspend()
    阻塞Blocked --> 挂起Suspended: vTaskSuspend()
    挂起Suspended --> 就绪Ready: 只能靠 vTaskResume() 恢复!
```
> [!warning] 阻塞（Blocked）vs 挂起（Suspended）核心区别！
> - **阻塞**：带**超时时间或等待事件**（时间到了或事件来了自动回就绪）；
> - **挂起**：无条件暂停、**没有超时**，只能由其他任务/中断显式调用 `vTaskResume()` 才能醒！

### 2. TCB（任务控制块）到底存了什么？
每个任务在内核里都有一张“档案袋”（`TCB_t` 结构体）：
- **`pxTopOfStack`（必须排第 1 个字段！）**：当前任务的 `PSP` 栈顶指针（汇编切上下文直接按偏移 0 读写！）；
- **状态链表节点 `xStateListItem` & 事件链表节点 `xEventListItem`**：用来把任务挂到“就绪表 / 阻塞延时表 / 队列等待表”里；
- **当前优先级 `uxPriority` & 基础优先级 `uxBasePriority`**（用于优先级继承后还原！）；
- **任务栈底 `pxStack`**（用于栈溢出哨兵检测与高水位统计）、**任务名**、**内置 32 位任务通知值**。

### 3. Idle 空闲任务（优先级 0，最低）干哪 3 件大事？
1. **兜底运转**：当所有业务任务都阻塞时，CPU 必须有代码可跑，就跑 Idle 任务；
2. **清理被删任务的内存**：调 `vTaskDelete()` 删除任务时，该任务栈和 TCB 的释放由 Idle 任务异步回收（如果高优先级任务死循环饿死 Idle，删任务会泄漏内存！）；
3. **低功耗省电**：在 `vApplicationIdleHook()` 里执行 ARM `WFI`（Wait For Interrupt）休眠指令，或开启 **Tickless Idle**（无任务要跑时直接停掉 1ms `SysTick` 中断睡长觉，大幅降功耗！）。

---

## 三、调度策略 & Cortex-M4 底层切换全流程（大疆 / 拓竹最爱深挖！）

### 1. FreeRTOS 怎么在 `O(1)` 时间内找到最高优先级就绪任务？
- 内核维护一个按优先级分层的就绪链表数组 `pxReadyTasksLists[0..MAX-1]`；
- 开启 **`configUSE_PORT_OPTIMISED_TASK_SELECTION = 1`**（你工程已开！）时，用一个 32 位位图 `uxTopReadyPriority` 记录哪些优先级有就绪任务，直接调用 Cortex-M4 单周期硬件指令 **`CLZ`（Count Leading Zeros，数前导零）** 瞬间算出最高就绪优先级，**时间复杂度严格 `O(1)`！**
- **同优先级多任务**：每 1ms `SysTick` 触发一次同级时间片轮转（Round-Robin）。

### 2. 三大核心系统异常分工：`SVC` / `SysTick` / `PendSV`
```mermaid
sequenceDiagram
    participant T1 as 任务 A (运行中 · PSP)
    participant IRQ as 外设中断 ISR (高优先级 · MSP)
    participant SYS as SysTick (1ms 滴答)
    participant PSV as PendSV (最低优先级 15)
    participant T2 as 任务 B (新最高优先级 · PSP)

    T1->>IRQ: 硬件事件打断任务 A (硬件自动压 R0~R3,R12,LR,PC,xPSR)
    IRQ->>PSV: 发任务通知唤醒任务 B，挂起 PendSV (不立刻切!)
    Note over IRQ: 所有外设 ISR 彻底跑完并退出...
    IRQ->>PSV: CPU 响应最低优先级的 PendSV
    PSV->>PSV: 汇编手动压任务 A 的 R4~R11 到 PSP，保存 PSP 到 TCB_A
    PSV->>PSV: 调 vTaskSwitchContext() 选中任务 B，取 TCB_B 的 PSP
    PSV->>T2: 弹出任务 B 的 R4~R11，返回时硬件自动恢复 R0~R3/PC → 运行任务 B!
```
- **`SVC`**：仅在启动调度器时触发一次，用来拉起**第 1 个任务**（从 `MSP` 切到用户任务 `PSP`）。
- **`SysTick`**：每 1ms 滴答维护系统节拍、唤醒延时到期的阻塞任务、推动同级时间片轮转；需要切任务时只给 `PendSV` 挂标志。
- **`PendSV`（设为最低中断优先级 15）**：**真正干上下文切换的活！**
- **⚠️ 拓竹经典追问：为什么不能只用 `SysTick` 切任务，非要多搞一个 `PendSV`？**
  ① 若 `SysTick` 优先级高就会打断正在跑的硬件外设 ISR 破坏硬实时；若 `SysTick` 优先级低又会拖慢系统滴答精度；② 任务主动 `vTaskDelay` 阻塞时需要立刻切任务，不能干等下一个 1ms `SysTick`。所以 `PendSV` 设成最低优先级，既保证**绝不打断任何硬件 ISR**，又能随时被任务或 ISR 挂起延迟切上下文！

---

## 四、时间管理：`vTaskDelay` vs `vTaskDelayUntil` & 软件定时器

- **`vTaskDelay(ticks)`（相对延时）**：从调用这一刻起睡 `N` 个 tick。缺点：任务本身执行耗时 + 被高优先级抢占耗时都会叠加进去，导致周期越漂越慢！
- **`vTaskDelayUntil(&last_wake, period_ticks)`（绝对周期延时）**：基于上次唤醒时刻 `last_wake + period` 算下次唤醒点，**自动扣除任务自身执行时间，实现精准固定周期**（注意：如果某次严重超时落后多个周期，下次调用可能连续不阻塞追赶，需知晓此特性）。
- **软件定时器（`Software Timer`）**：由内核创建的 **`Tmr Svc` 守护任务**统一管理，通过定时器命令队列发 `Start/Stop`。**铁律：定时器回调函数运行在 `Tmr Svc` 任务里，绝不能在回调里阻塞（如 `vTaskDelay`）**，否则卡死全系统所有软件定时器！

---

## 五、任务间通信与同步 6 大机制对比（面试必背全表！）

| 机制 | 底层原理 & 拷贝方式 | 有所有权？ | 优先级继承？ | ISR 可用？ | 典型适用场景 |
|---|---|---|---|---|---|
| **队列 (`Queue`)** | 环形缓冲 + **值拷贝**（大数据传指针！） | 无 | 否 | `FromISR` 可 | 任务间传数据帧（如你 `sample_queue` 32 槽） |
| **任务通知 (`Task Notify`)** | 直接改目标 **TCB 内置 32 位值**，**最快最省 RAM** | 绑定单任务 | 否 | `FromISR` 可 | **1 对 1 极速同步**（如你 `DRDY` 200Hz 唤醒 `AppTask`，注意计数不存历史样本！） |
| **二值信号量** | 长度为 1 的空队列（0/1 令牌） | 无 | 否 | `FromISR` 可 | 中断/任务间单次事件通知 |
| **计数信号量** | 长度 N 的空队列（0~N 令牌） | 无 | 否 | `FromISR` 可 | 事件累计计数 / 多实例资源池管理 |
| **互斥量 (`Mutex`)** | 特殊信号量 + **记录持有者 TCB** | **有（谁锁谁解）** | **支持！** | **绝对禁用！** | **保护共享外设/内存资源**（如多任务共用 I²C/SPI 总线） |
| **事件组 (`Event Group`)** | 24 位无符号位图（支持逻辑与/或） | 无 | 否 | `FromISR` 可 | 多条件同步（如等 Wi-Fi、IMU、相机全就绪再启动） |

### 优先级反转 & 优先级继承（大疆 / 拓竹 / 小米必画！）
```mermaid
sequenceDiagram
    participant L as 低优先级任务 L
    participant M as 中优先级任务 M
    participant H as 高优先级任务 H

    Note over L,H: ❌ 无优先级继承（发生优先级反转！）
    L->>L: 拿到锁 Mutex
    H->>H: 抢占 L，尝试拿同一把锁 → 阻塞等 L！
    M->>M: 抢占 L 狂跑 100ms → 导致高优先级的 H 被无关的 M 间接卡死！

    Note over L,H: ✅ FreeRTOS Mutex 优先级继承破局！
    L->>L: 拿到 Mutex
    H->>L: 申请 Mutex 被阻 → 内核临时把 L 优先级提到和 H 一样高！
    Note over M: M 抢不动临时提权后的 L！
    L->>H: L 火速干完释放 Mutex → L 恢复原低优先级，H 立刻抢占运行！
```
- **递归互斥锁（`Recursive Mutex`）**：允许**同一个任务**多次加同一把锁（防函数嵌套自死锁），加几次必须解几次。

---

## 六、中断管理、`BASEPRI` 铁律与 3 种临界区保护

### 1. Cortex-M4 `BASEPRI` 与 FreeRTOS 中断优先级铁律
- ARM Cortex-M 中，**NVIC 优先级数值越小，优先级越高（0 最高，15 最低）**！
- FreeRTOS 关中断保护内核链表时，并不是用 `PRIMASK` 全局把所有中断全关死，而是往 **`BASEPRI`** 寄存器写 **`configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY`**（你工程配 `5`）：
  - **数值 `< 5`（如 `0~4`）的高实时中断**：FreeRTOS 永远关不掉它（零中断延迟，适合电机紧急过流保护），但**严禁在里面调用任何 FreeRTOS API**，否则会撕裂内核链表直接 HardFault！
  - **数值 `>= 5`（如你配 `6` 的 `EXTI15_10 / USART2 / DMA`）**：受 `BASEPRI` 管控，**可以安全调用 `FromISR` API**！

### 2. 三种临界区保护对比（面试高频区分！）

| 保护方式 | 底层操作 | 屏蔽中断吗？ | 能切任务吗？ | 适用场景 |
|---|---|---|---|---|
| **`taskENTER_CRITICAL()`** | 抬高 `BASEPRI`（支持嵌套计数） | 屏蔽 `>=MAX_SYSCALL` 中断 | 禁止 | **保护任务与 ISR 共享的极短代码**（如你改心跳位图 `g_hb_mask`） |
| **`vTaskSuspendAll()`** | 调度器挂起计数 `+1` | **不关中断！** | 禁止 | **仅任务间共享数据**且不想影响硬件中断实时响应（挂起期间禁调阻塞 API！） |
| **互斥锁 (`Mutex`)** | 阻塞等待 + 优先级继承 | **不关中断！** | 允许其他任务跑 | **临界区耗时较长**（如读写 I²C/Flash/大缓冲区），绝不卡死整个系统 |

---

## 七、FreeRTOS 内存管理（`heap_1` ~ `heap_5`）、栈溢出与看门狗

### 1. 五种内存管理方案速查表
| 方案 | 能不能 `free`？ | 核心特点与适用场景 |
|---|---|---|
| `heap_1` | **不能** | 最简单确定，只分配不释放，适合启动期建好永不删除任务的安全关键系统 |
| `heap_2` | 能 | 最佳匹配但**不合并相邻空闲块**，易产生内存碎片（基本已被 `heap_4` 取代） |
| `heap_3` | 能 | 直接用 `vTaskSuspendAll` 包一层标准库 `malloc/free`，受编译器堆限制 |
| **`heap_4`** | **能（最常用！）** | **释放时自动合并相邻空闲块防碎片**（你的 STM32 工程用的就是它！） |
| `heap_5` | 能 | 在 `heap_4` 基础上支持**把多块地址不连续的 RAM（如 SRAM + CCMRAM）拼成统一堆池** |

### 2. 任务栈诊断、防炸兜底与 HardFault 3 步定位
- **监控 2 把尺子**：`xPortGetMinimumEverFreeHeapSize()`（历史最低堆余量，你实测 `9,152 B`）+ `uxTaskGetStackHighWaterMark()`（历史最小剩余栈 word 数，1 word = 4B，你三任务均 `>200 words`）。
- **栈溢出 2 种检测**：`configCHECK_FOR_STACK_OVERFLOW = 1` 只查切任务瞬间 `PSP` 是否越界（易漏）；**`= 2` 在栈底刷魔数哨兵 `0xA5`** 查脚印，踩穿即进 `vApplicationStackOverflowHook` 亮灯停机！
- **HardFault 定位 3 步**：看 `EXC_RETURN` bit2 判 `MSP/PSP` → 取硬件压栈的 **`PC`（出事指令）** 和 **`LR`（返回地址）** 查 `.map / arm-none-eabi-addr2line` → 读 **`CFSR / HFSR / BFAR`** 查故障类型（总线/用法/除零/非对齐）。
- **多任务原子心跳位图 IWDG**：高/中优先级业务任务仅在真实进展时在临界区置位，最低优先级 `HealthTask` 原子检查全齐才清位喂狗——既防单任务死锁，又防高任务死循环饿死 CPU！
