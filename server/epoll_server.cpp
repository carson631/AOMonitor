#include "epoll_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>

std::uint64_t nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec / 1000000);
}

EpollServer::EpollServer(DeviceTable &devices, GatewayStats &stats,
                         const ServerConfig &cfg)
    : m_devices(devices), m_stats(stats), m_cfg(cfg) {}

EpollServer::~EpollServer() { stop(); }

bool EpollServer::start() {
    if (m_running.load(std::memory_order_acquire)) return false;

    m_epfd = epoll_create1(EPOLL_CLOEXEC);
    m_wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    m_listenfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (m_epfd < 0 || m_wakefd < 0 || m_listenfd < 0) {
        std::fprintf(stderr, "[epoll] socket/epoll create failed: %s\n", std::strerror(errno));
        return false;
    }
    int one = 1;
    setsockopt(m_listenfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(m_cfg.listen_port);
    if (::bind(m_listenfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr, "[epoll] bind :%u failed: %s\n", m_cfg.listen_port,
                     std::strerror(errno));
        return false;
    }
    if (::listen(m_listenfd, 1024) < 0) {
        std::fprintf(stderr, "[epoll] listen failed: %s\n", std::strerror(errno));
        return false;
    }

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = m_listenfd;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_listenfd, &ev) < 0) return false;
    ev.data.fd = m_wakefd;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_wakefd, &ev) < 0) return false;

    m_stats.started_ms.store(nowMs(), std::memory_order_relaxed);
    m_running.store(true, std::memory_order_release);
    m_thread = std::thread([this] { run(); });
    return true;
}

void EpollServer::stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) return;
    std::uint64_t one = 1;
    ssize_t ignored = ::write(m_wakefd, &one, sizeof(one)); (void)ignored;
    if (m_thread.joinable()) m_thread.join();
    if (m_listenfd >= 0) { ::close(m_listenfd); m_listenfd = -1; }
    if (m_wakefd >= 0)   { ::close(m_wakefd); m_wakefd = -1; }
    if (m_epfd >= 0)     { ::close(m_epfd); m_epfd = -1; }
}

void EpollServer::run() {
    std::vector<epoll_event> events(m_cfg.epoll_batch);
    std::uint64_t lastSweep = nowMs();

    while (m_running.load(std::memory_order_relaxed)) {
        const int n = epoll_wait(m_epfd, events.data(), int(events.size()), 250);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;
            if (fd == m_wakefd) {
                std::uint64_t v;
                ssize_t ignored = ::read(m_wakefd, &v, sizeof(v)); (void)ignored;
                continue;
            }
            if (fd == m_listenfd) {
                acceptAll();
                continue;
            }
            if (events[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                closeConn(fd);
                continue;
            }
            if (events[i].events & EPOLLIN) {
                if (static_cast<std::size_t>(fd) < m_conns.size() && m_conns[fd])
                    readConn(*m_conns[fd]);
            }
        }
        const std::uint64_t now = nowMs();
        if (now - lastSweep >= 1000) {
            sweepIdle(now);
            lastSweep = now;
        }
    }
}

void EpollServer::acceptAll() {
    for (;;) {
        sockaddr_in peer{};
        socklen_t len = sizeof(peer);
        const int fd = ::accept4(m_listenfd, reinterpret_cast<sockaddr *>(&peer),
                                 &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }
        if (m_stats.connections_active.load(std::memory_order_relaxed) >=
            m_cfg.max_connections) {
            ::close(fd);
            continue;
        }
        if (static_cast<std::size_t>(fd) >= m_conns.size())
            m_conns.resize(static_cast<std::size_t>(fd) + 1);
        auto c = std::make_unique<Conn>();
        c->fd = fd;
        c->last_active_ms = nowMs();
        m_conns[fd] = std::move(c);

        epoll_event ev{};
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        ev.data.fd = fd;
        if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
            closeConn(fd);
            continue;
        }
        m_stats.connections_total.fetch_add(1, std::memory_order_relaxed);
        m_stats.connections_active.fetch_add(1, std::memory_order_relaxed);
    }
}

void EpollServer::readConn(Conn &c) {
    std::uint8_t buf[8192];
    const std::uint64_t recvTs = nowMs();
    for (;;) {
        const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c.last_active_ms = recvTs;
            m_stats.bytes_received.fetch_add(static_cast<std::uint64_t>(n),
                                             std::memory_order_relaxed);
            std::uint64_t badHere = 0;
            c.framer.feed(
                buf, static_cast<std::size_t>(n),
                [&](const aop::Frame &f) {
                    m_stats.frames_received.fetch_add(1, std::memory_order_relaxed);
                    DeviceSlot *slot = m_devices.findOrCreate(f.device_id, c.fd);
                    if (!slot) return;
                    if (std::find(c.devices.begin(), c.devices.end(), f.device_id) ==
                        c.devices.end())
                        c.devices.push_back(f.device_id);

                    switch (checkSeq(slot, f.seq)) {
                    case SeqVerdict::Lost:
                        m_stats.seq_lost.fetch_add(1, std::memory_order_relaxed);
                        break;
                    case SeqVerdict::OutOfOrder:
                        m_stats.seq_ooo.fetch_add(1, std::memory_order_relaxed);
                        break;
                    case SeqVerdict::Duplicate:
                        m_stats.seq_dup.fetch_add(1, std::memory_order_relaxed);
                        return;
                    default:
                        break;
                    }
                    slot->frames.fetch_add(1, std::memory_order_relaxed);

                    aop::Frame stamped = f;
                    if (stamped.ts == 0) stamped.ts = recvTs;  // 收端统一打时标
                    if (!slot->queue->push(stamped, true)) {
                        m_stats.queue_dropped.fetch_add(1, std::memory_order_relaxed);
                    }
                },
                &badHere);
            if (badHere) {
                m_stats.bad_frames.fetch_add(badHere, std::memory_order_relaxed);
            }
            continue;
        }
        if (n == 0) { closeConn(c.fd); return; }
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // ET：读到 EAGAIN 为止
        if (errno == EINTR) continue;
        closeConn(c.fd);
        return;
    }
}

void EpollServer::closeConn(int fd) {
    if (static_cast<std::size_t>(fd) >= m_conns.size() || !m_conns[fd]) return;
    Conn &c = *m_conns[fd];
    for (std::uint32_t id : c.devices) m_devices.offline(id);
    epoll_ctl(m_epfd, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    m_conns[fd].reset();
    m_stats.connections_active.fetch_sub(1, std::memory_order_relaxed);
}

void EpollServer::sweepIdle(std::uint64_t now) {
    if (m_cfg.idle_timeout_ms <= 0) return;
    for (std::size_t fd = 0; fd < m_conns.size(); ++fd) {
        if (m_conns[fd] && now - m_conns[fd]->last_active_ms >
                               static_cast<std::uint64_t>(m_cfg.idle_timeout_ms))
            closeConn(static_cast<int>(fd));
    }
}
