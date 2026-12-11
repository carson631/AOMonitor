#include <QtTest>
#include <QSignalSpy>

#include "seqproto.h"
#include "seqreceiver.h"
#include "sequencechecker.h"
#include "timealigner.h"
#include "spscqueue.h"

// SEQ 二进制管线纯逻辑测试：编解码 / 切帧重同步 / 序号校验 / 时基对齐 / SPSC。
// 并发管线本身（线程+P 池）走 GUI 端到端验证，这里只测可确定的算法单元。
class TestSeqPipeline : public QObject
{
    Q_OBJECT

private slots:
    // seqproto
    void protoEncodeDecode();
    void protoBadCrc();
    void protoBadMagic();
    // seqreceiver
    void receiverSplitFrames();
    void receiverResync();
    void receiverBadCrcIsolated();
    // sequencechecker
    void seqInOrder();
    void seqStartsFromFirstSample();
    void seqOutOfOrderAndDuplicate();
    void seqLostJump();
    void seqLatestWins();
    // timealigner
    void alignByTimestamp();
    void alignLatestSnapshot();
    // spsc
    void spscBasic();
    void spscFull();
};

void TestSeqPipeline::protoEncodeDecode()
{
    SeqPacket p;
    p.seq = 0x0102030405060708ULL;
    p.ts  = 123456789ULL;
    p.ch  = 5;
    p.val = 3000;
    const QByteArray f = SeqProto::encode(p);
    QCOMPARE(f.size(), SeqProto::kFrameSize);
    QCOMPARE(quint8(f[0]), SeqProto::kMagic0);
    QCOMPARE(quint8(f[1]), SeqProto::kMagic1);

    SeqPacket out;
    QString err;
    QVERIFY2(SeqProto::decode(f, &out, &err), qPrintable(err));
    QCOMPARE(out.seq, p.seq);
    QCOMPARE(out.ts, p.ts);
    QCOMPARE(out.ch, p.ch);
    QCOMPARE(out.val, p.val);
}

void TestSeqPipeline::protoBadCrc()
{
    SeqPacket p; p.seq = 1; p.ts = 2; p.ch = 0; p.val = 1000;
    QByteArray f = SeqProto::encode(p);
    f[19] ^= 0x01;                       // 改 val 低位，CRC 不再匹配
    SeqPacket out; QString err;
    QVERIFY(!SeqProto::decode(f, &out, &err));
    QVERIFY(err.contains(QStringLiteral("CRC")));
}

void TestSeqPipeline::protoBadMagic()
{
    SeqPacket p; p.seq = 1; p.ts = 2; p.ch = 0; p.val = 1000;
    QByteArray f = SeqProto::encode(p);
    f[0] = 0x00;                         // magic 头损坏
    SeqPacket out; QString err;
    QVERIFY(!SeqProto::decode(f, &out, &err));
    QVERIFY(err.contains(QStringLiteral("magic")));
}

// 两帧连续到达（合并包）→ 解出两个 packet
void TestSeqPipeline::receiverSplitFrames()
{
    SeqReceiver r;
    QSignalSpy spy(&r, &SeqReceiver::packetDecoded);
    SeqPacket a; a.seq = 1; a.ts = 100; a.ch = 0; a.val = 1111;
    SeqPacket b; b.seq = 2; b.ts = 100; b.ch = 1; b.val = 2222;
    r.feedBytes(SeqProto::encode(a) + SeqProto::encode(b));
    QCOMPARE(spy.count(), 2);
    QCOMPARE(r.fieldsParsed(), 2);
}

// 头部垃圾 + 一帧：靠 magic 重同步，垃圾计入坏帧
void TestSeqPipeline::receiverResync()
{
    SeqReceiver r;
    QSignalSpy spy(&r, &SeqReceiver::packetDecoded);
    SeqPacket p; p.seq = 9; p.ts = 500; p.ch = 3; p.val = 3333;
    const QByteArray garbage = QByteArray(5, char(0xEE));
    r.feedBytes(garbage + SeqProto::encode(p));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<SeqPacket>().ch, 3);
    QVERIFY(r.badFrames() > 0);
}

// CRC 坏帧不应吞掉其后的好帧
void TestSeqPipeline::receiverBadCrcIsolated()
{
    SeqReceiver r;
    QSignalSpy spy(&r, &SeqReceiver::packetDecoded);
    SeqPacket bad; bad.seq = 1; bad.ts = 1; bad.ch = 0; bad.val = 10;
    QByteArray badFrame = SeqProto::encode(bad);
    badFrame[19] ^= 0xFF;
    SeqPacket good; good.seq = 2; good.ts = 2; good.ch = 0; good.val = 20;
    r.feedBytes(badFrame + SeqProto::encode(good));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<SeqPacket>().val, qint64(20));
}

void TestSeqPipeline::seqInOrder()
{
    SequenceChecker c(16);
    for (quint64 i = 0; i < 8; ++i) {
        auto r = c.push(i);
        QCOMPARE(r.verdict, SequenceChecker::Verdict::InOrder);
    }
    QCOMPARE(c.inOrder(), qint64(8));
    QCOMPARE(c.lost(), qint64(0));
}

