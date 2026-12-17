#include <tuple>
#include <charconv>
// vm.cpp — YSTB 脚本 VM 实现（headless, YSCM 表驱动, 帧步进多任务模型）
// 控制流语义依据 docs/ystb.md §5；任务模型依据 YU-RIS 官方手册 basic/task.html；
// 参数槽实证见 docs/vm-coverage.md
#include "vm.hpp"
#include "yssd.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#endif

namespace {
// 文件存在性/大小（fill11 FILEINFO）: 不用 std::filesystem——MinGW libstdc++ 把窄路径
// 按 UTF-8 转宽，而本进程 argv 为 ACP/CP932 字节（日文游戏目录）→ 抛
// "Cannot convert character sequence"（实测 step 884017）。Win32 走 CP_ACP 显式转换。
bool stat_regular_file(const std::string& p, int64_t& size) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_ACP, 0, p.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(size_t(wlen), L'\0');
    MultiByteToWideChar(CP_ACP, 0, p.c_str(), -1, &w[0], wlen);
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &d)) return false;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    size = (int64_t(d.nFileSizeHigh) << 32) | int64_t(d.nFileSizeLow);
    return true;
#else
    struct stat st;
    if (::stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    size = int64_t(st.st_size);
    return true;
#endif
}

size_t cp932_width(std::string_view text, size_t pos) {
    const auto ch = uint8_t(text[pos]);
    const bool lead = (ch >= 0x81 && ch <= 0x9f) || (ch >= 0xe0 && ch <= 0xfc);
    return lead && pos + 1 < text.size() ? 2 : 1;
}


// Bytecode strings and YSSD string arrays use CP932. VARACT counts characters
// within those bytes on every platform, including multibyte history text.
std::string cp932_substr(const std::string& text, int64_t pos, int64_t len) {
    size_t start = 0;
    while (pos > 1 && start < text.size()) {
        start += cp932_width(text, start);
        --pos;
    }
    if (len <= 0) return text.substr(start);
    size_t end = start;
    while (len-- > 0 && end < text.size()) end += cp932_width(text, end);
    return text.substr(start, end - start);
}
}  // namespace

namespace ynx::vm {

// ---- Value 转换 ----
int64_t Value::as_int() const {
    switch (typ) {
        case 1: return i;
        case 2: return static_cast<int64_t>(f);
        case 3: return std::strtoll(s.c_str(), nullptr, 10);
        default: return 0;
    }
}
double Value::as_flt() const {
    switch (typ) {
        case 1: return static_cast<double>(i);
        case 2: return f;
        case 3: return std::strtod(s.c_str(), nullptr);
        default: return 0;
    }
}
std::string Value::as_str() const {
    switch (typ) {
        case 1: return std::to_string(i);
        case 2: { char buf[64]; std::snprintf(buf, sizeof buf, "%g", f); return buf; }
        case 3: return s;
        default: return "";
    }
}
bool Value::truthy() const {
    switch (typ) { case 1: return i != 0; case 2: return f != 0; case 3: return !s.empty(); default: return false; }
}

// ---- VarTable ----
void VarTable::register_slot(uint16_t ivar, uint8_t typ, std::vector<uint32_t> dims, bool sys) {
    changed(ivar);
    Slot& s = slots_[ivar];
    s.decl_typ = typ; s.dims = std::move(dims); s.is_sys = sys;
    size_t n = 1;
    for (uint32_t d : s.dims) n *= d;
    store_[ivar].assign(n ? n : 1, Value());
}
void VarTable::set_init(uint16_t ivar, const Value& v) {
    changed(ivar);
    auto it = store_.find(ivar);
    if (it == store_.end()) return;
    for (auto& e : it->second) e = v;
}
void VarTable::set_elem(uint16_t ivar, int64_t flat, const Value& v) {
    std::vector<Value>* vecp = const_cast<std::vector<Value>*>(store_cache_[ivar]);
    if (!vecp) {
        auto it = store_.find(ivar);
        if (it == store_.end()) {
            vecp = &store_[ivar];
            vecp->assign(1, Value());
        } else vecp = &it->second;
        store_cache_[ivar] = vecp;
    }
    auto& vec = *vecp;
    if (flat < 0 && vec.size() != 1) return;
    const size_t index = flat < 0 ? 0 : size_t(flat);
    if (index < vec.size()) {
        auto& old = vec[index];
        if (flat >= 0) ++total_sets;
        if (old.typ == 1 && v.typ == 1) {
            if (old.i != v.i) { old.i = v.i; changed(ivar); }
        } else if (old.typ != 3 || v.typ != 3 || old.s != v.s) {
            old = v;
            changed(ivar);
        }
        return;
    }
    changed(ivar);
    if (size_t(flat) >= vec.size()) {
        // 越界写探针: 引擎不会写声明维度之外——此事件 = 索引计算异常（VM 侧裁定证据）。
        // 例外: flat == 声明维度积 = 动态区首个追加槽（PUSH/DIMSIZE 合法语义,
        // fill8: VARACT[PUSH] 追加 + yuri.md 0-based 动态数组）。
        const Slot* sl = slot_of(ivar);
        size_t decl = 1;
        if (sl) for (uint32_t d : sl->dims) decl *= d;
        if (!sl || flat != int64_t(decl))
            std::fprintf(stderr, "[oob] var[%u] write flat=%lld declared=%zu\n",
                         unsigned(ivar), static_cast<long long>(flat), decl);
        if (size_t(flat) > 10000000) {          // 防爆炸: 巨大索引钳制到声明维度的 2 倍
            size_t cap = decl * 2 + 16;
            vec.resize(cap);
            vec[cap - 1] = v;
            ++total_sets;
            return;
        }
        vec.resize(size_t(flat) + 1);
    }
    vec[size_t(flat)] = v;
    ++total_sets;
}
int64_t VarTable::arr_floor(uint16_t ivar) {
    const Slot* s = slot_of(ivar);
    if (!s || s->dims.empty()) return 1;
    int64_t n = 1;
    for (uint32_t d : s->dims) n *= d;
    return n;
}
int64_t VarTable::live1(uint16_t ivar) {
    auto it = live1_.find(ivar);
    if (it != live1_.end()) return it->second;
    // Declared arrays start with their declared element count.
    int64_t init = arr_floor(ivar);
    live1_[ivar] = init;
    return init;
}
void VarTable::grow1(uint16_t ivar, int64_t n) {
    changed(ivar);
    int64_t v = live1(ivar) + (n > 0 ? n : 1);
    live1_[ivar] = v;
    // 物理存储按需扩容（写路径 set_elem 也会扩, 这里保证 live1 区间可读）
    auto& vec = store_[ivar];
    if (int64_t(vec.size()) < v) vec.resize(size_t(v));
}
void VarTable::insert1(uint16_t ivar, int64_t idx) {
    changed(ivar);
    auto& vec = store_[ivar];
    const auto len = std::max(live1(ivar), int64_t(vec.size()));
    if (idx < 0 || idx > len) return;
    if (int64_t(vec.size()) < len) vec.resize(size_t(len));
    vec.insert(vec.begin() + idx, Value());
    live1_[ivar] = len + 1;
}
void VarTable::shrink1(uint16_t ivar) {
    int64_t floor = arr_floor(ivar);   // 声明数组: POP/INIT 不能缩过声明区
    int64_t v = live1(ivar) - 1;
    live1_[ivar] = v < floor ? floor : v;
}
// fill13: VARACT[POP=<index>] = 删除指定下标的元素并前移（YU-RIS 手册: 配列の
// 指定位置を削除）。es.BT.POP.NO.SET（0:2180）用它对全部按钮列做"槽位压实"——
// 曾误实现为弹尾（shrink1），销毁的按钮行残留在活表（1219/1248/1302 未随位移），
// 造成 S.RETURN 之后按钮被再次派发（T35 根因）。二维列（1252 等）由脚本自身的
// 位移循环处理，不走本路径。
void VarTable::erase1(uint16_t ivar, int64_t idx) {
    changed(ivar);
    // 边界按"物理长度"而非 live1：按钮列多声明为 [401] 等小容量（[oob] 日志实证
    // var[1251] declared=401），脚本动态用到的 slot 可达 1384——live1 停在声明下限，
    // 用 live1 判定会把 401 以上的槽误判越界（退化成弹尾=原 bug）。
    auto it = store_.find(ivar);
    size_t phys = it == store_.end() ? 0 : it->second.size();
    if (idx < 0) idx = 0;
    if (size_t(idx) >= phys) { shrink1(ivar); return; }   // 真越界: 按弹尾退化（防御）
    it->second.erase(it->second.begin() + idx);
    int64_t v = live1(ivar) - 1;
    int64_t floor = arr_floor(ivar);
    live1_[ivar] = v < floor ? floor : v;
}

void VarTable::prepend_row(uint16_t ivar, size_t width, size_t rows) {
    auto& values = store_[ivar];
    store_cache_[ivar] = &values;
    const size_t count = width * rows;
    if (values.size() < count) values.resize(count);
    std::move_backward(values.begin(), values.begin() + count - width, values.begin() + count);
    std::fill_n(values.begin(), width, Value{});
    changed(ivar);
}

void VarTable::copy_prefix(uint16_t ivar, size_t count, Value* out) const {
    auto values = store_cache_[ivar];
    if (!values) {
        auto it = store_.find(ivar);
        if (it != store_.end()) store_cache_[ivar] = values = &it->second;
    }
    const size_t used = values ? std::min(count, values->size()) : 0;
    if (used) std::copy_n(values->begin(), used, out);
    if (used < count) std::fill(out + used, out + count, Value{});
}

void VarTable::restore_prefix(uint16_t ivar, const Value* src, size_t count) {
    changed(ivar);
    auto& values = store_[ivar];
    store_cache_[ivar] = &values;
    if (values.size() < count) values.resize(count);
    std::copy_n(src, count, values.begin());
    total_sets += count;
}

const Value* VarTable::value_at(uint16_t ivar, int64_t flat) const {
    auto values = store_cache_[ivar];
    if (!values) {
        auto it = store_.find(ivar);
        if (it == store_.end()) return nullptr;
        store_cache_[ivar] = values = &it->second;
    }
    const size_t index = flat < 0 ? 0 : size_t(flat);
    return index < values->size() ? &(*values)[index] : nullptr;
}

Value VarTable::get(uint16_t ivar, int64_t flat) const {
    const auto* value = value_at(ivar, flat);
    return value ? *value : Value::None();
}

const std::string* VarTable::get_str_ref(uint16_t ivar, int64_t flat) const {
    const std::vector<Value>* vecp = store_cache_[ivar];
    if (!vecp) {
        auto it = store_.find(ivar);
        if (it == store_.end()) return nullptr;
        vecp = &it->second;
        store_cache_[ivar] = vecp;
    }
    if (vecp->empty()) return nullptr;
    const Value* vp = nullptr;
    if (flat < 0) vp = &(*vecp)[0];
    else if (size_t(flat) < vecp->size()) vp = &(*vecp)[size_t(flat)];
    else return nullptr;
    return vp->typ == 3 ? &vp->s : nullptr;
}

const VarTable::Slot* VarTable::slot_of(uint16_t ivar) const {
    const Slot* s = slot_cache_[ivar];
    if (s) return s;
    auto it = slots_.find(ivar);
    if (it == slots_.end()) return nullptr;
    slot_cache_[ivar] = &it->second;
    return &it->second;
}

// ---- 假输入提供者（相位序列: 静默 hold 帧 → 按下 press 帧 → 释放） ----
// _MOUSE_L ※1 语义（官方手册 svariable.html ※1 + YSCD 命名）:
//   按下=正帧数递增（1,2,3...）, 释放=负帧数递减（-1,-2,...）; 跨零 = 按下边沿。
//   es.BT.MOUSECHECK 0:2376 以 _MOUSE_L==1 判"按下首帧"→ 触发按钮点击链。
void FakeInputProvider::poll(uint64_t frame, InputState& io) {
    (void)frame;
    if (phase_left_ == 0) {
        if (phase_ == Idle) { phase_ = Press; phase_left_ = press_frames; }
        else { phase_ = Idle; phase_left_ = hold_frames; }
    }
    --phase_left_;
    // ※1 语义: 按下=正帧数递增, 释放=负帧数递减（跨零=按下边沿）
    if (phase_ == Press) io.mouse_l = io.mouse_l < 0 ? 1 : io.mouse_l + 1;
    else io.mouse_l = io.mouse_l > 0 ? -1 : io.mouse_l - 1;
    io.os_time[1] = int64_t(frame);   // _OS_TIME[1] 毫秒时钟（BT 差分计时用）
}

// ---- 构造 ----
Vm::Vm(const meta::Yscm& yscm, const meta::Ysvr& ysvr, const meta::Ystl& ystl,
       const meta::Yslb& yslb)
    : yscm_(yscm), ysvr_(ysvr), ystl_(ystl), yslb_(yslb) {
    for (const auto& s : ystl_.scrs) script_path_[s.iscr] = s.path;
    for (const auto& v : ysvr_.vars) {
        bool sys = v.ivar < 1000;
        vars_.register_slot(v.ivar, v.typ, v.dims, sys);
        try {
            switch (v.typ) {
                case 1:
                    if (v.init_raw.size() >= 8) vars_.set_init(v.ivar, Value::Int(rd_i64(v.init_raw.data())));
                    break;
                case 2:
                    if (v.init_raw.size() >= 8) {
                        uint64_t bits = rd_u64(v.init_raw.data());
                        double d; std::memcpy(&d, &bits, 8);
                        vars_.set_init(v.ivar, Value::Flt(d));
                    }
                    break;
                case 3:
                    if (v.init_raw.size() >= 3) {
                        auto ins = ystb::decode_expr(v.init_raw.data() + 2, v.init_raw.size() - 2);
                        EvalCtx ctx;
                        vars_.set_init(v.ivar, Value::Str(eval(ins, ctx).as_str()));
                    } else vars_.set_init(v.ivar, Value::Str(""));
                    break;
                default: break;
            }
        } catch (const std::exception& e) {
            last_error_ = std::string("ysvr init ivar ") + std::to_string(v.ivar) + ": " + e.what();
        }
    }
    detect_param_slots();
    bind_handlers();
    // _INP 键位码: 引擎原生层播种 _CODE_*（YSCD 494 系统变量 415..542 = 键名→键码表；
    // es._strtocode 73:479 实证）。YSVR 初值全 0（本作），故由我们按 Windows VK 语义
    // 播种（鼠标键用 256..260 独取值），并用 1144[0/16/32/48]=1/2/4/8 作为加键乘数
    // （es.BT.KEY.SET 0:1010 打包 / es.BT.KEYCHECK 0:2306 解包实证）。
    auto seed_code = [&](uint16_t ivar, int64_t code) {
        if (vars_.has(ivar)) vars_.set_elem(ivar, -1, Value::Int(code));
    };
    for (int i = 0; i < 26; ++i) seed_code(uint16_t(435 + i), 65 + i);     // A..Z
    for (int i = 0; i < 10; ++i) seed_code(uint16_t(461 + i), 48 + i);     // 0..9
    for (int i = 0; i < 24; ++i) seed_code(uint16_t(471 + i), 112 + i);    // F1..F24
    for (int i = 0; i < 10; ++i) seed_code(uint16_t(495 + i), 96 + i);     // NUM0..9
    seed_code(415, 256); seed_code(419, 257); seed_code(423, 258);          // MOUSE_L/R/M
    seed_code(427, 259); seed_code(431, 260);                               // MOUSE_U/D（滚轮）
    seed_code(505, 107); seed_code(506, 109); seed_code(507, 106);          // NUMADD/SUB/MUL
    seed_code(508, 111); seed_code(509, 110);                               // NUMDIV/DEC
    seed_code(510, 8);   seed_code(511, 9);   seed_code(512, 13);           // BS/TAB/ENTER
    seed_code(513, 32);  seed_code(514, 16);  seed_code(515, 17);           // SPACE/SHIFT/CTRL
    seed_code(516, 18);                                                     // ALT
    seed_code(517, 37);  seed_code(518, 39);  seed_code(519, 38); seed_code(520, 40); // LEFT/RIGHT/UP/DOWN
    seed_code(521, 45);  seed_code(522, 46);  seed_code(523, 47);           // INSERT/DELETE/HELP
    seed_code(524, 145); seed_code(525, 144);                               // SCROLL/NUMLOCK
    seed_code(526, 27);  seed_code(527, 33);  seed_code(528, 34);           // ESC/PAGEUP/PAGEDOWN
    seed_code(529, 36);  seed_code(530, 35);                                // HOME/END
    seed_code(531, 189); seed_code(532, 192); seed_code(533, 255);          // HYPHEN/CIRCUMFLEX/YEN
    seed_code(534, 249); seed_code(535, 219); seed_code(536, 186);          // AT/LEFTBRACKET/SEMICOLON
    seed_code(537, 187); seed_code(538, 221); seed_code(539, 188);          // COLON/RIGHTBRACKET/COMMA
    seed_code(540, 190); seed_code(541, 191); seed_code(542, 226);          // PERIOD/SLASH/BACKSLASH
    if (vars_.has(1144)) {
        // 1144 双重身份：0..62 = 存档槽锁定位图（1<<slot, es.SL.LOCK.REF 19:1302 位运算）；
        // (k-1)*16 = KEY.SET 64 位键包的 16 位段除子（1, 2^16, 2^32, 2^48）。
        // 统一播种 1<<i（i=0..62）即同时满足两者（曾误播 1,2,4,8 → 复合键/槽位图全错）。
        for (int i = 0; i < 63; ++i) vars_.set_elem(1144, i, Value::Int(int64_t(1) << i));
    }
    key_code_enter_ = 13; key_code_space_ = 32; key_code_shift_ = 16; key_code_ctrl_ = 17;
    std::fprintf(stderr, "[vm] key codes enter/space/shift/ctrl = %lld/%lld/%lld/%lld; slots 244=%d 512=%d\n",
                 (long long)key_code_enter_, (long long)key_code_space_,
                 (long long)key_code_shift_, (long long)key_code_ctrl_,
                 (int)vars_.has(244), (int)vars_.has(512));
}

void Vm::seed_engine_env(int screen_w, int screen_h, int debug_mode) {
    screen_w_ = screen_w;
    screen_h_ = screen_h;
    auto setif = [&](uint16_t ivar, int64_t v) {
        if (vars_.has(ivar)) vars_.set_elem(ivar, -1, Value::Int(v));
    };
    setif(4, 1);              // _OS_SOUND: 声音输出可用（headless 桩即"可用"）
    setif(9, 0);              // _MEDIA_READONLY: 非 read-only 介质
    setif(11, debug_mode);    // _DEBUGMODE（YSCF.debug_mode）
    // _SAVE_PATH(105)/_SAVE_PATH_TYPE(112)（fill11）：语料 script 10:1 取 105 作存档目录
    // 前缀（1135），script 12 以 FILEINFO[FILE=1135+"kidoku.sd"] 探测——曾未播种（空串）
    // → 探测路径落到根目录，后续 FILEINFO 恒 1 又把空存档板判成"有数据"。
    // 桌面默认=exe 同级 save 子目录（本作真机备份 save/ 实测 kidoku.sd 等在此）。
    if (vars_.has(105)) vars_.set_elem(105, -1, Value::Str("save/"));
    setif(112, 0);            // _SAVE_PATH_TYPE: 0=相对 exe 目录
    setif(113, 2);            // _DXMODE: Direct3D 可用档
    setif(114, 32);           // _SCREEN_COLOR: 32bit 色（SYSTEMStartCheck 门槛 >8）
    setif(115, screen_w);     // _SCREEN_SIZE_X
    setif(116, screen_h);     // _SCREEN_SIZE_Y
}

void Vm::detect_param_slots() {
    // 参数槽定位（官方 SDK 系统变量表 YSCD 494 实名, repos/yuri/YSCom/494.ycd）:
    //   @_PINT(53)/@_PFLT(54)/@_PSTR(55) — GOSUB 参数入槽
    //   @_RINT(60)/@_RFLT(61)/@_RSTR(62) — RETURN 返回值槽（此前误取 56=_PFLG → 全部
    //     es._label.info.exist 存在性检查失效 → boot 走错分支, 2026-11-18 轨迹实证）
    // 数据驱动规则: 按 ivar 升序的 (INT[17],FLT[17],STR[17]) 连续三元组——第一组=P 槽,
    // 第二组=R 槽（YSCD 顺序: P 块 53-55, FLG 56-59, R 块 60-62, T 块 67-69）。
    std::vector<uint16_t> i17, f17, t17;
    for (const auto& v : ysvr_.vars) {
        if (v.ivar >= 1000) continue;
        if (v.dims.size() == 1 && v.dims[0] == 17) {
            if (v.typ == 1) i17.push_back(v.ivar);
            else if (v.typ == 2) f17.push_back(v.ivar);
            else if (v.typ == 3) t17.push_back(v.ivar);
        }
    }
    auto has = [&](const std::vector<uint16_t>& v, uint16_t x) -> bool {
        return std::find(v.begin(), v.end(), x) != v.end();
    };
    // 枚举 (INT[17], INT[17]+1, INT[17]+2) 三元组起点: YSCD 顺序 = P(53-55), FLG(56-59),
    // R(60-62), T(67-69) —— 只有 P 与 R 是 (INT,FLT,STR) 连续组。
    std::vector<uint16_t> triples;
    for (uint16_t b : i17)
        if (has(f17, uint16_t(b + 1)) && has(t17, uint16_t(b + 2)))
            triples.push_back(b);
    if (triples.size() >= 2) {
        auto pick = [&](std::vector<uint16_t>& v, uint16_t x) -> uint16_t {
            for (uint16_t y : v) if (y == x || y == uint16_t(x + 1) || y == uint16_t(x + 2))
                return y;
            return 0;
        };
        uint16_t p = triples[0], r = triples[1];
        slots_.pint = p; slots_.pflt = pick(f17, p); slots_.pstr = pick(t17, p);
        if (p + 3 < r && has(i17, p + 3)) slots_.pflg = p + 3;
        slots_.rint = r; slots_.rflt = pick(f17, r); slots_.rstr = pick(t17, r);
        slots_.valid = true;
    }
}

void Vm::bind_handlers() {
    handlers_["IF"] = &Vm::h_if;
    handlers_["ELSE"] = &Vm::h_else;
    handlers_["IFEND"] = &Vm::h_ifend;
    handlers_["IFBREAK"] = &Vm::h_ifbreak;
    handlers_["IFCONTINUE"] = &Vm::h_ifcontinue;
    handlers_["LOOP"] = &Vm::h_loop;
    handlers_["LOOPEND"] = &Vm::h_loopend;
    handlers_["LOOPBREAK"] = &Vm::h_loopbreak;
    handlers_["LOOPCONTINUE"] = &Vm::h_loopcontinue;
    handlers_["GO"] = &Vm::h_go;
    handlers_["GOSUB"] = &Vm::h_gosub;
    handlers_["RETURN"] = &Vm::h_return;
    handlers_["LET"] = &Vm::h_let;
    handlers_["WORD"] = &Vm::h_word;
    handlers_["RETURNCODE"] = &Vm::h_returncode;
    handlers_["END"] = &Vm::h_end;
    handlers_["WAIT"] = &Vm::h_wait;
    handlers_["TASK"] = &Vm::h_task;
    handlers_["TASKEND"] = &Vm::h_taskend;
    handlers_["TASKINFO"] = &Vm::h_taskinfo;
    handlers_["LABEL"] = &Vm::h_nop_cmd;
    handlers_["IFBLEND"] = &Vm::h_nop_cmd;
    handlers_["INPUT"] = &Vm::h_input;
    handlers_["FILEACT"] = &Vm::h_fileact;  // fill16/T38: 删除/复制/创建（仅 save_dir）
    handlers_["SAVE"] = &Vm::h_save;         // 填充#4: 自有格式存档（YSCD: FILE DNO SET ID IDNO G_*）
    handlers_["LOAD"] = &Vm::h_load;         // 填充#4: 读档恢复（帧首 apply_pending_load 套用）
    handlers_["VARINFO"] = &Vm::h_varinfo;
    handlers_["VARACT"] = &Vm::h_varact;
    for (const char* n : {"INT","FLT","STR","S_INT","S_FLT","S_STR",
                          "G_INT","G_FLT","G_STR","G_INT2","G_FLT2","G_STR2",
                          "G_INT3","G_FLT3","G_STR3","F_INT","F_FLT","F_STR"})
        handlers_[n] = &Vm::h_vardef;
    handlers_["CG"] = &Vm::h_cg;
    handlers_["CGEND"] = &Vm::h_cgend;
    handlers_["CGACT"] = &Vm::h_cgact;
    handlers_["FONT"] = &Vm::h_font;
    handlers_["MATH"] = &Vm::h_math;
    handlers_["MATH3D"] = &Vm::h_math3d;
    handlers_["CGINFO"] = &Vm::h_cginfo;
    handlers_["SOUND"] = &Vm::h_sound;
    handlers_["SOUNDINFO"] = &Vm::h_soundinfo;
    handlers_["TEXT"] = &Vm::h_text_attrs;
    for (const char* n : {"WINDOWINFO","FILEINFO","LABELINFO","MOVIEINFO"})
        handlers_[n] = &Vm::h_info_let;
    // 热路径: code→handler 预展开（每步一次 map<string> 查找是 O2 下第二大热点）
    handler_by_code_.resize(yscm_.cmds.size(), &Vm::h_stub);
    stats_counts_.assign(yscm_.cmds.size(), 0);
    for (size_t i = 0; i < yscm_.cmds.size(); ++i) {
        auto it = handlers_.find(yscm_.cmds[i].name);
        if (it != handlers_.end()) handler_by_code_[i] = it->second;
    }
    // fill39: 参数名 → kind 预解析（VARINFO/VARACT 等按参数名分派的命令；启动期一次）
    param_args_.resize(yscm_.cmds.size());
    for (size_t code = 0; code < handler_by_code_.size(); ++code) {
        const auto handler = handler_by_code_[code];
        if (handler != &Vm::h_gosub && handler != &Vm::h_return) continue;
        const auto& args = yscm_.cmds[code].args;
        auto& parsed = param_args_[code];
        parsed.resize(args.size());
        for (size_t i = 0; i < args.size(); ++i)
            parse_param_name(args[i].name, parsed[i].kind, parsed[i].slot);
    }
    arg_kind_.assign(yscm_.cmds.size(), {});
    for (size_t i = 0; i < yscm_.cmds.size(); ++i) {
        const auto& names = yscm_.cmds[i].args;
        auto& vec = arg_kind_[i];
        vec.resize(names.size(), uint8_t(0));
        for (size_t j = 0; j < names.size(); ++j) {
            const std::string& n = names[j].name;
            uint8_t k = 0;
            if (n == "SET") k = 1;
            else if (n == "ARR") k = 2;
            else if (n == "STR") k = 3;
            else if (n == "NO") k = 4;
            else if (n == "TYPE") k = 5;
            else if (n == "LENGTH") k = 6;
            else if (n == "STRTYPE") k = 7;
            else if (n == "DIMNUM") k = 8;
            else if (n == "SEARCH") k = 9;
            else if (n.compare(0, 3, "LET") == 0) k = 10;
            else if (n == "PUSH") k = 11;
            else if (n == "POP") k = 12;
            else if (n == "INIT") k = 13;
            else if (n == "POS") k = 14;
            else if (n == "LOWER") k = 15;
            else if (n == "LOWER2") k = 16;
            else if (n == "UPPER") k = 17;
            else if (n == "UPPER2") k = 18;
            else if (n == "COPY") k = 19;
            else if (n == "CUT") k = 20;
            else if (n.compare(0, 7, "DIMSIZE") == 0) {
                int d = n.size() > 7 ? (n[7] - '0') : 1;
                if (d < 1 || d > 8) d = 1;
                k = uint8_t(0x80 | d);
            }
            vec[j] = k;
        }
    }
}

const RunStats& Vm::stats() const {
    stats_.seen.resize(stats_counts_.size());
    for (size_t i = 0; i < stats_counts_.size(); ++i) stats_.seen[i] = stats_counts_[i];
    return stats_;
}

Vm::Handler Vm::handler_for(const ystb::Cmd& c) const {
    return c.code < handler_by_code_.size() ? handler_by_code_[c.code] : &Vm::h_stub;
}

void Vm::load_script(uint32_t iscr, ystb::Ystb y) {
    eris_dialogue_sdk_.reset();
    auto previous = scripts_.find(iscr);
    if (previous != scripts_.end())
        for (const auto& cmd : previous->second.cmds) {
            literal_calls_.erase(&cmd);
            visibility_loops_.erase(&cmd);
            alpha_clear_loops_.erase(&cmd);
            sprite_end_loops_.erase(&cmd);
            effect_scans_.erase(&cmd);
            prefix_searches_.erase(&cmd);
            sprite_definition_searches_.erase(&cmd);
        }
    scripts_[iscr] = std::move(y);
    auto& cmds = scripts_[iscr].cmds;
    using Op = ystb::Op;
    for (size_t pc = 1; pc < cmds.size(); ++pc) {
        auto& cmd = cmds[pc];
        if (handler_for(cmd) != &Vm::h_if || cmd.args.size() != 3 ||
            cmd.args[1].size != 0 || handler_for(cmds[pc-1]) != &Vm::h_loop ||
            cmds[pc-1].args.size() != 2) continue;
        const size_t end = cmds[pc-1].args[1].size;
        if (end <= pc || end >= cmds.size() || cmd.args[2].size != end - 1 ||
            handler_for(cmds[end-1]) != &Vm::h_ifend || handler_for(cmds[end]) != &Vm::h_loopend)
            continue;
        const auto& e = cmd.args[0].expr;
        auto is_integer = [](Op op) {
            return op == Op::I8 || op == Op::I16 || op == Op::I32 || op == Op::I64;
        };
        auto lc = [&](size_t i) { return e[i].op == Op::VAR && e[i].idx == 48 && e[i].tyq != 0x24; };
        auto lc_array = [&](size_t i) {
            return e[i].op == Op::IDXBEG && lc(i + 1) && e[i + 2].op == Op::IDXEND;
        };
        using Search = ystb::Cmd::Search;
        if (e.size() == 7 && e[0].op == Op::IDXBEG && e[1].op == Op::I8 &&
            e[2].op == Op::IDXEND && lc_array(3) && e[6].op == Op::EQ)
            cmd.vm_search = Search::ParamEqual;
        else if (e.size() == 5 && lc_array(0) && e[4].op == Op::EQ) {
            if (is_integer(e[3].op)) cmd.vm_search = Search::IntegerEqual;
            else if (e[3].op == Op::VAR && e[3].tyq == 0x24 && e[3].idx != 48)
                cmd.vm_search = Search::StringEqual;
        } else if (e.size() == 7 && e[0].op == Op::IDXBEG && lc(1) &&
                   e[2].op == Op::I8 && e[2].imm == 1 && e[3].op == Op::SUB &&
                   e[4].op == Op::IDXEND && is_integer(e[5].op)) {
            if (e[6].op == Op::EQ) cmd.vm_search = Search::PreviousEqual;
            else if (e[6].op == Op::GT) cmd.vm_search = Search::PreviousGreater;
        } else if (e.size() == 17 && lc_array(0) && is_integer(e[3].op) && e[4].op == Op::EQ &&
                   lc_array(5) && e[8].op == Op::VAR && e[9].op == Op::EQ &&
                   lc_array(10) && e[13].op == Op::VAR && e[14].op == Op::EQ &&
                   e[15].op == Op::LOR && e[16].op == Op::LAND) {
            cmd.vm_search = Search::IntegerEqualAnd;
        } else if (e.size() >= 15 && e.size() <= 63 && (e.size() + 1) % 8 == 0 &&
                   e.front().op == Op::VAR && e.front().tyq == 0x24 && e.front().idx != 48 &&
                   e[1].op == Op::IDXBEG && e[1].tyq == 0x24) {
            // key == names[column, _LC], optionally repeated with logical OR.
            StringColumnSearch search;
            search.key = e.front().idx;
            search.array = e[1].idx;
            for (size_t at = 0; at < e.size(); at += at == 0 ? 7 : 8) {
                if (e[at].op != Op::VAR || e[at].idx != search.key || e[at].tyq != 0x24 ||
                    e[at + 1].op != Op::IDXBEG || e[at + 1].idx != search.array ||
                    e[at + 1].tyq != 0x24 || !is_integer(e[at + 2].op) ||
                    e[at + 2].imm < 0 || e[at + 2].imm > UINT32_MAX ||
                    e[at + 3].op != Op::NOP || !lc(at + 4) ||
                    e[at + 5].op != Op::IDXEND || e[at + 6].op != Op::EQ ||
                    (at != 0 && e[at + 7].op != Op::LOR)) break;
                search.columns.push_back(uint32_t(e[at + 2].imm));
            }
            if (search.columns.size() == (e.size() + 1) / 8) {
                cmd.vm_search = Search::StringColumns;
                string_column_searches_.emplace(&cmd, std::move(search));
            }
        }
    }
    // Recognize loops that assign a slot number and mapped ID, then test
    // a refresh flag and two status values. An inactive slot only sets locals.
    for (size_t pc = 1; pc + 5 < cmds.size(); ++pc) {
        auto is = [&](size_t i, Handler h, size_t argc) {
            return handler_for(cmds[i]) == h && cmds[i].args.size() == argc;
        };
        if (!is(pc-1, &Vm::h_loop, 2) || !is(pc, &Vm::h_let, 2) ||
            !is(pc+1, &Vm::h_let, 2) || !is(pc+2, &Vm::h_if, 3) || !is(pc+5, &Vm::h_if, 3))
            continue;
        const auto end = cmds[pc-1].args[1].size;
        if (end >= cmds.size() || end <= pc + 8 || !is(end, &Vm::h_loopend, 0)) continue;
        const size_t middle = cmds[pc+5].args[2].size;
        if (middle <= pc+5 || middle+1 >= end || !is(middle+1, &Vm::h_if, 3)) continue;
        auto single_var = [](const ystb::Arg& a) {
            return a.expr.size() == 1 && a.expr[0].op == Op::VAR &&
                   a.expr[0].tyq != 0x24 && a.aop == 0;
        };
        const auto& slot = cmds[pc].args;
        const auto& lookup = cmds[pc+1].args;
        if (!single_var(slot[0]) || !single_var(slot[1]) || slot[1].expr[0].idx != 48 ||
            !single_var(lookup[0]) || !single_var(cmds[pc+2].args[0])) continue;
        const auto slot_id = slot[0].expr[0].idx;
        const auto lookup_id = lookup[0].expr[0].idx;
        const auto flag_id = cmds[pc+2].args[0].expr[0].idx;
        if (slot_id == lookup_id || slot_id == flag_id || lookup_id == flag_id ||
            slot_id == 48 || lookup_id == 48 || flag_id == 48) continue;
        auto reads_slot = [slot_id](const std::vector<ystb::ExprIns>& e) {
            return e.size() >= 3 && e[0].op == Op::IDXBEG && e[1].op == Op::VAR &&
                   e[1].idx == slot_id && e[1].tyq != 0x24 && e[2].op == Op::IDXEND;
        };
        const auto& mapping = lookup[1].expr;
        const auto& first = cmds[pc+5].args[0].expr;
        const auto& second = cmds[middle+1].args[0].expr;
        auto status_test = [&](const std::vector<ystb::ExprIns>& e) {
            return e.size() == 5 && reads_slot(e) && (e[3].op == Op::I8 || e[3].op == Op::I16)
                   && e[4].op == Op::EQ;
        };
        if (mapping.size() != 3 || !reads_slot(mapping) || !status_test(first) || !status_test(second) ||
            first[0].idx != second[0].idx) continue;
        auto closes = [&](size_t at, size_t ifend) {
            return cmds[at].args[1].size == 0 && cmds[at].args[2].size == ifend &&
                   is(ifend, &Vm::h_ifend, 0);
        };
        if (closes(pc+2, pc+4) && closes(pc+5, middle) && closes(middle+1, end-1))
            cmds[pc].vm_search = ystb::Cmd::Search::DormantEffect;
    }
    // Recognize the empty path of an eight-group shortcut scan, and button
    // visibility loops that only write A/Z and E to one layer per iteration.
    auto var = [](const ystb::ExprIns& x) { return x.op == Op::VAR && x.tyq != 0x24; };
    auto scalar = [&](const ystb::Arg& arg) { return arg.aop == 0 && arg.expr.size() == 1 && var(arg.expr[0]); };
    auto imm = [](const ystb::ExprIns& x, int64_t n) { return x.op == Op::I8 && x.imm == n; };
    auto is = [&](size_t i, Handler h, size_t argc) {
        return i < cmds.size() && handler_for(cmds[i]) == h && cmds[i].args.size() == argc;
    };
    auto sprite_slot = [&](const std::vector<ystb::ExprIns>& id) {
        return id.size() == 12 && id[0].op == Op::VAR && id[0].tyq == 0x24 &&
               imm(id[1], 1) && var(id[2]) && id[2].idx != 48 &&
               imm(id[3], 100) && id[4].op == Op::MUL && id[5].op == Op::ADD &&
               var(id[6]) && id[6].idx == 48 && id[7].op == Op::ADD &&
               imm(id[8], 1) && id[9].op == Op::SUB &&
               id[10].op == Op::TOS && id[11].op == Op::ADD;
    };
    for (size_t pc = 1; pc < cmds.size(); ++pc) {
        if (!is(pc-1, &Vm::h_loop, 2)) continue;
        const size_t end = cmds[pc-1].args[1].size;
        if (!is(end, &Vm::h_loopend, 0)) continue;
        compile_effect_scan(cmds, pc, end);
        const auto& loop_count = cmds[pc-1].args[0].expr;
        const bool slot_count = loop_count.size() == 1 && imm(loop_count[0], 100);
        if (slot_count && end > pc && end-pc <= 6 && is(pc, &Vm::h_cgend, 1)) {
            const auto& id = cmds[pc].args[0].expr;
            if (!sprite_slot(id)) continue;
            SpriteEndLoop plan{id[2].idx, {}};
            for (size_t i = pc; i != end; ++i) {
                if (!is(i, &Vm::h_cgend, 1) || !sprite_slot(cmds[i].args[0].expr) ||
                    cmds[i].args[0].expr[2].idx != plan.group)
                    break;
                plan.prefixes.push_back(cmds[i].args[0].expr[0].idx);
            }
            if (plan.prefixes.size() == end - pc) {
                cmds[pc].vm_search = ystb::Cmd::Search::SpriteEnd;
                sprite_end_loops_.emplace(&cmds[pc], std::move(plan));
            }
            continue;
        }
        if (end == pc+1 && is(pc, &Vm::h_cg, 2)) {
            auto& c = cmds[pc];
            const auto& params = yscm_.cmds[c.code].args;
            const auto& id = c.args[0].expr;
            const auto& alpha = c.args[1].expr;
            // CG[ID=prefix + (group*100 + _LC), A=0] over one sprite group.
            if (c.args[0].id < params.size() && params[c.args[0].id].name == "ID" &&
                c.args[1].id < params.size() && params[c.args[1].id].name == "A" &&
                slot_count && alpha.size() == 1 && imm(alpha[0], 0) && sprite_slot(id)) {
                c.vm_search = ystb::Cmd::Search::AlphaClear;
                alpha_clear_loops_.emplace(&c, AlphaClearLoop{id[0].idx, id[2].idx});
            }
            continue;
        }
        if (is(pc, &Vm::h_cg, 3) && end == pc+1) {
            auto& c = cmds[pc];
            const auto& params = yscm_.cmds[c.code].args;
            if (c.args[0].id >= params.size() || c.args[1].id >= params.size() || c.args[2].id >= params.size() ||
                params[c.args[0].id].name != "ID" ||
                (params[c.args[1].id].name != "A" && params[c.args[1].id].name != "Z") ||
                params[c.args[2].id].name != "E" || !scalar(c.args[1])) continue;
            const auto& name = c.args[0].expr;
            const auto& flag = c.args[2].expr;
            if (name.size() != 6 || name[0].op != Op::STR || name[1].op != Op::VAR || name[1].tyq != 0x24 ||
                name[2].op != Op::ADD || !var(name[3]) || name[3].idx != 48 ||
                name[4].op != Op::TOS || name[5].op != Op::ADD ||
                flag.size() != 3 || !var(flag[0]) || !var(flag[1]) || flag[1].idx != 48 ||
                flag[2].op != Op::EQ || flag[0].idx == 48 || c.args[1].expr[0].idx == 48) continue;
            VisibilityLoop plan;
            plan.prefix = ystb::str_token_value(name[0].raw);
            plan.name = name[1].idx;
            plan.numeric = c.args[1].expr[0].idx;
            plan.alpha = params[c.args[1].id].name == "A";
            plan.selected = flag[0].idx;
            c.vm_search = ystb::Cmd::Search::VisibilityLoop;
            visibility_loops_.emplace(&c, std::move(plan));
            continue;
        }
        const auto& count = cmds[pc-1].args[0].expr;
        if (count.size() != 1 || !imm(count[0], 8) || end <= pc+6 ||
            !is(pc, &Vm::h_let, 2) || !is(pc+1, &Vm::h_let, 2) || !is(pc+2, &Vm::h_let, 2) ||
            !is(pc+3, &Vm::h_loop, 2) || !is(end-4, &Vm::h_if, 3) || !is(end-1, &Vm::h_ifend, 0) ||
            cmds[pc+3].args[1].size != end-5 || !is(end-5, &Vm::h_loopend, 0)) continue;
        if (!scalar(cmds[pc].args[0]) || !scalar(cmds[pc].args[1]) || cmds[pc].args[1].expr[0].idx != 48)
            continue;
        auto zero = [&](size_t i) { return scalar(cmds[i].args[0]) && cmds[i].args[1].expr.size() == 1 &&
                                         imm(cmds[i].args[1].expr[0], 0); };
        if (!zero(pc+1) || !zero(pc+2)) continue;
        const auto slot = cmds[pc].args[0].expr[0].idx;
        const auto result = cmds[pc+1].args[0].expr[0].idx;
        const auto mouse = cmds[pc+2].args[0].expr[0].idx;
        const auto& keys = cmds[pc+3].args[0].expr;
        if (keys.size() != 7 || keys[0].op != Op::IDXBEG || !var(keys[1]) || keys[2].op != Op::NOP ||
            !var(keys[3]) || keys[3].idx != slot || !imm(keys[4], 1) ||
            keys[5].op != Op::SUB || keys[6].op != Op::IDXEND) continue;
        const std::set<uint16_t> ids{48, slot, result, mouse, keys[0].idx, keys[1].idx};
        if (ids.size() != 6) continue;
        const auto& guard = cmds[end-4].args;
        const auto& e = guard[0].expr;
        if (guard[1].size || guard[2].size != end-1 || e.size() != 13 ||
            !var(e[0]) || e[0].idx != result || !imm(e[1], 0) || e[2].op != Op::GT ||
            !var(e[3]) || e[3].idx != result || e[11].op != Op::EQ || e[12].op != Op::LAND)
            continue;
        bool same = true;
        for (size_t i = 0; i < keys.size(); ++i)
            same &= keys[i].op == e[i+4].op && keys[i].idx == e[i+4].idx &&
                    keys[i].tyq == e[i+4].tyq && keys[i].imm == e[i+4].imm;
        if (same) cmds[pc].vm_search = ystb::Cmd::Search::EmptyChord;
    }
    for (auto& cmd : cmds) {
        const auto handler = handler_for(cmd);
        if ((handler == &Vm::h_if || handler == &Vm::h_else) && cmd.args.size() == 3)
            compile_condition(cmd);
    }
    for (const auto& cmd : scripts_[iscr].cmds) {
        if (handler_for(cmd) != &Vm::h_gosub || cmd.args.empty()) continue;
        const auto& expr = cmd.args.front().expr;
        if (expr.size() != 1 || uint8_t(expr.front().op) != 0x4d) continue;
        if (const auto* target = find_label(ystb::str_token_value(expr.front().raw)))
            literal_calls_.emplace(&cmd, target);
    }
    if (iscr >= script_cache_.size()) script_cache_.resize(size_t(iscr) + 1, nullptr);
    script_cache_[iscr] = &scripts_[iscr];
    recognize_text_leaves(iscr, cmds);
    recognize_prefix_searches(cmds);
}

void Vm::recognize_prefix_searches(std::vector<ystb::Cmd>& cmds) {
    using Kind = ystb::ArgKind;
    using Op = ystb::Op;
    using Search = ystb::Cmd::Search;
    if (!slots_.valid) return;
    const auto* size = find_label("es._strlen");
    const auto* left = find_label("es._strleft");
    const auto* right = find_label("es._strright");
    if (!size || !left) return;
    auto indexed = [](const ystb::ExprIns* p, uint8_t qualifier, Op op, int n) {
        return p[0].op == Op::IDXBEG && p[0].tyq == qualifier && p[1].op == op &&
               (op == Op::VAR ? p[1].idx == n && p[1].tyq == 0x40 : p[1].imm == n) &&
               p[2].op == Op::IDXEND;
    };
    auto call = [&](const ystb::Cmd& c, const meta::YslbLbl* target, bool with_length) {
        if (c.args.size() != (with_length ? 3u : 2u)) return false;
        const auto literal = literal_calls_.find(&c);
        if (literal == literal_calls_.end() || literal->second != target) return false;
        const auto& params = param_args_[c.code];
        auto arg = [&](size_t i, uint8_t kind, int slot) {
            const auto& a = c.args[i];
            return a.kind == Kind::Expr && a.id < params.size() && params[a.id].kind == kind &&
                   params[a.id].slot == slot;
        };
        return arg(1, 3, 1) && (!with_length || arg(2, 1, 2));
    };
    auto branch = [&](size_t pc, size_t target) {
        const auto& c = cmds[pc];
        return handler_for(c) == &Vm::h_if && c.args.size() == 3 &&
               c.args[0].kind == Kind::Expr && c.args[1].kind == Kind::Link && !c.args[1].size &&
               c.args[2].kind == Kind::Link && c.args[2].size == target;
    };
    // Some SDKs store a numeric selector plus two string patterns. Recognize
    // the rejected path only, leaving the matching row to the interpreter.
    for (size_t pc = 1; right && pc + 9 < cmds.size(); ++pc) {
        auto& outer = cmds[pc];
        if (outer.vm_search != Search::None || handler_for(cmds[pc - 1]) != &Vm::h_loop ||
            cmds[pc - 1].args.size() != 2) continue;
        const size_t end = cmds[pc - 1].args[1].size;
        if (end <= pc + 9 || end >= cmds.size() || !branch(pc, end - 1) ||
            !branch(pc + 7, end - 2) || handler_for(cmds[end]) != &Vm::h_loopend ||
            handler_for(cmds[end - 1]) != &Vm::h_ifend ||
            handler_for(cmds[end - 2]) != &Vm::h_ifend) continue;
        const auto& number = outer.args[0].expr;
        const auto& check = cmds[pc + 7].args[0].expr;
        if (number.size() != 5 || number[0].op != Op::VAR || number[0].tyq != 0x40 ||
            !indexed(number.data() + 1, 0x40, Op::VAR, 48) || number[4].op != Op::EQ ||
            check.size() != 11 || check[10].op != Op::LAND) continue;
        SpriteDefinitionSearch plan{};
        plan.key = number[0].idx;
        plan.numbers = number[1].idx;
        bool recognized = true;
        for (size_t side = 0; side < 2 && recognized; ++side) {
            const size_t at = pc + 1 + 3 * side;
            const auto& assign = cmds[at + 2];
            if (!call(cmds[at], size, false) || !call(cmds[at + 1], side ? right : left, true) ||
                handler_for(assign) != &Vm::h_let || assign.args.size() != 2 ||
                assign.args[0].aop || assign.args[1].aop) {
                recognized = false;
                break;
            }
            const auto& name = cmds[at].args[1].expr;
            const auto& query = cmds[at + 1].args[1].expr;
            const auto& length = cmds[at + 1].args[2].expr;
            const auto& part = assign.args[0].expr;
            const auto& result = assign.args[1].expr;
            const auto* compare = check.data() + 5 * side;
            auto string_var = [](const ystb::ExprIns& ins) {
                return ins.op == Op::VAR && ins.tyq == 0x24;
            };
            if (name.size() != 3 || !indexed(name.data(), 0x24, Op::VAR, 48) ||
                query.size() != 1 || !string_var(query[0]) || (side && query[0].idx != plan.query) ||
                length.size() != 3 || !indexed(length.data(), 0x40, Op::I8, 1) ||
                length[0].idx != slots_.rint || part.size() != 1 || !string_var(part[0]) ||
                result.size() != 3 || !indexed(result.data(), 0x24, Op::I8, 1) ||
                result[0].idx != slots_.rstr || !string_var(compare[0]) ||
                compare[0].idx != part[0].idx || !indexed(compare + 1, 0x24, Op::VAR, 48) ||
                compare[1].idx != name[0].idx || compare[4].op != Op::EQ) {
                recognized = false;
                break;
            }
            plan.query = query[0].idx;
            plan.names[side] = name[0].idx;
            plan.parts[side] = part[0].idx;
        }
        if (recognized) {
            outer.vm_search = Search::SpriteDefinition;
            sprite_definition_searches_.emplace(&outer, plan);
        }
    }
    for (size_t pc = 1; pc + 5 < cmds.size(); ++pc) {
        auto& outer = cmds[pc];
        if (outer.vm_search != Search::ParamEqual) continue;
        const size_t end = cmds[pc - 1].args[1].size;
        if (end <= pc + 5 || !branch(pc, end - 1) || !branch(pc + 3, end - 2) ||
            handler_for(cmds[end - 2]) != &Vm::h_ifend ||
            !call(cmds[pc + 1], size, false) || !call(cmds[pc + 2], left, true))
            continue;
        const auto& number = outer.args[0].expr;
        const auto& name = cmds[pc + 1].args[1].expr;
        const auto& query = cmds[pc + 2].args[1].expr;
        const auto& length = cmds[pc + 2].args[2].expr;
        const auto& check = cmds[pc + 3].args[0].expr;
        if (!indexed(number.data(), 0x40, Op::I8, 2) || number[0].idx != slots_.pint ||
            !indexed(number.data() + 3, 0x40, Op::VAR, 48) ||
            name.size() != 3 || !indexed(name.data(), 0x24, Op::VAR, 48) ||
            query.size() != 1 || query[0].op != Op::VAR || query[0].tyq != 0x24 ||
            length.size() != 3 || !indexed(length.data(), 0x40, Op::I8, 1) ||
            length[0].idx != slots_.rint ||
            check.size() != 7 || !indexed(check.data(), 0x24, Op::I8, 1) ||
            check[0].idx != slots_.rstr || !indexed(check.data() + 3, 0x24, Op::VAR, 48) ||
            check[3].idx != name[0].idx || check[6].op != Op::EQ) continue;
        outer.vm_search = Search::Prefix;
        prefix_searches_.emplace(&outer, PrefixSearch{number[3].idx, name[0].idx, query[0].idx});
    }
}

void Vm::recognize_text_leaves(uint32_t iscr, const std::vector<ystb::Cmd>& cmds) {
    using Kind = ystb::ArgKind;
    using Op = ystb::Op;
    for (auto* leaf : {&text_length_, &text_left_, &text_right_}) {
        const bool slice = leaf != &text_length_;
        const bool right = leaf == &text_right_;
        const auto* label = find_label(right ? "es._strright" : slice ? "es._strleft" : "es._strlen");
        if (!label || label->iscr != iscr) continue;
        auto& recognized = *leaf;
        recognized = {};
        const size_t start = label->pos;
        const size_t count = slice ? 13 : 3;
        if (!slots_.valid || label->if_level || label->loop_level ||
            start >= cmds.size() || count > cmds.size() - start) continue;
        const auto* body = &cmds[start];
        auto is = [&](size_t i, Handler h, size_t nargs) {
            return handler_for(body[i]) == h && body[i].args.size() == nargs;
        };
        auto expr = [&](size_t cmd, size_t arg) {
            return ystb::expr_tokens(body[cmd].args[arg].expr);
        };
        bool plain = true;
        for (size_t i = 0; i < count; ++i) {
            plain &= body[i].vm_search == ystb::Cmd::Search::None;
            for (const auto& arg : body[i].args)
                plain &= !arg.aop && (arg.kind == Kind::Expr || arg.kind == Kind::Link);
        }
        if (!plain) continue;
        auto scalar = [&](size_t i, uint8_t qualifier, uint16_t& id) {
            if (!is(i, &Vm::h_vardef, 2)) return false;
            const auto& value = body[i].args[0].expr;
            if (value.size() != 1 || value[0].op != Op::VAR || value[0].tyq != qualifier)
                return false;
            id = value[0].idx;
            return id != slots_.pint && id != slots_.pstr && id != slots_.pflt &&
                   id != slots_.rint && id != slots_.rstr && id != slots_.rflt;
        };
        auto param = [](const char* qualifier, uint16_t id, int slot) {
            return "IDXBEG(" + std::string(qualifier) + "," + std::to_string(id) +
                   ") I8(" + std::to_string(slot) + ") IDXEND(00)";
        };
        const auto text = param("24", slots_.pstr, 1);
        auto length = [&](size_t i, const std::string& dest) {
            if (!is(i, &Vm::h_varinfo, 3)) return false;
            const auto& c = body[i];
            return arg_kind(c, c.args[0]) == 6 && expr(i, 0) == "I8(1)" &&
                   arg_kind(c, c.args[1]) == 1 && expr(i, 1) == text &&
                   arg_kind(c, c.args[2]) == 10 && expr(i, 2) == dest;
        };
        auto returns = [&](size_t i, uint8_t kind, const std::string& value) {
            if (!is(i, &Vm::h_return, 1) || expr(i, 0) != value) return false;
            const auto& c = body[i];
            const auto& args = param_args_[c.code];
            return c.args[0].id < args.size() &&
                   args[c.args[0].id].kind == kind && args[c.args[0].id].slot == 1;
        };
        TextLeaf plan{};
        if (slice) {
            if (!scalar(0, 0x24, plan.result) || !scalar(1, 0x40, plan.count) ||
                !scalar(3, 0x40, plan.length) ||
                plan.result == plan.count || plan.result == plan.length || plan.count == plan.length)
                continue;
            const auto out = expr(0, 0), n = expr(1, 0), len = expr(3, 0);
            auto branch = [&](size_t i, size_t end, const std::string& condition) {
                return is(i, &Vm::h_if, 3) && expr(i, 0) == condition &&
                       body[i].args[1].kind == Kind::Link && body[i].args[1].size == 0 &&
                       body[i].args[2].kind == Kind::Link && body[i].args[2].size == start + end &&
                       is(end, &Vm::h_ifend, 0);
            };
            if (expr(0, 1) != "STR(2:2222)" || expr(1, 1) != param("40", slots_.pint, 2) ||
                expr(3, 1) != "I64(0)" || !branch(2, 11, n + " I8(0) GT") ||
                !length(4, len) || !branch(5, 10, len + " I8(0) GT") ||
                !branch(6, 8, n + " " + len + " GT") || !is(7, &Vm::h_let, 2) ||
                expr(7, 0) != n || expr(7, 1) != len || !is(9, &Vm::h_varact, 5) ||
                !returns(12, 3, out)) continue;
            const auto& copy = body[9];
            if (arg_kind(copy, copy.args[0]) != 19 || expr(9, 0) != "I8(1)" ||
                arg_kind(copy, copy.args[1]) != 1 || expr(9, 1) != text ||
                arg_kind(copy, copy.args[2]) != 10 || expr(9, 2) != out ||
                arg_kind(copy, copy.args[3]) != 14 || expr(9, 3) != (right ? len + " " + n + " SUB I8(1) ADD" : "I8(1)") ||
                arg_kind(copy, copy.args[4]) != 6 || expr(9, 4) != n) continue;
        } else {
            if (!scalar(0, 0x40, plan.length) || expr(0, 1) != "I64(0)" ||
                !length(1, expr(0, 0)) || !returns(2, 1, expr(0, 0))) continue;
        }
        plan.label = label;
        recognized = plan;
    }
}

// ---- 表达式求值 ----
Value Vm::eval(const std::vector<ystb::ExprIns>& ins, EvalCtx& ctx) {
    return eval_range(ins, 0, ins.size());
}

static inline int64_t eval_int_bin(uint8_t op, int64_t a, int64_t b) {
    switch (op) {
        case 0x2B: return a + b;
        case 0x2D: return a - b;
        case 0x2A: return a * b;
        case 0x2F: return b != 0 ? a / b : 0;
        case 0x25: return b != 0 ? a % b : 0;
        case 0x41: return a & b;
        case 0x4F: return a | b;
        case 0x5E: return a ^ b;
        case 0x3C: return a < b;
        case 0x53: return a <= b;
        case 0x3E: return a > b;
        case 0x5A: return a >= b;
        case 0x3D: return a == b;
        case 0x21: return a != b;
        case 0x26: return (a != 0 && b != 0);
        case 0x7C: return (a != 0 || b != 0);
        default: return 0;
    }
}

Value Vm::eval_range(const std::vector<ystb::ExprIns>& ins, size_t b, size_t e) {
    auto pt0 = perf_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // fill39: 常见短表达式快路径（INT 子集）：单常量/单变量/1-D 数组读/二元运算。
    // 与通用 eval 的 INT 分支逐位一致；非 INT 操作数或其它形态回退通用路径。
    // YURIS_NO_FAST=1 可关闭（语义对拍用）。
    static const bool quick_off = std::getenv("YURIS_NO_FAST") != nullptr;
    if (!quick_off) {
        // Evaluate integer-only postfix expressions without constructing string-bearing Values.
        // On any unsupported instruction the ordinary interpreter restarts with an empty stack.
        if (e - b >= 4 && e - b <= 48) {
            struct Operand { int64_t value; bool array; };
            Operand stack[48];
            size_t depth = 0;
            size_t pos = b;
            for (; pos < e; ++pos) {
                const auto& x = ins[pos];
                const auto op = uint8_t(x.op);
                if (op == 0x42 || op == 0x57 || op == 0x49 || op == 0x4C) {
                    stack[depth++] = {x.imm, false};
                } else if (op == 0x48) {
                    const auto* v = vars_.value_at(x.idx, -1);
                    if (!v || v->typ != 1 || x.tyq == 0x24) break;
                    stack[depth++] = {v->i, false};
                } else if (op == 0x56) {
                    stack[depth++] = {x.idx, true};
                } else if (op == 0x29) {
                    size_t marker = depth;
                    while (marker && !stack[marker-1].array) --marker;
                    if (!marker || marker == depth) break;
                    const auto id = uint16_t(stack[marker-1].value);
                    const auto* slot = vars_.slot_of(id);
                    int64_t flat = stack[depth-1].value;
                    if (slot && !slot->dims.empty()) {
                        flat = 0;
                        for (size_t i = 0; i < slot->dims.size(); ++i)
                            flat = flat * int64_t(slot->dims[i]) + (marker + i < depth ? stack[marker+i].value : 0);
                    }
                    const auto* v = vars_.value_at(id, flat);
                    if (!v || v->typ != 1) break;
                    depth = marker;
                    stack[marker-1] = {v->i, false};
                } else if (op == 0x2C) {
                    continue;
                } else if (op == 0x52 || op == 0x69) {
                    if (!depth || stack[depth-1].array) break;
                    if (op == 0x52) stack[depth-1].value = -stack[depth-1].value;
                } else {
                    if (depth < 2 || stack[depth-1].array || stack[depth-2].array) break;
                    switch (op) {
                        case 0x2B: case 0x2D: case 0x2A: case 0x2F: case 0x25:
                        case 0x41: case 0x4F: case 0x5E: case 0x3C: case 0x53:
                        case 0x3E: case 0x5A: case 0x3D: case 0x21: case 0x26: case 0x7C:
                            stack[depth-2].value = eval_int_bin(op, stack[depth-2].value, stack[depth-1].value);
                            --depth;
                            continue;
                        default: break;
                    }
                    break;
                }
            }
            if (pos == e && depth == 1 && !stack[0].array) return Value::Int(stack[0].value);
        }
        auto read_var = [&](const ystb::ExprIns& x) {
            Value v = vars_.get(x.idx, -1);
            if (x.tyq == 0x24 && v.typ != 3 && v.typ != 0) return Value::Str(v.as_str());
            if (x.tyq == 0x40 && v.typ == 3) return Value::Int(v.as_int());
            return v;
        };
        const size_t n = e - b;
        if (n == 1) {
            const auto& x = ins[b];
            uint8_t op = uint8_t(x.op);
            if (op == 0x42 || op == 0x57 || op == 0x49 || op == 0x4C)
                return Value::Int(x.imm);
            if (op == 0x48) return read_var(x);
            if (op == 0x4D) return Value::Str(ystb::str_token_value(x.raw));
        } else if (n == 3) {
            const auto& x0 = ins[b];
            const auto& x2 = ins[b + 2];
            if (uint8_t(x0.op) == 0x56 && uint8_t(x2.op) == 0x29) {
                const auto& xi = ins[b + 1];
                uint8_t io = uint8_t(xi.op);
                bool ok = false;
                int64_t idx = 0;
                if (io == 0x48) {
                    idx = read_var(xi).as_int();
                    ok = true;
                } else if (io == 0x42 || io == 0x57 || io == 0x49 || io == 0x4C) {
                    idx = xi.imm; ok = true;
                }
                if (ok) {
                    const auto* slot = vars_.slot_of(x0.idx);
                    if (slot)
                        for (size_t i = 1; i < slot->dims.size(); ++i)
                            idx *= int64_t(slot->dims[i]);
                    return vars_.get(x0.idx, idx);
                }
            }
            auto operand = [&](const ystb::ExprIns& x, int64_t& out) -> bool {
                uint8_t op = uint8_t(x.op);
                if (op == 0x42 || op == 0x57 || op == 0x49 || op == 0x4C) {
                    out = x.imm; return true;
                }
                if (op == 0x48) {
                    Value v = read_var(x);
                    if (v.typ != 1) return false;
                    out = v.i; return true;
                }
                return false;
            };
            int64_t a = 0, c = 0;
            if (operand(x0, a) && operand(ins[b + 1], c)) {
                uint8_t op = uint8_t(x2.op);
                switch (op) {
                    case 0x2B: case 0x2D: case 0x2A: case 0x2F: case 0x25:
                    case 0x41: case 0x4F: case 0x5E: case 0x3C: case 0x53:
                    case 0x3E: case 0x5A: case 0x3D: case 0x21: case 0x26: case 0x7C:
                        return Value::Int(eval_int_bin(op, a, c));
                    default: break;
                }
            }
        }
    }
    // 复用求值栈（每步多次 eval，每次新建 vector 是 malloc 热点; VM 单线程，成员复用安全）
    std::vector<Value>& stk = eval_stk_;
    stk.clear();
    auto pop = [&]() -> Value {
        if (stk.empty()) return Value::None();
        Value v = std::move(stk.back()); stk.pop_back(); return v;
    };
    for (size_t ii = b; ii < e; ++ii) {
        const ystb::ExprIns& e = ins[ii];
        switch (uint8_t(e.op)) {
            case 0x42: case 0x57: case 0x49: case 0x4C: stk.push_back(Value::Int(e.imm)); break;
            case 0x46: { double d; std::memcpy(&d, &e.f64bits, 8); stk.push_back(Value::Flt(d)); break; }
            case 0x4D: stk.push_back(Value::Str(ystb::str_token_value(e.raw))); break;
            case 0x48: { // VAR
                Value v = vars_.get(e.idx, -1);
                if (e.tyq == 0x24 && v.typ != 3 && v.typ != 0) v = Value::Str(v.as_str());
                if (e.tyq == 0x40 && v.typ == 3) v = Value::Int(v.as_int());
                stk.push_back(std::move(v)); break;
            }
            case 0x76: case 0x56: stk.push_back(Value::Ref(e.idx)); break;
            case 0x29: { // IDXEND
                // fill21: 复用下标栈（原每 IDXEND 一次 vector 堆分配）
                std::vector<int64_t>& idxs = idx_stk_;
                idxs.clear();
                uint16_t ivar = 0xFFFF;
                while (!stk.empty()) {
                    Value v = pop();
                    if (v.typ == 5) { ivar = v.ref_ivar; break; }
                    idxs.push_back(v.as_int());
                }
                std::reverse(idxs.begin(), idxs.end());
                int64_t flat = 0;
                const auto* sl = vars_.slot_of(ivar);
                if (sl && !sl->dims.empty()) {
                    const auto& dims = sl->dims;
                    for (size_t k = 0; k < dims.size(); ++k) {
                        int64_t di = k < idxs.size() ? idxs[k] : 0;
                        flat = flat * int64_t(dims[k]) + di;
                    }
                } else flat = idxs.empty() ? 0 : idxs.back();
                Value got = vars_.get(ivar, flat);
                stk.push_back(std::move(got));
                break;
            }
            case 0x2C: break;
            case 0x69: { Value v = pop(); stk.push_back(Value::Int(v.as_int())); break; }
            case 0x73: { Value v = pop(); stk.push_back(Value::Str(v.as_str())); break; }
            case 0x52: { Value v = pop();
                         if (v.typ == 2) stk.push_back(Value::Flt(-v.f));
                         else stk.push_back(Value::Int(-v.as_int())); break; }
            case 0x23: { Value v = pop();   // v>=300: 字符串变量编号
                         if (v.typ == 5) stk.push_back(Value::Int(v.ref_ivar));
                         else stk.push_back(Value::Str(v.as_str())); break; }
            case 0x60: { Value v = pop();   // v>=300: 数值变量编号
                         if (v.typ == 5) stk.push_back(Value::Int(v.ref_ivar));
                         else stk.push_back(Value::Int(v.as_int())); break; }
            default: {
                Value r = pop(), l = pop();
                bool fl = (l.typ == 2) || (r.typ == 2);
                bool str = (l.typ == 3) || (r.typ == 3);
                // fill21: 双方都是字符串时直接比较底层缓冲（原 as_str() 每次拷贝两侧）
                const std::string* lss = l.typ == 3 ? &l.s : nullptr;
                const std::string* rss = r.typ == 3 ? &r.s : nullptr;
                switch (uint8_t(e.op)) {
                    case 0x2B:
                        if (lss && rss) stk.push_back(Value::Str(*lss + *rss));
                        else if (str) stk.push_back(Value::Str(l.as_str() + r.as_str()));
                        else if (fl) stk.push_back(Value::Flt(l.as_flt() + r.as_flt()));
                        else stk.push_back(Value::Int(l.as_int() + r.as_int()));
                        break;
                    case 0x2D: fl ? stk.push_back(Value::Flt(l.as_flt() - r.as_flt()))
                                  : stk.push_back(Value::Int(l.as_int() - r.as_int())); break;
                    case 0x2A: fl ? stk.push_back(Value::Flt(l.as_flt() * r.as_flt()))
                                  : stk.push_back(Value::Int(l.as_int() * r.as_int())); break;
                    case 0x2F: if (fl) stk.push_back(Value::Flt(r.as_flt() != 0 ? l.as_flt() / r.as_flt() : 0));
                               else stk.push_back(Value::Int(r.as_int() != 0 ? l.as_int() / r.as_int() : 0)); break;
                    case 0x25: stk.push_back(Value::Int(r.as_int() != 0 ? l.as_int() % r.as_int() : 0)); break;
                    case 0x41: stk.push_back(Value::Int(l.as_int() & r.as_int())); break;
                    case 0x4F: stk.push_back(Value::Int(l.as_int() | r.as_int())); break;
                    case 0x5E: stk.push_back(Value::Int(l.as_int() ^ r.as_int())); break;
                    case 0x3C: stk.push_back(Value::Int(fl ? (l.as_flt() <  r.as_flt())
                                                     : (str ? (lss && rss ? *lss <  *rss : l.as_str() <  r.as_str())
                                                            : (l.as_int() <  r.as_int())))); break;
                    case 0x53: stk.push_back(Value::Int(fl ? (l.as_flt() <= r.as_flt())
                                                     : (str ? (lss && rss ? *lss <= *rss : l.as_str() <= r.as_str())
                                                            : (l.as_int() <= r.as_int())))); break;
                    case 0x3E: stk.push_back(Value::Int(fl ? (l.as_flt() >  r.as_flt())
                                                     : (str ? (lss && rss ? *lss >  *rss : l.as_str() >  r.as_str())
                                                            : (l.as_int() >  r.as_int())))); break;
                    case 0x5A: stk.push_back(Value::Int(fl ? (l.as_flt() >= r.as_flt())
                                                     : (str ? (lss && rss ? *lss >= *rss : l.as_str() >= r.as_str())
                                                            : (l.as_int() >= r.as_int())))); break;
                    case 0x3D: stk.push_back(Value::Int(str ? (lss && rss ? *lss == *rss : l.as_str() == r.as_str())
                                                     : (fl ? (l.as_flt() == r.as_flt())
                                                           : (l.as_int() == r.as_int())))); break;
                    case 0x21: stk.push_back(Value::Int(str ? (lss && rss ? *lss != *rss : l.as_str() != r.as_str())
                                                     : (fl ? (l.as_flt() != r.as_flt())
                                                           : (l.as_int() != r.as_int())))); break;
                    case 0x26: stk.push_back(Value::Int(l.truthy() && r.truthy())); break;
                    case 0x7C: stk.push_back(Value::Int(l.truthy() || r.truthy())); break;
                    // fill35: 表达式未知 op 不抛（Ryubing unwind 崩）；按空值继续。
                    default:
                        std::cerr << "[error] vm unknown expr op 0x" << std::hex
                                  << int(uint8_t(e.op)) << std::dec << "\n";
                        stk.push_back(Value::None());
                        break;
                }
                break;
            }
        }
    }
    if (perf_) {
        perf_eval_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - pt0).count());
        ++perf_eval_calls_;
    }
    return stk.empty() ? Value::None() : std::move(stk.back());
}

