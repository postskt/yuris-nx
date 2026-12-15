// meta.hpp — YSCM/YSTL/YSVR/YSTD/YSLB/YSE/YSCF 内存结构与重序列化
// 规格: docs/ystb.md §9（冻结）；roundtrip 逐字节为验收项（frozen-spec.md §1）
#pragma once
#include "../util.hpp"

namespace ynx::meta {

// YSCM（ysc.ybn）——命令定义表
struct YscmArg { std::string name; uint8_t typ = 0, unk = 0; };
struct YscmCmd { std::string name; std::vector<YscmArg> args; };
struct Yscm {
    uint32_t version = 0;
    std::vector<YscmCmd> cmds;
    std::vector<std::string> errors;   // 恰 37 条
    Bytes tail256;
    static Yscm parse(const Bytes& b);
    Bytes serialize() const;
};

// YSTL（yst_list.ybn）——脚本清单（ntext 仅 v>=474, ystl.py:8 VScrNew）
struct YstlScr { uint32_t iscr = 0; std::string path; uint64_t time = 0;
                 int32_t nvar = 0, nlbl = 0, ntxt = 0; };
struct Ystl {
    uint32_t version = 0;
    std::vector<YstlScr> scrs;
    bool has_ntext = true;             // v>=474
    static Ystl parse(const Bytes& b);
    Bytes serialize() const;
};

// YSVR（ysv.ybn）——变量表（scope_ex 仅 v>=481, ysvr.py:7）
struct YsvrVar {
    uint8_t scope = 0, scope_ex = 0;
    uint16_t iscr = 0, ivar = 0;
    uint8_t typ = 0, ndim = 0;
    std::vector<uint32_t> dims;
    Bytes init_raw;                    // typ1/2: 8B 原始；typ3: u16 长度+表达式字节；typ0: 空
};
struct Ysvr {
    uint32_t version = 0;
    std::vector<YsvrVar> vars;
    bool has_scope_ex = true;          // v>=481
    static Ysvr parse(const Bytes& b);
    Bytes serialize() const;
};

// YSTD（yst.ybn）——全局计数
struct Ystd { uint32_t version = 0, nvar = 0, ntxt = 0;
              static Ystd parse(const Bytes& b); Bytes serialize() const; };

// YSLB（ysl.ybn）——标签表
struct YslbLbl { std::string name; uint32_t hash = 0, pos = 0; uint16_t iscr = 0;
                 uint8_t if_level = 0, loop_level = 0; };
struct Yslb {
    uint32_t version = 0;
    std::vector<YslbLbl> labels;
    Bytes buckets;                     // 256×u32 前缀和桶索引（原样保留, yslb.py:42,59-64）
    static Yslb parse(const Bytes& b);
    Bytes serialize() const;
};

// YSE（yse.ybn）——错误消息
struct YseErr { uint32_t id = 0; std::string msg; };
struct Yse {
    uint32_t version = 0;
    std::vector<YseErr> errs;
    static Yse parse(const Bytes& b);
    Bytes serialize() const;
};

// YSCF（yscfg.ybn）——引擎配置（yuri.md:642-665；magic 为 4 字节 'YSCF'，已实测）
struct Yscf {
    uint32_t version = 0, pad = 0, compile = 0, screen_w = 0, screen_h = 0, enable = 0;
    uint8_t image_slots[8] = {0};
    uint8_t sound_slots[4] = {0};
    uint32_t thread = 0, debug_mode = 0, sound = 0, window_resize = 0, window_frame = 0;
    uint32_t fp_dev = 0, fp_debug = 0, fp_release = 0, pad2 = 0;
    std::string caption;
    static Yscf parse(const Bytes& b);
    Bytes serialize() const;
};

} // namespace ynx::meta
