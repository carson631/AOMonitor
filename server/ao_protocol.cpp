#include "ao_protocol.h"

#include <cstring>

namespace aop {

namespace {
template <typename T>
void putLE(std::uint8_t *p, T v) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
template <typename T>
T getLE(const std::uint8_t *p) {
    T v = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        v |= static_cast<T>(p[i]) << (8 * i);
    return v;
}
} // namespace

std::uint16_t crc16(const std::uint8_t *p, std::size_t n) {
    std::uint16_t crc = 0xFFFF;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc & 1) ? static_cast<std::uint16_t>((crc >> 1) ^ 0xA001)
                            : static_cast<std::uint16_t>(crc >> 1);
    }
    return crc;
}

std::vector<std::uint8_t> encode(const Frame &f) {
    std::vector<std::uint8_t> out(kFrameSize, 0);
    out[0] = kMagic0;
    out[1] = kMagic1;
    putLE<std::uint32_t>(out.data() + 2, f.device_id);
    putLE<std::uint64_t>(out.data() + 6, f.seq);
    putLE<std::uint64_t>(out.data() + 14, f.ts);
    out[22] = f.ch;
    putLE<std::uint16_t>(out.data() + 23, f.val);
    putLE<std::uint16_t>(out.data() + 25, crc16(out.data(), 25));
    return out;
}

bool decode(const std::uint8_t *p, std::size_t n, Frame *out) {
    if (n < kFrameSize || p[0] != kMagic0 || p[1] != kMagic1)
        return false;
    if (crc16(p, 25) != getLE<std::uint16_t>(p + 25))
        return false;
    if (!out) return true;
    out->device_id = getLE<std::uint32_t>(p + 2);
    out->seq       = getLE<std::uint64_t>(p + 6);
    out->ts        = getLE<std::uint64_t>(p + 14);
    out->ch        = p[22];
    out->val       = getLE<std::uint16_t>(p + 23);
    return true;
}

} // namespace aop
