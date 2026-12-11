#include "sequencechecker.h"

SequenceChecker::SequenceChecker(int window)
    : m_window(window > 0 ? window : 64)
{
    m_seen.fill(false, m_window);
    reset();
}

void SequenceChecker::reset()
{
    m_expected = 0;
    m_primed = false;
    m_seen.fill(false, m_window);
    m_lost = m_outOfOrder = m_duplicate = m_inOrder = m_jump = 0;
    for (int i = 0; i < 8; ++i) {
        m_lastAccepted[i] = 0;
        m_hasAccepted[i] = false;
    }
}

void SequenceChecker::slide()
{
    // 左端已标记就前移并清位，直到遇到第一个未标记的号（缺口）
    while (m_seen[0]) {
        m_seen.remove(0);
        m_seen.append(false);
        ++m_expected;
    }
}

SequenceChecker::Result SequenceChecker::push(quint64 seq)
{
    Result r;

    // 第一个样本只用来定基准：接收端往往比发送端起得晚，若硬从 0 起算，
    // 启动前发出的帧会全部被统计成"丢包"（实测一次 361 个假丢包）
    if (!m_primed) {
        m_primed = true;
        m_expected = seq;
        m_seen.fill(false);
        m_seen[0] = true;
        r.verdict = Verdict::InOrder;
        ++m_inOrder;
        slide();
        return r;
    }

    if (seq < m_expected) {
        // 已在窗口左端之前 → 迟到/重复
        r.verdict = Verdict::Duplicate;
        ++m_duplicate;
        return r;
    }

    const quint64 upper = m_expected + quint64(m_window);
    if (seq >= upper) {
        // 大跳：中间 (seq - upper) 个号视为丢失
        r.verdict = Verdict::Jump;
        r.lostAdded = qint64(seq - upper) + 1;   // upper 本身也未收到
        m_lost += r.lostAdded;
        ++m_jump;
        m_expected = seq;
        m_seen.fill(false);
        m_seen[0] = true;
        slide();
        return r;
    }

    // 窗口内
    const int idx = int(seq - m_expected);
    if (m_seen[idx]) {
        r.verdict = Verdict::Duplicate;
        ++m_duplicate;
        return r;
    }

    m_seen[idx] = true;
    if (seq == m_expected) {
        r.verdict = Verdict::InOrder;
        ++m_inOrder;
    } else {
        r.verdict = Verdict::OutOfOrder;
        ++m_outOfOrder;
    }
    slide();
    return r;
}

bool SequenceChecker::acceptLatest(int ch, quint64 seq)
{
    if (ch < 0 || ch >= 8) return false;
    if (m_hasAccepted[ch] && seq <= m_lastAccepted[ch])
        return false;                       // 旧序号不得覆盖新值
    m_lastAccepted[ch] = seq;
    m_hasAccepted[ch] = true;
    return true;
}
