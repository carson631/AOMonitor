#include <QtTest>
#include <QSignalSpy>
#include <QUdpSocket>
#include <QNetworkDatagram>

#include "seqproto.h"
#include "udpportpipeline.h"

// UDP 多端口管线的端到端测试（真实 UDP 环回，不 mock）。
//
// 关注三件在多端口拓扑下才会暴露的事：
//   1. N 个端口各自绑一个 socket，帧能被分派到正确的槽位/端口号
//   2. 每个端口的序号流相互独立（各自从自己的起点算，不互相计丢包）
//   3. 端口被占用时只报错不整体失败，其余端口照常收
class TestUdpPortPipeline : public QObject
{
    Q_OBJECT

private slots:
    void bindAllPortsAndDispatch();
    void perPortSequenceIsIndependent();
    void busyPortDoesNotBreakOthers();
    void stopClosesPorts();
};

void TestUdpPortPipeline::bindAllPortsAndDispatch()
{
    UdpPortPipeline pipe;
    QSignalSpy spy(&pipe, &UdpPortPipeline::portResult);

    const quint16 base = 19301;
    const int n = 10;
    QCOMPARE(pipe.start(base, n, 0, 16, 10000.0, true), n);
    QVERIFY(pipe.isRunning());

    // 只往前 3 个端口发，每端口 3 帧；val 里编上端口序号便于核对分流
    QUdpSocket tx;
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
            SeqPacket p;
            p.seq = quint64(k);
            p.ts  = quint64(1000 + k * 10);
            p.ch  = 0;                    // 多端口模式下 ch 恒 0
            p.val = 1000 + i * 100 + k;
            QCOMPARE(tx.writeDatagram(SeqProto::encode(p), QHostAddress::LocalHost,
                                      quint16(base + i)), qint64(SeqProto::kFrameSize));
        }
    }

    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 9, 5000);

    int perPort[3] = {0, 0, 0};
    for (const QList<QVariant> &args : spy) {
        const auto r = args.at(0).value<UdpPortResult>();
        QVERIFY(r.port >= base && r.port < base + n);
        QCOMPARE(r.index, int(r.port - base));       // 槽位 = 端口偏移
        // 值里编了端口序号：必须和帧来源端口一致（说明分流没串台）
        QCOMPARE((r.raw - 1000) / 100, qint64(r.port - base));
        ++perPort[r.port - base];
    }
    for (int i = 0; i < 3; ++i)
        QCOMPARE(perPort[i], 3);

    pipe.stop();
}

void TestUdpPortPipeline::perPortSequenceIsIndependent()
{
    UdpPortPipeline pipe;
    QSignalSpy spy(&pipe, &UdpPortPipeline::portResult);

    const quint16 base = 19311;
    QCOMPARE(pipe.start(base, 2, 0, 16, 10000.0, true), 2);

    QUdpSocket tx;
    // 端口 0 从 seq=0 起，端口 1 从 seq=1000 起：两条流互不相干
    for (int k = 0; k < 5; ++k) {
        SeqPacket a; a.seq = quint64(k);      a.ts = quint64(k); a.ch = 0; a.val = 2000 + k;
        SeqPacket b; b.seq = quint64(1000 + k); b.ts = quint64(k); b.ch = 0; b.val = 3000 + k;
        tx.writeDatagram(SeqProto::encode(a), QHostAddress::LocalHost, base);
        tx.writeDatagram(SeqProto::encode(b), QHostAddress::LocalHost, quint16(base + 1));
    }

    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 10, 5000);

    // 序号校验每端口一份：任何一路都不该被判丢包/乱序
    const auto st = pipe.status();
    QCOMPARE(st.portsBound, 2);
    QCOMPARE(st.fields, qint64(10));
    QCOMPARE(st.lost, qint64(0));
    QCOMPARE(st.outOfOrder, qint64(0));
    QCOMPARE(st.duplicate, qint64(0));
    QCOMPARE(st.processed, qint64(10));
    QCOMPARE(st.dropped, qint64(0));

    pipe.stop();
}

void TestUdpPortPipeline::busyPortDoesNotBreakOthers()
{
    // 先把 base+1 占住，模拟"上次没退干净/别的程序在用"
    QUdpSocket hog;
    QVERIFY(hog.bind(QHostAddress::Any, quint16(19322)));

    UdpPortPipeline pipe;
    QSignalSpy errSpy(&pipe, &UdpPortPipeline::pipelineError);
    QSignalSpy resSpy(&pipe, &UdpPortPipeline::portResult);

    const int bound = pipe.start(19321, 3, 0, 16, 10000.0, true);
    QCOMPARE(bound, 2);                        // 3 个里成功 2 个
    QVERIFY(!errSpy.isEmpty());                // 但必须报出来，不能静默

    QUdpSocket tx;
    SeqPacket p; p.seq = 0; p.ts = 5; p.ch = 0; p.val = 1234;
    tx.writeDatagram(SeqProto::encode(p), QHostAddress::LocalHost, quint16(19321));
    QTRY_VERIFY_WITH_TIMEOUT(!resSpy.isEmpty(), 5000);
    const auto r = resSpy.first().at(0).value<UdpPortResult>();
    QCOMPARE(r.port, quint16(19321));
    QCOMPARE(r.raw, qint64(1234));

    pipe.stop();
    hog.close();
}

void TestUdpPortPipeline::stopClosesPorts()
{
    UdpPortPipeline pipe;
    const quint16 base = 19331;
    QCOMPARE(pipe.start(base, 2, 0, 16, 10000.0, true), 2);
    QVERIFY(pipe.isRunning());
    pipe.stop();
    QVERIFY(!pipe.isRunning());

    // 解绑之后端口应当能立刻被重新绑定（否则下次启动会"莫名其妙绑不上"）
    QUdpSocket probe;
    QVERIFY2(probe.bind(QHostAddress::Any, base), qPrintable(probe.errorString()));
    probe.close();
    QUdpSocket probe2;
    QVERIFY2(probe2.bind(QHostAddress::Any, quint16(base + 1)),
             qPrintable(probe2.errorString()));
}

QTEST_MAIN(TestUdpPortPipeline)
#include "test_udpportpipeline.moc"
