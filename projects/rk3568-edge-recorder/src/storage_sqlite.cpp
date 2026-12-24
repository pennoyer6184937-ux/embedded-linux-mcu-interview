#include "storage_sqlite.hpp"

#include <algorithm>
#include <cstdio>
#include <sqlite3.h>

namespace edge {

StorageSqlite::~StorageSqlite() { close(); }

bool StorageSqlite::exec_sql(const char* sql) {
    char* errmsg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        std::fprintf(stderr, "[sqlite] exec failed: %s\n", errmsg ? errmsg : "unknown");
        sqlite3_free(errmsg);
        return false;
    }
    return true;
}

bool StorageSqlite::open(const std::string& db_path) {
    return open_with_pragmas(db_path, "WAL", "NORMAL");
}

bool StorageSqlite::open_with_pragmas(const std::string& db_path,
                                      const std::string& journal_mode,
                                      const std::string& synchronous_mode) {
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        std::fprintf(stderr, "[sqlite] open failed: %s\n", sqlite3_errmsg(db_));
        return false;
    }

    const std::string p1 = "PRAGMA journal_mode=" + journal_mode + ";";
    const std::string p2 = "PRAGMA synchronous=" + synchronous_mode + ";";
    if (!exec_sql(p1.c_str()) ||
        !exec_sql(p2.c_str()) ||
        !exec_sql("PRAGMA busy_timeout=3000;")) {
        return false;
    }

    const char* schema_sql =
        "CREATE TABLE IF NOT EXISTS samples ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  session_id INTEGER NOT NULL,"
        "  seq INTEGER NOT NULL,"
        "  mcu_tick_ms INTEGER NOT NULL,"
        "  host_mono_ns INTEGER NOT NULL,"
        "  ax INTEGER, ay INTEGER, az INTEGER,"
        "  gx INTEGER, gy INTEGER, gz INTEGER,"
        "  pitch_cdeg INTEGER, roll_cdeg INTEGER,"
        "  alert_flags INTEGER"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_samples_mono ON samples(host_mono_ns);"
        "CREATE TABLE IF NOT EXISTS sessions ("
        "  session_id INTEGER PRIMARY KEY,"
        "  device_path TEXT NOT NULL,"
        "  started_mono_ns INTEGER NOT NULL,"
        "  ended_mono_ns INTEGER DEFAULT 0,"
        "  accepted_frames INTEGER DEFAULT 0,"
        "  seq_gaps INTEGER DEFAULT 0,"
        "  crc_errors INTEGER DEFAULT 0,"
        "  wraparounds INTEGER DEFAULT 0"
        ");"
        "CREATE TABLE IF NOT EXISTS events ("
        "  event_id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  session_id INTEGER NOT NULL,"
        "  trigger_mono_ns INTEGER NOT NULL,"
        "  trigger_seq INTEGER NOT NULL,"
        "  reason TEXT NOT NULL,"
        "  status TEXT NOT NULL,"
        "  bundle_path TEXT,"
        "  bundle_sha256 TEXT"
        ");";
    if (!exec_sql(schema_sql)) {
        return false;
    }

    const char* ins_sql =
        "INSERT INTO samples(session_id, seq, mcu_tick_ms, host_mono_ns, "
        "ax, ay, az, gx, gy, gz, pitch_cdeg, roll_cdeg, alert_flags) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db_, ins_sql, -1, &insert_stmt_, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "[sqlite] prepare failed: %s\n", sqlite3_errmsg(db_));
        return false;
    }
    return true;
}

uint64_t StorageSqlite::allocate_next_session_id() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return 1;
    const char* sql =
        "SELECT MAX(mx) FROM ("
        "  SELECT COALESCE(MAX(session_id), 0) AS mx FROM sessions "
        "  UNION ALL "
        "  SELECT COALESCE(MAX(session_id), 0) AS mx FROM samples"
        ");";
    sqlite3_stmt* stmt = nullptr;
    uint64_t next_id = 1;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            next_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0)) + 1;
        }
        sqlite3_finalize(stmt);
    }
    return next_id;
}

bool StorageSqlite::record_session_start(uint64_t session_id, const std::string& device_path,
                                         int64_t started_mono_ns) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    const char* sql =
        "INSERT OR REPLACE INTO sessions(session_id, device_path, started_mono_ns) VALUES(?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(session_id));
    sqlite3_bind_text(stmt, 2, device_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(started_mono_ns));
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool StorageSqlite::record_session_end(uint64_t session_id, int64_t ended_mono_ns,
                                       uint64_t accepted_frames, uint64_t seq_gaps,
                                       uint64_t crc_errors, uint64_t wraparounds) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    const char* sql =
        "UPDATE sessions SET ended_mono_ns=?, accepted_frames=?, seq_gaps=?, "
        "crc_errors=?, wraparounds=? WHERE session_id=?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(ended_mono_ns));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(accepted_frames));
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(seq_gaps));
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(crc_errors));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(wraparounds));
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(session_id));
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

