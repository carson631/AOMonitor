// Modbus RTU 解析器单测（Qt Test）
// 被测对象：ModbusRtuParser —— CRC16、组帧、切帧、异常帧、坏帧恢复。
// 全部脱离界面跑，无头（offscreen）可用。

#include <QtTest>
#include <QSignalSpy>

#include "modbusrtu.h"

using namespace Qt::Literals::StringLiterals;

class TestModbusRtu : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();

    // CRC / 组帧
    void testCrc16KnownVector();
    void testCrc16KnownVector_data();
    void testAppendAndValidateCrc();
    void testBuildReadHoldings();
    void testBuildWriteSingle();
    void testBuildWriteMultiple();
    void testBuildResponseAndException();

    // 解析正常帧
    void testReadResponse();
    void testReadResponseMultipleRegisters();
    void testWriteSingleResponse();
    void testExceptionFrame();
    void testSlaveRoleRequest();

    // 字节流边界
    void testHalfPacketAcrossFeeds();
    void testMultipleFramesOneFeed();
    void testGarbageBeforeFrame();
    void testBadCrcDropped();
    void testSilenceTimeoutResync();
    void testResetClearsPending();

    // Modbus TCP / MBAP
    void testMbapRoundTrip();
    void testMbapParseBadHeader();
    void testMbapFramerHalfPacket();
    void testMbapFramerTwoAdusOneFeed();
    void testMbapFramerResync();
    void testMbapResponseFeedsRtuParser();

    // 超时重发
    void testRetryFirstSend();
    void testRetryOnResponse();
    void testRetryResendsThenTimeout();
    void testRetryAbort();

private:
    QByteArray frame(const QString &hexWithoutCrc)
    {
        return ModbusRtuParser::appendCrc(QByteArray::fromHex(hexWithoutCrc.toLatin1()));
    }
};

void TestModbusRtu::initTestCase()
{
    qRegisterMetaType<ModbusFrame>("ModbusFrame");
}

// ---------- CRC ----------

void TestModbusRtu::testCrc16KnownVector_data()
{
    QTest::addColumn<QByteArray>("payload");
    QTest::addColumn<quint16>("crc");

    // Modbus 标准测试向量（低字节在前，所以整帧末尾是 C5 CD）
    QTest::newRow("03请求10寄存器") << QByteArray::fromHex("01030000000A") << quint16(0xCDC5);
    QTest::newRow("03请求1寄存器")  << QByteArray::fromHex("010300000001") << quint16(0x0A84);
    QTest::newRow("03响应500")      << QByteArray::fromHex("01030201F4")   << quint16(0x53B8);
    QTest::newRow("异常02")         << QByteArray::fromHex("018302")      << quint16(0xF1C0);
    QTest::newRow("06写100")        << QByteArray::fromHex("010600000064") << quint16(0x2188);
}

void TestModbusRtu::testCrc16KnownVector()
{
    QFETCH(QByteArray, payload);
    QFETCH(quint16, crc);
    QCOMPARE(ModbusRtuParser::crc16Of(payload), crc);
}

void TestModbusRtu::testAppendAndValidateCrc()
{
    const QByteArray payload = QByteArray::fromHex("01030201F4");
    const QByteArray f = ModbusRtuParser::appendCrc(payload);
    QCOMPARE(f, QByteArray::fromHex("01030201F4B853"));
    QVERIFY(ModbusRtuParser::validCrc(f));

    QByteArray broken = f;
    broken[3] = static_cast<char>(broken[3] ^ 0x01);   // 篡改数据区
    QVERIFY(!ModbusRtuParser::validCrc(broken));
    QVERIFY(!ModbusRtuParser::validCrc(QByteArray::fromHex("0103")));  // 太短
}

// ---------- 组帧 ----------

void TestModbusRtu::testBuildReadHoldings()
{
    QCOMPARE(ModbusRtuParser::buildReadHoldings(1, 0, 1),
             QByteArray::fromHex("010300000001840A"));
    QCOMPARE(ModbusRtuParser::buildReadHoldings(1, 0, 10),
             QByteArray::fromHex("01030000000AC5CD"));
}

void TestModbusRtu::testBuildWriteSingle()
{
    QCOMPARE(ModbusRtuParser::buildWriteSingle(1, 0, 100),
             QByteArray::fromHex("0106000000648821"));
}