Vm::LRef Vm::eval_lvalue(const std::vector<ystb::ExprIns>& ins) {
    LRef r;
    if (ins.empty()) return r;
    uint8_t head = uint8_t(ins.front().op);
    if (head == 0x48 && ins.size() == 1) {
        r.ivar = ins.front().idx; r.flat = -1; r.ok = true; return r;
    }
    if (head == 0x76) {   // ARR —— 数组整体引用（VARACT/VARINFO 用）
        r.ivar = ins.front().idx; r.flat = -1; r.ok = true; r.arr = true; return r;
    }
    if (head == 0x56) {
        uint16_t ivar = ins.front().idx;
        // 下标可为任意子表达式（含嵌套数组访问, 如 var1940[var1168[0]-1]）:
        // 按 0x2C 分组、以深度 0 的 IDXEND 为数组访问结束, 逐组完整求值。
        // fill21: 直接对子区间求值（不再构造 vector<vector<ExprIns>> 每步分配）。
        // fill21: 固定小缓冲（原 vector 每步堆分配; 组内求值可能再进 IDXEND）
        int64_t idxs[8];
        int nidx = 0;
        auto push_idx = [&](int64_t v) { if (nidx < 8) idxs[nidx++] = v; };
        int depth = 0;
        size_t gstart = 1;
        bool closed = false;
        for (size_t k = 1; k < ins.size(); ++k) {
            uint8_t op = uint8_t(ins[k].op);
            if (op == 0x29 && depth == 0) {                   // 外层 IDXEND = 访问结束
                if (k > gstart) push_idx(eval_range(ins, gstart, k).as_int());
                closed = true;
                break;
            }
            if (op == 0x29) --depth;
            if (op == 0x56 || op == 0x76) ++depth;
            if (op == 0x2C && depth == 0) {
                if (k > gstart) push_idx(eval_range(ins, gstart, k).as_int());
                gstart = k + 1;
            }
        }
        if (!closed && ins.size() > gstart)
            push_idx(eval_range(ins, gstart, ins.size()).as_int());
        int64_t flat = 0;
        const auto* sl = vars_.slot_of(ivar);
        if (sl && !sl->dims.empty()) {
            const auto& dims = sl->dims;
            for (size_t k = 0; k < dims.size(); ++k) {
                int64_t di = k < size_t(nidx) ? idxs[k] : 0;
                flat = flat * int64_t(dims[k]) + di;
            }
        } else flat = nidx == 0 ? 0 : idxs[nidx - 1];
        r.ivar = ivar; r.flat = flat; r.ok = true;
    }
    return r;
}

// ---- GOSUB/RETURN 参数名 → (类型, 槽号) ----
bool Vm::parse_param_name(const std::string& n, uint8_t& kind, int& slot) {
    // fill21: 无分配解析（每 GOSUB/RETURN 每参数一次; 原 substr+atoi 有堆分配）
    auto parse = [&](const char* prefix, uint8_t k) -> bool {
        size_t pl = std::strlen(prefix);
        if (n.size() < pl || n.compare(0, pl, prefix) != 0) return false;
        size_t i = pl;
        if (i == n.size()) slot = 1;
        else {
            int v = 0;
            while (i < n.size() && n[i] >= '0' && n[i] <= '9') { v = v * 10 + (n[i] - '0'); ++i; }
            slot = v;
        }
        kind = k;
        return true;
    };
    return parse("PINT", 1) || parse("PFLT", 2) || parse("PSTR", 3)
        || parse("RINT", 1) || parse("RFLT", 2) || parse("RSTR", 3);
}

// @_P/@_R 六数组（53,54,55,60,61,62）整体保存/恢复（手册: GOSUB 嵌套每层保持）
void Vm::set_parameter_presence(uint32_t mask) {
    if (slots_.pflg == 0xFFFF) return;
    uint32_t changed = parameter_presence_ ^ mask;
    while (changed) {
        const int index = __builtin_ctz(changed);
        vars_.set_elem(slots_.pflg, index, Value::Int((mask >> index) & 1u));
        changed &= changed - 1;
    }
    parameter_presence_ = mask;
}

void Vm::save_parrays(GosubFrame& frame) {
    if (!slots_.valid) return;
    frame.parameter_presence = parameter_presence_;
    const uint16_t ids[] = {slots_.pint, slots_.pflt, slots_.pstr, slots_.rint, slots_.rflt, slots_.rstr};
    for (size_t i = 0; i < frame.params.size(); ++i) {
        const auto revision = vars_.generation(ids[i]);
        if (!current_params_[i] || param_generations_[i] != revision) {
            std::shared_ptr<ParamBlock> block;
            if (current_params_[i].use_count() == 1)
                block = std::const_pointer_cast<ParamBlock>(std::move(current_params_[i]));
            else if (spare_param_blocks_[i]) {
                block = std::const_pointer_cast<ParamBlock>(spare_param_blocks_[i]);
                spare_param_blocks_[i].reset();
            } else block = std::make_shared<ParamBlock>();
            vars_.copy_prefix(ids[i], block->size(), block->data());
            current_params_[i] = std::move(block);
            param_generations_[i] = revision;
        }
        frame.params[i] = current_params_[i];
    }
}

void Vm::restore_parrays(const GosubFrame& frame) {
    if (!slots_.valid) return;
    set_parameter_presence(frame.parameter_presence);
    const uint16_t ids[] = {slots_.pint, slots_.pflt, slots_.pstr, slots_.rint, slots_.rflt, slots_.rstr};
    for (size_t i = 0; i < frame.params.size(); ++i) {
        const auto& block = frame.params[i];
        if (!block) {
            // Serialized frames retain the original flat representation.
            const size_t start = i * 17;
            if (start >= frame.saved_parrays.size()) break;
            vars_.restore_prefix(ids[i], frame.saved_parrays.data() + start,
                                 std::min<size_t>(17, frame.saved_parrays.size() - start));
        } else if (block == current_params_[i] && vars_.generation(ids[i]) == param_generations_[i] &&
                   vars_.prefix_available(ids[i], block->size())) {
            vars_.total_sets += block->size();
        } else {
            vars_.restore_prefix(ids[i], block->data(), block->size());
            if (current_params_[i].use_count() == 1)
                spare_param_blocks_[i] = std::move(current_params_[i]);
            current_params_[i] = block;
            param_generations_[i] = vars_.generation(ids[i]);
        }
    }
}

void Vm::build_label_index() const {
    if (label_index_built_) return;
    label_index_.reserve(yslb_.labels.size() * 2);
    for (const auto& l : yslb_.labels) label_index_.emplace(l.name, &l);
    label_index_built_ = true;
}

const meta::YslbLbl* Vm::find_label(const std::string& name) const {
    build_label_index();   // fill21: O(1)（此前线性扫 2252 标签 × string 比较）
    auto it = label_index_.find(name);
    return it == label_index_.end() ? nullptr : it->second;
}

void Vm::jump_to_label(Task& t, const std::string& name, const meta::YslbLbl* resolved) {
    const meta::YslbLbl* lp = resolved ? resolved : find_label(name);
    if (lp) {
        const meta::YslbLbl& l = *lp;
        if (l.iscr >= script_cache_.size() || !script_cache_[l.iscr]) {
            // fill35: 不抛；记录并优雅停止（Shell 走 StopReason，不触发 unwinder）。
            std::cerr << "[error] vm label script not loaded: " << name << "\n";
            stop_ = StopReason::UnknownLabel;
            return;
        }
        while (t.if_stack.size() > l.if_level) t.if_stack.pop_back();
        while (t.loop_stack.size() > l.loop_level) t.loop_stack.pop_back();
        t.iscr = l.iscr; t.pc = l.pos;
        if (notes_on_) note("jump label=" + name + " -> scr=" + std::to_string(l.iscr) +
                            " pc=" + std::to_string(l.pos));
        auto it = script_path_.find(l.iscr);
        if (it != script_path_.end() &&
            it->second.find(title_marker_) != std::string::npos)
            stop_ = StopReason::TitleReached;
        return;
    }
    // fill35: 未知标签不抛；记录并优雅停止（不再走 libgcc unwinder）。
    std::cerr << "[error] vm label not found: " << name
              << " (scr=" << t.iscr << " pc=" << t.pc << ")\n";
    stop_ = StopReason::UnknownLabel;
}

