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

    // 滤波：先于降采样，只改 value 不改 ts
    void filterKernelFollowsSampleInterval();
    void filterKernelIsOddAndCapped();
    void movingAverageSmoothsSpikeKeepingEnds();
    void medianKillsSingleSpike();
    void medianKeepsStepEdge();
    void filterKeepsPointCountAndTimestamps();
    void filterBeforeDecimateRemovesSpikeFromPlot();
    void filterNoneIsIdentity();

    void pushIsConstantTime();          // 200k 点入队不应出现 O(n) 退化
    void filterOnLargeWindowStaysFast();// 30 万点窗口的滤波不能让单帧重绘失控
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

void TestSeriesBuffer::filterKernelFollowsSampleInterval()
{
    Decimate::Filter f;
    f.mode = Decimate::FilterMode::MovingAverage;

    // 1 ms 一个点：10 ms 窗口 → 11 点
    f.windowMs = 10.0;
    QCOMPARE(Decimate::kernelSize(0, 100, 101, f), 11);

    // 4 ms 一个点：10 ms 只能覆盖 2.5 个点 → 取整到 3
    QCOMPARE(Decimate::kernelSize(0, 400, 101, f), 3);

    // 25 ms 一个点：10 ms 比一个采样间隔还短 → 仍给最小的 3 点，不退化成"不滤波"
    QCOMPARE(Decimate::kernelSize(0, 2500, 101, f), 3);
}

void TestSeriesBuffer::filterKernelIsOddAndCapped()
{
    Decimate::Filter f;
    f.mode = Decimate::FilterMode::MovingAverage;
    f.windowMs = 20.0;                       // 20 个点 → 偶数，必须补成 21
    QCOMPARE(Decimate::kernelSize(0, 100, 101, f), 21);

    f.windowMs = 1000.0;                     // 平均窗口可以很大
    QCOMPARE(Decimate::kernelSize(0, 100, 101, f), 1001);

    f.mode = Decimate::FilterMode::Median;   // 中值夹在 31 点：再大只是慢
    f.windowMs = 1000.0;
    QCOMPARE(Decimate::kernelSize(0, 100, 101, f), 31);

    // 关闭时直接返回 1，调用方据此跳过整个滤波路径
    Decimate::Filter off;
    QCOMPARE(Decimate::kernelSize(0, 100, 101, off), 1);
}

void TestSeriesBuffer::movingAverageSmoothsSpikeKeepingEnds()
{
    QVector<float> v(10, 100.0f);
    v[5] = 200.0f;

    Decimate::applyFilter(v, 5, Decimate::FilterMode::MovingAverage);
    QCOMPARE(v.size(), 10);

    // 5 点平均把孤立毛刺摊到邻域：200 变成 120
    QCOMPARE(double(v[5]), 120.0);
    QCOMPARE(double(v[3]), 120.0);
    QCOMPARE(double(v[7]), 120.0);
    // 两端按实际点数归一化，不补零，所以不会塌下去
    QCOMPARE(double(v[0]), 100.0);
    QCOMPARE(double(v[9]), 100.0);
}

void TestSeriesBuffer::medianKillsSingleSpike()
{
    QVector<float> v(10, 100.0f);
    v[5] = 200.0f;

    Decimate::applyFilter(v, 3, Decimate::FilterMode::Median);
    for (int i = 0; i < v.size(); ++i)
        QCOMPARE(double(v[i]), 100.0);       // 孤立单点毛刺被完全剔除
}

void TestSeriesBuffer::medianKeepsStepEdge()
{
    QVector<float> v(20);
    for (int i = 0; i < 20; ++i)
        v[i] = (i < 10) ? 100.0f : 300.0f;

    Decimate::applyFilter(v, 5, Decimate::FilterMode::Median);
    QCOMPARE(double(v[2]), 100.0);           // 平坦段保持原值
    QCOMPARE(double(v[17]), 300.0);
    // 边沿只被抹掉不到半个窗口，中间不出现"斜坡被拉长"的假过渡
    QCOMPARE(double(v[9]), 100.0);
    QCOMPARE(double(v[10]), 300.0);
}

