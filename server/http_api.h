#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "db_writer.h"
#include "device_slots.h"
#include "epoll_server.h"
#include "worker_pool.h"

struct HttpConfig {
    std::uint16_t port = 8080;
    int max_connections = 128;
};

// ============================================================================
// 第四层：对上 REST/WebService（epoll ET，独立线程，不碰采集线程）
//
//   GET  /api/status    纯原子缓存，不查库：连接/设备/吞吐/队列/入库统计
//   GET  /api/history   device_id + from/to + limit → 按天分库 + (device_id,ts) 索引
//   GET  /api/alerts    告警记录
//   GET  /api/stream    SSE 实时流，给 B/S 网页端与 AOMonitor GUI 消费
//   POST /api/config    body: high=3500&low=500，热更新告警阈值
//   GET  /              内置 B/S 监控页（HTML + Canvas + EventSource）
// ============================================================================
class HttpApi {
public:
    HttpApi(DeviceTable &devices, GatewayStats &gwStats, DbWriter &db,
            DbStats &dbStats, WorkerPool &workers, const HttpConfig &cfg);
    ~HttpApi();
    bool start();
    void stop();
    bool running() const { return m_running.load(std::memory_order_acquire); }

private:
    struct Conn {
        int fd = -1;
        std::string in;
        std::string out;
        std::size_t outOff = 0;
        bool sse = false;
        std::uint64_t lastActive = 0;
    };

    void run();
    void acceptAll();
    void handleRequest(Conn &c);
    void pumpOut(Conn &c);
    void closeConn(int fd);
    void pollSse(std::uint64_t now);

    std::string apiStatus() const;
    std::string apiHistory(const std::unordered_map<std::string, std::string> &q) const;
    std::string apiAlerts(const std::unordered_map<std::string, std::string> &q) const;
    std::string dashboardHtml() const;

    DeviceTable &m_devices;
    GatewayStats &m_gw;
    DbWriter &m_db;
    DbStats &m_dbStats;
    WorkerPool &m_workers;
    HttpConfig m_cfg;
    std::atomic<bool> m_running{false};
    std::thread m_thread;
    int m_epfd = -1, m_listenfd = -1, m_wakefd = -1;
    std::vector<Conn> m_conns;
    std::uint64_t m_lastSse = 0;
};
