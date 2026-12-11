#include <QtTest>
#include "multichannel.h"
#include "udpreceiver.h"
#include <QUdpSocket>
#include <QHostAddress>
#include <QSignalSpy>

class TestMultiChannel : public QObject
{
    Q_OBJECT

private slots:
    // ---- MultiChannelProcessor ----
    void rangeFilter();
    void deadzoneFilter();
    void perChannelIndependent();
    void slidingStats();
    void luxConversion();
    void resetClears();
    // ---- UdpReceiver ----
    void parseSingleFrame();
    void parseMultipleFrames();
    void halfPacketJoin();
    void badFramesDontStop();
    void realUdpLoopback();
    void bindStateMachine();
};

void TestMultiChannel::rangeFilter()
{
    MultiChannelProcessor p;
    p.configure(0, 8);
    QVERIFY(p.accepts(0, 0));
    QVERIFY(p.accepts(0, 4095));
    QVERIFY(!p.accepts(0, -1));
    QVERIFY(!p.accepts(0, 4096));
    QVERIFY(!p.accepts(8, 100));       // 通道越界
    QVERIFY(!p.accepts(-1, 100));
}

void TestMultiChannel::deadzoneFilter()
{
    MultiChannelProcessor p;
    p.configure(8, 8);
    QVERIFY(p.push(0, 1000));          // 首值必收
    QVERIFY(!p.push(0, 1007));         // 差 7 < 8 丢弃
    QVERIFY(p.push(0, 1010));          // 差 10 >= 8 收
    QCOMPARE(p.stats(0).current, qint64(1010));
    QCOMPARE(p.stats(0).diff, qint64(10));
    QCOMPARE(p.totalAccepted(), qint64(2));
    QCOMPARE(p.totalFiltered(), qint64(1));
}

void TestMultiChannel::perChannelIndependent()
{
    MultiChannelProcessor p;
    p.configure(8, 8);
    QVERIFY(p.push(0, 1000));
    QVERIFY(p.push(1, 2000));
    QVERIFY(!p.push(0, 1001));         // CH0 死区内
    QVERIFY(p.push(1, 2100));          // CH1 独立，照样收
    QCOMPARE(p.stats(0).current, qint64(1000));
    QCOMPARE(p.stats(1).current, qint64(2100));
}

void TestMultiChannel::slidingStats()
{
    MultiChannelProcessor p;
    p.configure(0, 4);                 // 窗口 4，死区 0
    p.push(2, 100);
    p.push(2, 200);
    p.push(2, 300);
    p.push(2, 400);
    auto st = p.stats(2);
    QCOMPARE(st.mean, 250.0);
    QCOMPARE(st.peak, qint64(400));
    QCOMPARE(st.minimum, qint64(100));
    // 窗口满后覆盖：再推 500，均值变 (200+300+400+500)/4=350
    p.push(2, 500);
    st = p.stats(2);
    QCOMPARE(st.mean, 350.0);
    QCOMPARE(st.minimum, qint64(200));
}

void TestMultiChannel::luxConversion()
{
    MultiChannelProcessor p;
    p.configure(0, 8, 10000.0, true);  // 平方曲线
    p.push(0, 4095);
    QCOMPARE(p.stats(0).lux, 10000.0); // 满量程
    p.reset();
    p.push(0, 0);
    QCOMPARE(p.stats(0).lux, 0.0);
    p.reset();
    p.push(0, 2048);                   // 约一半 → 平方约 1/4
    QVERIFY(p.stats(0).lux > 2400.0 && p.stats(0).lux < 2600.0);
}

void TestMultiChannel::resetClears()
{
    MultiChannelProcessor p;
    p.configure(8, 8);
    p.push(0, 1000);
    p.push(0, 1100);
    QVERIFY(p.totalAccepted() > 0);
    p.reset();
    QCOMPARE(p.totalAccepted(), qint64(0));
    QCOMPARE(p.totalFiltered(), qint64(0));
    QVERIFY(!p.stats(0).valid);
    QVERIFY(p.push(0, 50));            // 重置后首值又能收
}

