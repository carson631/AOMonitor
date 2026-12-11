# UDP 多通道光敏采集（SEQ 二进制 + 并发管线）— 测试手顺

8 通道并发采集，**SEQ 二进制定长帧** UDP 传输。AOSimulator 推流 + AOMonitor 采集，两端配套。
管线结构：RX 线程解包/序号/时标/分流 → 每通道 SPSC 无锁环形缓冲 → N worker 线程池并行加工 → 主线程按 ts 时基对齐 + 入库 + 曲线。

---

## 一、报文协议（SEQ 二进制，23 字节定长帧）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 2 | magic | `A5 5A`，帧同步头，失步后靠它重对齐 |
| 2 | 8 | seq | uint64 小端，全局序号单调增；一拍 N 通道占 seqBase..+N-1 |
| 10 | 8 | ts | uint64 小端，统一时标（毫秒）。**同一拍所有通道共享一个 ts** |
| 18 | 1 | ch | 通道 ID 0~7 |
| 19 | 2 | val | uint16 小端，采样值 0~4095（12 位 ADC） |
| 21 | 2 | crc | uint16 小端，CRC16-IBM(0xA001)，覆盖前 21 字节 |

- **可靠性**：CRC 校验坏帧隔离（不吞后续好帧）；magic 失步重同步；序号滑窗查丢包/乱序/重复
- **实时性**：实时数据不重传，最新值优先——乱序旧序号不覆盖新值
- **时基对齐**：收端按 ts 把同刻多通道值配成快照，不按到达顺序配对

---

## 二、AOMonitor 侧配置

打开「多通道光敏采集 · UDP（8 通道并发）」卡片：

| 参数 | 默认 | 说明 |
|---|---|---|
| 端口 | 9001 | 监听 `0.0.0.0:端口` |
| 死区 | 8 | 同通道相邻两值差 < 8 丢弃（抖动抑制），0=不过滤 |
| 窗口 | 64 | 滑动均值/峰谷统计的窗口点数 |
| lux满程 | 10000 | AO=4095 时换算的照度（平方曲线） |

点【启动采集】→ 按钮变【停止采集】。状态行示例：

```
采集中 · :9001 · 收包 37帧296 · 坏0 · 丢25乱0重0 · 加工296溢0
```

含义：收包=UDP 数据报数，帧=SEQ 字段数，坏=CRC/格式坏帧，丢/乱/重=序号判定，加工=worker 处理数，溢=SPSC 满丢弃。

卡片内容：8 条独立曲线（X 轴=报文 ts 毫秒，12 秒滚动窗）+ 8 行统计表（当前/均值/峰值/最小/差分/lux/接受/过滤），统计表每秒刷新。

**保存**：过滤接受的数据写入 SQLite `multich_log(ts,ch,value,mean,peak,minv,diff,lux)`，exe 同目录 `ao_data.db`。点【导出多通道 CSV】导出带 BOM 的 UTF-8 CSV。

---

## 三、端到端联调（AOSimulator 推 → AOMonitor 收）

### 3.1 启动推流（终端 1）

**CMD**：
```cmd
cd /d D:\project\QT\AOSimulator\build
AOSimulator.exe --udp 127.0.0.1:9001 --udp-channels 8 --udp-interval 100
```

**Git Bash**：
```bash
cd /d/project/QT/AOSimulator/build
./AOSimulator.exe --udp 127.0.0.1:9001 --udp-channels 8 --udp-interval 100
```

日志应打印：`[udp] 推流已启动 → 127.0.0.1:9001 · 8 通道 · 100ms · SEQ二进制 · 合并包`。

### 3.2 启动采集（终端 2 或 GUI）

GUI：AOMonitor 打开多通道卡片，端口填 9001，点【启动采集】。

无头自测（可选）：`AO_UDP_PORT=9001 AoMonitor.exe`（启动后自动绑定）。

**Git Bash**：
```bash
cd /d/project/QT/AOMonitor/build
AO_UDP_PORT=9001 ./AoMonitor.exe
```

### 3.3 预期现象

- AOMonitor 状态行：收包/帧/加工持续增长，坏 0、乱 0、溢 0
- 8 条曲线 X 轴显示毫秒时间戳（如 0/3000/6000/9000），随正弦波形起伏、通道间错相
- 统计表 8 行有数值：当前/均值/峰值/最小/差分/lux/接受/过滤
- **启动瞬间可能看到"丢"几个**：AOSimulator 先发首拍、AOMonitor 还在绑定，属正常启动丢包，序号校验正确识别

### 3.4 查数据库

