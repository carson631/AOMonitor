#include <QtTest/QtTest>

#include "seriesbuffer.h"

#include <QElapsedTimer>
#include <QtMath>

// SeriesBuffer / Decimate 的纯逻辑测试：不创建窗口、不需要显示环境。
// 覆盖点：
//   环形缓冲回绕后的顺序与容量、丢弃计数、时间窗裁剪、
//   桶内极值降采样"尖峰不被抽掉"、x 单调不减、抽样上限、x 偏移/缩放
class TestSeriesBuffer : public QObject
{
    Q_OBJECT

private slots:
    void capacityRoundsUpToPowerOfTwo();
    void pushKeepsChronologicalOrderAfterWrap();
    void droppedCountsOverwrittenSamples();
    void clearResetsEverything();
    void emptyBufferQueriesAreSafe();

    void windowReturnsAllPointsWhenAffordable();
    void windowTrimsByTimeRange();
    void windowOnReversedRangeIsEmpty();

    void minMaxKeepsSpike();
    void minMaxRespectsBudgetAndStaysSorted();
    void strideKeepsNewestPoint();
    void offsetAndScaleApplyToX();

    void pushIsConstantTime();          // 200k 点入队不应出现 O(n) 退化
};

void TestSeriesBuffer::capacityRoundsUpToPowerOfTwo()
{
    QCOMPARE(SeriesBuffer(1).capacity(), 2);
    QCOMPARE(SeriesBuffer(3).capacity(), 4);
    QCOMPARE(SeriesBuffer(100).capacity(), 128);
    QCOMPARE(SeriesBuffer(8192).capacity(), 8192);
}

void TestSeriesBuffer::pushKeepsChronologicalOrderAfterWrap()
{
    SeriesBuffer buf(8);
    for (int i = 0; i < 20; ++i)
        buf.push(i, i * 10);

    QCOMPARE(buf.size(), 8);
    QCOMPARE(buf.firstTs(), qint64(12));      // 最老的是第 12 个
    QCOMPARE(buf.lastTs(), qint64(19));
    for (int i = 0; i < buf.size(); ++i) {
        QCOMPARE(buf.at(i).ts, qint64(12 + i));
        QCOMPARE(double(buf.at(i).value), double((12 + i) * 10));
    }
    // 越界访问返回零值，不崩
    QCOMPARE(buf.at(-1).ts, qint64(0));
    QCOMPARE(buf.at(99).ts, qint64(0));
}

void TestSeriesBuffer::droppedCountsOverwrittenSamples()
{
    SeriesBuffer buf(4);
    for (int i = 0; i < 10; ++i)
        buf.push(i, i);
    QCOMPARE(buf.size(), 4);
    QCOMPARE(buf.dropped(), qint64(6));

    buf.clear();
    QCOMPARE(buf.dropped(), qint64(0));
}

void TestSeriesBuffer::clearResetsEverything()
{
    SeriesBuffer buf(8);
    for (int i = 0; i < 5; ++i)
        buf.push(i, i);
    buf.clear();

    QCOMPARE(buf.size(), 0);
    QVERIFY(buf.isEmpty());
    QCOMPARE(buf.firstTs(), qint64(0));
    QCOMPARE(buf.lastTs(), qint64(0));

    buf.push(100, 1);                          // 清空后从 0 号槽重新开始
    QCOMPARE(buf.size(), 1);
    QCOMPARE(buf.at(0).ts, qint64(100));
}

void TestSeriesBuffer::emptyBufferQueriesAreSafe()
{
    SeriesBuffer buf(8);
    QCOMPARE(buf.lowerBound(0), 0);
    QCOMPARE(buf.upperBound(0), 0);
    QVERIFY(Decimate::window(buf, 0, 1000, 300).isEmpty());
}

void TestSeriesBuffer::windowReturnsAllPointsWhenAffordable()
{
    SeriesBuffer buf(1024);
    for (int i = 0; i < 50; ++i)
        buf.push(1000 + i, i);

    const QVector<QPointF> pts = Decimate::window(buf, 1000, 1049, 300);
    QCOMPARE(pts.size(), 50);
    QCOMPARE(pts.first().x(), 1000.0);
    QCOMPARE(pts.last().x(), 1049.0);
    QCOMPARE(pts.last().y(), 49.0);

    // maxPoints <= 0 表示不限：同样原样返回
    QCOMPARE(Decimate::window(buf, 1000, 1049, 0).size(), 50);
}

