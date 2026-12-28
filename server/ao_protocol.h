#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// ============================================================================
// AO-TCP 27 字节定长帧（几十台设备长连接接入）
//
//   0..1    magic  A5 5B
//   2..5    device_id  u32 LE      设备身份，收端按此分发到独立队列
//   6..13   seq        u64 LE      每设备独立序号（查丢包/乱序/重复）
//   14..21  ts         u64 LE      毫秒时标；为 0 时收端补打到达时标
//   22      ch         u8          设备内通道号（通常 0）
//   23..24  val        u16 LE      采集值 0..4095
//   25..26  crc16      u16 LE      覆盖 0..24，poly 0xA001 / init 0xFFFF
//
// 与 UDP 的 23 字节 SEQ 帧同 CRC 与字节序，只多了 device_id 字段。
// 定长 → 按长度切帧，不靠分隔符；magic 失步可逐字节重同步。
// ============================================================================
namespace aop {

constexpr std::size_t kFrameSize = 27;
constexpr std::uint8_t kMagic0 = 0xA5;
constexpr std::uint8_t kMagic1 = 0x5B;

struct Frame {
    std::uint32_t device_id = 0;
    std::uint64_t seq = 0;
    std::uint64_t ts = 0;
    std::uint8_t  ch = 0;
    std::uint16_t val = 0;
};

std::uint16_t crc16(const std::uint8_t *p, std::size_t n);
std::vector<std::uint8_t> encode(const Frame &f);
bool decode(const std::uint8_t *p, std::size_t n, Frame *out);

// 增量切帧器：每连接一个，绝不在 RX 线程分配大缓冲。
// feed() 把新字节追加进内部定长缓冲，按 magic 重同步，逐帧回调。
// 坏帧（CRC 错）只跳过起点 1 字节继续搜索，不丢弃后续好帧。
class Framer {
public:
    static constexpr std::size_t kCap = 64 * 1024;

    template <typename Fn>
    void feed(const std::uint8_t *data, std::size_t len, Fn &&onFrame,
              std::uint64_t *badFrames = nullptr) {
        for (std::size_t i = 0; i < len; ++i) {
            if (m_len == kCap) {
                // 缓冲满：保留最后一个字节（可能是 magic 起点），丢弃最老内容
                std::memmove(m_buf, m_buf + 1, kCap - 1);
                --m_len;
                if (badFrames) ++(*badFrames);
            }
            m_buf[m_len++] = data[i];

            // 只要缓冲里还有字节，就尝试从当前起点找 magic
            while (m_len > 0) {
                if (m_buf[0] != kMagic0) {
                    std::memmove(m_buf, m_buf + 1, m_len - 1);
                    --m_len;
                    continue;
                }
                if (m_len < 2) break;
                if (m_buf[1] != kMagic1) {
                    std::memmove(m_buf, m_buf + 1, m_len - 1);
                    --m_len;
                    continue;
                }
                if (m_len < kFrameSize) break;

                Frame f;
                if (decode(m_buf, kFrameSize, &f)) {
                    onFrame(f);
                    std::memmove(m_buf, m_buf + kFrameSize, m_len - kFrameSize);
                    m_len -= kFrameSize;
                } else {
                    if (badFrames) ++(*badFrames);
                    std::memmove(m_buf, m_buf + 1, m_len - 1);
                    --m_len;
                }
            }
        }
    }

    void reset() { m_len = 0; }
    std::size_t buffered() const { return m_len; }

private:
    std::uint8_t m_buf[kCap]{};
    std::size_t m_len = 0;
};

} // namespace aop
