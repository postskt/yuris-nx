// ystb.cpp — YSTB 解析/重序列化/反汇编实现
#include "ystb.hpp"

namespace ynx::ystb {

static const uint8_t kLen0Ops[] = {
    0x21,0x25,0x26,0x2A,0x2B,0x2C,0x2D,0x2F,0x3C,0x3D,0x3E,0x41,
    0x4F,0x52,0x53,0x5A,0x5E,0x69,0x73,0x7C
};
static bool is_len0_op(uint8_t op) {
    for (uint8_t k : kLen0Ops) if (k == op) return true;
    return false;
}

static bool is_push_op(uint8_t op) {
    return op == 0x42 || op == 0x57 || op == 0x49 || op == 0x4C ||
           op == 0x46 || op == 0x4D || op == 0x48 || op == 0x76 || op == 0x56;
}

CommandMap CommandMap::from_names(const std::vector<std::string>& names) {
    CommandMap m;
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string& n = names[i];
        if (n == "RETURNCODE") m.returncode = int(i);
        else if (n == "WORD") m.word = int(i);
        else if (n == "IF") m.if_ = int(i);
        else if (n == "ELSE") m.else_ = int(i);
        else if (n == "LOOP") m.loop = int(i);
    }
    m.loaded = true;
    return m;
}

Format detect(const Bytes& raw) {
    if (raw.size() < 32 || std::memcmp(raw.data(), "YSTB", 4) != 0)
        return Format::Unknown;
    uint32_t h0 = rd_u32(raw.data() + 8);
    uint32_t h1 = rd_u32(raw.data() + 12);
    uint32_t h2 = rd_u32(raw.data() + 16);
    uint32_t h3 = rd_u32(raw.data() + 20);
    uint32_t h4 = rd_u32(raw.data() + 24);
    // 新格式: ncmd*4 == lcmd == llno, larg%12==0, 总长闭合（docs/ystb.md §1）
    if (h0 * 4 == h1 && h1 == h4 && h2 % 12 == 0 &&
        32u + h1 + h2 + h3 + h4 == raw.size())
        return Format::New;
    // 旧格式: exprs_offset == 32 + cmds_size, 总长闭合
    if (32u + h0 + h1 == raw.size() && h2 == 32u + h0)
        return Format::Old;
    return Format::Unknown;
}

// ---- 表达式指令解码（docs/ystb.md §7.1/§7.2） ----
static void parse_expr(const uint8_t* p, size_t n, std::vector<ExprIns>& out) {
    size_t i = 0;
    while (i < n) {
        if (i + 3 > n) throw std::runtime_error("ystb: expr truncated header");
        uint8_t op = p[i];
        uint16_t len = rd_u16(p + i + 1);
        ExprIns ins; ins.op = Op(op);
        i += 3;
        switch (op) {
            case 0x42:  // I8
            case 0x57:  // I16
            case 0x49:  // I32
            case 0x4C: { // I64
                if (len == 0 || i + len > n || len > 8) throw std::runtime_error("ystb: bad int imm");
                int64_t v = 0;
                bool neg = (p[i + len - 1] & 0x80) != 0;
                for (int b = int(len) - 1; b >= 0; --b)
                    v = (v << 8) | p[i + b];
                if (neg) v -= (int64_t(1) << (8 * len));
                ins.imm = v; i += len; break;
            }
            case 0x46: { // F64（原始 8 字节）
                if (len != 8 || i + 8 > n) throw std::runtime_error("ystb: bad f64");
                std::memcpy(&ins.f64bits, p + i, 8); i += 8; break;
            }
            case 0x4D: { // STR
                if (i + len > n) throw std::runtime_error("ystb: bad str");
                ins.raw.assign(p + i, p + i + len); i += len; break;
            }
            case 0x48: case 0x76: case 0x56: { // VAR/ARR/IDXBEG
                if (len != 3 || i + 3 > n) throw std::runtime_error("ystb: bad var ins");
                ins.tyq = p[i]; ins.idx = rd_u16(p + i + 1); i += 3; break;
            }
            case 0x29: { // IDXEND（len==1, 1 占位字节）
                if (len != 1 || i + 1 > n) throw std::runtime_error("ystb: bad idxend");
                ins.raw.assign(p + i, p + i + 1); i += 1; break;
            }
            default:
                if (!is_len0_op(op)) throw std::runtime_error("ystb: unknown expr opcode");
                if (len != 0) throw std::runtime_error("ystb: nonzero len on op0");
                break;
        }
        out.push_back(std::move(ins));
    }
}

