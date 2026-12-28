#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../ao_protocol.h"
#include "../db_writer.h"
#include "../device_slots.h"
#include "../epoll_server.h"
#include "../http_api.h"
#include "../worker_pool.h"

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while(0)

namespace {
int freePort() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a));
    socklen_t len = sizeof(a);
    ::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len);
    int port = ntohs(a.sin_port);
    ::close(fd);
    return port;
}
std::string httpGet(int port, const std::string &path) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0) {
        ::close(fd);
        return {};
    }
    const std::string req = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n"
                            "Connection: close\r\n\r\n";
    ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    const auto pos = out.find("\r\n\r\n");
    return pos == std::string::npos ? out : out.substr(pos + 4);
}
int connectTcp(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}
void testFrameAndFramer() {
    aop::Frame f{7, 42, 123456, 2, 2048};
    auto bytes = aop::encode(f);
    CHECK(bytes.size() == 27);
    aop::Frame out{};
    CHECK(aop::decode(bytes.data(), bytes.size(), &out));
    CHECK(out.device_id == 7 && out.seq == 42 && out.ts == 123456 &&
           out.ch == 2 && out.val == 2048);
    bytes[24] ^= 0x01;  // 破坏 CRC
    CHECK(!aop::decode(bytes.data(), bytes.size(), &out));

    // 垃圾前缀 + 半帧 + 坏 CRC 帧 + 好帧，分两次喂
    auto good = aop::encode(f);
    std::vector<std::uint8_t> stream = {0x11, 0x22, 0xA5, 0x00};
    auto bad = good; bad[10] ^= 0xFF;
    stream.insert(stream.end(), bad.begin(), bad.end());
    stream.insert(stream.end(), good.begin(), good.end());
    aop::Framer fr;
    int got = 0; std::uint64_t badCnt = 0;
    const std::size_t half = stream.size() / 2;
    fr.feed(stream.data(), half, [&](const aop::Frame &x) { CHECK(x.device_id == 7); ++got; }, &badCnt);
    fr.feed(stream.data() + half, stream.size() - half,
            [&](const aop::Frame &x) { CHECK(x.seq == 42); ++got; }, &badCnt);
    CHECK(got == 1 && badCnt == 1);
    std::printf("PASS frameAndFramer\n");
}
void testRing() {
    BoundedRing<int> q(4);
    CHECK(q.capacity() == 4);
    for (int i = 1; i <= 6; ++i) q.push(i, true);
    CHECK(q.dropped() == 2);
    int v;
    for (int e = 3; e <= 6; ++e) { CHECK(q.pop(&v)); CHECK(v == e); }
    CHECK(!q.pop(&v));

    BoundedRing<int> q2(4);
    for (int i = 1; i <= 6; ++i) q2.push(i, false);
    CHECK(q2.dropped() == 2);
    for (int e = 1; e <= 4; ++e) { CHECK(q2.pop(&v)); CHECK(v == e); }

    // 并发 SPSC
    BoundedRing<int> q3(1024);
    std::atomic<bool> done{false};
    std::thread prod([&] {
        for (int i = 0; i < 200000; ++i) while (!q3.push(i, false)) {}
        done.store(true, std::memory_order_release);
    });
    int expect = 0;
    while (!done.load(std::memory_order_acquire) || q3.size() > 0) {
        if (q3.pop(&v)) { CHECK(v == expect++); }
    }
    prod.join();
    CHECK(expect == 200000);
    std::printf("PASS ring (drop-oldest / drop-new / 200k SPSC)\n");
}
void testDeviceSeq() {
    DeviceTable t;
    auto *s = t.findOrCreate(9, 3);
    CHECK(s && s->device_id == 9);
    CHECK(checkSeq(s, 100) == SeqVerdict::InOrder);
    CHECK(checkSeq(s, 101) == SeqVerdict::InOrder);
    CHECK(checkSeq(s, 103) == SeqVerdict::Lost);
    CHECK(checkSeq(s, 103) == SeqVerdict::Duplicate);
    CHECK(checkSeq(s, 102) == SeqVerdict::OutOfOrder);
    CHECK(s->lost == 1 && s->dup == 1 && s->ooo == 1);
    t.offline(9);
    CHECK(s->owner_fd == -1);
    std::printf("PASS deviceTableAndSeq\n");
}
void testSpill() {
    char tmpl[] = "/tmp/ao_spill_XXXXXX";
    const char *dir = mkdtemp(tmpl);
    SpillLog log(dir, 0);
    for (int i = 0; i < 5; ++i) {
        Sample s; s.device_id = 3; s.ts = 1000 + i; s.seq = i; s.val = 100 + i;
        CHECK(log.append(s));
    }
    const std::string snap = log.rotate();
    CHECK(!snap.empty());
    int n = 0;
    SpillLog::replay(snap, [&](const Sample &s) {
        CHECK(s.device_id == 3 && s.val == 100 + n);
        ++n;
    });
    CHECK(n == 5);
    SpillLog::remove(snap);
    std::printf("PASS spillLog\n");
}
void testEndToEnd() {
    const int tcpPort = freePort(), httpPort = freePort();
    const std::string dir = "/tmp/ao_gw_test_" + std::to_string(tcpPort);
    DeviceTable devices;
    GatewayStats gw;
    DbStats dbStats;
    DbConfig dc; dc.data_dir = dir; dc.batch_size = 100; dc.spill_high_water = 4096;
    DbWriter db(dc, dbStats);
    WorkerPool pool(devices, db, 2);
    ServerConfig sc; sc.listen_port = static_cast<std::uint16_t>(tcpPort);
    HttpConfig hc; hc.port = static_cast<std::uint16_t>(httpPort);
    EpollServer ep(devices, gw, sc);
    HttpApi api(devices, gw, db, dbStats, pool, hc);

    pool.setThresholds(3000, 500);
    db.registerQueues(pool.pendingQueues(), pool.spillLogs());
    CHECK(db.start() && pool.start() && api.start() && ep.start());

    // 6 台设备长连接，每台 50 帧，其中 1 帧高于阈值触发告警
    const int N = 6, PER = 50;
    std::vector<std::thread> clients;
    for (int d = 0; d < N; ++d) {
        clients.emplace_back([&, d] {
            const int fd = connectTcp(tcpPort);
            CHECK(fd >= 0);
            for (int k = 0; k < PER; ++k) {
                aop::Frame f;
                f.device_id = static_cast<std::uint32_t>(100 + d);
                f.seq = static_cast<std::uint64_t>(k);
                f.ts = nowMs();
                f.val = (k == 20) ? 3900 : static_cast<std::uint16_t>(1000 + d * 10);
                const auto b = aop::encode(f);
                CHECK(::send(fd, b.data(), b.size(), MSG_NOSIGNAL) == 27);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            ::close(fd);
        });
    }
    for (auto &t : clients) t.join();

    // 等待全部落库（最多 6 秒）
    const std::uint64_t t0 = nowMs();
    while (dbStats.rows_written.load() < N * PER && nowMs() - t0 < 6000)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(dbStats.rows_written.load() == N * PER);
    CHECK(gw.frames_received.load() == N * PER);
    CHECK(pool.processed() == N * PER);
    CHECK(pool.alerts() >= N);

    const std::string status = httpGet(httpPort, "/api/status");
    CHECK(status.find("\"devices\":[") != std::string::npos);
    CHECK(status.find("\"id\":100") != std::string::npos);
    CHECK(status.find("\"rows\":" + std::to_string(N * PER)) != std::string::npos);
    const std::string hist = httpGet(httpPort, "/api/history?device_id=100&limit=100");
    CHECK(hist.find("\"count\":50") != std::string::npos);
    const std::string alerts = httpGet(httpPort, "/api/alerts?device_id=100");
    CHECK(alerts.find("\"rule\":\"HIGH\"") != std::string::npos);
    const std::string home = httpGet(httpPort, "/");
    CHECK(home.find("EventSource") != std::string::npos);

    ep.stop();
    api.stop();
    pool.stop();
    db.stop();

    std::printf("PASS endToEnd (6 devices x 50 frames, REST status/history/alerts/SSE page)\n");
}
} // namespace

int main() {
    testFrameAndFramer();
    testRing();
    testDeviceSeq();
    testSpill();
    testEndToEnd();
    std::printf("ALL GATEWAY TESTS PASSED\n");
    return 0;
}
