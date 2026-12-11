# AOMonitor 接入 Modbus RTU —— 完整步骤

把原来的 ASCII 帧（`$DATA,1234#`）替换成工业标准的 Modbus RTU 二进制帧。
链路变成：**AOMonitor 做主机主动轮询 → STM32/AOSimulator 做从机回响应 → 解析出 AO 值**。

```
AOMonitor(主站)                        从站
    │  03 请求  01 03 00 00 00 01 84 0A
    ├──────────────────────────────────►
    │  03 响应  01 03 02 07 3C xx xx
    ◄──────────────────────────────────┤
    │  CRC16 校验 → 取寄存器0 → AO 值
    ▼
 显示 / SQLite / 双波形 / MQTT
```

---

## 一、改动清单

| 文件 | 项目 | 作用 |
|---|---|---|
| `modbusrtu.h` / `.cpp` | AOMonitor | 新增。CRC16、组帧、字节流切帧（纯逻辑类） |
| `mainwindow.h` / `.cpp` | AOMonitor | 换用新解析器；新增主站卡片、轮询定时器、超时重发、链路选择 |
| `CMakeLists.txt` | AOMonitor | 加源文件 + 新增测试目标 |
| `tests/test_modbusrtu.cpp` | AOMonitor | 新增。33 个用例（RTU 23 + MBAP 6 + 重发 4） |
| `modbusrtu.h` / `.cpp` | AOSimulator | 复制同一份（两工程各自独立，与 mqttclient 做法一致）；含 MBAP 分帧器与重试状态机 |
| `modbusslaveserver.h` / `.cpp` | AOSimulator | 新增。TCP 上的 Modbus 从站，支持 RTU over TCP 与 Modbus TCP(MBAP) |
| `main.cpp` | AOSimulator | 新增 `--modbus <port>` / `--slave-id <id>` / `--mbap` |
| `CMakeLists.txt` | AOSimulator | 加源文件 |

`frameparser.h/.cpp` 保留但主程序不再引用（`aomonitor_tests`、`aomonitor_tcp_tests` 仍用它做回归）。

---

## 二、协议速查

### 帧格式

```
| 从站地址 1B | 功能码 1B | 数据 N B | CRC低 1B | CRC高 1B |
```

没有帧头帧尾，靠 **3.5 字符静默** 分帧。

### 本项目用到的帧

| 用途 | 报文（hex） | 长度 |
|---|---|---|
| 03 请求：读 1 个保持寄存器（起始 0） | `01 03 00 00 00 01 84 0A` | 8 |
| 03 响应：值 500 | `01 03 02 01 F4 B8 53` | 7 |
| 03 响应：值 0x1234=4660 | `01 03 02 12 34 B5 33` | 7 |
| 06 写单寄存器 100 | `01 06 00 00 00 64 88 21` | 8 |
| 异常响应：非法数据地址 | `01 83 02 C0 F1` | 5 |

### CRC16

- 初值 `0xFFFF`，多项式 `0xA001`（反射的 0x8005）
- **低字节先发**
- 校验整帧（含末尾两字节）结果应为 0

```cpp
quint16 crc16Of(const QByteArray &p) {
    quint16 crc = 0xFFFF;
    for (char ch : p) {
        crc ^= static_cast<quint8>(ch);
        for (int i = 0; i < 8; ++i)
            crc = (crc & 1) ? quint16((crc >> 1) ^ 0xA001) : quint16(crc >> 1);
    }
    return crc;
}
```

---

## 三、步骤 1：新增解析器类

### 3.1 接口设计（`modbusrtu.h`）

```cpp
struct ModbusFrame {
    quint8 addr = 0;              // 从站地址
    quint8 func = 0;              // 功能码（异常帧为 |0x80）
    bool exception = false;
    quint8 exCode = 0;            // 异常码
    QByteArray data;              // 功能码之后、CRC 之前
    QList<quint16> registers;     // 03/04 解出的寄存器值（大端）
    qint64 value = 0;             // 第一个寄存器值 = AO
    bool crcOk = false;
    QByteArray raw;               // 完整帧，便于日志
    QString describe() const;
};

class ModbusRtuParser : public QObject {
    Q_OBJECT
public:
    enum class Role { Master, Slave, Auto };

    // CRC / 组帧
    static quint16 crc16Of(const QByteArray &payload);
    static QByteArray appendCrc(const QByteArray &payload);
    static bool validCrc(const QByteArray &frame);
    static QByteArray buildReadHoldings(quint8 addr, quint16 start, quint16 count);
    static QByteArray buildReadResponse(quint8 addr, quint8 func, const QList<quint16> &v);
    static QByteArray buildException(quint8 addr, quint8 func, quint8 exCode);
    static QString formatValue(qint64 v);

    void feed(const QByteArray &bytes);
    void reset();
    void setRole(Role r);
    void setBaudRate(int baud);   // 0 = 用固定 10ms（TCP）

signals:
    void frameParsed(qint64 value);            // 兼容原显示链路
    void frameDecoded(const ModbusFrame &f);   // 完整信息
    void badFrame(const QByteArray &raw, const QString &why);
};
```

