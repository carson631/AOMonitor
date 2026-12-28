#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ring_queue.h"

struct Sample {
    std::uint32_t device_id = 0;
    std::uint64_t ts = 0;
    std::uint64_t seq = 0;
    std::uint16_t val = 0;
    std::uint8_t  ch = 0;
    std::uint8_t  alert = 0;
};

struct AlertRecord {
    std::uint64_t id = 0;
    std::uint32_t device_id = 0;
    std::uint64_t ts = 0;
    std::uint16_t val = 0;
    std::string rule;
};

struct DbConfig {
    std::string data_dir = "data";
    int batch_size = 800;          // 500~1000 条一个事务
    int max_attached_days = 16;    // 同时 ATTACH 的天数上限
    int spill_high_water = 12000;  // 待落库队列超过此水位时，新样本落盘
};

struct DbStats {
    std::atomic<std::uint64_t> rows_written{0};
    std::atomic<std::uint64_t> batches{0};
    std::atomic<std::uint64_t> backpressure_drops{0};
    std::atomic<std::uint64_t> spill_records{0};
    std::atomic<std::uint64_t> spill_replays{0};
    std::atomic<std::uint64_t> db_ms_total{0};
    std::atomic<std::uint64_t> db_max_batch_ms{0};
};

// 每 worker 一个溢出文件：写满时 append 定长 32B 记录；DB 线程通过 rename 轮转回放。
// 写者只 append 当前文件，回放者只读 rename 出去的快照，两者零锁。
class SpillLog {
public:
    SpillLog() = default;
    SpillLog(std::string dir, int index);
    ~SpillLog();
    void open(std::string dir, int index);
    bool append(const Sample &s);
    // 轮转当前文件并返回待回放的快照路径（空串表示没有溢出数据）
    std::string rotate();
    static void replay(const std::string &path,
                       const std::function<void(const Sample &)> &fn);
    static void remove(const std::string &path);

private:
    std::string m_base;
    int m_fd = -1;
    std::uint64_t m_count = 0;
};

// ============================================================================
// 第三层落库：单写者 + WAL + 按天分库 + 预编译批量事务 + 磁盘背压回放
//
// 写连接独占（单线程），读连接独立（WAL 读写分离），
// 天表用 (device_id, ts) 复合主键（WITHOUT ROWID 聚簇），
// 热数据按天 ATTACH，冷数据直接把旧 .db 归档/移走。
// ============================================================================
class DbWriter {
public:
    DbWriter(const DbConfig &cfg, DbStats &stats);
    ~DbWriter();

    bool start();
    void stop();
    void registerQueues(std::vector<BoundedRing<Sample> *> queues,
                        std::vector<SpillLog *> spills) {
        m_queues = std::move(queues);
        m_spills = std::move(spills);
    }
    void enqueue(const Sample &s, BoundedRing<Sample> &pending, SpillLog &spill);
    // 停机时把某 worker 私有队列的残留样本直接提交，不再回塞原队列
    void drainAndCommit(BoundedRing<Sample> &src);

    std::vector<Sample> queryHistory(std::uint32_t device_id, std::uint64_t from,
                                     std::uint64_t to, int limit);
    std::vector<AlertRecord> queryAlerts(std::uint32_t device_id, int limit);
    void insertAlert(const AlertRecord &a);

    std::size_t pendingApprox() const { return m_pending_total.load(std::memory_order_relaxed); }
    const DbConfig &config() const { return m_cfg; }

private:
    void run();
    void commitBatch(std::vector<Sample> &batch);
    void flushBatch(bool force = false);
    void ensureDay(std::uint64_t ts);
    void replaySpills();

    DbConfig m_cfg;
    DbStats &m_stats;
    std::atomic<bool> m_running{false};
    std::atomic<std::size_t> m_pending_total{0};
    std::thread m_thread;
    std::uint64_t m_lastFlushMs = 0;

    void *m_writeDb = nullptr;      // sqlite3*
    void *m_readDb = nullptr;       // sqlite3*（只读连接，独立）
    std::string m_currentDay;
    std::vector<std::string> m_days;  // 已 ATTACH 的天名（YYYYMMDD）
    std::mutex m_daysMu;              // 仅天表变化时加锁，读查询短暂持有
    std::vector<BoundedRing<Sample> *> m_queues;
    std::vector<SpillLog *> m_spills;
};
