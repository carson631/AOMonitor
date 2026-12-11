#include "udppipeline.h"

#include <QThreadPool>
#include <QRunnable>
#include <QMetaObject>
#include <QCoreApplication>

// ---------- 通道 worker：独占一个 SPSC，私有 processor，无共享状态 ----------
namespace {

class ChannelWorker : public QObject, public QRunnable
{
    Q_OBJECT
public:
    ChannelWorker(int ch,
                  SPSCQueue<UdpPipelineCell> *queue,
                  UdpPipeline *pipeline,
                  int deadzone, int window, double luxScale, bool quadratic)
        : QObject(nullptr)
        , m_ch(ch), m_queue(queue), m_pipeline(pipeline)
    {
        setAutoDelete(true);
        m_proc.configure(deadzone, window, luxScale, quadratic);
    }

    void stop() { m_stop.store(true); }

    void run() override
    {
        while (!m_stop.load()) {
            UdpPipelineCell cell;
            if (!m_queue->pop(cell)) {
                QThread::msleep(1);           // 空队列让出 CPU，不忙等
                continue;
            }
            // 私有 processor，只处理本通道，无数据竞争
            m_proc.push(m_ch, cell.val);
            const auto st = m_proc.stats(m_ch);

            UdpChannelResult r;
            r.ch   = m_ch;
            r.seq  = cell.seq;
            r.ts   = cell.ts;
            r.raw  = cell.val;
            r.stats = st;

            // 池线程 → 主线程（pipeline 所在线程）
            QMetaObject::invokeMethod(m_pipeline, "deliverResult",
                                      Qt::QueuedConnection,
                                      Q_ARG(UdpChannelResult, r));
        }
    }

private:
    int m_ch;
    SPSCQueue<UdpPipelineCell> *m_queue;
    UdpPipeline *m_pipeline;
    std::atomic<bool> m_stop{false};
    MultiChannelProcessor m_proc;
};

} // namespace

// ---------- UdpPipeline ----------

UdpPipeline::UdpPipeline(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<UdpChannelResult>("UdpChannelResult");
    m_aligner = new TimeAligner(64);
    m_rxThread = new QThread(this);
    m_rxThread->setObjectName(QStringLiteral("UDP-RX"));
    m_rx = new SeqReceiver(nullptr);          // 无父，moveToThread 后才能设线程亲和
    m_rx->moveToThread(m_rxThread);

    connect(m_rx, &SeqReceiver::packetDecoded,
            this, &UdpPipeline::onPacketDecoded, Qt::QueuedConnection);
    connect(m_rx, &SeqReceiver::badFrame,
            this, &UdpPipeline::onBadFrame, Qt::QueuedConnection);
    connect(m_rxThread, &QThread::finished, m_rx, &QObject::deleteLater);

    m_pool = new QThreadPool(this);
    m_pool->setMaxThreadCount(16);

    for (int ch = 0; ch < 8; ++ch)
        m_queues.append(new SPSCQueue<UdpPipelineCell>(512));
}

UdpPipeline::~UdpPipeline()
{
    stop();
    if (m_rxThread->isRunning()) {
        m_rxThread->quit();
        m_rxThread->wait(2000);
    }
    qDeleteAll(m_queues);
    m_queues.clear();
}

quint16 UdpPipeline::start(quint16 port, int deadzone, int window,
                           double luxScale, bool quadratic, int workerCount)
{
    if (m_running.load())
        return m_port.load();

    m_seq.reset();
    m_aligner->reset();
    m_rx->resetStats();
    m_processed.store(0);
    m_dropped.store(0);
    for (auto &q : m_queues) {
        // 清空残留：pop 到空
        UdpPipelineCell tmp;
        while (q->pop(tmp)) {}
    }

    if (!m_rxThread->isRunning())
        m_rxThread->start();

    // 在 RX 线程内绑定（阻塞等待返回实际端口）
    uint boundU = 0;
    QMetaObject::invokeMethod(m_rx, "bindPort", Qt::BlockingQueuedConnection,
                              Q_RETURN_ARG(uint, boundU),
                              Q_ARG(uint, static_cast<uint>(port)),
                              Q_ARG(QHostAddress, QHostAddress::Any));
    const quint16 bound = static_cast<quint16>(boundU);
    if (bound == 0) {
        emit pipelineError(QStringLiteral("UDP 端口 %1 绑定失败").arg(port));
        return 0;
    }

    // 起 worker（每通道一个，最多 workerCount）
    const int n = qBound(1, workerCount, 8);
    for (int ch = 0; ch < n; ++ch) {
        auto *w = new ChannelWorker(ch, m_queues[ch], this,
                                    deadzone, window, luxScale, quadratic);
        m_workerStop.append([w]() { w->stop(); });
        m_pool->start(w);
    }

    m_port.store(bound);
    m_running.store(true);
    emit started(bound);
    return bound;
}

void UdpPipeline::stop()
{
    if (!m_running.load())
        return;
    m_running.store(false);

    // 通知所有 worker 退出
    for (auto &fn : m_workerStop)
        fn();
    m_workerStop.clear();

    // RX 停止绑定
    QMetaObject::invokeMethod(m_rx, "closePort", Qt::BlockingQueuedConnection);

    emit stopped();
}

UdpPipeline::Status UdpPipeline::status() const
{
    Status s;
    s.running    = m_running.load();
    s.port       = m_port.load();
    s.frames     = m_rx ? m_rx->framesReceived() : 0;
    s.fields     = m_rx ? m_rx->fieldsParsed() : 0;
    s.bad        = m_rx ? m_rx->badFrames() : 0;
    s.lost       = m_seq.lost();
    s.outOfOrder = m_seq.outOfOrder();
    s.duplicate  = m_seq.duplicate();
    s.processed  = m_processed.load();
    s.dropped    = m_dropped.load();
    return s;
}

void UdpPipeline::onPacketDecoded(const SeqPacket &pkt)
{
    // RX 线程：序号校验 + 最新值优先 + 按通道分流
    m_seq.push(pkt.seq);
    if (!m_seq.acceptLatest(pkt.ch, pkt.seq))
        return;                                   // 乱序旧值，不覆盖

    UdpPipelineCell cell{pkt.seq, pkt.ts, pkt.val};
    if (!m_queues[pkt.ch]->push(cell))
        m_dropped.fetch_add(1);                   // SPSC 满：丢最新，不阻塞
}

void UdpPipeline::onBadFrame(const QString &why)
{
    emit pipelineError(why);                      // RX 线程 → 主线程（自动 Queued）
}

void UdpPipeline::deliverResult(const UdpChannelResult &r)
{
    // 主线程：时基对齐（按 ts 聚合）+ 转发给 UI
    m_aligner->push(r.ts, r.ch, r.raw);
    m_processed.fetch_add(1);
    emit channelResult(r);
}

#include "udppipeline.moc"
