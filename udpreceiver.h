#ifndef UDPRECEIVER_H
#define UDPRECEIVER_H

#include <QObject>
#include <QString>
#include <QHostAddress>

class QUdpSocket;

// UDP 多通道光敏接收器（纯网络层，解析完成即发信号，过滤交给 MultiChannelProcessor）。
//
// 报文格式：AO,<ch>,<val>;  例：AO,3,1820;AO,0,2048;
//   - ch    : 0~7
//   - val   : 0~4095
//   - 分号  : 帧结束符；一个数据报可含多个报文；跨数据报半包自动拼接
//   - 非法报文（头错/字段数错/非数字/通道越界）计入坏帧并丢弃，不影响后续
class UdpReceiver : public QObject
{
    Q_OBJECT

public:
    explicit UdpReceiver(QObject *parent = nullptr);
    ~UdpReceiver() override;

    // 绑定端口（0 = 随机端口）。返回实际端口，失败返回 0。
    quint16 bind(quint16 port, const QHostAddress &addr = QHostAddress::Any);
    void close();
    bool isBound() const { return m_bound; }

    // 供单测直接喂文本，绕过网络（同一套解析逻辑）
    void feedText(const QByteArray &text);

    qint64 framesReceived() const { return m_frames; }
    qint64 fieldsParsed()  const { return m_fields; }
    qint64 badFrames()     const { return m_bad; }

signals:
    void channelData(int ch, qint64 value);
    void badData(const QString &why);

private slots:
    void onReadyRead();

private:
    QUdpSocket *m_socket = nullptr;
    bool m_bound = false;            // 显式绑定标志（不用 socket state，Qt 上不可靠）
    QByteArray m_buffer;             // 跨数据报半包拼接
    qint64 m_frames = 0;
    qint64 m_fields = 0;
    qint64 m_bad    = 0;
};

#endif // UDPRECEIVER_H
