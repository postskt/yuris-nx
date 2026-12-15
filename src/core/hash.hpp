// hash.hpp — MMH2 / CRC32 / Adler32
// 参考实现来源: YuRISTools/YuRISLib/CheckSum.cs:7-98（标准算法，无魔改）
#pragma once
#include <cstdint>
#include <cstddef>

namespace ynx {

// MurmurHash2 (x86 变体, m=0x5BD1E995, r=24), 默认 seed 0
inline uint32_t murmur2(const uint8_t* data, size_t len, uint32_t seed = 0) {
    const uint32_t m = 0x5BD1E995;
    const int r = 24;
    uint32_t h = seed ^ static_cast<uint32_t>(len);
    size_t i = 0;
    while (len >= 4) {
        uint32_t k = uint32_t(data[i]) | (uint32_t(data[i+1]) << 8) |
                     (uint32_t(data[i+2]) << 16) | (uint32_t(data[i+3]) << 24);
        k *= m; k ^= k >> r; k *= m;
        h *= m; h ^= k;
        i += 4; len -= 4;
    }
    if (len != 0) {
        if (len > 2) h ^= uint32_t(data[i + 2]) << 16;
        if (len > 1) h ^= uint32_t(data[i + 1]) << 8;
        h ^= data[i];
        h *= m;
    }
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return h;
}
inline uint32_t murmur2(const uint8_t* d, size_t n) { return murmur2(d, n, 0); }

inline uint32_t crc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t k = i;
            for (int j = 0; j < 8; ++j)
                k = (k & 1) ? (k >> 1) ^ 0xEDB88320u : (k >> 1);
            table[i] = k;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        crc = (crc >> 8) ^ table[(crc & 0xFF) ^ data[i]];
    return ~crc;
}

inline uint32_t adler32(const uint8_t* data, size_t len) {
    const uint32_t mod = 65521;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % mod;
        b = (b + a) % mod;
    }
    return (b << 16) | a;
}

} // namespace ynx
