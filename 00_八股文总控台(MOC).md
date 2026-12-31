---
tags: [MOC, 总控台, 嵌入式实习, 八股文, 大厂面经]
updated: 2026-12-24
---

# 嵌入式软件实习 · 八股文总控台（MOC）

> [!info] 黄金复习顺序（3 步从“懵”到“稳过一面”！）
> 1. **先扫盲（打底子）**：看不懂基础词（空指针、进程同步、调度、TCP 握手、段错误）→ 点进 **「一、大厂基础概念扫盲库」**，全是图解 + 对比表！
> 2. **再吃透简历（双版本配合）**：先看 **B 版（原理图解 + 真机排障故事）** 彻底理解 → 再背 **A 版（30 秒直接口述版）** 练顺嘴！
> 3. **日常跟进度刷题**：每天睡前 5–10 分钟刷完当天的 **「三、每日精简速背」**；按 **`Ctrl + G`** 可打开关系图谱，按 **`Ctrl + O`** 输关键词秒跳！

---

## 一、大厂基础概念扫盲库（6 大核心支柱 · 全面图文 + 融合八大厂真题！）

- [[基础01_C语言指针与内存雷区]] — 空/野/悬空指针、`a` vs `&a`、局部指针禁返回、`memmove`、段错误 5 大元凶、内存对齐手算、补码与无符号溢出坑、宏 `#/##`、`container_of`、`union` 判大小端、位运算宏
- [[基础02_C++面向对象与现代特性]] — 虚函数表 `vptr/vtable`、基类析构 `virtual`、构造/析构调虚函数、菱形虚继承、重载/重写/隐藏、深浅拷贝与 `std::move`、三大智能指针 & **`shared_ptr` 线程安全 3 层真相**、全局 `vector` 内存位置、4 种强转、`explicit`
- [[基础03_操作系统核心(进程线程_同步_调度_死锁)]] — 进程/线程/协程 & 切换开销（TLB 失效）、`fork(COW)/exec/clone`、守护/僵尸/孤儿进程、IPC 6 大方式与信号、`futex` 与同步 5 武器、全调度算法（FCFS/RR/MLFQ/Linux CFS/实时）、死锁 4 条件、多级页表/伙伴系统/Slab/LRU/OOM、**FD 三张表 + PageCache/`fsync` + `inode/dentry` + `systemd`**
- [[基础04_计算机网络与Linux_IO模型]] — 五层模型/交换机 vs 路由器/ARP/CIDR/NAT/DHCP/ICMP/MTU vs MSS、TCP 三次握手（SYN Cookie + 半/全连接队列）& 四次挥手（`TIME_WAIT/CLOSE_WAIT`）、快重传/SACK/流量控制/拥塞控制 4 阶段、输入 URL 7 步全链路、HTTP 状态码/版本/Cookie-Session-Token、**HTTPS TLS 握手图**、Socket 流程/`epoll`/`sendfile` 零拷贝、4 层丢包定位法
- [[基础05_嵌入式底层与Linux排障命令]] — 轮询/中断/DMA & **D-Cache 一致性（Clean/Invalidate）**、UART/I²C/SPI/**CAN & Bus-Off**/PWM/ADC/Flash/OTA A/B、**Linux 字符设备驱动（`cdev/copy_from_user/Tasklet vs Workqueue`）**、**V4L2 8 步流程 + `DMABUF` + 画面排障**、**视频流与 H.264/GOP/MPP 硬编/RTSP/WebRTC/fMP4 防掉电扫盲**、**加 `printf` Bug 消失（海森堡 Bug）排障** + Linux 排障命令箱
- [[基础06_RTOS实时操作系统核心原理(FreeRTOS详解)]] — **RTOS 深度全景！** 硬实时确定性（WCET）、裸机 vs RTOS vs Linux、任务 4 状态转换图 & TCB 档案袋 & Idle 任务（Tickless 低功耗）、`O(1)` `CLZ` 调度与 **`SVC/SysTick/PendSV` 底层切换完整时序图**、`vTaskDelay` vs `vTaskDelayUntil` & 软件定时器、6 大通信同步机制（队列/通知/信号量/互斥量优先级继承图/事件组）、**`BASEPRI` 中断铁律 & 3 种临界区对比**、`heap_1~5` 对比 + 栈哨兵 `0xA5` + HardFault 3 步 + 心跳位图看门狗