int64_t StorageSqlite::create_pending_event(uint64_t session_id, int64_t trigger_mono_ns,
                                            uint16_t trigger_seq, const std::string& reason) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return -1;
    const char* sql =
        "INSERT INTO events(session_id, trigger_mono_ns, trigger_seq, reason, status, bundle_path, bundle_sha256) "
        "VALUES(?, ?, ?, ?, 'PENDING', '', '');";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(session_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(trigger_mono_ns));
    sqlite3_bind_int(stmt, 3, static_cast<int>(trigger_seq));
    sqlite3_bind_text(stmt, 4, reason.c_str(), -1, SQLITE_TRANSIENT);
    int64_t event_id = -1;
    if (sqlite3_step(stmt) == SQLITE_DONE) {
        event_id = static_cast<int64_t>(sqlite3_last_insert_rowid(db_));
    }
    sqlite3_finalize(stmt);
    return event_id;
}

bool StorageSqlite::update_event_status(int64_t event_id, const std::string& status,
                                        const std::string& bundle_path,
                                        const std::string& bundle_sha256) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    const char* sql =
        "UPDATE events SET status=?, bundle_path=?, bundle_sha256=? WHERE event_id=?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, bundle_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, bundle_sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(event_id));
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

std::vector<EventRecord> StorageSqlite::list_events_by_status(const std::string& status) const {
    std::vector<EventRecord> out;
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return out;

    const char* sql =
        "SELECT event_id, session_id, trigger_mono_ns, trigger_seq, reason, status, "
        "COALESCE(bundle_path, ''), COALESCE(bundle_sha256, '') "
        "FROM events WHERE status=? ORDER BY event_id ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        EventRecord r;
        r.event_id = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
        r.session_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        r.trigger_mono_ns = static_cast<int64_t>(sqlite3_column_int64(stmt, 2));
        r.trigger_seq = static_cast<uint16_t>(sqlite3_column_int(stmt, 3));
        const unsigned char* s4 = sqlite3_column_text(stmt, 4);
        const unsigned char* s5 = sqlite3_column_text(stmt, 5);
        const unsigned char* s6 = sqlite3_column_text(stmt, 6);
        const unsigned char* s7 = sqlite3_column_text(stmt, 7);
        r.reason = s4 ? reinterpret_cast<const char*>(s4) : "";
        r.status = s5 ? reinterpret_cast<const char*>(s5) : "";
        r.bundle_path = s6 ? reinterpret_cast<const char*>(s6) : "";
        r.bundle_sha256 = s7 ? reinterpret_cast<const char*>(s7) : "";
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<EventRecord> StorageSqlite::list_all_events() const {
    std::vector<EventRecord> out;
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return out;

    const char* sql =
        "SELECT event_id, session_id, trigger_mono_ns, trigger_seq, reason, status, "
        "COALESCE(bundle_path, ''), COALESCE(bundle_sha256, '') "
        "FROM events ORDER BY event_id ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        EventRecord r;
        r.event_id = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
        r.session_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        r.trigger_mono_ns = static_cast<int64_t>(sqlite3_column_int64(stmt, 2));
        r.trigger_seq = static_cast<uint16_t>(sqlite3_column_int(stmt, 3));
        const unsigned char* s4 = sqlite3_column_text(stmt, 4);
        const unsigned char* s5 = sqlite3_column_text(stmt, 5);
        const unsigned char* s6 = sqlite3_column_text(stmt, 6);
        const unsigned char* s7 = sqlite3_column_text(stmt, 7);
        r.reason = s4 ? reinterpret_cast<const char*>(s4) : "";
        r.status = s5 ? reinterpret_cast<const char*>(s5) : "";
        r.bundle_path = s6 ? reinterpret_cast<const char*>(s6) : "";
        r.bundle_sha256 = s7 ? reinterpret_cast<const char*>(s7) : "";
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<ImuSample> StorageSqlite::query_samples_window(uint64_t session_id,
                                                           int64_t start_mono_ns,
                                                           int64_t end_mono_ns) const {
    std::vector<ImuSample> rows;
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return rows;

    const char* sql =
        "SELECT session_id, seq, mcu_tick_ms, host_mono_ns, "
        "ax, ay, az, gx, gy, gz, pitch_cdeg, roll_cdeg, alert_flags "
        "FROM samples "
        "WHERE session_id=? AND host_mono_ns>=? AND host_mono_ns<=? "
        "ORDER BY host_mono_ns ASC, id ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return rows;

    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(session_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(start_mono_ns));
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(end_mono_ns));

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ImuSample s{};
        s.session_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
        s.seq = static_cast<uint16_t>(sqlite3_column_int(stmt, 1));
        s.mcu_tick_ms = static_cast<uint32_t>(sqlite3_column_int64(stmt, 2));
        s.host_mono_ns = static_cast<int64_t>(sqlite3_column_int64(stmt, 3));
        s.ax = static_cast<int16_t>(sqlite3_column_int(stmt, 4));
        s.ay = static_cast<int16_t>(sqlite3_column_int(stmt, 5));
        s.az = static_cast<int16_t>(sqlite3_column_int(stmt, 6));
        s.gx = static_cast<int16_t>(sqlite3_column_int(stmt, 7));
        s.gy = static_cast<int16_t>(sqlite3_column_int(stmt, 8));
        s.gz = static_cast<int16_t>(sqlite3_column_int(stmt, 9));
        s.pitch_cdeg = static_cast<int16_t>(sqlite3_column_int(stmt, 10));
        s.roll_cdeg = static_cast<int16_t>(sqlite3_column_int(stmt, 11));
        s.alert_flags = static_cast<uint8_t>(sqlite3_column_int(stmt, 12));
        rows.push_back(s);
    }
    sqlite3_finalize(stmt);
    return rows;
}