void TestSeqPipeline::seqStartsFromFirstSample()
{
    // 接收端比发送端起得晚是常态：首个样本序号很可能不是 0。
    // 若硬从 0 起算，启动前发出的帧全会被统计成"丢包"（实测一次 361 个假丢包）。
    SequenceChecker c(16);
    auto r = c.push(361);
    QCOMPARE(r.verdict, SequenceChecker::Verdict::InOrder);
    QCOMPARE(c.lost(), qint64(0));           // 首样本之前的号不算丢
    QCOMPARE(c.expected(), quint64(362));

    QCOMPARE(c.push(362).verdict, SequenceChecker::Verdict::InOrder);
    QCOMPARE(c.push(363).verdict, SequenceChecker::Verdict::InOrder);
    QCOMPARE(c.lost(), qint64(0));

    // 定基准之后，真正的缺口照常算（超出窗口视为跳变 + 丢包）
    auto jump = c.push(400);
    QCOMPARE(jump.verdict, SequenceChecker::Verdict::Jump);
    QVERIFY(c.lost() > 0);
}

void TestSeqPipeline::seqOutOfOrderAndDuplicate()
{
    SequenceChecker c(16);
    c.push(0);
    auto r1 = c.push(2);                 // 乱序：先收 2，1 还没到
    QCOMPARE(r1.verdict, SequenceChecker::Verdict::OutOfOrder);
    auto r2 = c.push(2);                 // 重复
    QCOMPARE(r2.verdict, SequenceChecker::Verdict::Duplicate);
    c.push(1);                           // 补齐缺口 → 窗口滑到 3
    QCOMPARE(c.expected(), quint64(3));
    QCOMPARE(c.outOfOrder(), qint64(1));
    QCOMPARE(c.duplicate(), qint64(1));
}

void TestSeqPipeline::seqLostJump()
{
    SequenceChecker c(16);
    c.push(0);
    auto r = c.push(20);                 // 超出窗口 [0,16)，中间算丢
    QCOMPARE(r.verdict, SequenceChecker::Verdict::Jump);
    QVERIFY(r.lostAdded > 0);
    QCOMPARE(c.lost(), r.lostAdded);
}

void TestSeqPipeline::seqLatestWins()
{
    SequenceChecker c;
    QVERIFY(c.acceptLatest(0, 10));      // 首值采纳
    QVERIFY(!c.acceptLatest(0, 9));      // 旧序号不覆盖
    QVERIFY(c.acceptLatest(0, 11));      // 新序号采纳
    QVERIFY(c.acceptLatest(1, 5));       // 通道独立
}

void TestSeqPipeline::alignByTimestamp()
{
    TimeAligner a(8);
    a.setExpectedChannels(2);
    // 故意乱序到达：ts=200 的 CH1 先到，ts=100 的两通道后到
    QVERIFY(!a.push(200, 1, 21));        // ts=200 只到 1 通道，未凑齐
    QVERIFY(!a.push(100, 0, 10));
    QVERIFY(a.push(100, 1, 11));         // ts=100 凑齐 2 通道 → 成一帧
    auto snaps = a.snapshots();
    QCOMPARE(snaps.size(), 2);
    // 按 ts 排序，不按到达顺序：第一帧是 ts=100
    QCOMPARE(snaps[0].ts, quint64(100));
    QVERIFY(snaps[0].valid[0]);
    QVERIFY(snaps[0].valid[1]);
    QCOMPARE(snaps[0].value[0], qint64(10));
    QCOMPARE(snaps[0].value[1], qint64(11));
    QCOMPARE(snaps[1].ts, quint64(200));
    QVERIFY(!snaps[1].valid[0]);         // ts=200 缺 CH0
}

void TestSeqPipeline::alignLatestSnapshot()
{
    TimeAligner a;
    a.push(100, 0, 1);
    a.push(200, 0, 2);
    a.push(300, 0, 3);
    const auto s = a.latest();
    QCOMPARE(s.ts, quint64(300));
    QCOMPARE(s.value[0], qint64(3));
}

void TestSeqPipeline::spscBasic()
{
    SPSCQueue<int> q(8);
    QVERIFY(q.empty());
    for (int i = 0; i < 5; ++i)
        QVERIFY(q.push(i));
    QCOMPARE(q.size(), std::size_t(5));
    for (int i = 0; i < 5; ++i) {
        int v = -1;
        QVERIFY(q.pop(v));
        QCOMPARE(v, i);
    }
    QVERIFY(q.empty());
}

void TestSeqPipeline::spscFull()
{
    SPSCQueue<int> q(4);                 // 内部向上取 2 的幂，可用容量以 capacity() 为准
    const std::size_t cap = q.capacity();
    QVERIFY(cap >= 4);
    for (std::size_t i = 0; i < cap; ++i)
        QVERIFY(q.push(int(i)));
    QVERIFY(!q.push(99));                // 满 → 拒收（实时丢最新）
    int v = -1;
    QVERIFY(q.pop(v));
    QCOMPARE(v, 0);
    QVERIFY(q.push(99));                 // 腾出后可读
}

QTEST_MAIN(TestSeqPipeline)
#include "test_seqpipeline.moc"
