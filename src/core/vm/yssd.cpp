// yssd.cpp — 原版 YSSD 窗口档（.sd）编解码实现（fill15 / T37；fill35 去异常）
// 证据: 用户合法存档 gsd.sd/kidoku.sd/seld.sd/extra.sd/save00001.sd 金样本
// （scratch/futakoi/yssd/ 只读拷贝; 原件未动）。字段语义见 docs/yssd.md。
//
// fill35: 本文件所有解析/序列化失败改为 bool + err 返回，不再 throw。
// 原因: Ryubing/ARMeilleure 对 libgcc 异常展开支持不全（Unknown MRS 0xD53B2521），
// LOAD 路径一旦 throw 会在 unwind 阶段直接杀进程（try/catch 无效）。
#include "yssd.hpp"
#include "../../third/miniz/miniz.h"
#include <algorithm>
#include <cstring>

namespace ynx::vm {
namespace {

constexpr uint32_t kMaxInflate = 64u << 20;   // 防解压炸弹（金样本最大 ~0.8MB）

bool fail(std::string* err, const std::string& msg) {
    if (err) *err = msg;
    return false;
}

bool need(size_t have, size_t off, size_t n, const char* what, std::string* err) {
    if (off > have || n > have - off)
        return fail(err, std::string("truncated ") + what);
    return true;
}

bool inflate_exact(const uint8_t* p, size_t n, size_t expect, Bytes& out, std::string* err) {
    if (expect == 0 || expect > kMaxInflate)
        return fail(err, "bad usize");
    out.assign(static_cast<size_t>(expect), 0);
    mz_ulong out_len = mz_ulong(expect);
    int rc = mz_uncompress(out.data(), &out_len, p, mz_ulong(n));
    if (rc != MZ_OK) {
        out.clear();
        return fail(err, "inflate failed");
    }
    out.resize(size_t(out_len));
    return true;
}

bool deflate(const Bytes& in, Bytes& out, std::string* err) {
    mz_ulong cap = mz_compressBound(mz_ulong(in.size()));
    out.assign(static_cast<size_t>(cap), 0);
    mz_ulong len = cap;
    int rc = mz_compress2(out.data(), &len, in.data(), mz_ulong(in.size()), MZ_BEST_SPEED);
    if (rc != MZ_OK) {
        out.clear();
        return fail(err, "deflate failed");
    }
    out.resize(size_t(len));
    return true;
}

bool read_shape(const Bytes& d, uint8_t& typ, std::vector<uint32_t>& dims,
                std::vector<Value>& elems, std::string* err) {
    if (d.size() < 12) return fail(err, "short shape");
    uint32_t t = rd_u32(d.data());
    uint32_t nd = rd_u32(d.data() + 4);
    if (t < 1 || t > 3) return fail(err, "bad value type");
    if (nd > 8) return fail(err, "bad ndim");
    if (!need(d.size(), 8, size_t(nd) * 4 + 4, "shape dims", err)) return false;
    dims.clear();
    for (uint32_t i = 0; i < nd; ++i) dims.push_back(rd_u32(d.data() + 8 + 4 * i));
    size_t off = 8 + size_t(nd) * 4 + 4;         // 跳过 nbytes
    typ = uint8_t(t);
    elems.clear();
    if (typ == 1 || typ == 2) {
        size_t avail = (d.size() - off) / 8;
        size_t count = std::min(yssd_count(dims), avail);
        elems.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t bits = rd_u64(d.data() + off + 8 * i);
            if (typ == 1) elems.push_back(Value::Int(int64_t(bits)));
            else {
                double f;
                std::memcpy(&f, &bits, 8);
                elems.push_back(Value::Flt(f));
            }
        }
    } else {
        size_t count = yssd_count(dims);
        for (size_t i = 0; i < count; ++i) {
            if (!need(d.size(), off, 4, "string length", err)) return false;
            uint32_t len = rd_u32(d.data() + off);
            off += 4;
            if (!need(d.size(), off, len, "string body", err)) return false;
            elems.push_back(Value::Str(std::string(
                reinterpret_cast<const char*>(d.data() + off), len)));
            off += len;
        }
    }
    return true;
}

// DNO=1024（存档槽内嵌完整 YSSD 副本）: payload = 重复 [u32 out_len][u32 cs][zlib]；
// 金样本 100 块，us 字段 = 内嵌文件字节数（+4000 尾部余量）。
bool parse_chunked_blob(const uint8_t* p, size_t cs, Bytes& out, std::string* err) {
    size_t q = 0;
    out.clear();
    while (q + 8 <= cs) {
        uint32_t a = rd_u32(p + q), b = rd_u32(p + q + 4);
        q += 8;
        if (a == 0 && b == 0) break;           // 尾部补零
        if (b == 0 || q + b > cs) return fail(err, "bad chunk size");
        Bytes d;
        std::string e;
        if (!inflate_exact(p + q, b, a, d, &e)) return fail(err, "chunk: " + e);
        out.insert(out.end(), d.begin(), d.end());
        q += b;
    }
    if (out.empty()) return fail(err, "empty chunked blob");
    return true;
}

bool parse_window(const Bytes& raw, size_t off, YssdWin& w, std::string* err) {
    if (!need(raw.size(), off, 16, "window header", err)) return false;
    w = YssdWin{};
    w.dno = uint16_t(rd_u32(raw.data() + off));
    w.flag = rd_u16(raw.data() + off + 4);
    w.ivar = rd_u16(raw.data() + off + 6);
    uint32_t cs = rd_u32(raw.data() + off + 8);
    uint32_t us = rd_u32(raw.data() + off + 12);
    if (!need(raw.size(), off + 16, cs, "window payload", err)) return false;
    const uint8_t* p = raw.data() + off + 16;
    if (w.flag == 0x0102) {
        // 容器: 多个 (u16 0x100, u16 ivar, u32 cs, u32 us, zlib)
        size_t q = 0;
        while (q < cs) {
            if (!need(size_t(cs), q, 12, "chunk header", err)) return false;
            uint16_t f2 = rd_u16(p + q);
            YssdChunk ch;
            ch.ivar = rd_u16(p + q + 2);
            uint32_t c2 = rd_u32(p + q + 4);
            uint32_t u2 = rd_u32(p + q + 8);
            q += 12;
            if (!need(size_t(cs), q, c2, "chunk payload", err)) return false;
            Bytes d;
            std::string e;
            if (!inflate_exact(p + q, c2, u2, d, &e))
                return fail(err, "container chunk: " + e);
            if (!read_shape(d, ch.typ, ch.dims, ch.elems, &e))
                return fail(err, "container shape: " + e);
            w.chunks.push_back(std::move(ch));
            q += c2;
            if (f2 != 0x0100) { /* 金样本全是 0x100; 未知子类型照常解压 */ }
        }
        return true;
    }
    if (w.flag == 0x0101) {
        std::string e;
        if (!inflate_exact(p, cs, us, w.blob, &e)) return fail(err, "image: " + e);
        return true;
    }
    Bytes d;
    std::string e1;
    if (inflate_exact(p, cs, us, d, &e1)) {
        std::string e2;
        if (read_shape(d, w.typ, w.dims, w.elems, &e2)) return true;   // 0x100
        // 单流解压成功但形状失败 → 尝试分块内嵌 blob
    }
    // 单流解压失败 / 形状失败 → 分块内嵌 blob（DNO=1024 存档副本）
    Bytes blob;
    std::string e3;
    if (parse_chunked_blob(p, cs, blob, &e3)) {
        w.flag = 0x0100;
        w.kind = 3;
        w.blob = std::move(blob);
        return true;
    }
    return fail(err, "single-stream (" + e1 + ") / chunked (" + e3 + ")");
}

Bytes encode_shape(uint8_t typ, const std::vector<uint32_t>& dims,
                   const std::vector<Value>& elems) {
    Bytes d;
    wr_u32(d, typ);
    wr_u32(d, uint32_t(dims.size()));
    for (uint32_t x : dims) wr_u32(d, x);
    size_t nbytes_pos = d.size();
    wr_u32(d, 0);
    size_t start = d.size();
    size_t count = yssd_count(dims);
    if (typ == 1) {
        for (size_t i = 0; i < count; ++i) {
            const Value& v = i < elems.size() ? elems[i] : Value::None();
            int64_t x = v.typ == 2 ? int64_t(v.f) : v.i;
            wr_u64(d, uint64_t(x));
        }
    } else if (typ == 2) {
        for (size_t i = 0; i < count; ++i) {
            const Value& v = i < elems.size() ? elems[i] : Value::None();
            double f = v.typ == 2 ? v.f : double(v.i);
            uint64_t bits;
            std::memcpy(&bits, &f, 8);
            wr_u64(d, bits);
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            const std::string& s = i < elems.size() ? elems[i].s : std::string();
            wr_u32(d, uint32_t(s.size()));
            d.insert(d.end(), s.begin(), s.end());
        }
    }
    uint32_t nb = uint32_t(d.size() - start);
    d[nbytes_pos] = uint8_t(nb);
    d[nbytes_pos + 1] = uint8_t(nb >> 8);
    d[nbytes_pos + 2] = uint8_t(nb >> 16);
    d[nbytes_pos + 3] = uint8_t(nb >> 24);
    return d;
}

} // namespace