void TestSeriesBuffer::windowTrimsByTimeRange()
{
    SeriesBuffer buf(1024);
    for (int i = 0; i < 1000; ++i)
        buf.push(i, i);                        // ts = 0..999

    const QVector<QPointF> pts = Decimate::window(buf, 900, 999, 0);
    QCOMPARE(pts.size(), 100);
    QCOMPARE(pts.first().x(), 900.0);
    QCOMPARE(pts.last().x(), 999.0);
}

void TestSeriesBuffer::windowOnReversedRangeIsEmpty()
{
    SeriesBuffer buf(64);
    for (int i = 0; i < 10; ++i)
        buf.push(i, i);
    QVERIFY(Decimate::window(buf, 8, 2, 300).isEmpty());
}

void TestSeriesBuffer::minMaxKeepsSpike()
{
    // 10000 个点里只有一个尖峰：等间隔抽样很容易漏掉它，桶内极值法必须保住
    SeriesBuffer buf(16384);
    for (int i = 0; i < 10000; ++i)
        buf.push(i, (i == 4321) ? 4000.0 : 100.0);

    const QVector<QPointF> pts = Decimate::window(buf, 0, 9999, 200);
    QVERIFY(pts.size() <= 200);

    double maxV = 0.0;
    for (const QPointF &p : pts)
        maxV = qMax(maxV, p.y());
    QCOMPARE(maxV, 4000.0);
}

void TestSeriesBuffer::minMaxRespectsBudgetAndStaysSorted()
{
    SeriesBuffer buf(8192);
    for (int i = 0; i < 8000; ++i)
        buf.push(i, 2048 + 1500 * qSin(double(i) * 0.01));

    const QVector<QPointF> pts = Decimate::window(buf, 0, 7999, 400);
    QVERIFY(!pts.isEmpty());
    QVERIFY(pts.size() <= 400);
    for (int i = 1; i < pts.size(); ++i)
        QVERIFY2(pts.at(i).x() >= pts.at(i - 1).x(), "x 必须单调不减（QLineSeries 要求）");
}

void TestSeriesBuffer::strideKeepsNewestPoint()
{
    SeriesBuffer buf(4096);
    for (int i = 0; i < 4000; ++i)
        buf.push(i, i);

    const QVector<QPointF> pts = Decimate::window(buf, 0, 3999, 100, Decimate::Mode::Stride);
    QVERIFY(pts.size() <= 100);
    QCOMPARE(pts.last().x(), 3999.0);         // 末点不能丢，否则曲线右端缺一块
}

void TestSeriesBuffer::offsetAndScaleApplyToX()
{
    SeriesBuffer buf(256);
    for (int i = 0; i < 100; ++i)
        buf.push(5000 + i, i);

    // 相对窗口左端、毫秒转秒：x = (ts - 5000) * 0.001 → 0.000 .. 0.099
    const QVector<QPointF> pts = Decimate::window(buf, 5000, 5099, 0,
                                                  Decimate::Mode::MinMax, 5000.0, 0.001);
    QCOMPARE(pts.size(), 100);
    QVERIFY(qAbs(pts.first().x() - 0.0) < 1e-9);
    QVERIFY(qAbs(pts.last().x() - 0.099) < 1e-9);
}

void TestSeriesBuffer::pushIsConstantTime()
{
    // 10 万点入队：如果哪天有人把缓冲改回"每次 removePoints(0,1)"，这里会明显退化
    SeriesBuffer buf(8192);
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < 100000; ++i)
        buf.push(i, 2048);
    const qint64 ms = t.elapsed();

    QCOMPARE(buf.size(), 8192);
    QVERIFY2(ms < 1000, qPrintable(QStringLiteral("10 万点入队耗时 %1 ms，疑似 O(n) 退化").arg(ms)));
}

QTEST_APPLESS_MAIN(TestSeriesBuffer)
#include "test_seriesbuffer.moc"
