# ao-gateway — epoll 多设备采集网关

Windows 没有 `epoll`，所以「几十台设备长连接」这一层独立成 Linux 服务：**C++20 / 零第三方依赖（除 sqlite3）**，单进程四层，外面套一个 REST/SSE。

- 设备接入：TCP `9100`，27 字节定长帧，长连接
- 对上层：HTTP `8080`，`/api/status` `/api/history` `/api/alerts` `/api/stream` `/` `/api/config`
- 落库：SQLite WAL，按 UTC 天分库 `ao_YYYYMMDD.db`，单事务批量 800 条

---

## 四层结构

```
下位机 x N (27B 帧, 长连接)
        │
        ▼
┌──────────────────────────────────────────────────────────────┐
│ 第一层  EpollServer  单线程 epoll ET 事件循环                  │
│   accept4(SOCK_NONBLOCK) → recv() 读到 EAGAIN 为止            │
│   每连接一个 Framer：magic 重同步 / CRC16 / 定长切帧            │
│   ts==0 补打时标；序号判定后 push 进该设备的队列（不碰业务）      │
└───────────────┬──────────────────────────────────────────────┘
                │ DeviceSlot[512]：每设备 BoundedRing(4096)，满则丢旧计数
                ▼
┌──────────────────────────────────────────────────────────────┐
│ 第二层  每设备独立环形队列（无锁 MPMC，生产者只有 epoll 线程）    │
│   队列满不阻塞采集线程：丢最老 + queue_dropped++                │
└───────────────┬──────────────────────────────────────────────┘
                │ 按 slot_index % workerCount 静态分片
                ▼
┌──────────────────────────────────────────────────────────────┐
│ 第三层  WorkerPool  固定大小线程池（默认 CPU 核数）             │
│   每个 worker 只管自己那批设备：告警阈值判定 + 冷却，状态零共享   │
│   私有 pending 队列 → DbWriter；超水位写 spill_N.bin（32B 定长）│
└───────────────┬──────────────────────────────────────────────┘
                │ 待落库样本
                ▼
┌──────────────────────────────────────────────────────────────┐
│ DbWriter  单写线程：PRAGMA WAL + synchronous=NORMAL           │
│   预编译 INSERT，BEGIN IMMEDIATE … COMMIT，每事务 800 条       │
│   按天 ATTACH 分库；表主键 (device_id, ts, seq) WITHOUT ROWID  │
│   空闲时回放 spill_N.replay                                    │
└──────────────────────────────────────────────────────────────┘

第四层 HttpApi（独立 epoll 线程，与采集互不阻塞）
   /api/status  读原子缓存，不查库
   /api/history 按时间范围直接查对应天库（(device_id, ts, seq) 主键即索引）
   /api/alerts  主库 alerts 表
   /api/stream  SSE，40ms 一批最多 200 条，从 WorkerPool liveStream 取
   /            内置 Canvas + EventSource 监控页
```

### 为什么这么切

| 问题 | 处理 |
|---|---|
| 一台设备一个线程 | 只有 1 个 epoll 线程 + 固定 worker 池，线程数与设备数无关 |
| 共享带来锁 | 设备按 `slot_index % workers` 静态分片，一台设备永远只被一个 worker 碰，告警状态是 worker 私有数组，无锁 |
| 采集被入库拖慢 | 采集线程只解包 + push 队列；worker 只判告警 + 转手；DB 单独线程批量提交 |
| 入库跟不上 | 设备队列满 → 丢旧并计 `queue_dropped`；worker pending 超 `spill_high_water`(12000) → 写本地 spill 文件；采集链路任何一环都不阻塞 |
| 状态查询查库 | `/api/status` 全是原子计数 + 512 槽快照，不碰 SQLite |
| 历史查询扫全表 | 按天分库，查哪段时间只开哪几天的库；表主键 `(device_id, ts, seq)` 天然覆盖 `device_id + ts 区间` |

> 机器够大时的正规写法：PostgreSQL 声明式分区按天 + WAL/MVCC + 读写分离 + PgBouncer 连接池。
> 这里用 SQLite 做同构落地：WAL 对应 WAL/MVCC，按天 ATTACH 对应分区裁剪，单写线程对应写库串行化，`/api/status` 缓存对应状态服务不走 DB。

---

## 设备帧协议（27 字节定长，小端）

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 2 | magic | `A5 5B`，失步时逐字节找下一个 magic 重同步 |
| 2 | 4 | device_id | u32，网关按它定槽位 |
| 6 | 8 | seq | u64，设备侧自增；网关判丢包/乱序/重复 |
| 14 | 8 | ts | u64 毫秒；填 0 表示由网关打时标 |
| 22 | 1 | ch | u8 通道号 |
| 23 | 2 | val | u16，0~4095 |
| 25 | 2 | crc16 | u16，覆盖 0..24，poly `0xA001` init `0xFFFF`（同 Modbus） |

结构体见 `ao_protocol.h`，切帧器 `aop::Framer` 每连接一份 64KB 缓冲，坏 CRC 只跳过起点 1 字节（不整段丢弃，否则会吞掉后面的真帧）。

---