size_t yssd_shape_header_size(size_t ndim) { return 12 + 4 * ndim; }

size_t yssd_count(const std::vector<uint32_t>& dims) {
    if (dims.empty()) return 1;
    size_t n = 1;
    for (uint32_t d : dims) n *= d;
    return n;
}

bool yssd_parse(const Bytes& raw, YssdFile& f, std::string* err) {
    if (raw.size() < 0x20 || std::memcmp(raw.data(), "YSSD", 4) != 0)
        return fail(err, "bad magic");
    f = YssdFile{};
    f.version = rd_u32(raw.data() + 4);
    uint32_t nwin = rd_u32(raw.data() + 8);
    uint32_t first = rd_u32(raw.data() + 16);
    if (nwin > 65536) return fail(err, "bad nwin");
    // 金样本实证: 记录自 0x1010 起顺序排列到文件尾（gsd/kidoku/extra/seld/save00001
    // 全部精确消费）。偏移表 = 按 DNO 的查找表（表[DNO-2], 0=缺席），且仅覆盖 DNO<=nwin;
    // 存档槽里 DNO>nwin 的记录（257..513、1024）只能靠顺序扫描找到 —— 故一律顺序解析。
    (void)first;
    std::vector<size_t> offs;
    {
        size_t p = 0x1010;
        while (p + 16 <= raw.size()) {
            uint16_t flag = rd_u16(raw.data() + p + 4);
            uint32_t cs = rd_u32(raw.data() + p + 8);
            if (flag != 0x0100 && flag != 0x0101 && flag != 0x0102) break;
            if (p + 16 + cs > raw.size()) break;
            if (cs == 0) break;
            offs.push_back(p);
            p += 16 + size_t(cs);
        }
    }
    if (nwin && offs.size() != nwin) {
        return fail(err, "window count mismatch (header " + std::to_string(nwin) +
                             ", parsed " + std::to_string(offs.size()) + ")");
    }
    f.windows.reserve(offs.size());
    for (size_t o : offs) {
        YssdWin w;
        std::string e;
        if (!parse_window(raw, o, w, &e))
            return fail(err, "window @" + std::to_string(o) + ": " + e);
        f.windows.push_back(std::move(w));
    }
    return true;
}

