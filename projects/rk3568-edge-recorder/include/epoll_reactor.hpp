#pragma once

#include <cstdint>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

namespace edge {

struct TcpConn {
    int fd = -1;
    int file_fd = -1;              // 当前导出事件包 fd（支持 sendfile 零拷贝）
    off_t send_offset = 0;         // 断点续传当前偏移
    size_t remaining_bytes = 0;
    int64_t last_active_ms = 0;    // 单调时钟最后活跃时间
    std::string recv_buf;
    std::string send_hdr_buf;      // 响应头发送缓冲
    size_t send_hdr_off = 0;
    bool epollout_armed = false;
};

struct TimerEntry {
    int64_t expire_ms = 0;
    int fd = -1;
    bool operator>(const TimerEntry& rhs) const { return expire_ms > rhs.expire_ms; }
};

// 单 Reactor + 非阻塞 Socket + epoll (ET) + 小根堆空闲超时定时器 + signalfd 优雅停机
class EpollReactor {
public:
    EpollReactor(uint16_t listen_port, std::string export_dir,
                 size_t max_conns = 32, int64_t idle_timeout_ms = 30000);
    ~EpollReactor();

    bool init();
    void run();   // 主事件循环，收到 SIGINT/SIGTERM (via signalfd) 后安全退出
    void stop();

private:
    bool set_nonblocking(int fd);
    bool mod_epoll(int fd, uint32_t events);
    void handle_accept();
    void handle_read(TcpConn& conn);
    void handle_write(TcpConn& conn);
    void close_conn(int fd);
    int  compute_next_timeout_ms();
    void sweep_expired_conns();

    uint16_t listen_port_;
    std::string export_dir_;
    size_t max_conns_;
    int64_t idle_timeout_ms_;

    int epfd_ = -1;
    int listen_fd_ = -1;
    int sig_fd_ = -1;
    bool running_ = false;

    std::unordered_map<int, TcpConn> conns_;
    std::priority_queue<TimerEntry, std::vector<TimerEntry>, std::greater<TimerEntry>> timers_;
};

}  // namespace edge
