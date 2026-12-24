---
tags: [简历深挖, 理解版, 图解, 真实排障故事, RK3568, STM32]
category: 简历深度拆解
---

> [!tip] 这份 B 版是干嘛的？
> **背不下的时候就看这份！** 这里把你简历上的每一个技术词都画成了 **Mermaid 流程图/状态机/时序图**，配上**大白话比喻**和**咱们这几天在真机上亲历的真实排障故事**。看透 B 版，再去念 [[简历深挖_A版_面试30秒直接背诵版]] 就像讲自己家的事一样顺！
> 返回 [[00_八股文总控台(MOC)]]

# 简历深挖 · B 版（原理图解 + 大白话吃透 + 真实排障故事）

---

## 一、两块板子到底是怎么配合干活的？（全景数据流图）

```mermaid
sequenceDiagram
    participant MPU as MPU6050 (200Hz)
    participant STM as STM32F411 (C11+FreeRTOS)
    participant SER as RK3568 串口线程 (Raw+poll)
    participant Q as 有界环形队列 (2048槽)
    participant DB as SQLite单写线程 (WAL)
    participant CAM as V4L2 OV8858 (5fps×18槽)

    MPU->>STM: PA10 DRDY 上升沿中断 (每 5ms)
    STM->>STM: 读 14B → 互补滤波 → 迟滞状态机 → 拼 30B CRC16 帧
    STM->>SER: USART2 TX DMA → USB /dev/ttyACM0 (60kbps)
    SER->>SER: FrameParser 抗粘包 + SeqTracker16 回绕校验
    SER->>Q: try_push() 非阻塞入队 (满队记 drop 防背压)
    Q->>DB: 攒满 100 条或 500ms 批量事务 COMMIT
    Note over SER,CAM: 当 alert_flags bit1 出现 0→1 倾倒上升沿！
    SER->>CAM: 冻结前 2s 历史帧 + 再收后 1s
    CAM->>DB: 等 SQLite 有序 Flush 确认后打包 JPEG+CSV
    CAM->>CAM: PENDING → tmp fsync → rename + dir fsync → READY
```

---

## 二、逐个拆透你简历上最容易被追问的 6 大核心机制

### 机制 1：30 字节二进制协议帧长啥样？为什么不发文本、不裸发结构体？

```mermaid
flowchart LR
    H["AA 55<br/>2B 帧头"] --- VT["0x11<br/>1B 版本+类型"] --- L["18<br/>1B 载荷长"] --- S["seq<br/>2B 小端序号"] --- T["tick_ms<br/>4B 小端时间戳"] --- P["6轴原始+Pitch/Roll定点+alert<br/>18B 载荷"] --- C["CRC16<br/>2B 小端校验"]
```

- **大白话理解**：
  - 为什么不发文本 `P=-12.34,R=5.67\n`？文本一帧五六十字节，200Hz 直接把 115200 串口塞满；二进制固定 **30B**，`200 × 30 × 10 bit = 60,000 bps`，只占一半带宽！
  - 为什么不直接 `write(fd, &struct_imu, sizeof(struct_imu))`？因为 STM32（32 位 ARM）和 RK3568（64 位 ARM）结构体对齐填充可能不一样，必须自己逐字节按小端打包解包。
  - **为什么坏帧/假帧头绝不清整个缓冲，只往后滑 1 字节？** 万一载荷里碰巧出现 `AA 55`，或者前面多了一个垃圾字节，清空缓冲会把紧跟在后面的合法帧全扔掉；**滑 1 字节**就能精准对齐到下一帧真正的 `AA 55`！

---

### 机制 2：迟滞倾倒状态机（为什么不能只写 `if (angle > 45)`？）

```mermaid
stateDiagram-v2
    [*] --> UNINIT: 开机 1s 零偏校准结束
    UNINIT --> BOOT_ABNORMAL: 首帧已 >=45° (标 bit2, 不误发事件!)
    UNINIT --> NORMAL: 首帧水平
    NORMAL --> CONFIRMED: 任一轴 >=45° 持续 >=200ms (置 bit1, 触发上升沿!)
    CONFIRMED --> NORMAL: 双轴同时 <=35° 持续 >=500ms (恢复 0x00)
    BOOT_ABNORMAL --> NORMAL: 双轴同时 <=35° 持续 >=500ms
```

- **大白话理解**：就像空调温控（26°C 开压缩机，降到 24°C 才停），中间留了 **`35° ~ 45°` 这 10° 迟滞缓冲区** + 时间防抖：
  - 轻轻碰歪 100ms → 不满 200ms，**过滤掉**；
  - 真的倒了（`>=45°` 满 200ms）→ 触发 **1 次**上升沿事件；倒着期间就算角度在 `36°~46°` 抖来抖去，因为没降到 `35°` 以下，**绝不会反复触发几十次重复事件！**
  - 开机前板子本来就倒着 → 标 `BOOT_TILT (bit2)`，必须先扶正 500ms 才允许触发新事件。