---

## 二、针对你简历的深度拆解（双版本 · 一理解一背诵！）

- **📘 B 版（先看这个理解透！）**：[[简历深挖_B版_原理图解与大白话吃透版]]
  - 全链路 Mermaid 时序图 + 迟滞状态机图 + RX DMA 环形图 + **咱们亲历的 6 个真机排障杀手锏故事**！
- **🎯 A 版（面试前狂背顺嘴！）**：[[简历深挖_A版_面试30秒直接背诵版]]
  - 1 分钟自我介绍 + 简历 8 条 Bullet 30 秒口述 + HR 面 3 问 + **北京/深圳/杭州/上海八大厂专属出牌矩阵**！
- **🚀 Linux / Qt5 工业监控平台深挖（EdgeGuard）**：[[项目深挖_EdgeGuard多Reactor与Qt5监控平台]]
  - Linux C++17 多 Reactor 服务端（会话注册/踢旧 + PubSub 差异化背压 + SQLite 告警库 + 双向远程控制）+ Qt5 多线程 62fps 双缓冲波形控制台 + 51.5 万 QPS & UI P99 3.05ms 实测！
- **🔧 Linux 底层多 Reactor 引擎拆解**：[[项目深挖_Linux多Reactor遥测网关]]
  - 主从多 Reactor 大白话原理 + 原版 `Turtle` 7 大生产 Bug 审计与修复 + 4 个实战排错故事（含 TSan 日志析构竞态、TCP 糊涂窗口）+ Linux 6.18 实测 44.5 万 QPS 压测报告与 `gprof` 热点剖析！
- **🔧 STM32 专精简历新项目深挖**：[[项目深挖_STM32双区OTA与故障诊断]]
  - F411RE 512KB 非均匀扇区布局 + NOR Flash `1→0` 免擦除试运行/IWDG 自动回滚状态机 + `FlashDB` + `CmBacktrace` + `letter-shell` 工业三件套整合与 4 个实战排错故事！

---

## 三、每日精简速背（跟着真机实操进度走 · 12 / 12 全部真机封版！🏆）

- [x] **S01（12/14）**：[[S01_截至12.14_STM32基石与协议10题]] — 总线 / 启动 / PendSV / HardFault / 互补滤波 / 30B 协议 / DMA / 迟滞状态机
- [x] **S02（12/15）**：[[S02_12.15_I2C解锁与DMA看门狗5题]] — 9-SCL / 优先级继承 / `heap_4` / 原子心跳 IWDG / 手撕 SPSC RingBuffer
- [x] **S03（12/16）**：[[S03_12.16_C++编译内存与RK3568启动5题]] — 编译 4 步 / 虚拟内存 5 区 / 关键字四天王 / 宏与长度 / RK3568 启动 + 设备树
- [x] **S04（12/17）**：[[S04_12.17_串口Raw与seq16回绕热拔插4题]] — Raw+poll / 手撕 `seq16` 回绕 / 热拔插 4 件套 / 有界队列 `try_push`
- [x] **S05（12/18）**：[[S05_12.18_并发队列原子伪共享与守恒4题]] — 条件变量 / 原子内存序 + 伪共享 / 手撕有界队列 / SQLite 回滚与守恒
- [x] **S06（12/19）**：[[S06_12.19_SQLite批提交_Flush确认与signalfd停机4题]] — SQLite 真实 eMMC 276× 对照基准 / 有序 Flush 栅栏（2.8ms） / PageCache+fsync / `signalfd` 优雅停机（1442 帧尾批零漏）
- [x] **S07（12/20）**：[[S07_12.20_V4L2采流_NV12与步幅处理4题]] — OV8858 V4L2 MPLANE MMAP 8 步 / NV12 省 50% 带宽 / `bytesperline` 逐行步幅拷贝 / 实机 300 帧 29.88fps（ASan 0 漏）+ `libjpeg-turbo` 实拍彩图
- [x] **S08（12/21）**：[[S08_12.21_预录帧池_前窗冻结与锁外压图4题]] — 启动期 7.91 MiB 预分配零 `malloc` / `T0` 立刻冻结前窗防覆写 / 单调时钟锚点 5fps 降频 / 实机 23 帧 4.42s 锁外压图 `9.25 ms/帧` 零丢帧
- [x] **S09（12/22）**：[[S09_12.22_双板多模态合龙_快慢路径与时间对齐4题]] — 4 线程合龙（STM32+OV8858+SQLite+EventExporter） / 快慢路径分离 / `CLOCK_MONOTONIC` 毫秒级跨模态对齐 / 实机首秀 23 图 + 918 行波形 + ASan 0 泄漏 + `dmesg` 排 MIPI 排线故障
- [x] **S10（12/24）**：[[S10_12.24_两阶段原子发布与崩溃点幂等自愈3题]] — `.tmp` 树级 `fsync` + 原子 `rename` + 父目录 `fsync` / 真实 eMMC 3 类崩溃点 + 双重启幂等自愈 3/3 PASS（ASan 0 泄漏）
- [x] **S11（12/24）**：[[S11_12.24_systemd守护托管_离线依赖坑与日志排障3题]] — 离线单文件多模态 HTML 回放页 / `edge-recorder.service` `kill -9` 2 秒自拉起 + `SIGTERM` `RC=0` / `systemctl list-jobs` 排离线 NTP 阻塞 `multi-user.target` 故障
- [x] **S12（12/24 提前封版！）**：**89 分钟百万帧双板连续拷机大捷** — 实收 **`1,068,504` IMU 帧（17 次 `seq` 回绕、`gaps=0`、`drop=0`）+ `159,853` OV8858 帧（29.87fps）**，连续 74 分钟 `VmRSS` 死锁 **`14,144 kB`（Δ=0kB）**、`FD=9`、`NRestarts=0`、`EXITCODE=0`！简历已校准导出终版 PDF！