static void encode_expr(const std::vector<ExprIns>& ins, Bytes& out) {
    for (const auto& e : ins) {
        uint8_t op = uint8_t(e.op);
        switch (op) {
            case 0x42: case 0x57: case 0x49: case 0x4C: {
                int nbytes = (op == 0x42) ? 1 : (op == 0x57) ? 2 : (op == 0x49) ? 4 : 8;
                out.push_back(op); wr_u16(out, uint16_t(nbytes));
                uint64_t u;
                if (e.imm < 0) u = static_cast<uint64_t>(e.imm + (int64_t(1) << (8 * nbytes)));
                else u = static_cast<uint64_t>(e.imm);
                for (int b = 0; b < nbytes; ++b) out.push_back(uint8_t(u >> (8 * b)));
                break;
            }
            case 0x46:
                out.push_back(op); wr_u16(out, 8);
                for (int b = 0; b < 8; ++b) out.push_back(uint8_t(e.f64bits >> (8 * b)));
                break;
            case 0x4D:
                out.push_back(op); wr_u16(out, uint16_t(e.raw.size()));
                out.insert(out.end(), e.raw.begin(), e.raw.end());
                break;
            case 0x48: case 0x76: case 0x56:
                out.push_back(op); wr_u16(out, 3);
                out.push_back(e.tyq); wr_u16(out, e.idx);
                break;
            case 0x29:
                out.push_back(op); wr_u16(out, 1);
                out.insert(out.end(), e.raw.begin(), e.raw.end());
                break;
            default:
                out.push_back(op); wr_u16(out, 0);
                break;
        }
    }
}

// ---- YSTB 解析（新格式） ----
Ystb parse(const Bytes& raw, uint32_t key, bool encrypted, const CommandMap& cmap) {
    if (!cmap.loaded) throw std::runtime_error("ystb: command map required (load YSCM first)");
    Format f = detect(raw);
    if (f == Format::Unknown) throw std::runtime_error("ystb: unknown format");
    if (f == Format::Old) {
        Ystb y; y.old_format = true; y.version = rd_u32(raw.data() + 4);
        throw std::runtime_error("ystb: old format (v" + std::to_string(y.version) +
                                 ") not implemented in skeleton — variant interface reserved");
    }
    Ystb y;
    y.old_format = false;
    if (std::memcmp(raw.data(), "YSTB", 4) != 0) throw std::runtime_error("ystb: bad magic");
    y.version = rd_u32(raw.data() + 4);
    uint32_t n   = rd_u32(raw.data() + 8);
    uint32_t lc  = rd_u32(raw.data() + 12);
    uint32_t la  = rd_u32(raw.data() + 16);
    uint32_t le  = rd_u32(raw.data() + 20);
    uint32_t ll  = rd_u32(raw.data() + 24);
    if (rd_u32(raw.data() + 28) != 0) throw std::runtime_error("ystb: nonzero header pad");
    if (!(n * 4 == lc && lc == ll && la % 12 == 0 && 32u + lc + la + le + ll == raw.size()))
        throw std::runtime_error("ystb: header consistency failed");
    y.encrypted = encrypted;
    y.key = key;

    Bytes dcmd(raw.begin() + 32, raw.begin() + 32 + lc);
    Bytes darg(raw.begin() + 32 + lc, raw.begin() + 32 + lc + la);
    Bytes dexpr(raw.begin() + 32 + lc + la, raw.begin() + 32 + lc + la + le);
    Bytes dlno(raw.begin() + 32 + lc + la + le, raw.end());
    if (encrypted) {
        uint8_t kb[4] = { uint8_t(key >> 24), uint8_t(key >> 16), uint8_t(key >> 8), uint8_t(key) };
        xor_cyclic(dcmd, kb); xor_cyclic(darg, kb); xor_cyclic(dexpr, kb); xor_cyclic(dlno, kb);
    }

    y.cmds.resize(n);
    size_t astream = 0;
    const uint8_t* lp = dlno.data();
    for (uint32_t i = 0; i < n; ++i) {
        Cmd& c = y.cmds[i];
        c.code = dcmd[i * 4];
        c.narg = dcmd[i * 4 + 1];
        c.npar = rd_u16(&dcmd[i * 4 + 2]);
        c.line = rd_u32(lp + i * 4);
        if (c.narg > 60) throw std::runtime_error("ystb: implausible arg count");
        for (uint8_t j = 0; j < c.narg; ++j) {
            if (astream + 12 > darg.size()) throw std::runtime_error("ystb: arg stream overrun");
            Arg a;
            a.id = rd_u16(&darg[astream]);
            a.typ = darg[astream + 2];
            a.aop = darg[astream + 3];
            a.size = rd_u32(&darg[astream + 4]);
            a.offset = rd_u32(&darg[astream + 8]);
            astream += 12;
            // kind 判定（docs/ystb.md §6）：
            //  - RETURNCODE 的唯一参数携带"值"（expr_size=值, expr_offset=0）
            //  - WORD 的唯一参数是原文文本字节
            //  - IF/ELIF(ELSE) 3 参命令的 [1][2] 与 LOOP 2 参命令的 [1] 是链接
            if (c.code == cmap.returncode) {
                a.kind = ArgKind::Value;
            } else if (c.code == cmap.word && c.narg == 1) {
                a.kind = ArgKind::Word;
                if (a.offset + a.size > dexpr.size()) throw std::runtime_error("ystb: word range");
                a.word.assign(dexpr.begin() + a.offset, dexpr.begin() + a.offset + a.size);
            } else if ((c.narg == 3 && j >= 1 && (c.code == cmap.if_ || c.code == cmap.else_)) ||
                       (c.narg == 2 && j == 1 && c.code == cmap.loop)) {
                a.kind = ArgKind::Link;
            } else {
                a.kind = ArgKind::Expr;
                if (a.offset + a.size > dexpr.size()) throw std::runtime_error("ystb: expr range");
                try {
                    parse_expr(dexpr.data() + a.offset, a.size, a.expr);
                } catch (const std::exception& e) {
                    throw std::runtime_error(std::string(e.what()) + " [cmd " + std::to_string(i) +
                                             " arg " + std::to_string(j) + " code " +
                                             std::to_string(c.code) + "]");
                }
            }
            c.args.push_back(std::move(a));
        }
    }
    return y;
}

