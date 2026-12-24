---
tags: [图解, Linux内存, 虚拟地址空间, malloc]
---

> [!tip] 导航
> 返回 [[00_八股文总控台(MOC)]] · 对应速背：[[S03_12.16_C++编译内存与RK3568启动5题]] · 完整手册：[[模块一_C与C++17核心背诵]]

# 图解：Linux 进程虚拟地址空间（内存大楼）

```mermaid
flowchart TD
    K["高地址 · 内核空间 Kernel (用户不可直接读写)"]
    ST["栈 Stack (↓ 向下增长 · rw-)<br/>局部变量 / 返回地址 · Linux ~8MB / STM32 数KB"]
    MM["共享库 / mmap 区<br/>libsqlite3.so · V4L2 MMAP 帧缓冲 · 大块 malloc>=128KB"]
    HP["堆 Heap (↑ 向上增长 · rw-)<br/>malloc / new / std::vector · RAII防泄漏"]
    BS[".bss (rw- · 不占磁盘ELF体积!)<br/>未初始化或 =0 的全局/静态：static uint8_t rx_buf[512]"]
    DT[".data (rw- · 占磁盘体积)<br/>已初始化非 0 全局/静态：int g_baud = 115200"]
    TX["低地址 · .text / .rodata (r-x 只读)<br/>机器码 + 字符串常量 '/dev/ttyACM0'"]

    K --- ST --- MM --- HP --- BS --- DT --- TX
```

> [!warning] 两大高频坑
> 1. **为什么栈向下、堆向上？** 让两者共用中间大片空白和 `mmap` 区，最大化地址空间利用率。
> 2. **为什么嵌入式忌讳循环里反复 `malloc/free`？** 产生碎片 + 延迟抖动；我们的 `PreEventFramePool`（18 槽）在启动时一次性预分配，运行期零 `malloc`！