void TestModbusRtu::testBuildWriteMultiple()
{
    const QByteArray f = ModbusRtuParser::buildWriteMultiple(1, 0, {0x1234, 0x5678});
    QCOMPARE(f.left(11), QByteArray::fromHex("0110000000020412345678"));
    QVERIFY(ModbusRtuParser::validCrc(f));
}

void TestModbusRtu::testBuildResponseAndException()
{
    const QByteArray r = ModbusRtuParser::buildReadResponse(1, 0x03, {500});
    QCOMPARE(r, QByteArray::fromHex("01030201F4B853"));
    const QByteArray e = ModbusRtuParser::buildException(1, 0x03, 0x02);
    QCOMPARE(e, QByteArray::fromHex("018302C0F1"));
}

// ---------- 解析 ----------

void TestModbusRtu::testReadResponse()
{
    ModbusRtuParser p;
    QSignalSpy valueSpy(&p, &ModbusRtuParser::frameParsed);
    QSignalSpy frameSpy(&p, &ModbusRtuParser::frameDecoded);

    p.feed(QByteArray::fromHex("01030201F4B853"));    // addr1 func03 2字节 值500

    QCOMPARE(valueSpy.count(), 1);
    QCOMPARE(valueSpy.at(0).at(0).toLongLong(), qint64(500));
    QCOMPARE(frameSpy.count(), 1);
    const ModbusFrame f = qvariant_cast<ModbusFrame>(frameSpy.at(0).at(0));
    QCOMPARE(f.addr, quint8(1));
    QCOMPARE(f.func, quint8(0x03));
    QVERIFY(!f.exception);
    QVERIFY(f.crcOk);
    QCOMPARE(f.registers.size(), 1);
    QCOMPARE(f.registers.first(), quint16(500));
    QVERIFY(f.describe().contains(QLatin1String("regs=[500]")));
}

void TestModbusRtu::testReadResponseMultipleRegisters()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    p.feed(QByteArray::fromHex("01030412345678"));    // 先补 CRC
    // 上面是残缺帧，用 appendCrc 重新构造
    p.reset();
    spy.clear();
    p.feed(frame(QStringLiteral("01030412345678")));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(0x1234));  // value 取第一个寄存器
}

void TestModbusRtu::testWriteSingleResponse()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    p.feed(QByteArray::fromHex("0106000000648821"));   // 写 100 的回显
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(100));
}

void TestModbusRtu::testExceptionFrame()
{
    ModbusRtuParser p;
    QSignalSpy frameSpy(&p, &ModbusRtuParser::frameDecoded);
    QSignalSpy valueSpy(&p, &ModbusRtuParser::frameParsed);
    p.feed(QByteArray::fromHex("018302C0F1"));          // 非法数据地址
    QCOMPARE(frameSpy.count(), 1);
    const ModbusFrame f = qvariant_cast<ModbusFrame>(frameSpy.at(0).at(0));
    QVERIFY(f.exception);
    QCOMPARE(f.exCode, quint8(0x02));
    QCOMPARE(f.func, quint8(0x83));
    QCOMPARE(valueSpy.count(), 0);                       // 异常帧不出数值
}

void TestModbusRtu::testSlaveRoleRequest()
{
    ModbusRtuParser p;
    p.setRole(ModbusRtuParser::Role::Slave);
    QSignalSpy frameSpy(&p, &ModbusRtuParser::frameDecoded);
    p.feed(QByteArray::fromHex("010300000001840A"));    // 主站请求
    QCOMPARE(frameSpy.count(), 1);
    const ModbusFrame f = qvariant_cast<ModbusFrame>(frameSpy.at(0).at(0));
    QCOMPARE(f.func, quint8(0x03));
    QCOMPARE(f.data, QByteArray::fromHex("00000001"));
}

// ---------- 字节流边界 ----------

void TestModbusRtu::testHalfPacketAcrossFeeds()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    const QByteArray f = QByteArray::fromHex("01030201F4B853");

    p.feed(f.left(4));
    QCOMPARE(spy.count(), 0);
    QCOMPARE(p.buffered(), 4);
    p.feed(f.mid(4));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(500));
    QCOMPARE(p.buffered(), 0);
}

void TestModbusRtu::testMultipleFramesOneFeed()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    const QByteArray f1 = QByteArray::fromHex("01030201F4B853");  // 500
    const QByteArray f2 = QByteArray::fromHex("0103021234B533");  // 0x1234
    p.feed(f1 + f2);
    QCOMPARE(spy.count(), 2);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(500));
    QCOMPARE(spy.at(1).at(0).toLongLong(), qint64(0x1234));
}

