#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "db_writer.h"
#include "device_slots.h"
#include "epoll_server.h"
#include "http_api.h"
#include "worker_pool.h"

namespace {
std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop.store(true, std::memory_order_relaxed); }
int envInt(const char *name, int def) {
    const char *v = std::getenv(name);
    if (!v) return def;
    try { return std::stoi(v); } catch (...) { return def; }
}
std::string envStr(const char *name, const std::string &def) {
    const char *v = std::getenv(name);
    return v ? std::string(v) : def;
}
} // namespace

int main(int argc, char **argv) {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGPIPE, SIG_IGN);

    ServerConfig scfg;
    HttpConfig hcfg;
    DbConfig dcfg;
    scfg.listen_port = static_cast<std::uint16_t>(envInt("AO_GW_TCP_PORT", 9100));
    hcfg.port = static_cast<std::uint16_t>(envInt("AO_GW_HTTP_PORT", 8080));
    dcfg.data_dir = envStr("AO_GW_DATA_DIR", "data");
    dcfg.batch_size = envInt("AO_GW_BATCH", 800);
    int workers = envInt("AO_GW_WORKERS", static_cast<int>(std::thread::hardware_concurrency()));

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        std::string v;
        auto take = [&](const char *opt) -> std::string {
            const std::string prefix = std::string(opt) + "=";
            if (a.rfind(prefix, 0) == 0) return a.substr(prefix.size());
            if (a == opt && i + 1 < argc) return argv[++i];
            return {};
        };
        v = take("--tcp-port");   if (!v.empty()) scfg.listen_port = static_cast<std::uint16_t>(std::stoi(v));
        v = take("--http-port");  if (!v.empty()) hcfg.port = static_cast<std::uint16_t>(std::stoi(v));
        v = take("--data-dir");   if (!v.empty()) dcfg.data_dir = v;
        v = take("--workers");    if (!v.empty()) workers = std::stoi(v);
        v = take("--batch");      if (!v.empty()) dcfg.batch_size = std::stoi(v);
        if (a == "--help") {
            std::printf("ao-gateway: epoll TCP 采集网关 + REST/SSE\n"
                        "  --tcp-port N  下位机接入端口（默认 9100）\n"
                        "  --http-port N REST/WebService 端口（默认 8080）\n"
                        "  --data-dir D  SQLite 数据目录（默认 data）\n"
                        "  --workers N   固定线程池大小（默认 CPU 核数）\n"
                        "  --batch N     单事务批量条数（默认 800）\n");
            return 0;
        }
    }
    workers = std::max(1, std::min(workers, 64));
    dcfg.batch_size = std::max(100, std::min(dcfg.batch_size, 1000));

    DeviceTable devices;
    GatewayStats gwStats;
    DbStats dbStats;
    DbWriter db(dcfg, dbStats);
    WorkerPool pool(devices, db, workers);
    EpollServer epollSrv(devices, gwStats, scfg);
    HttpApi http(devices, gwStats, db, dbStats, pool, hcfg);

    pool.setThresholds(static_cast<std::uint16_t>(envInt("AO_GW_HIGH", 3500)),
                       static_cast<std::uint16_t>(envInt("AO_GW_LOW", 500)));
    db.registerQueues(pool.pendingQueues(), pool.spillLogs());

    if (!db.start()) return 1;
    if (!pool.start()) return 1;
    if (!http.start()) return 1;
    if (!epollSrv.start()) return 1;

    std::printf("[ao-gateway] TCP 接入 :%u (epoll ET) | REST :%u | workers %d | "
                "batch %d | data %s\n",
                scfg.listen_port, hcfg.port, workers, dcfg.batch_size,
                dcfg.data_dir.c_str());
    std::printf("[ao-gateway] 27B 帧: magic A5 5B + device_id + seq + ts + ch + val + crc16\n");
    std::fflush(stdout);

    while (!g_stop.load(std::memory_order_relaxed))
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

    epollSrv.stop();
    http.stop();
    pool.stop();
    db.stop();
    std::printf("[ao-gateway] stopped: frames=%llu processed=%llu rows=%llu "
                "bad=%llu drop=%llu spill=%llu\n",
                (unsigned long long)gwStats.frames_received.load(),
                (unsigned long long)pool.processed(),
                (unsigned long long)dbStats.rows_written.load(),
                (unsigned long long)gwStats.bad_frames.load(),
                (unsigned long long)gwStats.queue_dropped.load(),
                (unsigned long long)dbStats.spill_records.load());
    return 0;
}
