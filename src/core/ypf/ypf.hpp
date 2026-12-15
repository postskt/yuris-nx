// ypf.hpp — YPF 容器读取（变体参数化）
// 规格: docs/ypf.md（冻结于 docs/frozen-spec.md §1）
// 变体来源: yuri/yuri/fileformat/ypf.py:39-91 的 ver_consts 规则；
// v494 路径已实测（docs/ypf.md【已实测 2026-11-17】注），其余变体为接口预留。
#pragma once
#include "../util.hpp"
#include "../hash.hpp"

namespace ynx::ypf {

enum class OffsetWidth { U32, U64 };
enum class NlMap { V000, V500 };
enum class HashAlgo { Adler32, Crc32, Mmh2 };

struct Variant {
    OffsetWidth offset_width = OffsetWidth::U32;
    NlMap nlmap = NlMap::V000;
    uint8_t name_xor = 0xFF;                       // dec = enc ^ name_xor（ypf.md §6 三档）
    HashAlgo name_hash = HashAlgo::Mmh2;
    HashAlgo data_hash = HashAlgo::Mmh2;
    bool header_size_includes_header = true;       // v>=300（ypf.md §2）

    // 按版本推导默认变体（ypf.py:54-91 ver_consts/ver_hash；v==290/500 为精确特例）
    static Variant for_version(uint32_t v) {
        Variant r;
        r.offset_width = v >= 477 ? OffsetWidth::U64 : OffsetWidth::U32;
        r.nlmap = (v == 500) ? NlMap::V500 : NlMap::V000;
        r.name_xor = (v == 290) ? uint8_t(0xBF) : (v == 500) ? uint8_t(0xC9) : uint8_t(0xFF);
        r.name_hash = v >= 477 ? HashAlgo::Mmh2 : (v >= 265 ? HashAlgo::Crc32 : HashAlgo::Adler32);
        r.data_hash = v >= 477 ? HashAlgo::Mmh2 : HashAlgo::Adler32;
        r.header_size_includes_header = v >= 300;
        return r;
    }
};

struct Entry {
    std::string name;            // 解密后 CP932 路径（'\' 分隔）
    uint8_t file_type = 0;
    uint8_t compression = 0;     // 0=none 1=zlib
    uint32_t size_uncompressed = 0;
    uint32_t data_size = 0;
    uint64_t data_offset = 0;
    uint32_t data_hash = 0;
};

struct Archive {
    uint32_t version = 0;
    uint32_t entry_count = 0;
    uint32_t header_size = 0;
    std::vector<Entry> entries;
    const Entry* find(const std::string& name) const {
        for (auto& e : entries) if (e.name == name) return &e;
        return nullptr;
    }
};

// 解析 + 全表名字哈希校验（失败抛异常——这是变体选择错误的主信号）
Archive read(const Bytes& data, const Variant& v);

// fill20（Switch 按需卷）: 只解析头部 + 条目表（prefix = 文件前 header_size 字节），
// 不校验数据哈希；total_size 用于条目数据区边界检查。调用方可随后按 offset 读单条。
Archive read_header(const Bytes& prefix, const Variant& v, uint64_t total_size);

// 读 entry 存储态字节（未解压）
Bytes entry_stored(const Bytes& archive_data, const Entry& e);
// 解压 entry（comp==1 时 zlib inflate；comp==0 原样）
Bytes entry_plain(const Bytes& archive_data, const Entry& e);
// fill20: 从已读取的 stored 字节解压（文件后端按需读用；entry_plain 的分解版）
Bytes entry_plain_from(const Entry& e, Bytes stored);

} // namespace ynx::ypf
