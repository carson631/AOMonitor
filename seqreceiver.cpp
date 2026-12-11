#include "seqreceiver.h"

#include <QUdpSocket>
#include <QNetworkDatagram>

SeqReceiver::SeqReceiver(QObject *parent)
    : QObject(parent), m_socket(new QUdpSocket(this))
{
    connect(m_socket, &QUdpSocket::readyRead, this, &SeqReceiver::onReadyRead);
}

SeqReceiver::~SeqReceiver()
{
    closePort();
}

uint SeqReceiver::bindPort(uint port, const QHostAddress &addr)
{
    closePort();
    if (!m_socket->bind(addr, static_cast<quint16>(port))) {
        emit badFrame(QStringLiteral("SEQ UDP 绑定失败：%1").arg(m_socket->errorString()));
        return 0;
    }
    m_buffer.clear();
    m_bound = true;
    return m_socket->localPort();
}

void SeqReceiver::closePort()
{
    m_socket->close();
    m_bound = false;
    m_buffer.clear();
}

void SeqReceiver::resetStats()
{
    m_frames = m_fields = m_bad = 0;
}

void SeqReceiver::onReadyRead()
{
    while (m_socket->hasPendingDatagrams()) {
        const QByteArray d = m_socket->receiveDatagram().data();
        feedBytes(d);
    }
}

// 定长帧切帧 + magic 重同步：
//   - 正常：缓冲头部就是 magic，凑够 23 字节解一帧
//   - 失步：头部不是 magic，逐字节丢弃直到找到 0xA5 0x5A 同步头
//   - CRC 失败：丢掉当前帧首字节再找下一个 magic（防止把真正的帧吞掉）
void SeqReceiver::feedBytes(const QByteArray &bytes)
{
    if (bytes.isEmpty()) return;
    ++m_frames;
    m_buffer += bytes;

    while (m_buffer.size() >= SeqProto::kFrameSize) {
        // 找 magic 同步头
        int magicAt = -1;
        for (int i = 0; i <= m_buffer.size() - SeqProto::kFrameSize; ++i) {
            if (quint8(m_buffer[i]) == SeqProto::kMagic0 &&
                quint8(m_buffer[i + 1]) == SeqProto::kMagic1) {
                magicAt = i;
                break;
            }
        }
        if (magicAt < 0) {
            // 没有完整帧长的 magic，保留最后 1 字节（可能是半个 magic）
            m_buffer.remove(0, m_buffer.size() - 1);
            ++m_bad;
            emit badFrame(QStringLiteral("失步：缓冲内无 magic"));
            return;
        }
        if (magicAt > 0) {
            m_buffer.remove(0, magicAt);           // 丢弃同步头之前的垃圾
            ++m_bad;
        }

        const QByteArray frame = m_buffer.left(SeqProto::kFrameSize);
        SeqPacket pkt;
        QString err;
        if (SeqProto::decode(frame, &pkt, &err)) {
            emit packetDecoded(pkt);
            ++m_fields;
            m_buffer.remove(0, SeqProto::kFrameSize);
        } else {
            ++m_bad;
            emit badFrame(QStringLiteral("坏 SEQ 帧：%1").arg(err));
            m_buffer.remove(0, 1);                 // 只丢首字节，继续找 magic
        }
    }
}
