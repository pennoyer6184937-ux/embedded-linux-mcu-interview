#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "protocol.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace edge {

struct EventRecord {
    int64_t event_id = 0;
    uint64_t session_id = 0;
    int64_t trigger_mono_ns = 0;
    uint16_t trigger_seq = 0;
    std::string reason;
    std::string status;
    std::string bundle_path;
    std::string bundle_sha256;
};

// SQLite3 单写线程存储引擎（WAL 模式 + 批量事务提交）
class StorageSqlite {
public:
    StorageSqlite() = default;
    ~StorageSqlite();

    StorageSqlite(const StorageSqlite&) = delete;
    StorageSqlite& operator=(const StorageSqlite&) = delete;

    bool open(const std::string& db_path);
    bool open_with_pragmas(const std::string& db_path,
                           const std::string& journal_mode,
                           const std::string& synchronous_mode);
    void close();

    // 分配全局单调递增的 session_id（跨进程重启不复用旧 ID）
    uint64_t allocate_next_session_id();
    bool record_session_start(uint64_t session_id, const std::string& device_path, int64_t started_mono_ns);
    bool record_session_end(uint64_t session_id, int64_t ended_mono_ns,
                            uint64_t accepted_frames, uint64_t seq_gaps,
                            uint64_t crc_errors, uint64_t wraparounds);

    // S09/S10 事件状态表与时间窗查询辅助
    int64_t create_pending_event(uint64_t session_id, int64_t trigger_mono_ns,
                                 uint16_t trigger_seq, const std::string& reason);
    bool update_event_status(int64_t event_id, const std::string& status,
                             const std::string& bundle_path, const std::string& bundle_sha256);
    std::vector<EventRecord> list_events_by_status(const std::string& status) const;
    std::vector<EventRecord> list_all_events() const;
    std::vector<ImuSample> query_samples_window(uint64_t session_id,
                                                int64_t start_mono_ns,
                                                int64_t end_mono_ns) const;

    // 故障注入与核对辅助（用于 S05 批写失败回滚与数量守恒验证）
    void set_fail_batch_numbers(const std::vector<uint64_t>& batch_nums);
    uint64_t count_samples_in_db() const;

    // 在单个事务内批量提交一批样本（每条样本自带 session_id），返回成功提交条数
    size_t insert_samples_batch(const std::vector<ImuSample>& batch);
    size_t insert_samples_batch(uint64_t fallback_session_id, const std::vector<ImuSample>& batch);

    uint64_t committed_samples() const { return committed_.load(std::memory_order_relaxed); }
    uint64_t failed_batches() const { return failed_batches_.load(std::memory_order_relaxed); }

private:
    bool exec_sql(const char* sql);

    sqlite3* db_ = nullptr;
    sqlite3_stmt* insert_stmt_ = nullptr;
    mutable std::mutex mu_;
    std::vector<uint64_t> fail_batches_;
    uint64_t batch_attempt_seq_ = 0;
    std::atomic<uint64_t> committed_{0};
    std::atomic<uint64_t> failed_batches_{0};
};

}  // namespace edge
