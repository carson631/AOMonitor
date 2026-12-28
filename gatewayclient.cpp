#include "gatewayclient.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

GatewayClient::GatewayClient(QObject *parent)
    : QObject(parent), m_nam(new QNetworkAccessManager(this))
{
    m_statusTimer = new QTimer(this);
    m_statusTimer->setInterval(1000);
    connect(m_statusTimer, &QTimer::timeout, this, &GatewayClient::pollStatus);

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    m_reconnectTimer->setInterval(2000);
    connect(m_reconnectTimer, &QTimer::timeout, this, &GatewayClient::onReconnect);
}

GatewayClient::~GatewayClient() { stopSse(); }

void GatewayClient::connectTo(const QString &host, quint16 port)
{
    const QString h = host.trimmed().isEmpty() ? QStringLiteral("127.0.0.1") : host.trimmed();
    m_base = QStringLiteral("http://%1:%2").arg(h).arg(port);
    m_wantConnect = true;
    m_reconnectCount = 0;
    startSse();
}

void GatewayClient::disconnectFromHost()
{
    m_wantConnect = false;
    m_reconnectTimer->stop();
    m_statusTimer->stop();
    stopSse();
    emit disconnected();
}

void GatewayClient::startSse()
{
    stopSse();
    QNetworkRequest req(QUrl(m_base + QStringLiteral("/api/stream")));
    req.setRawHeader("Accept", "text/event-stream");
    req.setHeader(QNetworkRequest::KnownHeaders::ContentTypeHeader,
                  QStringLiteral("text/event-stream"));
    m_sse = m_nam->get(req);
    m_sse->setReadBufferSize(1024 * 1024);
    connect(m_sse, &QNetworkReply::readyRead, this, &GatewayClient::onSseReadyRead);
    connect(m_sse, &QNetworkReply::finished, this, &GatewayClient::onSseFinished);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    connect(m_sse, &QNetworkReply::errorOccurred, this, &GatewayClient::onSseError);
#else
    connect(m_sse, QOverload<QNetworkReply::NetworkError>::of(&QNetworkReply::error),
            this, &GatewayClient::onSseError);
#endif
    m_sseBuf.clear();
    m_statusTimer->start();
}

void GatewayClient::stopSse()
{
    if (!m_sse) return;
    QNetworkReply *r = m_sse;
    m_sse = nullptr;
    disconnect(r, nullptr, this, nullptr);
    r->abort();
    r->deleteLater();
    m_sseBuf.clear();
}

void GatewayClient::onSseReadyRead()
{
    if (!m_sse) return;
    m_sseBuf += m_sse->readAll();
    // SSE 事件以空行收尾；每收到一条 data: 就发一次 sample 信号
    for (;;) {
        const int nl = m_sseBuf.indexOf('\n');
        if (nl < 0) break;
        QByteArray line = m_sseBuf.left(nl);
        m_sseBuf.remove(0, nl + 1);
        if (!line.isEmpty() && line.back() == '\r') line.chop(1);
        if (line.isEmpty()) continue;
        if (!line.startsWith("data: ")) continue;
        const QJsonDocument doc = QJsonDocument::fromJson(line.mid(6));
        if (!doc.isObject()) continue;
        const QJsonObject o = doc.object();
        if (!o.contains(QStringLiteral("d")) || !o.contains(QStringLiteral("v")))
            continue;
        emit sample(o.value(QStringLiteral("d")).toInt(),
                    o.value(QStringLiteral("t")).toVariant().toLongLong(),
                    o.value(QStringLiteral("v")).toInt(),
                    o.value(QStringLiteral("a")).toInt() != 0);
    }
}

void GatewayClient::onSseError(int code)
{
    if (m_sse && code != QNetworkReply::OperationCanceledError)
        emit errorOccurred(m_sse->errorString());
}

void GatewayClient::onSseFinished()
{
    m_sse = nullptr;
    m_statusTimer->stop();
    emit disconnected();
    if (!m_wantConnect) return;
    ++m_reconnectCount;
    m_reconnectTimer->start();
}

void GatewayClient::onReconnect()
{
    if (m_wantConnect) startSse();
}

void GatewayClient::pollStatus()
{
    if (!m_sse || m_statusReply) return;
    QNetworkRequest req(QUrl(m_base + QStringLiteral("/api/status")));
    m_statusReply = m_nam->get(req);
    connect(m_statusReply, &QNetworkReply::finished,
            this, &GatewayClient::onStatusFinished);
}

void GatewayClient::onStatusFinished()
{
    QNetworkReply *r = m_statusReply;
    m_statusReply = nullptr;
    if (!r) return;
    if (r->error() == QNetworkReply::NoError) {
        const QJsonDocument doc = QJsonDocument::fromJson(r->readAll());
        if (doc.isObject()) emit statusUpdated(doc.object());
    }
    r->deleteLater();
}

void GatewayClient::fetchHistory(int deviceId, qint64 fromMs, qint64 toMs, int limit)
{
    if (m_base.isEmpty()) return;
    QString url = m_base + QStringLiteral("/api/history?device_id=%1&from=%2&to=%3&limit=%4")
        .arg(deviceId).arg(fromMs).arg(toMs).arg(limit);
    QNetworkReply *r = m_nam->get(QNetworkRequest(QUrl(url)));
    connect(r, &QNetworkReply::finished, this, [this, r, deviceId]() {
        if (r->error() == QNetworkReply::NoError) {
            const QJsonDocument doc = QJsonDocument::fromJson(r->readAll());
            if (doc.isObject()) {
                QVector<QPair<qint64, int>> rows;
                const QJsonArray arr = doc.object().value(QStringLiteral("rows")).toArray();
                for (const QJsonValue &v : arr) {
                    const QJsonObject o = v.toObject();
                    rows.append({ o.value(QStringLiteral("t")).toVariant().toLongLong(),
                                  o.value(QStringLiteral("v")).toInt() });
                }
                emit historyReady(deviceId, rows);
            }
        }
        r->deleteLater();
    });
}