// LV 参数：缺省 1（内层）——语料实证 LOOPBREAK 171 次 narg=0
int Vm::lv_of(Task& t, const ystb::Cmd& c) {
    if (c.args.empty()) return 1;
    EvalCtx ctx;
    int64_t v = eval(c.args[0].expr, ctx).as_int();
    return v < 1 ? 1 : int(v);
}

// ---- 赋值合并 ----
static Value combine(uint8_t aop, const Value& cur, const Value& rhs) {
    if (aop == 0) return rhs;
    bool fl = (cur.typ == 2) || (rhs.typ == 2);
    bool str = (cur.typ == 3) || (rhs.typ == 3);
    switch (aop) {
        case 1: if (str) return Value::Str(cur.as_str() + rhs.as_str());
                if (fl) return Value::Flt(cur.as_flt() + rhs.as_flt());
                return Value::Int(cur.as_int() + rhs.as_int());
        case 2: if (fl) return Value::Flt(cur.as_flt() - rhs.as_flt());
                return Value::Int(cur.as_int() - rhs.as_int());
        case 3: if (fl) return Value::Flt(cur.as_flt() * rhs.as_flt());
                return Value::Int(cur.as_int() * rhs.as_int());
        case 4: if (fl) return Value::Flt(rhs.as_flt() != 0 ? cur.as_flt() / rhs.as_flt() : 0);
                return Value::Int(rhs.as_int() != 0 ? cur.as_int() / rhs.as_int() : 0);
        case 5: return Value::Int(rhs.as_int() != 0 ? cur.as_int() % rhs.as_int() : 0);
        case 6: return Value::Int(cur.as_int() & rhs.as_int());
        case 7: return Value::Int(cur.as_int() | rhs.as_int());
        case 8: return Value::Int(cur.as_int() ^ rhs.as_int());
    }
    return rhs;
}

// ---- 处理器（约定: 直接设置 t.pc，含默认 +1） ----
void Vm::compile_effect_scan(std::vector<ystb::Cmd>& cmds, size_t pc, size_t end) {
    using Op = ystb::Op;
    using Search = ystb::Cmd::Search;
    auto is = [&](size_t pos, Handler handler, size_t args) {
        return pos < end && handler_for(cmds[pos]) == handler && cmds[pos].args.size() == args;
    };
    auto var = [](const ystb::ExprIns& token) { return token.op == Op::VAR && token.tyq == 0x40; };
    auto byte = [](const ystb::ExprIns& token, int value) { return token.op == Op::I8 && token.imm == value; };
    auto closes = [&](size_t pos, size_t target) {
        return is(pos, &Vm::h_if, 3) && is(target, &Vm::h_ifend, 0) &&
               !cmds[pos].args[1].size && cmds[pos].args[2].size == target;
    };
    EffectScan plan;
    if (end > pc + 6 && is(pc, &Vm::h_let, 2) &&
        closes(pc + 1, pc + 3) && closes(pc + 4, end - 1) && is(pc + 2, &Vm::h_let, 2)) {
        const auto& init = cmds[pc].args;
        const auto& pos = init[1].expr;
        const auto& count = cmds[pc-1].args[0].expr;
        const auto& clamp = cmds[pc+1].args[0].expr;
        const auto& set_limit = cmds[pc+2].args;
        const auto& test = cmds[pc+4].args[0].expr;
        auto scalar = [&](const ystb::Arg& arg) {
            return !arg.aop && arg.expr.size() == 1 && var(arg.expr[0]);
        };
        if (!scalar(init[0]) || !scalar(set_limit[0]) || !scalar(set_limit[1]) ||
            count.size() != 1 || !var(count[0]) ||
            pos.size() != 5 || !var(pos[0]) || !var(pos[1]) || pos[1].idx != 48 ||
            !byte(pos[2], 1) || pos[3].op != Op::SUB || pos[4].op != Op::ADD ||
            clamp.size() != 3 || !var(clamp[0]) || !var(clamp[1]) || clamp[2].op != Op::GT ||
            test.size() < 5 || test[0].op != Op::IDXBEG || test[0].tyq != 0x40 || !var(test[1]) ||
            test[2].op != Op::IDXEND || test[3].op != Op::I8 || test[4].op != Op::EQ ||
            (test.size() != 5 && test.back().op != Op::LAND))
            return;
        // For a compound guard, establish that its final AND uses the
        // initial equality as its left operand.
        if (test.size() != 5) {
            if (test.size() != 17 || test[15].op != Op::LOR) return;
            for (size_t at : {5u, 10u}) {
                if (test[at].op != Op::IDXBEG || test[at].tyq != 0x40 ||
                    !var(test[at+1]) || test[at+1].idx != test[1].idx ||
                    test[at+2].op != Op::IDXEND || !var(test[at+3]) || test[at+4].op != Op::EQ)
                    return;
            }
        }
        plan.cursor = init[0].expr[0].idx;
        plan.first = pos[0].idx;
        plan.limit = count[0].idx;
        plan.table = test[0].idx;
        if (plan.cursor == 48 || plan.first == 48 || plan.limit == 48 || plan.table == 48 ||
            plan.cursor == plan.first || plan.cursor == plan.limit || plan.cursor == plan.table ||
            plan.cursor != test[1].idx || plan.cursor != clamp[0].idx || plan.limit != clamp[1].idx ||
            plan.cursor != set_limit[0].expr[0].idx || plan.limit != set_limit[1].expr[0].idx)
            return;
        plan.literal = test[3].imm;
        plan.clamped = true;
        plan.clamp_code = cmds[pc+2].code;
        for (const auto pos : {pc, pc+1, pc+3, pc+4, end-1, end})
            plan.miss_codes.push_back(cmds[pos].code);
        cmds[pc].vm_search = Search::EffectRowsWithCursor;
    } else if (is(pc, &Vm::h_let, 2) && closes(pc+1, end-1)) {
        const auto& set = cmds[pc].args;
        const auto& test = cmds[pc+1].args[0].expr;
        if (set[0].aop || set[0].expr.size() != 1 || !var(set[0].expr[0]) ||
            set[1].expr.size() != 1 || !var(set[1].expr[0]) || set[1].expr[0].idx != 48 ||
            test.size() != 11 || test[10].op != Op::LOR) return;
        const auto cursor = set[0].expr[0].idx;
        const auto table = test[0].idx;
        if (cursor == 48 || cursor == table || table == 48) return;
        for (size_t at : {0u, 5u}) {
            if (test[at].op != Op::IDXBEG || test[at].idx != table || test[at].tyq != 0x40 ||
                !var(test[at+1]) || test[at+1].idx != cursor || test[at+2].op != Op::IDXEND ||
                test[at+3].op != Op::I8 || test[at+4].op != Op::EQ) return;
        }
        plan.cursor = cursor;
        plan.table = table;
        plan.literal = test[3].imm;
        plan.other_literal = test[8].imm;
        for (const auto pos : {pc, pc+1, end-1, end}) plan.miss_codes.push_back(cmds[pos].code);
        cmds[pc].vm_search = Search::EffectRowsWithCursor;
    } else if (is(pc, &Vm::h_if, 3)) {
        // An equality against a scalar bounds the possible rows of the
        // predicate. For AND one bounded operand suffices. OR needs both.
        const auto& first = cmds[pc].args[0].expr;
        if (first.size() < 5 || first[0].op != Op::IDXBEG || first[0].tyq != 0x40 ||
            !var(first[1]) || first[1].idx != 48 || first[2].op != Op::IDXEND || first[0].idx == 48)
            return;
        plan.table = first[0].idx;
        if (closes(pc, end-1) && first.size() == 11 && first[3].op == Op::I8 && first[4].op == Op::GE &&
            first[5].op == Op::IDXBEG && first[5].tyq == 0x24 &&
            var(first[6]) && first[6].idx == 48 && first[7].op == Op::IDXEND &&
            first[8].op == Op::VAR && first[8].tyq == 0x24 && first[8].idx != 48 &&
            first[9].op == Op::EQ && first[10].op == Op::LAND) {
            plan.literal = first[3].imm;
            plan.text_table = first[5].idx;
            plan.text_key = first[8].idx;
            for (const auto pos : {pc, end-1, end}) plan.miss_codes.push_back(cmds[pos].code);
            cmds[pc].vm_search = Search::EffectRows;
            effect_scans_.emplace(&cmds[pc], std::move(plan));
            return;
        }
        auto bounded = [&](const auto& expr) {
            enum class Term { Row, Scalar, Other, Bounded };
            std::vector<Term> terms;
            for (size_t at = 0; at < expr.size(); ++at) {
                const auto& token = expr[at];
                if (token.op == Op::IDXBEG && at+2 < expr.size() &&
                    token.idx == plan.table && token.tyq == 0x40 && expr[at+2].op == Op::IDXEND &&
                    var(expr[at+1]) && expr[at+1].idx == 48) {
                    terms.push_back(Term::Row);
                    at += 2;
                } else if (var(token) && token.idx != 48) {
                    terms.push_back(Term::Scalar);
                } else if (terms.size() >= 2 && (token.op == Op::EQ || token.op == Op::LAND || token.op == Op::LOR)) {
                    const auto right = terms.back();
                    terms.pop_back();
                    const auto left = terms.back();
                    if (token.op == Op::EQ && left == Term::Row && right == Term::Scalar && var(expr[at-1])) {
                        plan.keys.push_back(expr[at-1].idx);
                        terms.back() = Term::Bounded;
                    } else {
                        const bool a = left == Term::Bounded, b = right == Term::Bounded;
                        const bool bound = token.op == Op::LAND ? a || b : token.op == Op::LOR && a && b;
                        terms.back() = bound ? Term::Bounded : Term::Other;
                    }
                } else return false;
            }
            return terms.size() == 1 && terms.back() == Term::Bounded;
        };
        if (!bounded(first)) return;
        if (closes(pc, end-1)) {
            if (cmds[pc].vm_search != Search::None) return;
            for (const auto pos : {pc, end-1, end}) plan.miss_codes.push_back(cmds[pos].code);
        } else {
            const auto outer_else = cmds[pc].args[1].size;
            if (outer_else <= pc || !is(outer_else, &Vm::h_else, 0) || cmds[pc].args[2].size != end-1 ||
                !is(outer_else+1, &Vm::h_if, 3) || !is(end-1, &Vm::h_ifend, 0) ||
                !is(end-2, &Vm::h_ifend, 0)) return;
            const auto& branch = cmds[outer_else+1].args;
            const auto inner_else = branch[1].size;
            if (inner_else <= outer_else+1 || !is(inner_else, &Vm::h_else, 3) ||
                branch[2].size != end-2 || cmds[inner_else].args[1].size ||
                cmds[inner_else].args[2].size || !bounded(branch[0].expr) ||
                !bounded(cmds[inner_else].args[0].expr)) return;
            for (const auto pos : {pc, size_t(outer_else), size_t(outer_else+1), size_t(inner_else), end-2, end-1, end})
                plan.miss_codes.push_back(cmds[pos].code);
        }
        std::sort(plan.keys.begin(), plan.keys.end());
        plan.keys.erase(std::unique(plan.keys.begin(), plan.keys.end()), plan.keys.end());
        if (plan.keys.empty() || plan.keys.size() > 8) return;
        cmds[pc].vm_search = Search::EffectRows;
    } else return;
    effect_scans_.emplace(&cmds[pc], std::move(plan));
}

bool Vm::skip_effect_rows(Task& task, const ystb::Cmd& cmd, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") || std::getenv("YURIS_VM_HOT_FRAMES");
    if (disabled || perf_ || trace_on() || notes_on_ || task.loop_stack.empty()) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.remaining < 4 || loop.remaining > 4096 ||
        loop.lc < 1 || loop.lc > 4096 || !lc || lc->typ != 1 || lc->i != loop.lc)
        return false;
    const auto found = effect_scans_.find(&cmd);
    if (found == effect_scans_.end()) return false;
    const auto& plan = found->second;
    const auto* slot = vars_.slot_of(plan.table);
    const auto& arrays = vars_.store_ref();
    const auto source = arrays.find(plan.table);
    if (!slot || slot->dims.size() != 1 || source == arrays.end()) return false;
    const auto& rows = source->second;
    const auto count = loop.remaining;
    int64_t first = loop.lc, last = first + count - 1;
    int64_t clamp = last;
    std::array<int64_t, 8> keys{};
    size_t keys_count = 0;
    if (plan.cursor && !vars_.is_scalar(*plan.cursor)) return false;
    if (plan.clamped) {
        const auto* start = vars_.value_at(plan.first, -1);
        const auto* limit = vars_.value_at(plan.limit, -1);
        if (!start || start->typ != 1 || start->i < 1 || start->i > 4096 ||
            !limit || limit->typ != 1 || limit->i < 1 || limit->i > 4096)
            return false;
        first += start->i - 1;
        last += start->i - 1;
        clamp = limit->i;
    }
    if (plan.literal) {
        keys[keys_count++] = *plan.literal;
        if (plan.other_literal) keys[keys_count++] = *plan.other_literal;
    } else {
        for (const auto key : plan.keys) {
            const auto* value = vars_.value_at(key, -1);
            if (!value || value->typ != 1) return false;
            keys[keys_count++] = value->i;
        }
    }
    if (size_t(std::min(last, clamp)) >= rows.size()) return false;
    const auto keys_end = keys.begin() + keys_count;
    auto index = first;
    if (plan.text_key) {
        const auto* key = vars_.get_str_ref(*plan.text_key, -1);
        const auto* text_slot = vars_.slot_of(plan.text_table);
        const auto texts = arrays.find(plan.text_table);
        if (!key || !text_slot || text_slot->dims.size() != 1 || texts == arrays.end() ||
            size_t(last) >= texts->second.size()) return false;
        for (; index <= last; ++index) {
            const auto& value = rows[index];
            if (value.typ != 1) break;
            if (value.i < *plan.literal) continue;
            const auto& name = texts->second[index];
            if (name.typ != 3 || name.s == *key) break;
        }
    } else {
        for (; index <= last; ++index) {
            const auto& value = rows[std::min(index, clamp)];
            if (value.typ != 1 || std::find(keys.begin(), keys_end, value.i) != keys_end) break;
        }
    }
    const int64_t skipped = index - first;
    if (skipped < 4) return false;
    const int64_t clamped = plan.clamped ? std::clamp(index - 1 - clamp, int64_t(0), skipped) : 0;
    const auto extra = uint64_t(skipped) * plan.miss_codes.size() + clamped - 1;
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;
    for (auto code : plan.miss_codes) stats_counts_[code] += skipped;
    --stats_counts_[cmd.code];
    if (plan.clamped) {
        stats_counts_[plan.clamp_code] += clamped;
    }
    if (plan.cursor) vars_.set_elem(*plan.cursor, -1, Value::Int(std::min(index-1, clamp)));
    effect_scan_steps_ += extra;
    steps_ += extra;
    task.steps_in_frame += extra;
    if (skipped == count) {
        const auto end = script_cache_[task.iscr]->cmds[loop.loop_pc].args[1].size;
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = end + 1;
    } else {
        loop.lc += skipped;
        loop.remaining -= skipped;
        vars_.set_elem(48, -1, Value::Int(loop.lc));
    }
    return true;
}

// Collapse the false path of a counted table search. The successful path
// and any comparison involving non-integer values run as ordinary bytecode.
bool Vm::skip_search_misses(Task& task, const ystb::Cmd& cmd, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") ||
                                 std::getenv("YURIS_VM_HOT_FRAMES");
    if (disabled || perf_ || trace_on() || notes_on_ || task.loop_stack.empty()) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.remaining < 4 || loop.lc < 1 ||
        !lc || lc->typ != 1 || lc->i != loop.lc) return false;

    const auto& expr = cmd.args[0].expr;
    using Search = ystb::Cmd::Search;
    const auto kind = cmd.vm_search;
    if (kind == Search::StringColumns) {
        const auto count = size_t(loop.remaining);
        const auto skipped = scan_string_columns(cmd, size_t(loop.lc), count);
        if (!skip_search_rows(task, cmd, pc, skipped, skipped == count)) return false;
        string_column_misses_ += skipped;
        return true;
    }
    const bool param = kind == Search::ParamEqual || kind == Search::Prefix;
    const bool string = kind == Search::StringEqual;
    const bool previous = kind == Search::PreviousEqual || kind == Search::PreviousGreater;
    const auto id = expr[param ? 3 : 0].idx;
    if (id == 48 || (param && expr[0].idx == 48)) return false;
    const auto* table_slot = vars_.slot_of(id);
    if (table_slot && table_slot->dims.size() > 1) return false;
    int64_t number = 0;
    const std::string* name = nullptr;
    if (param) {
        const auto* key_slot = vars_.slot_of(expr[0].idx);
        if (key_slot && key_slot->dims.size() > 1) return false;
        const auto* key = vars_.value_at(expr[0].idx, expr[1].imm);
        if (!key || key->typ != 1) return false;
        number = key->i;
    } else if (string) {
        name = vars_.get_str_ref(expr[3].idx, -1);
        if (!name) return false;
    } else {
        number = expr[previous ? 5 : 3].imm;
    }
    const auto& tables = vars_.store_ref();
    const auto table = tables.find(id);
    if (table == tables.end()) return false;
    const auto start = static_cast<size_t>(loop.lc - (previous ? 1 : 0));
    if (start >= table->second.size() || uint64_t(loop.remaining) > table->second.size() - start)
        return false;
    const auto end = start + size_t(loop.remaining);
    // Small, frequently edited button tables cost more to reindex than scan.
    if (!string && kind != Search::PreviousGreater && end <= 2048) {
        size_t stop = start;
        for (; stop < end; ++stop) {
            const auto& value = table->second[stop];
            if (value.typ != 1 || value.i == number) break;
        }
        return skip_search_rows(task, cmd, pc, stop-start, stop == end);
    }
    const auto revision = vars_.generation(id);
    auto entry = search_indexes_.try_emplace(id);
    auto& index = entry.first->second;
    if (entry.second || index.generation != revision) {
        index.integers.clear();
        index.strings.clear();
        index.nonintegers.clear();
        index.nonstrings.clear();
        for (size_t i = 0; i < table->second.size(); ++i) {
            const auto& value = table->second[i];
            if (value.typ == 1) index.integers[value.i].push_back(i);
            else index.nonintegers.push_back(i);
            if (value.typ == 3) index.strings[value.s].push_back(i);
            else index.nonstrings.push_back(i);
        }
        index.generation = revision;
    }
    auto next = [&](const std::vector<size_t>& positions) {
        auto it = std::lower_bound(positions.begin(), positions.end(), start);
        return it == positions.end() ? end : std::min(end, *it);
    };
    auto stop = next(string ? index.nonstrings : index.nonintegers);
    if (string) {
        const auto hit = index.strings.find(*name);
        if (hit != index.strings.end()) stop = std::min(stop, next(hit->second));
    } else if (kind == Search::PreviousGreater) {
        auto first = index.integers.upper_bound(number);
        // Prefer the bytecode when the range would require many index queries.
        size_t distinct = 0;
        for (; first != index.integers.end() && stop > start; ++first) {
            if (++distinct > 16) return false;
            stop = std::min(stop, next(first->second));
        }
    } else {
        const auto hit = index.integers.find(number);
        if (hit != index.integers.end()) stop = std::min(stop, next(hit->second));
    }
    return skip_search_rows(task, cmd, pc, stop - start, stop == end);
}

size_t Vm::scan_string_columns(const ystb::Cmd& cmd, size_t start, size_t count) const {
    const auto found = string_column_searches_.find(&cmd);
    if (found == string_column_searches_.end()) return 0;
    const auto& search = found->second;
    const auto* key = vars_.get_str_ref(search.key, -1);
    const auto* slot = vars_.slot_of(search.array);
    if (!key || !slot || slot->dims.size() != 2) return 0;
    const size_t stride = slot->dims[1];
    if (start >= stride || count > stride - start) return 0;
    const auto table = vars_.store_ref().find(search.array);
    if (table == vars_.store_ref().end()) return 0;
    const auto& values = table->second;
    size_t matched = count;
    for (const size_t column : search.columns) {
        if (column >= slot->dims[0] || column >= values.size() / stride) return 0;
        const auto* cells = values.data() + column * stride + start;
        size_t row = 0;
        while (row < matched && cells[row].typ == 3 && cells[row].s != *key) ++row;
        matched = row;
    }
    return matched;
}

bool Vm::skip_search_rows(Task& task, const ystb::Cmd& cmd, size_t pc,
                          size_t skipped, bool complete) {
    if (skipped < 4 || skipped > (UINT64_MAX / 3)) return false;
    auto& loop = task.loop_stack.back();
    const uint64_t extra = skipped * 3 - 1; // Current IF is already counted.
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;

    const auto& cmds = script_cache_[task.iscr]->cmds;
    const auto ifend = cmd.args[2].size;
    stats_counts_[cmd.code] += skipped - 1;
    stats_counts_[cmds[ifend].code] += skipped;
    stats_counts_[cmds[ifend+1].code] += skipped;
    steps_ += extra;
    task.steps_in_frame += extra;
    if (complete) {
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = ifend + 2;
    } else {
        loop.remaining -= skipped;
        loop.lc += skipped;
        vars_.set_elem(48, -1, Value::Int(loop.lc));
        task.pc = pc;
    }
    return true;
}

void Vm::compile_condition(ystb::Cmd& cmd) {
    using Op = ystb::Op;
    const auto& expr = cmd.args.front().expr;
    const auto count = expr.size();
    if (count < 17 || count > 48 || (expr.back().op != Op::LAND && expr.back().op != Op::LOR))
        return;
    struct Operand { size_t start; bool indexed; };
    std::array<Operand, 48> terms{};
    std::vector<uint8_t> splits(count);
    size_t depth = 0;
    for (size_t at = 0; at < count; ++at) {
        const auto op = expr[at].op;
        switch (op) {
            case Op::VAR: case Op::I8: case Op::I16: case Op::I32: case Op::I64:
                terms[depth++] = {at, false};
                break;
            case Op::IDXBEG:
                terms[depth++] = {at, true};
                break;
            case Op::IDXEND: {
                size_t marker = depth;
                while (marker && !terms[marker-1].indexed) --marker;
                if (!marker || marker == depth) return;
                depth = marker;
                terms[marker-1].indexed = false;
                break;
            }
            case Op::NOP: break;
            case Op::LAND: case Op::LOR:
            case Op::EQ: case Op::NE: case Op::LT: case Op::LE: case Op::GT: case Op::GE:
            case Op::ADD: case Op::SUB:
                if (depth < 2 || terms[depth-1].indexed || terms[depth-2].indexed) return;
                if (op == Op::LAND || op == Op::LOR) splits[at] = uint8_t(terms[depth-1].start);
                --depth;
                break;
            default: return;
        }
    }
    if (depth == 1 && !terms.front().indexed) {
        conditional_splits_.push_back(std::move(splits));
        cmd.vm_condition_plan = uint32_t(conditional_splits_.size());
    }
}

bool Vm::eval_condition_range(const std::vector<ystb::ExprIns>& expr,
                              const std::vector<uint8_t>& splits, size_t start, size_t end) {
    const size_t split = splits[end-1];
    if (split <= start) return eval_range(expr, start, end).truthy();
    const bool left = eval_condition_range(expr, splits, start, split);
    if (expr[end-1].op == ystb::Op::LAND)
        return left && eval_condition_range(expr, splits, split, end-1);
    return left || eval_condition_range(expr, splits, split, end-1);
}

bool Vm::eval_condition(const ystb::Cmd& cmd) {
    const auto& expr = cmd.args.front().expr;
    static const bool disabled = std::getenv("YURIS_NO_FAST") != nullptr;
    if (disabled || !cmd.vm_condition_plan || perf_ || trace_on())
        return eval_range(expr, 0, expr.size()).truthy();
    const auto& splits = conditional_splits_[cmd.vm_condition_plan - 1];
    return eval_condition_range(expr, splits, 0, expr.size());
}

void Vm::h_if(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.vm_search == ystb::Cmd::Search::Prefix && skip_prefix_misses(t, c, pc)) return;
    if (c.vm_search == ystb::Cmd::Search::SpriteDefinition && skip_sprite_definition_misses(t, c, pc)) return;
    if (c.vm_search == ystb::Cmd::Search::EffectRows) {
        if (skip_effect_rows(t, c, pc)) return;
    } else if (c.vm_search != ystb::Cmd::Search::None && skip_search_misses(t, c, pc)) return;
    if (c.args.size() < 3) { note("IF 异常参数数"); t.pc = pc + 1; return; }
    const bool taken = eval_condition(c);
    t.if_stack.push_back({pc, c.args[2].size, taken});   // 整个 IF 链共用一帧
    if (taken) t.pc = pc + 1;
    else t.pc = (c.args[1].size != 0) ? c.args[1].size : c.args[2].size;
    if (trace_on()) note(std::string("IF ") + (taken ? "true" : "false"));
}

void Vm::h_else(Task& t, const ystb::Cmd& c, size_t pc) {
    // ELSE/ELIF 语义: 所属 IF 链已走真分支 → 直跳 IFEND（语料实证: es_eris 8:29 的
    // 真分支体 30-41 落穿到 43 ELSE, 若不跳过会错误进入 ELSE 体 44-54）。
    if (!t.if_stack.empty() && t.if_stack.back().taken) {
        t.pc = t.if_stack.back().ifend_idx;
        return;
    }
    if (c.narg == 0) {
        if (!t.if_stack.empty()) t.if_stack.back().taken = true;
        t.pc = pc + 1;
        return;
    }
    const bool taken = eval_condition(c);
    if (taken) {
        if (!t.if_stack.empty()) t.if_stack.back().taken = true;
        t.pc = pc + 1;
    } else if (c.args[1].size != 0) {
        t.pc = c.args[1].size;
    } else if (c.args[2].size != 0) {
        t.pc = c.args[2].size;
    } else if (!t.if_stack.empty()) {
        // 链耗尽（fill8）: ELIF 假且 next_else/ifend 两链接均为 0（编译器对链尾
        // "无下一分支"写 0 链接, expr_offset 只是打包残渣）→ 跳所属链帧的 IFEND。
        // 曾按字面跳 cmd0 → 重入脚本声明块（es.BT.GROUP.CHECK 0:215 死循环,
        // S_INT@0:186 被反复清零 319 次 = fill6 误读为"boot 重入 319 次"的根源）。
        t.pc = t.if_stack.back().ifend_idx;
    } else {
        t.pc = pc + 1;
    }
    if (trace_on()) note(std::string("ELIF ") + (taken ? "true" : "false"));
}

void Vm::h_ifend(Task& t, const ystb::Cmd&, size_t pc) {
    if (!t.if_stack.empty()) t.if_stack.pop_back();
    t.pc = pc + 1;
}

void Vm::h_ifbreak(Task& t, const ystb::Cmd& c, size_t pc) {
    int lv = lv_of(t, c);
    if (size_t(lv) > t.if_stack.size()) lv = int(t.if_stack.size());
    if (t.if_stack.empty()) { t.pc = pc + 1; return; }
    uint32_t tgt = t.if_stack[t.if_stack.size() - size_t(lv)].ifend_idx;
    for (int k = 0; k < lv - 1; ++k) t.if_stack.pop_back();
    t.pc = tgt;
    note("IFBREAK lv=" + std::to_string(lv));
}

void Vm::h_ifcontinue(Task& t, const ystb::Cmd& c, size_t pc) {
    int lv = lv_of(t, c);
    if (size_t(lv) > t.if_stack.size()) lv = int(t.if_stack.size());
    if (t.if_stack.empty()) { t.pc = pc + 1; return; }
    size_t tgt = t.if_stack[t.if_stack.size() - size_t(lv)].if_pc;
    for (int k = 0; k < lv; ++k) t.if_stack.pop_back();
    t.pc = tgt;
    note("IFCONTINUE lv=" + std::to_string(lv));
}

void Vm::h_loop(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.args.size() < 2) { note("LOOP 异常参数数"); t.pc = pc + 1; return; }
    EvalCtx ctx;
    Value cnt = eval(c.args[0].expr, ctx);
    int64_t n = cnt.as_int();
    LoopFrame f; f.loop_pc = pc; f.remaining = n;
    f.saved_lc = vars_.get(48, -1).as_int();              // _LC(@48, YSCD 官方名)
    f.lc = 1;
    vars_.set_elem(48, -1, Value::Int(1));
    if (LRef lv = eval_lvalue(c.args[0].expr); lv.ok) {   // SET 引用可变位置 → 源计数变量
        f.has_src = true; f.src_ivar = lv.ivar; f.src_flat = lv.flat;
        if (n <= 0) {                                     // 源已耗尽：0 次迭代（防负值漂移）
            vars_.set_elem(48, -1, Value::Int(f.saved_lc));
            // 跳过整个循环体: 落到 link 指向的 LOOPEND 之后（落到 pc+1 会执行
            // 循环体一次 —— 2026-11-18 轨迹实证: 空 replay 环误入体内触发字体错误）
            t.pc = size_t(c.args[1].size) + 1;
            note("LOOP src<=0 skip");
            return;
        }
    }
    // ERIS builds button definitions with many single-assignment loops.
    // Batch a contiguous row fill/copy only when the column is exactly _LC.
    static const bool batch_rows = !std::getenv("YURIS_NO_FAST") && !std::getenv("YURIS_VM_HOT_FRAMES");
    if (batch_rows && !perf_ && !trace_on() && !notes_on_ && !f.has_src && n >= 4 && n <= 256 &&
        c.args[1].size == pc+2 && pc+2 < script_cache_[t.iscr]->cmds.size() &&
        uint64_t(n*2) <= frame_quota_-t.steps_in_frame && uint64_t(n*2) <= max_steps_-steps_) {
        const auto& body = script_cache_[t.iscr]->cmds[pc+1];
        const auto& end = script_cache_[t.iscr]->cmds[pc+2];
        using Op = ystb::Op;
        auto row = [&](const auto& e, int64_t& offset) {
            if ((e.size()!=5 && e.size()!=7) || e[0].op!=Op::IDXBEG || e[0].idx==48 ||
                e[1].op!=Op::VAR || e[1].idx==48 || e[e.size()-3].op!=Op::NOP ||
                e[e.size()-2].op!=Op::VAR || e[e.size()-2].idx!=48 || e.back().op!=Op::IDXEND)
                return false;
            if (e.size()==7 && (e[2].op!=Op::I8 || e[2].imm!=1 || e[3].op!=Op::SUB)) return false;
            const auto* slot = vars_.slot_of(e[0].idx);
            const auto* index = vars_.value_at(e[1].idx, -1);
            if (!slot || slot->dims.size()!=2 || slot->dims[1]<=n || !index || index->typ!=1 ||
                index->i < (e.size()==7 ? 1 : 0)) return false;
            auto r = index->i - (e.size()==7 ? 1 : 0);
            if (r>=slot->dims[0]) return false;
            offset = r*slot->dims[1];
            return vars_.value_at(e[0].idx, offset+n)!=nullptr;
        };
        if (handler_for(body)==&Vm::h_let && handler_for(end)==&Vm::h_loopend &&
            body.args.size()==2 && body.args[0].aop==0) {
            const auto& lhs = body.args[0].expr;
            const auto& rhs = body.args[1].expr;
            int64_t dst=0, src=0;
            const bool fill = rhs.size()==1 && (rhs[0].op==Op::I8 || rhs[0].op==Op::STR);
            if (row(lhs,dst) && (fill || (row(rhs,src) && lhs[0].idx!=rhs[0].idx &&
                                          lhs[0].idx!=rhs[1].idx))) {
                const Value value = fill ? eval(rhs,ctx) : Value{};
                for (int64_t k=1;k<=n;++k)
                    vars_.set_elem(lhs[0].idx,dst+k,fill ? value : vars_.get(rhs[0].idx,src+k));
                stats_counts_[body.code]+=n;
                stats_counts_[end.code]+=n;
                steps_+=2*n;
                t.steps_in_frame+=2*n;
                vars_.set_elem(48,-1,Value::Int(f.saved_lc));
                t.pc=pc+3;
                return;
            }
        }
    }
    t.loop_stack.push_back(f);
    t.pc = pc + 1;
    if (trace_on()) note("LOOP count=" + std::to_string(n) + (n < 0 ? " (infinite)" : "") +
         (f.has_src ? " [src var" + std::to_string(f.src_ivar) + "+" + std::to_string(f.src_flat) + "]" : ""));
}

void Vm::h_loopend(Task& t, const ystb::Cmd&, size_t pc) {
    if (t.loop_stack.empty()) { t.pc = pc + 1; return; }
    LoopFrame& f = t.loop_stack.back();
    // 每迭代递减一次（语料实证: es_cgmode 50:671 LOOP[var2767]=34 为计数环,
    // 逐迭代消耗; 无限环靠体内 WAIT 让出实现每帧一轮）。_LC 同步递增。
    // 注意: 计数只存在于 LoopFrame 快照 —— 不回写源变量（语料实证:
    // es.BT.QUE.EMPTYGET 0:1110 LOOP[var1308]=24 是扫描上界, 回写会把 24 消耗成
    // 3, 第 8 次扫空 → キューエラー → 引擎终止, 2026-11-18 轨迹实证）。
    if (f.remaining > 0) --f.remaining;
    if (f.remaining != 0) {
        ++f.lc;
        vars_.set_elem(48, -1, Value::Int(f.lc));
        t.pc = f.loop_pc + 1;
        return;
    }
    vars_.set_elem(48, -1, Value::Int(f.saved_lc));
    t.loop_stack.pop_back();
    t.pc = pc + 1;
}

void Vm::h_loopbreak(Task& t, const ystb::Cmd& c, size_t pc) {
    int lv = lv_of(t, c);
    if (size_t(lv) > t.loop_stack.size()) lv = int(t.loop_stack.size());
    if (t.loop_stack.empty()) { t.pc = pc + 1; return; }
    size_t loop_pc = t.loop_stack[t.loop_stack.size() - size_t(lv)].loop_pc;
    const auto& cmds = scripts_.at(t.iscr).cmds;
    uint32_t loopend_idx = cmds[loop_pc].args[1].size;
    int64_t outer_lc = 0;
    for (int k = 0; k < lv; ++k) {
        outer_lc = t.loop_stack.back().saved_lc;
        t.loop_stack.pop_back();
    }
    vars_.set_elem(48, -1, Value::Int(outer_lc));         // 还原外层 _LC
    t.pc = size_t(loopend_idx) + 1;
    note("LOOPBREAK lv=" + std::to_string(lv));
}

void Vm::h_loopcontinue(Task& t, const ystb::Cmd& c, size_t pc) {
    int lv = lv_of(t, c);
    if (size_t(lv) > t.loop_stack.size()) lv = int(t.loop_stack.size());
    if (t.loop_stack.empty()) { t.pc = pc + 1; return; }
    // continue = 消耗一次迭代（fill8）: LOOPEND 在环尾不可达的扫描环（es.SP SPLBUF
    // 存在性扫描, 内环 var3473+1=101 上界）依赖 continue 回边递减计数——曾只减
    // LOOPEND, 计数环永不退出（_LC 狂飙 146 万/帧）。无限环（remaining=-1）不消耗。
    LoopFrame f = t.loop_stack[t.loop_stack.size() - size_t(lv)];   // 按值取（随后弹栈）
    if (f.remaining > 0) --f.remaining;
    if (f.remaining == 0) {
        const auto& cmds = scripts_.at(t.iscr).cmds;
        uint32_t loopend_idx = cmds[f.loop_pc].args[1].size;
        int64_t outer_lc = 0;
        for (int k = 0; k < lv; ++k) {
            outer_lc = t.loop_stack.back().saved_lc;
            t.loop_stack.pop_back();
        }
        vars_.set_elem(48, -1, Value::Int(outer_lc));
        t.pc = size_t(loopend_idx) + 1;
        note("LOOPCONTINUE lv=" + std::to_string(lv) + " —— 环耗尽出环");
        return;
    }
    size_t tgt = f.loop_pc;
    t.loop_stack[t.loop_stack.size() - size_t(lv)].lc = f.lc + 1;
    t.loop_stack[t.loop_stack.size() - size_t(lv)].remaining = f.remaining;
    vars_.set_elem(48, -1, Value::Int(f.lc + 1));
    t.pc = tgt + 1;
    note("LOOPCONTINUE lv=" + std::to_string(lv));
}

void Vm::h_go(Task& t, const ystb::Cmd& c, size_t) {
    if (c.args.empty()) return;
    EvalCtx ctx;
    Value lbl = eval(c.args[0].expr, ctx);
    jump_to_label(t, lbl.as_str());
}

void Vm::h_gosub(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.args.empty()) { t.pc = pc + 1; return; }
    EvalCtx ctx;
    const auto cached = literal_calls_.find(&c);
    std::string dynamic_name;
    const meta::YslbLbl* target = nullptr;
    if (cached != literal_calls_.end()) target = cached->second;
    else {
        dynamic_name = eval(c.args[0].expr, ctx).as_str();
        target = find_label(dynamic_name);
    }
    if (target && (target == text_length_.label || target == text_left_.label) &&
        run_text_leaf(t, c, pc, target)) return;
    // 手册: @_PINT 系按 GOSUB 嵌套保持——推帧时保存调用方六数组;
    // IF/LOOP 链不跨 GOSUB 边界（YSLB 标签层级实测 2251/2252 为 (0,0)）,
    // 调用方 if/loop 栈入帧保存, 被调方以空栈起步（若不如此, es.ERIS 主循环
    // 会被被调方标签层级截断 —— 2026-11-18 轨迹实证 LOOPEND 失配）。
    GosubFrame f;
    f.iscr = t.iscr; f.return_pc = pc + 1;
    save_parrays(f);
    uint32_t supplied = 0;
    const auto& params = param_args_[c.code];
    for (size_t j = 1; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.id >= params.size() || !params[a.id].kind) continue;
        const auto [kind, slot] = params[a.id];
        if (slot > 0 && slot <= 16) supplied |= 1u << slot;
        Value v = eval(a.expr, ctx);
        uint16_t arr = (kind == 1) ? slots_.pint : (kind == 2) ? slots_.pflt : slots_.pstr;
        // 槽类型强制（fill10）: P 槽有声明类型（YSCD @_PINT=INT[17] 等），字面量/字符串
        // 落 INT 槽须转数值——曾让空串直入 53[2] → SND.POS.SET 校验（63:1503）按字符串
        // 比较（"">="" 真）误触发 "再生開始地点…" 错误 → END。对齐 h_vardef 的声明态强制。
        if (slots_.valid) {
            if (const auto* info = vars_.slot_of(arr)) {
                if (info->decl_typ == 1 && v.typ != 1) v = Value::Int(v.as_int());
                else if (info->decl_typ == 2 && v.typ != 2) v = Value::Flt(v.as_flt());
                else if (info->decl_typ == 3 && v.typ != 3) v = Value::Str(v.as_str());
            }
            vars_.set_elem(arr, slot, v);
        }
        if (notes_on_) note("param " + yscm_.cmds[c.code].args[a.id].name + "=" + v.as_str());
    }
    // fill16/T39 裁定: GOSUB 到不存在的标签 = 原版引擎错误（YSE: "ラベル %s が
    // 見つかりませんでした。"）但**不停机**——原版对脚本错误记日志后继续；且脚本自身
    // 在可选处理器（.ON/.DRAG/.INIT…）前都先查 es._label.info.exist，正常路径不会命中。
    // 我们此前把未知标签升级成全局停机（UnknownLabel + throw），一个数字名按钮的
    // 拖动派发即可终结整局。改为: 记录 + 计数 + no-op（立即返回，不压帧/不动 caller 栈）。
    if (!target) {
        ++unknown_gosub_;
        note("GOSUB 未知标签 '" + dynamic_name +
             "' → no-op（原版错误消息: ラベル %s が見つかりませんでした）");
        t.pc = pc + 1;
        return;
    }
