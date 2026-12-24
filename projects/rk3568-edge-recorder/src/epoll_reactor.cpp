#include "epoll_reactor.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace edge {

namespace {
int64_t now_mono_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

constexpr size_t kPerTurnSendQuota = 64 * 1024;  // 单轮发送配额 64KiB，防止大文件饿死其他连接
}  // namespace

EpollReactor::EpollReactor(uint16_t listen_port, std::string export_dir,
                           size_t max_conns, int64_t idle_timeout_ms)
    : listen_port_(listen_port),
      export_dir_(std::move(export_dir)),
      max_conns_(max_conns),
      idle_timeout_ms_(idle_timeout_ms) {}

EpollReactor::~EpollReactor() {
    for (auto& kv : conns_) {
        if (kv.second.file_fd >= 0) ::close(kv.second.file_fd);
        ::close(kv.first);
    }
    conns_.clear();
    if (sig_fd_ >= 0) ::close(sig_fd_);
    if (listen_fd_ >= 0) ::close(listen_fd_);
    if (epfd_ >= 0) ::close(epfd_);
}

bool EpollReactor::set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool EpollReactor::mod_epoll(int fd, uint32_t events) {
    struct epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    return ::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

bool EpollReactor::init() {
    // 1. 屏蔽 SIGPIPE（防向断连客户端写数据时进程被杀），通过 signalfd 统一接管 SIGINT/SIGTERM
    ::signal(SIGPIPE, SIG_IGN);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) return false;

    sig_fd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd_ < 0) return false;

    // 2. 创建监听 Socket 并开启 SO_REUSEADDR（允许快速重启绑定 TIME_WAIT 端口）
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) return false;
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(listen_port_);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
    if (::listen(listen_fd_, 64) != 0) return false;

    // 3. 创建 epoll 实例并注册 listen_fd (ET) 与 sig_fd
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) return false;

    auto add_fd = [this](int fd, uint32_t events) {
        struct epoll_event ev {};
        ev.events = events;
        ev.data.fd = fd;
        return ::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0;
    };
    return add_fd(listen_fd_, EPOLLIN | EPOLLET) && add_fd(sig_fd_, EPOLLIN);
}

void EpollReactor::run() {
    running_ = true;
    struct epoll_event events[64];

    while (running_) {
        int timeout_ms = compute_next_timeout_ms();
        int n = ::epoll_wait(epfd_, events, 64, timeout_ms);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == sig_fd_) {
                struct signalfd_siginfo si {};
                (void)::read(sig_fd_, &si, sizeof(si));
                std::fprintf(stderr, "[reactor] received signal %u, shutting down cleanly...\n", si.ssi_signo);
                running_ = false;
                break;
            }
            if (fd == listen_fd_) {
                handle_accept();
                continue;
            }
            auto it = conns_.find(fd);
            if (it == conns_.end()) continue;

            if (ev & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                close_conn(fd);
                continue;
            }
            if (ev & EPOLLIN) {
                handle_read(it->second);
            }
            // handle_read 可能关闭连接，需要重新确认
            it = conns_.find(fd);
            if (it != conns_.end() && (ev & EPOLLOUT)) {
                handle_write(it->second);
            }
        }
        sweep_expired_conns();
    }
}

void EpollReactor::stop() { running_ = false; }

void EpollReactor::handle_accept() {
    // ET 模式必须循环 accept 直到 EAGAIN
    while (true) {
        sockaddr_in cli {};
        socklen_t len = sizeof(cli);
        int cfd = ::accept4(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &len,
                            SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            break;
        }
        if (conns_.size() >= max_conns_) {
            ::close(cfd);  // 超出最大连接数保护，防 FD 耗尽
            continue;
        }

        struct epoll_event ev {};
        ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
        ev.data.fd = cfd;
        if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, cfd, &ev) != 0) {
            ::close(cfd);
            continue;
        }

        TcpConn conn;
        conn.fd = cfd;
        conn.last_active_ms = now_mono_ms();
        conns_.emplace(cfd, std::move(conn));
        timers_.push({now_mono_ms() + idle_timeout_ms_, cfd});
    }
}

