#ifndef GATEWAYCLIENT_H
#define GATEWAYCLIENT_H

#include <QObject>
#include <QJsonObject>
#include <QVector>
#include <QPair>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

// ============================================================================
// TCP 采集网关客户端（对接 Linux 侧 ao-gateway 的 REST + SSE）
//
//   GET /api/stream  → SSE 实时帧（长连接，增量按行解析，不走轮询）
//   GET /api/status  → 1s 一次状态缓存（纯原子读，不查库）
//   GET /api/history → 按时间区间补历史（按天分库 + (device_id,ts) 索引）
//
// QNetworkAccessManager 本身异步非阻塞，直接在主线程跑；SSE 收到即 push 进
// SeriesBuffer，不碰 QtCharts，绘图仍由 30Hz 定时器统一驱动。
// ============================================================================
class GatewayClient : public QObject
{
    Q_OBJECT

public:
    explicit GatewayClient(QObject *parent = nullptr);
    ~GatewayClient() override;

    void connectTo(const QString &host, quint16 port);
    void disconnectFromHost();
    bool isConnected() const { return m_sse != nullptr; }
    QString baseUrl() const { return m_base; }
    void fetchHistory(int deviceId, qint64 fromMs, qint64 toMs, int limit);

signals:
    void connected(const QString &baseUrl);
    void disconnected();
    void sample(int deviceId, qint64 ts, int val, bool alert);
    void statusUpdated(const QJsonObject &obj);
    void historyReady(int deviceId, const QVector<QPair<qint64, int>> &rows);
    void errorOccurred(const QString &message);

private slots:
    void onSseReadyRead();
    void onSseFinished();
    void onSseError(int code);
    void pollStatus();
    void onStatusFinished();
    void onReconnect();

private:
    void startSse();
    void stopSse();

    QNetworkAccessManager *m_nam = nullptr;
    QNetworkReply *m_sse = nullptr;
    QNetworkReply *m_statusReply = nullptr;
    QTimer *m_statusTimer = nullptr;
    QTimer *m_reconnectTimer = nullptr;
    QString m_base;
    bool m_wantConnect = false;
    QByteArray m_sseBuf;
    int m_reconnectCount = 0;
};

#endif // GATEWAYCLIENT_H