#ifdef YNX_MAID_READABLE
    // The save-check variant of the SDK formatter can drop leading digits.
    // Preserve the complete slot number and the same minimum width as es.Save.
    if (target->name == "es._inttostr" && c.args.size() == 4 &&
        c.args[2].expr.size() == 1 && c.args[2].expr.front().op == ystb::Op::VAR &&
        c.args[2].expr.front().idx == 1144 && vars_.get(slots_.pint,3).as_int()==1) {
        const auto slot = vars_.get(slots_.pint,1).as_int();
        if (slot >= 0) {
            std::string digits = std::to_string(slot);
            if (digits.size()<5) digits.insert(0,5-digits.size(),'0');
            restore_parrays(f);
            vars_.set_elem(slots_.rstr,1,Value::Str(digits));
            t.pc = pc + 1;
            return;
        }
    }
    if (std::getenv("YURIS_CLICK_LOG") && (target->name=="es.SaveDataCheck" || target->name=="es.Save" ||
        target->name=="ES.AUTO.LOOP" || target->name=="es.Load" || target->name=="es._file.info.exist"))
        std::cerr << "[pad-test] " << target->name << " f=" << frames_ << " str=" << vars_.get(slots_.pstr,1).as_str()
                  << " n=" << vars_.get(slots_.pint,1).as_int() << " quick=" << vars_.get_scalar(1148).as_int() << "\n";
#endif
    constexpr uint32_t stand_exit_args = (1u << 1) | (1u << 2) | (1u << 3);
    if (display_->on_stand_exit && target->name == "es.STEXEC" &&
        (supplied & stand_exit_args) == stand_exit_args)
        prepare_eris_stand_exit();
    if (display_->on_background_fade && target->name == "es.EF.COM.A")
        publish_eris_background_fade();
    if (display_->prepare_effect && target->name == "MAC.BG")
        prepare_dialogue_assets(t.iscr, pc + 1, true);
    if (target == eris_log_init_) expire_history_positions();
    if (target == eris_log_voice_) {
        const auto row = vars_.get(slots_.pint, 1).as_int();
        restore_parrays(f);
        select_history_voice(row);
        t.pc = pc + 1;
        return;
    }
    if (target == eris_load_) {
        // Keep the SDK's confirmation and screen cleanup. At its load command,
        // resolve the session checkpoint instead of looking for a public save.
        const bool history_load = eris_log_jump_ && t.iscr == eris_log_jump_->iscr &&
                                  pc == size_t(eris_log_jump_->pos) + 10;
        const auto id = history_load ? vars_.get(slots_.pint, 1).as_int() - 90000 : 0;
        if (id > 0 && std::any_of(history_positions_.begin(), history_positions_.end(),
                [id](const auto& position) { return position.id == id; })) {
            restore_parrays(f);
            history_pending_id_ = id;
            t.pc = pc + 1;
            t.sleep_frames = 1;
            return;
        }
        if (!history_load) {
            history_positions_.clear();
            history_values_.clear();
            history_voice_.clear();
        }
    }
    // ERIS history scrolling defaults its optional second argument to zero.
    // A caller's value of 1 would skip drawing and moving the recycled row.
    if ((target == eris_log_older_ || target == eris_log_newer_) && !(supplied & (1u << 2)))
        vars_.set_elem(slots_.pint, 2, Value::Int(0));
    set_parameter_presence(supplied);
    t.enter_subroutine(std::move(f));
    jump_to_label(t, target->name, target);
}

void Vm::prepare_eris_stand_exit() const {
    const auto duration = vars_.get(slots_.pint, 3).as_int();
    if (duration <= 0 || duration > 4000 || !vars_.get(slots_.pstr, 2).as_str().empty()) return;
    const auto name = vars_.get(slots_.pstr, 1).as_str();
    if (name.empty()) return;

    // ERIS 494 resolves named sprites through es.LNO.GET and selects the
    // drawable buffer using the active image index in es.SP.DRAW.
    constexpr uint16_t sprite_names = 3373;
    constexpr uint16_t sprite_buffer_prefix = 3617;
    constexpr uint16_t sprite_image_index = 3459;
    const auto* prefix = vars_.get_str_ref(sprite_buffer_prefix, -1);
    if (!prefix || (*prefix != "SPLBUF" && *prefix != "SPBUF")) return;
    const auto* names = vars_.slot_of(sprite_names);
    if (!names || names->decl_typ != 3 || names->dims.size() != 1) return;
    for (uint32_t slot = 1; slot < names->dims.front(); ++slot) {
        const auto* entry = vars_.get_str_ref(sprite_names, slot);
        if (!entry || *entry != name) continue;
        const auto image = vars_.get(sprite_image_index, slot).as_int();
        if (image < 0 || image > 98) return;
        const auto id = *prefix + std::to_string(slot * 100 + 1 + image);
        if (cg_layers_.count(id)) display_->on_stand_exit(id, uint32_t(duration));
        return;
    }
}

void Vm::publish_eris_background_fade() const {
    // ERIS 494 publishes sprite alpha through es.EF.COM.A. Only bridge
    // the linear 0-to-256 BGF dissolve from its active effect queue.
    const auto slot = vars_.get_scalar(3634).as_int();
    if (slot != 4 || vars_.get_scalar(1186).as_int() || vars_.get_scalar(1187).as_int()) return;
    const auto* name = vars_.get_str_ref(3373, slot);
    const auto* prefix = vars_.get_str_ref(3617, -1);
    if (!name || *name != "BGF" || !prefix || (*prefix != "SPLBUF" && *prefix != "SPBUF")) return;
    const auto entry = vars_.get_scalar(3633).as_int();
    if (entry <= 0 || vars_.get(3490, entry).as_int() != slot ||
        vars_.get(3513, entry).as_int() != 0 ||
        vars_.get(3499, entry).as_int() != 0 ||
        vars_.get(3500, entry).as_int() != 256) return;
    const auto elapsed = vars_.get(3479, entry).as_int();
    const auto duration = vars_.get(3512, entry).as_int();
    const auto alpha = vars_.get(slots_.pint, 1).as_int();
    const auto image = vars_.get(3459, slot).as_int();
    if (duration <= 0 || duration > 4000 || elapsed < 0 || elapsed >= duration ||
        alpha < 0 || alpha >= 256 || image < 0 || image > 99) return;
    const auto id = *prefix + std::to_string(slot * 100 + 1 + image);
    const auto layer = cg_layers_.find(id);
    if (layer == cg_layers_.end()) return;
    const auto pose = alpha == 0 && duration > 1 && !layer->second.visible
        ? eris_background_pose(slot) : std::array<int64_t, 4>{};
    display_->on_background_fade(id, int(alpha), uint32_t(elapsed), uint32_t(duration), pose);
}

std::array<int64_t, 4> Vm::eris_background_pose(int64_t slot) const {
    // The background branch of ERIS es.SP.XYZCALC uses BGF as both the
    // reference and the projected sprite. Its camera is LNO_CMF.
    if (vars_.get(3382, slot).as_int() != 1 || vars_.get(3383, slot).as_int() ||
        vars_.get(3397, slot).as_int() ||
        vars_.get(3420, slot).as_flt() + vars_.get(3433, slot).as_flt() != 0)
        return {};
    const auto camera = vars_.get_scalar(3629).as_int();
    const auto* camera_name = vars_.get_str_ref(3373, camera);
    if (!camera_name || *camera_name != "LNO_CMF") return {};
    auto position = [&](int64_t index, uint16_t origin, uint16_t placement, uint16_t shift,
                        uint16_t effect, uint16_t extra) {
        return vars_.get(origin, index).as_flt() + vars_.get(placement, index).as_flt() +
               vars_.get(shift, index).as_flt() + vars_.get(effect, index).as_flt() +
               vars_.get(extra, index).as_flt();
    };
    auto x = [&](int64_t id) { return position(id, 3640, 3440, 3407, 3415, 3428); };
    auto y = [&](int64_t id) { return position(id, 3641, 3441, 3408, 3416, 3429); };
    auto z = [&](int64_t id) { return position(id, 3642, 3442, 3409, 3417, 3430); };
    const auto scale_x = vars_.get(3434, slot).as_flt() + vars_.get(3410, slot).as_flt() +
                         vars_.get(3421, slot).as_flt();
    const auto scale_y = vars_.get(3435, slot).as_flt() + vars_.get(3411, slot).as_flt() +
                         vars_.get(3422, slot).as_flt();
    const auto camera_offsets = vars_.get_scalar(3627).as_int();
    const auto zoom = std::exp2((z(camera) + vars_.get(3648, camera_offsets).as_flt() +
                                 vars_.get_scalar(3740).as_flt() - z(slot)) / 100.0);
    const auto mix_x = vars_.get(3412, slot).as_flt() / 100.0;
    const auto mix_y = vars_.get(3413, slot).as_flt() / 100.0;
    const auto center_x = vars_.get(3402, slot).as_flt();
    const auto center_y = vars_.get(3403, slot).as_flt();
    const bool emulated_surface = vars_.get_scalar(113).as_int() == 0;
    const auto width = vars_.get_scalar(emulated_surface ? 3672 : 1031).as_int();
    const auto height = vars_.get_scalar(emulated_surface ? 3673 : 1032).as_int();
    const double pose[] = {
        ((x(slot) - center_x * scale_x / 100.0 -
           (x(camera) + vars_.get(3646, camera_offsets).as_flt()) * mix_x) * zoom +
         vars_.get(3428, slot).as_flt() * mix_x + width * 0.5) * 100.0,
        ((y(slot) - center_y * scale_y / 100.0 -
           (y(camera) + vars_.get(3647, camera_offsets).as_flt()) * mix_y) * zoom +
         vars_.get(3429, slot).as_flt() * mix_y + height * 0.5) * 100.0,
        scale_x * zoom * 100.0, scale_y * zoom * 100.0,
    };
    for (double value : pose)
        if (!std::isfinite(value) || std::abs(value) > 100000000.0) return {};
    if (width <= 0 || height <= 0 || pose[2] < 1 || pose[3] < 1) return {};
    return {int64_t(pose[0]), int64_t(pose[1]), int64_t(pose[2]), int64_t(pose[3])};
}

void Vm::h_return(Task& t, const ystb::Cmd& c, size_t pc) {
    EvalCtx ctx;
    // 先在 callee 语境求值 R 参数，再恢复调用方数组，最后写入 R（手册: 嵌套每层保持）
    return_values_.clear();
    const auto& params = param_args_[c.code];
    for (const auto& a : c.args) {
        if (a.id >= params.size() || !params[a.id].kind) continue;
        const auto [kind, slot] = params[a.id];
        Value v = eval(a.expr, ctx);
        uint16_t arr = (kind == 1) ? slots_.rint : (kind == 2) ? slots_.rflt : slots_.rstr;
        if (notes_on_) note("ret " + yscm_.cmds[c.code].args[a.id].name + "=" + v.as_str());
        return_values_.push_back({arr, slot, std::move(v)});
    }
    if (t.gosub.empty()) {
        // 手册: RETURN 到达（GOSUB 嵌套为空）→ 任务消滅
        if (notes_on_) note("RETURN —— 任务消滅（" + t.id + "）");
        t.ended = true;
        t.pc = pc + 1;
        return;
    }
    GosubFrame f = std::move(t.gosub.back()); t.gosub.pop_back();
    restore_parrays(f);   // 手册: GOSUB 嵌套每层保持（返回恢复调用方数组;
                                        // R 值在恢复后写入, 不被覆盖）
    for (const auto& result : return_values_)
        vars_.set_elem(result.id, result.slot, result.value);
    t.iscr = f.iscr; t.pc = f.return_pc;
    t.restore_control(f);
    if (notes_on_) note("return -> " + std::to_string(t.iscr) + ":" + std::to_string(t.pc));
    (void)pc;
}

bool Vm::skip_empty_chords(Task& task, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") || std::getenv("YURIS_VM_HOT_FRAMES");
    if (disabled || trace_on() || notes_on_ || perf_ || task.loop_stack.empty()) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.lc < 1 || loop.lc > 8 || loop.remaining != 9-loop.lc ||
        !lc || lc->typ != 1 || lc->i != loop.lc) return false;
    const auto& cmds = script_cache_[task.iscr]->cmds;
    const auto& keys = cmds[pc+3].args[0].expr;
    const auto* row = vars_.value_at(keys[1].idx, -1);
    const auto* shape = vars_.slot_of(keys[0].idx);
    if (!row || row->typ != 1 || row->i < 0 || !shape || shape->dims.size() != 2 ||
        shape->dims[1] < 8 || row->i > (INT64_MAX-7) / shape->dims[1]) return false;
    const auto base = row->i * shape->dims[1];
    auto next = loop.lc;
    while (next <= 8) {
        const auto* count = vars_.value_at(keys[0].idx, base + next-1);
        if (count && count->typ != 0 && (count->typ != 1 || count->i != 0)) break;
        ++next;
    }
    const auto skipped = uint64_t(next - loop.lc);
    if (skipped < 2) return false;
    // The normal LET ignores scalar writes to arrays. Keep it for ambiguous slots.
    for (size_t offset = 0; offset < 3; ++offset) {
        const auto id = cmds[pc+offset].args[0].expr[0].idx;
        if (!vars_.value_at(id, -1) || !vars_.is_scalar(id)) return false;
    }
    const auto extra = 7 * skipped - 1;
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;
    const size_t end = cmds[loop.loop_pc].args[1].size;
    for (size_t i : {pc, pc+1, pc+2, pc+3, end-4, end-1, end})
        stats_counts_[cmds[i].code] += skipped - (i == pc ? 1 : 0);
    empty_chord_steps_ += extra;
    steps_ += extra;
    task.steps_in_frame += extra;
    vars_.set_elem(cmds[pc].args[0].expr[0].idx, -1, Value::Int(next-1));
    vars_.set_elem(cmds[pc+1].args[0].expr[0].idx, -1, Value::Int(0));
    vars_.set_elem(cmds[pc+2].args[0].expr[0].idx, -1, Value::Int(0));
    if (next == 9) {
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = end+1;
    } else {
        vars_.set_elem(48, -1, Value::Int(next));
        loop.remaining -= skipped;
        loop.lc = next;
    }
    return true;
}

bool Vm::skip_dormant_effects(Task& task, const ystb::Cmd& cmd, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") ||
                                 std::getenv("YURIS_VM_HOT_FRAMES");
    if (disabled || trace_on() || notes_on_ || perf_ || task.loop_stack.empty()) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.remaining < 4 || loop.lc < 1 ||
        !lc || lc->typ != 1 || lc->i != loop.lc) return false;
    const auto& cmds = script_cache_[task.iscr]->cmds;
    const auto* refresh = vars_.value_at(cmds[pc+2].args[0].expr[0].idx, -1);
    if (refresh && (refresh->typ != 1 || refresh->i)) return false;
    const auto slot_id = cmd.args[0].expr[0].idx;
    const auto map_id = cmds[pc+1].args[0].expr[0].idx;
    const auto& lookup = cmds[pc+1].args[1].expr;
    const auto& status = cmds[pc+5].args[0].expr;
    const auto status_id = status[0].idx;
    const auto lookup_id = lookup[0].idx;
    if (status_id == slot_id || status_id == map_id || lookup_id == slot_id ||
        lookup_id == map_id || status_id == 48 || lookup_id == 48) return false;
    const auto& store = vars_.store_ref();
    const auto slot = store.find(slot_id);
    const auto mapped = store.find(map_id);
    if (slot == store.end() || slot->second.size() != 1 ||
        mapped == store.end() || mapped->second.size() != 1) return false;
    for (auto id : {status_id, lookup_id}) {
        const auto* declared = vars_.slot_of(id);
        if (declared && declared->dims.size() > 1) return false;
    }

    const size_t middle = cmds[pc+5].args[2].size;
    const size_t last = cmds[loop.loop_pc].args[1].size;
    const int64_t active = status[3].imm;
    const int64_t finished = cmds[middle+1].args[0].expr[3].imm;
    const auto first = loop.lc;
    const auto limit = std::min<uint64_t>({uint64_t(loop.remaining), 512,
        (frame_quota_ - task.steps_in_frame + 1) / 9, (max_steps_ - steps_ + 1) / 9});
    if (first > INT64_MAX - int64_t(limit)) return false;
    auto next = first;
    for (; next < first + int64_t(limit); ++next) {
        const auto* val = vars_.value_at(status_id, next);
        if (!val || val->typ != 1 || val->i == active || val->i == finished) break;
    }
    const auto skipped = next - first;
    if (skipped < 4) return false;
    vars_.set_elem(slot_id, -1, Value::Int(next - 1));
    vars_.set_elem(map_id, -1, vars_.get(lookup_id, next - 1));
    for (size_t i : {pc, pc+1, pc+2, pc+4, pc+5, middle, middle+1, last-1, last})
        stats_counts_[cmds[i].code] += skipped - (i == pc ? 1 : 0);
    const auto extra = uint64_t(skipped * 9 - 1);
    steps_ += extra;
    task.steps_in_frame += extra;
    if (skipped == loop.remaining) {
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = last + 1;
    } else {
        vars_.set_elem(48, -1, Value::Int(next));
        loop.remaining -= skipped;
        loop.lc = next;
        task.pc = pc;
    }
    return true;
}

void Vm::h_let(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.vm_search == ystb::Cmd::Search::EmptyChord && skip_empty_chords(t, pc)) return;
    if (c.vm_search == ystb::Cmd::Search::DormantEffect && skip_dormant_effects(t, c, pc)) return;
    if (c.vm_search == ystb::Cmd::Search::EffectRowsWithCursor && skip_effect_rows(t, c, pc)) return;
    if (c.args.size() < 2) { note("LET 异常参数数"); t.pc = pc + 1; return; }
    EvalCtx ctx;
    LRef lv = eval_lvalue(c.args[0].expr);
    Value rhs = eval(c.args[1].expr, ctx);
    if (lv.ok) {
        if (c.args[0].aop == 0) {          // fill21: 普通赋值跳过 combine/旧值读取
            vars_.set_elem(lv.ivar, lv.flat, rhs);
            if (notes_on_)
                note("var[" + std::to_string(lv.ivar) + "][" + std::to_string(lv.flat) +
                     "] <- " + rhs.as_str());
        } else {
            Value cur = vars_.get(lv.ivar, lv.flat);
            Value out = combine(c.args[0].aop, cur, rhs);
            vars_.set_elem(lv.ivar, lv.flat, out);
            // note 记复合赋值后的最终值（fill8 教训: 曾记 rhs 操作数, aop+= 时 "var <- 1"
            // 实为 "+=1", var1384 计数链被误读为恒 1 浪费一轮取证）
            if (notes_on_)
                note("var[" + std::to_string(lv.ivar) + "][" + std::to_string(lv.flat) +
                     "] <- " + cur.as_str() + " -> " + out.as_str());
        }
    }
    t.pc = pc + 1;
}

void Vm::h_vardef(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.args.size() < 2) { note("vardef 异常参数数"); t.pc = pc + 1; return; }
    EvalCtx ctx;
    LRef lv = eval_lvalue(c.args[0].expr);
    Value init = eval(c.args[1].expr, ctx);
    if (lv.ok) {
        if (const auto* slot = vars_.slot_of(lv.ivar)) {
            if (slot->decl_typ == 1 && init.typ != 1) init = Value::Int(init.as_int());
            else if (slot->decl_typ == 2 && init.typ != 2) init = Value::Flt(init.as_flt());
            else if (slot->decl_typ == 3 && init.typ != 3) init = Value::Str(init.as_str());
        }
        vars_.set_elem(lv.ivar, lv.flat, init);
        if (notes_on_) note("def var[" + std::to_string(lv.ivar) + "] <- " + init.as_str());
    }
    t.pc = pc + 1;
}

void Vm::prepare_dialogue_assets(uint32_t script, size_t first, bool effects_only) const {
    bool need_effect = bool(display_->prepare_effect);
    const bool prepare_images = !effects_only && bool(display_->prepare_scene_image);
    int stands_remaining = prepare_images ? 3 : 0;
    bool need_cut = prepare_images;
    bool need_wipe = prepare_images;
    if ((!need_effect && !prepare_images) || script >= script_cache_.size() || !script_cache_[script]) return;
    const auto& cmds = script_cache_[script]->cmds;
#ifdef YNX_MAID_READABLE
    // Warm at most one new background per dialogue. A dynamic chapter
    // dispatch often goes to the next volume script. Speculate on its images
    // only, without evaluating jumps or advancing the VM.
    if (prepare_images) {
        auto warm = [&](const auto& list, size_t begin, size_t span) {
            const auto stop = std::min(list.size(), begin + span);
            for (size_t pc = begin; pc < stop; ++pc) {
                const auto& cmd = list[pc];
                auto h = handler_for(cmd);
                if (h == &Vm::h_return || h == &Vm::h_end) break;
                if (h == &Vm::h_go) return !cmd.args.empty() && cmd.args.front().expr.size()>1;
                if (h != &Vm::h_gosub || cmd.args.empty()) continue;
                const auto& label = cmd.args.front().expr;
                if (label.size()!=1 || label.front().op!=ystb::Op::STR ||
                    ystb::str_token_value(label.front().raw)!="MAC.BG") continue;
                const auto& params = param_args_[cmd.code];
                for (const auto& a : cmd.args) {
                    if (a.id >= params.size() || params[a.id].kind!=3 || params[a.id].slot!=1 ||
                        a.expr.size()!=1 || a.expr.front().op!=ystb::Op::STR) continue;
                    auto file = ystb::str_token_value(a.expr.front().raw);
                    if (!file.empty() && display_->prepare_scene_image(file, SceneImage::Background)) return false;
                }
            }
            return false;
        };
        if (warm(cmds, first, 240) && script+1 < script_cache_.size() && script_cache_[script+1])
            warm(script_cache_[script+1]->cmds, 0, 32);
    }
#endif
    // A short linear look ahead during the current page's input wait. Read
    // literal arguments only: no script calls, variable evaluation, or playback.
    const auto limit = std::min(cmds.size(), first + 40);
    for (size_t pc = first; pc < limit && (need_effect || stands_remaining || need_cut || need_wipe); ++pc) {
        const auto& cmd = cmds[pc];
        const auto handler = handler_for(cmd);
        if (handler == &Vm::h_word || handler == &Vm::h_return || handler == &Vm::h_end ||
            handler == &Vm::h_go) return;
        bool stand = false;
        bool cut = false, wipe = false;
        if (handler == &Vm::h_gosub) {
            if (cmd.args.empty()) continue;
            const auto& label = cmd.args.front().expr;
            if (label.size() != 1 || label.front().op != ystb::Op::STR) continue;
            const auto name = ystb::str_token_value(label.front().raw);
            stand = stands_remaining > 0 && name == "es.STEXEC";
            cut = need_cut && name == "es.SP.CG.SET";
            wipe = need_wipe && name == "MAC.FIN";
            if (!stand && !cut && !wipe && (!need_effect || name != "es.SND")) continue;
        } else if (!need_effect || handler != &Vm::h_sound) continue;
        for (const auto& arg : cmd.args) {
            if (arg.kind != ystb::ArgKind::Expr || arg.expr.size() != 1 ||
                arg.expr.front().op != ystb::Op::STR) continue;
            if (handler == &Vm::h_sound) {
                const auto& names = yscm_.cmds[cmd.code].args;
                if (arg.id >= names.size() || names[arg.id].name != "FILE") continue;
            } else {
                const auto& params = param_args_[cmd.code];
                // These SDK calls take the asset name in PSTR2.
                if (arg.id >= params.size() || params[arg.id].kind != 3 || params[arg.id].slot != 2)
                    continue;
            }
            const auto asset = ystb::str_token_value(arg.expr.front().raw);
            if (asset.empty()) continue;
            if (cut && asset.find("_cut") == std::string::npos) continue;
            const bool prepared = stand || cut || wipe
                ? display_->prepare_scene_image(asset, stand ? SceneImage::Stand :
                                                      cut ? SceneImage::Cut : SceneImage::Wipe)
                : display_->prepare_effect(asset);
            if (prepared) {
                if (stand) --stands_remaining;
                else if (cut) need_cut = false;
                else if (wipe) need_wipe = false;
                else need_effect = false;
                break;
            }
        }
    }
}

static size_t cp932_char_len(const std::string& s);

int64_t Vm::eris_value(uint16_t table, size_t row, size_t column) const {
    const auto* slot = vars_.slot_of(table);
    if (!slot || slot->dims.size() != 2 || row >= slot->dims[0] || column >= slot->dims[1]) return 0;
    const auto* value = vars_.value_at(table, row * slot->dims[1] + column);
    return value && value->typ == 1 ? value->i : 0;
}

bool Vm::eris_dialogue(const Task& task) const {
    if (task.id != "es.ScenarioScript") return false;
    if (!eris_dialogue_sdk_) {
        // Only bridge SDK layouts whose control and history variables match.
        auto writes = [&](const char* name, size_t offset, uint16_t var) {
            const auto* label = find_label(name);
            if (!label || label->iscr >= script_cache_.size()) return false;
            const auto* script = script_cache_[label->iscr];
            const auto pos = size_t(label->pos) + offset;
            if (!script || pos >= script->cmds.size()) return false;
            const auto& cmd = script->cmds[pos];
            return handler_for(cmd) == &Vm::h_let && !cmd.args.empty() &&
                   !cmd.args[0].expr.empty() && cmd.args[0].expr.front().idx == var;
        };
        eris_dialogue_sdk_ = writes("ES.AUTO.LOOP", 6, 1124) &&
                             writes("ES.SKIP.LOOP", 6, 1123) &&
                             writes("es.LOG.W.NMTX", 5, 2448);
        if (*eris_dialogue_sdk_) {
            eris_log_older_ = find_label("ES.LOG.Down");
            eris_log_newer_ = find_label("ES.LOG.Up");
            eris_log_jump_ = find_label("ES.LOGJUMPLOAD");
            eris_log_init_ = find_label("ES.LOG.INIT0");
            eris_log_voice_ = find_label("ES.LOG.VOICEPLAY");
            eris_load_ = find_label("es.Load");
        }
    }
    return *eris_dialogue_sdk_;
}

bool Vm::advance_dialogue(Task& task, uint32_t elapsed_ms) {
    if (input_state_.dialogue_paused) return false;
#ifdef YNX_MAID_READABLE
    // MAIDMATE's ERIS layout uses a different script table and control flags.
    const auto* mode = vars_.get_str_ref(1037, -1);
    if (!mode || *mode!="ES.GAMEMAIN" || !vars_.get_scalar(1114).as_int()) {
        task.auto_elapsed_ms = 0;
        return false;
    }
    const auto dwell = uint32_t((std::clamp<int64_t>(eris_value(1129,120,2),0,225)+25)*20);
#else
    const auto skip = vars_.get_scalar(1123).as_int();
    const auto automatic = vars_.get_scalar(1124).as_int();
    if ((!skip && !automatic) || !eris_dialogue(task)) {
        task.auto_elapsed_ms = 0;
        return false;
    }
    const auto* screen = vars_.get_str_ref(1047, -1);
    const auto* overlay = vars_.get_str_ref(1211, -1);
    if (!screen || *screen != "ES.GAMEMAIN" || (overlay && *overlay == "ES.CONFIG")) return false;
    if (skip) {
        // es.TX.CLICK.PRE and CLICKWAIT apply the configured unread policy.
        if (task.dialogue_read || eris_value(1139, 110, 4) == 1)
            return true;
        vars_.set_elem(1123, -1, Value::Int(0));
        vars_.set_elem(1133, -1, Value::Int(0));
        return false;
    }
    const auto dwell = uint32_t((std::clamp<int64_t>(eris_value(1139, 120, 2), 0, 225) + 25) * 20);
#endif
    task.auto_elapsed_ms += std::min(elapsed_ms, dwell - std::min(dwell, task.auto_elapsed_ms));
    if (task.auto_elapsed_ms < dwell) return false;
    if (display_->dialogue_revealed && !display_->dialogue_revealed()) return false;
    for (const auto& [id, layer] : snd_layers_) {
        if (id.rfind("VO/", 0) == 0 && layer.playing && layer.loop > 0 && display_->query_sound_playing &&
            display_->query_sound_playing(id)) return false;
    }
    static const bool log = std::getenv("YURIS_TEXT_LOG") != nullptr;
    if (log) std::cerr << "[dialogue-auto] f=" << frames_ << " pc=" << task.pc << " dwell=" << dwell << '\n';
    return true;
}

void Vm::append_eris_history(const std::string& text) {
    const auto limit = std::clamp<int64_t>(eris_value(1136, 21, 5), 0, 500);
    if (!limit || text.empty()) return;
    const auto count = std::clamp<int64_t>(vars_.get_scalar(2446).as_int() + 1, 1, limit);
    constexpr std::string_view name_open = "\x81\x79", name_close = "\x81\x7a";
    std::string name;
    size_t start = 0;
    if (text.compare(0, name_open.size(), name_open) == 0) {
        const size_t end = text.find(name_close, name_open.size());
        if (end != std::string::npos) {
            name = text.substr(name_open.size(), end - name_open.size());
            start = end + name_close.size();
        }
    }
    auto body = text.substr(start);
    // LOG.DRAWMAIN takes the CP932 text and a parallel per-character format
    // string. Plain WORD text uses the normal format for every character.
    vars_.set_elem(2450, 0, Value::Str(std::string(cp932_char_len(body), '1')));
    vars_.set_elem(2448, 0, Value::Str(std::move(body)));
    vars_.set_elem(2449, 0, Value::Str(std::move(name)));
    vars_.set_elem(2451, 0, Value::Str(std::move(history_voice_)));
    history_voice_.clear();
    vars_.set_elem(2452, 0, Value::Int(history_next_id_));
    for (uint16_t id : {2448, 2449, 2450, 2451, 2452, 2456})
        vars_.prepend_row(id, 1, size_t(count + 1));
    for (uint16_t id : {2453, 2454, 2455})
        vars_.prepend_row(id, 8, size_t(count + 1));
    vars_.set_elem(2446, -1, Value::Int(count));
    const auto limit_scroll = std::max<int64_t>(0, vars_.get_scalar(2443).as_int());
    vars_.set_elem(2445, -1, Value::Int(std::clamp<int64_t>(vars_.get_scalar(2445).as_int() + 1, 0, limit_scroll)));
    const auto* settings = vars_.slot_of(1139);
    if (settings && settings->dims.size() == 2 && settings->dims[0] > 98 && settings->dims[1] > 1)
        vars_.set_elem(1139, 98 * settings->dims[1] + 1,
                       Value::Int(std::clamp<int64_t>(eris_value(1139, 98, 1) + 1, 0, limit)));
    vars_.set_elem(2491, -1, Value::Int(0));
    capture_history_position(history_next_id_++);
}

void Vm::capture_history_position(int64_t id) {
    static const bool measure = std::getenv("YURIS_VM_TASK_TIMES") != nullptr;
    using Clock = std::chrono::steady_clock;
    const auto start = measure ? Clock::now() : Clock::time_point{};
    int64_t slowest_us = 0;
    uint16_t slowest_var = 0;
    size_t scanned_values = 0;
    HistoryPosition position;
    position.id = id;
    position.clock = vars_.get(1, 1).as_int();
    position.jump_count = eris_value(1139, 98, 1);
    const auto& store = vars_.store_ref();
    position.values.reserve(store.size());
    if (!store.empty() && store.rbegin()->first >= history_values_.size())
        history_values_.resize(size_t(store.rbegin()->first) + 1);
    for (const auto& [var, values] : store) {
        // Rewind keeps the live preferences and read flags. The recorded jump count is restored separately.
        if (values.empty() || var == 1139 || var == 1142 || var == 1143) continue;
        auto& cached = history_values_[var];
        const auto revision = vars_.generation(var);
        auto block = revision == cached.first ? cached.second.lock() : nullptr;
        if (!block) {
            const auto pack_start = measure ? Clock::now() : Clock::time_point{};
            scanned_values += values.size();
            auto* copy = new HistoryValues;
            copy->size = values.size();
            copy->runs.emplace_back(0, values.front());
            for (size_t i = 1; i < values.size(); ++i) {
                const auto& v = values[i];
                const auto& previous = copy->runs.back().second;
                if (v.typ != previous.typ || v.i != previous.i || v.ref_ivar != previous.ref_ivar ||
                    (v.typ == 2 && std::memcmp(&v.f, &previous.f, sizeof(v.f)) != 0) ||
                    (v.typ == 3 && v.s != previous.s)) copy->runs.emplace_back(i, v);
            }
            size_t bytes = sizeof(HistoryValues) + sizeof(copy->runs.front()) * copy->runs.capacity();
            for (const auto& run : copy->runs)
                if (run.second.typ == 3) bytes += run.second.s.size();
            *history_value_bytes_ += bytes;
            block = std::shared_ptr<const HistoryValues>(copy, [charge = history_value_bytes_, bytes](const auto* data) {
                delete data;
                *charge -= bytes;
            });
            cached = {revision, block};
            if (measure) {
                const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - pack_start).count();
                if (us > slowest_us) { slowest_us = us; slowest_var = var; }
            }
        }
        position.values.emplace_back(var, std::move(block));
    }
    const auto packed = measure ? Clock::now() : Clock::time_point{};
    position.lengths = vars_.live1_ref();
    position.tasks = tasks_;
    position.order = task_order_;
    position.layers = cg_layers_;
    position.sounds = snd_layers_;
    const std::string selected_voices = ">" + vars_.get(2451, 1).as_str() + ">";
    for (auto& [sound_id, sound] : position.sounds) {
        if (sound.loop == 0) continue;
        sound.playing = sound.playing && sound_id.rfind("VO/", 0) == 0 &&
                        selected_voices.find(">" + sound.file + ">") != std::string::npos;
    }
    position.backlog = back_log_;
    position.text = cur_text_;
    position.speaker = cur_speaker_;
    position.text_wait = text_wait_ms_;
    position.parameters = parameter_presence_;
    history_positions_.push_back(std::move(position));
    constexpr size_t max_positions = 100;
    constexpr size_t variable_budget = 48 * 1024 * 1024;
    while (history_positions_.size() > max_positions ||
           (history_positions_.size() > 1 && *history_value_bytes_ > variable_budget))
        history_positions_.pop_front();
    static const bool log_history = std::getenv("YURIS_TEXT_LOG") != nullptr;
    if (log_history)
        std::cerr << "[history-store] f=" << frames_ << " id=" << id << " positions="
                  << history_positions_.size() << " var_bytes=" << *history_value_bytes_ << '\n';
    if (measure) {
        const auto finish = Clock::now();
        std::cerr << "[history-profile] f=" << frames_
                  << " vars_us=" << std::chrono::duration_cast<std::chrono::microseconds>(packed - start).count()
                  << " state_us=" << std::chrono::duration_cast<std::chrono::microseconds>(finish - packed).count()
                  << " values=" << scanned_values << " slow_var=" << slowest_var << " slow_us=" << slowest_us << '\n';
    }
}

void Vm::expire_history_positions() {
    const auto count = std::clamp<int64_t>(vars_.get_scalar(2446).as_int(), 0, 500);
    for (int64_t row = 1; row <= count; ++row) {
        const auto id = vars_.get(2452, row).as_int();
        if (id >= 0 && (history_positions_.empty() || id < history_positions_.front().id ||
                        id > history_positions_.back().id))
            vars_.set_elem(2452, row, Value::Int(-1));
    }
}

