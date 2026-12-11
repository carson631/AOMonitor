#ifndef SERIESBUFFER_H
#define SERIESBUFFER_H

#include <QPointF>
#include <QVector>

// ============================================================================
// SeriesBuffer：定容环形缓冲
//
// 为什么不用 QLineSeries 直接存点：
//   QLineSeries::append() 每次都要维护内部 QVector + 发信号，
//   removePoints(0,n) 更是 O(n) 搬移；采样率上到几千 Hz 时，
//   主线程会被"数据维护"拖死，跟 GPU 快不快没关系。
//   所以数据先进这个缓冲（push 是 O(1)、零分配、满了覆盖最老），
//   再由固定频率的定时器统一取快照画图 —— 数据路径和渲染路径彻底解耦。
//
// ts 的含义由调用方决定：
//   单通道波形 → 采样序号；UDP/MQTT → 报文毫秒时标（可跨设备共享时基）
// ============================================================================
class SeriesBuffer
{
public:
    struct Sample
    {
        qint64 ts = 0;      // 时标（ms 或采样序号）
        float  value = 0;   // ADC 0~4095，float 足够且省一半内存
    };

    // capacity 会向上取到 2 的幂，取模换成位与；默认 8192 点 ≈ 96 KB
    explicit SeriesBuffer(int capacity = 8192);

    void push(qint64 ts, double value);     // O(1)，满则覆盖最老并累加 dropped
    void clear();

    int    size()     const { return m_size; }
    int    capacity() const { return m_buf.size(); }
    bool   isEmpty()  const { return m_size == 0; }
    qint64 dropped()  const { return m_dropped; }   // 因容量满被覆盖的样本数

    qint64 firstTs() const;                 // 空缓冲返回 0
    qint64 lastTs()  const;                 // 空缓冲返回 0
    Sample at(int i) const;                 // i=0 是最老的样本

    // 二分查找：第一个 ts >= t / 第一个 ts > t 的逻辑下标（0..size）
    int lowerBound(qint64 ts) const;
    int upperBound(qint64 ts) const;

private:
    int idx(int i) const { return (m_head + i) & (m_buf.size() - 1); }

    QVector<Sample> m_buf;
    int    m_head    = 0;      // 最老样本的物理下标
    int    m_size    = 0;
    qint64 m_dropped = 0;
};

// ============================================================================
// 降采样与滤波
//
// 处理顺序：取时间窗内的原始采样 → 滤波（可选）→ 降采样 → 变成屏幕点。
// 滤波必须在降采样之前：反过来先抽样再平滑，被抽掉的毛刺就再也回不来了。
//
//   FilterMode::MovingAverage  滑动平均，抑制随机噪声，代价 O(n)（滑动和，非卷积）
//   FilterMode::Median         中值，专治孤立毛刺，阶跃/边沿不被抹圆
//
// 窗口按**时间**给（windowMs），内部按窗口内的平均采样间隔换算成点数，
// 这样 25 kHz 和 25 Hz 的数据源用同一个参数，物理意义一致（时间常数不变）。
// ts 是采样序号时平均间隔为 1，windowMs 就自然退化成"点数"。
// ============================================================================
namespace Decimate {

enum class Mode
{
    MinMax,
    Stride
};

enum class FilterMode
{
    None,
    MovingAverage,
    Median
};

struct Filter
{
    FilterMode mode = FilterMode::None;
    double     windowMs = 20.0;     // 时间常数；<=0 视为关闭

    bool enabled() const { return mode != FilterMode::None && windowMs > 0.0; }
};

// 把 windowMs 换算成奇数点数（最小 3）。中值窗口上限 31：再大就只是慢，去毛刺效果不再增强。
int kernelSize(qint64 firstTs, qint64 lastTs, int count, const Filter &f);

// 原地滤波，保持点数与时标不变（只改 value）。kernel < 3 直接返回。
void applyFilter(QVector<float> &values, int kernel, FilterMode mode);

// maxPoints <= 0 或窗口内点数不超过 maxPoints 时原样返回（不降采样）
QVector<QPointF> window(const SeriesBuffer &buf,
                        qint64 fromTs,
                        qint64 toTs,
                        int maxPoints,
                        Mode mode = Mode::MinMax,
                        double xOffset = 0.0,
                        double xScale = 1.0,
                        const Filter &filter = Filter());

} // namespace Decimate

#endif // SERIESBUFFER_H
