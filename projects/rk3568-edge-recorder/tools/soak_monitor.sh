#!/usr/bin/env bash
# S12 2-Hour Unattended Soak Test Monitor for edge-recorder.service on RK3568
# Usage: soak_monitor.sh [duration_min=120] [interval_sec=300]
set -u

DURATION_MIN="${1:-120}"
INTERVAL_SEC="${2:-300}"
BASE_DIR="/home/cat/rk3568-edge-recorder"
OUT_DIR="${BASE_DIR}/data/soak_2h"
DB_PATH="${BASE_DIR}/data/edge_prod.db"
CSV_PATH="${OUT_DIR}/soak_metrics.csv"
SUMMARY_PATH="${OUT_DIR}/soak_summary.txt"

mkdir -p "${OUT_DIR}"
sudo systemctl stop edge-recorder.service >/dev/null 2>&1 || true
rm -rf "${BASE_DIR}/data/edge_prod.db"* "${BASE_DIR}/data/events"
mkdir -p "${BASE_DIR}/data/events"
sudo systemctl reset-failed edge-recorder.service >/dev/null 2>&1 || true

echo "elapsed_min,wall_time,pid,nrestarts,vmrss_kb,fd_count,threads,cpu_pct,db_rows,ready_events" > "${CSV_PATH}"

START_EPOCH=$(date +%s)
echo "[soak] Starting edge-recorder.service for ${DURATION_MIN} min (interval=${INTERVAL_SEC}s)..."
sudo systemctl start edge-recorder.service
sleep 6

TOTAL_STEPS=$(( (DURATION_MIN * 60) / INTERVAL_SEC ))

sample_once() {
    local step_idx="$1"
    local now_epoch
    now_epoch=$(date +%s)
    local elapsed_min=$(( (now_epoch - START_EPOCH) / 60 ))
    local wall_time
    wall_time=$(date '+%H:%M:%S')
    local pid
    pid=$(systemctl show -p MainPID --value edge-recorder.service 2>/dev/null || echo 0)
    local nrestarts
    nrestarts=$(systemctl show -p NRestarts --value edge-recorder.service 2>/dev/null || echo 0)

    local vmrss_kb=0 fd_count=0 threads=0 cpu_pct="0.0"
    if [ "${pid}" -gt 0 ] && [ -r "/proc/${pid}/status" ]; then
        vmrss_kb=$(awk '/^VmRSS:/{print $2}' "/proc/${pid}/status" 2>/dev/null || echo 0)
        threads=$(awk '/^Threads:/{print $2}' "/proc/${pid}/status" 2>/dev/null || echo 0)
        fd_count=$(ls "/proc/${pid}/fd" 2>/dev/null | wc -l | tr -d ' ')
        cpu_pct=$(ps -p "${pid}" -o %cpu= 2>/dev/null | tr -d ' ' || echo "0.0")
    fi

    local db_rows=0 ready_events=0
    if [ -f "${DB_PATH}" ]; then
        db_rows=$(sqlite3 -cmd ".timeout 3000" "${DB_PATH}" "SELECT COUNT(*) FROM samples;" 2>/dev/null || echo 0)
        ready_events=$(sqlite3 -cmd ".timeout 3000" "${DB_PATH}" "SELECT COUNT(*) FROM events WHERE status='READY';" 2>/dev/null || echo 0)
    fi

    echo "${elapsed_min},${wall_time},${pid},${nrestarts},${vmrss_kb},${fd_count},${threads},${cpu_pct},${db_rows},${ready_events}" >> "${CSV_PATH}"
    echo "[soak step ${step_idx}/${TOTAL_STEPS}] t=${elapsed_min}m pid=${pid} restarts=${nrestarts} VmRSS=${vmrss_kb}kB FD=${fd_count} thr=${threads} cpu=${cpu_pct}% db_rows=${db_rows} events=${ready_events}"
}

sample_once 0
for (( i=1; i<=TOTAL_STEPS; i++ )); do
    sleep "${INTERVAL_SEC}"
    sample_once "${i}"
done

echo "[soak] Target duration reached (${DURATION_MIN}m). Executing graceful systemctl stop..."
sudo systemctl stop edge-recorder.service
sleep 2

FINAL_RESULT=$(systemctl show -p Result --value edge-recorder.service 2>/dev/null || echo "unknown")
FINAL_EXIT=$(systemctl show -p ExecMainStatus --value edge-recorder.service 2>/dev/null || echo "unknown")
FINAL_RESTARTS=$(systemctl show -p NRestarts --value edge-recorder.service 2>/dev/null || echo "0")
END_EPOCH=$(date +%s)
ACTUAL_SEC=$(( END_EPOCH - START_EPOCH ))

{
    echo "=== S12 2-Hour Real-Board Soak Test Summary ==="
    echo "target_duration_min : ${DURATION_MIN}"
    echo "actual_elapsed_sec  : ${ACTUAL_SEC}"
    echo "systemd_result      : ${FINAL_RESULT}"
    echo "systemd_exit_code   : ${FINAL_EXIT}"
    echo "systemd_nrestarts   : ${FINAL_RESTARTS}"
    echo ""
    echo "--- SQLite Sessions ---"
    sqlite3 "${DB_PATH}" "SELECT session_id, accepted_frames, seq_gaps, crc_errors, wraparounds FROM sessions ORDER BY session_id;"
    echo ""
    echo "--- SQLite Total Samples ---"
    sqlite3 "${DB_PATH}" "SELECT COUNT(*) FROM samples;"
    echo ""
    echo "--- SQLite Events ---"
    sqlite3 "${DB_PATH}" "SELECT event_id, reason, status, bundle_path FROM events ORDER BY event_id;"
    echo ""
    echo "--- Metrics CSV (all samples) ---"
    cat "${CSV_PATH}"
    echo ""
    echo "--- Final journalctl Tail ---"
    sudo journalctl -u edge-recorder.service -n 25 --no-pager
} > "${SUMMARY_PATH}"

echo "[soak] DONE! Summary saved to ${SUMMARY_PATH}"
