// MQTT 客户端测试 —— FakeBroker 是一个只说协议骨架的迷你 broker（QTcpServer 真实环回）：
// 收 CONNECT 回 CONNACK，收 QoS1 PUBLISH 可选回 PUBACK（不回就能测客户端重传），
// 收 PINGREQ 回 PINGRESP。遗嘱字段从捕获的 CONNECT 报文里逐字节核对。
#include <QtTest>
#include <QTcpServer>
#include <QTcpSocket>
#include "mqttclient.h"

namespace {

quint16 be16(const QByteArray &b, int pos)
{
    return quint16(quint8(b.at(pos)) << 8) | quint8(b.at(pos + 1));
}

// 从原始 CONNECT 报文里抠出 flags / keepAlive / clientId / 遗嘱字段
struct ConnectFields
{
    quint8     flags = 0;
    quint16    keepAlive = 0;
    QString    clientId;
    QString    willTopic;
    QByteArray willPayload;
    bool       hasWill = false;
};

bool parseConnectRaw(const QByteArray &frame, ConnectFields &f)
{
    quint8 flags = 0;
    QByteArray body;
    int consumed = 0;
    if (MqttCodec::peekPacket(frame, flags, body, consumed) != 1)
        return false;                                   // 不是 CONNECT
    if (body.size() < 10 || body.mid(0, 6) != QByteArray("\x00\x04MQTT", 6))
        return false;
    if (quint8(body.at(6)) != 0x04)
        return false;                                   // Level 4 = 3.1.1

    f.flags     = quint8(body.at(7));
    f.keepAlive = be16(body, 8);
    int pos     = 10;

    const int cidLen = be16(body, pos);
    f.clientId = QString::fromUtf8(body.mid(pos + 2, cidLen));
    pos += 2 + cidLen;

    f.hasWill = (f.flags & 0x04) != 0;
    if (f.hasWill) {
        const int wtLen = be16(body, pos);
        f.willTopic = QString::fromUtf8(body.mid(pos + 2, wtLen));
        pos += 2 + wtLen;
        const int wpLen = be16(body, pos);
        f.willPayload = body.mid(pos + 2, wpLen);
        pos += 2 + wpLen;
    }
    return true;
}

} // namespace

// ---------- 迷你 broker ----------

class FakeBroker : public QObject
{
    Q_OBJECT
public:
    explicit FakeBroker(QObject *parent = nullptr)
        : QObject(parent), m_server(new QTcpServer(this))
    {
        connect(m_server, &QTcpServer::newConnection, this, &FakeBroker::onNewConnection);
    }

    bool start()   { return m_server->listen(QHostAddress::LocalHost); }
    quint16 port() const { return m_server->serverPort(); }

    void setAckPublishes(bool on) { m_ack = on; }       // false = 装死，测客户端重传

    void dropConnections()                               // 模拟 broker 被 kill（远端关 TCP）
    {
        const auto keys = m_buf.keys();
        for (QTcpSocket *s : keys) {
            s->disconnectFromHost();
            s->flush();
        }
    }

    QByteArray        connectRaw;                        // 最近一次 CONNECT 原始报文
    QList<QByteArray> publishes;                         // PUBLISH 原始报文（到达顺序）
    QList<QByteArray> subscribes;
    int dupCount = 0;

signals:
    void publishArrived(QString topic, QByteArray payload, bool dup, bool qos1);

private slots:
    void onNewConnection()
    {
        QTcpSocket *s = m_server->nextPendingConnection();
        m_buf[s] = QByteArray();
        connect(s, &QTcpSocket::readyRead, this, [this, s]() { onRead(s); });
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
    }