**关键点：`frameParsed(qint64)` 的签名与原 `FrameParser` 完全一致**，所以下游显示、入库、波形、MQTT 一行都不用改。

### 3.2 切帧算法（最容易踩坑的地方）

RTU 没有帧头，只能靠"长度 + CRC"判断。三段逻辑：

1. **长度推断**：按角色和功能码算预期帧长
   - 主站收响应：`03/04` → `3 + byteCount + 2`；`05/06/0F/10` → 8；异常 → 5
   - 从站收请求：`03/04/01/02/05/06` → 8；`0F/10` → `7 + byteCount + 2`
2. **CRC 裁决**：凑够长度就验 CRC，通过才出帧
3. **静默兜底**：超过 3.5 字符时间仍有残字节 → 判失步，整批丢弃

```cpp
int charMs = baud > 0 ? (int)(3500.0 * 11.0 / baud) : 10;  // 9600 → 4ms
if (!m_rx.isEmpty() && m_idle.elapsed() > charMs) {
    emit badFrame(m_rx, "帧间静默超时，丢弃残字节重新同步");
    m_rx.clear();
}
```

**踩过的坑：CRC 失败不能整段删除。**
噪声字节可能伪装成一个"长度看起来合法"的伪帧（比如 `FF FF 00` 后面跟着真帧，`00 01 03` 会被当成功能码 01 + byteCount 03），一旦按伪帧长度删掉，后面的真帧一起被吞。
正确做法：**CRC 失败只跳过这个起点，不删缓冲**，继续往后找；只有 CRC 通过才 `remove(0, pos+len)`。

```cpp
for (int pos = 0; pos + 2 <= m_rx.size(); ++pos) {
    int len = expectedLength(m_rx.mid(pos), role);
    if (len < 0 || pos + len > m_rx.size()) continue;
    QByteArray raw = m_rx.mid(pos, len);
    if (!decodeFrame(raw, frame)) {          // CRC 失败
        emit badFrame(raw, "CRC 校验失败");
        continue;                             // ← 只跳过起点，不删
    }
    if (pos > 0) emit badFrame(m_rx.left(pos), "丢弃前导噪声");
    m_rx.remove(0, pos + len);                // ← 只有成功才删
    emit frameDecoded(frame);
    if (!frame.exception) emit frameParsed(frame.value);
    break;
}
```

**另一个坑：异常帧不能发 `frameParsed`。**
异常帧没有寄存器值，`value` 是默认 0，发出去会在波形上画一个假的 0 点。只发 `frameDecoded`。

### 3.3 头文件末尾必须有的元类型声明

```cpp
Q_DECLARE_METATYPE(ModbusFrame)
```

**必须放在 `#endif` 里面**。放外面会因为 include guard 失效而重复定义，报 `redefinition of 'struct QMetaTypeId<ModbusFrame>'`。

---

## 四、步骤 2：AOMonitor 接入

### 4.1 换解析器

`mainwindow.h`：

```cpp
#include "modbusrtu.h"          // 需要 ModbusFrame 完整定义
...
ModbusRtuParser *m_parser = nullptr;
```

`mainwindow.cpp` 构造函数：

```cpp
, m_parser(new ModbusRtuParser(this))
{
    ui->setupUi(this);
    connect(m_parser, &ModbusRtuParser::frameParsed,  this, &MainWindow::onFrameParsed);
    connect(m_parser, &ModbusRtuParser::frameDecoded, this, &MainWindow::onModbusDecoded);
    connect(m_parser, &ModbusRtuParser::badFrame, this, [this](const QByteArray &, const QString &why) {
        ++m_pollErrors;
        updateModbusLabel();
        ui->statusbar->showMessage(QStringLiteral("Modbus 坏帧：%1").arg(why), 2500);
    });
```

