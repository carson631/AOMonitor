#include "udpreceiver.h"

#include <QUdpSocket>
#include <QHostAddress>
#include <QNetworkDatagram>
#include <QAbstractSocket>

UdpReceiver::UdpReceiver(QObject *parent)
    : QObject(parent), m_socket(new QUdpSocket(this))
{
    connect(m_socket, &QUdpSocket::readyRead, this, &UdpReceiver::onReadyRead);
}

UdpReceiver::~UdpReceiver()
{
    close();
}

quint16 UdpReceiver::bind(quint16 port, const QHostAddress &addr)
{
    close();
    if (!m_socket->bind(addr, port)) {
        emit badData(QStringLiteral("UDP 绑定失败：%1").arg(m_socket->errorString()));
        return 0;
    }
    m_buffer.clear();
    m_bound = true;
    return m_socket->localPort();
}

void UdpReceiver::close()
{
    if (m_socket->state() != QAbstractSocket::UnconnectedState) {
        m_socket->close();
        m_bound = false;
    }
    m_buffer.clear();
}

void UdpReceiver::onReadyRead()
{
    while (m_socket->hasPendingDatagrams()) {
        const QByteArray d = m_socket->receiveDatagram().data();
        feedText(d);
    }
}

void UdpReceiver::feedText(const QByteArray &text)
{
    if (text.isEmpty()) return;
    ++m_frames;
    m_buffer += text;

    // 逐分号切帧；末尾不成帧的部分留在 m_buffer 等下一包
    int start = 0;
    while (true) {
        const int semi = m_buffer.indexOf(';', start);
        if (semi < 0) break;

        const QByteArray field = m_buffer.mid(start, semi - start);
        start = semi + 1;

        if (field.isEmpty()) continue;

        // 期望 "AO,<ch>,<val>"，允许前后空白
        const QList<QByteArray> parts = field.split(',');
        bool ok = false;
        if (parts.size() == 3 && parts[0].trimmed() == "AO") {
            const int ch = parts[1].trimmed().toInt(&ok);
            if (ok && ch >= 0 && ch < 8) {
                const qint64 val = parts[2].trimmed().toLongLong(&ok);
                if (ok) {
                    emit channelData(ch, val);       // 范围校验交给 processor
                    ++m_fields;
                    continue;
                }
            }
        }
        ++m_bad;
        emit badData(QStringLiteral("坏 UDP 报文：%1")
                     .arg(QString::fromLatin1(field.constData(), field.size())));
    }

    if (start > 0)
        m_buffer.remove(0, start);
}