---

### 机制 3：RX DMA Circular + `HT / TC / IDLE` 怎么不丢包也不重复？

```mermaid
flowchart LR
    UART["USART2 收到字节"] -->|"DMA1_Stream5 循环写入"| BUF["64B 环形 DMA 缓冲<br/>[ 0 .. 31 | 32 .. 63 ]"]
    BUF -->|"写到 32B 触发 HT"| DRAIN["关中断串行化排水<br/>cur_pos = 64 - NDTR"]
    BUF -->|"写到 64B 触发 TC 回绕"| DRAIN
    BUF -->|"总线空闲 1 字节触发 IDLE"| DRAIN
    DRAIN -->|"cur_pos == last_pos 跳过防重!"| RB["512B 无锁 SPSC RingBuffer"]
    RB -->|"CommTask 消费"| PARSE["指令解析器"]
```

- **大白话理解（快递小哥 + 仓库门卫）**：
  - 只靠 `IDLE`（对方停发时提醒）有个坑：如果上位机一口气连续发 84 字节中间不停顿，根本没有 `IDLE`，64B 的缓冲区直接被覆盖炸掉！
  - 所以加上 **`HT`（满一半 32B 喊一次）+ `TC`（满 64B 回头喊一次）+ `IDLE`（发完短包喊一次）** 三保险，全都走同一个排水函数，用 `last_pos` 记住上次搬到哪儿，**关中断串行化更新游标**，绝不漏搬也绝不搬重！

---

### 机制 4：多任务原子心跳位图 IWDG（为什么普通看门狗会形同虚设？）

- **普通看门狗的坑**：开一个专门的 `FeedTask` 每 500ms 调 `HAL_IWDG_Refresh()`。结果 `AppTask` 早就因为 I²C 死锁挂死了，`FeedTask` 自己活得好好的照常喂狗，板子彻底变砖还不重启！
- **咱们的位图方案**：
  - `AppTask` 每真正读到有效样本才给 `g_hb_mask` 置 `bit0`；`CommTask` 每轮正常分发给 `g_hb_mask` 置 `bit1`；
  - **最低优先级（1）的 `HealthTask`** 每 100ms 关中断原子检查：`g_hb_mask == 0x03` 吗？全齐才清零并喂狗！
  - **双重保护**：① 任意单任务卡死 → 缺 1 个 bit → 拒喂 → 2 秒硬件复位；② 高优先级任务死循环占满 100% CPU → 最低优先级的 `HealthTask` 根本抢不到 CPU → 同样断喂 → 2 秒硬件复位！

---

### 机制 5：SQLite WAL 批量事务 + 数量守恒怎么理解？

- **为什么单条写慢、100 条批写快？** 每次 `COMMIT` 都要做磁盘刷盘（`fsync`）。200Hz 逐条写等于每秒刷盘 200 次，eMMC 根本扛不住；攒 100 条放进一个 `BEGIN IMMEDIATE ... COMMIT` 事务里，**每秒只需刷盘 2 次**，把刷盘成本均摊了 100 倍！（注意面试口径：**提升总吞吐、降低均摊刷盘开销**，不是降低单样本可见延迟！）
- **WAL 模式的好处**：写数据顺序追加到 `-wal` 日志文件，**读写互不阻塞**（写线程狂入库时，回放/导出线程照样可以查历史曲线）。
- **数量守恒铁律**：`accepted == queue_drop + db_committed + db_failed`。任何批次中途失败整批 `ROLLBACK`，绝不让半批脏数据混进数据库！

---

### 机制 6：V4L2 Multi-Planar `MMAP` + 两阶段原子发布

- **为什么叫 Multi-Planar（MPLANE）？** RK3568 的 ISP 驱动（`rkisp_v5`）走的是 V4L2 多平面接口（`V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE`），即使实测 OV8858 NV12 `num_planes=1`，调用 `VIDIOC_S_FMT / QBUF / DQBUF` 也必须用 `mplane` 结构体，否则驱动直接报错 `EINVAL`！
- **为什么两阶段发布不会出半成品？**
  - 想象你直接往 `events/evt_001/` 里一张张写 JPEG，写到第 3 张突然停电 → 下次开机别人看到 `evt_001/` 以为完整，打开全是残图！
  - 两阶段做法：先在隐藏临时目录 `.tmp_evt_001/` 里把图、CSV、JSON 全写完并 `fsync` → 数据库里先标 `PENDING` → 全部落盘后 **`rename(".tmp_evt_001", "evt_001")`**（同文件系统下 POSIX `rename` 是原子操作，要么瞬间全看见、要么压根看不见！）→ **`fsync` 父目录** → 数据库改 `READY`！