串口/TCP 的字节入口不用动，`feed()` 调用原地保留。

### 4.2 主站卡片（代码构建，不改 .ui）

放在 `initMqttCard()` 之后调用，插进 `mainLayout` 的 index 3：

```cpp
void MainWindow::initModbusCard()
{
    m_modbusCard = new QGroupBox(QStringLiteral("数据采集 · Modbus RTU 主站"), this);
    // 从站地址 1~247 / 寄存器 0~65535 / 周期 50~60000ms
    m_modbusAddr   = new QSpinBox(...); m_modbusAddr->setRange(1, 247);   m_modbusAddr->setValue(1);
    m_modbusReg    = new QSpinBox(...); m_modbusReg->setRange(0, 65535);  m_modbusReg->setValue(0);
    m_modbusPeriod = new QSpinBox(...); m_modbusPeriod->setRange(50, 60000);
                                        m_modbusPeriod->setValue(1000);
                                        m_modbusPeriod->setSuffix(" ms");
    m_modbusButton = new QPushButton(QStringLiteral("开始轮询"), m_modbusCard);
    connect(m_modbusButton, &QPushButton::clicked, this, &MainWindow::on_modbusButton_clicked);

    m_pollTimer = new QTimer(this);
    connect(m_pollTimer, &QTimer::timeout, this, &MainWindow::sendModbusPoll);

    ui->mainLayout->insertWidget(3, m_modbusCard);   // MQTT 之后、波形之前
}
```

### 4.3 轮询与发送

```cpp
void MainWindow::on_modbusButton_clicked()
{
    if (m_pollTimer->isActive()) { m_pollTimer->stop(); ... return; }
    if (!m_serial->isOpen() && !m_tcp->isConnected()) { /* 提示未连接 */ return; }
    m_pollTimer->start(m_modbusPeriod->value());
    sendModbusPoll();                    // 立即发第一帧，不等一个周期
}

void MainWindow::sendModbusPoll()
{
    QByteArray req = ModbusRtuParser::buildReadHoldings(
        quint8(m_modbusAddr->value()), quint16(m_modbusReg->value()), 1);
    if (m_serial->isOpen())          m_serial->write(req);
    else if (m_tcp->isConnected())   m_tcp->send(req);
    else { m_pollTimer->stop(); return; }   // 连接掉了别空转
}
```

### 4.4 波特率要喂给解析器

静默窗口按波特率算，打开串口时设置：

```cpp
m_parser->setBaudRate(ui->botelvBox->currentData().toInt());
```

TCP 没有波特率概念，连上时设为 0（用固定 10ms）：

```cpp
connect(m_tcp, &TcpClient::connected, this, [this](const QString &peer) {
    m_parser->reset();
    m_parser->setBaudRate(0);
    ...
});
```

### 4.5 切换数据源必须停轮询

否则串口关了还在往串口写：

```cpp
void MainWindow::setSourceUi(int index)
{
    if (m_pollTimer && m_pollTimer->isActive()) {
        m_pollTimer->stop();
        m_modbusButton->setText(QStringLiteral("开始轮询"));
    }
    ...
}
```

注意 `setSourceUi` 在构造函数早期也会被调用，那时卡片还没建，所有控件访问都要判空。

### 4.6 "查询一次"改成发 03 请求

原来发 `"?"` 的约定作废：

```cpp
void MainWindow::on_searchButton_clicked()
{
    if (!m_serial->isOpen() && !m_tcp->isConnected()) { /* 提示 */ return; }
    m_pendingLog = true;        // 下一帧响应入库
    sendModbusPoll();
}
```

---

## 五、步骤 3：AOSimulator 做从站

### 5.1 复制解析器

```bash
cp AOMonitor/modbusrtu.h   AOSimulator/
cp AOMonitor/modbusrtu.cpp AOSimulator/
```

### 5.2 从站服务要点（`modbusslaveserver.cpp`）

- `QTcpServer` 监听，每个连接配一个 `ModbusRtuParser(Role::Slave)`
- `readyRead → parser->feed()`，解析出请求后按功能码回帧：

