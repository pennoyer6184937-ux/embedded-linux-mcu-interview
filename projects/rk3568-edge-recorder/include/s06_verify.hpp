#pragma once

#include <string>

namespace edge {

// S06 实验 1：SQLite 真机 eMMC 逐条提交 vs 100 条批量事务对照基准
int run_s06_sqlite_benchmark(const std::string& dir = "./data");

// S06 实验 2：写线程有序 Flush 确认接口测试（防 S09 事件窗口缺最后一批）
int run_s06_flush_tests(const std::string& db_path = "./data/s06_flush_test.db");

// S06 实验 3：signalfd 统一接管 SIGINT/SIGTERM 严格逆序优雅停机（真机串口模式）
int run_s06_signalfd_daemon(const std::string& dev_path, int baud_rate,
                            const std::string& db_path);

}  // namespace edge
