#include "seqproto.h"

namespace SeqProto {

quint16 crc16(const QByteArray &payload)
{
    quint16 crc = 0xFFFF;
    for (char ch : payload) {
        crc ^= static_cast<quint8>(ch);
        for (int i = 0; i < 8; ++i) {
            if (crc & 0x0001)
                crc = static_cast<quint16>((crc >> 1) ^ 0xA001);
            else
                crc = static_cast<quint16>(crc >> 1);
        }
    }
    return crc;
}

// 小端写入无符号整数
template <typename T>
static void putLE(char *dst, T v)
{
    for (int i = 0; i < int(sizeof(T)); ++i)
        dst[i] = char((v >> (8 * i)) & 0xFF);
}

template <typename T>
static T getLE(const char *src)
{
    T v = 0;
    for (int i = 0; i < int(sizeof(T)); ++i)
        v |= (T(quint8(src[i])) << (8 * i));
    return v;
}

QByteArray encode(const SeqPacket &pkt)
{
    QByteArray f(kFrameSize, '\0');
    char *p = f.data();
    p[0] = char(kMagic0);
    p[1] = char(kMagic1);
    putLE<quint64>(p + 2,  pkt.seq);
    putLE<quint64>(p + 10, pkt.ts);
    p[18] = char(pkt.ch & 0xFF);
    putLE<quint16>(p + 19, static_cast<quint16>(pkt.val));
    const quint16 crc = crc16(QByteArray::fromRawData(p, 21));
    putLE<quint16>(p + 21, crc);
    return f;
}

bool decode(const QByteArray &frame, SeqPacket *out, QString *err)
{
    auto fail = [err](const QString &msg) {
        if (err) *err = msg;
        return false;
    };

    if (frame.size() != kFrameSize)
        return fail(QStringLiteral("帧长错误(%1)").arg(frame.size()));

    const char *p = frame.constData();
    if (quint8(p[0]) != kMagic0 || quint8(p[1]) != kMagic1)
        return fail(QStringLiteral("magic 错误"));

    const quint16 gotCrc = getLE<quint16>(p + 21);
    if (crc16(QByteArray::fromRawData(p, 21)) != gotCrc)
        return fail(QStringLiteral("CRC 校验失败"));

    SeqPacket pkt;
    pkt.seq = getLE<quint64>(p + 2);
    pkt.ts  = getLE<quint64>(p + 10);
    pkt.ch  = quint8(p[18]);
    pkt.val = getLE<quint16>(p + 19);
    if (pkt.ch < 0 || pkt.ch > 7)
        return fail(QStringLiteral("ch 越界"));

    if (out) *out = pkt;
    return true;
}

} // namespace SeqProto