```cpp
if (frame.func == 0x03 || frame.func == 0x04) {
    quint16 start = (d[0]<<8)|d[1];
    quint16 count = (d[2]<<8)|d[3];
    QList<quint16> vals;
    for (quint16 i = 0; i < count; ++i) vals.append(m_regs.value(start + i, 0));
    sock->write(ModbusRtuParser::buildReadResponse(frame.addr, frame.func, vals));
}
```

- 寄存器 0 = AO，定时用正弦+噪声刷新，模拟真实光敏曲线
- 地址不匹配 → **不响应**（Modbus 规范，不是回异常）
- 不支持的功能码 → 回异常 `func | 0x80` + 异常码 `0x01`
- 数量 >125 或 `byteCount != count*2` → 异常码 `0x03`

### 5.3 命令行入口（`main.cpp`）

```cpp
QCommandLineOption modbusOpt(QStringList() << "modbus",
    "Modbus 从站监听端口（缺省：RTU over TCP 9502 / 加 --mbap 9503）", "port");
QCommandLineOption slaveIdOpt(QStringList() << "slave-id",
    "从站地址 1~247（默认 1）", "id", "1");

if (parser.isSet(modbusOpt)) {
    ModbusSlaveServer::Config cfg;
    cfg.port = port > 0 ? port : (mbap ? 9503 : 9502);   // 取最后一个 ':' 之后；空则按链路取缺省
    cfg.mbap = mbap;
    cfg.slaveId = qBound(1, ..., 247);
    ModbusSlaveServer server(cfg);
    QObject::connect(&server, &ModbusSlaveServer::log, /* 打到 stdout */);
    if (!server.listen()) return 1;
    return QApplication::exec();
}
```

---

## 六、步骤 4：CMake 注册

### AOMonitor

```cmake
qt_add_executable(AoMonitor
    ...
    modbusrtu.cpp
    modbusrtu.h
    tcpclient.cpp
    ...
)

qt_add_executable(aomonitor_modbus_tests
    tests/test_modbusrtu.cpp
    modbusrtu.cpp
    modbusrtu.h
)
target_link_libraries(aomonitor_modbus_tests PRIVATE Qt6::Core Qt6::Test)
target_include_directories(aomonitor_modbus_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_modbus_tests)
add_test(NAME aomonitor_modbus_tests COMMAND aomonitor_modbus_tests)
```

`set_tests_properties(...)` 里要加上新目标名，否则 offscreen 插件找不到，测试直接 fail-fast。

### AOSimulator

```cmake
qt_add_executable(AOSimulator
    ...
    modbusrtu.cpp
    modbusrtu.h
    modbusslaveserver.cpp
    modbusslaveserver.h
)
```

---

## 七、步骤 5：单元测试覆盖点

`tests/test_modbusrtu.cpp`，23 个用例：

| 类别 | 用例 |
|---|---|
| CRC | 5 个标准向量（`01 03 00 00 00 0A` → `0xCDC5` 等） |
| 组帧 | 03 读、06 写、10 写多、响应、异常 |
| 解析 | 03 响应单/多寄存器、06 回显、异常帧、Slave 角色请求 |
| 边界 | 半包跨批、多帧粘连、前导噪声、坏 CRC、静默失步恢复、reset |

跑法见下节。

---

## 八、构建与测试命令

### CMD

```bat
set PATH=D:\Qt\6.8.3\mingw_64\bin;D:\Qt\Tools\mingw1310_64\bin;%PATH%

cd /d D:\project\QT\AOMonitor
cmake --build build
cd build
ctest --output-on-failure
```

```bat
cd /d D:\project\QT\AOSimulator
cmake --build build
cd build
ctest --output-on-failure
```

### Git Bash

```bash
export PATH="/d/Qt/6.8.3/mingw_64/bin:/d/Qt/Tools/mingw1310_64/bin:$PATH"

cd /d/project/QT/AOMonitor && cmake --build build
cd build && ctest --output-on-failure
```

只跑 Modbus：

```bash
ctest -R modbus --output-on-failure
```

预期：AOMonitor 4/4 通过（ASCII 28 + TCP 7 + Modbus 23 + MQTT 11 用例）。

---

## 九、联调步骤

### 第一步：起从站

CMD：

```bat
cd /d D:\project\QT\AOSimulator
build\AOSimulator.exe --modbus --slave-id 1 --mbap
```

Git Bash：

```bash
cd /d/project/QT/AOSimulator
./build/AOSimulator.exe --modbus --slave-id 1 --mbap
```