    void onRead(QTcpSocket *s)
    {
        m_buf[s] += s->readAll();
        for (;;) {
            quint8 flags = 0;
            QByteArray body;
            int consumed = 0;
            const int type = MqttCodec::peekPacket(m_buf[s], flags, body, consumed);
            if (type == 0) return;
            if (type < 0) { m_buf[s].clear(); return; }
            const QByteArray raw = m_buf[s].left(consumed);   // 先拷再切，别把原始帧弄丢
            m_buf[s].remove(0, consumed);

            switch (type) {
            case 1: {                                         // CONNECT → CONNACK(0)
                connectRaw = raw;
                QByteArray connack;
                connack.append(char(0x20));
                connack.append(char(0x02));
                connack.append(char(0x00));
                connack.append(char(0x00));
                s->write(connack);
                break;
            }
            case 3: {                                         // PUBLISH
                publishes.append(raw);
                const bool dup  = (flags & 0x08) != 0;
                const bool qos1 = ((flags >> 1) & 0x03) == 1;
                if (dup) ++dupCount;
                QString topic;
                QByteArray payload;
                quint16 pid = 0;
                if (!MqttCodec::parsePublish(body, flags, topic, payload, pid))
                    break;
                if (qos1 && m_ack) {
                    QByteArray puback;
                    puback.append(char(0x40));
                    puback.append(char(0x02));
                    puback.append(char(pid >> 8));
                    puback.append(char(pid & 0xFF));
                    s->write(puback);
                }
                emit publishArrived(topic, payload, dup, qos1);
                break;
            }
            case 8:                                           // SUBSCRIBE
                subscribes.append(raw);
                break;
            case 12: {                                        // PINGREQ → PINGRESP
                QByteArray pingresp;
                pingresp.append(char(0xD0));
                pingresp.append(char(0x00));
                s->write(pingresp);
                break;
            }
            default:
                break;
            }
        }
    }

private:
    QTcpServer *m_server = nullptr;
    bool m_ack = true;
    QHash<QTcpSocket *, QByteArray> m_buf;
};

// ---------- 测试主体 ----------

class MqttTests : public QObject
{
    Q_OBJECT

private slots:
    // 1. CONNECT 报文逐字节布局：协议名 / Level / flags / keepAlive / clientId / 遗嘱
    void testConnectPacketLayout()
    {
        MqttWill will;
        will.topic   = QStringLiteral("ao/gw/status");
        will.payload = QByteArrayLiteral("offline");
        will.qos     = 1;
        will.retain  = true;

        const QByteArray frame = MqttCodec::encodeConnect(
            QStringLiteral("gw-1"), 30, will);
        QVERIFY(frame.at(0) == char(0x10));               // type=1, flags=0

        ConnectFields f;
        QVERIFY(parseConnectRaw(frame, f));
        QCOMPARE(f.clientId, QStringLiteral("gw-1"));
        QCOMPARE(f.keepAlive, quint16(30));
        QVERIFY(f.hasWill);
        QCOMPARE(f.willTopic, QStringLiteral("ao/gw/status"));
        QCOMPARE(f.willPayload, QByteArrayLiteral("offline"));
        QVERIFY(f.flags & 0x02);                          // cleanSession
        QVERIFY(f.flags & 0x04);                          // willFlag
        QCOMPARE(quint8((f.flags >> 3) & 0x03), quint8(1));   // willQos=1
        QVERIFY(f.flags & 0x20);                          // willRetain
    }

    // 2. 剩余长度变字节：127/128/16383/16384 跨档，总长与切包一致
    void testVarintRemainingLength()
    {
        const struct { int payload; int varintLen; } cases[] = {
            // 剩余长度 = topic(6B) + payload，不是 payload 本身
            { 0,     1 },   // 剩余 6
            { 125,   2 },   // 剩余 131 → 跨过 127
            { 127,   2 },   // 剩余 133
            { 128,   2 },   // 剩余 134
            { 1000,  2 },   // 剩余 1006
            { 16383, 3 },   // 剩余 16389 > 16383（2 字节上限）→ 3 字节
            { 16384, 3 },   // 剩余 16390
            { 20000, 3 },   // 剩余 20006 → 3 字节
        };
        for (const auto &c : cases) {
            const QByteArray payload(c.payload, 'x');
            const QByteArray frame = MqttCodec::encodePublish(
                QStringLiteral("ao/t"), payload, 0, false, 0);

            const int total = 1 + c.varintLen + 2 + 4 + payload.size();  // 头+varint+topicLen+"ao/t"
            QCOMPARE(int(frame.size()), total);

            quint8 flags = 0;
            QByteArray body;
            int consumed = 0;
            QCOMPARE(MqttCodec::peekPacket(frame, flags, body, consumed),
                     int(MqttCodec::PUBLISH));
            QCOMPARE(consumed, total);
        }
    }

