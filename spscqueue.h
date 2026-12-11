#ifndef SPSCQUEUE_H
#define SPSCQUEUE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

// 单生产者单消费者无锁环形缓冲（SPSC lock-free ring）。
//
// 用武之地（设计图里的 CH1/CH2/CH3 环形缓冲）：
//   - 生产者：UDP 接收线程，按通道 ID 分流后 push 到对应通道的队列
//   - 消费者：处理线程池的 worker，pop 出来做滤波/加工
//   单生产单消费 → 原子 head/tail + 内存序即可，无需互斥锁。
//
// 关键约定：
//   - 容量取"槽位数"，内部按 2 的幂分配，head/tail 单调递增（不回绕），
//     索引 = 值 & mask。这样满/空判定用差值，不依赖回绕歧义。
//   - 保留 1 个槽位不用（写前判 full），避免 head==tail 的空满二义。
//   - head/tail 分属不同缓存行，避免伪共享（false sharing）。
//
// 要求 T 可平凡拷贝/析构（POD 风格），因为用 placement new + 显式析构。
template <typename T>
class SPSCQueue
{
    static_assert(std::is_trivially_destructible<T>::value,
                  "SPSCQueue requires trivially destructible T");

public:
    explicit SPSCQueue(std::size_t capacity)
    {
        // 向上取 2 的幂，至少 2
        std::size_t p = 1;
        while (p < capacity + 1) p <<= 1;   // +1 因为保留 1 槽
        m_mask = p - 1;
        m_slots = new T[p];
    }
    ~SPSCQueue() { delete[] m_slots; }

    SPSCQueue(const SPSCQueue &) = delete;
    SPSCQueue &operator=(const SPSCQueue &) = delete;

    // 生产者调用：满了返回 false（实时数据丢最新，不阻塞接收线程）
    bool push(const T &v)
    {
        const std::size_t head = m_head.load(std::memory_order_relaxed);
        const std::size_t tail = m_tail.load(std::memory_order_acquire);
        if (head - tail >= m_mask)          // 满（保留 1 槽）
            return false;
        new (&m_slots[head & m_mask]) T(v);
        m_head.store(head + 1, std::memory_order_release);
        return true;
    }

    // 消费者调用：空了返回 false
    bool pop(T &out)
    {
        const std::size_t tail = m_tail.load(std::memory_order_relaxed);
        const std::size_t head = m_head.load(std::memory_order_acquire);
        if (tail == head)                   // 空
            return false;
        out = m_slots[tail & m_mask];
        m_slots[tail & m_mask].~T();
        m_tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    std::size_t size() const
    {
        const std::size_t head = m_head.load(std::memory_order_acquire);
        const std::size_t tail = m_tail.load(std::memory_order_acquire);
        return head - tail;
    }
    bool empty() const { return size() == 0; }
    std::size_t capacity() const { return m_mask; }   // 可用容量（不含保留槽）

private:
    // alignas(64) 把两个原子分到不同缓存行
    alignas(64) std::atomic<std::size_t> m_head{0};
    alignas(64) std::atomic<std::size_t> m_tail{0};
    T *m_slots = nullptr;
    std::size_t m_mask = 0;
};

#endif // SPSCQUEUE_H