void Vm::select_history_voice(int64_t row) {
    if (row < 1 || row > 14) return;
    const auto* voices = vars_.get_str_ref(2459, row);
    if (!voices || voices->empty()) return;
    const bool stop = row == history_replay_row_ && !history_replay_file_.empty();
    stop_history_voice();
    if (stop) return;
    size_t start = 0;
    while (start < voices->size() && history_replay_queue_.size() < 10) {
        const auto end = voices->find('>', start);
        if (end != start) history_replay_queue_.push_back(voices->substr(start, end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    history_replay_row_ = row;
    update_history_voice();
}

void Vm::stop_history_voice() {
    if (display_->on_sound && !history_replay_file_.empty())
        display_->on_sound("VO/HISTORY", history_replay_file_, 0, 1, 256, 0);
    history_replay_file_.clear();
    history_replay_queue_.clear();
    history_replay_row_ = 0;
}

void Vm::update_history_voice() {
    if (!history_replay_row_) return;
    const auto* screen = vars_.get_str_ref(1047, -1);
    const auto* overlay = vars_.get_str_ref(1211, -1);
    if (!display_->on_sound || !screen || *screen != "ES.LOG" ||
        (overlay && *overlay == "ES.LOGJUMPCONF")) {
        stop_history_voice();
        return;
    }
    if (!history_replay_file_.empty() && display_->query_sound_playing &&
        display_->query_sound_playing("VO/HISTORY")) return;
    history_replay_file_.clear();
    if (history_replay_queue_.empty()) {
        history_replay_row_ = 0;
        return;
    }
    history_replay_file_ = std::move(history_replay_queue_.front());
    history_replay_queue_.pop_front();
    display_->on_sound("VO/HISTORY", history_replay_file_, 1, 1, 256, 0);
}

void Vm::route_history_voice_click() {
    if (input_state_.mouse_l <= 0) {
        history_voice_press_row_ = 0;
        return;
    }
    if (history_voice_press_row_ < 0 || !eris_log_voice_ || !display_->cg_size) return;
    const auto* screen = vars_.get_str_ref(1047, -1);
    const auto* overlay = vars_.get_str_ref(1211, -1);
    if (!screen || *screen != "ES.LOG" || (overlay && *overlay == "ES.LOGJUMPCONF")) return;
    if (!history_voice_press_row_) {
        history_voice_press_row_ = -1;
        const auto rows = std::clamp<int64_t>(vars_.get_scalar(2442).as_int(), 0, 12) + 2;
        for (int row = 1; row <= rows && history_voice_press_row_ < 0; ++row) {
            const auto* voice = vars_.get_str_ref(2459, row);
            if (!voice || voice->empty()) continue;
            for (int state = 1; state <= 4; ++state) {
                const auto it = cg_layers_.find("LOG.VO" + std::to_string(state) + std::to_string(row));
                if (it == cg_layers_.end()) continue;
                const auto& layer = it->second;
                const auto x = input_state_.mouse_x - layer.x;
                const auto y = input_state_.mouse_y - layer.y;
                if (!layer.visible || layer.alpha <= 0 || x < 0 || y < 0) continue;
                int64_t w = 0, h = 0;
                if (display_->cg_size(layer.file, w, h) && x < w && y < h) {
                    history_voice_press_row_ = row;
                    select_history_voice(row);
                    break;
                }
            }
        }
    }
    if (history_voice_press_row_ > 0) {
        vars_.set_elem(147, -1, Value::Int(3));
        input_state_.menu_confirm = true;
    }
}

bool Vm::restore_history_position() {
    if (!history_pending_id_) return false;
    const auto id = history_pending_id_;
    history_pending_id_ = 0;
    const auto hit = std::find_if(history_positions_.begin(), history_positions_.end(),
                                 [id](const auto& entry) { return entry.id == id; });
    if (hit == history_positions_.end()) return false;
    const auto& position = *hit;
    stop_history_voice();

    std::map<uint16_t, std::vector<Value>> values;
    for (const auto& [var, block] : position.values) {
        auto& restored = values[var];
        restored.reserve(block->size);
        for (size_t run = 0; run < block->runs.size(); ++run) {
            const auto& [start, value] = block->runs[run];
            const size_t end = run + 1 < block->runs.size() ? block->runs[run + 1].first : block->size;
            restored.insert(restored.end(), end - start, value);
        }
    }
    for (uint16_t global : {1139, 1142, 1143}) {
        const auto current = vars_.store_ref().find(global);
        if (current != vars_.store_ref().end()) values[global] = current->second;
    }
    vars_.restore_runtime(values, position.lengths, vars_.total_sets);
    if (const auto* settings = vars_.slot_of(1139);
        settings && settings->dims.size() == 2 && settings->dims[0] > 98 && settings->dims[1] > 1)
        vars_.set_elem(1139, 98 * settings->dims[1] + 1, Value::Int(position.jump_count));
    for (uint16_t mode : {1123, 1124, 1133}) vars_.set_elem(mode, -1, Value::Int(0));
    parameter_presence_ = position.parameters;
    tasks_ = position.tasks;
    task_order_ = position.order;
    if (const auto found = tasks_.find("es.ScenarioScript"); found != tasks_.end()) {
        auto& story = found->second;
        const auto* script = story.iscr < script_cache_.size() ? script_cache_[story.iscr] : nullptr;
        if (script && story.pc < script->cmds.size()) {
            const auto& next = script->cmds[story.pc];
            if (handler_for(next) == &Vm::h_returncode) {
                h_returncode(story, next, story.pc);
                story.dialogue_read = true;
            }
        }
    }

    if (display_->on_cg_end)
        for (const auto& [layer_id, layer] : cg_layers_)
            if (!position.layers.count(layer_id)) display_->on_cg_end(layer_id);
    for (const auto& [layer_id, layer] : position.layers) {
        const auto previous = cg_layers_.find(layer_id);
        if (display_->on_cg_load && !layer.file.empty() &&
            (previous == cg_layers_.end() || previous->second.file != layer.file))
            display_->on_cg_load(layer_id, layer.file);
        if (display_->on_cg_attr) display_->on_cg_attr(layer);
        if (layer.image && display_->on_cg_image) display_->on_cg_image(layer_id, layer.image);
    }
    cg_layers_ = position.layers;
    if (display_->on_sound) {
        for (const auto& [sound_id, sound] : snd_layers_) {
            const auto old = position.sounds.find(sound_id);
            if (sound.loop == 0 && old != position.sounds.end() && old->second.playing &&
                old->second.file == sound.file) continue;
            if (!sound.file.empty()) display_->on_sound(sound_id, sound.file, 0, sound.loop, sound.volume, 0);
        }
        for (const auto& [sound_id, sound] : position.sounds) {
            const auto current = snd_layers_.find(sound_id);
            const bool continuing = sound.loop == 0 && current != snd_layers_.end() &&
                current->second.playing && current->second.file == sound.file;
            if (sound.playing && !continuing && !sound.file.empty() &&
                (sound.loop == 0 || sound_id.rfind("VO/", 0) == 0))
                display_->on_sound(sound_id, sound.file, 1, sound.loop, sound.volume, 0);
        }
    }
    snd_layers_ = position.sounds;
    back_log_ = position.backlog;
    cur_text_ = position.text;
    cur_speaker_ = position.speaker;
    text_wait_ms_ = position.text_wait;
    if (display_->on_text) display_->on_text(cur_text_);
    history_clock_offset_ = uint32_t(input_state_.os_time[1]) - uint32_t(position.clock);
    history_release_input_ = true;
    history_voice_.clear();
    while (history_positions_.back().id > id) history_positions_.pop_back();
    history_values_.clear();
    if (std::getenv("YURIS_TEXT_LOG")) {
        const auto* story = find_task("es.ScenarioScript");
        std::cerr << "[history-jump] f=" << frames_ << " id=" << id
                  << " script=" << (story ? story->iscr : 0) << " pc=" << (story ? story->pc : 0) << '\n';
    }
    return true;
}

void Vm::h_word(Task& t, const ystb::Cmd& c, size_t pc) {
    // 文本行 = 让出点之一（手册: 表示テキストで休憩）
    // 官方手册 svariable.html: $_TEXT(@122, YSCD 494 实名) = 当前表示テキスト —— WORD
    // 收到文本即写入, 为显示钩子/BACKLOG 合流做准备。
    if (c.args.empty() || c.args[0].kind != ystb::ArgKind::Word) { t.pc = pc + 1; return; }
    std::string shown;
    const Bytes& w = c.args[0].word;
    if (hooks_.word_text) shown = hooks_.word_text(t.iscr, w.data(), w.size());
    else if (hooks_.cp932) shown = hooks_.cp932(w.data(), w.size());
    else shown = "(raw " + std::to_string(w.size()) + "B)";
    vars_.set_elem(122, -1, Value::Str(shown));          // $_TEXT
    if (display_->on_text) display_->on_text(shown);
    trace("text: " + shown);
    // backlog（填充#4）: 去重连续空行, 上限 400 条
    cur_text_ = shown;
    // Discover the SDK's save position variable from its own TASKINFO.
    if (t.id == "es.ScenarioScript") {
        const auto* label = find_label("es.POSDATA.SET");
        const auto* script = label && label->iscr < script_cache_.size() ? script_cache_[label->iscr] : nullptr;
        if (script) {
            for (size_t i = label->pos; i < script->cmds.size() && i < size_t(label->pos)+8; ++i) {
                const auto& op = script->cmds[i];
                if (handler_for(op) == &Vm::h_return) break;
                if (handler_for(op) != &Vm::h_taskinfo || op.args.size() != 3) continue;
                const auto& key = op.args.front().expr;
                const auto& dst = op.args.back().expr;
                if (key.size() == 1 && key.front().op == ystb::Op::VAR &&
                    vars_.get_scalar(key.front().idx).as_str() == t.id &&
                    dst.size() == 1 && dst.front().op == ystb::Op::VAR &&
                    vars_.is_scalar(dst.front().idx) && vars_.slot_of(dst.front().idx) &&
                    vars_.slot_of(dst.front().idx)->decl_typ == 3)
                    vars_.set_elem(dst.front().idx, -1, Value::Str(std::to_string(t.iscr) + ":" + std::to_string(pc)));
                break;
            }
        }
    }
    if (!shown.empty() && (back_log_.empty() || back_log_.back() != shown)) {
        back_log_.push_back(shown);
        if (back_log_.size() > 400) back_log_.erase(back_log_.begin());
    }
    t.pc = pc + 1;
    t.wait_input = true;                                 // 文本显示后等待点击（输入桥推进）
    t.auto_elapsed_ms = 0;
    t.dialogue_read = false;
    if (eris_dialogue(t)) {
        const auto& commands = script_cache_[t.iscr]->cmds;
        if (t.pc < commands.size() && handler_for(commands[t.pc]) == &Vm::h_returncode &&
            !commands[t.pc].args.empty()) {
            const auto line = commands[t.pc].args.front().id;
            const auto mask = eris_value(1142, t.iscr, line / 63);
            t.dialogue_read = (uint64_t(mask) & (uint64_t(1) << (line % 63))) != 0;
        }
        if (!shown.empty()) append_eris_history(std::string(w.begin(), w.end()));
    }
    if (!shown.empty()) prepare_dialogue_assets(t.iscr, t.pc);
}

void Vm::h_returncode(Task& t, const ystb::Cmd& c, size_t pc) {
    uint32_t v = c.args.empty() ? 0 : c.args[0].size;
    if (v > 1) note("RETURNCODE 异常值 " + std::to_string(v) + "（T12 监控）");
    note("yield(" + std::to_string(v) + ") —— 等待点击");
    if (!c.args.empty() && eris_dialogue(t)) {
        const auto* slot = vars_.slot_of(1142);
        const auto line = c.args.front().id;
        if (slot && slot->dims.size() == 2 && t.iscr < slot->dims[0] && line / 63 < slot->dims[1]) {
            const auto mask = uint64_t(1) << (line % 63);
            const auto old = uint64_t(eris_value(1142, t.iscr, line / 63));
            if (!(old & mask)) {
                vars_.set_elem(1142, t.iscr * slot->dims[1] + line / 63, Value::Int(int64_t(old | mask)));
                vars_.set_elem(1143, -1, Value::Int(1));
            }
        }
    }
    t.wait_input = true;                                 // 假输入推进后继续
    t.pc = pc + 1;
}

bool Vm::is_background_wait(const Task& task) const {
    if (task.id == system_task_id_ || task.gosub.size() < 2) return false;
    auto called = [&](const GosubFrame& frame) -> const meta::YslbLbl* {
        if (!frame.return_pc || frame.iscr >= script_cache_.size()) return nullptr;
        const auto* script = script_cache_[frame.iscr];
        const auto pc = frame.return_pc - 1;
        if (!script || pc >= script->cmds.size()) return nullptr;
        const auto it = literal_calls_.find(&script->cmds[pc]);
        return it == literal_calls_.end() ? nullptr : it->second;
    };
    const auto* wait = called(task.gosub.back());
    if (!wait || wait->iscr != task.iscr ||
        (wait->name != "es.WA.SET" && wait->name != "es.SP.WA.SET")) return false;
    const auto* background = called(task.gosub[task.gosub.size() - 2]);
    return background && background->iscr == wait->iscr && background->name == "MAC.BG";
}

void Vm::h_wait(Task& t, const ystb::Cmd& c, size_t pc) {
    // 实时宿主用毫秒计时，离线执行保持按帧推进。
    EvalCtx ctx;
    int64_t frames = 1;
    int64_t ms = 0;
    for (const auto& a : c.args) {
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "FRAME") {
            frames = eval(a.expr, ctx).as_int();
            ms = 0;
        } else if (an == "TIME") {
            const auto duration = eval(a.expr, ctx).as_int();
            ms = wall_clock_wait_ ? std::max<int64_t>(0, duration) : 0;
            frames = duration / 16 + 1;
        }
    }
    if (frames < 1) frames = 1;
    // These ERIS background waits poll a deadline or a queue. Yield to
    // SYSTEM and VIDEO, then let the original predicate run next frame.
    if (wall_clock_wait_ && frames == 1 && !ms && c.args.size() == 1 &&
        c.args[0].expr.size() == 1 && c.args[0].expr[0].op == ystb::Op::VAR &&
        c.args[0].expr[0].idx == 3631 && is_background_wait(t)) {
        ms = 1;
        if (std::getenv("YURIS_VM_TASK_TIMES"))
            std::cerr << "[background-poll] f=" << frames_ << " pc=" << pc << '\n';
    }
    t.sleep_frames = ms ? 0 : frames;
    t.sleep_ms = ms;
    t.pc = pc + 1;
    if (notes_on_) note("WAIT " + std::to_string(frames) + " 帧（让出）");
}

void Vm::h_task(Task& t, const ystb::Cmd& c, size_t pc) {
    // 手册 control/task.html:
    //   有 # → 生成（ID="SUB" #="ABC" Z=优先度 TINT/TFLT/TSTR=任务初值参数）
    //   有 E → 停止(0)/再开(1)；有 SCRIPTPOS → 位置覆写；ID 省略 → 自身
    EvalCtx ctx;
    std::string id = t.id;                // ID 省略 → 自身
    bool has_label = false, has_e = false, has_scriptpos = false;
    std::string label, scriptpos_str;
    int64_t e = -1, z = 1;
    bool has_z = false;
    std::vector<std::pair<uint8_t, int>> tparams;   // TINT/TFLT/TSTR → (kind, slot)
    std::vector<Value> tvalues;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") { id = eval(a.expr, ctx).as_str(); }
        else if (an == "#") { label = eval(a.expr, ctx).as_str(); has_label = true; }
        else if (an == "E") { e = eval(a.expr, ctx).as_int(); has_e = true; }
        else if (an == "Z") { z = eval(a.expr, ctx).as_int(); has_z = true; }
        else if (an == "SCRIPTPOS") { scriptpos_str = eval(a.expr, ctx).as_str(); has_scriptpos = true; }
        else {
            uint8_t kind = 0; int slot = 0;
            if (parse_param_name(an, kind, slot) && an[0] == 'T') {
                tparams.emplace_back(kind, slot);
                tvalues.push_back(eval(a.expr, ctx));
            }
        }
    }
    if (has_label) {
        // 生成/重启任务
        uint32_t tiscr = 0; size_t tpc = 0; bool hit = false;
        for (const auto& l : yslb_.labels)
            if (l.name == label) { tiscr = l.iscr; tpc = l.pos; hit = true; break; }
        if (!hit) {
            // fill35: TASK 未知标签不抛；跳过生成，当前任务继续。
            std::cerr << "[error] vm TASK label not found: " << label << "\n";
            note("TASK label not found: " + label);
            t.pc = pc + 1;
            return;
        }
        Task nt;
        nt.id = id; nt.iscr = tiscr; nt.pc = tpc;
        nt.z = has_z ? z : 1;                       // 手册: 生成时 Z 省略=1
        if (tasks_.count(id)) tasks_.erase(id);     // 重复生成 = 重启
        tasks_[id] = std::move(nt);
        task_order_.push_back(id);
        note("TASK 生成 id=" + id + " label=" + label + " scr=" + std::to_string(tiscr) +
             " pc=" + std::to_string(tpc) + " z=" + std::to_string(nt.z));
        // TINT/TFLT/TSTR → 任务初值参数。官方 SDK 表: @_TINT(67)/@_TFLT(68)/@_TSTR(69)
        // 为独立槽组（YSCD 494 实名），生成时写入 _TINT 槽并复制进新任务的 @_P 系槽
        // （新任务以 P 槽读初值; YU-RIS 手册 control/task.html 任务初值语义）。
        uint16_t tint_arr = 0, tflt_arr = 0, tstr_arr = 0;
        for (const auto& v : ysvr_.vars) {
            if (v.ivar >= 1000 || v.dims.size() != 1 || v.dims[0] != 17) continue;
            if (v.typ == 1 && v.ivar > tint_arr && v.ivar > slots_.rint) tint_arr = v.ivar;
            if (v.typ == 2 && v.ivar > tflt_arr && v.ivar > slots_.rflt) tflt_arr = v.ivar;
            if (v.typ == 3 && v.ivar > tstr_arr && v.ivar > slots_.rstr) tstr_arr = v.ivar;
        }
        for (size_t k = 0; k < tparams.size() && k < tvalues.size(); ++k) {
            uint16_t tarr = (tparams[k].first == 1) ? tint_arr
                          : (tparams[k].first == 2) ? tflt_arr : tstr_arr;
            uint16_t parr = (tparams[k].first == 1) ? slots_.pint
                          : (tparams[k].first == 2) ? slots_.pflt : slots_.pstr;
            if (slots_.valid && tarr != 0) vars_.set_elem(tarr, tparams[k].second, tvalues[k]);
            if (slots_.valid) vars_.set_elem(parr, tparams[k].second, tvalues[k]);
        }
    } else if (has_scriptpos) {
        // A native WORD bypasses the SDK text task. Replay the saved WORD
        // after the script has restored the scene, without replaying prior cues.
        const auto sep = scriptpos_str.find(':');
        const char* first = scriptpos_str.data();
        const char* last = first + scriptpos_str.size();
        uint32_t script = 0;
        size_t pos = 0;
        auto read_number = [](const char* p, const char* end, auto& value) {
            const auto result = std::from_chars(p, end, value);
            return result.ec == std::errc{} && result.ptr == end;
        };
        auto found = tasks_.find(id);
        const bool word = id == "es.ScenarioScript" && id != t.id &&
            sep != std::string::npos && read_number(first, first+sep, script) &&
            read_number(first+sep+1, last, pos) && script < script_cache_.size() &&
            script_cache_[script] && pos < script_cache_[script]->cmds.size() &&
            handler_for(script_cache_[script]->cmds[pos]) == &Vm::h_word;
        if (std::getenv("YURIS_SCENE_LOG"))
            std::cerr << "[scriptpos] id=" << id << " target=" << scriptpos_str
                      << " word=" << word << " exists=" << (found != tasks_.end()) << '\n';
        if (word) {
            Task resumed;
            resumed.id = id;
            resumed.iscr = script;
            resumed.pc = pos;
            if (found != tasks_.end()) {
                resumed.z = found->second.z;
                found->second = std::move(resumed);
            } else {
                tasks_.emplace(id, std::move(resumed));
                task_order_.push_back(id);
            }
        }
    } else if (has_e) {
        auto it = tasks_.find(id);
        if (it != tasks_.end()) {
            it->second.enabled = (e != 0);
            note("TASK E=" + std::to_string(e) + " id=" + id);
        } else note("TASK E: id 不存在 " + id);
    } else {
        note("TASK 无可识别动作（透传）");
    }
    t.pc = pc + 1;
}

void Vm::h_taskend(Task& t, const ystb::Cmd& c, size_t pc) {
    EvalCtx ctx;
    std::string id = t.id;
    bool has_id = false;
    for (const auto& a : c.args) {
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") { id = eval(a.expr, ctx).as_str(); has_id = true; }
    }
    if (has_id && tasks_.count(id)) {
        tasks_.erase(id);
        task_order_.erase(std::remove(task_order_.begin(), task_order_.end(), id),
                          task_order_.end());
        note("TASKEND id=" + id);
    } else note("TASKEND id=" + id + "（不存在, 透传）");
    t.pc = pc + 1;
}

void Vm::h_taskinfo(Task& t, const ystb::Cmd& c, size_t pc) {
    // TASKINFO[ID=... LET=... EXIST=... SCRIPTPOS=1] → LET 目标写查询结果。
    // 语料用法1: 存在性（es._task.info.exist → RINT）;
    // 语料用法2: es.SCENARIO.FLOW 21:5 TASKINFO[ID=var1062 SCRIPTPOS=1 LET=var1067]
    //           → 写任务当前脚本位置字符串（SAVE 位置持久化源, 存档侧证实为
    //             var1104/var1100/var1063 场景三元组, 2026-11-18 存档分析）。
    EvalCtx ctx;
    std::string id;
    bool want_pos = false;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") id = eval(a.expr, ctx).as_str();
        else if (an == "SCRIPTPOS") want_pos = eval(a.expr, ctx).as_int() != 0;
    }
    auto it = tasks_.find(id);
    bool exists = it != tasks_.end();
    std::string pos = want_pos && exists ? std::to_string(it->second.iscr) + ":" +
                               std::to_string(it->second.pc) : "";
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        bool is_let = (an == "LET" || an.compare(0, 3, "LET") == 0);
        if (!is_let && an != "SCRIPTPOS") continue;
        if (a.kind != ystb::ArgKind::Expr) continue;
        LRef lv = eval_lvalue(a.expr);
        if (!lv.ok) continue;
        const auto* slot = want_pos ? vars_.slot_of(lv.ivar) : nullptr;
        uint8_t decl = slot ? slot->decl_typ : 0;
        Value v = (want_pos && decl == 3) ? Value::Str(pos)
                : Value::Int(exists ? 1 : 0);
        vars_.set_elem(lv.ivar, lv.flat, v);
        if (notes_on_) note("taskinfo-let var[" + std::to_string(lv.ivar) + "]=" + v.as_str());
    }
    t.pc = pc + 1;
}

void Vm::h_nop_cmd(Task& t, const ystb::Cmd&, size_t pc) { t.pc = pc + 1; }

// CP932 字符数（首字节 0x81-0x9F/0xE0-0xFC 为双字节前导）
static size_t cp932_char_len(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size(); i += cp932_width(s, i)) ++n;
    return n;
}

bool Vm::text_leaf_can_run(const meta::YslbLbl* target) const {
    static const bool disabled = std::getenv("YURIS_NO_FAST") ||
                                 std::getenv("YURIS_VM_HOT_FRAMES");
    if (!target || disabled || trace_on() || notes_on_ || perf_) return false;
    const auto path = script_path_.find(target->iscr);
    return path == script_path_.end() || path->second.find(title_marker_) == std::string::npos;
}

bool Vm::text_leaf_scalar(uint16_t id, uint8_t type) const {
    const auto* slot = vars_.slot_of(id);
    if (slot && (slot->decl_typ != type || !slot->dims.empty())) return false;
    // Scratch locals may only be defined by INT/STR at first use.
    return vars_.value_at(id, -1) ? vars_.is_scalar(id) : !vars_.has(id);
}

bool Vm::params_available() const {
    for (const auto id : {slots_.pint, slots_.pflt, slots_.pstr, slots_.rint, slots_.rflt, slots_.rstr})
        if (!vars_.prefix_available(id, std::tuple_size<ParamBlock>::value)) return false;
    return true;
}

bool Vm::run_text_leaf(Task& task, const ystb::Cmd& call, size_t pc, const meta::YslbLbl* target) {
    if (!text_leaf_can_run(target)) return false;
    const bool left = target == text_left_.label;
    const auto& plan = left ? text_left_ : text_length_;
    // A step limit can expose the middle of a call. Leave that case to the VM.
    const uint64_t maximum = left ? 13 : 3;
    if (maximum > frame_quota_ - task.steps_in_frame || maximum > max_steps_ - steps_)
        return false;
    if (call.args.size() != (left ? 3u : 2u)) return false;
    const auto& params = param_args_[call.code];
    auto argument = [&](size_t i, uint8_t kind, int slot) {
        const auto& a = call.args[i];
        return a.kind == ystb::ArgKind::Expr && a.id < params.size() &&
               params[a.id].kind == kind && params[a.id].slot == slot;
    };
    if (!argument(1, 3, 1) || (left && !argument(2, 1, 2))) return false;

    // The integer operand must be independent of the first parameter write.
    // Restrict this case to direct operands whose variable references are known.
    if (left) {
        using Op = ystb::Op;
        const auto& n = call.args[2].expr;
        auto direct = [&](const ystb::ExprIns& x) {
            return x.op == Op::I8 || x.op == Op::I16 || x.op == Op::I32 || x.op == Op::I64 ||
                   (x.op == Op::VAR && x.idx != slots_.pstr);
        };
        const bool indexed = n.size() == 3 && n[0].op == Op::IDXBEG &&
                             n[0].idx != slots_.pstr && direct(n[1]) && n[2].op == Op::IDXEND;
        if (!indexed && (n.size() != 1 || !direct(n[0]))) return false;
    }
    constexpr auto prefix = std::tuple_size<ParamBlock>::value;
    if (!params_available()) return false;
    const auto* text_slot = vars_.slot_of(slots_.pstr);
    const auto* int_slot = vars_.slot_of(slots_.pint);
    if (!text_slot || text_slot->dims.size() != 1 || text_slot->decl_typ != 3 ||
        !int_slot || int_slot->dims.size() != 1 || int_slot->decl_typ != 1) return false;
    if (!text_leaf_scalar(plan.length, 1) ||
        (left && (!text_leaf_scalar(plan.count, 1) || !text_leaf_scalar(plan.result, 3))))
        return false;
    EvalCtx ctx;
    Value input = eval(call.args[1].expr, ctx);
    if (input.typ != 3) input = Value::Str(input.as_str());
    int64_t count = left ? eval(call.args[2].expr, ctx).as_int() : 0;

    const auto* body = &script_cache_[target->iscr]->cmds[target->pos];
    auto record = [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) ++stats_counts_[body[i].code];
        steps_ += end - first;
        task.steps_in_frame += end - first;
    };
    Value result;
    uint16_t dest;
    if (!left) {
        vars_.set_elem(plan.length, -1, Value::Int(0));
        result = Value::Int(int64_t(cp932_char_len(input.s)));
        vars_.set_elem(plan.length, -1, result);
        dest = slots_.rint;
        record(0, 3);
    } else {
        result = Value::Str("");
        vars_.set_elem(plan.result, -1, result);
        vars_.set_elem(plan.count, -1, Value::Int(count));
        record(0, 3);
        if (count > 0) {
            vars_.set_elem(plan.length, -1, Value::Int(0));
            const auto len = int64_t(cp932_char_len(input.s));
            vars_.set_elem(plan.length, -1, Value::Int(len));
            record(3, 6);
            if (len > 0) {
                record(6, 7);
                if (count > len) {
                    count = len;
                    vars_.set_elem(plan.count, -1, Value::Int(count));
                    record(7, 8);
                }
                result = Value::Str(cp932_substr(input.s, 1, count));
                vars_.set_elem(plan.result, -1, result);
                record(8, 10);
            }
            record(10, 11);
        }
        dest = slots_.rstr;
        record(11, 13);
    }
    // With no observers inside the leaf, the temporary writes and their
    // restoration leave the parameter arrays in their original state.
    vars_.total_sets += prefix * 6 + call.args.size() - 1;
    vars_.set_elem(dest, 1, result);
    task.pc = pc + 1;
    ++text_leaf_calls_;
    return true;
}

bool Vm::skip_prefix_misses(Task& task, const ystb::Cmd& guard, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_PREFIX") != nullptr;
    if (disabled || task.loop_stack.empty() || !text_leaf_can_run(text_length_.label) ||
        !text_leaf_can_run(text_left_.label)) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.remaining < 2 || loop.lc < 1 ||
        !lc || lc->typ != 1 || lc->i != loop.lc) return false;
    const auto found = prefix_searches_.find(&guard);
    if (found == prefix_searches_.end()) return false;
    const auto& plan = found->second;
    const uint16_t temps[] = {text_length_.length, text_left_.length, text_left_.count, text_left_.result};
    for (auto id : temps)
        if (id == 48 || id == plan.names || id == plan.numbers || id == plan.query)
            return false;
    if (std::count(std::begin(temps), std::end(temps), temps[0]) != 1 ||
        plan.query == 48 || plan.names == 48 || plan.numbers == 48 ||
        plan.names == slots_.rint || plan.names == slots_.rstr ||
        plan.numbers == slots_.rint || plan.numbers == slots_.rstr ||
        plan.query == slots_.rint || plan.query == slots_.rstr) return false;
    const auto* query = vars_.get_str_ref(plan.query, -1);
    const auto* key = vars_.value_at(slots_.pint, 2);
    auto ascii = [](const std::string& text) {
        return std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= 32 && c <= 126; });
    };
    if (!query || !ascii(*query) || !key || key->typ != 1) return false;
    const auto& store = vars_.store_ref();
    const auto numbers = store.find(plan.numbers);
    const auto names = store.find(plan.names);
    const auto* number_slot = vars_.slot_of(plan.numbers);
    const auto* name_slot = vars_.slot_of(plan.names);
    if (numbers == store.end() || names == store.end() ||
        (number_slot && number_slot->dims.size() > 1) || (name_slot && name_slot->dims.size() > 1))
        return false;
    if (!params_available() || !text_leaf_scalar(temps[0], 1) || !text_leaf_scalar(temps[1], 1) ||
        !text_leaf_scalar(temps[2], 1) || !text_leaf_scalar(temps[3], 3)) return false;

    const auto start = size_t(loop.lc);
    const auto table_end = std::min(numbers->second.size(), names->second.size());
    if (start >= table_end) return false;
    const auto end = start + std::min(table_end - start, size_t(loop.remaining));
    const auto budget = std::min(frame_quota_ - task.steps_in_frame, max_steps_ - steps_) + 1;
    static const bool time_prefix = std::getenv("YURIS_VM_TASK_TIMES") != nullptr;
    const auto scan_start = time_prefix ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
    size_t row = start;
    size_t last_length = 0, last_copy = 0;
    uint64_t cost = 0, misses = 0, positive = 0, copied = 0, clamped = 0;
    // For printable ASCII, SDK character counts and byte counts agree. Stop
    // before a match or any row requiring the interpreter's string coercion.
    for (; row < end; ++row) {
        const auto& number = numbers->second[row];
        if (number.typ != 1) break;
        if (number.i != key->i) {
            if (cost + 3 > budget) break;
            cost += 3;
            continue;
        }
        const auto& name = names->second[row];
        if (name.typ != 3 || !ascii(name.s)) break;
        const size_t length = name.s.size();
        const size_t copy = std::min(length, query->size());
        if (query->compare(0, copy, name.s) == 0) break;
        // Two calls and two IF blocks, plus the SDK bodies selected by length.
        const uint64_t commands = 7 + 3 + 5 + (length ? 4 : 0) +
                                  (copy ? 3 : 0) + (copy && length > copy ? 1 : 0);
        if (cost + commands > budget) break;
        cost += commands;
        ++misses;
        positive += length != 0;
        copied += copy != 0;
        clamped += copy && length > copy;
        last_length = length;
        last_copy = copy;
    }
    if (row == start) return false;

    // The rejected branches never call out or yield. Publish the same scratch
    // values and returns as the last rejected row, before resuming bytecode.
    if (misses) {
        const auto result = Value::Str(query->substr(0, last_copy));
        const auto length = Value::Int(int64_t(last_length));
        vars_.set_elem(temps[0], -1, length);
        if (positive) vars_.set_elem(temps[1], -1, Value::Int(int64_t(query->size())));
        vars_.set_elem(temps[2], -1, Value::Int(int64_t(last_copy ? last_copy : last_length)));
        vars_.set_elem(temps[3], -1, result);
        vars_.set_elem(slots_.rint, 1, length);
        vars_.set_elem(slots_.rstr, 1, result);
        // Both calls save and restore six 17-element arrays, and write three
        // arguments plus two returns per row. The two returns above count.
        vars_.total_sets += misses * (12 * std::tuple_size<ParamBlock>::value + 5) - 2;
    }
    const auto& cmds = script_cache_[task.iscr]->cmds;
    const auto ifend = guard.args[2].size;
    const auto skipped = row - start;
    stats_counts_[guard.code] += skipped - 1;
    stats_counts_[cmds[ifend].code] += skipped;
    stats_counts_[cmds[ifend + 1].code] += skipped;
    stats_counts_[cmds[pc + 1].code] += misses;
    stats_counts_[cmds[pc + 2].code] += misses;
    stats_counts_[cmds[pc + 3].code] += misses;
    stats_counts_[cmds[ifend - 1].code] += misses;
    auto helper = [&](const TextLeaf& leaf) {
        return &script_cache_[leaf.label->iscr]->cmds[leaf.label->pos];
    };
    const auto* len_body = helper(text_length_);
    for (size_t i = 0; i < 3; ++i) stats_counts_[len_body[i].code] += misses;
    const auto* left_body = helper(text_left_);
    const uint64_t left_runs[] = {misses, misses, misses, positive, positive, positive,
                                 copied, clamped, copied, copied, positive, misses, misses};
    for (size_t i = 0; i < std::size(left_runs); ++i)
        stats_counts_[left_body[i].code] += left_runs[i];
    steps_ += cost - 1;
    task.steps_in_frame += cost - 1;
    prefix_rows_ += skipped;
    prefix_misses_ += misses;
    if (skipped == uint64_t(loop.remaining)) {
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = ifend + 2;
    } else {
        loop.remaining -= skipped;
        loop.lc += skipped;
        vars_.set_elem(48, -1, Value::Int(loop.lc));
        task.pc = pc;
    }
    if (time_prefix) {
        prefix_virtual_steps_ += cost - 1;
        prefix_time_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - scan_start).count());
    }
    return true;
}

bool Vm::skip_sprite_definition_misses(Task& task, const ystb::Cmd& guard, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_PREFIX") != nullptr;
    if (disabled || task.loop_stack.empty() || !text_leaf_can_run(text_length_.label) ||
        !text_leaf_can_run(text_left_.label) || !text_leaf_can_run(text_right_.label)) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.lc < 1 || loop.remaining < 2 ||
        !lc || lc->typ != 1 || lc->i != loop.lc) return false;
    const auto found = sprite_definition_searches_.find(&guard);
    if (found == sprite_definition_searches_.end()) return false;
    const auto& plan = found->second;
    const TextLeaf* slices[] = {&text_left_, &text_right_};
    const auto scratch = {text_length_.length, slices[0]->length, slices[0]->count,
                          slices[0]->result, slices[1]->length, slices[1]->count,
                          slices[1]->result, plan.parts[0], plan.parts[1]};
    const uint16_t read_only[] = {48, plan.query, plan.key, plan.numbers, plan.names[0], plan.names[1],
                                  slots_.pint, slots_.pflt, slots_.pstr, slots_.rint, slots_.rflt, slots_.rstr};
    for (auto id : scratch)
        if (std::find(std::begin(read_only), std::end(read_only), id) != std::end(read_only) ||
            std::count(scratch.begin(), scratch.end(), id) != 1) return false;
    if (!params_available() || !text_leaf_scalar(text_length_.length, 1) ||
        !vars_.is_scalar(plan.key) || !vars_.is_scalar(plan.query)) return false;
    for (size_t side = 0; side < 2; ++side)
        if (!text_leaf_scalar(slices[side]->length, 1) || !text_leaf_scalar(slices[side]->count, 1) ||
            !text_leaf_scalar(slices[side]->result, 3) || !text_leaf_scalar(plan.parts[side], 3)) return false;
    auto table = [&](uint16_t id) -> const std::vector<Value>* {
        const auto* slot = vars_.slot_of(id);
        const auto& store = vars_.store_ref();
        const auto rows = store.find(id);
        return (!slot || slot->dims.size() == 1) && rows != store.end() ? &rows->second : nullptr;
    };
    const auto* numbers = table(plan.numbers);
    const auto* prefixes = table(plan.names[0]);
    const auto* suffixes = table(plan.names[1]);
    const auto* query = vars_.get_str_ref(plan.query, -1);
    const auto* key = vars_.value_at(plan.key, -1);
    auto ascii = [](const std::string& text) {
        return std::all_of(text.begin(), text.end(), [](unsigned char ch) { return ch >= 32 && ch <= 126; });
    };
    if (!numbers || !prefixes || !suffixes || !query || !ascii(*query) || !key || key->typ != 1)
        return false;
    const std::string_view query_text(*query);
    const auto start = size_t(loop.lc);
    const auto length = std::min({numbers->size(), prefixes->size(), suffixes->size()});
    if (start >= length) return false;
    const auto end = start + std::min(size_t(loop.remaining), length - start);
    const auto budget = std::min(frame_quota_ - task.steps_in_frame, max_steps_ - steps_) + 1;
    struct SliceCounts {
        uint64_t positive = 0, copied = 0, clamped = 0;
        size_t last_length = 0, last_copy = 0;
    };
    SliceCounts counts[2];
    uint64_t cost = 0, misses = 0;
    size_t row = start;
    for (; row < end; ++row) {
        const auto& number = (*numbers)[row];
        if (number.typ != 1) break;
        if (number.i != key->i) {
            if (cost + 3 > budget) break;
            cost += 3;
            continue;
        }
        const auto& prefix = (*prefixes)[row];
        const auto& suffix = (*suffixes)[row];
        if (prefix.typ != 3 || suffix.typ != 3 || !ascii(prefix.s) || !ascii(suffix.s)) break;
        const size_t lengths[] = {prefix.s.size(), suffix.s.size()};
        const size_t copies[] = {std::min(lengths[0], query_text.size()), std::min(lengths[1], query_text.size())};
        if (query_text.substr(0, copies[0]) == prefix.s &&
            query_text.substr(query_text.size() - copies[1]) == suffix.s) break;
        uint64_t commands = 11 + 2 * 3;
        for (size_t side = 0; side < 2; ++side)
            commands += 5 + (lengths[side] ? 4 : 0) + (copies[side] ? 3 : 0) +
                        (copies[side] && lengths[side] > copies[side] ? 1 : 0);
        if (cost + commands > budget) break;
        cost += commands;
        ++misses;
        for (size_t side = 0; side < 2; ++side) {
            auto& slice = counts[side];
            slice.positive += lengths[side] != 0;
            slice.copied += copies[side] != 0;
            slice.clamped += copies[side] && lengths[side] > copies[side];
            slice.last_length = lengths[side];
            slice.last_copy = copies[side];
        }
    }
    const auto skipped = row - start;
    if (!skipped) return false;
    const auto& cmds = script_cache_[task.iscr]->cmds;
    const auto ifend = guard.args[2].size;
    stats_counts_[guard.code] += skipped - 1;
    stats_counts_[cmds[ifend].code] += skipped;
    stats_counts_[cmds[ifend + 1].code] += skipped;
    if (misses) {
        // Leave the scratch locals and call results as the last executed
        // comparison would. String parameters are restored by the SDK calls.
        const auto last_length = Value::Int(int64_t(counts[1].last_length));
        vars_.set_elem(text_length_.length, -1, last_length);
        vars_.set_elem(slots_.rint, 1, last_length);
        for (size_t side = 0; side < 2; ++side) {
            const auto& slice = counts[side];
            const auto& leaf = *slices[side];
            const size_t offset = side ? query_text.size() - slice.last_copy : 0;
            const auto result = Value::Str(std::string(query_text.substr(offset, slice.last_copy)));
            if (slice.positive) vars_.set_elem(leaf.length, -1, Value::Int(int64_t(query_text.size())));
            vars_.set_elem(leaf.count, -1, Value::Int(int64_t(slice.last_copy ? slice.last_copy : slice.last_length)));
            vars_.set_elem(leaf.result, -1, result);
            vars_.set_elem(plan.parts[side], -1, result);
            if (side) vars_.set_elem(slots_.rstr, 1, result);
            const auto* body = &script_cache_[leaf.label->iscr]->cmds[leaf.label->pos];
            const uint64_t runs[] = {misses, misses, misses, slice.positive, slice.positive,
                                     slice.positive, slice.copied, slice.clamped, slice.copied,
                                     slice.copied, slice.positive, misses, misses};
            for (size_t i = 0; i < std::size(runs); ++i) stats_counts_[body[i].code] += runs[i];
        }
        const auto* len = &script_cache_[text_length_.label->iscr]->cmds[text_length_.label->pos];
        for (size_t i = 0; i < 3; ++i) stats_counts_[len[i].code] += 2 * misses;
        for (size_t i = 1; i <= 7; ++i) stats_counts_[cmds[pc + i].code] += misses;
        stats_counts_[cmds[ifend - 1].code] += misses;
        vars_.total_sets += misses * (24 * std::tuple_size<ParamBlock>::value + 10) - 2;
    }
    steps_ += cost - 1;
    task.steps_in_frame += cost - 1;
    prefix_virtual_steps_ += cost - 1;
    prefix_rows_ += skipped;
    prefix_misses_ += misses;
    if (skipped == uint64_t(loop.remaining)) {
        vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
        task.loop_stack.pop_back();
        task.pc = ifend + 2;
    } else {
        loop.remaining -= skipped;
        loop.lc += skipped;
        vars_.set_elem(48, -1, Value::Int(loop.lc));
        task.pc = pc;
    }
    return true;
}

