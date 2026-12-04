#include "mqttclient.h"
#include <QTcpSocket>
#include <QCoreApplication>

// ============================================================
// MqttCodec —— MQTT 3.1.1 报文编解码
//
// 报文结构：固定头(1B 类型+flags) + 剩余长度变字节(1~4B) + 变长头 + 载荷
// 所有多字节整数都是大端。字符串 = 2 字节大端长度 + UTF-8 字节。
// 剩余长度：低 7 位是数据，最高位是"还有下一字节"的续位标志
// ============================================================

namespace {

void appendVarint(QByteArray &out, int len)
{
    do {
        quint8 digit = quint8(len % 128);
        len /= 128;
        if (len > 0)
            digit |= 0x80;                       // 续位：后面还有字节
        out.append(char(digit));
    } while (len > 0);
}

void appendUint16(QByteArray &out, quint16 v)
{
    out.append(char(v >> 8));
    out.append(char(v & 0xFF));
}

void appendString(QByteArray &out, const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    appendUint16(out, quint16(utf8.size()));
    out += utf8;
}

quint16 readUint16(const QByteArray &buf, int pos)
{
    return quint16(quint8(buf.at(pos)) << 8) | quint8(buf.at(pos + 1));
}

} // namespace

namespace MqttCodec {

QByteArray encodeConnect(const QString &clientId, quint16 keepAliveSec,
                         const MqttWill &will, bool cleanSession)
{
    QByteArray body;
    body.append("\x00\x04MQTT", 6);              // 协议名（带长度前缀）
    body.append(char(0x04));                     // Level 4 = MQTT 3.1.1

    quint8 flags = 0;
    if (cleanSession)      flags |= 0x02;        // bit1 Clean Session
    if (!will.topic.isEmpty()) {
        flags |= 0x04;                           // bit2 Will Flag
        flags |= quint8((will.qos & 0x03) << 3); // bit4-3 Will QoS
        if (will.retain)   flags |= 0x20;        // bit5 Will Retain
    }
    body.append(char(flags));
    appendUint16(body, keepAliveSec);
    appendString(body, clientId);

    if (!will.topic.isEmpty()) {
        appendString(body, will.topic);
        appendString(body, QString::fromUtf8(will.payload));
    }

    QByteArray frame;
    frame.append(char(0x10));                    // type=1 CONNECT, flags=0
    appendVarint(frame, body.size());
    frame += body;
    return frame;
}

QByteArray encodePublish(const QString &topic, const QByteArray &payload,
                         quint8 qos, bool retain, quint16 packetId, bool dup)
{
    quint8 hdr = 0x30;                           // type=3 PUBLISH
    if (dup)    hdr |= 0x08;                     // bit3 DUP
    hdr |= quint8((qos & 0x03) << 1);            // bit2-1 QoS
    if (retain) hdr |= 0x01;                     // bit0 Retain

    QByteArray body;
    appendString(body, topic);
    if (qos > 0)
        appendUint16(body, packetId);            // QoS1/2 必须带报文标识，QoS0 没有
    body += payload;

    QByteArray frame;
    frame.append(char(hdr));
    appendVarint(frame, body.size());
    frame += body;
    return frame;
}

QByteArray encodePuback(quint16 packetId)
{
    QByteArray frame;
    frame.append(char(0x40));                    // type=4 PUBACK
    frame.append(char(0x02));
    appendUint16(frame, packetId);
    return frame;
}

QByteArray encodeSubscribe(quint16 packetId, const QString &topic, quint8 qos)
{
    QByteArray body;
    appendUint16(body, packetId);                // SUBSCRIBE 固定 QoS1，也要报文标识
    appendString(body, topic);
    body.append(char(qos & 0x03));               // 期望的授予 QoS

    QByteArray frame;
    frame.append(char(0x82));                    // type=8 SUBSCRIBE, flags=0b0010（协议规定）
    appendVarint(frame, body.size());
    frame += body;
    return frame;
}

QByteArray encodePingreq()
{
    QByteArray frame;
    frame.append(char(0xC0));                    // type=12 PINGREQ
    frame.append(char(0x00));                    // 剩余长度 0
    return frame;
}

QByteArray encodeDisconnect()
{
    QByteArray frame;
    frame.append(char(0xE0));                    // type=14 DISCONNECT
    frame.append(char(0x00));
    return frame;
}

int peekPacket(const QByteArray &buf, quint8 &flags, QByteArray &body, int &consumed)
{
    if (buf.size() < 2)
        return 0;                                // 连固定头+剩余长度都凑不齐

    int remLen = 0;
    int mult   = 1;
    int idx    = 1;                              // 剩余长度字段从第 1 字节开始
    bool done  = false;
    while (idx < buf.size() && idx <= 4) {
        const quint8 b = quint8(buf.at(idx));
        remLen += (b & 0x7F) * mult;
        mult   *= 128;
        if ((b & 0x80) == 0) { done = true; break; }
        ++idx;
    }
    if (!done)
        return idx > 4 ? -1 : 0;                 // 4 字节还带续位 = 非法；否则是半包

    const int total = 1 + idx + remLen;
    if (buf.size() < total)
        return 0;                                // 半包：TCP 分批到达，攒够了再切

    const quint8 hdr = quint8(buf.at(0));
    flags    = quint8(hdr & 0x0F);
    body     = buf.mid(1 + idx, remLen);
    consumed = total;
    return int(hdr >> 4);
}

bool parseConnack(const QByteArray &body, quint8 &returnCode)
{
    if (body.size() < 2) return false;
    returnCode = quint8(body.at(1));             // body[0] 是 session present 标志
    return true;
}

bool parsePublish(const QByteArray &body, quint8 flags,
                  QString &topic, QByteArray &payload, quint16 &packetId)
{
    if (body.size() < 2) return false;

    const quint16 tlen = readUint16(body, 0);
    if (body.size() < 2 + tlen) return false;
    topic = QString::fromUtf8(body.mid(2, tlen));

    int pos = 2 + tlen;
    packetId = 0;
    const quint8 qos = quint8((flags >> 1) & 0x03);
    if (qos > 0) {
        if (body.size() < pos + 2) return false;
        packetId = readUint16(body, pos);
        pos += 2;
    }
    payload = body.mid(pos);
    return true;
}

bool parsePuback(const QByteArray &body, quint16 &packetId)
{
    if (body.size() < 2) return false;
    packetId = readUint16(body, 0);
    return true;
}

bool parseSuback(const QByteArray &body, quint16 &packetId, quint8 &grantedQos)
{
    if (body.size() < 3) return false;           // packetId + 至少一个授予 QoS
    packetId   = readUint16(body, 0);
    grantedQos = quint8(body.at(2));             // 本客户端只订阅单主题，取第一个
    return true;
}

} // namespace MqttCodec

