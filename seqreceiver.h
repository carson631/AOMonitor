#ifndef SEQRECEIVER_H
#define SEQRECEIVER_H

#include <QObject>
#include <QByteArray>
#include <QHostAddress>

#include "seqproto.h"

class QUdpSocket;

// SEQ 二进制报文 UDP 接收器（在专用 RX 线程内工作）。
// 只做网络层：收包 → 按 23 字节定长帧切帧 + magic 重同步 → SeqProto::decode
// → 发 packetDecoded。序号校验/分流/加工交给管线的其他环节。
class SeqReceiver : public QObject
{
    Q_OBJECT

public:
    explicit SeqReceiver(QObject *parent = nullptr);
    ~SeqReceiver() override;

    // 在接收线程内调用（管线用 QMetaObject::invokeMethod 投递）
    Q_INVOKABLE uint bindPort(uint port, const QHostAddress &addr = QHostAddress::Any);
    Q_INVOKABLE void closePort();
    bool isBound() const { return m_bound; }

    // 供单测：绕过网络直接喂字节流
    void feedBytes(const QByteArray &bytes);

    qint64 framesReceived() const { return m_frames; }
    qint64 fieldsParsed()  const { return m_fields; }
    qint64 badFrames()     const { return m_bad; }
    void resetStats();

signals:
    void packetDecoded(const SeqPacket &pkt);
    void badFrame(const QString &why);

private slots:
    void onReadyRead();

private:
    QUdpSocket *m_socket = nullptr;
    bool m_bound = false;
    QByteArray m_buffer;
    qint64 m_frames = 0;
    qint64 m_fields = 0;
    qint64 m_bad = 0;
};

#endif // SEQRECEIVER_H
