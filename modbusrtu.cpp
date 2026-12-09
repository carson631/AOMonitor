#include "modbusrtu.h"

#include <QDebug>

QString ModbusFrame::describe() const
{
    QString s = QStringLiteral("addr=%1 func=0x%2")
                    .arg(addr).arg(func, 2, 16, QLatin1Char('0'));
    if (exception)
        s += QStringLiteral(" EXCEPTION=%1").arg(exCode);
    if (!registers.isEmpty()) {
        QStringList vals;
        for (quint16 r : registers)
            vals << QString::number(r);
        s += QStringLiteral(" regs=[%1]").arg(vals.join(QLatin1Char(',')));
    }
    s += crcOk ? QStringLiteral(" crc=OK") : QStringLiteral(" crc=BAD");
    return s;
}

// ---------- CRC16 / 组帧 ----------

quint16 ModbusRtuParser::crc16Of(const QByteArray &payload)
{
    quint16 crc = 0xFFFF;
    for (char ch : payload) {
        crc ^= static_cast<quint8>(ch);
        for (int i = 0; i < 8; ++i) {
            if (crc & 0x0001)
                crc = static_cast<quint16>((crc >> 1) ^ 0xA001);
            else
                crc = static_cast<quint16>(crc >> 1);
        }
    }
    return crc;
}

quint16 ModbusRtuParser::crc16(const QByteArray &bytes)
{
    // 对整帧计算（末尾两字节是发过来的 CRC）：正确帧结果是 0
    return crc16Of(bytes);
}

QByteArray ModbusRtuParser::appendCrc(const QByteArray &payload)
{
    QByteArray out = payload;
    const quint16 crc = crc16Of(payload);
    out.append(static_cast<char>(crc & 0xFF));        // 低字节先发
    out.append(static_cast<char>((crc >> 8) & 0xFF));
    return out;
}

bool ModbusRtuParser::validCrc(const QByteArray &frame)
{
    return frame.size() >= 4 && crc16(frame) == 0;
}

QByteArray ModbusRtuParser::buildReadHoldings(quint8 addr, quint16 start, quint16 count)
{
    QByteArray p;
    p.reserve(6);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(0x03));
    p.append(static_cast<char>((start >> 8) & 0xFF));
    p.append(static_cast<char>(start & 0xFF));
    p.append(static_cast<char>((count >> 8) & 0xFF));
    p.append(static_cast<char>(count & 0xFF));
    return appendCrc(p);
}

QByteArray ModbusRtuParser::buildReadInputs(quint8 addr, quint16 start, quint16 count)
{
    QByteArray p;
    p.reserve(6);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(0x04));
    p.append(static_cast<char>((start >> 8) & 0xFF));
    p.append(static_cast<char>(start & 0xFF));
    p.append(static_cast<char>((count >> 8) & 0xFF));
    p.append(static_cast<char>(count & 0xFF));
    return appendCrc(p);
}

QByteArray ModbusRtuParser::buildWriteSingle(quint8 addr, quint16 reg, quint16 value)
{
    QByteArray p;
    p.reserve(6);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(0x06));
    p.append(static_cast<char>((reg >> 8) & 0xFF));
    p.append(static_cast<char>(reg & 0xFF));
    p.append(static_cast<char>((value >> 8) & 0xFF));
    p.append(static_cast<char>(value & 0xFF));
    return appendCrc(p);
}

QByteArray ModbusRtuParser::buildWriteMultiple(quint8 addr, quint16 start,
                                               const QList<quint16> &values)
{
    QByteArray p;
    p.reserve(7 + values.size() * 2);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(0x10));
    p.append(static_cast<char>((start >> 8) & 0xFF));
    p.append(static_cast<char>(start & 0xFF));
    p.append(static_cast<char>((values.size() >> 8) & 0xFF));
    p.append(static_cast<char>(values.size() & 0xFF));
    p.append(static_cast<char>(values.size() * 2));     // byte count
    for (quint16 v : values) {
        p.append(static_cast<char>((v >> 8) & 0xFF));
        p.append(static_cast<char>(v & 0xFF));
    }
    return appendCrc(p);
}

