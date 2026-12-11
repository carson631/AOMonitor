#include "multichannel.h"

#include <algorithm>
#include <cmath>

MultiChannelProcessor::MultiChannelProcessor(QObject *parent)
    : QObject(parent)
{
    reset();
}

void MultiChannelProcessor::configure(int deadzone, int window,
                                      double luxScale, bool quadratic)
{
    m_deadzone  = qMax(0, deadzone);
    m_luxScale  = luxScale > 0 ? luxScale : 10000.0;
    m_quadratic = quadratic;

    if (window != m_window && window > 0) {
        m_window = window;
        reset();                       // 窗口大小变了，旧数据没意义，整体清掉
    }
}

void MultiChannelProcessor::reset()
{
    for (int i = 0; i < kChannels; ++i) {
        m_ch[i].ring.clear();
        m_ch[i].ring.fill(0, m_window);
        m_ch[i].head = 0;
        m_ch[i].count = 0;
        m_ch[i].sum = 0;
        m_ch[i].last = 0;
        m_ch[i].st = ChannelStats{};
    }
    m_totalAccepted = 0;
    m_totalFiltered = 0;
}

double MultiChannelProcessor::toLux(qint64 value) const
{
    const double ratio = qBound(0.0, double(value) / 4095.0, 1.0);
    return m_luxScale * (m_quadratic ? ratio * ratio : ratio);
}

bool MultiChannelProcessor::accepts(int ch, qint64 value) const
{
    if (ch < 0 || ch >= kChannels) return false;
    if (value < 0 || value > 4095) return false;       // 范围校验

    const Channel &c = m_ch[ch];
    if (c.st.valid && std::abs(value - c.last) < m_deadzone)
        return false;                                  // 死区抖动
    return true;
}

bool MultiChannelProcessor::push(int ch, qint64 value)
{
    if (!accepts(ch, value)) {
        if (ch >= 0 && ch < kChannels) {
            ++m_ch[ch].st.filtered;
            ++m_totalFiltered;
            emit filtered(ch, value);
        }
        return false;
    }

    Channel &c = m_ch[ch];
    c.st.diff = c.st.valid ? (value - c.last) : 0;
    c.last = value;

    // 环形写入，增量维护 sum
    if (c.count < m_window) {
        c.ring[c.head] = value;
        ++c.count;
        c.sum += value;
    } else {
        c.sum -= c.ring[c.head];
        c.ring[c.head] = value;
        c.sum += value;
    }
    c.head = (c.head + 1) % m_window;

    // 统计：均值 O(1)，峰/谷在窗口上重扫
    c.st.current = value;
    c.st.mean = double(c.sum) / double(c.count);
    c.st.peak = *std::max_element(c.ring.constBegin(),
                                  c.ring.constBegin() + c.count);
    c.st.minimum = *std::min_element(c.ring.constBegin(),
                                     c.ring.constBegin() + c.count);
    c.st.lux = toLux(value);
    c.st.valid = true;
    ++c.st.accepted;
    ++m_totalAccepted;

    emit accepted(ch, value);
    return true;
}

MultiChannelProcessor::ChannelStats MultiChannelProcessor::stats(int ch) const
{
    if (ch < 0 || ch >= kChannels)
        return ChannelStats{};
    return m_ch[ch].st;
}