---

## 三、面试杀手锏：咱们亲历的 6 个真机排障故事（绝无水分，直接当项目亮点讲！）

> [!success] 面试官问「你做项目遇到最难忘的问题 / 怎么调试的？」—— 从下面任选 1–2 个讲，细节逼真到面试官立刻信你真干过！

1. **故事 1（STM32 硬件时序排障）：400kHz I²C 长飞线 8 分钟总线锁死 → 降频 + 9-SCL 自愈 + 逻辑分析仪抓波**
   - *现象*：早期在 20cm 长杜邦飞线上跑 400kHz I²C，跑了 92,260 帧（约 8 分钟）后突然停流。
   - *排查*：用逻辑分析仪抓 `PB8/PB9` 并查固件状态，定位到长飞线分布电容 + 探头负载导致高速信号边沿变缓引发偶发 `BERR/BUSY` 锁死，而旧代码重试 3 次后永久锁死进 `ACQ_FAULT`。
   - *解决*：把 I²C 调整到稳态 `200kHz`（14B 读仍仅 ~0.8ms，远小于 5ms 周期），并落地 **`i2c1_bus_recover_9scl()`（9 个 SCL 脉冲 + STOP + `RCC` 强制复位 `I2C1` + 重配 MPU6050）**，现场抓到了教科书级的 9 脉冲 + STOP 恢复波形，之后稳跑 10,000+ 帧零错零丢！

2. **故事 2（STM32 状态机边界实测）：GY-521 上电芯片反放（`Roll=-178.2°`）现场验出开机异常保护与 `±180°` 跨界**
   - *现象*：真机烧录首次测试时小蓝板放反了（芯片朝下 `Roll=-178.2°`），但固件没有误报倾倒事件 `0x02`，而是准确打出 `alert=0x04 (BOOT_TILT)`。
   - *亮点*：翻转测试中板子跨过 `±180°`（`-176.2° → +174.7° → -168.5°`），因实现了 `wrap_deg180()` 最短角差折叠，连续 12.9 秒平稳记为 **1 次完整倾倒事件**，回落到 `-35.7°`（迟滞带内）稳稳保持不误撤，放平满 500ms 才干净恢复。

3. **故事 3（STM32 DMA + 内存优化）：RX 升级 DMA Circular (`HT/TC+IDLE`) + SPSC 环形缓冲，性能提升且省内存**
   - *成果*：删掉旧的逐字节 `RXNE` 中断和 FreeRTOS 字节队列，换成 `DMA1_Stream5 Circular (64B)` + `512B` 无锁 SPSC RingBuffer；实测连续粘发 `84B > 64B` 指令突发 **7/7 全解析，`ovf=0, id=2, ht=3`**，空闲堆反而从 `9,008 B` 增至 **`9,152 B`**！

4. **故事 4（STM32 看门狗真机故障注入）：`@1,C,FAULT_WDT` 注入单任务卡死，实测硬件 IWDG 复位溯源**
   - *做法*：设计专用诊断指令让 `AppTask` 假死但保持 `CommTask` 活着；`HealthTask` 查出原子心跳位图缺 `bit0` 拒绝喂狗，2 秒后硬件 IWDG 强行拉复位，重启自愈后查 `RES` 实测 `RCC_CSR` 从 `0x04000000 (IWDGRSTF=0)` 变为 **`0x24000000 (IWDGRSTF=1)`**！

5. **故事 5（RK3568 串口热拔插 & 存储目录坑）：热拔插电源抖动发现 `/tmp` 是 `tmpfs` 重启清空**
   - *现象*：做 USB 热拔插测试时，意外碰晃电源导致板子重启，发现原先存在 `/tmp` 下的数据库文件全清空了（Debian `/tmp` 为内存盘 `tmpfs`）。
   - *解决*：正式数据库立刻迁移到 eMMC 持久目录 `data/`；并在实测中同时验证了**跨进程重启 `session_id` 递增（`#1 → #2`）**与**同进程热拔插秒切新会话（`#2 → #3`）**，全开 `ASan + LeakSanitizer` 零泄漏！

6. **故事 6（RK3568 并发守恒故障注入）：三组地狱压测证明「队列满丢弃 + 批写中途回滚」100% 守恒**
   - *做法*：给 `StorageSqlite` 加了写到一半强行 `ROLLBACK` 的故障注入钩子，在 ARM64 真机上跑 64 槽满队背压、第 3/7 批中途回滚、以及非整百 `2537` 条组合地狱测试，每组都拿内存账本与磁盘 `SELECT COUNT(*)` 核对，全部 **100% 守恒、0 脏数据、0 ASan 报错**！