QByteArray ModbusRtuParser::buildReadResponse(quint8 addr, quint8 func,
                                              const QList<quint16> &values)
{
    QByteArray p;
    p.reserve(3 + values.size() * 2);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(func));
    p.append(static_cast<char>(values.size() * 2));
    for (quint16 v : values) {
        p.append(static_cast<char>((v >> 8) & 0xFF));
        p.append(static_cast<char>(v & 0xFF));
    }
    return appendCrc(p);
}

QByteArray ModbusRtuParser::buildException(quint8 addr, quint8 func, quint8 exCode)
{
    QByteArray p;
    p.reserve(3);
    p.append(static_cast<char>(addr));
    p.append(static_cast<char>(static_cast<quint8>(func | 0x80)));
    p.append(static_cast<char>(exCode));
    return appendCrc(p);
}

QString ModbusRtuParser::formatValue(qint64 v)
{
    return QStringLiteral("%1").arg(v, 4, 10, QLatin1Char('0'));
}

// ---------- 字节流切帧 ----------

ModbusRtuParser::ModbusRtuParser(QObject *parent)
    : QObject(parent)
{
    m_idle.start();
}

void ModbusRtuParser::setBaudRate(int baud)
{
    m_baud = baud;
}

void ModbusRtuParser::reset()
{
    m_rx.clear();
    m_idle.restart();
}

void ModbusRtuParser::feed(const QByteArray &bytes)
{
    if (bytes.isEmpty())
        return;

    // 3.5 字符静默到期还有残字节 → 上一帧已失步，丢掉重来
    const qint64 charMs = m_baud > 0
                              ? (qint64)(3500.0 * 11.0 / m_baud)  // 3.5 * 11bit * 1000 / baud
                              : 10;                                // TCP 无波特率概念，固定 10ms
    if (!m_rx.isEmpty() && m_idle.elapsed() > charMs) {
        emit badFrame(m_rx, QStringLiteral("帧间静默超时，丢弃残字节重新同步"));
        m_rx.clear();
    }
    m_idle.restart();

    m_rx += bytes;
    if (m_rx.size() > kMaxBuffer)
        m_rx.remove(0, m_rx.size() - kMaxBuffer);
    parseFrames();
}

// 按角色 + 功能码推断帧长；-1 = 数据不足，暂时判断不了
int ModbusRtuParser::expectedLength(const QByteArray &buf, Role role) const
{
    if (buf.size() < 2)
        return -1;
    const quint8 func = static_cast<quint8>(buf[1]);

    if (func & 0x80)                       // 异常响应：addr func excode crcLo crcHi
        return 5;

    // 主站收到的是响应帧
    if (role == Role::Master) {
        switch (func) {
        case 0x01: case 0x02: case 0x03: case 0x04: {
            if (buf.size() < 3) return -1;
            const quint8 byteCount = static_cast<quint8>(buf[2]);
            if (byteCount == 0 || byteCount > 250) return -1;
            return 3 + byteCount + 2;       // addr func byteCount data... crc
        }
        case 0x05: case 0x06: case 0x0F: case 0x10:
            return 8;                       // 写操作响应回显 8 字节
        default:
            return -1;
        }
    }

    // 从站收到的是请求帧
    if (role == Role::Slave) {
        switch (func) {
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
            return 8;
        case 0x0F: case 0x10: {
            if (buf.size() < 7) return -1;
            const quint8 byteCount = static_cast<quint8>(buf[6]);
            if (byteCount == 0 || byteCount > 250) return -1;
            return 7 + byteCount + 2;
        }
        default:
            return -1;
        }
    }

    // Auto：取两种角色推断里"当前字节已够"且较短的那个，CRC 会做最终裁决
    const int m = expectedLength(buf, Role::Master);
    const int s = expectedLength(buf, Role::Slave);
    if (m < 0) return s;
    if (s < 0) return m;
    return qMin(m, s);
}

