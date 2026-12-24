# RK3568 + STM32 Multimodal Edge Blackbox System

端边协同的设备异常事件记录与回溯系统：下位机 **STM32F411RE + FreeRTOS (C11)** 实时 200Hz 采集 MPU6050 姿态并运行迟滞倾倒状态机；上位机 **RK3568 LubanCat 2 V3 (ARM64 Linux, C++17)** 通过 V4L2 采集 OV8858 图像维护预录缓冲池，与 200Hz 串口遥测按单调时钟对齐，在触发倾倒瞬间实现 **前窗冻结 + 有序 Flush + 两阶段原子发布 + 离线联动回放 + `systemd` 守护托管**。

---

## 一、系统全景架构

```mermaid
flowchart LR
    subgraph MCU["下位机 · STM32F411RE + FreeRTOS (C11)"]
        MPU["MPU6050 200Hz DRDY<br/>EXTI → TaskNotify"] -->|"I2C1 + 9-SCL/STOP 自愈"| APP["AppTask (Prio 3)<br/>互补滤波 + 迟滞倾倒状态机"]
        APP -->|"32槽队列"| COMM["CommTask (Prio 2)<br/>30B CRC16 二进制帧 TX DMA"]
        RX["RX DMA Circular<br/>HT/TC+IDLE → 无锁 SPSC RB"] --> COMM
        APP & COMM -->|"原子心跳位图"| WDT["HealthTask (Prio 1)<br/>IWDG 硬件看门狗"]
    end

    COMM -->|"USB CDC /dev/ttyACM0<br/>115200 8N1 (60kbps)"| SER["SerialIngest 线程<br/>termios Raw + poll<br/>seq16回绕 + 热拔插重连"]

    subgraph SOC["上位机 · RK3568 ARM64 Linux (C++17)"]
        SER -->|"try_enqueue 非阻塞"| Q["DbWriter 单写者线程<br/>SQLite3 WAL 批量事务 + Flush栅栏"]
        CAM["OV8858 MIPI-CSI<br/>/dev/video0 (640x480 NV12)"] -->|"V4L2 MPLANE MMAP<br/>30fps → 5fps 锚点"| POOL["PreEventFramePool<br/>18槽预分配(7.91 MiB) 零malloc"]
        SER -.->|"倾倒上升沿 T0 (<1us投递)"| EXP["EventExporter 异步打包线程<br/>冻结前窗 + Flush + 锁外压JPEG"]
        POOL --> EXP
        Q --> EXP
        EXP -->|"PENDING → .tmp fsync<br/>→ rename + dir fsync → READY"| PKG["原子事故包 + 离线 HTML 回放器"]
    end
```

---

## 二、真机实测硬指标（100% 实板采集与归档）

| 模块 | 测试项 | 实测结果 | 详细报告 |
|---|---|---|---|
| **SQLite3 eMMC 基准** | 默认 `DELETE+FULL 1/tx` vs `WAL+NORMAL 100/tx` | `151 rows/s` → **`41,569 rows/s`（276.0× 提升）** | [s06_board_report.txt](docs/evidence/s06_board_report.txt) |
| **有序 Flush 栅栏** | `DbWriter::flush_and_wait()` 强刷未满 100 条尾批 | **`2.8 ~ 6.2 ms`** 完成落盘，消除事件尾巴漏行 | [s06_board_report.txt](docs/evidence/s06_board_report.txt) |
| **OV8858 V4L2 采流** | Multi-Planar MMAP `640×480 NV12`（ASan+LSan） | 300 帧实测 **`29.88 fps`**，回调最大 **`850 µs`**，0 泄漏 | [s08_board_report.txt](docs/evidence/s08_board_report.txt) |
| **18 槽预录池 + 锁外压图** | 5fps × 18 槽预分配（`7.91 MiB`）+ `libjpeg-turbo` | 23 帧 4.42s 全压仅 **`212.7 ms`（`9.25 ms/帧`）**，压图并发采流 0 丢帧 | [s08_board_report.txt](docs/evidence/s08_board_report.txt) |
| **双板真机多模态首秀** | 物理倾倒（`Pitch -50.92°`）触发全链路打包 | 产出 **23 张图（`-3448..+936ms`）+ 918 行 IMU（`-3595..+997ms`）**，ASan 0 泄漏 | [s09_board_report.txt](docs/evidence/s09_board_report.txt) |
| **掉电原子发布自愈** | 真实 eMMC 3 类崩溃点（写图中 / 改名后 / 孤儿残骸） | **3 / 3 PASS**，双重启严格幂等，ASan 0 泄漏 | [s10_board_report.txt](docs/evidence/s10_board_report.txt) |
| **`systemd` 守护托管** | `kill -9` 强杀自拉起 + `SIGTERM` 优雅退出 | 崩溃后 **2.0s 自动拉起切新 `session_id`**；`stop` 返回 `EXITCODE=0` | [s11_board_report.txt](docs/evidence/s11_board_report.txt) |
| **89 分钟百万帧拷机** | 双板连续实采 + 5 分钟周期监控 `VmRSS / FD / CPU` | **1,068,504 IMU 帧（17 次 seq 回绕、`gaps=0`、`drop=0`）+ 159,853 视频帧**；连续 74 分钟 `VmRSS` 死锁 **`14,144 kB`（Δ=0 kB）**、`FD=9` 恒定 | [s12_soak_report.txt](docs/evidence/s12_soak_report.txt) / [soak_metrics.csv](docs/evidence/soak_metrics.csv) |
| **STM32 自愈与看门狗** | I²C 9-SCL 解锁 + RX DMA 突发 + IWDG 复位 | 逻辑分析仪实拍 9-SCL+STOP 恢复波；84B 7 帧突发 **7/7 零溢出**；硬件 `IWDGRSTF=1` | [s02_board_report.txt](docs/evidence/s02_board_report.txt) |

