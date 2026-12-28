#include "db_writer.h"
#include "epoll_server.h"

#include <sqlite3.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <map>
#include <thread>

namespace {
void putLE(std::uint8_t *p, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
std::uint64_t getLE(const std::uint8_t *p, int n) {
    std::uint64_t v = 0;
    for (int i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}
std::string dayName(std::uint64_t ts) {
    time_t sec = static_cast<time_t>(ts / 1000ULL);
    tm t{};
    gmtime_r(&sec, &t);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y%m%d", &t);
    return std::string(buf);
}
void execOrLog(sqlite3 *db, const char *sql) {
    char *err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::fprintf(stderr, "[db] %s -> %s\n", sql, err ? err : "unknown");
        sqlite3_free(err);
    }
}
} // namespace

SpillLog::SpillLog(std::string dir, int index) { open(std::move(dir), index); }
void SpillLog::open(std::string dir, int index) {
    m_base = dir + "/spill_" + std::to_string(index);
    mkdir(dir.c_str(), 0755);
    m_fd = ::open((m_base + ".bin").c_str(),
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}
SpillLog::~SpillLog() {
    if (m_fd >= 0) ::close(m_fd);
}
bool SpillLog::append(const Sample &s) {
    if (m_fd < 0) return false;
    std::uint8_t rec[32]{};
    putLE(rec, s.device_id, 4);
    putLE(rec + 4, s.ts, 8);
    putLE(rec + 12, s.seq, 8);
    putLE(rec + 20, s.val, 2);
    rec[22] = s.ch;
    rec[23] = s.alert;
    const ssize_t n = ::write(m_fd, rec, sizeof(rec));
    if (n == static_cast<ssize_t>(sizeof(rec))) {
        ++m_count;
        return true;
    }
    return false;
}
std::string SpillLog::rotate() {
    if (m_count == 0) return {};
    const std::string cur = m_base + ".bin";
    const std::string snap = m_base + ".replay";
    ::unlink(snap.c_str());
    if (::rename(cur.c_str(), snap.c_str()) != 0) return {};
    m_fd = ::open(cur.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    m_count = 0;
    return snap;
}
void SpillLog::replay(const std::string &path,
                      const std::function<void(const Sample &)> &fn) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    std::uint8_t rec[32];
    for (;;) {
        ssize_t got = 0;
        while (got < 32) {
            const ssize_t n = ::read(fd, rec + got, 32 - got);
            if (n == 0) break;
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            got += n;
        }
        if (got < 32) break;
        Sample s;
        s.device_id = static_cast<std::uint32_t>(getLE(rec, 4));
        s.ts = getLE(rec + 4, 8);
        s.seq = getLE(rec + 12, 8);
        s.val = static_cast<std::uint16_t>(getLE(rec + 20, 2));
        s.ch = rec[22];
        s.alert = rec[23];
        fn(s);
    }
    ::close(fd);
}
void SpillLog::remove(const std::string &path) {
    if (!path.empty()) ::unlink(path.c_str());
}

DbWriter::DbWriter(const DbConfig &cfg, DbStats &stats)
    : m_cfg(cfg), m_stats(stats) {}

DbWriter::~DbWriter() { stop(); }

bool DbWriter::start() {
    if (m_running.load(std::memory_order_acquire)) return false;
    mkdir(m_cfg.data_dir.c_str(), 0755);
    const std::string mainPath = m_cfg.data_dir + "/ao_gateway.db";
    if (sqlite3_open(mainPath.c_str(), reinterpret_cast<sqlite3 **>(&m_writeDb)) != SQLITE_OK) {
        std::fprintf(stderr, "[db] open %s failed: %s\n", mainPath.c_str(),
                     sqlite3_errmsg(static_cast<sqlite3 *>(m_writeDb)));
        return false;
    }
    execOrLog(static_cast<sqlite3 *>(m_writeDb), "PRAGMA journal_mode=WAL;");
    execOrLog(static_cast<sqlite3 *>(m_writeDb), "PRAGMA synchronous=NORMAL;");
    execOrLog(static_cast<sqlite3 *>(m_writeDb), "PRAGMA busy_timeout=5000;");
    execOrLog(static_cast<sqlite3 *>(m_writeDb),
              "CREATE TABLE IF NOT EXISTS alerts("
              "id INTEGER PRIMARY KEY AUTOINCREMENT, device_id INTEGER NOT NULL, "
              "ts INTEGER NOT NULL, val INTEGER, rule TEXT);");
    execOrLog(static_cast<sqlite3 *>(m_writeDb),
              "CREATE INDEX IF NOT EXISTS idx_alerts_dev_ts ON alerts(device_id, ts);");

    // 独立只读连接：WAL 模式下读写不互相阻塞
    const std::string roUri = "file:" + mainPath + "?mode=ro";
    if (sqlite3_open_v2(roUri.c_str(), reinterpret_cast<sqlite3 **>(&m_readDb),
                        SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "[db] open read connection failed\n");
        return false;
    }

    m_running.store(true, std::memory_order_release);
    m_thread = std::thread([this] { run(); });
    return true;
}

void DbWriter::stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) return;
    if (m_thread.joinable()) m_thread.join();
    flushBatch(true);
    replaySpills();
    if (m_readDb) { sqlite3_close(static_cast<sqlite3 *>(m_readDb)); m_readDb = nullptr; }
    if (m_writeDb) { sqlite3_close(static_cast<sqlite3 *>(m_writeDb)); m_writeDb = nullptr; }
}

