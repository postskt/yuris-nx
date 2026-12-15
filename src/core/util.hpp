// util.hpp — yuris-nx 核心工具：字节 IO / 循环 XOR / LE 读写 / 极简 JSON
// 依据: docs/frozen-spec.md（解析层规格基线）
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace ynx {

using Bytes = std::vector<uint8_t>;

inline Bytes read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open: " + path);
    // fill20: 不用 seek/tell 定长——devoptab（Switch sdmc）上 tellg 不可靠，曾致
    // 长度异常 → C++ unwinder 在 Ryubing（ARMeilleure 未实现某 MRS）直接崩溃。
    // 改为流式读至 EOF（64KiB 分块），PC 行为/字节结果不变。
    Bytes b;
    char buf[1 << 16];
    while (f) {
        f.read(buf, sizeof buf);
        std::streamsize n = f.gcount();
        if (n > 0) b.insert(b.end(), buf, buf + n);
    }
    if (f.bad()) throw std::runtime_error("short read: " + path);
    return b;
}

inline void write_file(const std::string& path, const Bytes& b) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) throw std::runtime_error("cannot write: " + path);
    if (!b.empty()) f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

// fill35: 运行时存档路径用的非抛错 IO（Ryubing 的 C++ unwind 会直接崩进程）。
inline bool read_file_nothrow(const std::string& path, Bytes& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.clear();
    char buf[1 << 16];
    while (f) {
        f.read(buf, sizeof buf);
        std::streamsize n = f.gcount();
        if (n > 0) out.insert(out.end(), buf, buf + n);
    }
    return !f.bad();
}

inline bool write_file_nothrow(const std::string& path, const Bytes& b) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    if (!b.empty())
        f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    return bool(f);
}

inline void xor_cyclic(uint8_t* data, size_t n, const uint8_t key_be[4]) {
    // docs/ystb.md §2: 密钥按大端字节序循环 XOR
    for (size_t i = 0; i < n; ++i) data[i] ^= key_be[i & 3];
}
inline void xor_cyclic(Bytes& data, const uint8_t key_be[4]) { xor_cyclic(data.data(), data.size(), key_be); }

inline uint16_t rd_u16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
inline uint32_t rd_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t rd_u64(const uint8_t* p) {
    uint64_t lo = rd_u32(p), hi = rd_u32(p + 4);
    return lo | (hi << 32);
}
inline int32_t rd_i32(const uint8_t* p) { return static_cast<int32_t>(rd_u32(p)); }
inline int64_t rd_i64(const uint8_t* p) { return static_cast<int64_t>(rd_u64(p)); }

inline void wr_u16(Bytes& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
inline void wr_u32(Bytes& b, uint32_t v) {
    b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v >> 16)); b.push_back(uint8_t(v >> 24));
}
inline void wr_u64(Bytes& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

// ---- 极简 JSON（仅覆盖 config.json 所需：对象/数组/字符串/数字/布尔） ----
struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj };
    Type type = Null;
    bool bval = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;

    const Json* find(const std::string& k) const {
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    bool has(const std::string& k) const { return find(k) != nullptr; }
    int64_t as_int() const {
        if (type != Num) throw std::runtime_error("json: expect number");
        return static_cast<int64_t>(num);
    }
    bool as_bool() const {
        if (type != Bool) throw std::runtime_error("json: expect bool");
        return bval;
    }
    const std::string& as_str() const {
        if (type != Str) throw std::runtime_error("json: expect string");
        return str;
    }

    static Json parse(const std::string& s) {
        size_t i = 0;
        Json v = parse_value(s, i);
        skip_ws(s, i);
        if (i != s.size()) throw std::runtime_error("json: trailing data");
        return v;
    }

private:
    static void skip_ws(const std::string& s, size_t& i) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    static Json parse_value(const std::string& s, size_t& i) {
        skip_ws(s, i);
        if (i >= s.size()) throw std::runtime_error("json: eof");
        char c = s[i];
        if (c == '{') return parse_obj(s, i);
        if (c == '[') return parse_arr(s, i);
        if (c == '"') { Json v; v.type = Str; v.str = parse_string(s, i); return v; }
        if (c == 't' || c == 'f') {
            Json v; v.type = Bool;
            if (s.compare(i, 4, "true") == 0) { v.bval = true; i += 4; }
            else if (s.compare(i, 5, "false") == 0) { v.bval = false; i += 5; }
            else throw std::runtime_error("json: bad literal");
            return v;
        }
        if (c == 'n' && s.compare(i, 4, "null") == 0) { i += 4; return Json(); }
        // number
        size_t beg = i;
        if (c == '-' || c == '+') ++i;
        while (i < s.size() && (isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' ||
               s[i] == 'e' || s[i] == 'E' || s[i] == '-' || s[i] == '+')) ++i;
        if (i == beg) throw std::runtime_error("json: bad number");
        Json v; v.type = Num; v.num = std::stod(s.substr(beg, i - beg));
        return v;
    }
    static Json parse_obj(const std::string& s, size_t& i) {
        Json v; v.type = Obj; ++i; // {
        skip_ws(s, i);
        if (i < s.size() && s[i] == '}') { ++i; return v; }
        while (true) {
            skip_ws(s, i);
            if (i >= s.size() || s[i] != '"') throw std::runtime_error("json: expect key");
            std::string k = parse_string(s, i);
            skip_ws(s, i);
            if (i >= s.size() || s[i] != ':') throw std::runtime_error("json: expect :");
            ++i;
            v.obj.emplace_back(k, parse_value(s, i));
            skip_ws(s, i);
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            if (i < s.size() && s[i] == '}') { ++i; return v; }
            throw std::runtime_error("json: expect , or }");
        }
    }
    static Json parse_arr(const std::string& s, size_t& i) {
        Json v; v.type = Arr; ++i; // [
        skip_ws(s, i);
        if (i < s.size() && s[i] == ']') { ++i; return v; }
        while (true) {
            v.arr.push_back(parse_value(s, i));
            skip_ws(s, i);
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            if (i < s.size() && s[i] == ']') { ++i; return v; }
            throw std::runtime_error("json: expect , or ]");
        }
    }
    static std::string parse_string(const std::string& s, size_t& i) {
        ++i; // opening quote
        std::string out;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return out;
            if (c == '\\') {
                if (i >= s.size()) throw std::runtime_error("json: bad escape");
                char e = s[i++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'u': {
                        if (i + 4 > s.size()) throw std::runtime_error("json: bad \\u");
                        unsigned cp = static_cast<unsigned>(std::stoul(s.substr(i, 4), nullptr, 16));
                        i += 4;
                        // UTF-8 encode（代理对不支持——config 不需要）
                        if (cp < 0x80) out += char(cp);
                        else if (cp < 0x800) {
                            out += char(0xC0 | (cp >> 6));
                            out += char(0x80 | (cp & 0x3F));
                        } else {
                            out += char(0xE0 | (cp >> 12));
                            out += char(0x80 | ((cp >> 6) & 0x3F));
                            out += char(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default: throw std::runtime_error("json: unknown escape");
                }
            } else out += c;
        }
        throw std::runtime_error("json: unterminated string");
    }
};

} // namespace ynx