预期输出（MBAP 从站缺省 9503；不带 `--mbap` 的 RTU over TCP 缺省 9502）：

```
[modbus] 从站已启动 0.0.0.0:9503 · slave=1 · 寄存器 0 = AO
```

### 第二步：起主站

打开 `AoMonitor.exe`，**整个链路都在 Modbus 卡片里配**（顶部设备卡不用管）：

1. 数据源选 **Modbus**
2. Modbus 卡片「链路」下拉选 **`TCP·MBAP`**（标准 Modbus TCP）或 **`TCP·RTU`**（RTU 帧套 TCP）
3. 卡片第二行出现端点：主机 `127.0.0.1`、端口**跟着链路自动切**（`TCP·MBAP`→`9503`，`TCP·RTU`→`9502`）
4. 点【连接】（按钮变【断开】即已连上）
5. 从站 `1`、寄存器 `0`、周期 `200 ms`（默认）、超时 `100 ms`（默认），点【开始轮询】

> 忘了先点【连接】也没关系：点【开始轮询】会先自动连，连上后自动开轮。
> 串口从站则链路选 `串口 RTU`，回到顶部设备卡选串口/波特率并【打开串口】。

预期：AO 数字每秒跳一次，两个波形同步滚动；卡片状态行显示
`轮询中 · TCP 127.0.0.1:9503 TCP/MBAP · 正常帧 N · 异常/坏帧 0 · 重发 0 超时 0`。

### 第三步：无头自动联调（CI/无人值守）

Git Bash：

```bash
cd /d/project/QT/AOMonitor/build
export QT_QPA_PLATFORM=offscreen
export QT_PLUGIN_PATH="/d/Qt/6.8.3/mingw_64/plugins"
AO_MODBUS_TCP=1 AO_MODBUS_HOST=127.0.0.1 AO_MODBUS_PORT=9503 AO_MODBUS_POLL=1 AO_MODBUS_DEBUG=1 timeout 7 ./AoMonitor.exe
```

CMD（没有 timeout，用 start /wait 或手动 Ctrl+C）：

```bat
cd /d D:\project\QT\AOMonitor\build
set QT_QPA_PLATFORM=offscreen
set QT_PLUGIN_PATH=D:\Qt\6.8.3\mingw_64\plugins
set AO_MODBUS_TCP=1
set AO_MODBUS_HOST=127.0.0.1
set AO_MODBUS_PORT=9503
set AO_MODBUS_POLL=1
set AO_MODBUS_DEBUG=1
AoMonitor.exe
```

预期 stderr：

```
[modbus] value=1890
[modbus] value=2803
[modbus] value=3255
```

从站侧同时打印：

```
[modbus] 03 读 reg=0 cnt=1 → 1890
```

两边数值逐条对应即链路成功。

### 第四步：纯协议验证（不启 GUI）

```bash
python - <<'EOF'
import socket, struct
def crc16(d):
    c = 0xFFFF
    for b in d:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return c & 0xFFFF
p = struct.pack('>BBHH', 1, 3, 0, 1)
s = socket.create_connection(('127.0.0.1', 9503), timeout=3)
s.sendall(p + struct.pack('<H', crc16(p)))
r = s.recv(64)
print(r.hex(' '), 'crc_ok=', crc16(r[:-2]) == (r[-2] | r[-1] << 8))
EOF
```

预期 `01 03 02 xx xx lo hi crc_ok= True`。

---

## 十、排错表

