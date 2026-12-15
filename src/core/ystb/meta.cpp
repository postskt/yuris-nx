// meta.cpp — YBN 元数据解析/重序列化实现
#include "meta.hpp"

namespace ynx::meta {

namespace {
std::string read_sz(const uint8_t* p, size_t& i, size_t cap) {
    size_t beg = i;
    while (i < cap && p[i] != 0) ++i;
    if (i >= cap) throw std::runtime_error("meta: unterminated string");
    std::string s(reinterpret_cast<const char*>(p + beg), i - beg);
    ++i; // NUL
    return s;
}
void write_sz(Bytes& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}
uint32_t magic_u32(const Bytes& b, const char* want) {
    if (b.size() < 4 || std::memcmp(b.data(), want, 4) != 0)
        throw std::runtime_error(std::string("meta: bad magic, want ") + want);
    return rd_u32(b.data() + 4);
}
} // namespace

// ---- YSCM ----
Yscm Yscm::parse(const Bytes& b) {
    Yscm r;
    r.version = magic_u32(b, "YSCM");
    uint32_t ncmd = rd_u32(b.data() + 8);
    if (rd_u32(b.data() + 12) != 0) throw std::runtime_error("yscm: nonzero pad");
    size_t i = 16;
    r.cmds.reserve(ncmd);
    for (uint32_t c = 0; c < ncmd; ++c) {
        YscmCmd cmd;
        cmd.name = read_sz(b.data(), i, b.size());
        if (i >= b.size()) throw std::runtime_error("yscm: truncated cmd");
        uint8_t narg = b[i++];
        for (uint8_t a = 0; a < narg; ++a) {
            YscmArg arg;
            arg.name = read_sz(b.data(), i, b.size());
            if (i + 2 > b.size()) throw std::runtime_error("yscm: truncated arg");
            arg.typ = b[i]; arg.unk = b[i + 1]; i += 2;
            cmd.args.push_back(std::move(arg));
        }
        r.cmds.push_back(std::move(cmd));
    }
    for (int k = 0; k < 37; ++k) r.errors.push_back(read_sz(b.data(), i, b.size()));
    if (i + 256 > b.size()) throw std::runtime_error("yscm: missing 256B tail");
    r.tail256.assign(b.begin() + i, b.begin() + i + 256);
    i += 256;
    if (i != b.size()) throw std::runtime_error("yscm: not exactly consumed");
    return r;
}
Bytes Yscm::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','C','M'});
    wr_u32(out, version); wr_u32(out, uint32_t(cmds.size())); wr_u32(out, 0);
    for (const auto& c : cmds) {
        write_sz(out, c.name);
        out.push_back(uint8_t(c.args.size()));
        for (const auto& a : c.args) { write_sz(out, a.name); out.push_back(a.typ); out.push_back(a.unk); }
    }
    for (const auto& e : errors) write_sz(out, e);
    out.insert(out.end(), tail256.begin(), tail256.end());
    return out;
}

// ---- YSTL ----
Ystl Ystl::parse(const Bytes& b) {
    Ystl r;
    r.version = magic_u32(b, "YSTL");
    uint32_t nscr = rd_u32(b.data() + 8);
    r.has_ntext = r.version >= 474;   // ystl.py:8 VScrNew=474
    size_t i = 12;
    for (uint32_t s = 0; s < nscr; ++s) {
        YstlScr sc;
        if (i + 8 > b.size()) throw std::runtime_error("ystl: truncated");
        sc.iscr = rd_u32(b.data() + i);
        uint32_t plen = rd_u32(b.data() + i + 4);
        i += 8;
        if (i + plen > b.size()) throw std::runtime_error("ystl: truncated path");
        sc.path.assign(reinterpret_cast<const char*>(b.data() + i), plen);
        i += plen;
        if (i + 16 > b.size()) throw std::runtime_error("ystl: truncated tail");
        sc.time = rd_u64(b.data() + i);
        sc.nvar = rd_i32(b.data() + i + 8);
        sc.nlbl = rd_i32(b.data() + i + 12);
        i += 16;
        if (r.has_ntext) {
            if (i + 4 > b.size()) throw std::runtime_error("ystl: truncated ntxt");
            sc.ntxt = rd_i32(b.data() + i); i += 4;
        }
        r.scrs.push_back(std::move(sc));
    }
    if (i != b.size()) throw std::runtime_error("ystl: not exactly consumed");
    return r;
}
Bytes Ystl::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','T','L'});
    wr_u32(out, version); wr_u32(out, uint32_t(scrs.size()));
    for (const auto& s : scrs) {
        wr_u32(out, s.iscr);
        wr_u32(out, uint32_t(s.path.size()));
        out.insert(out.end(), s.path.begin(), s.path.end());
        wr_u64(out, s.time);
        wr_u32(out, uint32_t(int64_t(s.nvar)));
        wr_u32(out, uint32_t(int64_t(s.nlbl)));
        if (has_ntext) wr_u32(out, uint32_t(int64_t(s.ntxt)));
    }
    return out;
}

