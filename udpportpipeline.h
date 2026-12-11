#ifndef UDPPORTPIPELINE_H
#define UDPPORTPIPELINE_H

#include <QObject>
#include <QThread>
#include <QVector>
#include <atomic>
#include <functional>

#include "seqproto.h"
#include "seqreceiver.h"
#include "sequencechecker.h"
#include "spscqueue.h"
#include "multichannel.h"

class QThreadPool;

// SPSC 队列元素：某个端口的一帧有效报文（序号/时标/原始值）
struct UdpPortCell {
    quint64 seq = 0;
    quint64 ts  = 0;
    qint64  val = 0;
};

// worker 加工结果（worker 线程 → 主线程）
struct UdpPortResult {
    int     index = 0;      // 端口槽位 0..N-1（曲线/缓冲下标）
    quint16 port  = 0;      // 实际 UDP 端口号（9001..），界面/入库用这个
    quint64 seq   = 0;
    quint64 ts    = 0;
    qint64  raw   = 0;
    MultiChannelProcessor::ChannelStats stats;
};
Q_DECLARE_METATYPE(UdpPortResult)

// ============================================================================
// UDP 多端口并发采集管线（每端口 1 个通道）
//
// 与 UdpPipeline（单端口 8 通道）的区别只有"分流键"：
//   UdpPipeline     一个 socket，按报文里的 ch 分流到 8 条队列
//   UdpPortPipeline N 个 socket，端口本身就是通道身份（报文 ch 恒 0），
//                   每端口一条队列，序号校验也各自一份
//
//   RX 线程（单，1 个线程跑 N 个 socket）：
//       N 个 SeqReceiver：各自独立 bind、独立切帧缓冲（一个端口的坏包不会污染
//       另一个端口的字节流）→ SequenceChecker（每端口独立序号流）→ push 该端口 SPSC
//   处理线程池（N worker，每端口一个长驻 worker）：
//       pop SPSC → 私有 MultiChannelProcessor（死区/均值/峰谷/lux）→ 回主线程
//   主线程：入环形缓冲 + 入库攒批 + 曲线（X 轴直接用报文 ts，多端口共享同一时基）
//
// 为什么不需要 TimeAligner：每个端口只有一路数据，不存在"同刻配对"的需求；
// 各端口 ts 来自同一时钟，画图时按 ts 相对窗口左端换算即可并排对齐。
// ============================================================================
class UdpPortPipeline : public QObject
{
    Q_OBJECT

public:
    static constexpr int kMaxPorts = 16;   // 单次最多同时采的端口数（默认 10：9001-9010）

    explicit UdpPortPipeline(QObject *parent = nullptr);
    ~UdpPortPipeline() override;

    // 启动：从 basePort 起连续 portCount 个端口各绑一个 socket 并起对应 worker。
    // 返回实际成功绑定的端口数（0=全部失败）。失败端口会通过 pipelineError 报出。
    int start(quint16 basePort, int portCount, int deadzone, int window,
              double luxScale, bool quadratic);

    void stop();
    bool isRunning() const { return m_running.load(); }

    struct Status {
        bool    running = false;
        quint16 basePort = 0;
        int     portCount = 0;    // 要求的端口数
        int     portsBound = 0;   // 实际绑定成功的端口数
        qint64  frames = 0;       // 收到的数据报总数（所有端口）
        qint64  fields = 0;       // 解出的 SEQ 帧总数
        qint64  bad = 0;          // CRC/格式/失步坏帧
        qint64  lost = 0;         // 序号判定的丢包（各端口累加）
        qint64  outOfOrder = 0;   // 乱序
        qint64  duplicate = 0;    // 重复/迟到
        qint64  processed = 0;    // worker 加工数
        qint64  dropped = 0;      // SPSC 满导致丢弃
    };
    Status status() const;

    QVector<quint16> boundPorts() const { return m_boundPorts; }

signals:
    void portResult(const UdpPortResult &r);      // → 主线程：某端口加工完成
    void pipelineError(const QString &why);
    void started(quint16 basePort, int portsBound);
    void stopped();

public slots:
    // worker 跨线程投递入口（主线程执行）
    void deliverResult(const UdpPortResult &r);

private:
    // 仅在 RX 线程内调用（由 SeqReceiver 的 packetDecoded 直连触发）
    void onPortFrame(int index, const SeqPacket &pkt);

    QThread     *m_rxThread = nullptr;
    QVector<SeqReceiver *> m_rx;                        // N 个接收器，全部在 RX 线程
    SequenceChecker m_seq[kMaxPorts];                   // 每端口独立序号流
    qint64          m_seqLost[kMaxPorts] = {0};         // 上次上报的累计值（算增量用）
    qint64          m_seqOoo[kMaxPorts]  = {0};
    qint64          m_seqDup[kMaxPorts]  = {0};
    QVector<SPSCQueue<UdpPortCell> *> m_queues;         // kMaxPorts 条，管线持有
    QThreadPool *m_pool = nullptr;
    QVector<std::function<void()>> m_workerStop;

    QVector<quint16> m_boundPorts;                      // 绑定成功的端口号（槽位同序）
    QVector<int>     m_boundIndex;                       // 对应的槽位下标

    std::atomic<bool>   m_running{false};
    std::atomic<quint16> m_basePort{0};
    std::atomic<int>    m_portCount{0};
    std::atomic<int>    m_portsBound{0};
    std::atomic<qint64> m_lost{0};
    std::atomic<qint64> m_ooo{0};
    std::atomic<qint64> m_dup{0};
    std::atomic<qint64> m_processed{0};
    std::atomic<qint64> m_dropped{0};
};

#endif // UDPPORTPIPELINE_H
