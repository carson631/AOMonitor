#ifndef MODBUSRTU_H
#define MODBUSRTU_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

// Modbus RTU 帧解析 / 组帧 —— 纯逻辑类，不依赖 Widget，可脱离界面单测。
//
// 帧格式（RTU，二进制，无帧头帧尾）：
//   | 从站地址 1B | 功能码 1B | 数据 N B | CRC低 1B | CRC高 1B |
//   CRC 初值 0xFFFF，多项式 0xA001（反射形式的 0x8005），低字节先发。
//
// 切帧策略（RTU 靠 3.5 字符静默分帧，但字节流里没有时间戳）：
//   1) 长度推断：按角色 + 功能码算出预期帧长，凑够就验 CRC，通过立即出帧；
//   2) 静默超时：超过 3.5 字符时间仍有残字节 → 判失步，整批丢弃重新同步。
//   1 为主、2 为兜底，兼顾"立即出帧"和"坏帧后恢复"。
//
// 角色：
//   Master —— AOMonitor 主动轮询，收到的是从站响应（03/04/06/10/异常）
//   Slave  —— AOSimulator/STM32，收到的是主站请求（03/04/01/02/05/06/10）
//   Auto   —— 两种都试，CRC 通过的胜出（被动监听用）
class ModbusFrame
{
public:
    quint8 addr = 0;                  // 从站地址
    quint8 func = 0;                  // 功能码（异常帧为请求功能码 | 0x80）
    bool exception = false;           // 是否异常响应
    quint8 exCode = 0;                // 异常码（exception 为 true 时有效）
    QByteArray data;                  // 功能码之后、CRC 之前的原始数据
    QList<quint16> registers;         // 03/04 响应解出的寄存器值（大端）
    qint64 value = 0;                 // 第一个寄存器值 —— 本项目的 AO 光照值
    bool crcOk = false;               // CRC 校验结果
    QByteArray raw;                   // 完整帧（含 CRC），便于日志/调试

    QString describe() const;         // 一行可读描述，给日志用
};

class ModbusRtuParser : public QObject
{
    Q_OBJECT

public:
    enum class Role { Master, Slave, Auto };

    explicit ModbusRtuParser(QObject *parent = nullptr);

    // ---- 静态工具：CRC 与组帧 ----
    static quint16 crc16(const QByteArray &bytes);          // 对整帧（含末尾2字节CRC位）计算，结果0表示CRC正确
    static quint16 crc16Of(const QByteArray &payload);      // 只对数据部分算 CRC
    static QByteArray appendCrc(const QByteArray &payload); // payload + CRC低 + CRC高
    static bool validCrc(const QByteArray &frame);          // 帧长>=4 且 CRC 正确

    static QByteArray buildReadHoldings(quint8 addr, quint16 start, quint16 count);   // 03 读保持寄存器
    static QByteArray buildReadInputs(quint8 addr, quint16 start, quint16 count);     // 04 读输入寄存器
    static QByteArray buildWriteSingle(quint8 addr, quint16 reg, quint16 value);      // 06 写单寄存器
    static QByteArray buildWriteMultiple(quint8 addr, quint16 start,
                                         const QList<quint16> &values);               // 10 写多寄存器

    // 组响应帧（从站用）：03/04 读寄存器响应
    static QByteArray buildReadResponse(quint8 addr, quint8 func,
                                        const QList<quint16> &values);
    static QByteArray buildException(quint8 addr, quint8 func, quint8 exCode);        // 异常响应

    // 4 位定宽显示（12 位 ADC 满量程 4095），零填充防位数跳动
    static QString formatValue(qint64 v);

    // ---- 实例：字节流切帧 ----
    void feed(const QByteArray &bytes);
    void reset();
    void setRole(Role role) { m_role = role; }
    void setBaudRate(int baud);        // 用于算 3.5 字符静默；<=0 时用 10ms 固定值（TCP）
    int buffered() const { return m_rx.size(); }

signals:
    // 每解析出一帧有效数据发一次，参数是第一个寄存器值（复用原 frameParsed 链路）
    void frameParsed(qint64 value);
    // 完整解析结果，给需要看地址/功能码/异常码的地方
    void frameDecoded(const ModbusFrame &frame);
    // 坏帧（CRC 错 / 长度不符 / 非法功能码），日志用
    void badFrame(const QByteArray &raw, const QString &why);

private:
    void parseFrames();
    // 按角色和功能码推断帧长；-1 表示数据不足无法判断
    int expectedLength(const QByteArray &buf, Role role) const;
    bool decodeFrame(const QByteArray &raw, ModbusFrame &out) const;

