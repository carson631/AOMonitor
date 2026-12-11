#include "seriesbuffer.h"

#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace {

int ceilPow2(int v)
{
    if (v <= 2)
        return 2;
    int p = 2;
    while (p < v && p < (1 << 30))
        p <<= 1;
    return p;
}

} // namespace

SeriesBuffer::SeriesBuffer(int capacity)
    : m_buf(ceilPow2(capacity))
{
    Q_ASSERT((m_buf.size() & (m_buf.size() - 1)) == 0);   // 必须是 2 的幂，才能用位与取模
}

void SeriesBuffer::push(qint64 ts, double value)
{
    const Sample s{ ts, float(value) };
    if (m_size < m_buf.size()) {
        m_buf[idx(m_size)] = s;
        ++m_size;
        return;
    }
    // 满了：覆盖最老的那个，头指针前移。drop 计数便于判断"窗口是不是被冲掉了"
    m_buf[m_head] = s;
    m_head = (m_head + 1) & (m_buf.size() - 1);
    ++m_dropped;
}

void SeriesBuffer::clear()
{
    m_head = 0;
    m_size = 0;
    m_dropped = 0;
}

qint64 SeriesBuffer::firstTs() const
{
    return m_size > 0 ? m_buf[m_head].ts : 0;
}

qint64 SeriesBuffer::lastTs() const
{
    return m_size > 0 ? m_buf[idx(m_size - 1)].ts : 0;
}

SeriesBuffer::Sample SeriesBuffer::at(int i) const
{
    if (i < 0 || i >= m_size)
        return Sample{};
    return m_buf[idx(i)];
}

int SeriesBuffer::lowerBound(qint64 ts) const
{
    int lo = 0, hi = m_size;
    while (lo < hi) {
        const int mid = lo + (hi - lo) / 2;
        if (at(mid).ts < ts)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

int SeriesBuffer::upperBound(qint64 ts) const
{
    int lo = 0, hi = m_size;
    while (lo < hi) {
        const int mid = lo + (hi - lo) / 2;
        if (at(mid).ts <= ts)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

namespace Decimate {

QVector<QPointF> window(const SeriesBuffer &buf,
                        qint64 fromTs,
                        qint64 toTs,
                        int maxPoints,
                        Mode mode,
                        double xOffset,
                        double xScale)
{
    QVector<QPointF> out;
    if (buf.isEmpty() || toTs < fromTs)
        return out;

    const int lo = buf.lowerBound(fromTs);
    const int hi = buf.upperBound(toTs);
    const int n  = hi - lo;
    if (n <= 0)
        return out;

    auto xOf = [xOffset, xScale](qint64 ts) {
        return (double(ts) - xOffset) * xScale;
    };

    // 点数本来就画得动 → 原样返回，不引入任何抽样误差
    if (maxPoints <= 0 || n <= maxPoints) {
        out.reserve(n);
        for (int i = lo; i < hi; ++i) {
            const SeriesBuffer::Sample s = buf.at(i);
            out.append(QPointF(xOf(s.ts), double(s.value)));
        }
        return out;
    }

    if (mode == Mode::Stride) {
        // 等间隔抽样：末点强制保留，否则曲线右端会"缺一块"
        const int keep = maxPoints;
        const double step = double(n) / double(keep);
        out.reserve(keep);
        for (int k = 0; k < keep - 1; ++k) {
            const int i = lo + int(std::floor(k * step));
            const SeriesBuffer::Sample s = buf.at(qBound(lo, i, hi - 1));
            out.append(QPointF(xOf(s.ts), double(s.value)));
        }
        const SeriesBuffer::Sample last = buf.at(hi - 1);
        out.append(QPointF(xOf(last.ts), double(last.value)));
        return out;
    }

    // MinMax：每个桶取最小/最大各一个，按时间先后输出 —— 尖峰不会被抽掉
    const int buckets = qMax(1, maxPoints / 2);
    out.reserve(buckets * 2);
    for (int b = 0; b < buckets; ++b) {
        const int s = lo + int(qint64(b) * n / buckets);
        int e = lo + int(qint64(b + 1) * n / buckets);
        if (b == buckets - 1)
            e = hi;
        if (e <= s)
            continue;

        int iMin = s, iMax = s;
        float vMin = buf.at(s).value;
        float vMax = vMin;
        for (int i = s + 1; i < e; ++i) {
            const float v = buf.at(i).value;
            if (v < vMin) { vMin = v; iMin = i; }
            if (v > vMax) { vMax = v; iMax = i; }
        }
        // 先来的先输出，保证 x 单调不减（QLineSeries 要求按 x 递增）
        const int iFirst = qMin(iMin, iMax);
        const int iLast  = qMax(iMin, iMax);
        const SeriesBuffer::Sample a = buf.at(iFirst);
        out.append(QPointF(xOf(a.ts), double(a.value)));
        if (iLast != iFirst) {
            const SeriesBuffer::Sample c = buf.at(iLast);
            out.append(QPointF(xOf(c.ts), double(c.value)));
        }
    }
    return out;
}

} // namespace Decimate