// ============================================================
// MqttClient —— 客户端状态机
// ============================================================

MqttClient::MqttClient(QObject *parent)
    : QObject(parent)
    , m_socket(new QTcpSocket(this))
{
    m_clientId = QStringLiteral("aomonitor-%1")
                     .arg(QCoreApplication::applicationPid());

    connect(m_socket, &QTcpSocket::connected,    this, &MqttClient::onSocketConnected);
    connect(m_socket, &QTcpSocket::disconnected, this, &MqttClient::onSocketDisconnected);
    connect(m_socket, &QTcpSocket::readyRead,    this, &MqttClient::onReadyRead);
    connect(m_socket, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        // 关键：连接阶段失败（Connection refused 等）QTcpSocket 只发 errorOccurred，
        // 不发 disconnected（socket 从未连接过），重连定时器必须在这里补启动，
        // 否则 broker 停机期间首次连接失败的客户端会永久卡死。
        // !isActive 防止重复重启；m_wantConnected 排除用户主动断开。
        if (m_wantConnected && m_autoReconnect
            && !m_sessionUp && m_reconnectTimer && !m_reconnectTimer->isActive())
            m_reconnectTimer->start();
        onSocketError();
    });

    // QoS1 重发扫描：1s 一跳，超过 m_resendMs 没等到 PUBACK 就带 DUP=1 重发
    m_resendTimer = new QTimer(this);
    m_resendTimer->setInterval(1000);
    connect(m_resendTimer, &QTimer::timeout, this, &MqttClient::onResendTick);
    m_resendTimer->start();

    m_pingTimer = new QTimer(this);
    connect(m_pingTimer, &QTimer::timeout, this, &MqttClient::onPingTick);

    // 异常断线后的自动重连（3s 一次，直到用户主动断开）
    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setInterval(3000);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        // 不能用 isOpen() 判断：连接失败后 openMode 仍是 ReadWrite，isOpen 会返回 true，
        // 重连分支会被永久跳过。必须查 state()（Failed → Unconnected）。
        if (m_wantConnected && m_socket->state() == QAbstractSocket::UnconnectedState)
            m_socket->connectToHost(m_host, m_port);
    });
}

MqttClient::~MqttClient() = default;

QString MqttClient::peer() const
{
    return m_sessionUp || !m_host.isEmpty()
               ? QStringLiteral("%1:%2").arg(m_host).arg(m_port)
               : QString();
}

