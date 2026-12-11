#ifndef MULTICHANNEL_H
#define MULTICHANNEL_H

#include <QObject>
#include <QVector>

// 8 通道光敏数据处理核心（纯逻辑，不碰 UI/网络，可脱离界面单测）。
//
// 职责：
//   1. 范围校验：只接受 0~4095（12 位 ADC 满量程）
//   2. 死区过滤：同一通道相邻两值差 < deadzone 视为抖动，不入库不显示
//   3. 统计加工：当前/滑动均值/峰值/最小/差分/lux 换算
//
// 每个通道独立一个滑动窗口，互不影响。窗口满后采用环形覆盖，均值用增量和
// 维护（O(1)），峰值/最小值窗口变动时重扫（窗口默认 64，8 通道代价可忽略）。
class MultiChannelProcessor : public QObject
{
    Q_OBJECT

public:
    static constexpr int kChannels = 8;

    struct ChannelStats {
        qint64 current = 0;          // 最近接受的原始值
        double mean    = 0.0;        // 滑动窗口均值
        qint64 peak    = 0;          // 窗口内最大
        qint64 minimum = 4095;       // 窗口内最小
        qint64 diff    = 0;          // 与上一次接受值的差（正=变亮/变暗取决于接线）
        double lux     = 0.0;        // 换算照度
        qint64 accepted = 0;         // 本通道累计接受数
        qint64 filtered = 0;         // 本通道累计过滤数
        bool valid     = false;      // 是否还从没接受过有效值
    };

    explicit MultiChannelProcessor(QObject *parent = nullptr);

    // deadzone : 死区阈值，差值 < deadzone 丢弃（默认 8）
    // window   : 滑动窗口点数（默认 64）
    // luxScale : value=4095 时对应的 lux（默认 10000）
    // quadratic: lux 换算曲线，true=平方(更贴近光敏电阻)，false=线性
    void configure(int deadzone = 8, int window = 64,
                   double luxScale = 10000.0, bool quadratic = true);

    // 判定是否接受（不改状态），供 UI/测试预判
    bool accepts(int ch, qint64 value) const;

    // 喂一个值；返回 true=接受并更新统计，false=被范围/死区过滤
    bool push(int ch, qint64 value);

    ChannelStats stats(int ch) const;
    qint64 totalAccepted() const { return m_totalAccepted; }
    qint64 totalFiltered() const { return m_totalFiltered; }

    void reset();

signals:
    void accepted(int ch, qint64 value);
    void filtered(int ch, qint64 value);

private:
    struct Channel {
        QVector<qint64> ring;        // 固定容量 window，环形
        int head   = 0;              // 下一个写入槽位
        int count  = 0;              // 有效点数
        qint64 sum = 0;              // 环内元素和
        qint64 last = 0;             // 上次接受值（算 diff 用）
        ChannelStats st;
    };

    Channel m_ch[kChannels];
    int     m_deadzone = 8;
    int     m_window   = 64;
    double  m_luxScale = 10000.0;
    bool    m_quadratic = true;
    qint64  m_totalAccepted = 0;
    qint64  m_totalFiltered = 0;

    double toLux(qint64 value) const;
};

#endif // MULTICHANNEL_H
