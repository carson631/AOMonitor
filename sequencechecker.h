#ifndef SEQUENCECHECKER_H
#define SEQUENCECHECKER_H

#include <QVector>

// 滑动窗口序号校验器（纯逻辑，可单测）。
//
// 背景：UDP 不保证可靠、不保序。每报带全局 seq，接收端用一个窗口位图统计
// 丢包/乱序/重复，同时实现"最新值优先"——乱序到达时旧序号不得覆盖新值。
//
// 语义（实时数据不重传）：
//   - 不做请求重传，也不缓存等待缺失包。丢失就是丢了，只做计数告知上层。
//   - 窗口只用来判定序号状态；显示/加工走"最新 seq 优先"通道。
//
// 判定：
//   seq <  expected            → Duplicate（迟到/重复）
//   seq == expected            → InOrder（按序）
//   expected < seq < 上界       → OutOfOrder（乱序，窗口内）
//   seq >= expected + window   → Jump（大跳，中间计 lost，窗口前移）
class SequenceChecker
{
public:
    enum class Verdict {
        InOrder,      // 正好是期望序号
        OutOfOrder,   // 窗口内但比期望大
        Duplicate,    // 已收过（迟到/重复）
        Jump          // 超出窗口上界，中间号视为丢失
    };

    struct Result {
        Verdict verdict = Verdict::InOrder;
        qint64  lostAdded = 0;   // 本次判定新增的丢包计数
    };

    explicit SequenceChecker(int window = 64);

    // 喂一个序号，返回判定。内部推进窗口左端。
    Result push(quint64 seq);

    // 是否应把该 seq 的值作为"最新值"采纳（乱序保护：只接受更大的 seq）。
    // 与 push 分开，便于纯查询；内部记住每通道最后采纳的 seq。
    bool acceptLatest(int ch, quint64 seq);

    quint64 expected() const { return m_expected; }
    qint64 lost()       const { return m_lost; }
    qint64 outOfOrder() const { return m_outOfOrder; }
    qint64 duplicate()  const { return m_duplicate; }
    qint64 inOrder()    const { return m_inOrder; }
    qint64 jump()       const { return m_jump; }

    void reset();

private:
    void slide();                       // 左端连续已标记则前移

    int      m_window;
    quint64  m_expected = 0;            // 窗口左端（下一个按序期望号）
    // 首个样本到达前的序号未知：从它起算，否则"从 0 开始"会把启动前发送的帧全算成丢包
    bool     m_primed   = false;
    QVector<bool> m_seen;               // 窗口内已收位图
    qint64   m_lost = 0;
    qint64   m_outOfOrder = 0;
    qint64   m_duplicate = 0;
    qint64   m_inOrder = 0;
    qint64   m_jump = 0;
    quint64  m_lastAccepted[8] = {0};   // 各通道最后采纳的 seq
    bool     m_hasAccepted[8] = {false};
};

#endif // SEQUENCECHECKER_H