| 现象 | 原因 | 处理 |
|---|---|---|
| 状态行一直是「正常帧 0」 | 从站地址不匹配 | 主站「从站」改成与 `--slave-id` 一致 |
| 一直报「坏帧 CRC 校验失败」 | 波特率/校验位不一致，或对端不是 RTU | 串口 8-N-1；确认对端发的是 RTU 不是 ASCII |
| 报「帧间静默超时」 | 半帧被丢弃后重新拼 | 检查波特率设置；TCP 场景正常可忽略 |
| 响应值恒为 0 | 寄存器地址写错 | 默认 0；确认固件里 AO 放在哪个寄存器 |
| 点开始轮询没反应 | 串口/TCP 都没连 | 先连数据源；切换数据源会自动停轮询 |
| 异常响应 `0x83 0x02` | 从站非法数据地址 | 寄存器号超出从站实现范围 |
| 异常响应 `0x85 0x01` | 功能码不支持 | 从站只实现了 03/04/06/10 |
| 曲线有假 0 点 | 异常帧被当成数据 | 解析器已拦（`exception` 不发 `frameParsed`） |
| 测试 `0xc0000139` | PATH 上别的软件 Qt 抢 DLL | 确认 `windeployqt` POST_BUILD 生效 |
| 串口下拉只有「蓝牙链接上的标准串行 COM5/COM6」 | USB-TTL（CH340）没被系统识别 | 换 USB 口/换线；`Get-PnpDevice -Class Ports` 看 CH340 是否 `Present` |
| 打开串口后一直没数据 | **从站是被动应答，自己不发任何字节** | 切数据源到 Modbus → 点【开始轮询】，先有请求才有响应 |
| 读了半天值都是 0 且无坏帧 | 板上跑的还是旧的 `$DATA` 版固件 | 读 Reg 3，回 `0xA92B` 才是 Modbus 版；否则重新编译下载 |

---

## 十一、与 STM32 固件对接

**已落地到 `9-2 串口发送+接收` 工程**。不需要新增硬件：USART1 现成，CRC 软件算，
3.5 字符静默用片上 TIM2，寄存器值就是 ADC1_IN0 的光敏读数。（只有上 RS485 多点总线才需要 MAX485。）

### 11.1 改动文件

| 文件 | 作用 |
|---|---|
| `Hardware/Modbus.c` / `.h` | 新增。TIM2 1ms 静默分帧、软件 CRC16、03/04/06/异常响应、寄存器表 |
| `Hardware/Serial.c` / `.h` | 改。USART1 中断把字节转给 `Modbus_RxByte`；加 `SERIAL_BAUD` 宏；删掉旧的 `$DATA` 行缓冲 |
| `User/main.c` | 改。主循环 `Modbus_Poll()` + 写寄存器；去掉 200ms 主动上报；OLED 第 4 行显示帧数/错误数 |
| `Project.uvprojx` | 登记 `Modbus.c/.h`（否则链接报 Undefined symbol） |

### 11.2 关键实现点

1. **接收**：USART1 中断只做一件事——`Modbus_RxByte(byte)` 入缓冲 + 清静默计时。CRC 和响应都在主循环做
2. **分帧**：TIM2 每 1ms 中断累加静默，`s_idleMs >= 4`（9600 下 3.5 字符≈3.65ms）且缓冲非空 → 置帧完成
3. **临界区**：`Modbus_Poll` 拷帧时只关 `USART_IT_RXNE`（不关全局中断），TIM2 照常跑
4. **校验**：软件 CRC16 0xA001，坏 CRC 静默丢弃（`errors++`）
5. **判址**：`frame[0] != SLAVE_ID` 直接 return，不回异常（规范：不是问我）
6. **功能码**：03/04 读、06 写单（回显）、其他回异常 01、地址越界回异常 02
7. **寄存器**：`Reg0=AO`、`Reg1=DO`、`Reg2=已应答帧数`、`Reg3=固件标识 0xA92B`；主循环 200ms 采一次 AO 写进去

### 11.3 为什么 CRC 不能直接用片上 CRC 单元

F103 的硬件 CRC 是 CRC-32（多项式 0x04C11DB7），Modbus 要的是 CRC-16/0xA001，**对不上**，
只能软件逐位算。9600 下 8 字节请求算一次只要几十微秒，完全够。这是面试常被追问的点。

### 11.4 验证方式（不接硬件也能验）

- 编译：`python tools\keil_verify_project_build.py`（armclang+armasm+armlink 全量，查未定义符号）
- 协议：把真实 `Modbus.c` 用桩件在 PC 上编译，喂帧比对响应（CRC/正常读/坏CRC/错地址/异常 01/02）
- 上板：`AOMonitor` 主站卡片 从站=1、寄存器=0、链路=RTU、串口 PA9/PA10，能读到随光照变化的 0~4095

### 11.5 上板"连不上"的三步定位（从现象直接缩小到一层）

换成从站模式后，最常见的误判是"以前打开串口就有数据，现在什么都没有，所以连不上"——
**RTU 从站上电后自己一个字节都不发**，必须主站先请求。按下面三步走，每步都能独立判定：