int64_t Vm::find_array_text(uint16_t id, int64_t first, const std::string& key) {
    const auto end = vars_.live1(id);
    if (first >= end) return 0;
    static const bool fast = !std::getenv("YURIS_NO_FAST");
    const auto& store = vars_.store_ref();
    const auto data = store.find(id);
    // Keep the linear path for short ranges and sparse arrays, where missing
    // positions also participate as empty strings.
    if (!fast || end-first < 32 || end > 65536 || data == store.end() ||
        uint64_t(end) > data->second.size()) {
        for (auto i = first; i < end; ++i) {
            const auto* value = vars_.value_at(id, i);
            if (value && value->typ == 3) {
                if (value->s == key) return i;
            } else if ((value ? value->as_str() : std::string{}) == key) return i;
        }
        return 0;
    }
    auto& index = array_text_indexes_[id];
    const auto revision = vars_.generation(id);
    if (index.revision != revision || index.end != end || index.positions.empty()) {
        index.positions.clear();
        for (int64_t i = 1; i < end; ++i) {
            const auto& value = data->second[size_t(i)];
            index.positions[value.as_str()].push_back(i);
        }
        index.revision = revision;
        index.end = end;
    }
    const auto match = index.positions.find(key);
    if (match == index.positions.end()) return 0;
    const auto& positions = match->second;
    const auto position = std::lower_bound(positions.begin(), positions.end(), first);
    return position != positions.end() && *position < end ? *position : 0;
}

void Vm::h_varinfo(Task& t, const ystb::Cmd& c, size_t pc) {
    // VARINFO[SET=<变量> LET=<目标> TYPE/LENGTH/STRTYPE/DIMNUM/DIMSIZE=1] —— 变量属性查询。
    // fill39: 参数名按 (code,arg id) 预解析 kind，热路径不再逐参比较字符串。
    EvalCtx ctx;
    LRef src;
    bool have_src = false;
    std::string src_str;
    int64_t src_int = 0;
    uint8_t src_type = 0;
    size_t src_chars = 0;
    size_t src_dimnum = 0;
    std::string search_key;
    int64_t search_no = 0;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        uint8_t k = arg_kind(c, a);
        if (k == 1) {   // SET
            src = eval_lvalue(a.expr);
            have_src = src.ok;
            if (have_src && !src.arr) {
                Value v = vars_.get(src.ivar, src.flat);
                src_str = v.as_str();
                src_int = v.as_int();
                src_type = vars_.slots_ref().count(src.ivar)
                         ? vars_.slots_ref().at(src.ivar).decl_typ : 0;
                src_chars = cp932_char_len(src_str);
                auto sit = vars_.slots_ref().find(src.ivar);
                src_dimnum = sit != vars_.slots_ref().end() ? sit->second.dims.size() : 0;
            } else if (have_src && src.arr) {
                src_type = vars_.slots_ref().count(src.ivar)
                         ? vars_.slots_ref().at(src.ivar).decl_typ : 0;
                auto sit = vars_.slots_ref().find(src.ivar);
                src_dimnum = sit != vars_.slots_ref().end() ? sit->second.dims.size() : 0;
            }
        } else if (k == 3) {   // STR
            search_key = eval(a.expr, ctx).as_str();
        } else if (k == 4) {   // NO
            search_no = eval(a.expr, ctx).as_int();
        }
    }
    uint8_t qk = 0;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        uint8_t k = arg_kind(c, a);
        bool query = (k >= 5 && k <= 9) || (k >= 0x80);
        if (!query) continue;
        if (eval(a.expr, ctx).as_int() != 0) { qk = k; break; }
    }
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        if (arg_kind(c, a) != 10 || qk == 0) continue;   // LET*
        LRef lv = eval_lvalue(a.expr);
        if (!lv.ok) continue;
        Value v;
        if (src.arr) {
            if ((qk & 0x80) || qk == 6) v = Value::Int(vars_.live1(src.ivar));
            else if (qk == 8) v = Value::Int(int64_t(src_dimnum));
            else if (qk == 9)
                v = Value::Int(find_array_text(src.ivar, std::max<int64_t>(1, search_no), search_key)); else v = Value::Int(0);
        } else if (qk == 5) v = Value::Int(src_type);
        else if (qk == 6) v = Value::Int(int64_t(src_chars));
        else if (qk == 7) v = Value::Int(src_str.empty() ? -1 : int64_t(cp932_width(src_str, 0)));
        else if (qk == 8) v = Value::Int(int64_t(src_dimnum));
        else if (qk & 0x80) {
            int d = qk & 0x7f;
            auto sit = vars_.slots_ref().find(src.ivar);
            size_t dim = sit != vars_.slots_ref().end() &&
                         sit->second.dims.size() >= size_t(d)
                       ? sit->second.dims[size_t(d) - 1] : 0;
            v = Value::Int(int64_t(dim));
        }
        vars_.set_elem(lv.ivar, lv.flat, v);
        if (notes_on_) {
            const char* qn = qk == 5 ? "TYPE" : qk == 6 ? "LENGTH" : qk == 7 ? "STRTYPE"
                           : qk == 8 ? "DIMNUM" : qk == 9 ? "SEARCH"
                           : (qk & 0x80) ? "DIMSIZE" : "?";
            note("varinfo " + std::string(qn) + " var[" + std::to_string(lv.ivar) + "]=" + v.as_str());
        }
    }
    (void)src_int;
    t.pc = pc + 1;
}

void Vm::h_varact(Task& t, const ystb::Cmd& c, size_t pc) {
    // VARACT[SET=<变量> LET=<目标> LOWER/UPPER/COPY/LENGTH=1 ...] —— 字符串操作。
    // fill39: 参数 kind 预解析 + 固定小数组（原每步 vector<Op>/vector<LRef> 堆分配）。
    EvalCtx ctx;
    std::string src;
    bool have_src = false;
    LRef arr;
    bool have_arr = false;
    struct Op { uint8_t kind; int64_t arg; };
    Op ops[12];
    int nops = 0;
    LRef lets[8];
    int nlets = 0;
    int64_t copy_pos = 1, copy_len = 0;
    bool has_pos = false, has_len = false;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        uint8_t k = arg_kind(c, a);
        if (k == 1) {   // SET
            LRef s = eval_lvalue(a.expr);
            if (!s.ok) continue;
            if (s.arr) { arr = s; have_arr = true; }
            else { src = vars_.get(s.ivar, s.flat).as_str(); have_src = true; }
        } else if (k == 10) {   // LET*
            LRef lv = eval_lvalue(a.expr);
            if (lv.ok && nlets < 8) lets[nlets++] = lv;
        } else if (k == 11 || k == 12 || k == 13 || k == 15 || k == 16 || k == 17 ||
                   k == 18 || k == 19 || k == 20 || (k & 0x80)) {   // POP/INIT/LOWER/UPPER/COPY/CUT/DIMSIZE
            if (nops < 12) ops[nops++] = { k, eval(a.expr, ctx).as_int() };
        } else if (k == 14) {   // POS
            copy_pos = eval(a.expr, ctx).as_int(); has_pos = true;
        } else if (k == 6) {    // LENGTH（COPY 长度）
            copy_len = eval(a.expr, ctx).as_int(); has_len = true;
        }
    }
    (void)have_src;
    if (have_arr) {
        for (int oi = 0; oi < nops; ++oi) {
            const Op& op = ops[oi];
            if (op.arg == 0 && op.kind != 11 && op.kind != 12) continue;
            if (op.kind == 11) {    // PUSH inserts a blank element at the requested index.
                vars_.insert1(arr.ivar, op.arg);
                if (arr.ivar >= 1200 && arr.ivar < 1400) bt_dirty_ = true;
            } else if (op.kind & 0x80) {   // DIMSIZE
                vars_.grow1(arr.ivar, op.arg);
            } else if (op.kind == 12) {    // POP
                vars_.erase1(arr.ivar, op.arg);
                if (arr.ivar >= 1200 && arr.ivar < 1400) bt_dirty_ = true;
            } else if (op.kind == 13) {    // INIT
                int64_t floor = vars_.arr_floor(arr.ivar);
                while (vars_.live1(arr.ivar) > floor) vars_.shrink1(arr.ivar);
                vars_.set_elem(arr.ivar, 0, Value());
                if (arr.ivar >= 1200 && arr.ivar < 1400) bt_dirty_ = true;
            }
            if (notes_on_)
                note("varact-arr kind=" + std::to_string(op.kind) + " arr[" +
                     std::to_string(arr.ivar) + "] len=" + std::to_string(vars_.live1(arr.ivar)));
            t.pc = pc + 1;
            return;
        }
        t.pc = pc + 1;
        return;
    }
    if (!have_src) src = "";
    for (int oi = 0; oi < nops; ++oi) {
        const Op& op = ops[oi];
        if (op.kind == 19) {   // COPY
            std::string r = cp932_substr(src, has_pos ? copy_pos : 1,
                                         has_len ? copy_len : 0);
            for (int li = 0; li < nlets; ++li)
                vars_.set_elem(lets[li].ivar, lets[li].flat, Value::Str(r));
            if (notes_on_) note("varact COPY pos=" + std::to_string(copy_pos) + " len=" +
                 std::to_string(copy_len) + " -> " + r);
            t.pc = pc + 1;
            return;
        }
        if (op.arg == 0) continue;
        std::string r = src;
        if (op.kind == 15 || op.kind == 16)
            for (auto& ch : r) ch = char(tolower(uint8_t(ch)));
        else if (op.kind == 17 || op.kind == 18)
            for (auto& ch : r) ch = char(toupper(uint8_t(ch)));
        for (int li = 0; li < nlets; ++li)
            vars_.set_elem(lets[li].ivar, lets[li].flat, Value::Str(r));
        if (notes_on_) note("varact kind=" + std::to_string(op.kind) + " -> " + r);
        t.pc = pc + 1;
        return;
    }
    for (int li = 0; li < nlets; ++li)
        vars_.set_elem(lets[li].ivar, lets[li].flat, Value::Str(src));
    t.pc = pc + 1;
}

void Vm::h_input(Task& t, const ystb::Cmd& c, size_t pc) {
    // INPUT[MOUSE=1 KEY=1 PAD=...] = 输入子系统启用（boot: es_first 10:61）。
    // headless: 记录启用位（假输入总是"已启用"）; PAD 走 _INP 键位映射（未用）。
    EvalCtx ctx;
    int mouse = 0, key = 0, pad = 0;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "MOUSE") mouse = int(eval(a.expr, ctx).as_int());
        else if (an == "KEY") key = int(eval(a.expr, ctx).as_int());
        else if (an == "PAD") pad = int(eval(a.expr, ctx).as_int());
    }
    note("INPUT enable mouse=" + std::to_string(mouse) + " key=" + std::to_string(key) +
         " pad=" + std::to_string(pad));
    t.pc = pc + 1;
}

// ---- SAVE/LOAD 族（fill9 重实现: 语料语义=MEM/DNO 槽选择性窗口存取） ----
// 引擎语义（script 12 es.GSD.SAVE/INIT 逐参解码, 置信度: 高）:
//   SAVE[DNO=n, LET/SET=<值或 ARR 引用>]  → 缓冲 DNO 槽 n（数组=整组元素）
//   SAVE[FILE=<名>]                       → 缓冲提交到 <save_dir>/<名>（YSSD, fill15）
//   LOAD[MEM=<路径>, G_INT2=<结果>]       → 存在性探测 → 结果 1/0
//   LOAD[FILE=<名>, DNO=n, LET=<目标>]    → 槽 n 恢复进目标（数组逐元素/标量）
//   LOAD[FILE=<名>, DNO=3..6, LET=常量]   → 容器窗口逐 chunk 恢复引擎系统变量组
// 曾实现为全状态快照（YNXSAVE1）——gsd.sd 载入把上一轮瞬时状态（精灵效果态 3477=3）
// 整体注入 → boot 的 SP.FINISH.SET 等待（等待全部精灵槽 3477 归零）踩陈旧状态 →
// 69:4958 "演出が終了出来ません" 超时 END = boot 抖动根因（fill9 定位）。
// --save-file/--load-file 的全状态快照走 save_state_file/load_state_file（shell 直调,
// 不经此处）。fill15/T37: .sd 写原版 YSSD 二进制布局（docs/yssd.md），YNGSD1 保留只读兼容。
namespace {
// VAR/ARR/IDXBEG 头 = 左值（数组/标量）; 其余 = 常量表达式
bool save_expr_is_lvalue(const std::vector<ystb::ExprIns>& ins) {
    if (ins.empty()) return false;
    uint8_t h = uint8_t(ins.front().op);
    return h == 0x48 || h == 0x76 || h == 0x56;
}
} // namespace

namespace {
std::string yssd_base_name(const std::string& s) {
    size_t p = s.find_last_of("/\\");
    return p == std::string::npos ? s : s.substr(p + 1);
}
Value yssd_default_value(uint8_t typ) {
    if (typ == 3) return Value::Str(std::string());
    if (typ == 2) return Value::Flt(0.0);
    return Value::Int(0);
}
// 读存档: 自有目录优先（可写区）, 再回落原版 save/（只读金样本/用户存档）
bool read_save_file(const std::string& save_dir, const std::string& root_dir,
                    const std::string& name, std::string& used, Bytes& out) {
    const std::string base = yssd_base_name(name);
    std::vector<std::string> cands;
    auto add = [&](const std::string& d, const std::string& f) {
        if (d.empty() || f.empty()) return;
        std::string x = d;
        while (!x.empty() && (x.back() == '/' || x.back() == '\\')) x.pop_back();
        cands.push_back(x + "/" + f);
    };
    add(save_dir, base);
    add(save_dir, "save/" + base);
    add(root_dir, "save/" + base);
    add(root_dir, base);
    if (name != base) cands.push_back(name);
    add(save_dir, base + ".gsd");          // 旧自有格式（fill14 前）
    add(save_dir, "save/" + base + ".gsd");
    for (const auto& p : cands) {
        int64_t sz = 0;
        if (!stat_regular_file(p, sz)) continue;
        // fill35: 运行时读档不抛（Ryubing unwind 崩）；失败继续下一候选。
        if (read_file_nothrow(p, out)) { used = p; return true; }
    }
    return false;
}
} // namespace

void Vm::h_save(Task& t, const ystb::Cmd& c, size_t pc) {
    EvalCtx ctx;
    std::string file;
    bool has_dno = false, has_val = false, image_value = false;
    int64_t dno = 0;
    const std::vector<ystb::ExprIns>* val_expr = nullptr;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "FILE") file = eval(a.expr, ctx).as_str();
        else if (an == "DNO" || an == "MEM") { dno = eval(a.expr, ctx).as_int(); has_dno = true; }
        else if (an == "ID") { val_expr = &a.expr; has_val = true; image_value = true; }
        else if (an == "LET" || an == "SET" || an.compare(0, 4, "G_INT") == 0 ||
                 an.compare(0, 4, "G_FLT") == 0 || an.compare(0, 4, "G_STR") == 0) {
            val_expr = &a.expr; has_val = true;
        }
    }
    if (has_dno && !has_val && dno == 99999) {
        // 金样本/脚本实证: SAVE[DNO=99999]（无值）是“提交时把全部窗口打包成
        // DNO=1024 内嵌 YSSD 副本”的标记（save00001.sd: 外层 256 窗口 + 内嵌 253 窗口）
        gsd_embed_ = true;
        note("SAVE buf dno=99999 内嵌完整副本标记");
        t.pc = pc + 1;
        return;
    }
    if (has_dno && has_val && val_expr) {
        YssdWin w;
        w.dno = uint16_t(dno);
        const auto& slots = vars_.slots_ref();
        auto decl_typ = [&](uint16_t iv) -> uint8_t {
            auto it = slots.find(iv);
            return (it != slots.end() && it->second.decl_typ) ? it->second.decl_typ : 1;
        };
        if (image_value) {
            const auto layer = cg_layers_.find(eval(*val_expr, ctx).as_str());
            w.flag = 0x0101;
            if (layer != cg_layers_.end() && layer->second.image) w.blob = *layer->second.image;
        } else if (save_expr_is_lvalue(*val_expr)) {
            LRef lv = eval_lvalue(*val_expr);
            if (lv.ok && lv.arr) {
                // 整组数组: 形状 = YSVR 声明维度, 值不足补 0/空串（原版按声明形状写满）
                w.ivar = lv.ivar;
                w.typ = decl_typ(lv.ivar);
                auto it = slots.find(lv.ivar);
                if (it != slots.end()) w.dims = it->second.dims;
                auto st = vars_.store_ref().find(lv.ivar);
                if (st != vars_.store_ref().end()) w.elems = st->second;
                w.elems.resize(yssd_count(w.dims), yssd_default_value(w.typ));
            } else if (lv.ok) {
                // 标量/单元素: 原版窗口形状 = 标量（ndim=0）, ivar 记来源变量
                w.ivar = lv.ivar;
                Value v = vars_.get(lv.ivar, lv.flat);
                w.typ = uint8_t(v.typ ? v.typ : decl_typ(lv.ivar));
                w.elems.push_back(v);
            } else {
                Value v = eval(*val_expr, ctx);
                w.typ = uint8_t(v.typ ? v.typ : 1);
                w.elems.push_back(v);
            }
        } else {
            Value v = eval(*val_expr, ctx);
            if (dno >= 3 && dno <= 6 && v.typ == 1 && v.as_int() == 1) {
                // 金样本实证: SAVE[DNO=3..6, G_INT=1] = “引擎系统变量组”标记,
                // 提交时按固定分组写容器（1192/1194、1193、1195/1197、1196）
                w.kind = 1; w.flag = 0x0102;
            } else {
                w.typ = uint8_t(v.typ ? v.typ : 1);
                w.elems.push_back(v);
            }
        }
        note("SAVE buf dno=" + std::to_string(dno) + " ivar=" + std::to_string(w.ivar) +
             " flag=" + std::to_string(w.flag) + " typ=" + std::to_string(w.typ) +
             " elems=" + std::to_string(w.elems.size()));
        gsd_buf_[dno] = std::move(w);
    }
    if (!file.empty()) {
        // 提交: 缓冲 → 内存镜像 + 磁盘（原版 YSSD 二进制, docs/yssd.md）
        auto& img = gsd_files_[file];
        for (auto& kv : gsd_buf_) img[kv.first] = kv.second;
        YssdFile yf;
        yf.version = 0x1E0;
        auto make_chunk = [&](uint16_t iv) {
            YssdChunk ch;
            ch.ivar = iv;
            auto sit = vars_.slots_ref().find(iv);
            if (sit != vars_.slots_ref().end()) {
                ch.typ = sit->second.decl_typ ? sit->second.decl_typ : 1;
                ch.dims = sit->second.dims;
            } else ch.typ = 1;
            auto st = vars_.store_ref().find(iv);
            if (st != vars_.store_ref().end()) ch.elems = st->second;
            ch.elems.resize(yssd_count(ch.dims), yssd_default_value(ch.typ));
            return ch;
        };
        for (auto& kv : img) {
            if (kv.second.flag == 0x0101 && kv.second.blob.empty()) continue;
            YssdWin w = kv.second;
            if (w.kind == 1) {
                w.flag = 0x0102;
                w.ivar = 0;
                w.chunks.clear();
                switch (w.dno) {
                    case 3:
                        w.chunks.push_back(make_chunk(1192));
                        w.chunks.push_back(make_chunk(1194));
                        break;
                    case 4: w.chunks.push_back(make_chunk(1193)); break;
                    case 5:
                        w.chunks.push_back(make_chunk(1195));
                        w.chunks.push_back(make_chunk(1197));
                        break;
                    case 6: w.chunks.push_back(make_chunk(1196)); break;
                }
            }
            yf.windows.push_back(std::move(w));
        }
        if (gsd_embed_) {
            // 内嵌副本 = 除 UI 窗口（3 缩略图 / 4 预览文本 / 1024 自身）外的全部窗口
            YssdFile inner;
            inner.version = 0x1E0;
            for (const auto& w : yf.windows) {
                if (w.dno == 3 || w.dno == 4 || w.dno == 1024) continue;
                inner.windows.push_back(w);
            }
            YssdWin w;
            w.dno = 1024;
            w.flag = 0x0100;
            w.kind = 3;
            // fill35: 序列化失败降级（不抛），内嵌副本留空。
            {
                std::string yerr;
                if (!yssd_serialize(inner, w.blob, &yerr)) {
                    std::cerr << "[error] yssd " << file << " embed: " << yerr << "\n";
                    w.blob.clear();
                }
            }
            yf.windows.push_back(std::move(w));
            gsd_embed_ = false;
            note("SAVE embed dno=1024 inner windows=" + std::to_string(inner.windows.size()) +
                 " bytes=" + std::to_string(w.blob.size()));
        }
        std::string path = save_dir_ + "/" + yssd_base_name(file);
        bool ok = false;
        // fill35: 序列化 + 写盘都走非抛错路径。
        {
            Bytes out;
            std::string yerr;
            if (yssd_serialize(yf, out, &yerr) && write_file_nothrow(path, out)) {
                ok = true;
            } else {
                std::cerr << "[error] yssd " << file << " save: "
                          << (yerr.empty() ? "write failed" : yerr) << "\n";
            }
        }
        note("SAVE commit " + file + " windows=" + std::to_string(yf.windows.size()) +
             " -> " + path + (ok ? " ok" : " FAIL"));
        gsd_buf_.clear();
    }
    t.pc = pc + 1;
}

void Vm::h_fileact(Task& t, const ystb::Cmd& c, size_t pc) {
    // FILEACT[FILE FILE2 FOLDER CREATE COPY DELETE EXEC…]（YSCM arg id: 3=CREATE 4=COPY 5=DELETE）
    // fill16/T38 最小实现: 删除/复制/创建只作用于 --save-dir（basename 化，绝不触碰
    // 原版 save/ 或任意绝对路径）；BMP/JPG/EXEC 等仍为 no-op（截图/外链，非存档链）。
    EvalCtx ctx;
    std::string file, file2;
    bool del = false, copy = false, create = false;
    for (const auto& a : c.args) {
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "FILE") file = eval(a.expr, ctx).as_str();
        else if (an == "FILE2") file2 = eval(a.expr, ctx).as_str();
        else if (an == "DELETE") del = eval(a.expr, ctx).as_int() != 0;
        else if (an == "COPY") copy = eval(a.expr, ctx).as_int() != 0;
        else if (an == "CREATE") create = eval(a.expr, ctx).as_int() != 0;
    }
    auto safe_dest = [&](const std::string& n) -> std::string {
        if (save_dir_.empty() || n.empty()) return std::string();
        std::string base = yssd_base_name(n);
        if (base.empty() || base == "." || base == "..") return std::string();
        return save_dir_ + "/" + base;
    };
    if (del) {
        std::string dst = safe_dest(file);
        int64_t sz = 0;
        if (!dst.empty() && stat_regular_file(dst, sz)) {
            std::remove(dst.c_str());
            note("FILEACT delete " + dst);
        } else {
            note("FILEACT delete 跳过（不在 save_dir 或不存在）: " + file);
        }
    } else if (copy) {
        Bytes data; std::string used;
        if (read_save_file(save_dir_, root_dir_, file, used, data)) {
            std::string dst = safe_dest(file2.empty() ? file : file2);
            if (!dst.empty()) {
                // fill35: 运行时写盘不抛。
                if (write_file_nothrow(dst, data)) note("FILEACT copy " + used + " -> " + dst);
                else {
                    std::cerr << "[error] yssd " << file << " copy write failed: " << dst << "\n";
                    note("FILEACT copy FAIL: " + dst);
                }
            } else note("FILEACT copy 目标非法: " + file2);
        } else note("FILEACT copy 源不存在: " + file);
    } else if (create) {
        std::string dst = safe_dest(file);
        if (!dst.empty()) {
            if (write_file_nothrow(dst, Bytes{})) note("FILEACT create " + dst);
            else {
                std::cerr << "[error] yssd " << file << " create write failed: " << dst << "\n";
                note("FILEACT create FAIL: " + dst);
            }
        }
    } else {
        note("stub FILEACT（BMP/JPG/EXEC 等，非存档链）");
    }
    t.pc = pc + 1;
}

void Vm::h_load(Task& t, const ystb::Cmd& c, size_t pc) {
    EvalCtx ctx;
    std::string file, mem_path, image_id;
    bool has_dno = false;
    bool use_mem = false;
    int64_t dno = 0;
    const std::vector<ystb::ExprIns>* let_expr = nullptr;
    bool let_is_result = false;
    LRef result_lv; bool has_result = false;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "FILE") file = eval(a.expr, ctx).as_str();
        else if (an == "MEM") {
            Value mv = eval(a.expr, ctx);
            if (mv.typ == 3) mem_path = mv.as_str();   // 探测形: MEM=路径字符串
            else { dno = mv.as_int(); has_dno = true; use_mem = true; }  // 窗口读: 从最近 LOAD 的镜像
        }
        else if (an == "DNO") { dno = eval(a.expr, ctx).as_int(); has_dno = true; }
        else if (an == "LET") let_expr = &a.expr;
        else if (an == "ID") image_id = eval(a.expr, ctx).as_str();
        else if (an.compare(0, 4, "G_INT") == 0 || an.compare(0, 4, "G_FLT") == 0 ||
                 an.compare(0, 4, "G_STR") == 0) {
            // 探测形的结果槽（G_INT2=VAR）或恢复形的缺省值（G_INT2=常量）
            if (save_expr_is_lvalue(a.expr)) { result_lv = eval_lvalue(a.expr); has_result = true; }
            else { let_expr = &a.expr; let_is_result = true; }
        }
    }
    // 探测形: LOAD[MEM=<路径>, G_INT2=<结果>] → 结果 = 文件是否存在
    if (!mem_path.empty()) {
        bool exists = gsd_files_.count(mem_path) != 0;
        if (!exists) {
            Bytes raw; std::string used;
            exists = read_save_file(save_dir_, root_dir_, mem_path, used, raw);
        }
        if (has_result && result_lv.ok)
            vars_.set_elem(result_lv.ivar, result_lv.flat, Value::Int(exists ? 1 : 0));
        note("LOAD probe " + mem_path + (exists ? " -> 1" : " -> 0"));
        t.pc = pc + 1;
        return;
    }
    // 恢复形: LOAD[FILE=<名>, DNO=n, LET=<目标>]
    // fill14: LOAD[MEM=<int>, DNO=n] 的窗口读——引擎两段式：先 LOAD[FILE=名] 把存档镜像
    // 拉进内存，后续 MEM 读同一镜像（es.Load 19:400-456 实证）。用最近一次 FILE 名。
    if (!file.empty()) last_load_file_ = file;
    std::string name = file.empty() && use_mem ? last_load_file_ : file;
    auto fit = gsd_files_.find(name);
    if (fit == gsd_files_.end()) {
        // 磁盘载入（惰性: 一次性读入内存镜像）。原版 YSSD 优先; YNGSD1 保留只读兼容。
        Bytes raw; std::string used;
        if (read_save_file(save_dir_, root_dir_, name, used, raw)) {
            auto& img = gsd_files_[name];
            if (raw.size() >= 4 && std::memcmp(raw.data(), "YSSD", 4) == 0) {
                YssdFile yf;
                std::string yerr;
                if (yssd_parse(raw, yf, &yerr)) {
                    for (auto& w : yf.windows) {
                        uint16_t d = w.dno;
                        img[d] = std::move(w);
                    }
                    note("LOAD YSSD " + name + " windows=" + std::to_string(yf.windows.size()) +
                         " path=" + used);
                } else {
                    // fill35: 解析失败降级为"无效存档"，不抛、不终止游戏。
                    std::cerr << "[error] yssd " << name << " " << yerr << "\n";
                    note("LOAD YSSD " + name + " 解析失败: " + yerr);
                    gsd_files_.erase(name);   // 按"文件不存在/无效"处理
                }
            } else if (raw.size() >= 6 && std::memcmp(raw.data(), "YNGSD1", 6) == 0) {
                // 旧自有格式（fill14 前）: 行式文本 w <slot> <n> 后每元素 typ 值
                std::istringstream is(std::string(raw.begin(), raw.end()));
                std::string magic; is >> magic;
                while (!is.eof()) {
                    std::string tag;
                    is >> tag;
                    if (tag != "w") break;
                    int64_t slot = 0, cnt = 0;
                    is >> slot >> cnt;
                    YssdWin w;
                    w.dno = uint16_t(slot);
                    w.flag = 0x0100;
                    w.elems.resize(size_t(cnt));
                    bool has_str = false;
                    for (auto& v : w.elems) {
                        int typ = 0;
                        std::string sv;
                        is >> typ;
                        if (typ == 3) { std::getline(is, sv); has_str = true; }
                        else is >> sv;
                        switch (typ) {
                            case 1: v = Value::Int(std::strtoll(sv.c_str(), nullptr, 10)); break;
                            case 2: v = Value::Flt(std::strtod(sv.c_str(), nullptr)); break;
                            case 3: v = Value::Str(sv); break;
                            default: v = Value::None(); break;
                        }
                    }
                    w.typ = has_str ? 3 : 1;
                    w.dims = {uint32_t(cnt)};
                    img[slot] = std::move(w);
                }
                note("LOAD disk " + name + " (YNGSD1) slots=" + std::to_string(img.size()));
            } else {
                note("LOAD " + name + " 未知格式, 跳过 (" + used + ")");
            }
            fit = gsd_files_.find(name);
        }
    }
    bool exists = fit != gsd_files_.end();
    if (exists && has_dno) {
        auto sit = fit->second.find(dno);
        if (sit != fit->second.end()) {
            const YssdWin& w = sit->second;
            bool restored = false;
            if (!image_id.empty() && w.flag == 0x0101) {
                auto& layer = cg_layers_[image_id];
                if (std::getenv("YURIS_SCENE_LOG"))
                    std::cerr << "[thumbnail-load] f=" << frames_ << " slot=" << name
                              << " bytes=" << w.blob.size() << '\n';
                layer.id = image_id;
                layer.image = w.blob.empty() ? nullptr : std::make_shared<const Bytes>(w.blob);
                if (layer.image) layer.cleared = false;
                if (display_->on_cg_attr) display_->on_cg_attr(layer);
                if (display_->on_cg_image) display_->on_cg_image(image_id, layer.image);
                restored = true;
            }
            if (let_expr) {
                LRef lv = eval_lvalue(*let_expr);
                if (lv.ok && lv.arr) {
                    for (size_t i = 0; i < w.elems.size(); ++i)
                        vars_.set_elem(lv.ivar, int64_t(i), w.elems[i]);
                    restored = true;
                    note("LOAD restore " + name + " dno=" + std::to_string(dno) +
                         " -> ARR var[" + std::to_string(lv.ivar) + "] elems=" +
                         std::to_string(w.elems.size()));
                    // 金样本验收探针（T37）
                    if (lv.ivar == 1139 && w.elems.size() >= 256u * 256u) {
                        auto at = [&](int r, int cc) {
                            return w.elems[size_t(r) * 256u + size_t(cc)].as_int();
                        };
                        note("GSD config 1139: master=" + std::to_string(at(1, 1)) +
                             " bgm=" + std::to_string(at(1, 2)) +
                             " se=" + std::to_string(at(1, 3)) +
                             " vo=" + std::to_string(at(1, 4)) +
                             " spd[120][1]=" + std::to_string(at(120, 1)));
                    } else if (lv.ivar == 1142) {
                        size_t nz = 0;
                        for (const auto& v : w.elems) if (v.as_int() != 0) ++nz;
                        note("GSD kidoku 1142: elems=" + std::to_string(w.elems.size()) +
                             " nonzero=" + std::to_string(nz));
                    } else if (lv.ivar == 2763 || lv.ivar == 2905) {
                        size_t nz = 0;
                        for (const auto& v : w.elems) if (!v.s.empty()) ++nz;
                        note("GSD list var[" + std::to_string(lv.ivar) + "]: elems=" +
                             std::to_string(w.elems.size()) + " nonempty=" + std::to_string(nz));
                    }
                } else if (lv.ok) {
                    if (!w.elems.empty())
                        vars_.set_elem(lv.ivar, lv.flat, w.elems[0]);
                    restored = true;
                    note("LOAD restore " + name + " dno=" + std::to_string(dno) +
                         " -> var[" + std::to_string(lv.ivar) + "]");
                }
            }
            // 容器窗口 + 常量目标: 引擎系统变量组, 按 chunk 的 ivar 直接写变量
            if (!restored && w.flag == 0x0102) {
                for (const auto& ch : w.chunks) {
                    for (size_t i = 0; i < ch.elems.size(); ++i)
                        vars_.set_elem(ch.ivar, int64_t(i), ch.elems[i]);
                    note("LOAD chunk " + name + " dno=" + std::to_string(dno) +
                         " var[" + std::to_string(ch.ivar) + "] elems=" +
                         std::to_string(ch.elems.size()));
                }
                restored = true;
            }
            if (!restored)
                note("LOAD " + name + " dno=" + std::to_string(dno) +
                     " flag=" + std::to_string(w.flag) + " 无恢复目标（UI 数据）, 跳过");
        } else {
            note("LOAD " + name + " dno=" + std::to_string(dno) + " 无此槽, 跳过");
        }
    } else if (!exists) {
        note("LOAD " + name + " —— 无存档文件, 跳过（语料: 既読数据类文件）");
    }
    t.pc = pc + 1;
}

void Vm::h_math(Task& task, const ystb::Cmd& cmd, size_t pc) {
    task.pc = pc + 1;
    EvalCtx ctx;
    LRef dest;
    Value input;
    double second = 0;
    const auto& args = yscm_.cmds[cmd.code].args;
    using Unary = double (*)(double);
    static const std::pair<const char*, Unary> unary[] = {
        {"SIN", std::sin}, {"COS", std::cos}, {"TAN", std::tan}, {"ASIN", std::asin},
        {"ACOS", std::acos}, {"SINH", std::sinh}, {"COSH", std::cosh}, {"TANH", std::tanh},
        {"ATAN", std::atan}, {"SQRT", std::sqrt}, {"ABS", std::fabs}, {"EXP", std::exp},
        {"LOG", std::log}, {"LOG10", std::log10},
    };
    const std::string* operation = nullptr;
    for (const auto& arg : cmd.args) {
        if (arg.kind != ystb::ArgKind::Expr || arg.id >= args.size()) continue;
        const auto& name = args[arg.id].name;
        if (name == "LET") dest = eval_lvalue(arg.expr);
        else if (name == "SET") input = eval(arg.expr, ctx);
        else if (name == "SET2") second = eval(arg.expr, ctx).as_flt();
        else if (name != "SETSTR" && !operation) operation = &name;
    }
    if (!dest.ok || dest.arr || !operation) return;
    if (*operation == "ABS" && input.typ == 1) {
        if (input.i != INT64_MIN && input.i < 0) input.i = -input.i;
        vars_.set_elem(dest.ivar, dest.flat, input);
        return;
    }
    const double value = input.as_flt();
    double result;
    if (*operation == "POW") result = std::pow(value, second);
    else if (*operation == "ATAN2") result = std::atan2(value, second);
    else {
        const auto it = std::find_if(std::begin(unary), std::end(unary),
                                     [&](const auto& op) { return *operation == op.first; });
        if (it == std::end(unary)) return;
        result = it->second(value);
    }
    vars_.set_elem(dest.ivar, dest.flat, Value::Flt(std::isfinite(result) ? result : 0.0));
}

void Vm::h_math3d(Task& task, const ystb::Cmd& cmd, size_t pc) {
    task.pc = pc + 1;
    LRef integers, floats;
    const auto& args = yscm_.cmds[cmd.code].args;
    for (const auto& arg : cmd.args) {
        if (arg.kind != ystb::ArgKind::Expr || arg.id >= args.size()) continue;
        if (args[arg.id].name == "INT") integers = eval_lvalue(arg.expr);
        else if (args[arg.id].name == "FLT") floats = eval_lvalue(arg.expr);
    }
    if (!integers.ok || !integers.arr || !floats.ok || !floats.arr) return;
    const auto* shape = vars_.slot_of(floats.ivar);
    if (!shape || shape->dims.size() != 1 || shape->dims[0] <= 34) return;
    auto i = [&](int index) {
        const auto* value = vars_.value_at(integers.ivar, index);
        return value ? value->as_int() : int64_t(0);
    };
    auto f = [&](int index) {
        const auto* value = vars_.value_at(floats.ivar, index);
        return value ? value->as_flt() : 0.0;
    };
    const double scale_x = f(16), scale_y = f(17);
    const double center_x = f(18), center_y = f(19);
    double x = f(13) - center_x * scale_x / 100.0;
    double y = f(14) - center_y * scale_y / 100.0;
    double perspective = 1.0;
    if (i(7) == 0) {
        const double camera_x = f(3) + f(28);
        const double camera_y = f(4) + f(29);
        const double depth = f(5) + f(30) + f(27);
        const double mx = f(20) / 100.0, my = f(21) / 100.0;
        const double bg_scale = std::exp2((depth - f(8)) / 100.0);
        perspective = std::exp2((depth - f(15)) / 100.0);
        x = (f(6) - f(9) - camera_x * mx) * bg_scale + f(11) * mx + i(5) * 0.5;
        y = (f(7) - f(10) - camera_y * my) * bg_scale + f(12) * my + i(6) * 0.5;
        if (i(1) != i(2)) {
            x += f(9) * bg_scale;
            y += f(10) * bg_scale;
            if (i(4) == 0) {
                x += (f(13) * mx - center_x) * perspective;
                y += (f(14) * my - center_y) * perspective;
            } else {
                perspective = std::exp2((depth - f(24)) / 100.0);
                x += ((f(13) + f(22)) * mx - center_x - f(25)) * perspective;
                y += ((f(14) + f(23)) * my - center_y - f(26)) * perspective;
            }
        }
        x += center_x * (100.0 - scale_x) * perspective / 100.0;
        y += center_y * (100.0 - scale_y) * perspective / 100.0;
    }
    const double results[] = {x, y, scale_x * perspective, scale_y * perspective};
    for (int axis = 0; axis < 4; ++axis) {
        const double result = std::isfinite(results[axis]) ? results[axis] : 0.0;
        Value output = Value::Flt(result);
        if (shape->decl_typ == 1) {
            constexpr double max_exact = 9007199254740991.0;
            output = Value::Int(int64_t(std::round(std::clamp(result, -max_exact, max_exact))));
        }
        vars_.set_elem(floats.ivar, 31 + axis, output);
    }
}