```bash
python -c "import sqlite3; c=sqlite3.connect(r'D:\project\QT\AOMonitor\build\ao_data.db'); print(c.execute('SELECT ch,value,mean,peak,lux FROM multich_log ORDER BY id DESC LIMIT 16').fetchall())"
```

应有 8 通道交织的记录。

---

## 四、单独验证（不依赖 GUI）

用 Python 按 SEQ 二进制帧格式手发，验证切帧/CRC/序号：

```python
import socket, struct, time, binascii
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

def frame(seq, ts, ch, val):
    payload = struct.pack('<HQQBH', 0xA55A, seq, ts, ch, val)  # 21 字节
    crc = 0xFFFF
    for b in payload:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return payload + struct.pack('<H', crc & 0xFFFF)           # 23 字节

base_ts = int(time.time() * 1000)
for i, (ch, val) in enumerate([(0, 1000), (1, 2000), (0, 1003), (0, 5000)]):
    s.sendto(frame(i, base_ts + i * 100, ch, val), ('127.0.0.1', 9001))
    time.sleep(0.2)
s.close()
```

期望：CH0 入 1000（1003 被死区滤、5000 若超 4095 则越界）、CH1 入 2000；CRC 全对坏报文 0。

---

## 五、单元测试

**CMD**：
```cmd
cd /d D:\project\QT\AOMonitor\build
ctest --output-on-failure
```

**Git Bash**：
```bash
cd /d/project/QT/AOMonitor/build
ctest --output-on-failure
```

AOMonitor 6/6：ASCII 28 + TCP 7 + Modbus 33 + MQTT 11 + 多通道 13 + **SEQ 管线 16**。
SEQ 管线 16 用例覆盖：编解码/坏CRC/坏magic/切帧/失步重同步/坏帧隔离/序号四类/时基对齐/SPSC。

AOSimulator：`ctest`，1/1（含 SEQ 二进制帧格式断言）。

> 注：Qt Test 输出在部分 Bash 环境会被吞（exit 1 却无输出），用 PowerShell 跑或看 `build/Testing/Temporary/LastTest.log`。

---

## 六、排错表

| 现象 | 原因 | 处理 |
|---|---|---|
| 状态行收包数不动 | 端口不一致 / 没点启动 | 两边端口统一（默认 9001），确认按钮变「停止采集」 |
| 全是坏帧 | 不是 23B 二进制帧 / magic 或 CRC 错 | 用第三节 Python 脚本发标准帧；确认小端序 |
| "丢"持续增长 | 发送方 seq 跳号 / 启动丢包 | 发送方 seq 应每帧 +1；启动丢几个属正常 |
| 曲线不动但收包在涨 | 全被死区过滤 | 死区调 0，或发变化 > 死区的值 |
| 表格全 `--` | 未收到 worker 结果 | 确认「加工」计数 > 0 |
| 数据库查不到 | 查错文件 | 数据库在 exe 同目录 `ao_data.db` |
| 端口绑定失败 | 被占用 | `netstat -an \| findstr 9001`（CMD）/ `grep 9001`（Bash），换端口 |
| CSV 中文乱码 | Excel 编码 | 导出带 BOM，直接双击打开 |

---

## 七、实现文件

| 文件 | 工程 | 职责 |
|---|---|---|
| `seqproto.h/.cpp` | 两端各一份 | SEQ 二进制定长帧编解码 + CRC16 契约 |
| `seqreceiver.h/.cpp` | AOMonitor | RX 线程内收包、定长切帧、magic 重同步、坏帧隔离 |
| `sequencechecker.h/.cpp` | AOMonitor | 滑动窗口序号校验（丢包/乱序/重复）+ 最新值优先 |
| `spscqueue.h` | AOMonitor | 单生产单消费无锁环形缓冲（原子 head/tail） |
| `timealigner.h/.cpp` | AOMonitor | 按 ts 聚合多通道快照（时基对齐，纯逻辑） |
| `udppipeline.h/.cpp` | AOMonitor | 管线总控：RX 线程 + SPSC + worker 池 + 跨线程信号 |
| `multichannel.h/.cpp` | AOMonitor | 8 通道范围校验 + 死区 + 滑动统计 + lux（worker 私有） |
| `udppublisher.h/.cpp` | AOSimulator | SEQ 二进制推流（合并包/独立包、4 波形、共享 ts） |
| `tests/test_seqpipeline.cpp` | AOMonitor | SEQ 管线 16 纯逻辑用例 |
| `udpreceiver.h/.cpp` | AOMonitor | 旧文本接收器（保留兼容，GUI 已不用） |