1. **口在不在**：设备卡串口下拉里，`COM5/COM6 蓝牙链接上的标准串行` 说明系统只认到蓝牙，
   CH340 没枚举上（`Get-PnpDevice -Class Ports` 里 `USB-SERIAL CH340` 为 `Unknown`/`Present=False`）。
   这时上位机怎么点都连不上，属于硬件层：换 USB 口、换线、别用只供电的线。
2. **固件是哪版**：主站读 **Reg 3**。回 `0xA92B` = 板上跑的是本版 Modbus 固件；
   回 0 或没响应 = 烧的还是旧的 `$DATA` 主动上报版（本工程 `CreateHexFile=1`，
   Rebuild 后 hex 在 `Objects\Project.hex`，别拿别处的旧 hex 烧）。
3. **帧对不对**：串口助手（9600-8-N-1）手发 `01 03 00 00 00 01 84 0A`，
   正常应答 `01 03 02 <AO高> <AO低> <CRC低> <CRC高>`（AO=0x073C 时是 `01 03 02 07 3C BA 65`）。
   - 有应答 → 固件和接线都没问题，问题在上位机侧（数据源没切到 Modbus / 从站地址不是 1 / 没点轮询）。
   - 无应答，OLED 上 AO/DO 还在跳 → 收方向断（TX/RX 接反、共地没接）。
   - 无应答且 OLED 不跳 → 程序没跑起来（供电/下载失败），别在协议层找了。

顺带两处易踩的操作细节：`AOMonitor` 的【开始轮询】在串口链路未打开时会**自动去打开**当前下拉端口
（省掉"先打开串口"这一步）；而**切换数据源会自动停轮询**，从串口源切到 Modbus 源之后必须再点一次【开始轮询】。

面试常问的点都在这段里：**为什么 RTU 用静默分帧而不是帧头**、**CRC 为什么低字节先发**、**地址不匹配为什么不回异常**（异常是"我知道你在问我，但我做不了"，地址不对是"不是在问我"）。

---

## 十二、超时重发（主站）

主站不能"发出去就不管"。工业现场串口/TCP 都可能丢帧，必须有超时 + 重发。

### 12.1 状态机（`ModbusRetryController`，纯逻辑可单测）

```
start(wire) ──► 发首帧 ──启动单发定时器(T)
                  │
      ┌───────────┴────────────┐
   收到匹配响应               T 到期且 retries < max
   onResponse()               第 N 次重发（同一帧，TCP 复用同一事务 ID）
      │                              │
   completed()                   T 到期且 retries == max
   取消在途重发                      │
                                 timedOut() → 记一次失败，等下一轮轮询
```

- 默认 **T=400ms，最多重发 3 次**（工业常用 200~500ms）。
- 收到异常响应（0x80+功能码）也算"回应了"——从站听懂了，只是做不了，不必重发。
- 地址不符的帧不算本轮响应，继续等。
- `abort()`：停轮询/断线/切数据源时调用，清掉在途重发。
- 上一轮还在等响应时，轮询定时器不再叠发新请求，避免事务 ID 与响应匹配错乱。

### 12.2 UI 控件

主站卡片新增三样：
- **超时**（ms）：默认 400，范围 50~60000
- **重发**（次）：默认 3，范围 0~10
- **链路**：`RTU` / `TCP/MBAP`

卡片状态行末尾显示 `重发 N 超时 M`，累计计数，一眼看出链路质量。

### 12.3 无人值守环境变量

| 变量 | 作用 | 默认 |
|---|---|---|
| `AO_MODBUS_TIMEOUT` | 超时 ms | 400 |
| `AO_MODBUS_RETRIES` | 重发次数 | 3 |
| `AO_MODBUS_TCP=1` | 启动即选 TCP/MBAP 链路 | 0（RTU） |
| `AO_MODBUS_POLL=1` | 启动 1.5s 后自动轮询 | 0 |

---

## 十三、Modbus TCP（MBAP）

标准 Modbus TCP 把 RTU 的从站地址挪进 7 字节 MBAP 头，**去掉 CRC**（TCP 已有校验）。

```
| 事务ID 2B | 协议ID 2B=0 | 长度 2B | 单元ID 1B | func 1B | data N B |
```
长度字段 = 单元ID(1) + PDU 字节数，即"长度字段之后还剩多少字节"。
例：03 读保持寄存器请求（unit=1, start=0, count=1）：
```
00 01  00 00  00 06  01  03 00 00 00 01
```
响应：`00 01 00 00 00 05 01 03 02 07 3C`