void TestModbusRtu::testGarbageBeforeFrame()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    QSignalSpy badSpy(&p, &ModbusRtuParser::badFrame);
    p.feed(QByteArray::fromHex("FFFFFF00") + QByteArray::fromHex("01030201F4B853"));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(500));
    QVERIFY(badSpy.count() >= 1);                        // 前导垃圾会报一次
}

void TestModbusRtu::testBadCrcDropped()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    QSignalSpy badSpy(&p, &ModbusRtuParser::badFrame);
    QByteArray bad = QByteArray::fromHex("01030201F4B853");
    bad[3] = static_cast<char>(bad[3] ^ 0x01);
    p.feed(bad);
    QCOMPARE(spy.count(), 0);
    QVERIFY(badSpy.count() >= 1);
}

void TestModbusRtu::testSilenceTimeoutResync()
{
    ModbusRtuParser p;
    p.setBaudRate(9600);                                 // 3.5字符 ≈ 4ms
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    const QByteArray f = QByteArray::fromHex("01030201F4B853");

    p.feed(f.left(3));
    QTest::qWait(30);                                    // 超过静默窗口
    p.feed(f.mid(3));                                    // 残帧已丢，这半截不能拼成帧
    QCOMPARE(spy.count(), 0);

    p.feed(f);                                           // 完整新帧正常解析
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(500));
}

void TestModbusRtu::testResetClearsPending()
{
    ModbusRtuParser p;
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    const QByteArray f = QByteArray::fromHex("01030201F4B853");
    p.feed(f.left(5));
    QCOMPARE(p.buffered(), 5);
    p.reset();
    QCOMPARE(p.buffered(), 0);
    p.feed(f.mid(5));
    QCOMPARE(spy.count(), 0);
}

// ---------- Modbus TCP / MBAP ----------

void TestModbusRtu::testMbapRoundTrip()
{
    // 03 读保持寄存器请求：addr=1 func=03 start=0 count=1 + CRC
    const QByteArray rtu = ModbusRtuParser::buildReadHoldings(1, 0, 1);  // 8 字节
    const QByteArray adu = ModbusTcpFramer::rtuToMbap(rtu, 0x1234);
    QCOMPARE(adu.size(), 12);                       // 7B 头 + addr(作 unit) + func + 4B data
    QCOMPARE(quint8(adu[0]), quint8(0x12));
    QCOMPARE(quint8(adu[1]), quint8(0x34));
    QCOMPARE(quint8(adu[2]), quint8(0x00));         // 协议 ID
    QCOMPARE(quint8(adu[3]), quint8(0x00));
    QCOMPARE(quint8(adu[4]), quint8(0x00));         // 长度高
    QCOMPARE(quint8(adu[5]), quint8(0x06));         // 长度低 = unit(1) + PDU(5)
    QCOMPARE(quint8(adu[6]), quint8(0x01));         // unit id = 原 addr

    ModbusTcpFramer::MbapAdu parsed;
    QVERIFY(ModbusTcpFramer::parseMbap(adu, parsed));
    QCOMPARE(parsed.txId, quint16(0x1234));
    QCOMPARE(parsed.unitId, quint8(1));
    QCOMPARE(parsed.pdu, rtu.mid(1, rtu.size() - 3)); // func + data，无 CRC

    const QByteArray back = ModbusTcpFramer::mbapToRtu(adu);
    QCOMPARE(back, rtu);                             // 转回 RTU 帧字节完全一致
}

void TestModbusRtu::testMbapParseBadHeader()
{
    ModbusTcpFramer::MbapAdu out;
    QByteArray adu = QByteArray::fromHex("00010001000601030201F4");  // 协议 ID=1
    QVERIFY(!ModbusTcpFramer::parseMbap(adu, out));
    adu = QByteArray::fromHex("00010000000101");                     // 长度=1 越界
    QVERIFY(!ModbusTcpFramer::parseMbap(adu, out));
    QVERIFY(!ModbusTcpFramer::parseMbap(QByteArray::fromHex("0001"), out)); // 太短
}

void TestModbusRtu::testMbapFramerHalfPacket()
{
    ModbusTcpFramer f;
    QSignalSpy spy(&f, &ModbusTcpFramer::aduReady);
    const QByteArray adu = QByteArray::fromHex("00010000000501030201F4");
    f.feed(adu.left(5));
    QCOMPARE(spy.count(), 0);
    QCOMPARE(f.buffered(), 5);
    f.feed(adu.mid(5, 3));
    QCOMPARE(spy.count(), 0);
    f.feed(adu.mid(8));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(f.buffered(), 0);
    QCOMPARE(spy.at(0).at(1).toUInt(), quint16(1));
}