void DbWriter::enqueue(const Sample &s, BoundedRing<Sample> &pending, SpillLog &spill) {
    if (!pending.push(s, false)) {
        // 队列满：不阻塞采集/worker，落本地盘，等 DB 追上后回放
        if (!spill.append(s)) {
            m_stats.backpressure_drops.fetch_add(1, std::memory_order_relaxed);
        } else {
            m_stats.spill_records.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void DbWriter::ensureDay(std::uint64_t ts) {
    const std::string day = dayName(ts);
    if (day == m_currentDay) return;
    sqlite3 *db = static_cast<sqlite3 *>(m_writeDb);
    // ATTACH 不能发生在事务内，这里总在 flushBatch 的事务之前调用
    if (std::find(m_days.begin(), m_days.end(), day) == m_days.end()) {
        if (static_cast<int>(m_days.size()) >= m_cfg.max_attached_days) {
            const std::string oldest = m_days.front();
            execOrLog(db, ("DETACH DATABASE day_" + oldest + ";").c_str());
            m_days.erase(m_days.begin());
        }
        const std::string path = m_cfg.data_dir + "/ao_" + day + ".db";
        const std::string alias = "day_" + day;
        const std::string sql = "ATTACH DATABASE '" + path + "' AS " + alias + ";";
        execOrLog(db, sql.c_str());
        execOrLog(db, ("PRAGMA " + alias + ".journal_mode=WAL;").c_str());
        execOrLog(db, ("PRAGMA " + alias + ".synchronous=NORMAL;").c_str());
        execOrLog(db, ("CREATE TABLE IF NOT EXISTS " + alias +
                       ".samples(device_id INTEGER NOT NULL, ts INTEGER NOT NULL, "
                       "seq INTEGER NOT NULL, val INTEGER, ch INTEGER, alert INTEGER, "
                       "PRIMARY KEY(device_id, ts, seq)) WITHOUT ROWID;").c_str());
        m_days.push_back(day);
        {
            std::lock_guard<std::mutex> lk(m_daysMu);
            // 通知读连接下次查询时 ATTACH 新天表（按需）
        }
    }
    m_currentDay = day;
}

void DbWriter::flushBatch(bool force) {
    if (m_queues.empty()) return;
    const std::uint64_t now = nowMs();
    // 攒够 batch_size 或距上次提交超过 200ms 才开事务；
    // 强制 flush（停止/退出）立即提交，避免把最后几百条拖住。
    const bool due = force || m_lastFlushMs == 0 || now - m_lastFlushMs >= 200;
    if (!due) return;                 // 未到提交窗口：一条都不出队，避免丢样本
    std::vector<Sample> batch;
    batch.reserve(static_cast<std::size_t>(m_cfg.batch_size));
    for (int i = 0; i < m_cfg.batch_size; ++i) {
        bool got = false;
        for (std::size_t q = 0; q < m_queues.size(); ++q) {
            Sample s;
            if (m_queues[q]->pop(&s)) {
                batch.push_back(s);
                got = true;
                break;
            }
        }
        if (!got) break;
    }
    if (batch.empty()) return;
    m_lastFlushMs = now;
    commitBatch(batch);
}

void DbWriter::drainAndCommit(BoundedRing<Sample> &src) {
    std::vector<Sample> batch;
    Sample s;
    while (src.pop(&s)) {
        batch.push_back(s);
        if (static_cast<int>(batch.size()) >= m_cfg.batch_size) {
            commitBatch(batch);
            batch.clear();
        }
    }
    if (!batch.empty()) commitBatch(batch);
}

void DbWriter::commitBatch(std::vector<Sample> &batch) {
    // 所有 ATTACH/DDL 必须在事务外完成
    for (const Sample &s : batch) ensureDay(s.ts);

    sqlite3 *db = static_cast<sqlite3 *>(m_writeDb);
    std::map<std::string, sqlite3_stmt *> stmts;
    const auto t0 = std::chrono::steady_clock::now();
    execOrLog(db, "BEGIN IMMEDIATE;");
    for (const Sample &s : batch) {
        const std::string day = dayName(s.ts);
        sqlite3_stmt *&st = stmts[day];
        if (!st) {
            const std::string sql = "INSERT OR REPLACE INTO day_" + day +
                                    ".samples(device_id,ts,seq,val,ch,alert) "
                                    "VALUES(?,?,?,?,?,?);";
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
                std::fprintf(stderr, "[db] prepare %s failed: %s\n", sql.c_str(),
                             sqlite3_errmsg(db));
                continue;
            }
        }
        sqlite3_bind_int64(st, 1, s.device_id);
        sqlite3_bind_int64(st, 2, static_cast<sqlite3_int64>(s.ts));
        sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(s.seq));
        sqlite3_bind_int64(st, 4, s.val);
        sqlite3_bind_int64(st, 5, s.ch);
        sqlite3_bind_int64(st, 6, s.alert);
        sqlite3_step(st);
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
    }
    execOrLog(db, "COMMIT;");
    for (auto &kv : stmts) sqlite3_finalize(kv.second);

    const auto ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
    m_stats.rows_written.fetch_add(batch.size(), std::memory_order_relaxed);
    m_stats.batches.fetch_add(1, std::memory_order_relaxed);
    m_stats.db_ms_total.fetch_add(static_cast<std::uint64_t>(ms), std::memory_order_relaxed);
    std::uint64_t prev = m_stats.db_max_batch_ms.load(std::memory_order_relaxed);
    while (ms > prev && !m_stats.db_max_batch_ms.compare_exchange_weak(
                            prev, static_cast<std::uint64_t>(ms))) {}
}

void DbWriter::replaySpills() {
    if (m_spills.empty()) return;
    for (std::size_t i = 0; i < m_spills.size(); ++i) {
        const std::string snap = m_spills[i]->rotate();
        if (snap.empty()) continue;
        std::vector<Sample> batch;
        batch.reserve(static_cast<std::size_t>(m_cfg.batch_size));
        SpillLog::replay(snap, [&](const Sample &s) {
            batch.push_back(s);
            if (static_cast<int>(batch.size()) >= m_cfg.batch_size) {
                for (const Sample &x : batch) ensureDay(x.ts);
                // 复用 flush 逻辑：先塞回队列再立刻提交
                for (const Sample &x : batch) m_queues[i]->push(x, false);
                batch.clear();
                flushBatch(true);
            }
        });
        if (!batch.empty()) {
            for (const Sample &x : batch) m_queues[i]->push(x, false);
            batch.clear();
            flushBatch(true);
        }
        SpillLog::remove(snap);
        m_stats.spill_replays.fetch_add(1, std::memory_order_relaxed);
    }
}

void DbWriter::run() {
    while (m_running.load(std::memory_order_relaxed)) {
        flushBatch();
        std::size_t total = 0;
        for (auto *q : m_queues) total += q->size();
        m_pending_total.store(total, std::memory_order_relaxed);
        if (total < static_cast<std::size_t>(m_cfg.spill_high_water / 2))
            replaySpills();
        std::this_thread::sleep_for(std::chrono::milliseconds(total == 0 ? 10 : 1));
    }
}

void DbWriter::insertAlert(const AlertRecord &a) {
    if (!m_writeDb) return;
    sqlite3 *db = static_cast<sqlite3 *>(m_writeDb);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO alerts(device_id,ts,val,rule) VALUES(?,?,?,?);",
            -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, a.device_id);
        sqlite3_bind_int64(st, 2, static_cast<sqlite3_int64>(a.ts));
        sqlite3_bind_int64(st, 3, a.val);
        sqlite3_bind_text(st, 4, a.rule.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

std::vector<Sample> DbWriter::queryHistory(std::uint32_t device_id,
                                           std::uint64_t from, std::uint64_t to,
                                           int limit) {
    std::vector<Sample> out;
    if (!m_readDb) return out;
    sqlite3 *db = static_cast<sqlite3 *>(m_readDb);
    std::vector<std::string> days;
    {
        std::lock_guard<std::mutex> lk(m_daysMu);
        days = m_days;
    }
    for (const std::string &day : days) {
        const std::string alias = "day_" + day;
        const std::string uri = "file:" + m_cfg.data_dir + "/ao_" + day + ".db?mode=ro";
        // 只读连接按需 ATTACH（已 attach 的跳过）
        std::string sql = "SELECT device_id,ts,seq,val,ch,alert FROM " + alias +
                          ".samples WHERE device_id=? AND ts>=? AND ts<=? "
                          "ORDER BY ts DESC LIMIT ?;";
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            std::string attach = "ATTACH DATABASE '" + uri + "' AS " + alias + ";";
            execOrLog(db, attach.c_str());
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
                continue;
        }
        sqlite3_bind_int64(st, 1, device_id);
        sqlite3_bind_int64(st, 2, static_cast<sqlite3_int64>(from));
        sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(to));
        sqlite3_bind_int64(st, 4, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            Sample s;
            s.device_id = static_cast<std::uint32_t>(sqlite3_column_int64(st, 0));
            s.ts = static_cast<std::uint64_t>(sqlite3_column_int64(st, 1));
            s.seq = static_cast<std::uint64_t>(sqlite3_column_int64(st, 2));
            s.val = static_cast<std::uint16_t>(sqlite3_column_int(st, 3));
            s.ch = static_cast<std::uint8_t>(sqlite3_column_int(st, 4));
            s.alert = static_cast<std::uint8_t>(sqlite3_column_int(st, 5));
            out.push_back(s);
        }
        sqlite3_finalize(st);
    }
    std::sort(out.begin(), out.end(), [](const Sample &a, const Sample &b) {
        return a.ts < b.ts;
    });
    if (static_cast<int>(out.size()) > limit) out.resize(static_cast<std::size_t>(limit));
    return out;
}