    // 3. PUBLISH 编解码往返：qos0 / qos1 / dup / retain 的标志位与字段
    void testPublishDecodeRoundTrip()
    {
        const QByteArray frame = MqttCodec::encodePublish(
            QStringLiteral("ao/gw/light"), QByteArrayLiteral("{\"ao\":2048}"),
            1, true, 0x1234, true);

        quint8 flags = 0;
        QByteArray body;
        int consumed = 0;
        QCOMPARE(MqttCodec::peekPacket(frame, flags, body, consumed),
                 int(MqttCodec::PUBLISH));
        QVERIFY(flags & 0x08);                            // DUP
        QCOMPARE(quint8((flags >> 1) & 0x03), quint8(1)); // QoS1
        QVERIFY(flags & 0x01);                            // Retain

        QString topic;
        QByteArray payload;
        quint16 packetId = 0;
        QVERIFY(MqttCodec::parsePublish(body, flags, topic, payload, packetId));
        QCOMPARE(topic, QStringLiteral("ao/gw/light"));
        QCOMPARE(payload, QByteArrayLiteral("{\"ao\":2048}"));
        QCOMPARE(packetId, quint16(0x1234));

        // QoS0：没有 packetId 字段，payload 从 topic 后直接开始
        const QByteArray f0 = MqttCodec::encodePublish(
            QStringLiteral("t"), QByteArrayLiteral("abc"), 0, false, 0);
        flags = 0; consumed = 0;
        QCOMPARE(MqttCodec::peekPacket(f0, flags, body, consumed), int(MqttCodec::PUBLISH));
        QCOMPARE(quint8((flags >> 1) & 0x03), quint8(0));
        QVERIFY(MqttCodec::parsePublish(body, flags, topic, payload, packetId));
        QCOMPARE(packetId, quint16(0));
        QCOMPARE(payload, QByteArrayLiteral("abc"));
    }

    // 4. 连接 + QoS1 发布：PUBACK 到达才发 published()，在途表清空
    void testConnectPublishAck()
    {
        FakeBroker broker;
        QVERIFY(broker.start());

        MqttClient client;
        client.setResendIntervalMs(60000);                // 别让重发逻辑干扰本用例
        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy acked(&client, &MqttClient::published);
        QSignalSpy arrived(&broker, &FakeBroker::publishArrived);

        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);
        QVERIFY(!broker.connectRaw.isEmpty());

        client.publish(QStringLiteral("ao/gw/light"), QByteArrayLiteral("2048"), 1);
        QTRY_COMPARE(arrived.count(), 1);

        QTRY_COMPARE(acked.count(), 1);                   // broker 回了 PUBACK
        QCOMPARE(client.inflightCount(), 0);