---

## 三、实机波形与多模态事故回放实拍

### 1. STM32 I²C1 9-SCL + STOP 总线自愈波形（逻辑分析仪实拍）
![I2C 9-SCL Recovery Waveform](docs/assets/02_i2c_9scl_recovery.png)

### 2. 双板实机触发多模态事故抓拍（`event_0001`，`Pitch = -50.92°`）
| 事故前 3.45s（`t-3448ms`） | 倾倒触发瞬间（`t-0068ms`） | 事故后 0.94s（`t+0936ms`） |
|---|---|---|
| ![Pre](docs/assets/event0001_pre_t-3448ms.jpg) | ![Trig](docs/assets/event0001_trig_t-0068ms.jpg) | ![Post](docs/assets/event0001_post_t+0936ms.jpg) |

> 完整交互式离线回放器已内置于仓库：[docs/evidence/event_0001_replay.html](docs/evidence/event_0001_replay.html)（下载后双击浏览器即可拖动 200Hz 波形联动查看全部 23 帧实拍画面！）。

---

## 四、目录结构

```text
.
├── rk3568-edge-recorder/          # 上位机：RK3568 ARM64 Linux C++17 边缘记录系统
│   ├── include/ & src/            #   串口热拔插、有界队列、DbWriter(WAL+Flush)、V4L2Camera、PreEventFramePool、EventExporter(两阶段原子发布)
│   ├── deploy/edge-recorder.service  # systemd 生产级守护配置（含离线依赖适配与重启限频）
│   ├── tools/build_replay_html.py #   单文件离线多模态 HTML 回放页生成器
│   ├── tools/soak_monitor.sh      #   长稳拷机监控脚本（VmRSS / FD / Threads / SQLite）
│   ├── Makefile & CMakeLists.txt  #   支持 ASAN=1 (ASan+UBSan+LSan) 与 -O2 双目标零告警编译
├── stm32-imu-node-v2/             # 下位机：STM32F411RE + FreeRTOS C11 实时姿态监测终端
│   ├── include/ & src/            #   DRDY EXTI、互补滤波、迟滞状态机、30B CRC16、TX/RX DMA+IDLE、9-SCL 自愈、原子心跳 IWDG
│   ├── lib/FreeRTOS/              #   FreeRTOS Kernel (heap_4)
│   └── platformio.ini             #   PlatformIO 构建配置
└── docs/
    ├── assets/                    #   实拍硬件波形与事件抓帧
    └── evidence/                  #   各阶段实板验收报告、106万帧拷机 CSV 与离线 HTML 回放器
```

---

## 五、快速编译与运行

### 1. RK3568 上位机（Debian / ARM64 Linux）
```bash
cd rk3568-edge-recorder

# 1) 编译 ASan+UBSan 调试版 & -O2 发布版（推荐 -j2 控制开发板峰值功耗）
make -j2 ASAN=1
make -j2

# 2) 运行核心验收自测（ASan + LeakSanitizer 0 泄漏）
ASAN_OPTIONS=detect_leaks=1 ./build/edge_recorder_asan --test-seq16
ASAN_OPTIONS=detect_leaks=1 ./build/edge_recorder_asan --test-s05
ASAN_OPTIONS=detect_leaks=1 ./build/edge_recorder_asan --test-flush
ASAN_OPTIONS=detect_leaks=1 ./build/edge_recorder_asan --test-s08-unit
ASAN_OPTIONS=detect_leaks=1 ./build/edge_recorder_asan --test-s10-crash

# 3) 双板实机多模态联调（串口 /dev/ttyACM0 + 摄像头 /dev/video0）
./build/edge_recorder --run-fusion --serial /dev/ttyACM0 --db ./data/edge.db --export-dir ./data/events --max-events 0

# 4) 生成单文件离线交互式回放页
python3 tools/build_replay_html.py ./data/events/event_0001 ./data/events/event_0001/replay.html
```

### 2. STM32F411RE 下位机（PlatformIO）
```bash
cd stm32-imu-node-v2
pio run -t upload
```