bool ModbusRtuParser::decodeFrame(const QByteArray &raw, ModbusFrame &out) const
{
    if (!validCrc(raw))
        return false;

    out.addr = static_cast<quint8>(raw[0]);
    out.func = static_cast<quint8>(raw[1]);
    out.exception = (out.func & 0x80) != 0;
    out.data = raw.mid(2, raw.size() - 4);
    out.raw = raw;
    out.crcOk = true;

    if (out.exception) {
        if (out.data.size() < 1)
            return false;
        out.exCode = static_cast<quint8>(out.data[0]);
        return true;
    }

    // 03/04 响应：data = byteCount + 2N 字节寄存器值（大端）
    if ((out.func == 0x03 || out.func == 0x04) && out.data.size() >= 3) {
        const int byteCount = static_cast<quint8>(out.data[0]);
        if (byteCount == out.data.size() - 1 && byteCount % 2 == 0) {
            for (int i = 1; i + 1 < out.data.size(); i += 2) {
                const quint16 reg = static_cast<quint16>(
                            (static_cast<quint8>(out.data[i]) << 8)
                            | static_cast<quint8>(out.data[i + 1]));
                out.registers.append(reg);
            }
            if (!out.registers.isEmpty())
                out.value = out.registers.first();
        }
    }

    // 06 写单寄存器响应：data = regAddr(2) + value(2)，取写入值作为 value
    if (out.func == 0x06 && out.data.size() >= 4) {
        out.value = (static_cast<quint8>(out.data[2]) << 8)
                    | static_cast<quint8>(out.data[3]);
    }

    return true;
}

void ModbusRtuParser::parseFrames()
{
    for (;;) {
        if (m_rx.size() < 2)
            return;

        bool handled = false;
        for (int pos = 0; pos + 2 <= m_rx.size(); ++pos) {
            const QByteArray candidate = m_rx.mid(pos);
            const int len = expectedLength(candidate, m_role);
            if (len < 0 || pos + len > m_rx.size())
                continue;                              // 半包或推断不出，试下一个起点

            const QByteArray raw = m_rx.mid(pos, len);
            ModbusFrame frame;
            if (!decodeFrame(raw, frame)) {
                // CRC 失败：只跳过这个起点，不删缓冲。噪声字节可能伪装成一个
                // "看起来长度合法"的伪帧，直接删会把后面的真帧一起吞掉。
                emit badFrame(raw, QStringLiteral("CRC 校验失败或帧格式非法"));
                continue;
            }
            if (pos > 0)
                emit badFrame(m_rx.left(pos),
                              QStringLiteral("丢弃前导噪声 %1 字节").arg(pos));
            m_rx.remove(0, pos + len);
            emit frameDecoded(frame);
            if (!frame.exception)                      // 异常帧只报状态，不出数值
                emit frameParsed(frame.value);
            handled = true;
            break;
        }
        if (!handled)
            return;                                    // 没有完整可验的帧，等下一批
    }
}

// ---------- Modbus TCP（MBAP）分帧 / 转换 ----------

static quint16 be16(const QByteArray &b, int off)
{
    return static_cast<quint16>((static_cast<quint8>(b[off]) << 8)
                                | static_cast<quint8>(b[off + 1]));
}

static void putBe16(QByteArray &b, quint16 v)
{
    b.append(static_cast<char>((v >> 8) & 0xFF));
    b.append(static_cast<char>(v & 0xFF));
}

ModbusTcpFramer::ModbusTcpFramer(QObject *parent)
    : QObject(parent)
{
}

QByteArray ModbusTcpFramer::rtuToMbap(const QByteArray &rtuFrame, quint16 txId)
{
    // RTU: addr | func | data... | crcLo | crcHi   →   MBAP: txid proto len unit | func data
    // 至少 addr+func+crc(2) = 4 字节
    if (rtuFrame.size() < 4)
        return QByteArray();

    const QByteArray pdu = rtuFrame.mid(1, rtuFrame.size() - 3);  // 去 addr 和末尾 CRC
    const quint8 unitId = static_cast<quint8>(rtuFrame[0]);

    QByteArray out;
    out.reserve(7 + pdu.size());
    putBe16(out, txId);
    putBe16(out, 0);                                   // 协议 ID = 0（Modbus）
    putBe16(out, static_cast<quint16>(1 + pdu.size())); // 长度 = unitId(1) + PDU
    out.append(static_cast<char>(unitId));
    out += pdu;
    return out;
}