    QByteArray m_rx;
    QElapsedTimer m_idle;              // 最近一次 feed 的时间，判 3.5 字符静默
    Role m_role = Role::Master;
    int m_baud = 9600;
    static constexpr int kMaxBuffer = 4096;
};

// ---------- Modbus TCP（MBAP）分帧 / 转换 ----------
//
// Modbus TCP 的 ADU = MBAP 头(7B) + PDU(func+data)，没有 CRC，从站地址放进 MBAP 的 Unit ID。
//   | 事务ID 2B | 协议ID 2B(=0) | 长度 2B | 单元ID 1B | func 1B | data N B |
//   长度 = 单元ID(1) + PDU 字节数，即"长度字段之后还剩多少字节"。
//
// 帧体（func+data）与 RTU 完全相同，所以这里只做两件事：
//   1) 字节流按 MBAP 长度字段切 ADU（TCP 是字节流，不能靠 3.5 字符静默）
//   2) ADU <-> RTU 互转，转换后仍交给 ModbusRtuParser 做业务解析/CRC
// 这样 03/04/06/异常帧的解析逻辑一行都不用改。
class ModbusTcpFramer : public QObject
{
    Q_OBJECT

public:
    struct MbapAdu {
        quint16 txId = 0;         // 事务 ID
        quint8  unitId = 0;       // 单元 ID（= RTU 的从站地址）
        QByteArray pdu;           // func + data，不含 CRC
        QByteArray raw;           // 完整 ADU（含 MBAP 头）
    };

    explicit ModbusTcpFramer(QObject *parent = nullptr);

    // RTU 帧(addr+func+data+crc) → MBAP ADU；txId 由调用方给（重发时复用同一个）
    static QByteArray rtuToMbap(const QByteArray &rtuFrame, quint16 txId);
    // MBAP ADU → RTU 帧(unit+pdu+crc)，可直接喂 ModbusRtuParser::feed()
    static QByteArray mbapToRtu(const QByteArray &adu);
    // 拆 MBAP 头；false 表示协议 ID 非 0 或长度字段越界（非法 ADU）
    static bool parseMbap(const QByteArray &adu, MbapAdu &out);

    void feed(const QByteArray &bytes);   // 累积字节流，切出一个个完整 ADU
    void reset();
    int buffered() const { return m_rx.size(); }

signals:
    void aduReady(const QByteArray &adu, quint16 txId, quint8 unitId);
    void badAdu(const QByteArray &raw, const QString &why);

private:
    QByteArray m_rx;
    static constexpr int kMaxAdu = 260;   // MBAP 长度字段 16 位，但实际 PDU 不会超过 253
};

// ---------- 主站超时重发状态机 ----------
//
// RTU 没有事务 ID，靠"发出后 T 秒内没等到匹配响应"判断丢帧；TCP 靠事务 ID 也能复用同一套。
// 行为：start() 发首帧 → T 内 onResponse() 则 completed()；否则每 T 重发一次，
// 最多 maxRetries 次，耗尽后 timedOut()。所有要发出去的帧（首帧+重发）统一走 sendFrame()。
//
// 用 QTimer 单触发，QTest 里 qWait 即可验证，不依赖界面。
class ModbusRetryController : public QObject
{
    Q_OBJECT

public:
    explicit ModbusRetryController(QObject *parent = nullptr);

    void configure(int timeoutMs, int maxRetries);
    void start(const QByteArray &wireFrame);   // 开始一轮：发首帧并启动超时
    void onResponse();                         // 收到匹配响应：停表、结束本轮
    void abort();                              // 断线/停轮询：清状态，不重发

    bool active() const { return m_active; }
    int  retryCount() const { return m_retries; }
    int  timeoutMs() const { return m_timeoutMs; }
    int  maxRetries() const { return m_maxRetries; }

signals:
    void sendFrame(const QByteArray &frame);   // 首帧 + 每次重发都要真正写出
    void retryScheduled(int attempt);          // 第 attempt 次重发（1-based）
    void timedOut(int attempts);               // 重发耗尽（attempts = 已重发次数）
    void completed();                          // 收到响应，本轮结束

private slots:
    void onTimeout();

private:
    QTimer *m_timer = nullptr;
    QByteArray m_wireFrame;                    // 已封装好的线上帧（RTU 或 MBAP）
    int m_timeoutMs = 100;                     // 9600 下一帧往返约 25ms，100ms 留 4 倍余量
    int m_maxRetries = 3;
    int m_retries = 0;
    bool m_active = false;
};

// 让 QSignalSpy / 跨线程 queued 连接能携带完整帧信息
Q_DECLARE_METATYPE(ModbusFrame)
Q_DECLARE_METATYPE(ModbusTcpFramer::MbapAdu)

#endif // MODBUSRTU_H
