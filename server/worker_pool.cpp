#include "worker_pool.h"
#include "epoll_server.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

WorkerPool::WorkerPool(DeviceTable &devices, DbWriter &db, int workerCount)
    : m_devices(devices), m_db(db), m_workers(std::max(1, workerCount)),
      m_pool(std::make_unique<Worker[]>(static_cast<std::size_t>(m_workers))) {
    for (int i = 0; i < m_workers; ++i) {
        m_pool[static_cast<std::size_t>(i)].index = i;
        m_pool[static_cast<std::size_t>(i)].spill.open(m_db.config().data_dir, i);
    }
}

WorkerPool::~WorkerPool() { stop(); }

bool WorkerPool::start() {
    if (m_running.load(std::memory_order_acquire)) return false;
    m_running.store(true, std::memory_order_release);
    for (int i = 0; i < m_workers; ++i) {
        Worker &w = m_pool[static_cast<std::size_t>(i)];
        w.thread = std::thread([this, &w] { run(w); });
    }
    return true;
}

void WorkerPool::stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) return;
    const std::uint16_t high = m_high.load(std::memory_order_relaxed);
    const std::uint16_t low = m_low.load(std::memory_order_relaxed);
    const bool alertOn = m_alertOn.load(std::memory_order_relaxed);
    for (int i = 0; i < m_workers; ++i) {
        Worker &w = m_pool[static_cast<std::size_t>(i)];
        if (w.thread.joinable()) w.thread.join();
        // worker 线程已退出，但设备队列里可能还剩 epoll 线程停前推入的最后几帧。
        // 把本分片的设备队列抽干进 w.pending，否则停机瞬间这几帧会静默丢失
        // （实测 frames=357201 / processed=357197，差的就是这 4 帧）。
        for (std::size_t idx = static_cast<std::size_t>(w.index);
             idx < m_devices.size(); idx += static_cast<std::size_t>(m_workers)) {
            DeviceSlot *slot = m_devices.slot(idx);
            if (slot->device_id.load(std::memory_order_relaxed) == 0) continue;
            aop::Frame f;
            while (slot->queue->pop(&f))
                consume(w, idx, f, high, low, alertOn);
        }
        // 退出前把私有队列中的残留样本直接落库（不能回塞原队列）
        m_db.drainAndCommit(w.pending);
    }
}

std::size_t WorkerPool::pendingApprox() const {
    std::size_t total = 0;
    for (int i = 0; i < m_workers; ++i)
        total += m_pool[static_cast<std::size_t>(i)].pending.size();
    return total;
}

void WorkerPool::run(Worker &w) {
    bool idle = true;
    const std::uint16_t high = m_high.load(std::memory_order_relaxed);
    const std::uint16_t low = m_low.load(std::memory_order_relaxed);
    const bool alertOn = m_alertOn.load(std::memory_order_relaxed);

    while (m_running.load(std::memory_order_relaxed)) {
        bool did = false;
        for (std::size_t idx = static_cast<std::size_t>(w.index);
             idx < m_devices.size(); idx += static_cast<std::size_t>(m_workers)) {
            DeviceSlot *slot = m_devices.slot(idx);
            if (slot->device_id.load(std::memory_order_relaxed) == 0) continue;

            // 每槽每轮最多取 64 条，避免一个热设备饿死同分片的其它设备
            for (int k = 0; k < 64; ++k) {
                aop::Frame f;
                if (!slot->queue->pop(&f)) break;
                did = true;
                consume(w, idx, f, high, low, alertOn);
            }
        }
        if (did) {
            idle = false;
        } else {
            if (!idle) {
                idle = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
        }
    }
}

void WorkerPool::consume(Worker &w, std::size_t idx, const aop::Frame &f,
                         std::uint16_t high, std::uint16_t low, bool alertOn) {
    DeviceSlot *slot = m_devices.slot(idx);
    Sample sample;
    sample.device_id = f.device_id;
    sample.ts = f.ts;
    sample.seq = f.seq;
    sample.val = std::min<std::uint16_t>(f.val, 4095);
    sample.ch = f.ch;
    sample.alert = 0;

    slot->last_ts.store(f.ts, std::memory_order_relaxed);
    slot->last_val.store(sample.val, std::memory_order_relaxed);

    if (alertOn) {
        const bool hi = sample.val > high;
        const bool lo = sample.val < low;
        if (hi || lo) {
            const std::uint64_t now = nowMs();
            if (now - w.lastAlertMs[idx] >= 1000) {
                w.lastAlertMs[idx] = now;
                sample.alert = 1;
                slot->alerts.fetch_add(1, std::memory_order_relaxed);
                m_alerts.fetch_add(1, std::memory_order_relaxed);
                AlertRecord a;
                a.device_id = f.device_id;
                a.ts = f.ts;
                a.val = sample.val;
                a.rule = hi ? "HIGH" : "LOW";
                m_db.insertAlert(a);
            }
        }
    }
    m_db.enqueue(sample, w.pending, w.spill);
    m_live.push(sample, true);
    m_processed.fetch_add(1, std::memory_order_relaxed);
}