void MqttClient::setClientId(const QString &id)          { m_clientId = id; }
void MqttClient::setWill(const MqttWill &will)           { m_will = will; }
void MqttClient::setKeepAlive(quint16 seconds)           { m_keepAlive = seconds; }
void MqttClient::setOfflineLimit(int max)                { m_offlineLimit = max; }
void MqttClient::setResendIntervalMs(int ms)             { m_resendMs = ms; }
void MqttClient::setAutoReconnect(bool on)               { m_autoReconnect = on; }

void MqttClient::connectTo(const QString &host, quint16 port)
{
    m_host = host;
    m_port = port;
    m_wantConnected = true;
    m_rx.clear();
    m_reconnectTimer->stop();
    m_socket->abort();                                   // 清掉残留半连接
    m_socket->connectToHost(host, port);
}

void MqttClient::disconnectFromHost()
{
    m_wantConnected = false;
    m_autoReconnect = false;
    m_reconnectTimer->stop();
    if (m_sessionUp)
        sendFrame(MqttCodec::encodeDisconnect());        // 优雅下线：告诉 broker 别发遗嘱
    teardownSocket();
}

void MqttClient::killConnection()
{
    m_wantConnected = true;                              // 用户意图还在：稍后自动重连
    m_reconnectTimer->stop();
    m_reconnectTimer->start();                           // 3s 后重连，间隙内 broker 发遗嘱
    teardownSocket();                                    // 不发 DISCONNECT —— 遗嘱靠它演示
}

void MqttClient::publish(const QString &topic, const QByteArray &payload,
                         quint8 qos, bool retain)
{
    MqttMessage msg;
    msg.topic  = topic;
    msg.payload = payload;
    msg.qos    = qos;
    msg.retain = retain;

    if (!m_sessionUp) {                                  // 离线 → 进缓存，CONNACK 后补发
        if (m_offlineLimit > 0 && m_offline.size() >= m_offlineLimit) {
            m_offline.dequeue();                         // 满了丢最老，保住最新的
            ++m_droppedTotal;
        }
        m_offline.enqueue(msg);
        return;
    }

    if (qos == 0) {                                      // QoS0：发完即忘，不进在途表
        sendFrame(MqttCodec::encodePublish(topic, payload, 0, retain, 0));
        return;
    }

    quint16 id = ++m_packetId;
    if (id == 0) id = ++m_packetId;                      // 跳过 0（协议要求非零）
    sendPublishNow(id, msg, false);
}

void MqttClient::subscribe(const QString &topic, quint8 qos)
{
    if (!m_sessionUp) {
        emit errorOccurred(QStringLiteral("未连接，订阅失败"));
        return;
    }
    quint16 id = ++m_packetId;
    if (id == 0) id = ++m_packetId;
    sendFrame(MqttCodec::encodeSubscribe(id, topic, qos));
}

void MqttClient::sendPublishNow(quint16 packetId, const MqttMessage &msg, bool dup)
{
    Inflight f;
    f.msg = msg;
    f.since.start();
    m_inflight.insert(packetId, f);
    sendFrame(MqttCodec::encodePublish(msg.topic, msg.payload,
                                       msg.qos, msg.retain, packetId, dup));
}

void MqttClient::flushOffline()
{
    // 补发策略：离线缓存一律转 QoS1 发出——缓存的意义就是"一条不丢"，
    // QoS0 发完即忘，断线照样丢，等于白缓存
    while (!m_offline.isEmpty()) {
        MqttMessage msg = m_offline.dequeue();
        msg.qos = 1;
        quint16 id = ++m_packetId;
        if (id == 0) id = ++m_packetId;
        sendPublishNow(id, msg, false);
    }
}

void MqttClient::resendInflight()
{
    // 重连后 broker 侧 cleanSession 把会话清空了：在途帧一律带 DUP=1 重发
    for (auto it = m_inflight.begin(); it != m_inflight.end(); ++it) {
        sendFrame(MqttCodec::encodePublish(it->msg.topic, it->msg.payload,
                                           it->msg.qos, it->msg.retain,
                                           it.key(), true));
        it->since.restart();
        ++m_retransTotal;
    }
}

void MqttClient::sendFrame(const QByteArray &frame)
{
    if (m_socket->state() != QAbstractSocket::ConnectedState)
        return;
    m_socket->write(frame);
}

// ---------- socket 事件 ----------

void MqttClient::onSocketConnected()
{
    // TCP 三次握手完成 → 发 CONNECT 报文（带遗嘱），MQTT 会话还没建立
    sendFrame(MqttCodec::encodeConnect(m_clientId, m_keepAlive, m_will));
}

