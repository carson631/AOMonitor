#ifndef TIMEALIGNER_H
#define TIMEALIGNER_H

#include <QMap>
#include <QVector>
#include <QtGlobal>

// 时基对齐窗口（纯逻辑，可单测）。
//
// 设计要点：电压/电流这类需要"同刻"配对的物理量，不能按到达顺序配对——
// UDP 乱序/抖动会让 A 通道先到、B 通道后到，按到达顺序配就错位了。
// 正确做法：以报文里的统一时标 ts 为键，把同一 ts 的多通道值聚成一帧快照；
// 窗口按 ts 排序输出，与网络到达顺序完全解耦。
//
// 通用化：不假设哪两路是电压电流，任意通道按同 ts 归组；调用方自行取
// ch[0]/ch[1] 算功率或做对比。
class TimeAligner
{
public:
    struct Snapshot {
        quint64 ts = 0;
        // 8 通道值 + 有效位
        qint64  value[8] = {0};
        bool    valid[8] = {false};
        int     channels() const;          // 本快照有效通道数
    };

    explicit TimeAligner(int window = 64);

    // 喂一个 (ts, ch, val)。返回该 ts 的快照是否已凑齐 expectedChannels 个通道。
    bool push(quint64 ts, int ch, qint64 val);

    // 配置期望通道数（凑齐判定用，0 = 不判定）
    void setExpectedChannels(int n) { m_expected = n; }

    // 按 ts 升序返回窗口内快照（最新 N 帧）
    QVector<Snapshot> snapshots() const;

    // 最近一帧快照（ts 最大的），无数据返回 valid()==false 的快照
    Snapshot latest() const;

    int  frames()   const { return m_framesTotal; }
    int  dropped()  const { return m_dropped; }
    void reset();

private:
    struct Frame { qint64 value[8] = {0}; bool valid[8] = {false}; int count = 0; };

    QMap<quint64, Frame> m_framesByTs;      // ts → 该时刻各通道值，按 ts 有序
    int     m_window;
    int     m_expected = 0;
    int     m_framesTotal = 0;
    int     m_dropped = 0;
};

#endif // TIMEALIGNER_H
