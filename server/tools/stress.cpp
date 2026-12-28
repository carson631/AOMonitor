#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "ao_protocol.h"

namespace {
std::uint64_t nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec / 1000000);
}
} // namespace

int main(int argc, char **argv) {
    std::string host = "127.0.0.1";
    int port = 9100, devices = 40, rate = 100, duration = 10, baseId = 1, stampZero = 0;
    for (int i = 1; i < argc; ++i) {
        auto take = [&](const char *k) -> std::string {
            const std::string p = std::string(k) + "=";
            if (strncmp(argv[i], p.c_str(), p.size()) == 0) return argv[i] + p.size();
            if (strcmp(argv[i], k) == 0 && i + 1 < argc) return argv[++i];
            return {};
        };
        std::string v;
        v = take("--host");     if (!v.empty()) host = v;
        v = take("--port");     if (!v.empty()) port = std::stoi(v);
        v = take("--devices");  if (!v.empty()) devices = std::stoi(v);
        v = take("--rate");     if (!v.empty()) rate = std::stoi(v);
        v = take("--duration"); if (!v.empty()) duration = std::stoi(v);
        v = take("--base-id");  if (!v.empty()) baseId = std::stoi(v);
        v = take("--ts-zero");  if (!v.empty()) stampZero = std::stoi(v);
        if (strcmp(argv[i], "--help") == 0) {
            std::printf("ao-stress: 多设备 TCP 长连接压测\n"
                        "  --devices 40 --rate 100 --duration 10 --port 9100 "
                        "--base-id 1 [--ts-zero 1]\n");
            return 0;
        }
    }
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> sent{0};
    std::atomic<int> connected{0};
    const std::uint64_t t0 = nowMs();

    std::vector<std::thread> pool;
    for (int d = 0; d < devices; ++d) {
        pool.emplace_back([&, d] {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) return;
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<std::uint16_t>(port));
            inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
            if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
                ::close(fd);
                return;
            }
            connected.fetch_add(1, std::memory_order_relaxed);
            std::uint64_t seq = 0;
            const auto period = std::chrono::microseconds(1000000 / std::max(1, rate));
            auto next = std::chrono::steady_clock::now();
            while (!stop.load(std::memory_order_relaxed)) {
                aop::Frame f;
                f.device_id = static_cast<std::uint32_t>(baseId + d);
                f.seq = seq++;
                f.ts = stampZero ? 0 : nowMs();
                f.ch = 0;
                const double phase = static_cast<double>(d) * 0.35;
                const double wave = 2048.0 + 1500.0 * std::sin((seq * 0.02) + phase);
                const int spike = (seq % 997 == 0) ? 3800 : 0;
                f.val = static_cast<std::uint16_t>(std::max(0, std::min(4095,
                            static_cast<int>(wave) + spike)));
                const auto bytes = aop::encode(f);
                if (::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) !=
                    static_cast<ssize_t>(bytes.size())) {
                    break;
                }
                sent.fetch_add(1, std::memory_order_relaxed);
                next += period;
                std::this_thread::sleep_until(next);
            }
            ::close(fd);
        });
    }

    std::this_thread::sleep_for(std::chrono::seconds(duration));
    stop.store(true, std::memory_order_relaxed);
    const std::uint64_t elapsed = nowMs() - t0;
    for (auto &t : pool) t.join();
    std::printf("[stress] devices=%d connected=%d rate=%dHz/device duration=%llums "
                "sent=%llu effective=%.0f frames/s\n",
                devices, connected.load(), rate, (unsigned long long)elapsed,
                (unsigned long long)sent.load(),
                sent.load() * 1000.0 / std::max<std::uint64_t>(1, elapsed));
    return 0;
}
