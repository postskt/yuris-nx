// ystb.hpp — YSTB 字节码解析/重序列化/反汇编
// 规格: docs/ystb.md（冻结于 docs/frozen-spec.md §1）
// 密钥装载约定: C++ 侧不做密钥猜测，只从 config.json 读（tools/extract_key.py 负责提取）
#pragma once
#include "../util.hpp"

namespace ynx::ystb {

// ---- 命令映射（由 YSCM 装载；仅解析层需要的结构化命令名） ----
struct CommandMap {
    int returncode = -1, word = -1, if_ = -1, else_ = -1, loop = -1;
    bool loaded = false;
    // 从 YSCM 命令名表建立（name -> index）
    static CommandMap from_names(const std::vector<std::string>& names);
};

// ---- 表达式 VM 指令（29 操作码, docs/ystb.md §7.2） ----
enum class Op : uint8_t {
    // push 立即数
    I8 = 0x42, I16 = 0x57, I32 = 0x49, I64 = 0x4C, F64 = 0x46, STR = 0x4D,
    // 变量引用
    VAR = 0x48, ARR = 0x76, IDXBEG = 0x56, IDXEND = 0x29,
    // 运算（len=0）
    NE = 0x21, MOD = 0x25, LAND = 0x26, MUL = 0x2A, ADD = 0x2B, NOP = 0x2C,
    SUB = 0x2D, DIV = 0x2F, LT = 0x3C, EQ = 0x3D, GT = 0x3E, BAND = 0x41,
    BOR = 0x4F, NEG = 0x52, LE = 0x53, GE = 0x5A, BXOR = 0x5E,
    TOI = 0x69, TOS = 0x73, LOR = 0x7C,
};

struct ExprIns {
    Op op;
    int64_t imm = 0;               // I8/I16/I32/I64
    uint64_t f64bits = 0;          // F64 原始 LE 8 字节（避免浮点规范化）
    uint8_t tyq = 0;               // VAR/ARR/IDXBEG 类型限定符
    uint16_t idx = 0;              // 变量编号
    Bytes raw;                     // STR 字节串（含引号）或 IDXEND 占位字节
};

// ---- 参数 kind（docs/ystb.md §6 特判） ----
enum class ArgKind { Expr, Word, Link, Value };

struct Arg {
    uint16_t id = 0;
    uint8_t typ = 0, aop = 0;
    uint32_t size = 0, offset = 0;     // expr 区间 / Link 目标 / Value 值（原始字段）
    ArgKind kind = ArgKind::Expr;
    std::vector<ExprIns> expr;         // kind==Expr
    Bytes word;                        // kind==Word（原文文本字节）
};

struct Cmd {
    uint8_t code = 0;
    uint8_t narg = 0;
    uint16_t npar = 0;
    uint32_t line = 0;                 // 来自行号表
    std::vector<Arg> args;
    enum class Search : uint8_t { None, ParamEqual, StringEqual, IntegerEqual, IntegerEqualAnd,
                                  PreviousEqual, PreviousGreater, DormantEffect, EmptyChord, VisibilityLoop, AlphaClear, SpriteEnd,
                                  Prefix, SpriteDefinition, StringColumns, EffectRows, EffectRowsWithCursor };
    Search vm_search = Search::None;
    uint32_t vm_condition_plan = 0;
};

struct Ystb {
    uint32_t version = 0;
    bool encrypted = true;
    bool old_format = false;           // v<300；骨架版判定后拒析（docs/ystb.md §1）
    uint32_t key = 0;                  // 来自 config.json
    std::vector<Cmd> cmds;
};

// ---- 解析（仅新格式；旧格式抛异常） ----
Ystb parse(const Bytes& raw, uint32_t key, bool encrypted, const CommandMap& cmap);

// ---- 重序列化 + 再加密（解析层 roundtrip 基准, frozen-spec.md §2） ----
Bytes serialize(const Ystb& y);

// ---- 反汇编（规范格式见 docs/disasm-format.md，与 tools/ybn_diff.py --disasm 逐字节一致） ----
std::string disasm(const Ystb& y, const std::string& name,
                   const std::vector<std::string>& cmd_names);

// ---- 格式判定（新旧；不完整文件抛异常） ----
enum class Format { New, Old, Unknown };
Format detect(const Bytes& raw);

// ---- 只读访问器（供 VM 求值复用；不改对外接口） ----
// 把表达式字节段解码为指令序列（docs/ystb.md §7）
std::vector<ExprIns> decode_expr(const uint8_t* p, size_t n);
// STR token 的字符串内容：去引号 + 反转义 \\ \n \t（yuri.md:1031）
std::string str_token_value(const Bytes& raw);
// 单条表达式指令的反汇编 token（docs/disasm-format.md）
std::string expr_token(const ExprIns& e);
// token 列表（空格连接）
std::string expr_tokens(const std::vector<ExprIns>& ins);

} // namespace ynx::ystb