bool yssd_serialize(const YssdFile& f, Bytes& out, std::string* err) {
    out.clear();
    const uint32_t n = uint32_t(f.windows.size());
    if (n > 1023) return fail(err, "too many windows");
    std::vector<Bytes> payloads(f.windows.size());
    std::vector<uint32_t> cs(f.windows.size()), us(f.windows.size());
    for (size_t i = 0; i < f.windows.size(); ++i) {
        const YssdWin& w = f.windows[i];
        std::string e;
        if (w.flag == 0x0102) {
            // 容器负载本身不压缩（金样本 cs=364 = 12+325+12+15）;
            // us 字段 = sum(12 + 各 chunk 解压后形状字节数)（金样本 65596）
            Bytes dec;
            uint32_t total_us = 0;
            for (const auto& ch : w.chunks) {
                Bytes shape = encode_shape(ch.typ, ch.dims, ch.elems);
                Bytes z;
                if (!deflate(shape, z, &e))
                    return fail(err, "window " + std::to_string(i) + ": " + e);
                wr_u16(dec, 0x0100);
                wr_u16(dec, ch.ivar);
                wr_u32(dec, uint32_t(z.size()));
                wr_u32(dec, uint32_t(shape.size()));
                dec.insert(dec.end(), z.begin(), z.end());
                total_us += uint32_t(12 + shape.size());
            }
            payloads[i] = std::move(dec);
            cs[i] = uint32_t(payloads[i].size());
            us[i] = total_us;
        } else if (w.flag == 0x0101) {
            if (!deflate(w.blob, payloads[i], &e))
                return fail(err, "window " + std::to_string(i) + ": " + e);
            cs[i] = uint32_t(payloads[i].size());
            us[i] = uint32_t(w.blob.size());
        } else if (w.kind == 3) {
            // 分块内嵌 blob: 每块 [u32 out][u32 cs][zlib]，块大小 42880（原版量级）
            constexpr size_t kChunk = 42880;
            Bytes payload;
            for (size_t p2 = 0; p2 < w.blob.size(); p2 += kChunk) {
                size_t len = std::min(kChunk, w.blob.size() - p2);
                Bytes part(w.blob.begin() + p2, w.blob.begin() + p2 + len);
                Bytes z;
                if (!deflate(part, z, &e))
                    return fail(err, "window " + std::to_string(i) + ": " + e);
                wr_u32(payload, uint32_t(len));
                wr_u32(payload, uint32_t(z.size()));
                payload.insert(payload.end(), z.begin(), z.end());
            }
            payloads[i] = std::move(payload);
            cs[i] = uint32_t(payloads[i].size());
            us[i] = uint32_t(w.blob.size());
        } else {
            Bytes shape = encode_shape(w.typ, w.dims, w.elems);
            if (!deflate(shape, payloads[i], &e))
                return fail(err, "window " + std::to_string(i) + ": " + e);
            cs[i] = uint32_t(payloads[i].size());
            us[i] = uint32_t(shape.size());
        }
    }
    Bytes buf(0x1010, 0);
    std::memcpy(buf.data(), "YSSD", 4);
    auto put32 = [&](size_t at, uint32_t v) {
        buf[at] = uint8_t(v); buf[at + 1] = uint8_t(v >> 8);
        buf[at + 2] = uint8_t(v >> 16); buf[at + 3] = uint8_t(v >> 24);
    };
    put32(4, f.version);
    put32(8, n);
    put32(12, 0x400);
    put32(16, n ? 0x1010 : 0);
    // 偏移表 = 按 DNO 的查找表：表[DNO-2]，0=缺席/超范围（金样本实证）。
    // nwin = 记录数；DNO>nwin 的记录（257..513、1024）不占表项，只能顺序扫描。
    for (size_t i = 0; i < f.windows.size(); ++i) {
        uint16_t dno = f.windows[i].dno;
        if (dno >= 2 && size_t(dno) <= f.windows.size())
            put32(20 + size_t(dno - 2) * 4, uint32_t(buf.size()));
        const YssdWin& w = f.windows[i];
        wr_u32(buf, uint32_t(w.dno));
        wr_u16(buf, w.flag);
        wr_u16(buf, w.ivar);
        wr_u32(buf, cs[i]);
        wr_u32(buf, us[i]);
        buf.insert(buf.end(), payloads[i].begin(), payloads[i].end());
    }
    out = std::move(buf);
    return true;
}

} // namespace ynx::vm
