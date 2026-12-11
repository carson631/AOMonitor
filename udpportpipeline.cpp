#include "udpportpipeline.h"

#include <QThreadPool>
#include <QRunnable>
#include <QMetaObject>
#include <QHostAddress>

// ---------- 端口 worker：独占一条 SPSC，私有 processor，无共享状态 ----------
namespace {

class PortWorker : public QRunnable
{
public:
    PortWorker(int index, quint16 port,
               SPSCQueue<UdpPortCell> *queue,
               UdpPortPipeline *pipeline,
               int deadzone, int window, double luxScale, bool quadratic)
        : m_index(index), m_port(port), m_queue(queue), m_pipeline(pipeline)
    {
        setAutoDelete(true);
        m_proc.configure(deadzone, window, luxScale, quadratic);
    }

    void stop() { m_stop.store(true); }

    void run() override
    {
        while (!m_stop.load()) {
            UdpPortCell cell;
            if (!m_queue->pop(cell)) {
                QThread::msleep(1);           // 空队列让出 CPU，不忙挣
                continue;
            }
            // 每端口一个私有 processor：只处理本端口，无数据竞争
            m_proc.push(0, cell.val);
            const auto st = m_proc.stats(0);

            UdpPortResult r;
            r.index = m_index;
            r.port  = m_port;
            r.seq   = cell.seq;
            r.ts    = cell.ts;
            r.raw   = cell.val;
            r.stats = st;

            // 池线程 → 主线程（pipeline 所在线程）
            QMetaObject::invokeMethod(m_pipeline, "deliverResult",
                                      Qt::QueuedConnection,
                                      Q_ARG(UdpPortResult, r));
        }
    }

private:
    int     m_index;
    quint16 m_port;
    SPSCQueue<UdpPortCell> *m_queue;
    UdpPortPipeline *m_pipeline;
    std::atomic<bool> m_stop{false};
    MultiChannelProcessor m_proc;
};

} // namespace

// ---------- UdpPortPipeline ----------

UdpPortPipeline::UdpPortPipeline(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<UdpPortResult>("UdpPortResult");

    m_rxThread = new QThread(this);
    m_rxThread->setObjectName(QStringLiteral("UDP-PORT-RX"));

    m_pool = new QThreadPool(this);
    m_pool->setMaxThreadCount(kMaxPorts);

    for (int i = 0; i < kMaxPorts; ++i)
        m_queues.append(new SPSCQueue<UdpPortCell>(512));
}

UdpPortPipeline::~UdpPortPipeline()
{
    stop();
    if (m_rxThread->isRunning()) {
        m_rxThread->quit();
        m_rxThread->wait(2000);
    }
    qDeleteAll(m_queues);
    m_queues.clear();
}

int UdpPortPipeline::start(quint16 basePort, int portCount, int deadzone, int window,
                          double luxScale, bool quadratic)
{
    if (m_running.load())
        return m_portsBound.load();

    const int n = qBound(1, portCount, kMaxPorts);

    // 复位校验器与统计（此时还没有 socket 在工作，无并发访问）
    for (int i = 0; i < kMaxPorts; ++i) {
        m_seq[i].reset();
        m_seqLost[i] = m_seqOoo[i] = m_seqDup[i] = 0;
    }
    m_lost.store(0);
    m_ooo.store(0);
    m_dup.store(0);
    m_processed.store(0);
    m_dropped.store(0);
    m_boundPorts.clear();
    m_boundIndex.clear();

    // 接收器按需创建：每个端口一个，各自一份切帧缓冲，互不污染
    while (m_rx.size() < n) {
        const int idx = m_rx.size();
        auto *rx = new SeqReceiver(nullptr);           // 无父，moveToThread 后才能设线程亲和
        rx->moveToThread(m_rxThread);
        // 上下文对象用 rx 自己：发送方与上下文同线程 → 直连，序号校验/push 都在 RX 线程执行
        connect(rx, &SeqReceiver::packetDecoded, rx, [this, idx](const SeqPacket &pkt) {
            onPortFrame(idx, pkt);
        });
        connect(rx, &SeqReceiver::badFrame, this, &UdpPortPipeline::pipelineError,
                Qt::QueuedConnection);
        // 接收器没有父对象（moveToThread 要求），线程退出时由它自己在所属线程里析构
        connect(m_rxThread, &QThread::finished, rx, &QObject::deleteLater);
        m_rx.append(rx);
    }

    if (!m_rxThread->isRunning())
        m_rxThread->start();

    // 在 RX 线程内逐个绑定（阻塞等待，拿到实际端口）
    QStringList failed;
    for (int i = 0; i < n; ++i) {
        const quint16 want = quint16(basePort + quint32(i));
        uint boundU = 0;
        QMetaObject::invokeMethod(m_rx[i], "bindPort", Qt::BlockingQueuedConnection,
                                  Q_RETURN_ARG(uint, boundU),
                                  Q_ARG(uint, static_cast<uint>(want)),
                                  Q_ARG(QHostAddress, QHostAddress::Any));
        if (boundU == 0) {
            failed << QString::number(want);
            continue;
        }
        // 清空残留
        UdpPortCell tmp;
        while (m_queues[i]->pop(tmp)) {}
        m_boundPorts.append(static_cast<quint16>(boundU));
        m_boundIndex.append(i);
    }

    if (m_boundPorts.isEmpty()) {
        emit pipelineError(QStringLiteral("UDP 多端口绑定全部失败（%1~%2）")
                               .arg(basePort).arg(quint32(basePort) + quint32(n) - 1u));
        return 0;
    }
    if (!failed.isEmpty()) {
        // 部分端口被占用不算致命：其余端口照常采集，但要让用户看见
        emit pipelineError(QStringLiteral("端口 %1 绑定失败（可能被占用），其余端口继续采集")
                               .arg(failed.join(QLatin1Char(','))));
    }

    for (int k = 0; k < m_boundIndex.size(); ++k) {
        const int i = m_boundIndex[k];
        auto *w = new PortWorker(i, m_boundPorts[k], m_queues[i], this,
                                 deadzone, window, luxScale, quadratic);
        m_workerStop.append([w]() { w->stop(); });
        m_pool->start(w);
    }

    m_basePort.store(basePort);
    m_portCount.store(n);
    m_portsBound.store(m_boundPorts.size());
    m_running.store(true);
    emit started(basePort, m_boundPorts.size());
    return m_boundPorts.size();
}