### 13.1 关键设计：帧体解析完全复用

MBAP 和 RTU 的 **PDU（func+data）完全相同**。所以不重写解析，只加一层转换：
- `ModbusTcpFramer::rtuToMbap(rtu, txId)`：RTU 去 addr 和 CRC，加 MBAP 头
- `ModbusTcpFramer::mbapToRtu(adu)`：拆 MBAP 头，unit 当 addr，PDU 补 CRC
- `ModbusRtuParser` 的 03/04/06/异常帧解析一行不改

### 13.2 字节流分帧（不能靠 3.5 字符静默）

RTU 靠 3.5 字符静默分帧，TCP 是字节流没有这个时间概念。`ModbusTcpFramer::feed()`
按 **MBAP 长度字段**切 ADU：
- 头不够 7B → 等下一批（支持半包）
- 一次 feed 来多个 ADU → 循环切出全部
- 协议 ID 非 0 / 长度越界 → 丢 1 字节重同步，继续找下一个合法 ADU

### 13.3 事务 ID 校验

每轮轮询事务 ID 递增；重发复用同一 ID。响应的事务 ID 与在途 ID 不符 = 上一轮超时后迟到的响应，直接丢弃，不误判成本轮成功。

### 13.4 AOSimulator 从站

```bash
# Modbus TCP（MBAP）从站，缺省 9503
AOSimulator.exe --modbus --slave-id 1 --mbap

# 默认 RTU over TCP（不加 --mbap），缺省 9502
AOSimulator.exe --modbus --slave-id 1
```
从站 `reply()` 统一出口：RTU 模式直接写 RTU 帧；MBAP 模式把 RTU 响应转成带同一事务 ID 的 ADU。

**图形界面已集成四种模式**（顶部「工作模式」下拉，切模式前先停止）：

| 模式 | 上位机侧 | 要点 |
|---|---|---|
| TCP 推流（Modbus RTU 帧） | 数据源 TCP + 链路 RTU，**不点轮询** | 从站主动推 03 响应帧，7 字节，`01 03 02 <hi> <lo> <crc>`；之前"全是坏帧"就是老 ASCII 推流接了 Modbus 解析器，现已统一 |
| Modbus RTU 从站 | TCP + RTU，**点轮询** | 被动应答 |
| Modbus TCP 从站 | TCP + TCP/MBAP，**点轮询** | 带 7B MBAP 头 |
| MQTT 设备农场 | AOMonitor 网关订阅 | 多设备并发/LWT |

TCP 推流的坏帧注入也改成 Modbus 语义：半包（前3+后4）、粘包（3帧21字节）、垃圾前缀（5字节）、坏 CRC 帧。

### 13.5 纯 Python 协议验证（不启 GUI）

```python
import socket, struct
s = socket.create_connection(('127.0.0.1', 9503), timeout=3)
def rx(n):
    b = b''
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise EOFError
        b += c
    return b
# 03 读寄存器 0：事务ID=1, 协议=0, 长度=6, unit=1
s.sendall(bytes.fromhex('0001 0000 0006 01 03 0000 0001'))
tid, pid, ln = struct.unpack('>HHH', rx(6))
body = rx(ln)                    # [unit][func][byteCount][valHi][valLo]
print('AO =', struct.unpack('>H', body[3:5])[0])
s.close()
```
注意：`recv()` 不保证读满，必须循环 rx(n)；直接 `recv(7)` 会拿到半截头导致 `struct.error`。

---

## 十四、遗留与可扩展

- `frameparser.h/.cpp` 已从主程序摘除，但仍被两个旧测试目标引用。等确认不再需要 ASCII 协议后可以连测试一起删。
- 目前只读 1 个寄存器。要一次读多个，把 `buildReadHoldings(addr, reg, 1)` 的 `1` 改成 N，响应解析已支持多寄存器（`registers` 列表）。
- **STM32 固件已改成 Modbus 从站**（`9-2` 工程，见第十一章），原 ASCII `$DATA` 上报已移除；需要 ASCII 调试版可从 `main.c.ascii.bak` / `Serial.c.ascii.bak` 回滚。
- 固件只读 1 个寄存器就够用；06 写单寄存器已实现但 AO 会被主循环覆盖，若要真正可写需在主循环里区分"本地采样值"和"主站写入值"。