// ---- YSVR ----
Ysvr Ysvr::parse(const Bytes& b) {
    Ysvr r;
    if (b.size() < 4 || std::memcmp(b.data(), "YSVR", 4) != 0)
        throw std::runtime_error("meta: bad magic, want YSVR");
    r.version = rd_u32(b.data() + 4);
    uint32_t nvar = rd_u16(b.data() + 8);
    r.has_scope_ex = r.version >= 481;   // ysvr.py:7
    size_t i = 10;
    for (uint32_t v = 0; v < nvar; ++v) {
        YsvrVar var;
        if (i + 6 > b.size()) throw std::runtime_error("ysvr: truncated");
        if (r.has_scope_ex) {
            var.scope = b[i]; var.scope_ex = b[i + 1];
            var.iscr = rd_u16(b.data() + i + 2);
            var.ivar = rd_u16(b.data() + i + 4);
            var.typ = b[i + 6]; var.ndim = b[i + 7];
            i += 8;
        } else {
            var.scope = b[i];
            var.iscr = rd_u16(b.data() + i + 1);
            var.ivar = rd_u16(b.data() + i + 3);
            var.typ = b[i + 5]; var.ndim = b[i + 6];
            i += 7;
        }
        if (i + 4 * var.ndim > b.size()) throw std::runtime_error("ysvr: truncated dims");
        for (uint8_t d = 0; d < var.ndim; ++d) var.dims.push_back(rd_u32(b.data() + i + 4 * d));
        i += 4 * var.ndim;
        switch (var.typ) {
            case 1: case 2:
                if (i + 8 > b.size()) throw std::runtime_error("ysvr: truncated init");
                var.init_raw.assign(b.begin() + i, b.begin() + i + 8); i += 8; break;
            case 3: {
                if (i + 2 > b.size()) throw std::runtime_error("ysvr: truncated strlen");
                uint16_t len = rd_u16(b.data() + i);
                if (i + 2 + len > b.size()) throw std::runtime_error("ysvr: truncated str init");
                var.init_raw.assign(b.begin() + i, b.begin() + i + 2 + len); i += 2 + len; break;
            }
            case 0: break;
            default: throw std::runtime_error("ysvr: bad typ");
        }
        r.vars.push_back(std::move(var));
    }
    if (i != b.size()) throw std::runtime_error("ysvr: not exactly consumed");
    return r;
}
Bytes Ysvr::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','V','R'});
    wr_u32(out, version); wr_u16(out, uint16_t(vars.size()));
    for (const auto& v : vars) {
        if (has_scope_ex) {
            out.push_back(v.scope); out.push_back(v.scope_ex);
            wr_u16(out, v.iscr); wr_u16(out, v.ivar);
            out.push_back(v.typ); out.push_back(v.ndim);
        } else {
            out.push_back(v.scope);
            wr_u16(out, v.iscr); wr_u16(out, v.ivar);
            out.push_back(v.typ); out.push_back(v.ndim);
        }
        for (uint32_t d : v.dims) wr_u32(out, d);
        out.insert(out.end(), v.init_raw.begin(), v.init_raw.end());
    }
    return out;
}

// ---- YSTD ----
Ystd Ystd::parse(const Bytes& b) {
    if (b.size() != 16 || std::memcmp(b.data(), "YSTD", 4) != 0)
        throw std::runtime_error("ystd: bad format");
    Ystd r;
    r.version = rd_u32(b.data() + 4);
    r.nvar = rd_u32(b.data() + 8);
    r.ntxt = rd_u32(b.data() + 12);
    return r;
}
Bytes Ystd::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','T','D'});
    wr_u32(out, version); wr_u32(out, nvar); wr_u32(out, ntxt);
    return out;
}