        auto args = arrived.takeFirst();
        QCOMPARE(args.at(0).toString(), QStringLiteral("ao/gw/light"));
        QCOMPARE(args.at(1).toByteArray(), QByteArrayLiteral("2048"));
        QVERIFY(!args.at(2).toBool());                    // 首发不带 DUP
        QVERIFY(args.at(3).toBool());
    }

    // 5. QoS1 重传：broker 装死不回 PUBACK → 超时后带 DUP=1、同 packetId 重发
    void testRetransmitWithDup()
    {
        FakeBroker broker;
        broker.setAckPublishes(false);                    // 装死
        QVERIFY(broker.start());

        MqttClient client;
        client.setResendIntervalMs(300);                  // 300ms 判超时
        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy arrived(&broker, &FakeBroker::publishArrived);

        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);

        client.publish(QStringLiteral("ao/t"), QByteArrayLiteral("retry-me"), 1);
        QTRY_COMPARE(arrived.count(), 1);                 // 首发

        QTRY_VERIFY_WITH_TIMEOUT(arrived.count() >= 2, 4000);   // 重发
        QVERIFY(client.retransTotal() >= 1);
        QVERIFY(broker.dupCount >= 1);

        // 重发帧 DUP=1 且 packetId 与首发一致（两条原始帧都要先 peek 出 body）
        quint8 flags = 0;
        QByteArray body;
        int consumed = 0;
        QString topic;
        QByteArray payload;
        quint16 pid1 = 0, pid2 = 0;

        QCOMPARE(MqttCodec::peekPacket(broker.publishes.at(0), flags, body, consumed),
                 int(MqttCodec::PUBLISH));
        QVERIFY(MqttCodec::parsePublish(body, quint8(0x02), topic, payload, pid2));

        QCOMPARE(MqttCodec::peekPacket(broker.publishes.at(1), flags, body, consumed),
                 int(MqttCodec::PUBLISH));
        QVERIFY(flags & 0x08);                            // DUP
        QVERIFY(MqttCodec::parsePublish(body, flags, topic, payload, pid1));
        QCOMPARE(pid1, pid2);                             // 同一条消息
    }

    // 6. 离线缓存：未连接时 publish 进队列（满则丢最老），CONNACK 后按序补发
    void testOfflineCacheFlush()
    {
        FakeBroker broker;
        QVERIFY(broker.start());

        MqttClient client;
        client.setOfflineLimit(3);
        client.setResendIntervalMs(60000);
        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy arrived(&broker, &FakeBroker::publishArrived);

        // Broker 还没连：5 条消息 → 缓存 3 条，丢最老 2 条
        for (int i = 1; i <= 5; ++i)
            client.publish(QStringLiteral("ao/t"), QByteArrayLiteral("m") + QByteArray::number(i), 1);
        QCOMPARE(client.offlineCount(), 3);
        QCOMPARE(client.droppedTotal(), 2);
        QCOMPARE(connected.count(), 0);

        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);
        QTRY_COMPARE(arrived.count(), 3);                 // 补发 m3/m4/m5

        QCOMPARE(client.offlineCount(), 0);
        QTRY_COMPARE(client.inflightCount(), 0);          // 全部被 PUBACK

        QCOMPARE(arrived.at(0).at(1).toByteArray(), QByteArrayLiteral("m3"));
        QCOMPARE(arrived.at(1).at(1).toByteArray(), QByteArrayLiteral("m4"));
        QCOMPARE(arrived.at(2).at(1).toByteArray(), QByteArrayLiteral("m5"));
        QVERIFY(arrived.at(0).at(3).toBool());            // 补发全部转 QoS1
    }

    // 7. 遗嘱上钩 + 拔网线 + 自动重连：CONNECT 带遗嘱；kill 不发 DISCONNECT
    void testWillSurvivesAbruptKill()
    {
        FakeBroker broker;
        QVERIFY(broker.start());

        MqttClient client;
        client.setResendIntervalMs(60000);
        MqttWill will;
        will.topic   = QStringLiteral("ao/dev-7/status");
        will.payload = QByteArrayLiteral("offline");
        will.qos     = 1;
        will.retain  = true;
        client.setWill(will);

        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy disconnected(&client, &MqttClient::disconnected);
        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);

        // broker 捕获的 CONNECT 里，遗嘱字段逐项核对
        ConnectFields f;
        QVERIFY(parseConnectRaw(broker.connectRaw, f));
        QCOMPARE(f.willTopic, QStringLiteral("ao/dev-7/status"));
        QCOMPARE(f.willPayload, QByteArrayLiteral("offline"));
        QCOMPARE(quint8((f.flags >> 3) & 0x03), quint8(1));
        QVERIFY(f.flags & 0x20);

        client.killConnection();                          // 不发 DISCONNECT → 真实 broker 会发遗嘱
        QTRY_COMPARE(disconnected.count(), 1);
        QVERIFY(!client.isConnected());

        // 自动重连（3s 一次）： wantConnected 仍为 true
        QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 6000);
        QCOMPARE(connected.count(), 2);
    }

    // 8. 优雅下线：disconnectFromHost 后不自动重连
    void testGracefulDisconnectNoReconnect()
    {
        FakeBroker broker;
        QVERIFY(broker.start());

        MqttClient client;
        client.setResendIntervalMs(60000);
        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy disconnected(&client, &MqttClient::disconnected);

        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);

        client.disconnectFromHost();
        QTRY_COMPARE(disconnected.count(), 1);
        QVERIFY(!client.isAutoReconnect());

        QTest::qWait(3600);                               // 越过一次重连周期
        QCOMPARE(connected.count(), 1);                   // 没有再连回去
        QVERIFY(!client.isConnected());
    }

    // 9. 远端关闭（broker 掉线）：客户端必须转离线，后续 publish 进缓存而不是在途表
    //    回归实联调踩过的 bug：onSocketDisconnected 不清 m_sessionUp → up 3/3、cached 0、inflight 狂涨
    void testRemoteCloseMarksOffline()
    {
        FakeBroker broker;
        QVERIFY(broker.start());

        MqttClient client;
        client.setResendIntervalMs(60000);
        client.setAutoReconnect(false);                  // 不让重连干扰本用例
        QSignalSpy connected(&client, &MqttClient::connected);
        QSignalSpy disconnected(&client, &MqttClient::disconnected);

        client.connectTo(QStringLiteral("127.0.0.1"), broker.port());
        QTRY_COMPARE(connected.count(), 1);
        QVERIFY(client.isConnected());

        broker.dropConnections();
        QTRY_COMPARE(disconnected.count(), 1);
        QVERIFY(!client.isConnected());                  // ← 原来这里失败（一直报在线）

        const int before = client.offlineCount();
        client.publish(QStringLiteral("ao/gw/light"), QByteArrayLiteral("2048"), 1);
        QCOMPARE(client.offlineCount(), before + 1);     // 离线数据必须进缓存
        QCOMPARE(client.inflightCount(), 0);             // 而不是塞进在途表
    }

};

QTEST_GUILESS_MAIN(MqttTests)
#include "test_mqttclient.moc"