void UdpPortPipeline::stop()
{
    if (!m_running.load())
        return;
    m_running.store(false);

    // 通知所有 worker 退出
    for (auto &fn : m_workerStop)
        fn();
    m_workerStop.clear();

    // RX 线程内逐个解绑
    for (int i = 0; i < m_rx.size(); ++i)
        QMetaObject::invokeMethod(m_rx[i], "closePort", Qt::BlockingQueuedConnection);

    emit stopped();
}

UdpPortPipeline::Status UdpPortPipeline::status() const
{
    Status s;
    s.running    = m_running.load();
    s.basePort   = m_basePort.load();
    s.portCount  = m_portCount.load();
    s.portsBound = m_portsBound.load();
    for (SeqReceiver *rx : m_rx) {
        if (!rx) continue;
        s.frames += rx->framesReceived();
        s.fields += rx->fieldsParsed();
        s.bad    += rx->badFrames();
    }
    s.lost       = m_lost.load();
    s.outOfOrder = m_ooo.load();
    s.duplicate  = m_dup.load();
    s.processed  = m_processed.load();
    s.dropped    = m_dropped.load();
    return s;
}

// 以下函数全部在 RX 线程执行（SeqReceiver 直连），生产者侧只有一个线程
void UdpPortPipeline::onPortFrame(int index, const SeqPacket &pkt)
{
    if (index < 0 || index >= kMaxPorts || index >= m_queues.size())
        return;

    // 每端口独立序号流：多端口模式下发送端也是每端口各自从 0 开始
    const auto verdict = m_seq[index].push(pkt.seq);
    Q_UNUSED(verdict);
    // 序号增量同步到原子计数（主线程读 status() 用）
    if (m_seq[index].lost() != m_seqLost[index]) {
        m_lost.fetch_add(m_seq[index].lost() - m_seqLost[index]);
        m_seqLost[index] = m_seq[index].lost();
    }
    if (m_seq[index].outOfOrder() != m_seqOoo[index]) {
        m_ooo.fetch_add(m_seq[index].outOfOrder() - m_seqOoo[index]);
        m_seqOoo[index] = m_seq[index].outOfOrder();
    }
    if (m_seq[index].duplicate() != m_seqDup[index]) {
        m_dup.fetch_add(m_seq[index].duplicate() - m_seqDup[index]);
        m_seqDup[index] = m_seq[index].duplicate();
    }

    if (!m_seq[index].acceptLatest(0, pkt.seq))
        return;                                   // 乱序旧值，不覆盖

    const UdpPortCell cell{pkt.seq, pkt.ts, pkt.val};
    if (!m_queues[index]->push(cell))
        m_dropped.fetch_add(1);                   // SPSC 满：丢最新，不阻塞
}

void UdpPortPipeline::deliverResult(const UdpPortResult &r)
{
    // 主线程：计数 + 转发给 UI（多端口每路独立，不需要按 ts 聚合）
    m_processed.fetch_add(1);
    emit portResult(r);
}