// ---- YSLB ----
Yslb Yslb::parse(const Bytes& b) {
    Yslb r;
    r.version = magic_u32(b, "YSLB");
    uint32_t nlbl = rd_u32(b.data() + 8);
    size_t i = 12 + 4 * 256;    // 桶索引（docs/ystb.md §9.2）
    r.buckets.assign(b.begin() + 12, b.begin() + i);
    for (uint32_t l = 0; l < nlbl; ++l) {
        YslbLbl lbl;
        if (i >= b.size()) throw std::runtime_error("yslb: truncated");
        uint8_t nlen = b[i++];
        if (i + nlen + 12 > b.size()) throw std::runtime_error("yslb: truncated label");
        lbl.name.assign(reinterpret_cast<const char*>(b.data() + i), nlen);
        i += nlen;
        lbl.hash = rd_u32(b.data() + i);
        lbl.pos = rd_u32(b.data() + i + 4);
        lbl.iscr = rd_u16(b.data() + i + 8);
        lbl.if_level = b[i + 10];
        lbl.loop_level = b[i + 11];
        i += 12;
        r.labels.push_back(std::move(lbl));
    }
    if (i != b.size()) throw std::runtime_error("yslb: not exactly consumed");
    return r;
}
Bytes Yslb::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','L','B'});
    wr_u32(out, version); wr_u32(out, uint32_t(labels.size()));
    out.insert(out.end(), buckets.begin(), buckets.end());   // 桶索引原样保留
    for (const auto& l : labels) {
        out.push_back(uint8_t(l.name.size()));
        out.insert(out.end(), l.name.begin(), l.name.end());
        wr_u32(out, l.hash); wr_u32(out, l.pos);
        wr_u16(out, l.iscr);
        out.push_back(l.if_level); out.push_back(l.loop_level);
    }
    return out;
}

// ---- YSE ----
Yse Yse::parse(const Bytes& b) {
    Yse r;
    r.version = magic_u32(b, "YSER");
    uint32_t nerr = rd_u32(b.data() + 8);
    if (rd_u32(b.data() + 12) != 0) throw std::runtime_error("yse: nonzero pad");
    size_t i = 16;
    for (uint32_t e = 0; e < nerr; ++e) {
        YseErr err;
        if (i + 4 > b.size()) throw std::runtime_error("yse: truncated");
        err.id = rd_u32(b.data() + i); i += 4;
        err.msg = read_sz(b.data(), i, b.size());
        r.errs.push_back(std::move(err));
    }
    if (i != b.size()) throw std::runtime_error("yse: not exactly consumed");
    return r;
}
Bytes Yse::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','E','R'});
    wr_u32(out, version); wr_u32(out, uint32_t(errs.size())); wr_u32(out, 0);
    for (const auto& e : errs) { wr_u32(out, e.id); write_sz(out, e.msg); }
    return out;
}

// ---- YSCF ----
Yscf Yscf::parse(const Bytes& b) {
    Yscf r;
    r.version = magic_u32(b, "YSCF");
    size_t i = 8;
    r.pad = rd_u32(b.data() + i);
    r.compile = rd_u32(b.data() + i + 4);
    r.screen_w = rd_u32(b.data() + i + 8);
    r.screen_h = rd_u32(b.data() + i + 12);
    r.enable = rd_u32(b.data() + i + 16);
    i += 20;
    std::memcpy(r.image_slots, b.data() + i, 8); i += 8;
    std::memcpy(r.sound_slots, b.data() + i, 4); i += 4;
    r.thread = rd_u32(b.data() + i);
    r.debug_mode = rd_u32(b.data() + i + 4);
    r.sound = rd_u32(b.data() + i + 8);
    r.window_resize = rd_u32(b.data() + i + 12);
    r.window_frame = rd_u32(b.data() + i + 16);
    r.fp_dev = rd_u32(b.data() + i + 20);
    r.fp_debug = rd_u32(b.data() + i + 24);
    r.fp_release = rd_u32(b.data() + i + 28);
    r.pad2 = rd_u32(b.data() + i + 32);
    i += 36;
    uint16_t clen = rd_u16(b.data() + i); i += 2;
    if (i + clen > b.size()) throw std::runtime_error("yscf: truncated caption");
    r.caption.assign(reinterpret_cast<const char*>(b.data() + i), clen);
    i += clen;
    if (i != b.size()) throw std::runtime_error("yscf: not exactly consumed");
    return r;
}
Bytes Yscf::serialize() const {
    Bytes out;
    out.insert(out.end(), {'Y','S','C','F'});
    wr_u32(out, version);
    wr_u32(out, pad); wr_u32(out, compile);
    wr_u32(out, screen_w); wr_u32(out, screen_h); wr_u32(out, enable);
    out.insert(out.end(), image_slots, image_slots + 8);
    out.insert(out.end(), sound_slots, sound_slots + 4);
    wr_u32(out, thread); wr_u32(out, debug_mode); wr_u32(out, sound);
    wr_u32(out, window_resize); wr_u32(out, window_frame);
    wr_u32(out, fp_dev); wr_u32(out, fp_debug); wr_u32(out, fp_release);
    wr_u32(out, pad2);
    wr_u16(out, uint16_t(caption.size()));
    out.insert(out.end(), caption.begin(), caption.end());
    return out;
}

} // namespace ynx::meta
