// ypf.cpp — YPF 容器读取实现
#include "ypf.hpp"
#include <cstdio>
#include "../../third/miniz/miniz.h"

namespace ynx::ypf {

// 名称长度换位表（docs/ypf.md §5；yuri/yuri/fileformat/ypf.py:22-41）
static void apply_swaps(uint8_t* m, const int (*pairs)[2], size_t cnt) {
    for (size_t i = 0; i < cnt; ++i) std::swap(m[pairs[i][0]], m[pairs[i][1]]);
}

static const int kNlSwaps[][2] = {
    {6,53},{9,11},{12,16},{13,19},{21,27},{28,30},{32,35},{38,41},{44,47}
};
static const int kExtraV000[][2] = { {3,72},{17,25},{46,50} };
static const int kExtraV500[][2] = { {3,10},{17,24},{20,46} };

static std::vector<uint8_t> nlmap_table(NlMap which) {
    std::vector<uint8_t> m(256);
    for (size_t i = 0; i < 256; ++i) m[i] = uint8_t(i);   // 恒等初值（只做一次）
    apply_swaps(m.data(), which == NlMap::V000 ? kExtraV000 : kExtraV500, 3);
    apply_swaps(m.data(), kNlSwaps, 9);
    return m;
}

static uint32_t hash_of(HashAlgo a, const uint8_t* d, size_t n) {
    switch (a) {
        case HashAlgo::Adler32: return adler32(d, n);
        case HashAlgo::Crc32: return crc32(d, n);
        case HashAlgo::Mmh2: return murmur2(d, n, 0);
    }
    return 0;
}

Archive read_header(const Bytes& data, const Variant& v, uint64_t total_size) {
    Archive out;
    if (data.size() < 32) throw std::runtime_error("ypf: too small");
    if (std::memcmp(data.data(), "YPF\0", 4) != 0)
        throw std::runtime_error("ypf: bad magic");
    out.version = rd_u32(data.data() + 4);
    out.entry_count = rd_u32(data.data() + 8);
    out.header_size = rd_u32(data.data() + 12);
    for (int i = 16; i < 32; ++i)
        if (data[i] != 0) throw std::runtime_error("ypf: nonzero padding");

    const size_t table_len = v.header_size_includes_header
        ? (out.header_size >= 32 ? out.header_size - 32 : 0)
        : out.header_size;
    if (32 + table_len > data.size()) throw std::runtime_error("ypf: header_size beyond file");

    auto nlm = nlmap_table(v.nlmap);
    const uint8_t* p = data.data() + 32;
    const uint8_t* end = p + table_len;

    out.entries.reserve(out.entry_count);
    for (uint32_t i = 0; i < out.entry_count; ++i) {
        if (p + 5 > end) throw std::runtime_error("ypf: entry table overrun (name)");
        Entry e;
        e.data_hash = rd_u32(p);            // name_hash
        uint8_t enc_len = p[4];
        p += 5;
        uint8_t name_len = nlm[enc_len ^ 0xFF];
        if (name_len == 0 || p + name_len + 18 > end)
            throw std::runtime_error("ypf: entry table overrun (name bytes)");
        Bytes name_bytes(p, p + name_len);
        for (auto& b : name_bytes) b ^= v.name_xor;
        uint32_t nh = hash_of(v.name_hash, name_bytes.data(), name_bytes.size());
        if (nh != e.data_hash) {
            char hex[512] = {0};
            size_t hexn = name_bytes.size() < 128 ? name_bytes.size() : 128;
            for (size_t h = 0; h < hexn; ++h)
                std::snprintf(hex + h * 2, 3, "%02x", name_bytes[h]);
            throw std::runtime_error("ypf: name hash mismatch at entry " + std::to_string(i) +
                                     " expect=" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%08x", e.data_hash); return std::string(b); }()
                                     + " got=" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%08x", nh); return std::string(b); }()
                                     + " enc_len=" + std::to_string(enc_len) +
                                     " name=" + hex);
        }
        // CP932 单/双字节解码（文件名为引擎内部路径，直接按 CP932 逻辑转 UTF-8 存 string）
        // 这里保留原始字节再解码：Windows 无 iconv，手写 CP932→UTF-8 骨架代价高；
        // 解析器只用名字做查找/分发，此处按字节直存（Latin-1 安全），显示层另行转码。
        e.name.assign(reinterpret_cast<const char*>(name_bytes.data()), name_bytes.size());
        p += name_len;
        e.file_type = p[0];
        e.compression = p[1];
        e.size_uncompressed = rd_u32(p + 2);
        e.data_size = rd_u32(p + 6);
        if (v.offset_width == OffsetWidth::U64) {
            e.data_offset = rd_u64(p + 10);
            p += 18;
        } else {
            e.data_offset = rd_u32(p + 10);
            p += 14;
        }
        e.data_hash = rd_u32(p);            // data_hash
        p += 4;
        out.entries.push_back(std::move(e));
    }
    if (p != end) throw std::runtime_error("ypf: entry table not exactly consumed");
    // 条目数据区边界（按文件总长；数据哈希校验由 read() 负责）
    for (auto& e : out.entries) {
        if (total_size && e.data_offset + e.data_size > total_size)
            throw std::runtime_error("ypf: data offset beyond file: " + e.name);
    }
    return out;
}

Archive read(const Bytes& data, const Variant& v) {
    Archive out = read_header(data, v, data.size());
    // 数据哈希校验（全量；数据区读各自 offset）
    for (auto& e : out.entries) {
        uint32_t h = hash_of(v.data_hash, data.data() + e.data_offset, e.data_size);
        if (h != e.data_hash)
            throw std::runtime_error("ypf: data hash mismatch: " + e.name);
    }
    return out;
}

Bytes entry_stored(const Bytes& archive_data, const Entry& e) {
    if (e.data_offset + e.data_size > archive_data.size())
        throw std::runtime_error("ypf: entry data out of range");
    return Bytes(archive_data.begin() + e.data_offset,
                 archive_data.begin() + e.data_offset + e.data_size);
}

Bytes entry_plain_from(const Entry& e, Bytes stored) {
    if (e.compression == 0) {
        if (stored.size() != e.size_uncompressed)
            throw std::runtime_error("ypf: uncompressed size mismatch: " + e.name);
        return stored;
    }
    if (e.compression != 1)
        throw std::runtime_error("ypf: unknown compression " + std::to_string(e.compression));
    if (stored.empty() || stored[0] != 0x78)
        throw std::runtime_error("ypf: bad zlib header: " + e.name);
    Bytes out(e.size_uncompressed);
    mz_ulong out_len = e.size_uncompressed;
    mz_ulong in_len = stored.size();
    int rc = mz_uncompress(out.data(), &out_len, stored.data(), in_len);
    if (rc != MZ_OK || out_len != e.size_uncompressed)
        throw std::runtime_error("ypf: inflate failed: " + e.name);
    return out;
}

Bytes entry_plain(const Bytes& archive_data, const Entry& e) {
    return entry_plain_from(e, entry_stored(archive_data, e));
}

} // namespace ynx::ypf