## REST / SSE

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/status` | 网关/DB/设备全量计数，纯内存，1s 轮询无压力 |
| GET | `/api/history?device_id=&from=&to=&limit=` | `from/to` 为毫秒时间戳，`limit` 默认按调用方给；按天分库查询 |
| GET | `/api/alerts?device_id=&limit=` | 阈值告警记录（HIGH/LOW） |
| GET | `/api/stream` | SSE，`data: {"d":设备,"t":ts,"v":值,"s":seq,"a":告警}` |
| POST | `/api/config` | `high=3500&low=500` 运行期热改阈值 |
| GET | `/` | 内置 Canvas 监控页（不依赖外网资源） |

**SSE 是单消费者**：`liveStream()` 是共享环形队列，谁先 pop 谁拿走。要接多个上位机/浏览器，得改成每连接一份广播缓冲（当前实现只保证 AOMonitor 或浏览器其中一个能收到实时流，`/api/status` 不受影响）。

---

## 编译 / 运行

```bash
sudo apt install build-essential cmake libsqlite3-dev
cd server
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure        # 5 组测试（帧/队列/槽位/落盘/端到端）

./build/ao-gateway --tcp-port 9100 --http-port 8080 \
                    --data-dir ./data --workers 4 --batch 800
# 环境变量同名：AO_GW_TCP_PORT / AO_GW_HTTP_PORT / AO_GW_DATA_DIR /
#               AO_GW_WORKERS / AO_GW_BATCH / AO_GW_HIGH / AO_GW_LOW
```

压测器（每设备一个线程，周期发正弦 + 偶发尖峰）：

```bash
./build/ao-stress --devices 40 --rate 100 --duration 10 --port 9100 --base-id 1
./build/ao-stress --devices 60 --rate 500 --duration 20 --port 9100 --base-id 100
```

AOMonitor 侧：顶部数据源选 **TCP网关(epoll)** → 卡片填地址/端口 → 连接；
脚本化用 `AO_GW_URL=192.168.5.50:8080 ./AoMonitor.exe`。

---

## 实测（Ubuntu 24.04 VM，4 核，Release）

**40 设备 × 100 Hz，10 s**

```
sent=40100  effective=3996 frames/s
frames=40100  processed=40100  rows=40100
batches=52   ms_total=699ms   max_batch_ms=103ms   spill_records=0
```

**叠加 60 设备 × 500 Hz（约 30 000 帧/秒输入），20 s**

```
本轮 sent=300638  effective=29932 frames/s
累计 frames=340694  processed=340694  rows=340694
峰值 pending: worker=59154  db=59954
spill_records=195744  spill_replays=4  backpressure_drops=0
追平后: batches=429  ms_total=5327ms  max_batch_ms=117ms
```

结论：单连接 500 Hz 打进来，采集链路没有阻塞；worker 接不住的部分落到 spill 文件，DB 批次追平后回放完毕，最终 `frames == processed == rows`，零丢数（`backpressure_drops=0`，`queue_dropped=0`）。

---

## 已知边界 / 踩过的坑

1. **`seq` 必须按设备独立**，共用全局序号会被 `checkSeq` 判成全量丢包/乱序。
2. **`checkSeq()` 的计数必须在槽位内累计**（`dup/ooo` 曾经只返回 verdict 不累加，测试直接抓到）。
3. **历史表主键必须带 `seq`**：同毫秒同设备两帧时 `(device_id, ts)` 会主键冲突丢数据，改 `(device_id, ts, seq)`。
4. **查询上界用 `0x7FFFFFFFFFFFFFFF`**：`0xFFFFFFFFFFFFFFFF` 绑到 `sqlite3_int64` 溢出成负数，`ts <= to` 恒假，返回 0 条。
5. **停机不能把样本塞回队列**：worker 私有 pending 里的残留要 `drainAndCommit()` 直接落库，否则 DB 线程先退就死循环、后退出就丢数。
5.1 **停机还要抽干设备队列**：`epollSrv.stop()` 先于 worker 退出，队列里最后几帧会被留下（实测 `frames=357201 / processed=357197` 差 4 帧）。`WorkerPool::stop()` 里 join 之后必须把本分片的 `DeviceSlot.queue` 抽干进 `pending` 再落库；修后 SIGTERM 打断 20×50Hz 推流：`frames=4188 processed=4188 rows=4188`。
6. **`flushBatch()` 不到提交窗口时不能先出队**：先 pop 再判断时间会把样本白白丢掉。
7. **Release 下 `assert` 全被 `-DNDEBUG` 干掉**：测试统一用 `CHECK()` 宏，别用 `assert`。
8. **`/api/stream` 的 hello 事件没有 `d/v` 字段**，客户端解析时必须跳过非样本事件。
9. **SSE 是单消费者**（见上）。
10. **`/api/status` 的字段别混**：`devices` 是历史上出现过的所有槽位（不代表在线），`connections` 是 TCP 连接条数（一条连接可承载多台设备），**在线设备数 = `devices[]` 中 `online==1` 的个数**。别把两个推流进程连到同一个网关推同一批 `device_id`，两条连接的序号各自递增交错，收端会判大量乱序。