void TestMultiChannel::parseSingleFrame()
{
    UdpReceiver r;
    QSignalSpy spy(&r, &UdpReceiver::channelData);
    r.feedText("AO,3,1820;");
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toInt(), 3);
    QCOMPARE(spy.at(0).at(1).toLongLong(), qint64(1820));
    QCOMPARE(r.fieldsParsed(), qint64(1));
    QCOMPARE(r.badFrames(), qint64(0));
}

void TestMultiChannel::parseMultipleFrames()
{
    UdpReceiver r;
    QSignalSpy spy(&r, &UdpReceiver::channelData);
    r.feedText("AO,0,100;AO,1,200;AO,7,300;");
    QCOMPARE(spy.count(), 3);
    QCOMPARE(spy.at(0).at(0).toInt(), 0);
    QCOMPARE(spy.at(2).at(0).toInt(), 7);
    QCOMPARE(r.fieldsParsed(), qint64(3));
}

void TestMultiChannel::halfPacketJoin()
{
    UdpReceiver r;
    QSignalSpy spy(&r, &UdpReceiver::channelData);
    r.feedText("AO,2,15");             // 半包，无分号
    QCOMPARE(spy.count(), 0);
    r.feedText("00;AO,4,500;");        // 补全 + 下一帧
    QCOMPARE(spy.count(), 2);
    QCOMPARE(spy.at(0).at(1).toLongLong(), qint64(1500));
    QCOMPARE(spy.at(1).at(1).toLongLong(), qint64(500));
}

void TestMultiChannel::badFramesDontStop()
{
    UdpReceiver r;
    QSignalSpy spy(&r, &UdpReceiver::channelData);
    r.feedText("garbage;AO,9,100;AO,x,50;AO,1,777;");
    // garbage / 通道9越界 / 非数字 → 3 个坏帧；最后 AO,1,777 正常
    QCOMPARE(r.badFrames(), qint64(3));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(1).toLongLong(), qint64(777));
}


void TestMultiChannel::realUdpLoopback()
{
    UdpReceiver rx;
    const quint16 port = rx.bind(0, QHostAddress(QHostAddress::LocalHost));
    QVERIFY2(port > 0, "UDP 绑定失败");
    QSignalSpy spy(&rx, &UdpReceiver::channelData);

    QUdpSocket tx;
    const QByteArray dg = "AO,0,1500;AO,5,2600;";
    QCOMPARE(tx.writeDatagram(dg, QHostAddress(QHostAddress::LocalHost), port), qint64(dg.size()));

    QTRY_VERIFY_WITH_TIMEOUT(spy.count() == 2, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), 0);
    QCOMPARE(spy.at(0).at(1).toLongLong(), qint64(1500));
    QCOMPARE(spy.at(1).at(0).toInt(), 5);
    QCOMPARE(spy.at(1).at(1).toLongLong(), qint64(2600));

    // 串起 processor：真实收包 → 过滤统计
    MultiChannelProcessor p;
    p.configure(8, 16);
    QVERIFY(p.push(spy.at(0).at(0).toInt(), spy.at(0).at(1).toLongLong()));
    QVERIFY(p.push(spy.at(1).at(0).toInt(), spy.at(1).at(1).toLongLong()));
    QCOMPARE(p.stats(0).current, qint64(1500));
    QCOMPARE(p.stats(5).current, qint64(2600));
}

void TestMultiChannel::bindStateMachine()
{
    UdpReceiver r;
    QVERIFY2(!r.isBound(), "构造后未绑定，isBound 应为 false");

    const quint16 port = r.bind(0, QHostAddress(QHostAddress::LocalHost));
    QVERIFY2(port > 0, "绑定失败");
    QVERIFY2(r.isBound(), "bind 后 isBound 必须为 true（否则点启动会误走关闭分支）");

    // 重复 bind：先 close 再重新绑，仍应处于已绑定
    const quint16 port2 = r.bind(0, QHostAddress(QHostAddress::LocalHost));
    QVERIFY2(port2 > 0, "重复绑定失败");
    QVERIFY(r.isBound());

    r.close();
    QVERIFY2(!r.isBound(), "close 后 isBound 必须为 false");
}

QTEST_MAIN(TestMultiChannel)
#include "test_multichannel.moc"
