#include "timealigner.h"

#include <iterator>   // std::prev

int TimeAligner::Snapshot::channels() const
{
    int n = 0;
    for (int i = 0; i < 8; ++i)
        if (valid[i]) ++n;
    return n;
}

TimeAligner::TimeAligner(int window)
    : m_window(window > 0 ? window : 64)
{}

void TimeAligner::reset()
{
    m_framesByTs.clear();
    m_framesTotal = 0;
    m_dropped = 0;
}

bool TimeAligner::push(quint64 ts, int ch, qint64 val)
{
    if (ch < 0 || ch >= 8)
        return false;

    Frame &f = m_framesByTs[ts];
    if (!f.valid[ch]) {
        f.valid[ch] = true;
        ++f.count;
    }
    f.value[ch] = val;

    // 窗口淘汰：只保留最近 m_window 帧
    while (m_framesByTs.size() > m_window) {
        m_framesByTs.remove(m_framesByTs.begin().key());
        ++m_dropped;
    }

    if (m_expected > 0 && f.count == m_expected) {
        ++m_framesTotal;
        return true;                          // 这一帧凑齐了
    }
    return false;
}

QVector<TimeAligner::Snapshot> TimeAligner::snapshots() const
{
    QVector<Snapshot> out;
    out.reserve(m_framesByTs.size());
    for (auto it = m_framesByTs.constBegin(); it != m_framesByTs.constEnd(); ++it) {
        Snapshot s;
        s.ts = it.key();
        const Frame &f = it.value();
        for (int c = 0; c < 8; ++c) {
            s.value[c] = f.value[c];
            s.valid[c] = f.valid[c];
        }
        out.append(s);
    }
    return out;
}

TimeAligner::Snapshot TimeAligner::latest() const
{
    Snapshot s;
    if (m_framesByTs.isEmpty())
        return s;
    auto it = std::prev(m_framesByTs.constEnd());
    s.ts = it.key();
    const Frame &f = it.value();
    for (int c = 0; c < 8; ++c) {
        s.value[c] = f.value[c];
        s.valid[c] = f.valid[c];
    }
    return s;
}
