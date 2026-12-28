#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "ao_protocol.h"
#include "ring_queue.h"

// ============================================================================
// 共享状态的「隔离」：所有设备槽位启动时一次性预分配，运行期零 new/delete。
//   - RX 线程独占：queue.push、seq 统计、owner_fd 注册/注销
//   - 分片 worker 独占：某槽位固定分给 worker = slot % workerCount，
//     其告警状态、last_val/last_ts 只有一个写者，不需要锁
//   - REST 只读原子快照，不碰业务对象
// 除连接建立/断开外没有任何互斥锁；跨线程只通过原子与环形队列交互。
// ============================================================================
struct DeviceSlot {
    std::atomic<std::uint32_t> device_id{0};   // 0 = 空闲槽位
    std::atomic<int>           owner_fd{-1};   // -1 = 设备离线
    std::unique_ptr<BoundedRing<aop::Frame>> queue;

    // RX 侧统计（仅 epoll 线程写）
    std::atomic<std::uint64_t> frames{0};
    std::atomic<std::uint64_t> bad{0};
    std::atomic<std::uint64_t> lost{0};
    std::atomic<std::uint64_t> ooo{0};
    std::atomic<std::uint64_t> dup{0};
    std::atomic<std::uint64_t> last_seq{0};
    std::atomic<bool>          seq_primed{false};

    // 业务侧统计（仅分片 worker 写，REST 原子读）
    std::atomic<std::uint64_t> last_ts{0};
    std::atomic<std::uint64_t> last_val{0};
    std::atomic<std::uint64_t> alerts{0};
    std::atomic<std::uint64_t> db_rows{0};
};

class DeviceTable {
public:
    static constexpr std::size_t kMaxDevices = 512;
    static constexpr std::size_t kQueueCap = 4096;

    DeviceTable() {
        for (std::size_t i = 0; i < kMaxDevices; ++i) {
            m_slots[i].queue = std::make_unique<BoundedRing<aop::Frame>>(kQueueCap);
        }
    }

    // 仅在 RX 线程调用。按 device_id 哈希定址 + 线性探测，O(1) 无锁。
    DeviceSlot *findOrCreate(std::uint32_t device_id, int fd) {
        if (device_id == 0) return nullptr;
        const std::size_t start = device_id % kMaxDevices;
        for (std::size_t k = 0; k < kMaxDevices; ++k) {
            const std::size_t idx = (start + k) % kMaxDevices;
            DeviceSlot &s = m_slots[idx];
            std::uint32_t cur = s.device_id.load(std::memory_order_relaxed);
            if (cur == device_id) {
                s.owner_fd.store(fd, std::memory_order_release);
                return &s;
            }
            if (cur == 0) {
                // 空闲槽：通过 CAS 抢占，避免并发创建冲突
                if (s.device_id.compare_exchange_strong(cur, device_id,
                                                        std::memory_order_acq_rel)) {
                    s.owner_fd.store(fd, std::memory_order_release);
                    return &s;
                }
                if (cur == device_id) {
                    s.owner_fd.store(fd, std::memory_order_release);
                    return &s;
                }
            }
        }
        return nullptr;
    }

    DeviceSlot *find(std::uint32_t device_id) {
        if (device_id == 0) return nullptr;
        const std::size_t start = device_id % kMaxDevices;
        for (std::size_t k = 0; k < kMaxDevices; ++k) {
            DeviceSlot &s = m_slots[(start + k) % kMaxDevices];
            if (s.device_id.load(std::memory_order_relaxed) == device_id) return &s;
        }
        return nullptr;
    }

    // 设备断开：只标记离线，槽位与队列保留（残留帧会继续消费完，不丢已收数据）
    void offline(std::uint32_t device_id) {
        if (DeviceSlot *s = find(device_id))
            s->owner_fd.store(-1, std::memory_order_release);
    }

    DeviceSlot *slot(std::size_t i) { return &m_slots[i]; }
    std::size_t size() const { return kMaxDevices; }

private:
    DeviceSlot m_slots[kMaxDevices];
};

// 序号滑动窗口判定（首样本定基准，避免接收端晚启动假丢包）
enum class SeqVerdict { InOrder, Lost, OutOfOrder, Duplicate };

inline SeqVerdict checkSeq(DeviceSlot *s, std::uint64_t seq) {
    if (!s->seq_primed.exchange(true, std::memory_order_acq_rel)) {
        s->last_seq.store(seq, std::memory_order_relaxed);
        return SeqVerdict::InOrder;
    }
    const std::uint64_t expect = s->last_seq.load(std::memory_order_relaxed) + 1;
    if (seq == expect) {
        s->last_seq.store(seq, std::memory_order_relaxed);
        return SeqVerdict::InOrder;
    }
    if (seq > expect) {
        s->lost.fetch_add(seq - expect, std::memory_order_relaxed);
        s->last_seq.store(seq, std::memory_order_relaxed);
        return SeqVerdict::Lost;
    }
    if (seq == s->last_seq.load(std::memory_order_relaxed)) {
        s->dup.fetch_add(1, std::memory_order_relaxed);
        return SeqVerdict::Duplicate;
    }
    s->ooo.fetch_add(1, std::memory_order_relaxed);
    return SeqVerdict::OutOfOrder;
}
