#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ao_protocol.h"
#include "device_slots.h"

struct GatewayStats {
    std::atomic<std::uint64_t> connections_total{0};
    std::atomic<int>           connections_active{0};
    std::atomic<std::uint64_t> bytes_received{0};
    std::atomic<std::uint64_t> frames_received{0};
    std::atomic<std::uint64_t> bad_frames{0};
    std::atomic<std::uint64_t> queue_dropped{0};
    std::atomic<std::uint64_t> seq_lost{0};
    std::atomic<std::uint64_t> seq_ooo{0};
    std::atomic<std::uint64_t> seq_dup{0};
    std::atomic<std::uint64_t> started_ms{0};
};

struct ServerConfig {
    std::uint16_t listen_port = 9100;
    int           max_connections = 256;
    int           idle_timeout_ms = 120000;
    int           epoll_batch = 128;
};

// ============================================================================
// 第一层 + 第二层：epoll ET 连接管理 + 接收/打时标/分发
//
// 单线程事件循环：
//   listen fd 非阻塞 + EPOLLET，accept 到 EAGAIN；
//   每连接非阻塞 + EPOLLET，read 到 EAGAIN；
//   按 27B 定长帧切帧（magic 重同步 + CRC 隔离坏帧）→ 首样本定序号基准 →
//   进该 device_id 的定容环形队列。
//
// 这一层不解析业务值、不查库、不做告警判定、不碰 SQLite，只做「收→校验→打时标→入队」。
// 队列满时丢最老并计数，绝不阻塞 epoll 线程。
// ============================================================================
class EpollServer {
public:
    EpollServer(DeviceTable &devices, GatewayStats &stats, const ServerConfig &cfg);
    ~EpollServer();

    bool start();
    void stop();
    bool running() const { return m_running.load(std::memory_order_acquire); }

private:
    struct Conn {
        int fd = -1;
        aop::Framer framer;
        std::uint64_t last_active_ms = 0;
        std::vector<std::uint32_t> devices;
    };

    void run();
    void acceptAll();
    void readConn(Conn &c);
    void closeConn(int fd);
    void sweepIdle(std::uint64_t now);

    DeviceTable &m_devices;
    GatewayStats &m_stats;
    ServerConfig m_cfg;
    std::atomic<bool> m_running{false};
    std::thread m_thread;
    int m_epfd = -1;
    int m_listenfd = -1;
    int m_wakefd = -1;
    std::vector<std::unique_ptr<Conn>> m_conns;
};

std::uint64_t nowMs();
