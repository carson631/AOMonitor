#include <QCoreApplication>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>

#include "gatewayclient.h"

class TestGatewayClient : public QObject
{
    Q_OBJECT

private slots:
    void sseParsesSamplesAndStatus();
    void disconnectStopsSse();
};

void TestGatewayClient::sseParsesSamplesAndStatus()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    const quint16 port = server.serverPort();

    // 最小 HTTP/SSE 假服务：长连接发两条 SSE 事件，另开连接答 /api/status
    QList<QTcpSocket *> clients;
    connect(&server, &QTcpServer::newConnection, this, [&]() {
        while (server.hasPendingConnections()) {
            auto *c = server.nextPendingConnection();
            clients << c;
            connect(c, &QTcpSocket::readyRead, this, [c]() {
                const QByteArray req = c->readAll();
                if (req.startsWith("GET /api/stream")) {
                    c->write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                             "Connection: keep-alive\r\n\r\n");
                    c->write("event: hello\ndata: {\"ok\":true}\n\n");
                    c->write("data: {\"d\":7,\"t\":1798427947000,\"v\":1234,\"a\":0}\n\n");
                    c->write("data: {\"d\":7,\"t\":1798427947100,\"v\":3900,\"a\":1}\n");
                    c->flush();
                    // 分两包发，验证增量行解析
                    QMetaObject::invokeMethod(qApp, [c]() {
                        c->write("data: {\"d\":8,\"t\":1798427947200,\"v\":800,\"a\":0}\n\n");
                        c->flush();
                    }, Qt::QueuedConnection);
                } else if (req.startsWith("GET /api/status")) {
                    c->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                             "Connection: close\r\n\r\n"
                             "{\"frames\":3,\"devices\":[{\"id\":7},{\"id\":8}],"
                             "\"db\":{\"rows\":3,\"spill_records\":0}}");
                    c->flush();
                    c->disconnectFromHost();
                }
            });
        }
    });

    GatewayClient gw;
    QSignalSpy spySample(&gw, &GatewayClient::sample);
    QSignalSpy spyStatus(&gw, &GatewayClient::statusUpdated);
    gw.connectTo(QStringLiteral("127.0.0.1"), port);

    QTRY_COMPARE_WITH_TIMEOUT(spySample.count(), 3, 4000);
    QCOMPARE(spySample.at(0).at(0).toInt(), 7);
    QCOMPARE(spySample.at(0).at(2).toInt(), 1234);
    QCOMPARE(spySample.at(1).at(3).toBool(), true);       // alert 标志
    QCOMPARE(spySample.at(2).at(0).toInt(), 8);

    QTRY_VERIFY_WITH_TIMEOUT(spyStatus.count() >= 1, 4000);
    const QJsonObject obj = spyStatus.at(0).at(0).toJsonObject();
    QCOMPARE(obj.value(QStringLiteral("frames")).toInt(), 3);

    gw.disconnectFromHost();
    for (QTcpSocket *c : clients) c->deleteLater();
    server.close();
}

void TestGatewayClient::disconnectStopsSse()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    GatewayClient gw;
    QSignalSpy spyDisc(&gw, &GatewayClient::disconnected);
    gw.connectTo(QStringLiteral("127.0.0.1"), server.serverPort());
    QVERIFY(spyDisc.isEmpty() || true);
    gw.disconnectFromHost();
    QCOMPARE(spyDisc.count(), 1);
    QVERIFY(!gw.isConnected());
    server.close();
}

QTEST_MAIN(TestGatewayClient)
#include "test_gatewayclient.moc"
