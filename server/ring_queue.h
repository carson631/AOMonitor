#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <utility>

// ============================================================================
// 定容无锁环形队列（Vyukov 有界 MPMC），支持「满时丢最老」或「满时丢新」。
//
// 每个槽位带原子序号，区分「空 / 已占用 / 已释放」，同槽位不会 ABA：
//   seq == pos        → 可写
//   seq == pos+1      → 可读
//   seq == pos+cap    → 已消费，等待下一轮
//
// 用途：
//   - 每设备一条接收队列（RX 单产 → 分片 worker 单消）
//   - 每 worker 一条待落库队列（worker 单产 → DB 写线程单消）
// 满时绝不阻塞生产者：按策略丢旧/丢新并计 dropped，把背压变成可观测指标。
// ============================================================================
template <typename T>
class BoundedRing {
public:
    explicit BoundedRing(std::size_t capacity)
        : m_cap(nextPow2(capacity)), m_mask(m_cap - 1) {
        m_cells = static_cast<Cell *>(::operator new(sizeof(Cell) * m_cap));
        for (std::size_t i = 0; i < m_cap; ++i)
            new (&m_cells[i]) Cell(i);
    }
    ~BoundedRing() {
        for (std::size_t i = 0; i < m_cap; ++i)
            m_cells[i].~Cell();
        ::operator delete(m_cells);
    }
    BoundedRing(const BoundedRing &) = delete;
    BoundedRing &operator=(const BoundedRing &) = delete;

    std::size_t capacity() const { return m_cap; }

    // dropOldest=true：满时把最老的一条作废（推进 dequeue），腾位写新值
    // dropOldest=false：满时直接拒绝新值
    bool push(const T &v, bool dropOldest = true) {
        for (;;) {
            std::size_t pos = m_enq.load(std::memory_order_relaxed);
            Cell &c = m_cells[pos & m_mask];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const std::ptrdiff_t dif = static_cast<std::ptrdiff_t>(seq) -
                                       static_cast<std::ptrdiff_t>(pos);
            if (dif == 0) {
                if (m_enq.compare_exchange_weak(pos, pos + 1,
                                                std::memory_order_relaxed)) {
                    c.data = v;
                    c.seq.store(pos + 1, std::memory_order_release);
                    return true;
                }
            } else if (dif < 0) {
                if (!dropOldest) {
                    m_dropped.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                dropOneOldest();
            }
        }
    }

    bool pop(T *out) {
        for (;;) {
            std::size_t pos = m_deq.load(std::memory_order_relaxed);
            Cell &c = m_cells[pos & m_mask];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const std::ptrdiff_t dif = static_cast<std::ptrdiff_t>(seq) -
                                       static_cast<std::ptrdiff_t>(pos + 1);
            if (dif == 0) {
                if (m_deq.compare_exchange_weak(pos, pos + 1,
                                                std::memory_order_relaxed)) {
                    *out = std::move(c.data);
                    c.seq.store(pos + m_cap, std::memory_order_release);
                    return true;
                }
            } else if (dif < 0) {
                return false;
            }
        }
    }

    std::size_t size() const {
        const std::size_t e = m_enq.load(std::memory_order_acquire);
        const std::size_t d = m_deq.load(std::memory_order_acquire);
        return e >= d ? e - d : 0;
    }
    std::uint64_t dropped() const { return m_dropped.load(std::memory_order_relaxed); }

private:
    struct Cell {
        std::atomic<std::size_t> seq;
        T data{};
        explicit Cell(std::size_t s) : seq(s) {}
    };
    static std::size_t nextPow2(std::size_t n) {
        std::size_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }
    void dropOneOldest() {
        std::size_t pos = m_deq.load(std::memory_order_relaxed);
        Cell &c = m_cells[pos & m_mask];
        const std::size_t seq = c.seq.load(std::memory_order_acquire);
        const std::ptrdiff_t dif = static_cast<std::ptrdiff_t>(seq) -
                                   static_cast<std::ptrdiff_t>(pos + 1);
        if (dif == 0) {
            if (m_deq.compare_exchange_weak(pos, pos + 1,
                                            std::memory_order_relaxed)) {
                c.seq.store(pos + m_cap, std::memory_order_release);
                m_dropped.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    Cell *m_cells;
    std::size_t m_cap;
    std::size_t m_mask;
    alignas(64) std::atomic<std::size_t> m_enq{0};
    alignas(64) std::atomic<std::size_t> m_deq{0};
    alignas(64) std::atomic<std::uint64_t> m_dropped{0};
};