std::vector<AlertRecord> DbWriter::queryAlerts(std::uint32_t device_id, int limit) {
    std::vector<AlertRecord> out;
    if (!m_readDb) return out;
    sqlite3 *db = static_cast<sqlite3 *>(m_readDb);
    const char *sql = device_id
        ? "SELECT id,device_id,ts,val,rule FROM alerts WHERE device_id=? "
          "ORDER BY id DESC LIMIT ?;"
        : "SELECT id,device_id,ts,val,rule FROM alerts ORDER BY id DESC LIMIT ?;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return out;
    int idx = 1;
    if (device_id) sqlite3_bind_int64(st, idx++, device_id);
    sqlite3_bind_int64(st, idx, limit);
    while (sqlite3_step(st) == SQLITE_ROW) {
        AlertRecord a;
        a.id = static_cast<std::uint64_t>(sqlite3_column_int64(st, 0));
        a.device_id = static_cast<std::uint32_t>(sqlite3_column_int64(st, 1));
        a.ts = static_cast<std::uint64_t>(sqlite3_column_int64(st, 2));
        a.val = static_cast<std::uint16_t>(sqlite3_column_int(st, 3));
        const unsigned char *txt = sqlite3_column_text(st, 4);
        if (txt) a.rule = reinterpret_cast<const char *>(txt);
        out.push_back(std::move(a));
    }
    sqlite3_finalize(st);
    return out;
}
