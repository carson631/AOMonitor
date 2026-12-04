#ifndef MQTTCLIENT_H
#define MQTTCLIENT_H

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVector>

class QTcpSocket;

// ---------- 数据结构 ----------

// 遗嘱（Last Will & Testament）：CONNECT 时交给 broker 保管。
// 客户端"非正常死亡"（掉电/拔网线/崩溃，没发 DISCONNECT）时，
// broker 替它把这个消息发出去 —— 订阅方由此得知设备离线。
struct MqttWill
{
    QString    topic;
    QByteArray payload;
    quint8     qos    = 0;
    bool       retain = false;   // retain 的遗嘱：新订阅者一上线也能看到"设备是离线的"
};

struct MqttMessage
{
    QString    topic;
    QByteArray payload;
    quint8     qos    = 0;
    bool       retain = false;
};

// ---------- 报文编解码（纯函数，不碰网络，可独立单测） ----------
//
// 只实现本项目用得到的 MQTT 3.1.1 子集：
//   CONNECT / CONNACK / PUBLISH / PUBACK / SUBSCRIBE / SUBACK
//   PINGREQ / PINGRESP / DISCONNECT
// 不支持：用户名密码、QoS2（PUBREC/PUBREL/PUBCOMP）、通配符逻辑（那是 broker 的事）
namespace MqttCodec {

enum PacketType : quint8
{
    CONNACK    = 2,
    PUBLISH    = 3,
    PUBACK     = 4,
    SUBSCRIBE  = 8,
    SUBACK     = 9,
    PINGREQ    = 12,
    PINGRESP   = 13,
    DISCONNECT = 14
};

// CONNECT 报文：clientId + keepAlive + 遗嘱，cleanSession 固定 true
QByteArray encodeConnect(const QString &clientId, quint16 keepAliveSec,
                         const MqttWill &will, bool cleanSession = true);

// PUBLISH 报文：qos>0 时必须带 packetId；dup=1 表示这是重发帧
QByteArray encodePublish(const QString &topic, const QByteArray &payload,
                         quint8 qos, bool retain, quint16 packetId, bool dup = false);

QByteArray encodePuback(quint16 packetId);
QByteArray encodeSubscribe(quint16 packetId, const QString &topic, quint8 qos);
QByteArray encodePingreq();
QByteArray encodeDisconnect();

// 从缓冲区头部解析一个完整报文。
//   返回值 = 报文类型（PacketType），flags/body/consumed 填出
//   返回 0 = 数据不完整（半包，等下一批字节）
//   返回 -1 = 格式非法（剩余长度 >4 字节等）
int peekPacket(const QByteArray &buf, quint8 &flags, QByteArray &body, int &consumed);

bool parseConnack(const QByteArray &body, quint8 &returnCode);   // 0 = 连接接受
bool parsePublish(const QByteArray &body, quint8 flags,
                  QString &topic, QByteArray &payload, quint16 &packetId);
bool parsePuback(const QByteArray &body, quint16 &packetId);
bool parseSuback(const QByteArray &body, quint16 &packetId, quint8 &grantedQos);

} // namespace MqttCodec

// ---------- MQTT 客户端 ----------
//
// 职责边界（与 TcpClient 同一风格：只管连接与收发，不碰 Widget）：
//   - 离线缓存：未连接时 publish() 进队列（上限可调，满则丢最老并计数），
//     CONNACK 之后按序补发 —— "Broker 暂时不可达，数据一条不丢"
//   - QoS1 补发：发出后等 PUBACK，超时带 DUP=1 重发；断线重连后也先补发在途帧
//   - 遗嘱：CONNECT 里带上 MqttWill；killConnection() 模拟拔网线（不发 DISCONNECT）
//   - 心跳：keepAlive/2 周期发 PINGREQ，broker 不回 PINGRESP 就判死重连
class MqttClient : public QObject
{
    Q_OBJECT

public:
    explicit MqttClient(QObject *parent = nullptr);
    ~MqttClient() override;