void MqttClient::onSocketDisconnected()
{
    // broker 掉线 / 远端关闭：必须在这里把会话标记为离线。
    // 原来只在 teardownSocket() 里清 m_sessionUp，而远端关闭 TCP 只走本函数，
    // 导致 isConnected() 一直报在线、publish 把帧塞进 inflight 而不是离线缓存，
    // 且错误处理的重连守卫（!m_sessionUp）永远不成立。
    if (m_sessionUp) {
        m_sessionUp = false;
        emit disconnected();                 // teardownSocket 先清标志再 abort，不会重复发
    }
    m_pingPending = false;
    m_pingTimer->stop();
    m_rx.clear();

    // 在途帧不清理：重连成功后 resendInflight() 带 DUP 补发
    if (m_wantConnected && m_autoReconnect)
        m_reconnectTimer->start();
}

void MqttClient::onSocketError()
{
    emit errorOccurred(m_socket->errorString());
}

void MqttClient::onReadyRead()
{
    m_rx += m_socket->readAll();

    for (;;) {
        quint8 flags = 0;
        QByteArray body;
        int consumed = 0;
        const int type = MqttCodec::peekPacket(m_rx, flags, body, consumed);
        if (type == 0)
            return;                                      // 半包，等下一批字节
        if (type < 0) {
            emit errorOccurred(QStringLiteral("收到非法 MQTT 报文，断开重连"));
            teardownSocket();
            return;
        }
        m_rx.remove(0, consumed);

        switch (MqttCodec::PacketType(type)) {
        case MqttCodec::CONNACK: {
            quint8 rc = 0;
            if (!MqttCodec::parseConnack(body, rc) || rc != 0) {
                emit errorOccurred(QStringLiteral("broker 拒绝连接，返回码 %1").arg(rc));
                teardownSocket();
                return;
            }
            m_sessionUp   = true;
            m_pingPending = false;
            if (m_keepAlive > 0) {
                m_pingTimer->setInterval(int(m_keepAlive) * 1000 / 2);
                m_pingTimer->start();
            }
            resendInflight();                            // 先补在途，再补离线，保序
            flushOffline();
            emit connected(peer());
            break;
        }
        case MqttCodec::PUBLISH: {
            QString topic;
            QByteArray payload;
            quint16 packetId = 0;
            if (!MqttCodec::parsePublish(body, flags, topic, payload, packetId))
                return;
            const quint8 qos = quint8((flags >> 1) & 0x03);
            if (qos == 1)
                sendFrame(MqttCodec::encodePuback(packetId));
            // QoS2 收到按消息处理但不回 PUBREC（本客户端不支持 QoS2，订阅侧已避开）
            emit messageReceived(topic, payload);
            break;
        }
        case MqttCodec::PUBACK: {
            quint16 packetId = 0;
            if (!MqttCodec::parsePuback(body, packetId))
                return;
            if (m_inflight.contains(packetId)) {
                const QString topic = m_inflight.take(packetId).msg.topic;
                emit published(topic);
            }
            break;
        }
        case MqttCodec::PINGRESP:
            m_pingPending = false;
            break;
        case MqttCodec::SUBACK:
            break;                                       // 订阅授予结果，本项目不关心
        case MqttCodec::DISCONNECT:
            teardownSocket();                            // broker 踢人
            return;
        default:
            break;                                       // 未知类型按协议忽略剩余部分（已切走）
        }
    }
}

void MqttClient::onResendTick()
{
    if (!m_sessionUp)
        return;
    for (auto it = m_inflight.begin(); it != m_inflight.end(); ++it) {
        if (it->since.elapsed() >= m_resendMs) {
            sendFrame(MqttCodec::encodePublish(it->msg.topic, it->msg.payload,
                                               it->msg.qos, it->msg.retain,
                                               it.key(), true));   // DUP=1 重发
            it->since.restart();
            ++m_retransTotal;
        }
    }
}

void MqttClient::onPingTick()
{
    if (!m_sessionUp || m_keepAlive == 0)
        return;
    if (m_pingPending) {                                 // 上一条心跳还没回：链路判死
        teardownSocket();
        return;
    }
    sendFrame(MqttCodec::encodePingreq());
    m_pingPending = true;
}

void MqttClient::teardownSocket()
{
    const bool wasUp = m_sessionUp;
    m_sessionUp   = false;
    m_pingPending = false;
    m_pingTimer->stop();
    m_rx.clear();
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
        m_socket->abort();                               // abort 才能掐断未完成的连接
    if (wasUp)
        emit disconnected();                             // abort 的同步断开不会再发第二次
}