void StorageSqlite::set_fail_batch_numbers(const std::vector<uint64_t>& batch_nums) {
    std::lock_guard<std::mutex> lk(mu_);
    fail_batches_ = batch_nums;
    batch_attempt_seq_ = 0;
}

uint64_t StorageSqlite::count_samples_in_db() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return 0;
    sqlite3_stmt* stmt = nullptr;
    uint64_t total = 0;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM samples;", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            total = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
        }
        sqlite3_finalize(stmt);
    }
    return total;
}

size_t StorageSqlite::insert_samples_batch(const std::vector<ImuSample>& batch) {
    return insert_samples_batch(0, batch);
}

size_t StorageSqlite::insert_samples_batch(uint64_t fallback_session_id,
                                           const std::vector<ImuSample>& batch) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_ || !insert_stmt_ || batch.empty()) return 0;

    ++batch_attempt_seq_;
    const bool inject_fail = std::find(fail_batches_.begin(), fail_batches_.end(),
                                       batch_attempt_seq_) != fail_batches_.end();

    if (!exec_sql("BEGIN IMMEDIATE TRANSACTION;")) {
        failed_batches_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    size_t row_idx = 0;
    for (const auto& s : batch) {
        const uint64_t sid = (s.session_id != 0) ? s.session_id : fallback_session_id;
        sqlite3_reset(insert_stmt_);
        sqlite3_clear_bindings(insert_stmt_);
        sqlite3_bind_int64(insert_stmt_, 1, static_cast<sqlite3_int64>(sid));
        sqlite3_bind_int(insert_stmt_, 2, s.seq);
        sqlite3_bind_int64(insert_stmt_, 3, s.mcu_tick_ms);
        sqlite3_bind_int64(insert_stmt_, 4, s.host_mono_ns);
        sqlite3_bind_int(insert_stmt_, 5, s.ax);
        sqlite3_bind_int(insert_stmt_, 6, s.ay);
        sqlite3_bind_int(insert_stmt_, 7, s.az);
        sqlite3_bind_int(insert_stmt_, 8, s.gx);
        sqlite3_bind_int(insert_stmt_, 9, s.gy);
        sqlite3_bind_int(insert_stmt_, 10, s.gz);
        sqlite3_bind_int(insert_stmt_, 11, s.pitch_cdeg);
        sqlite3_bind_int(insert_stmt_, 12, s.roll_cdeg);
        sqlite3_bind_int(insert_stmt_, 13, s.alert_flags);

        if (sqlite3_step(insert_stmt_) != SQLITE_DONE) {
            std::fprintf(stderr, "[sqlite] step failed: %s\n", sqlite3_errmsg(db_));
            exec_sql("ROLLBACK;");
            failed_batches_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        ++row_idx;
        // 故障注入：写到该批次一半时模拟磁盘满/I/O 错误并触发原子回滚，验证零半批脏数据！
        if (inject_fail && row_idx == (batch.size() / 2 + 1)) {
            exec_sql("ROLLBACK;");
            failed_batches_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }

    if (!exec_sql("COMMIT;")) {
        exec_sql("ROLLBACK;");
        failed_batches_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    committed_.fetch_add(batch.size(), std::memory_order_relaxed);
    return batch.size();
}

void StorageSqlite::close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (insert_stmt_) {
        sqlite3_finalize(insert_stmt_);
        insert_stmt_ = nullptr;
    }
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

}  // namespace edge