    bool    isConnected() const { return m_sessionUp; }        // 收到 CONNACK(0) 才算
    bool    isAutoReconnect() const { return m_autoReconnect; }
    QString peer() const;                                      // "host:port"，未连接返回空串
    QString clientId() const { return m_clientId; }

    // 观测口（测试与状态栏用）：离线缓存水位 / 在途未确认 / 丢包与重发计数
    int offlineCount()  const { return m_offline.size(); }
    int inflightCount() const { return m_inflight.size(); }
    int droppedTotal()  const { return m_droppedTotal; }
    int retransTotal()  const { return m_retransTotal; }

    void setClientId(const QString &id);
    void setWill(const MqttWill &will);
    void setKeepAlive(quint16 seconds);
    void setOfflineLimit(int maxMessages);        // <=0 = 不限制
    void setResendIntervalMs(int ms);             // QoS1 重发判定阈值，测试时调小
    void setAutoReconnect(bool on);               // 默认开：异常断线后 3s 重试

public slots:
    void connectTo(const QString &host, quint16 port);
    void disconnectFromHost();                    // 优雅下线：发 DISCONNECT 再断（不触发遗嘱）
    void killConnection();                        // 非正常死亡：直接断 socket（broker 会发遗嘱）
    void publish(const QString &topic, const QByteArray &payload,
                 quint8 qos = 1, bool retain = false);
    void subscribe(const QString &topic, quint8 qos = 0);

signals:
    void connected(const QString &peer);          // CONNACK(0) 之后才发
    void disconnected();
    void messageReceived(const QString &topic, const QByteArray &payload);
    void published(const QString &topic);         // QoS1：收到 broker 的 PUBACK 才发
    void errorOccurred(const QString &message);

private slots:
    void onSocketConnected();
    void onSocketDisconnected();
    void onReadyRead();
    void onSocketError();
    void onResendTick();
    void onPingTick();

private:
    void sendFrame(const QByteArray &frame);
    void sendPublishNow(quint16 packetId, const MqttMessage &msg, bool dup);
    void flushOffline();                          // CONNACK 后补发离线队列（转 QoS1）
    void resendInflight();                        // 重连后补发在途帧（DUP=1）
    void teardownSocket();                        // 公共断开路径

    struct Inflight
    {
        MqttMessage  msg;
        QElapsedTimer since;                      // 上次发出的时刻（重发判时用）
    };

    QTcpSocket *m_socket      = nullptr;
    QByteArray  m_rx;                             // 半包缓冲：TCP 是字节流，一包可能分批到达
    QTimer     *m_resendTimer    = nullptr;       // 1s 一跳，扫描超时未确认的 QoS1
    QTimer     *m_pingTimer      = nullptr;
    QTimer     *m_reconnectTimer = nullptr;

    QString     m_host;
    quint16     m_port        = 1883;
    QString     m_clientId;
    MqttWill    m_will;
    quint16     m_keepAlive   = 60;               // 秒；0 = 不心跳
    quint16     m_packetId    = 0;                // QoS1 报文标识，循环 +1（跳过 0）
    bool        m_sessionUp   = false;            // CONNACK(0) 之后为 true
    bool        m_pingPending = false;            // 上一条 PINGREQ 还没等到 PINGRESP

    QHash<quint16, Inflight> m_inflight;          // packetId → 在途帧（等 PUBACK）
    QQueue<MqttMessage>      m_offline;           // 离线缓存（FIFO，CONNACK 后按序补发）
    int  m_offlineLimit  = 500;
    int  m_resendMs      = 5000;
    int  m_droppedTotal  = 0;                     // 缓存满被挤出的条数（正数=出队丢最老）
    int  m_retransTotal  = 0;                     // 重发总次数
    bool m_autoReconnect = true;
    bool m_wantConnected = false;                 // 用户意图：true 时断线自动重连
};

#endif // MQTTCLIENT_H