// ---- CG 族（官方手册 cg/cg.html + cgact.html） ----
bool Vm::run_visibility_loop(Task& task, const ystb::Cmd& cmd, size_t pc) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") || std::getenv("YURIS_VM_HOT_FRAMES") ||
                                 std::getenv("YURIS_CG_TRACE");
    if (disabled || trace_on() || notes_on_ || perf_ || task.loop_stack.empty() || !display_->cg_matches)
        return false;
    auto found = visibility_loops_.find(&cmd);
    if (found == visibility_loops_.end()) return false;
    auto& loop = task.loop_stack.back();
    const auto* lc = vars_.value_at(48, -1);
    if (loop.loop_pc + 1 != pc || loop.lc < 1 || loop.lc > 32 || loop.remaining < 1 ||
        loop.remaining > 33-loop.lc || !lc || lc->typ != 1 || lc->i != loop.lc) return false;
    auto& plan = found->second;
    const auto* name = vars_.get_str_ref(plan.name, -1);
    const auto* number = vars_.value_at(plan.numeric, -1);
    const auto* selected = vars_.value_at(plan.selected, -1);
    if (!name || !number || number->typ != 1 || !selected || selected->typ != 1) return false;
    const auto count = uint64_t(loop.remaining);
    const auto extra = 2*count - 1;
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;
    if (plan.layer_ids.size() >= 256 && !plan.layer_ids.count(*name)) plan.layer_ids.clear();
    auto& ids = plan.layer_ids[*name];
    const auto end = size_t(loop.lc + loop.remaining);
    while (ids.size() < end)
        ids.push_back(plan.prefix + *name + std::to_string(ids.size()));
    std::array<CgLayer*, 32> layers;
    for (auto i = size_t(loop.lc); i < end; ++i) {
        auto layer = cg_layers_.find(ids[i]);
        if (layer == cg_layers_.end()) return false;
        layers[i-1] = &layer->second;
    }
    for (auto i = size_t(loop.lc); i < end; ++i) {
        auto& layer = *layers[i-1];
        auto& attr = plan.alpha ? layer.alpha : layer.z;
        const bool visible = selected->i == int64_t(i);
        if (attr == number->i && layer.visible == visible && display_->cg_matches(layer)) continue;
        attr = number->i;
        layer.visible = visible;
        if (display_->on_cg_attr) display_->on_cg_attr(layer);
    }
    const auto& cmds = script_cache_[task.iscr]->cmds;
    stats_counts_[cmd.code] += count-1;
    stats_counts_[cmds[pc+1].code] += count;
    unchanged_visibility_steps_ += extra;
    steps_ += extra;
    task.steps_in_frame += extra;
    vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
    task.loop_stack.pop_back();
    task.pc = pc+2;
    return true;
}

bool Vm::run_alpha_clear_loop(Task& task, const ystb::Cmd& cmd, size_t pc,
                              const AlphaClearLoop& plan) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") || std::getenv("YURIS_VM_HOT_FRAMES") ||
                                 std::getenv("YURIS_CG_TRACE");
    if (disabled || trace_on() || notes_on_ || perf_ || task.loop_stack.empty() || !display_->cg_matches)
        return false;
    const auto& loop = task.loop_stack.back();
    if (loop.loop_pc + 1 != pc || loop.lc != 1 || loop.remaining != 100) return false;
    const auto* lc = vars_.value_at(48, -1);
    const auto* prefix = vars_.get_str_ref(plan.prefix, -1);
    const auto* group = vars_.value_at(plan.group, -1);
    if (!lc || lc->typ != 1 || lc->i != 1 || !prefix ||
        (*prefix != "SPL" && *prefix != "SPLBUF" && *prefix != "SPBUF") ||
        !group || group->typ != 1 || group->i < 0 || group->i >= 100)
        return false;
    constexpr uint64_t extra = 199;
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;
    const auto base = group->i * 100;
    for (int i = 1; i <= 100; ++i) {
        const auto id = *prefix + std::to_string(base + i);
        auto [row, inserted] = cg_layers_.try_emplace(id);
        auto& layer = row->second;
        if (inserted) layer.id = id;
        if (!inserted && layer.alpha == 0 && display_->cg_matches(layer)) continue;
        layer.alpha = 0;
        if (display_->on_cg_attr) {
            vars_.set_elem(48, -1, Value::Int(i));
            display_->on_cg_attr(layer);
        }
    }
    stats_counts_[cmd.code] += 99;
    stats_counts_[script_cache_[task.iscr]->cmds[pc+1].code] += 100;
    steps_ += extra;
    task.steps_in_frame += extra;
    alpha_clear_steps_ += extra;
    vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
    task.loop_stack.pop_back();
    task.pc = pc+2;
    return true;
}

void Vm::h_cg(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.vm_search == ystb::Cmd::Search::VisibilityLoop && run_visibility_loop(t, c, pc)) return;
    if (c.vm_search == ystb::Cmd::Search::AlphaClear) {
        const auto it = alpha_clear_loops_.find(&c);
        if (it != alpha_clear_loops_.end() && run_alpha_clear_loop(t, c, pc, it->second)) return;
    }
    // CG[ID=str FILE=str E=0/1 A=0~256 X= Y= Z= SX= SY= MODE=0~18 T= TID= TA=]
    // 语义: 已有层 + FILE → 仅换图, 属性保持; 无 FILE → 属性设定
    EvalCtx ctx;
    CgLayer layer;
    layer.id = "?";
    bool has_id = false, has_file = false, has_a = false;
    bool has_y = false, has_z = false, has_e = false, has_mode = false;
    bool has_scale_x = false, has_scale_y = false;
    std::string file;
    int64_t alpha = 256;
    int64_t wipe_progress = -1, wipe_precision = 1;
    std::string wipe_rule;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") { layer.id = eval(a.expr, ctx).as_str(); has_id = true; }
        else if (an == "FILE") { file = eval(a.expr, ctx).as_str(); has_file = true; }
        else if (an == "E") { layer.visible = eval(a.expr, ctx).as_int() != 0; has_e = true; }
        else if (an == "A") { alpha = eval(a.expr, ctx).as_int(); has_a = true; }
        else if (an == "X" || an == "FX") {
            const auto value = eval(a.expr, ctx).as_int();
            const bool fraction = an == "FX";
            layer.x = fraction ? value / 100 : value;
            layer.x_fraction = fraction ? int8_t(value % 100) : 0;
            layer.authored_x = true;
        } else if (an == "Y" || an == "FY") {
            const auto value = eval(a.expr, ctx).as_int();
            const bool fraction = an == "FY";
            layer.y = fraction ? value / 100 : value;
            layer.y_fraction = fraction ? int8_t(value % 100) : 0;
            has_y = true;
        }
        else if (an == "Z") { layer.z = eval(a.expr, ctx).as_int(); has_z = true; }
        else if (an == "SX") layer.sx = eval(a.expr, ctx).as_int();
        else if (an == "SY") layer.sy = eval(a.expr, ctx).as_int();
        else if (an == "MODE") { layer.mode = eval(a.expr, ctx).as_int(); has_mode = true; }
        else if (an == "T") wipe_progress = eval(a.expr, ctx).as_int();
        else if (an == "TID") wipe_rule = eval(a.expr, ctx).as_str();
        else if (an == "TA") wipe_precision = eval(a.expr, ctx).as_int();
        else if (an == "FBX") { layer.scale_x = eval(a.expr, ctx).as_int(); has_scale_x = true; }
        else if (an == "FBY") { layer.scale_y = eval(a.expr, ctx).as_int(); has_scale_y = true; }
    }
    // 调试（fill18/T41）: YURIS_CG_TRACE=<id 子串> → 打印 CG 实参的 param-id/名 映射
    static const char* cg_trace = std::getenv("YURIS_CG_TRACE");
    auto entry = cg_layers_.try_emplace(layer.id);
    const bool existed = !entry.second;
    auto& cur = entry.first->second;
    if (const char* dbg = cg_trace) {
        const auto& picture = has_file ? file : cur.file;
        const bool match = *dbg == '@' ? picture.find(dbg + 1) != std::string::npos
                                       : layer.id.find(dbg) != std::string::npos;
        if (match && (layer.authored_x || has_y || has_scale_x || has_scale_y || has_file || !wipe_rule.empty())) {
            std::string d = "[cgt] id=" + layer.id;
            for (const auto& a : c.args) {
                if (a.kind != ystb::ArgKind::Expr) { d += " <none>"; continue; }
                const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                              ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
                Value vv = eval(a.expr, ctx);
                d += " {" + std::to_string(a.id) + ":" + an + "=" +
                     (vv.typ == 3 ? vv.s : std::to_string(vv.as_int())) + "}";
            }
            std::cerr << "[cgt] f=" << frames_ << " t=" << uint32_t(input_state_.os_time[1])
                      << " file=" << picture << " " << d << "\n";
        }
    }
    if (existed) {
        if (has_file) cur.file = file;
        if (has_a) cur.alpha = alpha;
        if (layer.authored_x) {
            cur.x = layer.x;
            cur.x_fraction = layer.x_fraction;
            cur.authored_x = true;
        }
        if (has_y) { cur.y = layer.y; cur.y_fraction = layer.y_fraction; }
        if (has_scale_x) cur.scale_x = layer.scale_x;
        if (has_scale_y) cur.scale_y = layer.scale_y;
        if (has_z) cur.z = layer.z;
        if (has_e) cur.visible = layer.visible;
        if (has_mode) cur.mode = layer.mode;
    } else {
        cur = layer;
        cur.file = file;
        cur.alpha = has_a ? alpha : 256;
    }
    if (has_file) cur.has_file = true;  // FILE="" explicitly creates a placeholder.
    if (has_file && display_->on_cg_load)
        display_->on_cg_load(layer.id, file);
    // fill18/T41: 属性 → 渲染层（X/Y/Z/A/MODE/E）
    if (has_file) {
        cur.reversed = false;
        cur.cleared = false;
        cur.image.reset();
    }
    if (display_->on_cg_attr) display_->on_cg_attr(cur);
    if (display_->on_cg_wipe && wipe_progress >= 0 && !wipe_rule.empty()) {
        const auto rule = cg_layers_.find(wipe_rule);
        if (rule != cg_layers_.end())
            display_->on_cg_wipe(wipe_rule, int(std::min<int64_t>(wipe_progress, 256)),
                                 int(std::clamp<int64_t>(wipe_precision, 1, 256)), rule->second.reversed);
    }
    // BT 状态层几何回填（fill8）: 语料时序 = BT 注册期测量（层未建→1237/1238[slot]=0）
    // → 同帧稍后 DRAW 环建层带文件。真机按钮可点击 ⇒ 按钮命中矩形 = 图像实际尺寸。
    // 层 id 命名 "BT.<STATE><1216[slot]><n>"（语料 BT.OFFES.CSEL.BACK=0=1 实证）→
    // 反查 slot 回填 1237/1238[slot]; 首帧后尺寸被 shell cg_size 缓存, 热路径无解析。
    if (has_file && display_->cg_size && layer.id.compare(0, 3, "BT.") == 0) {
        static const struct { const char* pfx; } states[] = {
            {"BT.ONOVER"}, {"BT.ONOV"}, {"BT.OVER"}, {"BT.OFF"}, {"BT.ON"}, {"BT.MASK"},
        };
        for (const auto& st : states) {
            std::string p = st.pfx;
            if (layer.id.compare(0, p.size(), p) != 0) continue;
            std::string rest = layer.id.substr(p.size());
            for (int s = 1; s < 400; ++s) {
                const auto* pre = vars_.get_str_ref(1216, s);
                if (!pre || pre->empty() || rest.compare(0, pre->size(), *pre) != 0) continue;
                int64_t w = 0, h = 0;
                if (display_->cg_size(file, w, h) && w > 0 && h > 0) {
                    vars_.set_elem(1237, s, Value::Int(w));
                    vars_.set_elem(1238, s, Value::Int(h));
                    note("BT-geom slot=" + std::to_string(s) + " <- " +
                         std::to_string(w) + "x" + std::to_string(h));
                }
                break;
            }
            break;
        }
    }
    if (notes_on_) note("CG id=" + layer.id + " file=" + cur.file +
         " A=" + std::to_string(cur.alpha) + " E=" + std::to_string(cur.visible ? 1 : 0) +
         " xy=" + std::to_string(cur.x) + "," + std::to_string(cur.y) +
         " z=" + std::to_string(cur.z) +
         (existed ? " (attr-keep)" : " (new)"));
    t.pc = pc + 1;
}

bool Vm::run_sprite_end_loop(Task& task, const ystb::Cmd& cmd, size_t pc,
                             const SpriteEndLoop& plan) {
    static const bool disabled = std::getenv("YURIS_NO_FAST") || std::getenv("YURIS_VM_HOT_FRAMES");
    if (disabled || trace_on() || notes_on_ || perf_ || task.loop_stack.empty()) return false;
    const auto& loop = task.loop_stack.back();
    const auto* counter = vars_.value_at(48, -1);
    const auto* group = vars_.value_at(plan.group, -1);
    if (loop.loop_pc + 1 != pc || loop.lc != 1 || loop.remaining != 100 ||
        !counter || counter->typ != 1 || counter->i != 1 ||
        !group || group->typ != 1 || group->i <= 0 || group->i >= 100) return false;
    const auto extra = uint64_t(100 * (plan.prefixes.size() + 1) - 1);
    if (extra > frame_quota_ - task.steps_in_frame || extra > max_steps_ - steps_) return false;
    std::array<const std::string*, 6> prefixes{};
    for (size_t i = 0; i < plan.prefixes.size(); ++i) {
        prefixes[i] = vars_.get_str_ref(plan.prefixes[i], -1);
        if (!prefixes[i] || prefixes[i]->empty()) return false;
        const char suffix = prefixes[i]->back();
        if (suffix >= '0' && suffix <= '9') return false;
    }
    // Collect only the existing IDs. Apply CGEND in the original slot and
    // prefix order. If a prefix repeats, the first occurrence removes its IDs.
    std::array<std::array<const std::string*, 6>, 100> matches{};
    const auto base = std::to_string(group->i);
    const auto last = std::to_string(group->i * 100 + 100);
    for (size_t i = 0; i < plan.prefixes.size(); ++i) {
        const auto previous = prefixes.begin() + i;
        if (std::find_if(prefixes.begin(), previous, [&](const std::string* earlier) {
                return *earlier == *prefixes[i];
            }) != previous) continue;
        const auto prefix = *prefixes[i] + base;
        for (auto it = cg_layers_.lower_bound(prefix + "01"); it != cg_layers_.end(); ++it) {
            const auto& key = it->first;
            if (key.compare(0, prefix.size(), prefix) != 0) break;
            if (key.size() != prefix.size() + 2) continue;
            const char tens = key[prefix.size()], ones = key.back();
            if (tens < '0' || tens > '9' || ones < '0' || ones > '9') continue;
            const auto number = (tens - '0') * 10 + (ones - '0');
            if (number) matches[number-1][i] = &it->first;
        }
        const auto final = cg_layers_.find(*prefixes[i] + last);
        if (final != cg_layers_.end()) matches.back()[i] = &final->first;
    }
    for (size_t slot = 0; slot < matches.size(); ++slot) {
        for (size_t i = 0; i < plan.prefixes.size(); ++i) {
            if (!matches[slot][i]) continue;
            const auto id = *matches[slot][i];
            if (cg_layers_.erase(id) && display_->on_cg_end) {
                vars_.set_elem(48, -1, Value::Int(slot+1));
                display_->on_cg_end(id);
            }
        }
    }
    stats_counts_[cmd.code] += 100 * plan.prefixes.size() - 1;
    stats_counts_[script_cache_[task.iscr]->cmds[pc+plan.prefixes.size()].code] += 100;
    steps_ += extra;
    task.steps_in_frame += extra;
    sprite_end_steps_ += extra;
    vars_.set_elem(48, -1, Value::Int(loop.saved_lc));
    task.loop_stack.pop_back();
    task.pc = pc + plan.prefixes.size() + 1;
    return true;
}

void Vm::h_cgend(Task& t, const ystb::Cmd& c, size_t pc) {
    if (c.vm_search == ystb::Cmd::Search::SpriteEnd) {
        const auto it = sprite_end_loops_.find(&c);
        if (it != sprite_end_loops_.end() && run_sprite_end_loop(t, c, pc, it->second)) return;
    }
    if (!c.args.empty() && c.args[0].kind == ystb::ArgKind::Expr) {
        EvalCtx ctx;
        const auto id = eval(c.args[0].expr, ctx).as_str();
        if (cg_layers_.erase(id) && display_->on_cg_end)
            display_->on_cg_end(id);
    }
    t.pc = pc + 1;
}

void Vm::h_font(Task& t, const ystb::Cmd& c, size_t pc) {
    EvalCtx ctx;
    const auto& args = yscm_.cmds[c.code].args;
    for (const auto& arg : c.args) {
        if (arg.id >= args.size() || arg.kind != ystb::ArgKind::Expr) continue;
        const auto& name = args[arg.id].name;
        if (name == "SY") script_font_.size = int(std::clamp<int64_t>(eval(arg.expr, ctx).as_int(), 6, 96));
        else if (name == "COLOR") script_font_.color = uint32_t(std::clamp<int64_t>(eval(arg.expr, ctx).as_int(), 0, 0xffffff));
        else if (name == "BOLD") script_font_.bold = eval(arg.expr, ctx).truthy();
    }
    t.pc = pc + 1;
}

void Vm::h_cgact(Task& t, const ystb::Cmd& c, size_t pc) {
    // CGACT[加工族]（手册 cgact.html）: COPY/SWAP/SIZE/ROTATION/TEXT-on-layer...
    // headless 覆盖: COPY/COPY2/SWAP（图层表操作）; 图像加工族记录透传
    EvalCtx ctx;
    std::string id, id2;
    int64_t set_val = 0;
    bool has_copy = false, has_swap = false, has_set = false, has_text = false;
    bool resize_rule = false, reverse_rule = false, merge = false;
    bool rectpaint3 = false, draw_text = false;
    std::string setstr;
    std::string dbgtxt;   // YURIS_CG_TRACE: CGACT 实参映射调试
    int64_t x = 0, y = 0, x2 = 0, y2 = 0;
    bool has_x = false, has_y = false, has_x2 = false, has_y2 = false;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") id = eval(a.expr, ctx).as_str();
        else if (an == "ID2") id2 = eval(a.expr, ctx).as_str();
        else if (an == "SET") { set_val = eval(a.expr, ctx).as_int(); has_set = true; }
        else if (an == "SETSTR") { setstr = eval(a.expr, ctx).as_str(); has_text = true; }
        else if (an == "X") { x = eval(a.expr, ctx).as_int(); has_x = true; }
        else if (an == "Y") { y = eval(a.expr, ctx).as_int(); has_y = true; }
        else if (an == "X2") { x2 = eval(a.expr, ctx).as_int(); has_x2 = true; }
        else if (an == "Y2") { y2 = eval(a.expr, ctx).as_int(); has_y2 = true; }
        else if (an == "COPY") has_copy = eval(a.expr, ctx).as_int() != 0;
        else if (an == "COPY2") has_copy = eval(a.expr, ctx).as_int() != 0;
        else if (an == "SWAP") has_swap = eval(a.expr, ctx).as_int() != 0;
        else if (an == "SIZE" || an == "SIZE2") resize_rule = eval(a.expr, ctx).as_int() != 0;
        else if (an == "REVERSE") reverse_rule = eval(a.expr, ctx).as_int() != 0;
        else if (an == "MERGE2") merge = eval(a.expr, ctx).as_int() != 0;
        else if (an == "RECTPAINT3") rectpaint3 = eval(a.expr, ctx).as_int() != 0;
        else if (an == "TEXT") draw_text = eval(a.expr, ctx).truthy();
        // 其余加工族（SIZE/ROTATION/MOSAIC/...）记录透传
        if (const char* dbg = std::getenv("YURIS_CG_TRACE")) {
            (void)dbg;
            Value vv = eval(a.expr, ctx);
            dbgtxt += " {" + an + "=" + (vv.typ == 3 ? vv.s : std::to_string(vv.as_int())) + "}";
        }
    }
    if (const char* dbg = std::getenv("YURIS_CG_TRACE")) {
        if (id.find(dbg) != std::string::npos || id2.find(dbg) != std::string::npos)
            std::fprintf(stderr, "[cgat] f=%llu id=%s id2=%s%s\n",
                         (unsigned long long)frames_, id.c_str(), id2.c_str(), dbgtxt.c_str());
    }
    // A full-surface transparent fill is used by the SDK to clear a thumbnail
    // before populating it. Retain the surface dimensions and button geometry.
    if (rectpaint3 && has_set && set_val == 0 && !has_x && !has_x2 && !has_y && !has_y2) {
        const auto layer = cg_layers_.find(id);
        if (display_->clear_cg_text) display_->clear_cg_text(id);
        if (layer != cg_layers_.end() && !layer->second.cleared) {
            layer->second.image.reset();
            layer->second.cleared = true;
            if (display_->on_cg_attr) display_->on_cg_attr(layer->second);
        }
        t.pc = pc + 1;
        return;
    }
    // ERIS captures the live screen into SLTEMP before opening the save UI.
    // Other framebuffer copies may need a full-resolution render target.
    if (has_copy && id2 == "SLTEMP" && (id == ":/W0/" || id == "DXBUF") && display_->capture_screen) {
        auto& target = cg_layers_[id2];
        target.id = id2;
        auto frame = display_->capture_screen();
        if (std::getenv("YURIS_SCENE_LOG"))
            std::cerr << "[thumbnail-capture] f=" << frames_ << " target=" << id2
                      << " bytes=" << frame.size() << '\n';
        target.image = frame.empty() ? nullptr : std::make_shared<const Bytes>(std::move(frame));
        if (target.cleared) {
            target.cleared = false;
            if (display_->on_cg_attr) display_->on_cg_attr(target);
        }
        if (display_->on_cg_image) display_->on_cg_image(id2, target.image);
        t.pc = pc + 1;
        return;
    }
    if (merge && !id2.empty()) {
        const auto source = cg_layers_.find(id);
        const auto target = cg_layers_.find(id2);
        if (source != cg_layers_.end() && target != cg_layers_.end() && source->second.image) {
            target->second.image = source->second.image;
            if (target->second.cleared) {
                target->second.cleared = false;
                if (display_->on_cg_attr) display_->on_cg_attr(target->second);
            }
            if (display_->on_cg_image) display_->on_cg_image(id2, target->second.image);
            t.pc = pc + 1;
            return;
        }
    }
    const auto rule = (resize_rule || reverse_rule) ? cg_layers_.find(id) : cg_layers_.end();
    if (rule != cg_layers_.end() &&
        (rule->second.file.rfind("cg/tr/", 0) == 0 || rule->second.file.rfind("cg\\tr\\", 0) == 0)) {
        if (reverse_rule) rule->second.reversed = !rule->second.reversed;
        if (resize_rule && !id2.empty() && id2 != id) {
            const auto [entry, created] = cg_layers_.try_emplace(id2);
            auto& dst = entry->second;
            if (created) dst.visible = false;
            dst.id = id2;
            dst.file = rule->second.file;
            dst.reversed = rule->second.reversed;
            dst.cleared = rule->second.cleared;
            if (display_->on_cg_load) display_->on_cg_load(id2, dst.file);
            if (display_->on_cg_attr) display_->on_cg_attr(dst);
        }
    } else if (has_swap && cg_layers_.count(id) && cg_layers_.count(id2)) {
        std::swap(cg_layers_[id], cg_layers_[id2]);
        cg_layers_[id].id = id; cg_layers_[id2].id = id2;
        if (notes_on_) note("CGACT SWAP " + id + "<->" + id2);
        // fill18: 换图后两层的纹理与属性都要重同步
        if (display_->on_cg_load) {
            if (!cg_layers_[id].file.empty()) display_->on_cg_load(id, cg_layers_[id].file);
            if (!cg_layers_[id2].file.empty()) display_->on_cg_load(id2, cg_layers_[id2].file);
        }
        if (display_->on_cg_attr) {
            display_->on_cg_attr(cg_layers_[id]);
            display_->on_cg_attr(cg_layers_[id2]);
        }
    } else if (has_copy && cg_layers_.count(id)) {
        // 手册: CGACT COPY 只复制图像内容 —— 目标层的 X/Y/Z/A/E/MODE 保持
        // （fill18/T41: 旧实现整层复制，BT 按钮态层被临时层 BT.OFF.TMP 的 z=1 覆盖，
        //   按钮被背景盖住 / 排序错乱）
        auto dit = cg_layers_.find(id2);
        CgLayer dst;
        if (dit != cg_layers_.end()) dst = dit->second;      // 保留目标属性
        else dst = cg_layers_[id];                            // 目标不存在 → 完整复制
        dst.id = id2;
        dst.reversed = cg_layers_[id].reversed;
        dst.cleared = cg_layers_[id].cleared;
        dst.image = cg_layers_[id].image;
        dst.has_file = cg_layers_[id].has_file;
        dst.file = cg_layers_[id].file;                       // 图像来自源层
        // fill18/T41: COPY2 裁切矩形 X..X2 / Y..Y2（X2/Y2 为排他末端; 见 trace
        // "COPY2=1 X=0 X2=135" 切出 135px 宽的按钮态图）——此前未裁切 → 按钮态
        // 层显示整张雪碧图（CONFIG/LOAD 画面叠字）。
        if (has_x || has_x2 || has_y || has_y2) {
            int64_t cx = has_x ? x : 0;
            int64_t cy = has_y ? y : 0;
            int64_t cw = has_x2 ? (x2 - cx) : 0;
            int64_t ch = has_y2 ? (y2 - cy) : 0;
            dst.has_crop = (cw > 0 || ch > 0);
            dst.cx = cx; dst.cy = cy; dst.cw = cw > 0 ? cw : 0; dst.ch = ch > 0 ? ch : 0;
        }
        cg_layers_[id2] = dst;
        if (notes_on_) note("CGACT COPY " + id + "->" + id2);
        if (!dst.file.empty() && display_->on_cg_load) display_->on_cg_load(id2, dst.file);
        if (display_->on_cg_attr) display_->on_cg_attr(cg_layers_[id2]);
        if (display_->on_cg_image && dst.image) display_->on_cg_image(id2, dst.image);
    } else if (has_text && cg_layers_.count(id)) {
        const auto& layer = cg_layers_.at(id);
        if (draw_text && !setstr.empty() && layer.file.empty() && layer.sx > 0 && layer.sy > 0 &&
            x >= -128 && x < layer.sx && y >= -128 && y < layer.sy && display_->on_cg_text && hooks_.cp932) {
            auto text = hooks_.cp932(reinterpret_cast<const uint8_t*>(setstr.data()), setstr.size());
            const bool outline = set_val == 1;
            display_->on_cg_text(layer, text, int(x), int(y), script_font_.size,
                                 script_font_.color, script_font_.bold, outline ? 1 : 0);
        }
    } else if (has_x || has_y) {
        // fill17/T41: CGACT[X/Y] = 图层绝对位置（CG 之外的定位路径；此前只解析未应用）
        auto it = cg_layers_.find(id);
        if (it != cg_layers_.end()) {
            if (has_x) {
                it->second.x = x;
                it->second.x_fraction = 0;
                it->second.authored_x = true;
            }
            if (has_y) { it->second.y = y; it->second.y_fraction = 0; }
            note("CGACT pos id=" + id + " xy=" + std::to_string(it->second.x) + "," +
                 std::to_string(it->second.y));
            if (display_->on_cg_attr) display_->on_cg_attr(it->second);
        } else note("CGACT pos id=" + id + "（无此层）");
    } else if (has_set) {
        note("CGACT SET=" + std::to_string(set_val) + " id=" + id);
    } else {
        note("CGACT id=" + id + "（加工族透传）");
    }
    t.pc = pc + 1;
}

void Vm::h_cginfo(Task& t, const ystb::Cmd& c, size_t pc) {
    // CGINFO[ID=... SX=1 SY=1 EXIST=1 A=1 X=1 ... LET=目标] → 查询开关选定属性, 结果写 LET。
    // 语料实证（脚本 0:1877-1878）: CGINFO[ID=按钮CG SX=1 LET=arr1237[slot]] /
    // CGINFO[ID=... SY=1 LET=arr1238[slot]] —— 按钮 hit-test 的矩形宽高来源。
    EvalCtx ctx;
    std::string id;
    int mouse_query = 0;
    bool q_exist = false, q_sx = false, q_sy = false, q_a = false,
         q_x = false, q_y = false, q_z = false;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") id = eval(a.expr, ctx).as_str();
        else if ((an == "ONMOUSE" || an == "ONMOUSE2" || an == "ONMOUSE3") && eval(a.expr, ctx).truthy())
            mouse_query = an == "ONMOUSE" ? 1 : an == "ONMOUSE2" ? 2 : 3;
        else if (an == "EXIST") q_exist = eval(a.expr, ctx).truthy();
        else if (an == "SX") q_sx = eval(a.expr, ctx).truthy();
        else if (an == "SY") q_sy = eval(a.expr, ctx).truthy();
        else if (an == "A") q_a = eval(a.expr, ctx).truthy();
        else if (an == "X") q_x = eval(a.expr, ctx).truthy();
        else if (an == "Y") q_y = eval(a.expr, ctx).truthy();
        else if (an == "Z") q_z = eval(a.expr, ctx).truthy();
    }
    auto it = cg_layers_.find(id);
    // BT 状态层几何回退（fill8）: GO.MAIN 0:1877 在注册期测量按钮态层 SX/SY, 而层由
    // DRAW 环在同一帧稍后才带文件创建——真机可玩 ⇒ 引擎按 BT 命名解析 CG 名测图。
    // 命名: "BT.<STATE><1216[slot]><n>"（语料 BT.OFFES.CSEL.BACK=0=1 实证）; CG 名在
    // 1327[slot][1]（es.BT.CG.SET 0:900 写入, 形如 "configfirst/btn_end"）; 文件 =
    // "cgsys/"+名+状态后缀（DRAW 0:103060930 实证组成）。
    auto bt_state_size = [&](const std::string& qid, int64_t& w, int64_t& h) -> bool {
        static const struct { const char* pfx; const char* suf; } states[] = {
            {"BT.ONOVER", "_onover"}, {"BT.ONOV", "_onover"}, {"BT.OVER", "_over"},
            {"BT.OFF", "_off"}, {"BT.ON", "_on"}, {"BT.MASK", ""},
        };
        if (qid.compare(0, 3, "BT.") != 0) return false;
        for (const auto& st : states) {
            std::string p = st.pfx;
            if (qid.compare(0, p.size(), p) != 0) continue;
            std::string rest = qid.substr(p.size());
            for (int s = 1; s < 400; ++s) {
                const auto* pre = vars_.get_str_ref(1216, s);
                if (!pre || pre->empty() || rest.compare(0, pre->size(), *pre) != 0) continue;
                int64_t stride = 9;
                auto sit = vars_.slots_ref().find(1327);
                if (sit != vars_.slots_ref().end() && sit->second.dims.size() == 2)
                    stride = int64_t(sit->second.dims[1]);
                std::string base = vars_.get(1327, int64_t(s) * stride + 1).as_str();
                if (base.empty()) return false;
                std::string file = "cgsys/" + base + st.suf;
                return display_->cg_size && display_->cg_size(file, w, h);
            }
            return false;
        }
        return false;
    };
    auto query = [&](const std::string& an) -> int64_t {
        if (an == "EXIST") {
            if (it == cg_layers_.end()) return 0;
            const auto& layer = it->second;
            // After CGEND, ERIS resets alpha across a whole sprite bank.
            // These attribute-only records must not keep cyclic effects alive.
            if (!layer.has_file && layer.file.empty() && !layer.image &&
                (id.rfind("SPLBUF", 0) == 0 || id.rfind("SPBUF", 0) == 0) &&
                !layer.sx && !layer.sy && !layer.has_crop) return 0;
            return 1;
        }
        if (an == "SX" || an == "SY") {
            if (it != cg_layers_.end()) {
                // fill18/T41: COPY2 裁切层的逻辑尺寸 = 裁切矩形（未裁切轴向落到整图）
                if (it->second.has_crop) {
                    if (an == "SX" && it->second.cw > 0) return it->second.cw;
                    if (an == "SY" && it->second.ch > 0) return it->second.ch;
                }
                int64_t w = 0, h = 0;
                bool ok = display_->cg_size && display_->cg_size(it->second.file, w, h);
                if (ok) return an == "SX" ? w : h;
                return an == "SX" ? it->second.sx : it->second.sy;
            }
            int64_t w = 0, h = 0;
            if (bt_state_size(id, w, h)) return an == "SX" ? w : h;
            return 0;
        }
        if (an == "A") return it != cg_layers_.end() ? it->second.alpha : 0;
        if (an == "X") return it != cg_layers_.end() ? it->second.x : 0;
        if (an == "Y") return it != cg_layers_.end() ? it->second.y : 0;
        if (an == "Z") return it != cg_layers_.end() ? it->second.z : 0;
        // 无开关（裸 LET）: 缺省=存在性（旧行为兜底）
        return it != cg_layers_.end() ? 1 : 0;
    };
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an.compare(0, 3, "LET") != 0) continue;
        LRef lv = eval_lvalue(a.expr);
        if (!lv.ok) continue;
        // 查询开关优先序: SX>SY>EXIST>A>X>Y>Z（语料一次只查一项）
        int64_t out;
        if (q_sx) out = query("SX");
        else if (q_sy) out = query("SY");
        else if (q_exist) out = query("EXIST");
        else if (q_a) out = query("A");
        else if (q_x) out = query("X");
        else if (q_y) out = query("Y");
        else if (q_z) out = query("Z");
        else if (mouse_query && display_->sample_rgba && it != cg_layers_.end() && !it->second.file.empty()) {
            const auto& layer = it->second;
            const auto x = input_state_.mouse_x - layer.x, y = input_state_.mouse_y - layer.y;
            uint32_t rgba = 0;
            out = -1;
            if (x >= 0 && y >= 0 && (!layer.has_crop || ((layer.cw <= 0 || x < layer.cw) &&
                (layer.ch <= 0 || y < layer.ch))) && display_->sample_rgba(layer.file,
                x + (layer.has_crop ? layer.cx : 0), y + (layer.has_crop ? layer.cy : 0), rgba)) {
                if (layer.cleared) rgba = 0;
                out = mouse_query == 1 ? int64_t(rgba & 0xffffff) :
                      mouse_query == 2 ? int64_t(rgba >> 24) : int64_t(int32_t(rgba));
            }
        } else out = query("EXIST");
        vars_.set_elem(lv.ivar, lv.flat, Value::Int(out));
    }
    t.pc = pc + 1;
}

// ---- SOUND（官方手册 sound/sound.html） ----
void Vm::h_sound(Task& t, const ystb::Cmd& c, size_t pc) {
    // SOUND[ID=层 FILE=文件 PLAY=0/1 LOOP=0(无限)/n FADE=ms VOLUME=0~256 PAUSE=0/1 START=ms]
    EvalCtx ctx;
    SoundLayer sl;
    sl.id = "?";
    bool has_id = false, has_file = false, has_play = false, has_volume = false, has_loop = false;
    std::string file;
    int64_t play = -1, loop = 1, fade = 0, volume = 256, pause = 0;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") { sl.id = eval(a.expr, ctx).as_str(); has_id = true; }
        else if (an == "FILE") { file = eval(a.expr, ctx).as_str(); has_file = true; }
        else if (an == "PLAY") { play = eval(a.expr, ctx).as_int(); has_play = true; }
        else if (an == "LOOP") { loop = eval(a.expr, ctx).as_int(); has_loop = true; }
        else if (an == "FADE") { fade = eval(a.expr, ctx).as_int(); sl.fade_ms = fade; }
        else if (an == "VOLUME") { volume = eval(a.expr, ctx).as_int(); has_volume = true; sl.volume = volume; }
        else if (an == "PAUSE") { pause = eval(a.expr, ctx).as_int(); }
    }
    if (!has_id) { t.pc = pc + 1; return; }
    // fill14: 音量基座命令（es.SND.SETVOL.* 63:998-1060 实证）——SOUND id=":/S0/" volume=v
    // = 总音量；SOUND id="BGM/"/"SE/"/"VO/"… volume=v = 分类基座；都没有 FILE/PLAY。
    // 引擎在这里把基座存进混音器（播放时 层音量×基座×总音量），钩子交给 shell。
    if (!has_file && has_volume &&
        (sl.id == ":/S0/" || (!sl.id.empty() && sl.id.back() == '/'))) {
        if (display_->on_sound)
            display_->on_sound(sl.id, std::string(), -1, loop, volume, fade);
        note("SOUND volbase id=" + sl.id + " vol=" + std::to_string(volume));
        t.pc = pc + 1;
        return;
    }
    SoundLayer& st = snd_layers_[sl.id];
    st.id = sl.id;
    if (has_file) { st.file = file; st.loaded = false; }
    if (has_loop) st.loop = loop;
    if (has_volume) st.volume = volume;
    if (has_play && play == 0) { st.playing = false; }
    if (has_play && play != 0) st.playing = true;
    if (has_play && play == 1 && sl.id.rfind("VO/", 0) == 0 && !st.file.empty() && eris_dialogue(t)) {
        if (!history_voice_.empty()) history_voice_ += '>';
        history_voice_ += st.file;
    }
    if (pause == 1) st.paused = true;
    if (pause == 0 && has_play) st.paused = false;
    // 命令式钩子（audio 通道消费; 文件解析顺序 无扩展→.OGG→.WAV 由 VFS 完成）
    if (display_->on_sound && has_play)
        display_->on_sound(sl.id, st.file, play, st.loop, volume, fade);
    if (notes_on_) note("SOUND id=" + sl.id + " file=" + st.file + " play=" + std::to_string(play) +
         " loop=" + std::to_string(st.loop) + " vol=" + std::to_string(volume));
    t.pc = pc + 1;
}

