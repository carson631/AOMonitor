#include "seriesbuffer.h"

#include <QVarLengthArray>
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

int kernelSize(qint64 firstTs, qint64 lastTs, int count, const Filter &f)
{
    if (!f.enabled() || count < 3)
        return 1;

    // 窗口内的平均采样间隔：ts 是毫秒时得到"每点几毫秒"，是采样序号时得到 1
    const double span = double(lastTs - firstTs);
    const double step = span > 0.0 ? span / double(count - 1) : 1.0;
    int k = int(std::lround(f.windowMs / qMax(step, 1e-6)));

    if (k < 3)
        k = 3;
    if ((k & 1) == 0)
        ++k;                                   // 奇数窗口，中位数与中心点对齐

    const int cap = (f.mode == FilterMode::Median) ? 31 : 2047;
    return qMin(k, cap);
}

void applyFilter(QVector<float> &values, int kernel, FilterMode mode)
{
    const int n = values.size();
    if (kernel < 3 || n < 3 || mode == FilterMode::None)
        return;

    const int half = kernel / 2;
    QVector<float> out(n);

    if (mode == FilterMode::MovingAverage) {
        // 滑动和：进一个出一个，O(n) 而不是 O(n·k)。
        // 两端窗口被缓冲边界截断时按实际点数归一化，不补零，避免曲线首尾被拉低。
        double sum = 0.0;
        int l = 0, r = -1;
        for (int i = 0; i < n; ++i) {
            const int wantL = qMax(0, i - half);
            const int wantR = qMin(n - 1, i + half);
            while (r < wantR)
                sum += double(values[++r]);
            while (l < wantL)
                sum -= double(values[l++]);
            out[i] = float(sum / double(r - l + 1));
        }
        values.swap(out);
        return;
    }

    // 中值：孤立毛刺直接消失，阶跃边沿保留（这点比平均更适合看开关量/光敏跳变）
    QVarLengthArray<float, 32> win;
    for (int i = 0; i < n; ++i) {
        const int s = qMax(0, i - half);
        const int e = qMin(n - 1, i + half);
        win.clear();
        for (int j = s; j <= e; ++j)
            win.append(values[j]);
        const int mid = win.size() / 2;
        std::nth_element(win.begin(), win.begin() + mid, win.end());
        out[i] = win[mid];
    }
    values.swap(out);
}

QVector<QPointF> window(const SeriesBuffer &buf,
                        qint64 fromTs,
                        qint64 toTs,
                        int maxPoints,
                        Mode mode,
                        double xOffset,
                        double xScale,
                        const Filter &filter)
{
    QVector<QPointF> out;
    if (buf.isEmpty() || toTs < fromTs)
        return out;

    const int lo = buf.lowerBound(fromTs);
    const int hi = buf.upperBound(toTs);
    const int n  = hi - lo;
    if (n <= 0)
        return out;

    // 滤波先于降采样：否则被降采样抽掉的毛刺在后续平滑里已经找不回来了
    QVector<float> filtered;
    if (filter.enabled() && n >= 3) {
        const int kernel = kernelSize(buf.at(lo).ts, buf.at(hi - 1).ts, n, filter);
        if (kernel >= 3) {
            filtered.resize(n);
            for (int i = 0; i < n; ++i)
                filtered[i] = buf.at(lo + i).value;
            applyFilter(filtered, kernel, filter.mode);
        }
    }
    auto valueAt = [&](int i) -> double {
        return filtered.isEmpty() ? double(buf.at(i).value)
                                  : double(filtered[i - lo]);
    };

    auto xOf = [xOffset, xScale](qint64 ts) {
        return (double(ts) - xOffset) * xScale;
    };

    // 点数本来就画得动 → 原样返回，不引入任何抽样误差
    if (maxPoints <= 0 || n <= maxPoints) {
        out.reserve(n);
        for (int i = lo; i < hi; ++i) {
            const SeriesBuffer::Sample s = buf.at(i);
            out.append(QPointF(xOf(s.ts), valueAt(i)));
        }
        return out;
    }

    if (mode == Mode::Stride) {
        // 等间隔抽样：末点强制保留，否则曲线右端会"缺一块"
        const int keep = maxPoints;
        const double step = double(n) / double(keep);
        out.reserve(keep);
        for (int k = 0; k < keep - 1; ++k) {
            const int i = qBound(lo, lo + int(std::floor(k * step)), hi - 1);
            out.append(QPointF(xOf(buf.at(i).ts), valueAt(i)));
        }
        const SeriesBuffer::Sample last = buf.at(hi - 1);
        out.append(QPointF(xOf(last.ts), valueAt(hi - 1)));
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
        double vMin = valueAt(s);
        double vMax = vMin;
        for (int i = s + 1; i < e; ++i) {
            const double v = valueAt(i);
            if (v < vMin) { vMin = v; iMin = i; }
            if (v > vMax) { vMax = v; iMax = i; }
        }
        // 先来的先输出，保证 x 单调不减（QLineSeries 要求按 x 递增）
        const int iFirst = qMin(iMin, iMax);
        const int iLast  = qMax(iMin, iMax);
        out.append(QPointF(xOf(buf.at(iFirst).ts), valueAt(iFirst)));
        if (iLast != iFirst)
            out.append(QPointF(xOf(buf.at(iLast).ts), valueAt(iLast)));
    }
    return out;
}

} // namespace Decimate