void TestSeriesBuffer::filterKeepsPointCountAndTimestamps()
{
    SeriesBuffer buf(1024);
    for (int i = 0; i < 200; ++i)
        buf.push(i, 100);

    Decimate::Filter f;
    f.mode = Decimate::FilterMode::MovingAverage;
    f.windowMs = 5.0;                        // 间隔 1 → 5 点

    const QVector<QPointF> raw = Decimate::window(buf, 0, 199, 0);
    const QVector<QPointF> flt = Decimate::window(buf, 0, 199, 0, Decimate::Mode::MinMax,
                                                  0.0, 1.0, f);
    QCOMPARE(flt.size(), raw.size());
    for (int i = 0; i < raw.size(); ++i)
        QCOMPARE(flt.at(i).x(), raw.at(i).x());   // 时标/序号不能被滤波改动
}

void TestSeriesBuffer::filterBeforeDecimateRemovesSpikeFromPlot()
{
    SeriesBuffer buf(8192);
    for (int i = 0; i < 4000; ++i)
        buf.push(i, 2048);
    buf.push(4000, 4000);                    // 一个明显尖峰
    for (int i = 4001; i < 8000; ++i)
        buf.push(i, 2048);

    Decimate::Filter f;
    f.mode = Decimate::FilterMode::Median;
    f.windowMs = 5.0;

    auto maxY = [](const QVector<QPointF> &pts) {
        double m = 0;
        for (const QPointF &p : pts)
            m = qMax(m, p.y());
        return m;
    };

    QCOMPARE(maxY(Decimate::window(buf, 0, 7999, 400)), 4000.0);   // 不滤波：桶内极值保住了尖峰
    QVERIFY(maxY(Decimate::window(buf, 0, 7999, 400, Decimate::Mode::MinMax,
                                  0.0, 1.0, f)) < 2100.0);          // 先滤波：尖峰进不了图
}

void TestSeriesBuffer::filterNoneIsIdentity()
{
    SeriesBuffer buf(512);
    for (int i = 0; i < 300; ++i)
        buf.push(i, 2048 + 300 * qSin(double(i) * 0.1));

    const QVector<QPointF> a = Decimate::window(buf, 0, 299, 60);
    const QVector<QPointF> b = Decimate::window(buf, 0, 299, 60, Decimate::Mode::MinMax,
                                                0.0, 1.0, Decimate::Filter());
    QCOMPARE(a.size(), b.size());
    for (int i = 0; i < a.size(); ++i) {
        QCOMPARE(a.at(i).x(), b.at(i).x());
        QCOMPARE(a.at(i).y(), b.at(i).y());
    }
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

void TestSeriesBuffer::filterOnLargeWindowStaysFast()
{
    // 12 s × 25 kHz ≈ 30 万点，这是 UDP 高采样率下单帧要处理的最坏情况
    const int n = 300000;
    SeriesBuffer buf(1 << 19);
    for (int i = 0; i < n; ++i)
        buf.push(i, 2048 + 1500 * qSin(double(i) * 0.001));

    Decimate::Filter f;
    f.mode = Decimate::FilterMode::MovingAverage;
    f.windowMs = 50.0;                        // 间隔 1 ms → 51 点

    QElapsedTimer t;
    t.start();
    const QVector<QPointF> ma = Decimate::window(buf, 0, n - 1, 800, Decimate::Mode::MinMax,
                                                 0.0, 1.0, f);
    const qint64 msMa = t.elapsed();

    f.mode = Decimate::FilterMode::Median;    // 中值被夹到 31 点，30 万点仍要能跑
    f.windowMs = 50.0;
    t.restart();
    const QVector<QPointF> med = Decimate::window(buf, 0, n - 1, 800, Decimate::Mode::MinMax,
                                                  0.0, 1.0, f);
    const qint64 msMed = t.elapsed();

    QVERIFY(!ma.isEmpty() && !med.isEmpty());
    QVERIFY(ma.size() <= 800 && med.size() <= 800);   // 滤波不能把点数预算撑爆
    QVERIFY2(msMa < 200, qPrintable(QStringLiteral("30 万点滑动平均耗时 %1 ms").arg(msMa)));
    // Debug 下 30 万点中值约 0.4~1.2s（Release 17ms）；只防 O(n·k) 退化，不卡死在机器负载上
    QVERIFY2(msMed < 2500, qPrintable(QStringLiteral("30 万点中值耗时 %1 ms").arg(msMed)));
    qInfo("filter perf @300k pts: MA(51)=%lld ms, Median(31)=%lld ms", msMa, msMed);
}

QTEST_APPLESS_MAIN(TestSeriesBuffer)
#include "test_seriesbuffer.moc"