// ---- 重序列化 + 再加密 ----
Bytes serialize(const Ystb& y) {
    if (y.old_format) throw std::runtime_error("ystb: old-format serialize not supported");
    size_t n = y.cmds.size();
    Bytes cmds, args, exprs, lnos;
    for (const auto& c : y.cmds) {
        cmds.push_back(c.code); cmds.push_back(c.narg);
        wr_u16(cmds, c.npar);
        wr_u32(lnos, c.line);
        for (const auto& a : c.args) {
            wr_u16(args, a.id);
            args.push_back(a.typ); args.push_back(a.aop);
            uint32_t sz = a.size, off = a.offset;
            wr_u32(args, sz); wr_u32(args, off);
            switch (a.kind) {
                case ArgKind::Expr: {
                    // 重编码表达式——尺寸必须与原始字段一致
                    size_t beg = exprs.size();
                    encode_expr(a.expr, exprs);
                    if (exprs.size() - beg != a.size)
                        throw std::runtime_error("ystb: expr re-encode size mismatch");
                    break;
                }
                case ArgKind::Word:
                    if (a.word.size() != a.size)
                        throw std::runtime_error("ystb: word size mismatch");
                    exprs.insert(exprs.end(), a.word.begin(), a.word.end());
                    break;
                case ArgKind::Link:
                case ArgKind::Value:
                    break; // sz/off 原样已写
            }
        }
    }
    // expr 区间一致性：重算 offset 应与原始 offset 相同（结构级往返保证）
    Bytes hdr;
    hdr.insert(hdr.end(), {'Y','S','T','B'});
    wr_u32(hdr, y.version);
    wr_u32(hdr, uint32_t(n));
    wr_u32(hdr, uint32_t(cmds.size()));
    wr_u32(hdr, uint32_t(args.size()));
    wr_u32(hdr, uint32_t(exprs.size()));
    wr_u32(hdr, uint32_t(lnos.size()));
    wr_u32(hdr, 0);
    Bytes out(hdr);
    if (y.encrypted) {
        uint32_t key = y.key;
        uint8_t kb[4] = { uint8_t(key >> 24), uint8_t(key >> 16), uint8_t(key >> 8), uint8_t(key) };
        Bytes ec = cmds, ea = args, ee = exprs, el = lnos;
        xor_cyclic(ec, kb); xor_cyclic(ea, kb); xor_cyclic(ee, kb); xor_cyclic(el, kb);
        out.insert(out.end(), ec.begin(), ec.end());
        out.insert(out.end(), ea.begin(), ea.end());
        out.insert(out.end(), ee.begin(), ee.end());
        out.insert(out.end(), el.begin(), el.end());
    } else {
        out.insert(out.end(), cmds.begin(), cmds.end());
        out.insert(out.end(), args.begin(), args.end());
        out.insert(out.end(), exprs.begin(), exprs.end());
        out.insert(out.end(), lnos.begin(), lnos.end());
    }
    return out;
}

