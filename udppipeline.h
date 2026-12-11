#ifndef UDPPIPELINE_H
#define UDPPIPELINE_H

#include <QObject>
#include <QThread>
#include <QVector>
#include <atomic>
#include <memory>
#include <functional>

#include "seqproto.h"
#include "seqreceiver.h"
#include "sequencechecker.h"
#include "spscqueue.h"
#include "timealigner.h"
#include "multichannel.h"

class QThreadPool;

// SPSC 队列元素：一帧有效报文（序号/时标/原始值）
struct UdpPipelineCell {
    quint64 seq = 0;
    quint64 ts  = 0;
    qint64  val = 0;
};

// worker 加工结果（worker 线程 → 主线程）
struct UdpChannelResult {
    int     ch = 0;
    quint64 seq = 0;
    quint64 ts  = 0;
    qint64  raw = 0;
    MultiChannelProcessor::ChannelStats stats;
};
Q_DECLARE_METATYPE(UdpChannelResult)

// UDP 多通道并发采集管线（设计图的实现主体）。
//
//   RX 线程（单）：SeqReceiver 收包 → CRC 校验 → SequenceChecker 序号校验
//                  → 按 ch 分流 push 到该通道 SPSC 环形缓冲
//   处理线程池（N worker，每通道一个长驻 worker）：
//                  pop SPSC → 私有 MultiChannelProcessor 加工（死区/均值/峰谷/lux）
//                  → deliverResult(...) 回主线程
//   主线程：TimeAligner 按 ts 聚合快照 → 曲线 X 轴用 ts → 表格/入库
//
// 线程边界：SeqReceiver 与 SPSC Producer 在 RX 线程；worker 在线程池线程；
// TimeAligner 与 UI 在主线程。跨线程投递全部 QueuedConnection。
class UdpPipeline : public QObject
{
    Q_OBJECT

public:
    explicit UdpPipeline(QObject *parent = nullptr);
    ~UdpPipeline() override;

    // 启动：绑定端口 + 起 N 个 worker。返回实际端口，0=失败。
    quint16 start(quint16 port, int deadzone, int window,
                  double luxScale, bool quadratic, int workerCount = 8);
    void stop();
    bool isRunning() const { return m_running.load(); }

    struct Status {
        bool    running = false;
        quint16 port = 0;
        qint64  frames = 0;       // UDP 数据报数
        qint64  fields = 0;       // 解析出的 SEQ 字段数
        qint64  bad = 0;          // CRC/格式坏帧
        qint64  lost = 0;         // 序号判定的丢包
        qint64  outOfOrder = 0;   // 乱序
        qint64  duplicate = 0;    // 重复/迟到
        qint64  processed = 0;    // worker 加工数
        qint64  dropped = 0;      // SPSC 满导致丢弃
    };
    Status status() const;

    TimeAligner *aligner() const { return m_aligner; }

signals:
    // → 主线程：一个通道加工完成
    void channelResult(const UdpChannelResult &r);
    // → 主线程：坏帧/异常日志
    void pipelineError(const QString &why);
    void started(quint16 port);
    void stopped();

public slots:
    // worker 跨线程投递入口（主线程执行）
    void deliverResult(const UdpChannelResult &r);

private slots:
    // RX 线程：收到一帧 SEQ / 坏帧
    void onPacketDecoded(const SeqPacket &pkt);
    void onBadFrame(const QString &why);

private:
    QThread      *m_rxThread = nullptr;
    SeqReceiver  *m_rx = nullptr;
    SequenceChecker m_seq;                              // 仅 RX 线程使用
    QVector<SPSCQueue<UdpPipelineCell> *> m_queues;     // 8 个队列，管线持有并 delete
    QThreadPool  *m_pool = nullptr;
    QVector<std::function<void()>> m_workerStop;        // 每 worker 的停止闭包

    TimeAligner  *m_aligner = nullptr;

    std::atomic<bool> m_running{false};
    std::atomic<quint16> m_port{0};
    std::atomic<qint64> m_processed{0};
    std::atomic<qint64> m_dropped{0};
};

#endif // UDPPIPELINE_H
