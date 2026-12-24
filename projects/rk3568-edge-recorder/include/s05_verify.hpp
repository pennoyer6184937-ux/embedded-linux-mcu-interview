#pragma once

#include <string>

namespace edge {

// S05 有界环形队列满丢弃 + SQLite WAL 批写失败回滚 + 数量守恒验证套件
int run_s05_conservation_tests(const std::string& db_prefix = "/tmp/s05_test");

}  // namespace edge