// ---- 反汇编（规范: docs/disasm-format.md） ----
static const char* op_name(uint8_t op) {
    switch (op) {
        case 0x42: return "I8";   case 0x57: return "I16";  case 0x49: return "I32";
        case 0x4C: return "I64";  case 0x46: return "F64";  case 0x4D: return "STR";
        case 0x48: return "VAR";  case 0x76: return "ARR";  case 0x56: return "IDXBEG";
        case 0x29: return "IDXEND";
        case 0x21: return "NE";   case 0x25: return "MOD";  case 0x26: return "LAND";
        case 0x2A: return "MUL";  case 0x2B: return "ADD";  case 0x2C: return "NOP";
        case 0x2D: return "SUB";  case 0x2F: return "DIV";  case 0x3C: return "LT";
        case 0x3D: return "EQ";   case 0x3E: return "GT";   case 0x41: return "BAND";
        case 0x4F: return "BOR";  case 0x52: return "NEG";  case 0x53: return "LE";
        case 0x5A: return "GE";   case 0x5E: return "BXOR"; case 0x69: return "TOI";
        case 0x73: return "TOS";  case 0x7C: return "LOR";
    }
    return "?";
}

static void hex_to(std::string& s, const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
}

std::string expr_token(const ExprIns& e) {
    std::string s;
    uint8_t op = uint8_t(e.op);
    switch (op) {
        case 0x42: case 0x57: case 0x49: case 0x4C:
            s += op_name(op); s += '(' + std::to_string(e.imm) + ')'; break;
        case 0x46: {
            s += "F64("; hex_to(s, reinterpret_cast<const uint8_t*>(&e.f64bits), 8); s += ')'; break;
        }
        case 0x4D: {
            s += "STR(" + std::to_string(e.raw.size()) + ':';
            hex_to(s, e.raw.data(), e.raw.size()); s += ')'; break;
        }
        case 0x48: case 0x76: case 0x56: {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%s(%02x,%u)", op_name(op), e.tyq, e.idx);
            s += buf; break;
        }
        case 0x29: {
            s += "IDXEND(";
            hex_to(s, e.raw.data(), e.raw.size()); s += ')'; break;
        }
        default: s += op_name(op); break;
    }
    return s;
}

static std::string expr_str(const std::vector<ExprIns>& ins) {
    return expr_tokens(ins);
}

std::string expr_tokens(const std::vector<ExprIns>& ins) {
    std::string s;
    bool first = true;
    for (const auto& e : ins) {
        if (!first) s += ' ';
        first = false;
        s += expr_token(e);
    }
    return s;
}

std::vector<ExprIns> decode_expr(const uint8_t* p, size_t n) {
    std::vector<ExprIns> out;
    parse_expr(p, n, out);
    return out;
}

std::string str_token_value(const Bytes& raw) {
    // STR token：外层引号包裹，内容仅 \\ 转义（yuri/yuri.md:1031）
    if (raw.size() < 2) return {};
    std::string s(reinterpret_cast<const char*>(raw.data()) + 1, raw.size() - 2);
    if (s.find(char(92)) == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            if (c == 'n') out += '\n';
            else if (c == 't') out += '\t';
            else out += c;      // \\ → \，以及 \' \" 等
        } else out += s[i];
    }
    return out;
}

std::string disasm(const Ystb& y, const std::string& name,
                   const std::vector<std::string>& cmd_names) {
    std::string s;
    char buf[256];
    std::snprintf(buf, sizeof buf, "# YSTB %s ver=%u key=%08X ncmd=%zu fmt=%s\n",
                  name.c_str(), y.version, y.key, y.cmds.size(),
                  y.old_format ? "old" : "new");
    s += buf;
    for (size_t i = 0; i < y.cmds.size(); ++i) {
        const Cmd& c = y.cmds[i];
        std::string cname = (c.code < cmd_names.size()) ? cmd_names[c.code] : "";
        std::snprintf(buf, sizeof buf, "C[%zu] off=%zu lno=%u code=%u(%s) narg=%u npar=%u\n",
                      i, i * 4, c.line, c.code, cname.c_str(), c.narg, c.npar);
        s += buf;
        for (size_t j = 0; j < c.args.size(); ++j) {
            const Arg& a = c.args[j];
            std::snprintf(buf, sizeof buf,
                          "A[%zu.%zu] id=%u typ=%u aop=%u siz=%u off=%u kind=",
                          i, j, a.id, a.typ, a.aop, a.size, a.offset);
            s += buf;
            switch (a.kind) {
                case ArgKind::Expr:
                    s += "expr expr="; s += expr_str(a.expr); s += '\n'; break;
                case ArgKind::Word: {
                    s += "word word=" + std::to_string(a.word.size()) + ':';
                    hex_to(s, a.word.data(), a.word.size()); s += '\n'; break;
                }
                case ArgKind::Link: {
                    std::snprintf(buf, sizeof buf, "link target_idx=%u target_expr_off=%u\n",
                                  a.size, a.offset);
                    s += buf; break;
                }
                case ArgKind::Value: {
                    std::snprintf(buf, sizeof buf, "value value=%u\n", a.size);
                    s += buf; break;
                }
            }
        }
    }
    return s;
}

} // namespace ynx::ystb