void Vm::h_soundinfo(Task& t, const ystb::Cmd& c, size_t pc) {
    // SOUNDINFO[ID=... EXIST=1 PLAY=1 PAUSE=1 VOLUME=1 ... LET=目标] → 查询开关选定
    // 属性, 结果写 LET（YSCM: args 1..22=查询开关, 23=LET——语料 es.SND.PLAYFLAG.GET
    // 63:1410 SOUNDINFO[<id>, PLAY=1, LET=3297]）。
    // fill10 修复: 曾用 LET 前缀过滤后只认裸 "LET" 名 → PLAY 查询落到存在性兜底
    // （snd_layers_ 每个 SOUND 调用都建条目 → 恒 1）→ es.SVO.ENDWAIT 等语音播完
    // 永转 → SYSTEM 冻结在标题循环（TITLE.LOOP 恰 35 帧后停, 无 E=1 无 RETURN）。
    EvalCtx ctx;
    std::string id;
    bool q_exist = false, q_play = false, q_pause = false, q_volume = false;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "ID") id = eval(a.expr, ctx).as_str();
        else if (an == "EXIST") q_exist = eval(a.expr, ctx).truthy();
        else if (an == "PLAY") q_play = eval(a.expr, ctx).truthy();
        else if (an == "PAUSE") q_pause = eval(a.expr, ctx).truthy();
        else if (an == "VOLUME") q_volume = eval(a.expr, ctx).truthy();
    }
    auto it = snd_layers_.find(id);
    auto query = [&](const std::string& an) -> int64_t {
        if (an == "PLAY") {
            // 优先音频层真态（自然播完可见）; headless 无注入 → 回退 VM flag
            if (display_ && display_->query_sound_playing)
                return display_->query_sound_playing(id) ? 1 : 0;
            return (it != snd_layers_.end() && it->second.playing) ? 1 : 0;
        }
        if (an == "PAUSE") return (it != snd_layers_.end() && it->second.paused) ? 1 : 0;
        if (an == "VOLUME") return it != snd_layers_.end() ? it->second.volume : 0;
        return it != snd_layers_.end() ? 1 : 0;   // EXIST / 裸 LET 兜底
    };
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an.compare(0, 3, "LET") != 0) continue;
        LRef lv = eval_lvalue(a.expr);
        if (!lv.ok) continue;
        // 查询开关优先序: PLAY>PAUSE>VOLUME>EXIST（语料一次只查一项）
        int64_t out;
        if (q_play) out = query("PLAY");
        else if (q_pause) out = query("PAUSE");
        else if (q_volume) out = query("VOLUME");
        else out = query("EXIST");
        vars_.set_elem(lv.ivar, lv.flat, Value::Int(out));
    }
    t.pc = pc + 1;
}

void Vm::h_text_attrs(Task& t, const ystb::Cmd& c, size_t pc) {
    // TEXT[WAIT=ms AUTORETURN=0/1 AUTOCLICK=... CLEAR=...] = 文本属性设定
    // （手册: TEXT 不携带文本内容——内容经 WORD→$_TEXT）
    EvalCtx ctx;
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                      ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
        if (an == "WAIT") {
            text_wait_ms_ = eval(a.expr, ctx).as_int();
            note("TEXT WAIT=" + std::to_string(text_wait_ms_) + "ms/字符");
        } else if (an == "CLEAR") {
            note("TEXT CLEAR 文本缓冲清空");
        } else {
            note("TEXT 属性 " + an + "（透传）");
        }
    }
    t.pc = pc + 1;
}

void Vm::h_stub(Task& t, const ystb::Cmd& c, size_t pc) {
    if (notes_on_)
        note("stub " + (c.code < yscm_.cmds.size() ? yscm_.cmds[c.code].name : "?"));
    t.pc = pc + 1;
}

void Vm::h_info_let(Task& t, const ystb::Cmd& c, size_t pc) {
    // INFO 族：查询结果写 LET 目标。headless 缺省返回 1（存在/已完成）。
    // LABELINFO[#=<名> EXIST=1 LET=<目标>] 是例外：按 YSLB 真实存在性写 1/0 ——
    // 语料 es._label.info.exist（ystdlib 73:399）依赖它做运行时标签分发，
    // 写死 1 会令 GOSUB 到不存在标签（如 ES.FIRST.INIT）抛错（轨迹实证）。
    // WINDOWINFO 是第二例外（fill8）：SX/SY 写真实窗口尺寸——es_first 10:60 把
    // WINDOWINFO[SX/SY] 存进 var1033/1034, es.BT.MOUSECHECK 0:2373 用其做鼠标
    // 窗口内判定; 曾写死 1 → 鼠标必须位于 (0,0) 才算命中, 全部按钮 miss。
    std::string name;
    bool is_labelinfo = (c.code < yscm_.cmds.size() && yscm_.cmds[c.code].name == "LABELINFO");
    bool is_windowinfo = (c.code < yscm_.cmds.size() && yscm_.cmds[c.code].name == "WINDOWINFO");
    bool is_fileinfo = (c.code < yscm_.cmds.size() && yscm_.cmds[c.code].name == "FILEINFO");
    // MOVIE has no decoder backend. PLAY must not hold the script in its
    // polling loop. Preserve other queries, in particular the CODEC probe.
    EvalCtx movie_ctx;
    bool movie_play = false;
    if (c.code < yscm_.cmds.size() && yscm_.cmds[c.code].name == "MOVIEINFO") {
        const auto& params = yscm_.cmds[c.code].args;
        for (const auto& a : c.args) {
            if (a.kind == ystb::ArgKind::Expr && a.id < params.size() &&
                params[a.id].name == "PLAY" && eval(a.expr, movie_ctx).truthy()) {
                movie_play = true;
                std::fprintf(stderr, "[movie] no decoder; PLAY=0 pc=%zu\n", pc);
                break;
            }
        }
    }
    EvalCtx ctx;
    if (is_labelinfo) {
        for (const auto& a : c.args) {
            if (a.kind != ystb::ArgKind::Expr) continue;
            std::string pname = (a.id < yscm_.cmds[c.code].args.size())
                              ? yscm_.cmds[c.code].args[a.id].name : "";
            if (pname == "#") name = eval(a.expr, ctx).as_str();
        }
    }
    // FILEINFO（fill11, YSCM: FOLDER FILE CGFILE SOUNDFILE EXIST SIZE RELATION LET）：
    // 语料 es._file.info.exist（73:402）`FILEINFO[FILE=名 EXIST=1 LET=x]` 是存档界面的
    // 板位数据探测——曾走 INFO 族缺省写 1（"存在"），空存档板被判有数据 → 点击进恢复
    // 路径。现按磁盘真实存在性写 1/0，SIZE 写文件字节数。
    std::string fi_file, fi_folder;
    bool fi_exist = false, fi_size = false, fi_relation = false;
    if (is_fileinfo) {
        for (const auto& a : c.args) {
            if (a.kind != ystb::ArgKind::Expr) continue;
            std::string pn = (a.id < yscm_.cmds[c.code].args.size())
                           ? yscm_.cmds[c.code].args[a.id].name : "";
            if (pn == "FILE" || pn == "CGFILE" || pn == "SOUNDFILE") {
                std::string v = eval(a.expr, ctx).as_str();
                if (pn == "FILE" || fi_file.empty()) fi_file = v;
            } else if (pn == "FOLDER") fi_folder = eval(a.expr, ctx).as_str();
            else if (pn == "EXIST") fi_exist = eval(a.expr, ctx).truthy();
            else if (pn == "SIZE") fi_size = eval(a.expr, ctx).truthy();
            else if (pn == "RELATION") fi_relation = eval(a.expr, ctx).truthy();
        }
    }
    auto norm_slash = [](std::string s) {
        for (auto& ch : s) if (ch == '\\') ch = '/';
        return s;
    };
    // 返回 true=存在; size 输出字节数
    auto file_stat = [&](const std::string& fn, int64_t& size) -> bool {
        std::string f = norm_slash(fn);
        std::string fo = norm_slash(fi_folder);
        if (!fo.empty() && fo.back() != '/') fo += '/';
        const bool existence_only = fi_exist && !fi_size && !fi_relation;
        if (existence_only && display_->file_exists && display_->file_exists(fo + f)) {
            size = 0;
            return true;
        }
        std::vector<std::string> cands;
        bool abs = (f.size() > 1 && f[1] == ':') || (!f.empty() && f[0] == '/');
        if (abs) cands.push_back(f);
        else {
            if (!root_dir_.empty()) {
                std::string r = norm_slash(root_dir_);
                if (!r.empty() && r.back() != '/') r += '/';
                cands.push_back(r + fo + f);
            }
            cands.push_back(fo + f);                       // 相对 CWD
            if (!save_dir_.empty())
                cands.push_back(norm_slash(save_dir_) + "/" + fo + f);
        }
        // 自有存档镜像（YNGSD1 文本, <save_dir>/<basename>.gsd）——与真实 .sd 区分但同算"存在"
        if (!save_dir_.empty()) {
            size_t sl = f.find_last_of('/');
            std::string base = sl == std::string::npos ? f : f.substr(sl + 1);
            // fill29/T38: 游戏用 FILEINFO[FOLDER="save/"] 查槽位，而 h_save 落盘在
            // <save_dir>/<basename>.sd（不带 save/ 前缀）→ 槽位永远 NO IMAGE。
            // 补 basename 候选，使已写的槽位档被 LOAD 板识别（读写位置一致）。
            cands.push_back(norm_slash(save_dir_) + "/" + base);
            cands.push_back(norm_slash(save_dir_) + "/" + base + ".gsd");
        }
        for (const auto& p : cands) {
            int64_t sz = 0;
            if (stat_regular_file(p, sz)) { size = sz; return true; }
        }
        // YPF 归档层（引擎文件层含卷内文件; 按钮态图/素材在 Graphics.ypf 内）
        if (!existence_only && display_->file_exists) {
            if (display_->file_exists(fo + f)) { size = 0; return true; }
        }
        size = 0;
        return false;
    };
    bool label_exists = false;
    if (is_labelinfo) {
        label_exists = find_label(name) != nullptr;
        // fill16/T39 取证: 标签存在性结果（.DRAG 派发门控 1296[slot] 依赖它）
        if (notes_on_) note("LABELINFO '" + name + "' -> " + (label_exists ? "1" : "0"));
    }
    // WINDOWINFO 查询类别: 激活位（=1）与 LET 目标是分离参数（语料 es_first 10:63/64:
    // WINDOWINFO[NO=0 SX=1 LET=1035] / [NO=0 SY=1 LET=1036]）——先扫激活类别再写 LET。
    std::string wi_query;
    if (is_windowinfo) {
        for (const auto& a : c.args) {
            if (a.kind != ystb::ArgKind::Expr) continue;
            std::string qn = (a.id < yscm_.cmds[c.code].args.size())
                           ? yscm_.cmds[c.code].args[a.id].name : "";
            if (qn == "LET" || qn.compare(0, 3, "LET") == 0) continue;
            if (eval(a.expr, ctx).truthy()) { wi_query = qn; break; }
        }
    }
    auto windowinfo_value = [&](const std::string& q) -> int64_t {
        if (q == "SX") return screen_w_;
        if (q == "SY") return screen_h_;
        if (q == "X" || q == "Y") return 0;
        if (q == "EXIST" || q == "ACTIVE") return 1;
        if (q == "DISPLAYNO") return 1;
        if (q == "FULLSCREEN" || q == "FULLSCREEN2") return 0;
        if (q == "MINIMIZE" || q == "MAXMODE" || q == "MINMODE" || q == "CLOSEMODE") return 0;
        return 1;
    };
    for (size_t j = 0; j < c.args.size(); ++j) {
        const auto& a = c.args[j];
        if (a.kind != ystb::ArgKind::Expr) continue;
        std::string pname = (c.code < yscm_.cmds.size() && a.id < yscm_.cmds[c.code].args.size())
                          ? yscm_.cmds[c.code].args[a.id].name : "";
        if (pname != "LET" && pname.compare(0, 3, "LET") != 0) continue;
        LRef lv = eval_lvalue(a.expr);
        if (lv.ok) {
            Value v;
            if (movie_play) v = Value::Int(0);
            else if (is_labelinfo) v = Value::Int(label_exists ? 1 : 0);
            else if (is_windowinfo) v = Value::Int(windowinfo_value(wi_query.empty() ? "EXIST" : wi_query));
            else if (is_fileinfo) {
                int64_t fsz = 0;
                bool ok = file_stat(fi_file, fsz);
#ifdef YNX_MAID_READABLE
                if (std::getenv("YURIS_CLICK_LOG") && fi_file.find(".sd")!=std::string::npos)
                    std::cerr << "[pad-file] " << fi_file << " ok=" << ok << "\n";
#endif
                if (fi_size) v = Value::Int(ok ? fsz : 0);
                else if (fi_relation) v = Value::Int(ok ? 1 : 0);
                else v = Value::Int(ok ? 1 : 0);   // EXIST / 裸 LET
            }
            else v = Value::Int(1);
            vars_.set_elem(lv.ivar, lv.flat, v);
            note("info-let " + pname + " var[" + std::to_string(lv.ivar) + "]=" +
                 v.as_str() + (is_fileinfo ? (" (FILEINFO " + fi_file + ")") : ""));
        }
    }
    t.pc = pc + 1;
}

void Vm::h_end(Task& t, const ystb::Cmd& c, size_t pc) {
    // 官方手册 control/end.html:
    //   END[]            = YU-RIS 引擎执行终止（SYSTEM 任务终了 → 全局停）
    //   END[RESTART=1]   = 引擎重启（两阶段引导: boot 末尾 RESTART → 第二遍跳过初始化）
    EvalCtx ctx;
    if (!c.args.empty()) {
        for (const auto& a : c.args) {
            const std::string& an = (a.id < yscm_.cmds[c.code].args.size())

                                          ? yscm_.cmds[c.code].args[a.id].name : empty_arg_name_;
            if (an == "RESTART") {
                int64_t v = eval(a.expr, ctx).as_int();
                // 值语义裁定（fill8, 静态+运行时双证, 置信度: 高）:
                //   RESTART 参数 = es.ERIS.END 的 PINT1 槽（8:58 END[RESTART=INT53[1]]）。
                //   全语料 30 个调用点: ES.DEBUGMODE.BTN.RESTART.ON 传 1（调试重启按钮）,
                //   其余（ENDCONF/SHORTCUT/终盘 R_0a..R_3d/TRIAL_PR/DebugTask）传 0=终止。
                //   即 RESTART=0 → 引擎终止; 非零 → 引擎级重启。真机 boot 单次线性
                //   到标题, es.ERIS 主循环（8:14 无 LOOPBREAK）永不退出 → 正常游戏
                //   中 END[RESTART] 不可达（"boot 重入 100 次"前提不成立, T32）。
                if (v == 0) {
                    note("END[RESTART=0] —— 引擎终止（语料: es.ERIS.END PINT1=0 调用族）");
                    stop_ = StopReason::ScriptEnd;
                    return;
                }
                // 引擎级重启（fill8 全量版）: YSVR 初值重建 + 任务表重建 + 演出层/
                // backlog/文本快照全清 + scenario 回入口（手册 end.html RESTART=1;
                // GSD 已落盘全局量由 boot 的 es.GSD.INIT 回灌——es_eris 8:57 前置）。
                if (restart_count_ >= 100) {
                    note("END[RESTART] —— 重启次数超限（headless 停点, 防真死循环）");
                    stop_ = StopReason::ScriptEnd;
                    return;
                }
                ++restart_count_;
                note("END[RESTART=" + std::to_string(v) + "] —— 引擎重启 #" +
                     std::to_string(restart_count_) + " -> SYSTEM 入口 scr=" +
                     std::to_string(start_iscr_) + ":" + std::to_string(start_pc_));
                // 重入边界探针（T32 路径 b 器材, 上级指令保留）: 每次重入 dump
                // 输入/等待类系统变量 + BT 状态 + 场景指针, 供两遍流程对照。
                {
                    std::string dump = "[restart-probe] v=" + std::to_string(v) +
                        " n=" + std::to_string(restart_count_) +
                        " sys=" + std::to_string(t.iscr) + ":" + std::to_string(t.pc) +
                        " tasks=" + std::to_string(tasks_.size());
                    for (const auto& tid : task_order_)
                        if (auto* tk = find_task(tid))
                            dump += " {" + tid + "@" + std::to_string(tk->iscr) + ":" +
                                    std::to_string(tk->pc) + "}";
                    dump += " iv1095=" + std::to_string(vars_.get(1095, -1).as_int()) +
                            " iv1092=" + std::to_string(vars_.get(1092, -1).as_int()) +
                            " iv1093=" + std::to_string(vars_.get(1093, -1).as_int()) +
                            " v1370=" + std::to_string(vars_.get(1370, -1).as_int()) +
                            " v1376=" + std::to_string(vars_.get(1376, -1).as_int()) +
                            " v1384=" + std::to_string(vars_.get(1384, -1).as_int());
                    note(dump);
                    std::fprintf(stderr, "%s\n", dump.c_str());
                }
                reinit_vars();
                // 任务表重建: 仅 SYSTEM 从原始入口重入（t 若为非 SYSTEM 任务,
                // 置 ended 让帧循环安全退出——其 map 节点帧末被清理）。
                for (auto& [tid, tk] : tasks_) {
                    (void)tid;
                    tk.if_stack.clear();
                    tk.loop_stack.clear();
                    tk.gosub.clear();
                    tk.sleep_frames = 0;
                    tk.sleep_ms = 0;
                    tk.wait_input = false;
                    tk.ended = (tk.id != system_task_id_);
                }
                if (display_->on_cg_end)
                    for (const auto& entry : cg_layers_)
                        display_->on_cg_end(entry.first);
                cg_layers_.clear();
                snd_layers_.clear();
                back_log_.clear();
                history_positions_.clear();
                history_values_.clear();
                history_voice_.clear();
                history_clock_offset_ = 0;
                cur_text_.clear();
                cur_speaker_.clear();
                text_wait_ms_ = -1;
                scenario_started_ = false;
                Task& sys = tasks_.at(system_task_id_);
                sys.ended = false;
                sys.iscr = start_iscr_;
                sys.pc = start_pc_;
                t.ended = (t.id != system_task_id_);
                t.pc = start_pc_;
                t.iscr = start_iscr_;
                return;
            }
        }
        note("END[] —— 引擎终止");
        t.ended = true;
        t.pc = pc + 1;
        return;
    }
    note("END —— 引擎终止（" + t.id + "）");
    t.ended = true;
    t.pc = pc + 1;
    (void)pc;
}

void Vm::reinit_vars() {
    set_parameter_presence(0);
    // 引擎重启: 变量表按 YSVR 重新初始化（YU-RIS 重启语义, 置信度: 中——
    // "一旦終了し再起動" 是否保留全局变量未验证; 若保留则 boot 第二遍分支不同, 留真机对照）
    for (const auto& v : ysvr_.vars) {
        switch (v.typ) {
            case 1:
                if (v.init_raw.size() >= 8) vars_.set_init(v.ivar, Value::Int(rd_i64(v.init_raw.data())));
                break;
            case 2:
                if (v.init_raw.size() >= 8) {
                    uint64_t bits = rd_u64(v.init_raw.data());
                    double d; std::memcpy(&d, &bits, 8);
                    vars_.set_init(v.ivar, Value::Flt(d));
                }
                break;
            case 3:
                vars_.set_init(v.ivar, Value::Str(""));
                break;
            default: break;
        }
    }
}

// ---- 帧步进：③输入状态 → 引擎原生系统变量（YSCD 494 实名） ----
void Vm::apply_input_state() {
    for (int i = 0; i < 5; ++i) vars_.set_elem(1, i, Value::Int(input_state_.os_time[i]));
    if (history_clock_offset_)
        vars_.set_elem(1, 1, Value::Int(uint32_t(input_state_.os_time[1]) - history_clock_offset_));
    vars_.set_elem(133, -1, Value::Int(input_state_.mouse_x));   // _MOUSE_X
    vars_.set_elem(138, -1, Value::Int(input_state_.mouse_y));   // _MOUSE_Y
    vars_.set_elem(147, -1, Value::Int(input_state_.mouse_l));   // _MOUSE_L
    vars_.set_elem(151, -1, Value::Int(input_state_.mouse_r));   // _MOUSE_R
    vars_.set_elem(155, -1, Value::Int(input_state_.mouse_m));   // _MOUSE_M
    vars_.set_elem(144, 0, Value::Int(input_state_.key));        // _INP[0] 决定键
    // ---- 填充#4: 键盘/滚轮（YSCD 494 变量序推定; 锚点校准链 @1/@48/@147 实测） ----
    // _MOUSE_U=159/_MOUSE_D=163（滚轮）; _KEY_ENTER=244/_KEY_SPACE=245/_KEY_SHIFT=246/_KEY_CTRL=247
    vars_.set_elem(159, -1, Value::Int(input_state_.mouse_u));   // _MOUSE_U（※1）
    vars_.set_elem(163, -1, Value::Int(input_state_.mouse_d));   // _MOUSE_D（※1）
    vars_.set_elem(244, -1, Value::Int(input_state_.key_enter)); // _KEY_ENTER（※1）
    vars_.set_elem(245, -1, Value::Int(input_state_.key_space)); // _KEY_SPACE
    vars_.set_elem(246, -1, Value::Int(input_state_.key_shift)); // _KEY_SHIFT
    vars_.set_elem(247, -1, Value::Int(input_state_.key_ctrl));  // _KEY_CTRL
    // _INP 键位槽（fill14）: 全键位表按 VK 码写 ※1 计数；es.BT.KEYCHECK 读
    // _INP[启用键的码]（0:2321/2324/2328 实证：click 模式 ==1 / 其它 >0）。
    for (int c = 0; c < 1024; ++c) {
        int64_t v = input_state_.keys[c];
        if (v != 0) vars_.set_elem(144, c, Value::Int(v));
    }
}

void Vm::dispatch(Task& t, const ystb::Cmd& c, size_t pc) {
    Handler h = handler_for(c);
    if (!perf_) { (this->*h)(t, c, pc); return; }
    auto t0 = std::chrono::steady_clock::now();
    (this->*h)(t, c, pc);
    perf_dispatch_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - t0).count());
}

// ---- 主循环（帧步进多任务） ----
Vm::StopReason Vm::run(uint32_t iscr, size_t pc, const std::string& task_id) {
    stop_ = StopReason::None;
    const bool perf_measure = std::getenv("YURIS_PERF") != nullptr;   // 仅计时（零逐项开销）
    perf_ = std::getenv("YURIS_PERF_PROFILE") != nullptr;            // 追加 eval/dispatch 分解
    perf_eval_ns_ = perf_dispatch_ns_ = perf_eval_calls_ = 0;
    perf_pre_ns_ = 0;
    const bool time_tasks = std::getenv("YURIS_VM_TASK_TIMES") != nullptr;
    struct TaskSample { uint64_t ns = 0, steps = 0, runs = 0; };
    std::map<std::string, TaskSample> task_samples;
    unsigned long long work_begin = 0, work_end = 0;
    if (const char* window = std::getenv("YURIS_VM_WORK_FRAMES"))
        std::sscanf(window, "%llu:%llu", &work_begin, &work_end);
    struct WorkSample { uint64_t ns = 0; uint32_t calls = 0; };
    std::vector<std::vector<WorkSample>> work_samples;
    if (work_begin && work_end >= work_begin) {
        work_samples.resize(script_cache_.size());
        for (size_t i = 0; i < script_cache_.size(); ++i)
            if (script_cache_[i]) work_samples[i].resize(script_cache_[i]->cmds.size());
    }
    unsigned long long hot_begin = 0, hot_end = 0;
    if (const char* window = std::getenv("YURIS_VM_HOT_FRAMES"))
        std::sscanf(window, "%llu:%llu", &hot_begin, &hot_end);
    std::vector<std::vector<uint32_t>> hot_counts;
    if (hot_begin && hot_end >= hot_begin) {
        hot_counts.resize(script_cache_.size());
        for (size_t i = 0; i < script_cache_.size(); ++i)
            if (script_cache_[i]) hot_counts[i].resize(script_cache_[i]->cmds.size());
    }
    auto perf_t0 = perf_measure ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    if (pending_restore_) {
        // 读档启动: 全状态镜像套用后从存档点继续（tasks_/pc/栈/演出层均已恢复）
        apply_pending_load();
    } else {
        scenario_started_ = false;
        steps_ = 0; frames_ = 0;
        start_iscr_ = iscr; start_pc_ = pc; system_task_id_ = task_id;
        restart_count_ = 0;
        tasks_.clear(); task_order_.clear();
        Task sys;
        sys.id = task_id; sys.iscr = iscr; sys.pc = pc; sys.z = 100;
        tasks_[task_id] = std::move(sys);
        task_order_.push_back(task_id);
    }

    while (true) {
        if (stop_ != StopReason::None) break;
        if (quit_requested_) { stop_ = StopReason::MaxFrames; break; }   // fill25 脚本 quit
        if (steps_ >= max_steps_) { stop_ = StopReason::StepLimit; break; }
        if (frames_ >= max_frames_) { stop_ = StopReason::MaxFrames; break; }
        ++frames_;

        // ③ 输入轮询（输入桥相位序列）；_MOUSE_L 按下沿清除所有任务的"等待点击"
        auto ph_a = std::chrono::steady_clock::now();
        apply_pending_load();   // 帧首套用挂起的读档（dispatch 中途改 tasks_ 不安全）
        restore_history_position();
        update_history_voice();
        auto ph_a1 = std::chrono::steady_clock::now();
        const auto previous_ms = uint32_t(input_state_.os_time[1]);
        if (input_) input_->poll(frames_, input_state_);
        if (history_release_input_) {
            history_release_input_ = input_state_.mouse_l > 0 || input_state_.keys[17] > 0;
            if (history_release_input_) {
                input_state_.mouse_l = 0;
                input_state_.key_enter = 0;
                input_state_.keys[17] = 0;
                input_state_.keys[256] = 0;
            }
        }
        const uint32_t elapsed_ms = wall_clock_wait_ && frames_ > 1
            ? uint32_t(input_state_.os_time[1]) - previous_ms : 16;
        apply_input_state();
        route_history_voice_click();
        auto ph_b = std::chrono::steady_clock::now();
        ph_ns_[0] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(ph_a1 - ph_a).count());
        ph_ns_[1] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(ph_b - ph_a1).count());
        // fill14: 原版 CTRL=快进（GAMEMAIN 系统键）——按住时同样推进文本等待；
        // 鼠标点击仍是一条通道（Enter/Space 由 shell 并入 mouse_l）。
        if ((input_state_.mouse_l > 0 && !input_state_.menu_confirm) || input_state_.keys[17] > 0) {
            for (auto& [tid, tk] : tasks_) { (void)tid; if (tk.wait_input) tk.wait_input = false; }
        }

        // ② 任务轮转（优先度降序；同值按注册序——手册: 同值顺序不定, 取稳定序）
        // fill40/D: 成员 scratch 复用（每帧仍完整拷贝 + stable_sort，语义与局部 vector 相同）
        order_scratch_ = task_order_;
        std::stable_sort(order_scratch_.begin(), order_scratch_.end(), [&](const std::string& a, const std::string& b) {
            auto ia = tasks_.find(a), ib = tasks_.find(b);
            return ia != tasks_.end() && ib != tasks_.end() && ia->second.z > ib->second.z;
        });
        const bool profile_frame = !hot_counts.empty() && frames_ >= hot_begin && frames_ <= hot_end;
        const bool work_frame = !work_samples.empty() && frames_ >= work_begin && frames_ <= work_end;
        auto ph_c = std::chrono::steady_clock::now();
        ph_ns_[2] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(ph_c - ph_b).count());
        uint64_t system_frame_ns = 0;
        uint64_t scenario_frame_ns = 0;
        const auto before_alpha_clear = alpha_clear_steps_;
        const auto before_sprite_end = sprite_end_steps_;
        const auto before_effect_scan = effect_scan_steps_;
        for (const auto& tid : order_scratch_) {
            if (stop_ != StopReason::None) break;
            auto it = tasks_.find(tid);
            if (it == tasks_.end() || it->second.ended) continue;
            Task& t = it->second;
            if (!t.enabled) continue;
            if (t.sleep_frames > 0) { --t.sleep_frames; continue; }   // WAIT 休息中
            if (t.sleep_ms > 0) {
                t.sleep_ms = std::max<int64_t>(0, t.sleep_ms - elapsed_ms);
                if (t.sleep_ms > 0) continue;
            }
            if (t.wait_input) {
                if (!advance_dialogue(t, elapsed_ms)) continue;
                t.wait_input = false;
            }
            if (t.iscr >= script_cache_.size() || !script_cache_[t.iscr]) {
                // fill11: 曾静默终了——任务脚本号指向未加载脚本（TASK SCRIPTPOS/恢复
                // 数据错误时）会让全部任务无声消失 → task_order_ 空 → 静默 ScriptEnd。
                // 加注记便于定位（仅异常路径, 非热路径）。
                note("任务终了（脚本未加载）id=" + t.id + " scr=" + std::to_string(t.iscr));
                t.ended = true; continue;
            }

            const auto task_start = time_tasks ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point{};
            const auto prior_prefix_misses = prefix_misses_;
            const auto prior_column_misses = string_column_misses_;
            const auto prior_prefix_steps = prefix_virtual_steps_;
            const auto prior_prefix_time = prefix_time_ns_;
            cur_task_ = &t;
            t.steps_in_frame = 0;
            const bool measure_work = work_frame && (tid == system_task_id_ || tid == "es.ScenarioScript");
            while (!t.ended && t.sleep_frames == 0 && t.sleep_ms == 0 && !t.wait_input &&
                   t.steps_in_frame < frame_quota_ && steps_ < max_steps_) {
                if (stop_ != StopReason::None) break;
                auto px0 = perf_ ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
                const ystb::Ystb* sp = t.iscr < script_cache_.size() ? script_cache_[t.iscr] : nullptr;
                if (!sp) {
                    note("任务终了（脚本未加载）id=" + t.id + " scr=" + std::to_string(t.iscr));
                    t.ended = true; break;
                }
                const ystb::Ystb& script = *sp;
                if (t.pc >= script.cmds.size()) {
                    // 手册: 脚本末尾到达 = 任务终了
                    if (!t.gosub.empty()) {
                        GosubFrame f = std::move(t.gosub.back()); t.gosub.pop_back();
                        restore_parrays(f);
                        t.iscr = f.iscr; t.pc = f.return_pc;
                        t.restore_control(f);
                        continue;
                    }
                    note("脚本末尾到达 —— 任务终了（" + t.id + "）");
                    t.ended = true;
                    break;
                }
                const ystb::Cmd& c = script.cmds[t.pc];
                if (profile_frame) ++hot_counts[t.iscr][t.pc];
                ++steps_; ++t.steps_in_frame;
                if (c.code < stats_counts_.size()) ++stats_counts_[c.code];
                // 轨迹: 命令ID→YSCM名→操作数摘要（+任务/帧上下文）
                if (trace_on()) {
                std::string name = c.code < yscm_.cmds.size() ? yscm_.cmds[c.code].name : "?";
                std::string args;
                for (size_t j = 0; j < c.args.size(); ++j) {
                    const auto& a = c.args[j];
                    if (j) args += "; ";
                    switch (a.kind) {
                        case ystb::ArgKind::Expr: args += ystb::expr_tokens(a.expr); break;
                        case ystb::ArgKind::Word: {
                            std::string shown = hooks_.cp932 ? hooks_.cp932(a.word.data(), a.word.size())
                                                             : "(raw " + std::to_string(a.word.size()) + "B)";
                            args += "\"" + shown + "\"";
                            break;
                        }
                        case ystb::ArgKind::Link: args += "link->" + std::to_string(a.size); break;
                        case ystb::ArgKind::Value: args += "val=" + std::to_string(a.size); break;
                    }
                }
                trace("#" + std::to_string(steps_) + " f" + std::to_string(frames_) +
                      " [" + t.id + "] " + std::to_string(t.iscr) + ":" +
                      std::to_string(t.pc) + " " + std::to_string(c.code) + ":" + name +
                      " [" + args + "]");
                }
                if (perf_) perf_pre_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - px0).count());

                WorkSample* work = measure_work ? &work_samples[t.iscr][t.pc] : nullptr;
                auto work_start = work ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
                try {
                    dispatch(t, c, t.pc);
                } catch (const std::exception& e) {
                    last_error_ = std::string("step ") + std::to_string(steps_) + ": " + e.what();
                    note("ERROR " + last_error_ + " —— 跳过该命令");
                    t.pc = t.pc + 1;
                }
                if (work) {
                    work->ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - work_start).count();
                    ++work->calls;
                }
            }
            if (time_tasks) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - task_start).count();
                auto& sample = task_samples[tid];
                sample.ns += ns;
                sample.steps += t.steps_in_frame;
                ++sample.runs;
                if (tid == system_task_id_) system_frame_ns += ns;
                if (tid == "es.ScenarioScript") scenario_frame_ns += ns;
                if (tid == "SYSTEM" && t.steps_in_frame >= 100000)
                    std::cerr << "[vm-heavy] f=" << frames_ << " steps=" << t.steps_in_frame
                              << " rejected=" << prefix_misses_ - prior_prefix_misses
                              << " column_misses=" << string_column_misses_ - prior_column_misses
                              << " ms=" << ns / 1000000.0
                              << " prefix_virtual_steps=" << prefix_virtual_steps_ - prior_prefix_steps
                              << " prefix_ms=" << (prefix_time_ns_ - prior_prefix_time) / 1000000.0 << '\n';
            }
            if (profile_frame) {
                std::vector<std::tuple<uint32_t, size_t, size_t>> top;
                for (size_t script = 0; script < hot_counts.size(); ++script) {
                    auto& counts = hot_counts[script];
                    for (size_t pos = 0; pos < counts.size(); ++pos) {
                        if (counts[pos] > 1) top.emplace_back(counts[pos], script, pos);
                        counts[pos] = 0;
                    }
                }
                const auto n = std::min<size_t>(60, top.size());
                std::partial_sort(top.begin(), top.begin() + n, top.end(), std::greater<>());
                std::ostringstream line;
                line << "[vm-hot] f=" << frames_ << " task=" << t.id << " steps=" << t.steps_in_frame;
                for (size_t i = 0; i < n; ++i) {
                    const auto [count, script, pos] = top[i];
                    line << " " << script << ":" << pos << "=" << count;
                }
                std::cerr << line.str() << '\n';
            }
            if (measure_work) {
                const bool heavy = t.steps_in_frame >= (tid == system_task_id_ ? 30000 : 15000);
                std::ostringstream line;
                line << "[vm-work] f=" << frames_ << " task=" << tid << " steps=" << t.steps_in_frame;
                for (size_t script = 0; script < work_samples.size(); ++script) {
                    auto& samples = work_samples[script];
                    for (size_t pc = 0; pc < samples.size(); ++pc) {
                        auto& sample = samples[pc];
                        if (!sample.calls) continue;
                        if (heavy) line << ' ' << script << ':' << pc << '=' << sample.calls << '/' << sample.ns;
                        sample = {};
                    }
                }
                if (heavy) std::cerr << line.str() << '\n';
            }
            cur_task_ = nullptr;
        }
        auto ph_d = std::chrono::steady_clock::now();
        const auto dispatch_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(ph_d - ph_c).count());
        ph_ns_[3] += dispatch_ns;
        if (time_tasks)
            std::cerr << "[vm-frame] f=" << frames_ << " system_us=" << system_frame_ns / 1000
                      << " tasks_us=" << dispatch_ns / 1000
                      << " alpha_clear_steps=" << alpha_clear_steps_ - before_alpha_clear
                      << " scenario_us=" << scenario_frame_ns / 1000
                      << " sprite_end_steps=" << sprite_end_steps_ - before_sprite_end
                      << " effect_scan_steps=" << effect_scan_steps_ - before_effect_scan << '\n';

        // 任务清理（RETURN/END 消滅; SYSTEM 终了 = 全局 ScriptEnd）
        for (auto it = task_order_.begin(); it != task_order_.end();) {
            auto tit = tasks_.find(*it);
            if (tit == tasks_.end() || tit->second.ended) {
                if (tit != tasks_.end() && tit->first == "SYSTEM" && tit->second.ended &&
                    stop_ == StopReason::None)
                    stop_ = StopReason::ScriptEnd;
                it = task_order_.erase(it);
            } else ++it;
        }
        if (task_order_.empty() && stop_ == StopReason::None) stop_ = StopReason::ScriptEnd;
        {
            auto ph_e = std::chrono::steady_clock::now();
            ph_ns_[4] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(ph_e - ph_d).count());
        }
        if (time_tasks && frames_ % 300 == 0) {
            for (const auto& [id, sample] : task_samples)
                std::cerr << "[vm-task] f=" << frames_ << " id=" << id << " runs=" << sample.runs
                          << " steps=" << sample.steps << " ms_per_frame=" << sample.ns / 300000000.0 << '\n';
            if (text_leaf_calls_)
                std::cerr << "[vm-text-leaf] f=" << frames_ << " calls=" << text_leaf_calls_ << '\n';
            text_leaf_calls_ = 0;
            if (prefix_rows_)
                std::cerr << "[vm-prefix] f=" << frames_ << " rows=" << prefix_rows_
                          << " rejected=" << prefix_misses_ << '\n';
            prefix_rows_ = prefix_misses_ = 0;
            task_samples.clear();
        }
        if (display_->on_frame) display_->on_frame(frames_);
    }
    cur_task_ = nullptr;
    if (perf_measure) {
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - perf_t0).count();
        std::fprintf(stderr,
                     "[perf] steps=%llu frames=%llu wall_ms=%.1f steps_per_s=%.0f "
                     "eval_calls=%llu eval_ms=%.1f dispatch_ms=%.1f\n",
                     (unsigned long long)steps_, (unsigned long long)frames_, ms,
                     ms > 0 ? steps_ * 1000.0 / ms : 0.0,
                     (unsigned long long)perf_eval_calls_,
                     perf_eval_ns_ / 1e6, perf_dispatch_ns_ / 1e6);
        std::fprintf(stderr, "[perf] pre_ms=%.1f\n", perf_pre_ns_ / 1e6);
        if (std::getenv("YURIS_PERF_TOP")) {
            std::vector<std::pair<uint64_t, size_t>> top;
            for (size_t i = 0; i < stats_counts_.size(); ++i)
                if (stats_counts_[i]) top.emplace_back(stats_counts_[i], i);
            std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
            std::fprintf(stderr, "[perf-top]");
            for (size_t i = 0; i < top.size() && i < 15; ++i)
                std::fprintf(stderr, " %s=%llu",
                             i < yscm_.cmds.size() ? yscm_.cmds[top[i].second].name.c_str() : "?",
                             (unsigned long long)top[i].first);
            std::fprintf(stderr, "\n");
        }
    }
    return stop_;
}

// ---- 测试辅助 ----
Value Vm::eval_test(const std::vector<ystb::ExprIns>& ins) {
    EvalCtx ctx;
    return eval(ins, ctx);
}

const Task* Vm::find_task(const std::string& id) const {
    auto it = tasks_.find(id);
    return it == tasks_.end() ? nullptr : &it->second;
}

} // namespace ynx::vm