void EpollReactor::handle_read(TcpConn& conn) {
    char buf[4096];
    // ET 模式必须循环 read 直到返回 EAGAIN
    while (true) {
        ssize_t n = ::read(conn.fd, buf, sizeof(buf));
        if (n > 0) {
            conn.last_active_ms = now_mono_ms();
            conn.recv_buf.append(buf, static_cast<size_t>(n));
            if (conn.recv_buf.size() > 8192) {  // 请求行超限防 OOM
                close_conn(conn.fd);
                return;
            }
        } else if (n == 0) {
            close_conn(conn.fd);
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_conn(conn.fd);
            return;
        }
    }

    // TODO(第4周冲刺): 按 '\n' 解析 RK1 META / GET <file_id> <offset> <prefix_sha256>
    // 校验通过后打开只读事件包 fd，设置 send_offset / remaining_bytes / send_hdr_buf，并调用 handle_write(conn)
}

void EpollReactor::handle_write(TcpConn& conn) {
    size_t sent_this_turn = 0;

    // 1. 先发送协议响应头
    while (conn.send_hdr_off < conn.send_hdr_buf.size()) {
        ssize_t n = ::write(conn.fd, conn.send_hdr_buf.data() + conn.send_hdr_off,
                            conn.send_hdr_buf.size() - conn.send_hdr_off);
        if (n > 0) {
            conn.send_hdr_off += static_cast<size_t>(n);
            conn.last_active_ms = now_mono_ms();
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!conn.epollout_armed) {
                mod_epoll(conn.fd, EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
                conn.epollout_armed = true;
            }
            return;
        } else {
            close_conn(conn.fd);
            return;
        }
    }

    // 2. 再用 sendfile 零拷贝发送事件包正文（受单轮 64KiB 配额流控保护）
    while (conn.file_fd >= 0 && conn.remaining_bytes > 0 && sent_this_turn < kPerTurnSendQuota) {
        size_t chunk = std::min(conn.remaining_bytes, kPerTurnSendQuota - sent_this_turn);
        ssize_t n = ::sendfile(conn.fd, conn.file_fd, &conn.send_offset, chunk);
        if (n > 0) {
            conn.remaining_bytes -= static_cast<size_t>(n);
            sent_this_turn += static_cast<size_t>(n);
            conn.last_active_ms = now_mono_ms();
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!conn.epollout_armed) {
                mod_epoll(conn.fd, EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
                conn.epollout_armed = true;
            }
            return;
        } else {
            close_conn(conn.fd);
            return;
        }
    }

    // 3. 若本轮配额用完仍有剩余字节，保持 EPOLLOUT；若彻底发完立刻撤销 EPOLLOUT 防止 busy-loop
    if (conn.remaining_bytes > 0) {
        if (!conn.epollout_armed) {
            mod_epoll(conn.fd, EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
            conn.epollout_armed = true;
        }
    } else {
        if (conn.file_fd >= 0) {
            ::close(conn.file_fd);
            conn.file_fd = -1;
        }
        if (conn.epollout_armed) {
            mod_epoll(conn.fd, EPOLLIN | EPOLLET | EPOLLRDHUP);
            conn.epollout_armed = false;
        }
    }
}

void EpollReactor::close_conn(int fd) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
    if (it->second.file_fd >= 0) ::close(it->second.file_fd);
    ::close(fd);
    conns_.erase(it);
}

int EpollReactor::compute_next_timeout_ms() {
    const int64_t now = now_mono_ms();
    while (!timers_.empty()) {
        const auto& top = timers_.top();
        auto it = conns_.find(top.fd);
        if (it == conns_.end()) {
            timers_.pop();
            continue;
        }
        int64_t real_expire = it->second.last_active_ms + idle_timeout_ms_;
        if (real_expire > top.expire_ms) {
            // 连接曾活跃过：延迟更新推回小根堆（Lazy Deletion）
            int fd = top.fd;
            timers_.pop();
            timers_.push({real_expire, fd});
            continue;
        }
        int64_t diff = real_expire - now;
        return diff <= 0 ? 0 : static_cast<int>(std::min<int64_t>(diff, 5000));
    }
    return 1000;
}

void EpollReactor::sweep_expired_conns() {
    const int64_t now = now_mono_ms();
    while (!timers_.empty()) {
        const auto top = timers_.top();
        auto it = conns_.find(top.fd);
        if (it == conns_.end()) {
            timers_.pop();
            continue;
        }
        int64_t real_expire = it->second.last_active_ms + idle_timeout_ms_;
        if (real_expire > now) {
            if (real_expire > top.expire_ms) {
                timers_.pop();
                timers_.push({real_expire, top.fd});
            }
            break;
        }
        timers_.pop();
        close_conn(top.fd);
    }
}

}  // namespace edge
