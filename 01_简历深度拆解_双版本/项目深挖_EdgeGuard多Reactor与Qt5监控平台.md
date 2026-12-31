# 项目深挖：EdgeGuard 工业设备实时监控与远程运维平台（Linux 多 Reactor + Qt5）

> **定位**：Linux / Qt5 专精版简历「项目二」，一套真正可打开交互操作的完整 C/S 工业监控与远程运维软件（无开发板即可全链路实跑，插上 RK3568/STM32 可无缝切真机）。
> **源码目录**：`E:\嵌入式\projects\edgeguard`
> **实测证据**：`E:\嵌入式\projects\edgeguard\evidence\edgeguard_verification_report.txt` & `edgeguard_console_live.png`

---

## 0. 一分钟面试项目背景口述

> “为了把端侧黑匣子升级成真正可落地运维的工业监控闭环，我独立构建了 **EdgeGuard 工业设备实时监控与远程运维平台**，采用 C/S 架构。服务端基于 Linux C++17 主从多 Reactor（`epoll` ET + `eventfd` + `timerfd` + `signalfd`）承接设备注册鉴权、重复登录踢旧、15 秒掉线回收、200Hz 实时遥测与 JPEG 视频预览的 Pub/Sub 转发、异常告警持久化进中心 SQLite3（WAL）以及双向远程控制路由；并按业务优先级做差异化背压（视频拥塞丢旧帧保实时、告警入库必达）。客户端基于 Qt5 开发工业监控控制台，用 `moveToThread + QueuedConnection + 16ms 有界合批` 将网络解包和 JPEG 解压移出 UI 线程，自定义 `QPainter` 双缓冲实现 62fps 姿态波形与水平仪，配合独立数据库线程和 `QAbstractTableModel` 懒加载完成历史告警画面与波形回溯及「已处置」闭环。”

---

## 1. 全链路架构与核心设计亮点

### 1.1 Linux 多 Reactor 中心服务端（`src/server/edgeguard_server.*`）
- **线程模型**：1 个 Main Reactor（`Acceptor` LT 批量 `accept4` + `TCP_NODELAY` + 单调 `conn_id`）+ 4 个 Sub-Reactor（One Loop Per Thread），跨线程转发全部走 **`Looper::SendIfAlive` → `QueueInLoop` → `eventfd` 唤醒**，确保连接表与发送队列严格单线程访问。
- **真实业务会话与差异化背压**：
  - **设备注册与重复登录踢旧**：同 `device_id` 重连时自动向旧 `Looper` 投递 `DeleteConnectionIfId` 踢掉僵尸连接（单测实测 `dup_kick=1`）。
  - **差异化流控（面试高频加分点！）**：`kVideoFrame` 转发前检测目标控制台 `write_buffer_ >= 64KB` 则**直接丢弃旧视频帧保实时**（实测 `video_congestion_drops=13`），而 `kAlertEvent` 与 `kControlCmd` 永不丢弃且告警强制落 SQLite3 WAL 库。
  - **双向远程控制路由**：控制台发 `kControlCmd`（改倾倒阈值 / 一键远程抓拍 / 注入测试告警）→ 中心服登记 `pending_controls_[cmd_id]` 并跨 Reactor 路由给目标设备 → 设备执行后回 `kControlAck` 精准回传原控制台。

### 1.2 Qt5 工业监控与远程运维控制台（`src/console/*`）
1. **为什么绝不在主 UI 线程做收包和 JPEG 解压？**
   - 200Hz 遥测流如果每帧直接发信号给 UI，每秒 200 次 `repaint` + JPEG 软件解码会直接拖卡主事件循环。
   - **解法**：`NetWorker` 通过 `moveToThread` 运行在独立网络线程，在网络线程完成二进制帧解码与 `QImage::loadFromData` JPEG 解压；遥测样本先进入有界队列（上限 512 防 OOM），由 **16ms `QTimer`** 合批通过 `Qt::QueuedConnection` 推给主界面。
2. **自定义 `QPainter` 双缓冲 60fps 波形与水平仪（`waveform_widget.*`）**
   - 先在离屏 `QPixmap back_buffer_` 上完整画完网格、±阈值虚线、Pitch/Roll 曲线和右侧姿态水平仪，`paintEvent` 只做一次 `drawPixmap` 贴图，无闪烁且实测稳定 **62.0 FPS**、UI 事件循环响应 **P99 = 3.05 ms**！
3. **独立数据库线程 + `QAbstractTableModel` 分页懒加载（`event_table_model.*`）**
   - `DbWorker` 运行在独立 `QThread` 中读中心 SQLite3 WAL 库；表格模型重写 `canFetchMore()` / `fetchMore()` 按 25 条/页按需加载，点击告警行异步加载 JPEG 证据图与历史波形并支持下发 `kResolveAlert` 标记 `RESOLVED`。
4. **断线指数退避自动重连**
   - `QTcpSocket` 断连后以 `300ms → 600ms → 1.2s → ... → 5s` 指数退避自动重连并重新注册订阅（实测服务端运行中途重启后 `reconnects_ok = 1` 自动恢复）。

---

## 2. 实战排错记录（直接可讲的真坑！）

1. **TSan 抓出 `EdgeGuardServer` 成员析构顺序竞态**：最初 `server_` 声明在 `devices_` 与 `session_mtx_` 之前，C++ 逆序析构导致会话表在 Reactor 线程 `join()` 前被清空触发 TSan 8 条告警 → 将 `server_` 移至最后声明并在 `~EdgeGuardServer()` 中显式先 `Stop(); server_.reset();`，TSan 瞬间归 **0 告警**。
2. **Qt5 `QMetaObject::invokeMethod` 跨线程报 `unregistered datatype 'uint32_t'`**：`Qt::QueuedConnection` 跨线程异步调用需要序列化参数，自定义类型和定宽整型必须先 `qRegisterMetaType<uint32_t>("uint32_t")` 注册，补齐后 `ctrl_acks_ok` 与 `resolve_acks_ok` 100% 跑通。

---

## 3. 实测验收数据一览（Linux 6.18 + Qt 5.15.13）

- **全链路业务集成测试（Release + ASan/UBSan + TSan）**：重复登录踢旧 + SQLite 告警入库与 `RESOLVED` 更新 + 远程控制 ACK + 慢控制台视频拥塞丢帧（`13` 帧），**0 警告、0 泄漏、0 数据竞争**。
- **1000 设备并发遥测压测（4 Sub-Reactor 线程）**：**515,912 QPS**，`P50 = 1.80 ms`，**`P99 = 3.37 ms`**，`VmHWM = 14.5 MB`。
- **1000 静默连接 15s 超时回收**：**1000/1000** 在 59ms 窗口内（`14,984~15,043 ms`）全部剔除，`/proc/<pid>/fd` 精准回归基线 `23`。
- **Qt5 控制台实景 E2E（3 台虚拟设备 200Hz + 5fps JPEG + 中途重启服务端）**：绘制 **62.0 FPS**，UI 事件循环 **P99 = 3.05 ms**，远程改阈值/抓拍 `ctrl_acks_ok = 2/2`，事件处置 `resolve_acks_ok = 1/1`，断网自动重连 `reconnects_ok = 1/1`，已保存 1280×780 真实运行截图 `evidence/edgeguard_console_live.png`。