void TestModbusRtu::testMbapFramerTwoAdusOneFeed()
{
    ModbusTcpFramer f;
    QSignalSpy spy(&f, &ModbusTcpFramer::aduReady);
    const QByteArray a1 = QByteArray::fromHex("00010000000501030201F4");
    const QByteArray a2 = QByteArray::fromHex("00020000000501030202BC");
    f.feed(a1 + a2);
    QCOMPARE(spy.count(), 2);
    QCOMPARE(spy.at(0).at(1).toUInt(), quint16(1));
    QCOMPARE(spy.at(1).at(1).toUInt(), quint16(2));
}

void TestModbusRtu::testMbapFramerResync()
{
    ModbusTcpFramer f;
    QSignalSpy bad(&f, &ModbusTcpFramer::badAdu);
    QSignalSpy spy(&f, &ModbusTcpFramer::aduReady);
    // 前导噪声使协议 ID 非 0，分帧器逐字节丢弃后仍能解析出后面的合法 ADU
    f.feed(QByteArray::fromHex("FFFF") +
           QByteArray::fromHex("00010000000501030201F4"));
    QVERIFY(bad.count() >= 1);
    QCOMPARE(spy.count(), 1);
}

void TestModbusRtu::testMbapResponseFeedsRtuParser()
{
    // 从站 03 响应：unit=1 func=03 byteCount=2 value=500 → 转成 RTU 后喂解析器
    const QByteArray rtuResp = ModbusRtuParser::buildReadResponse(1, 0x03, {500});
    const QByteArray adu = ModbusTcpFramer::rtuToMbap(rtuResp, 7);

    ModbusRtuParser p;
    p.setBaudRate(0);
    QSignalSpy spy(&p, &ModbusRtuParser::frameParsed);
    p.feed(ModbusTcpFramer::mbapToRtu(adu));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toLongLong(), qint64(500));
}

// ---------- 超时重发 ----------

void TestModbusRtu::testRetryFirstSend()
{
    ModbusRetryController r;
    r.configure(200, 3);
    QSignalSpy sent(&r, &ModbusRetryController::sendFrame);
    QSignalSpy retry(&r, &ModbusRetryController::retryScheduled);
    r.start(QByteArray::fromHex("010300010001D4CA"));
    QCOMPARE(sent.count(), 1);
    QCOMPARE(retry.count(), 0);
    QVERIFY(r.active());
    r.abort();
}

void TestModbusRtu::testRetryOnResponse()
{
    ModbusRetryController r;
    r.configure(200, 3);
    QSignalSpy done(&r, &ModbusRetryController::completed);
    QSignalSpy sent(&r, &ModbusRetryController::sendFrame);
    r.start("req");
    r.onResponse();                                    // 立即收到响应
    QCOMPARE(done.count(), 1);
    QVERIFY(!r.active());
    QTest::qWait(300);                                 // 等过超时也不该重发
    QCOMPARE(sent.count(), 1);
}

void TestModbusRtu::testRetryResendsThenTimeout()
{
    ModbusRetryController r;
    r.configure(60, 2);                                // 60ms 超时，最多重发 2 次
    QSignalSpy sent(&r, &ModbusRetryController::sendFrame);
    QSignalSpy retry(&r, &ModbusRetryController::retryScheduled);
    QSignalSpy to(&r, &ModbusRetryController::timedOut);
    r.start("req");
    QTRY_COMPARE_WITH_TIMEOUT(retry.count(), 2, 1000); // 两次重发（QTRY 宏自带等待）
    QTRY_COMPARE_WITH_TIMEOUT(to.count(), 1, 1000);
    QCOMPARE(sent.count(), 3);                         // 首帧 + 2 次重发
    QVERIFY(!r.active());
    QCOMPARE(r.retryCount(), 2);
}

void TestModbusRtu::testRetryAbort()
{
    ModbusRetryController r;
    r.configure(200, 3);
    QSignalSpy sent(&r, &ModbusRetryController::sendFrame);
    r.start("req");
    r.abort();
    QVERIFY(!r.active());
    QTest::qWait(300);
    QCOMPARE(sent.count(), 1);                         // abort 后不再重发
}

QTEST_MAIN(TestModbusRtu)
#include "test_modbusrtu.moc"