---

## 四、核心专题图解卡（单独复习一眼看穿）

- [[图解_C++编译4步与动静态库]] — `.cpp → .i → .s → .o → ELF` + `.a` vs `.so`
- [[图解_Linux进程虚拟内存5区]] — 内存大楼与项目代码逐行映射
- [[图解_RK3568启动与设备树]] — 通电 5 棒接力 + `.dts/.dtb` 匹配 `OV8858 1-0036 → /dev/video0`

---

## 五、六大完整分模块精背手册（12.29–01.05 系统冲刺）

1. [[模块一_C与C++17核心背诵]]（12 题）
2. [[模块二_Linux系统编程与并发背诵]]（12 题）
3. [[模块三_计算机网络与Epoll背诵]]（10 题）
4. [[模块四_STM32硬件外设与FreeRTOS背诵]]（10 题）
5. [[模块五_项目深挖与V4L2_SQLite_Qt背诵]]（10 题）
6. [[模块六_高频手撕代码与10分钟速记口诀]]（10 道高频手撕 + 考前速查表）

---

## 六、双项目真机全景架构图

```mermaid
flowchart LR
    subgraph STM32["NUCLEO-F411RE (C11 + FreeRTOS · 已封版)"]
        MPU["MPU6050 200Hz DRDY"] -->|"I2C1 200kHz + 9-SCL自愈"| ACQ["AppTask (prio 3)<br/>互补滤波 + 迟滞状态机"]
        ACQ -->|"32槽队列"| COMM["CommTask (prio 2)<br/>30B二进制CRC16 DMA发送"]
        RX["RX DMA Circular<br/>HT/TC+IDLE → SPSC RB"] --> COMM
        ACQ & COMM -->|"原子心跳位图"| WDT["HealthTask (prio 1)<br/>IWDG 硬件看门狗"]
    end

    COMM -->|"USB /dev/ttyACM0<br/>115200 8N1 (60kbps)"| SER["SerialIngest<br/>termios Raw + poll<br/>seq16回绕 + 动态session"]

    subgraph RK3568["LubanCat 2 V3 RK3568 (Linux C++17 · 主战场)"]
        SER -->|"try_push 非阻塞防背压"| Q["BoundedRingQueue<br/>有界环形队列"]
        Q -->|"100条/500ms 批量事务"| DB["StorageSqlite (WAL)<br/>原子回滚 + 数量守恒"]
        CAM["OV8858 MIPI CSI<br/>/dev/video0 NV12"] -->|"V4L2 MPLANE MMAP"| POOL["PreEventFramePool<br/>5fps×18槽预录池"]
        SER -.->|"倾倒上升沿触发"| POOL
        POOL -->|"两阶段原子发布"| BUNDLE["事件包 + 离线回放"]
    end
```
