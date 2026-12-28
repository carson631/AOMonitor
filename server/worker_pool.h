#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "db_writer.h"
#include "device_slots.h"

// ============================================================================
// 第三层：固定大小线程池（按 CPU 核数），按 device_id 分片消费
//
// 分片规则 worker = slot_index % workerCount：
//   一个设备的队列、告警冷却计时、last_val/last_ts 永远只被同一个 worker 碰，
//   业务侧完全消灭共享，不需要互斥锁。
// 解析/告警后的 Sample 进本 worker 私有的 pending 队列，由 DB 写线程批量落库；
// pending 满则落本地 spill 文件，不阻塞 worker 和 RX 线程。
// ============================================================================
class WorkerPool {
public:
    static constexpr std::size_t kPendingCap = 16384;
    static constexpr std::size_t kLiveCap = 8192;

    WorkerPool(DeviceTable &devices, DbWriter &db, int workerCount);
    ~WorkerPool();

    bool start();
    void stop();
    int workerCount() const { return m_workers; }

    void setThresholds(std::uint16_t high, std::uint16_t low) {
        m_high.store(high, std::memory_order_relaxed);
        m_low.store(low, std::memory_order_relaxed);
    }
    std::uint16_t high() const { return m_high.load(std::memory_order_relaxed); }
    std::uint16_t low() const { return m_low.load(std::memory_order_relaxed); }
    void setAlertEnabled(bool on) { m_alertOn.store(on, std::memory_order_relaxed); }

    std::uint64_t processed() const { return m_processed.load(std::memory_order_relaxed); }
    std::uint64_t alerts() const { return m_alerts.load(std::memory_order_relaxed); }
    std::uint64_t spillCount() const { return m_spills.load(std::memory_order_relaxed); }
    std::size_t pendingApprox() const;

    BoundedRing<Sample> &liveStream() { return m_live; }
    std::vector<BoundedRing<Sample> *> pendingQueues() {
        std::vector<BoundedRing<Sample> *> qs;
        for (int i = 0; i < m_workers; ++i) qs.push_back(&m_pool[static_cast<std::size_t>(i)].pending);
        return qs;
    }
    std::vector<SpillLog *> spillLogs() {
        std::vector<SpillLog *> ss;
        for (int i = 0; i < m_workers; ++i) ss.push_back(&m_pool[static_cast<std::size_t>(i)].spill);
        return ss;
    }

private:
    struct Worker {
        int index = 0;
        BoundedRing<Sample> pending{kPendingCap};
        SpillLog spill;
        std::thread thread;
        std::uint64_t lastAlertMs[DeviceTable::kMaxDevices]{};
    };

    void run(Worker &w);
    void consume(Worker &w, std::size_t idx, const aop::Frame &f,
                 std::uint16_t high, std::uint16_t low, bool alertOn);

    DeviceTable &m_devices;
    DbWriter &m_db;
    int m_workers;
    std::atomic<bool> m_running{false};
    std::atomic<std::uint16_t> m_high{3500};
    std::atomic<std::uint16_t> m_low{500};
    std::atomic<bool> m_alertOn{true};
    std::atomic<std::uint64_t> m_processed{0};
    std::atomic<std::uint64_t> m_alerts{0};
    std::atomic<std::uint64_t> m_spills{0};
    std::unique_ptr<Worker[]> m_pool;
    BoundedRing<Sample> m_live{kLiveCap};
};