bool ModbusTcpFramer::parseMbap(const QByteArray &adu, MbapAdu &out)
{
    if (adu.size() < 8)                                // 7B 头 + 至少 func + 1B data
        return false;
    if (be16(adu, 2) != 0)                             // 协议 ID 必须为 0
        return false;
    const quint16 len = be16(adu, 4);
    if (len < 2 || len > 254)                          // unitId + PDU 至少 2 字节
        return false;
    if (adu.size() < 6 + len)                          // 头没收全
        return false;

    out.txId = be16(adu, 0);
    out.unitId = static_cast<quint8>(adu[6]);
    out.pdu = adu.mid(7, len - 1);
    out.raw = adu.left(6 + len);
    return true;
}

QByteArray ModbusTcpFramer::mbapToRtu(const QByteArray &adu)
{
    MbapAdu m;
    if (!parseMbap(adu, m))
        return QByteArray();

    QByteArray rtu;
    rtu.reserve(1 + m.pdu.size() + 2);
    rtu.append(static_cast<char>(m.unitId));
    rtu += m.pdu;
    return ModbusRtuParser::appendCrc(rtu);
}

void ModbusTcpFramer::feed(const QByteArray &bytes)
{
    if (bytes.isEmpty())
        return;
    m_rx += bytes;
    if (m_rx.size() > kMaxAdu * 4)
        m_rx.remove(0, m_rx.size() - kMaxAdu * 4);

    for (;;) {
        if (m_rx.size() < 7)
            return;                                    // 头都不够，等下一批

        const quint16 proto = be16(m_rx, 2);
        if (proto != 0) {
            emit badAdu(m_rx.left(8), QStringLiteral("MBAP 协议 ID 非 0，丢 1 字节重同步"));
            m_rx.remove(0, 1);
            continue;
        }
        const quint16 len = be16(m_rx, 4);
        if (len < 2 || len > 254) {
            emit badAdu(m_rx.left(8), QStringLiteral("MBAP 长度字段越界，丢 1 字节重同步"));
            m_rx.remove(0, 1);
            continue;
        }
        const int total = 6 + len;                     // 6B（头到长度字段）+ len
        if (m_rx.size() < total)
            return;                                    // 半包，等下一批

        const QByteArray adu = m_rx.left(total);
        m_rx.remove(0, total);
        MbapAdu parsed;
        if (parseMbap(adu, parsed))
            emit aduReady(adu, parsed.txId, parsed.unitId);
        else
            emit badAdu(adu, QStringLiteral("MBAP ADU 解析失败"));
    }
}

void ModbusTcpFramer::reset()
{
    m_rx.clear();
}

// ---------- 主站超时重发状态机 ----------

ModbusRetryController::ModbusRetryController(QObject *parent)
    : QObject(parent)
    , m_timer(new QTimer(this))
{
    m_timer->setSingleShot(true);
    connect(m_timer, &QTimer::timeout, this, &ModbusRetryController::onTimeout);
}

void ModbusRetryController::configure(int timeoutMs, int maxRetries)
{
    m_timeoutMs = qBound(50, timeoutMs, 60000);
    m_maxRetries = qBound(0, maxRetries, 10);
}

void ModbusRetryController::start(const QByteArray &wireFrame)
{
    m_wireFrame = wireFrame;
    m_retries = 0;
    m_active = true;
    emit sendFrame(m_wireFrame);                       // 首帧立即发
    m_timer->start(m_timeoutMs);
}

void ModbusRetryController::onResponse()
{
    if (!m_active)
        return;
    m_active = false;
    m_timer->stop();
    emit completed();
}

void ModbusRetryController::abort()
{
    m_active = false;
    m_timer->stop();
}

void ModbusRetryController::onTimeout()
{
    if (!m_active)
        return;
    if (m_retries < m_maxRetries) {
        ++m_retries;
        emit retryScheduled(m_retries);
        emit sendFrame(m_wireFrame);                   // 重发：TCP 复用同一事务 ID
        m_timer->start(m_timeoutMs);
    } else {
        m_active = false;
        emit timedOut(m_retries);
    }
}
