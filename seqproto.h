#ifndef SEQPROTO_H
#define SEQPROTO_H

#include <QByteArray>
#include <QString>
#include <QtGlobal>

// SEQ 二进制协议（AOMonitor ↔ AOSimulator 共用契约）
//
//   固定长度帧，共 23 字节，小端序：
//
//   off  size  field   说明
//    0     2   magic   0xA5 0x5A —— 帧同步头，失步后靠它重新对齐
//    2     8   seq     uint64 全局序号，单调增。一拍 N 通道占 seqBase..+N-1
//   10     8   ts      uint64 统一时标（毫秒）。同一拍所有通道共享一个 ts
//   18     1   ch      通道 ID 0~7
//   19     2   val     uint16 采样值（0~4095，12 位 ADC）
//   21     2   crc     uint16 CRC16-IBM(0xA001)，覆盖前 21 字节
//
// 设计取舍：二进制而非文本——贴近嵌入式真实链路（UART/UDP 常用定长/魔数帧），
// 固定长度便于失步重同步；magic + CRC 补足可靠性，序号补足丢包乱序可见性。
struct SeqPacket {
    quint64 seq = 0;
    quint64 ts  = 0;
    int     ch  = -1;
    qint64  val = 0;
};

namespace SeqProto {

static constexpr int kFrameSize = 23;
static constexpr quint8 kMagic0 = 0xA5;
static constexpr quint8 kMagic1 = 0x5A;

// CRC16-IBM（初值 0xFFFF，多项式 0xA001，低位在前）
quint16 crc16(const QByteArray &payload);

// 编码一帧（23 字节，含 magic 与 CRC）
QByteArray encode(const SeqPacket &pkt);

// 解码一帧（必须恰好 kFrameSize 字节）。校验 magic/CRC/ch 范围。
// 成功返回 true 并填 out；失败填 err（可空）。
bool decode(const QByteArray &frame, SeqPacket *out, QString *err = nullptr);

} // namespace SeqProto

#endif // SEQPROTO_H
