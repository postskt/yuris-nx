// vm.hpp — YSTB 脚本 VM（headless, YSCM 表驱动, 帧步进多任务模型）
// 任务模型语义来源: YU-RIS 官方手册 basic/task.html（公开文档, 2026-11-18 抓取）:
//   - 启动生成 1 个系统任务（ID="SYSTEM"），从 system.yst 开始，脚本末尾结束
//   - 任务让出点 = WAIT 命令或显示文本（休息 0.016s = 1 帧）；期间渲染画面
//   - 任务优先度 = Z（降序执行；SYSTEM 默认 100）
//   - RETURN 到达（GOSUB 嵌套为空时）→ 任务消滅
//   - TASK[ID="SUB" #="ABC"] 生成；E=0/1 停止/再开；SCRIPTPOS=位置覆写
#pragma once
#include "../util.hpp"
#include "../ystb/ystb.hpp"
#include "../ystb/meta.hpp"
#include <functional>
#include <map>
#include <unordered_map>
#include <memory>
#include <set>
#include <array>
#include <deque>
#include <optional>
#include <algorithm>
#include <vector>

namespace ynx::vm {

struct Value {
    uint8_t typ = 0;            // 0 none 1 int 2 flt 3 str 5 ref
    int64_t i = 0;
    double f = 0;
    std::string s;
    uint16_t ref_ivar = 0;
    static Value None() { return {}; }
    static Value Int(int64_t v) { Value x; x.typ = 1; x.i = v; return x; }
    static Value Flt(double v) { Value x; x.typ = 2; x.f = v; return x; }
    static Value Str(std::string v) { Value x; x.typ = 3; x.s = std::move(v); return x; }
    static Value Ref(uint16_t ivar) { Value x; x.typ = 5; x.ref_ivar = ivar; return x; }
    int64_t as_int() const;
    double as_flt() const;
    std::string as_str() const;
    bool truthy() const;
};

// ---- 原版 YSSD 窗口档（.sd）内存表示（fill15 / T37; 格式见 docs/yssd.md） ----
struct YssdChunk {
    uint16_t ivar = 0;
    uint8_t  typ = 1;                  // 1=int64 2=double 3=cp932 字符串序列
    std::vector<uint32_t> dims;        // 空 = 标量
    std::vector<Value> elems;
};
struct YssdWin {
    uint16_t dno = 0;
    uint16_t flag = 0x0100;            // 0x100 单变量 / 0x101 图像 / 0x102 容器
    uint16_t ivar = 0;
    uint8_t  typ = 1;
    std::vector<uint32_t> dims;
    std::vector<Value> elems;
    std::vector<YssdChunk> chunks;     // flag=0x102
    std::vector<uint8_t> blob;         // flag=0x101（原始解压镜像）
    // 写盘语义（仅缓冲用）: 0=普通窗口, 1=引擎系统变量组(DNO 3/4/5/6), 2=截图窗口
    uint8_t kind = 0;
};
struct YssdFile { uint32_t version = 0x1E0; std::vector<YssdWin> windows; };

// 变量表：YSVR 初始化 + 运行时读写（扁平下标, 行主序——见 vm-coverage.md 注记）
class VarTable {
public:
    struct Slot { uint8_t decl_typ = 0; std::vector<uint32_t> dims; bool is_sys = false; };
    void register_slot(uint16_t ivar, uint8_t typ, std::vector<uint32_t> dims, bool sys);
    void set_init(uint16_t ivar, const Value& v);
    void set_elem(uint16_t ivar, int64_t flat, const Value& v);
    void copy_prefix(uint16_t ivar, size_t count, Value* out) const;
    void restore_prefix(uint16_t ivar, const Value* src, size_t count);
    const Value* value_at(uint16_t ivar, int64_t flat) const;
    Value get(uint16_t ivar, int64_t flat) const;
    // fill40/A6: 免拷贝字符串访问（按钮名扫描等热路径）；非字符串/越界返回 nullptr
    const std::string* get_str_ref(uint16_t ivar, int64_t flat) const;
    // fill21: ivar→Slot 直查（map 指针稳定; 仅 register_slot 插入，无删除）
    const Slot* slot_of(uint16_t ivar) const;
    Value get_scalar(uint16_t ivar) const { return get(ivar, -1); }
    bool has(uint16_t ivar) const { return store_.count(ivar) != 0; }
    const std::map<uint16_t, Slot>& slots_ref() const { return slots_; }
    // ARR(0x76) 数组逻辑长度（YU-RIS 1-based + 哨兵约定: 空数组=1; 证据: es_font
    // TDDEF.SET 11:496-500 —— VARACT[ARR DIMSIZE=1] 增 1, VARINFO[ARR DIMSIZE] 读回
    // N, 元素写 [N-1], SEARCH/扫描环走 [1..N]）。未触碰的数组惰性取 1。
    int64_t live1(uint16_t ivar);
    // 数组逻辑长度下限: 声明数组=维度积（动态区起点）, 未声明=1（哨兵）
    int64_t arr_floor(uint16_t ivar);
    void grow1(uint16_t ivar, int64_t n = 1);
    void insert1(uint16_t ivar, int64_t idx);
    void shrink1(uint16_t ivar);
    void erase1(uint16_t ivar, int64_t idx);   // 删除指定下标并前移（VARACT[POP=idx]）
    void prepend_row(uint16_t ivar, size_t width, size_t rows);
    uint64_t total_sets = 0;
    bool prefix_available(uint16_t id, size_t count) const {
        return store_cache_[id] && store_cache_[id]->size() >= count;
    }
    bool is_scalar(uint16_t id) const {
        return store_cache_[id] && store_cache_[id]->size() == 1;
    }
    uint64_t generation(uint16_t id) const { return generations_[id]; }
    // ---- 存档序列化口（自有格式, serialize.cpp 消费） ----
    const std::map<uint16_t, std::vector<Value>>& store_ref() const { return store_; }
    const std::map<uint16_t, int64_t>& live1_ref() const { return live1_; }
    void restore_runtime(const std::map<uint16_t, std::vector<Value>>& store,
                         const std::map<uint16_t, int64_t>& live1, uint64_t tsets) {
        std::fill(generations_.begin(), generations_.end(), ++generation_counter_);
        store_ = store;
        live1_ = live1;
        total_sets = tsets;
        std::fill(store_cache_.begin(), store_cache_.end(), nullptr);   // fill21: 缓存失效
    }
private:
    uint64_t generation_counter_ = 0;
    std::vector<uint64_t> generations_ = std::vector<uint64_t>(65536);
    void changed(uint16_t id) { generations_[id] = ++generation_counter_; }
    std::map<uint16_t, Slot> slots_;
    std::map<uint16_t, std::vector<Value>> store_;
    std::map<uint16_t, int64_t> live1_;
    // fill21: 两级扁平缓存（ivar 为 uint16；map 节点/向量地址在插入时稳定）
    mutable std::vector<const std::vector<Value>*> store_cache_ =
        std::vector<const std::vector<Value>*>(65536, nullptr);
    mutable std::vector<const Slot*> slot_cache_ =
        std::vector<const Slot*>(65536, nullptr);
};

// ---- 任务（官方手册 basic/task.html） ----
// GosubFrame 保存调用方的 if/loop 栈：IF/LOOP 链不跨 GOSUB 边界（语料 2251/2252 标签
// 位于 if=0 loop=0 —— YSLB 层级实测），被调方以空栈起步，返回时还原调用方上下文。
using ParamBlock = std::array<Value, 17>;
using ParamSnapshot = std::array<std::shared_ptr<const ParamBlock>, 6>;
struct GosubFrame {
    ParamSnapshot params{};
    uint32_t parameter_presence = 0;
    uint32_t iscr; size_t return_pc; std::vector<Value> saved_parrays;
    std::vector<struct IfFrame> saved_if;
    std::vector<struct LoopFrame> saved_loop;
};
struct IfFrame   { size_t if_pc; uint32_t ifend_idx; bool taken = false; };
struct LoopFrame {
    size_t loop_pc; int64_t remaining;          // -1 = 无限
    bool has_src = false; uint16_t src_ivar = 0; int64_t src_flat = 0;
    int64_t lc = 1;                             // 本环迭代号（_LC=@48, 官方名 YSCD 494）
    int64_t saved_lc = 0;                       // 进入时外层 _LC（出环还原）
};
struct Task {
    std::string id;                // 字符串 ID（"SYSTEM"=系统任务）
    uint32_t iscr = 0;
    size_t pc = 0;
    bool enabled = true;           // TASK[E=0/1]
    int64_t z = 1;                 // 执行优先度（手册：生成省略=1；SYSTEM=100）
    int64_t sleep_frames = 0;      // WAIT[FRAME] 或无实时时钟时的 WAIT[TIME]
    int64_t sleep_ms = 0;          // 交互宿主 WAIT[TIME] 剩余毫秒
    bool wait_input = false;       // RETURNCODE 后等待点击
    bool dialogue_read = false;
    uint32_t auto_elapsed_ms = 0;
    bool ended = false;
    std::vector<GosubFrame> gosub;
    std::vector<IfFrame> if_stack;
    std::vector<LoopFrame> loop_stack;
    // Keep the empty stacks from completed calls for reuse at the same depth.
    struct ControlStacks {
        std::vector<IfFrame> ifs;
        std::vector<LoopFrame> loops;
    };
    std::vector<ControlStacks> spare_control_stacks;

    void enter_subroutine(GosubFrame frame) {
        const size_t depth = gosub.size();
        if (spare_control_stacks.size() <= depth) spare_control_stacks.resize(depth + 1);
        auto& spare = spare_control_stacks[depth];
        frame.saved_if.swap(if_stack);
        frame.saved_loop.swap(loop_stack);
        if_stack.swap(spare.ifs);
        loop_stack.swap(spare.loops);
        gosub.push_back(std::move(frame));
    }

    void restore_control(GosubFrame& frame) {
        const size_t depth = gosub.size();
        if (depth < spare_control_stacks.size()) {
            auto& spare = spare_control_stacks[depth];
            if_stack.clear();
            loop_stack.clear();
            if_stack.swap(spare.ifs);
            loop_stack.swap(spare.loops);
        }
        if_stack = std::move(frame.saved_if);
        loop_stack = std::move(frame.saved_loop);
    }

    uint64_t steps_in_frame = 0;   // 本帧已执行步数（配额让出）
};

// ---- 输入（引擎原生层写系统变量；语义来源 YSCD 官方系统变量表 + 语料读取方反推） ----
// 系统变量名（repos/yuri/YSCom/494.ycd，YSCD 官方表）:
//   @1=_OS_TIME INT[5]   @133=_MOUSE_X  @138=_MOUSE_Y
//   @144=_INP INT[1024]  @147=_MOUSE_L（※1: 按下=正帧数递增, 释放=负帧数递减）
// 语料证据: es.BT.MOUSECHECK 0:2376 以 _MOUSE_L==1 判按下首帧；BT.TASK.MAIN 0:252
// 以 _OS_TIME[1] 差分计时；MOUSECHECK 0:2363 以 _MOUSE_X/Y 做窗口内判定。
struct InputState {
    bool menu_confirm = false;
    bool dialogue_paused = false;
    int64_t os_time[5] = {0,0,0,0,0};    // _OS_TIME（[1]=毫秒时钟）
    int64_t mouse_x = 0, mouse_y = 0;    // _MOUSE_X/_MOUSE_Y（窗口客户区像素）
    int64_t mouse_l = 0;                 // _MOUSE_L（※1 计数器）
    int64_t mouse_r = 0, mouse_m = 0;    // _MOUSE_R/_MOUSE_M
    int64_t mouse_u = 0, mouse_d = 0;    // _MOUSE_U/_MOUSE_D（滚轮, @159/@163, YSCD 494 顺序推定）
    int64_t key = 0;                     // _INP 决定键（方向/回车用的合成计数器）
    int64_t key_enter = 0;               // _KEY_ENTER（@244, ※1）
    int64_t key_space = 0;               // _KEY_SPACE（@245, ※1）
    int64_t key_shift = 0;               // _KEY_SHIFT（@246, ※1）
    int64_t key_ctrl = 0;                // _KEY_CTRL（@247, ※1——按住=每帧正递增, 文本快进）
    // fill14: 全键位表（VK 码 → ※1 计数）。引擎原生层把 _CODE_*（YSCD 415..542）播种为
    // 键码，es.BT.KEY.SET 用 _strtocode 取码→存按钮键槽，es.BT.KEYCHECK 读 _INP[码]。
    // 这里按表写 _INP[code]，shell 按同一 VK 表采样物理键——原版热键/键盘导航走脚本原路。
    std::array<int64_t, 1024> keys{};   // _INP[1024]；256..260=鼠标键（YSCD _CODE_MOUSE_*）
};
class InputProvider {
public:
    virtual ~InputProvider() = default;
    virtual void poll(uint64_t frame, InputState& io) = 0;   // 每帧帧首调用
};
// 假输入：静默 hold 帧后注入一次"按下→释放"相位（按下首帧 _MOUSE_L==1 触发 BT 点击链）
class FakeInputProvider : public InputProvider {
public:
    uint64_t hold_frames = 12;
    uint64_t press_frames = 3;
    void poll(uint64_t frame, InputState& io) override;
private:
    enum Phase { Idle, Press } phase_ = Idle;
    uint64_t phase_left_ = 12;
};

// ---- CG 逻辑图层（官方手册 cg/cg.html 语义的 VM 侧镜像; gfx 合成器按此渲染） ----
struct CgLayer {
    std::shared_ptr<const Bytes> image;
    bool reversed = false;
    bool authored_x = false;
    std::string id;              // 字符串层 ID（可层级: "文件夹/层"）
    std::string file;            // VFS 路径（""=1x1 黑占位, 手册: FILE="" で黒画像生成）
    int64_t x = 0, y = 0, z = 0;
    int8_t x_fraction = 0, y_fraction = 0; // FX/FY in hundredths of a pixel
    int64_t scale_x = 10000, scale_y = 10000; // FBX/FBY, 10000 = 100%
    int64_t alpha = 256;         // A: 0~256（默认不透明）
    bool visible = true;         // E
    int64_t mode = 0;
    int64_t sx = 0, sy = 0;      // 层级文件夹尺寸（mask）            // 混合模式 0~18
    bool has_file = false;
    // fill18/T41: CGACT COPY2 裁切源矩形（X,Y,X2,Y2）
    bool has_crop = false;
    bool cleared = false;
    int64_t cx = 0, cy = 0, cw = 0, ch = 0;
};

// ---- SOUND 逻辑声音层（手册 sound/sound.html; PLAY/LOOP/FADE/VOLUME 0~256） ----
struct SoundLayer {
    std::string id;
    std::string file;
    bool loaded = false;
    bool playing = false;
    bool paused = false;
    int64_t loop = 1;            // 总播放次数，0=无限
    int64_t volume = 256;
    int64_t fade_ms = 0;
    int64_t chan_vol = 256;      // 通道音量（VOLUME 与通道音量分离时用）
};

// ---- 显示钩子（#3 资产线插拔点; 默认空实现, --video 模式注入 gfx/audio 回调） ----
enum class SceneImage { Stand, Cut, Wipe, Background };

struct DisplayHooks {
    std::function<void(const std::string& text)> on_text;              // WORD/TEXT 显示
    std::function<void(const std::string& id, const std::string& file)> on_cg_load; // CG 加载请求
    // fill18/T41: 图层属性同步（CG/CGACT 后调用）——此前 gfx 层只在 on_cg_load 建层时
    // 取默认 x=0/y=0/z=0/alpha=256，VM 侧 X/Y/Z/A/MODE/E 从不落渲染层 → 全层叠在 0,0。
    std::function<void(const CgLayer&)> on_cg_attr;
    std::function<void(const CgLayer&, const std::string&, int, int, int, uint32_t, bool, int)> on_cg_text;
    std::function<void(const std::string&)> clear_cg_text;
    std::function<Bytes()> capture_screen;
    std::function<void(const std::string&, uint32_t)> on_stand_exit;
    std::function<void(const std::string&, int, uint32_t, uint32_t,
                       const std::array<int64_t, 4>&)> on_background_fade;
    std::function<void(const std::string&, const std::shared_ptr<const Bytes>&)> on_cg_image;
    std::function<void(const std::string&, int, int, bool)> on_cg_wipe;
    std::function<void(const std::string& id)> on_cg_end;
    std::function<void(uint64_t frame)> on_frame;                      // 每帧渲染
    std::function<void(const std::string& id, const std::string& file,
                       int64_t play, int64_t loop, int64_t volume, int64_t fade)> on_sound; // SOUND
    std::function<bool(const std::string& file)> prepare_effect;
    std::function<bool(const std::string& file, SceneImage kind)> prepare_scene_image;
    std::function<void(const std::string& id)> on_sound_end;           // 停止/消滅
    // CG 尺寸查询（填充#4: CGINFO[SX/SY] 按钮 hit-test 依赖——es.BT.MOUSECHECK 的
    // 命中矩形宽高来自按钮 CG 图尺寸; shell 用 PNG/JPG 头解析+缓存实现）
    std::function<bool(const CgLayer&)> cg_matches;
    std::function<bool(const std::string&, int64_t, int64_t, uint32_t&)> sample_rgba;
    std::function<bool(const std::string& vpath, int64_t& w, int64_t& h)> cg_size;
    // 音频层真实播放态查询（fill10: SOUNDINFO[PLAY] 用——VM 侧 flag 只在 SOUND 命令
    // 时刻翻转, 不反映自然播完; es.SVO.ENDWAIT 等"语音播完"依赖真态。headless 未
    // 注入时回退 VM flag）
    std::function<bool(const std::string& id)> query_sound_playing;
    std::function<bool()> dialogue_revealed;
    // 资产文件存在性（fill11 FILEINFO）: 引擎文件层含 YPF 归档——script 0:1197-1215
    // 用 FILEINFO 探测按钮态图 <base>_off/over/on.png 决定 1200/1201/1202 列。
    // 只查磁盘会把归档内态图判缺失 → 按钮类型 0 → TASK.MAIN 扫描全灭（实测 MOUSECHECK=0）。
    std::function<bool(const std::string& name)> file_exists;
};

struct RunStats { std::vector<uint64_t> seen; };   // 下标=命令ID（曾为 map，逐步插入是热点）

class Vm {
public:
    Vm(const meta::Yscm& yscm, const meta::Ysvr& ysvr, const meta::Ystl& ystl,
       const meta::Yslb& yslb);
    ~Vm();   // unique_ptr<RestoreData> 完整类型（serialize.cpp 定义）

    void load_script(uint32_t iscr, ystb::Ystb y);
    // 引擎原生层在脚本启动前写入的系统环境量（YSCD 494 实名）。headless 依据
    // YSCF(projectconfig) 与"桌面级默认值"播种, 否则 es.SYSTEMStartCheck 的
    // 环境门槛（色深/声音/介质）会误杀 boot（轨迹 25:0-18 实证）。
    void seed_engine_env(int screen_w, int screen_h, int debug_mode);
    int64_t screen_w_ = 1280, screen_h_ = 720;   // WINDOWINFO[SX/SY] 消费（fill8）
    // FILEINFO 路径解析根（fill11: 引擎按 exe 目录解析 FILE/FOLDER; shell 传游戏根）
    void set_root_dir(const std::string& d) { root_dir_ = d; }
    void set_input(std::shared_ptr<InputProvider> p) { input_ = std::move(p); }
    void set_wall_clock_wait(bool enabled) { wall_clock_wait_ = enabled; }
    void set_display(std::shared_ptr<DisplayHooks> d) { display_ = std::move(d); }
    struct Hooks {
        std::function<void(const std::string&)> line;
        std::function<void(const std::string&)> note;
        std::function<std::string(const uint8_t*, size_t)> cp932;
        std::function<std::string(uint32_t, const uint8_t*, size_t)> word_text;
    };
    void set_hooks(Hooks h) { hooks_ = h; trace_on_ = bool(h.line); }
    void set_notes_enabled(bool on) { notes_on_ = on; }   // fill21: NUL 轨迹时关注记构造
    void set_max_steps(uint64_t n) { max_steps_ = n; }
    void set_max_frames(uint64_t n) { max_frames_ = n; }
    void set_frame_quota(size_t n) { if (n) frame_quota_ = n; }
    void set_title_path_marker(const std::string& marker) { title_marker_ = marker; }

    enum class StopReason { None, TitleReached, StepLimit, MaxFrames, ScriptEnd,
                            ReturnWithoutFrame, UnknownLabel, InputWait };
    // fill25: 帧计划 quit（下一帧退出 run；用于 Switch 验收脚本）
    void request_quit() { quit_requested_ = true; }
    bool quit_requested_ = false;
    StopReason run(uint32_t iscr, size_t pc, const std::string& task_id = "SYSTEM");

    // 测试/轨迹辅助
    const VarTable& vars() const { return vars_; }
    VarTable& vars_mut() { return vars_; }
    Value eval_test(const std::vector<ystb::ExprIns>& ins);
    const RunStats& stats() const;   // 返回前把 stats_counts_ 同步进 seen
    // fill21: 当前系统任务脚本号（场景切换审计用）
    uint32_t active_iscr() const {
        auto it = tasks_.find(system_task_id_);
        return it == tasks_.end() ? 0xFFFFFFFFu : it->second.iscr;
    }
    // fill43/T70: 帧内阶段计时（纳秒累加）：
    // 0=apply_pending_load 1=input.poll+apply_input_state 2=任务排序 3=任务步进 4=收尾清理
    // 目的：fill42 实测标题界面 steps≈1/帧 但 vm_core≈52ms —— 说明耗时不在步进，
    // 必须在帧内分段定位（5 次取钟/帧，开销可忽略）。
    const uint64_t* phase_ns() const { return ph_ns_; }
    static constexpr int kPhaseCount = 5;
    const std::map<std::string, CgLayer>& cg_layers() const { return cg_layers_; }
    const std::map<std::string, SoundLayer>& snd_layers() const { return snd_layers_; }
    // fill18/T41: 按钮槽位表（1216 等 BT 列）发生 POP/INIT 压实 → shell 重扫存活槽
    bool take_bt_dirty() { bool d = bt_dirty_; bt_dirty_ = false; return d; }
    int64_t text_wait_ms() const { return text_wait_ms_; }
    struct ParamSlots {
        uint16_t pint = 0xFFFF, rint = 0xFFFF, pflt = 0xFFFF, rflt = 0xFFFF,
                 pstr = 0xFFFF, rstr = 0xFFFF, pflg = 0xFFFF;
        bool valid = false;
    };
    const ParamSlots& param_slots() const { return slots_; }
    const std::vector<std::string>& task_order() const { return task_order_; }
    const Task* find_task(const std::string& id) const;
    std::string last_error() const { return last_error_; }
    uint64_t frames() const { return frames_; }
    uint64_t empty_chord_steps() const { return empty_chord_steps_; }
    uint64_t unchanged_visibility_steps() const { return unchanged_visibility_steps_; }
    uint64_t steps() const { return steps_; }   // fill39: [perf] steps/s
    // fill38 诊断：外部置变量（YURIS_FORCE_MSG 证据旋钮；默认不调用）
    void debug_set_var(int ivar, int64_t flat, const Value& v) { vars_.set_elem(ivar, flat, v); }

    // ---- 存档（自有格式 YNXSAVE1, serialize.cpp; 上级裁定: PC 版存档兼容=stretch goal） ----
    bool save_state_file(const std::string& path) const;     // 全状态落盘
    bool load_state_file(const std::string& path);           // 解析→pending_, run() 入口套用
    void set_save_dir(const std::string& d) { save_dir_ = d; }
    const std::string& save_dir() const { return save_dir_; }
    // ---- backlog（※文本历史; 滚轮/键盘呼出由 shell 侧 UI 消费） ----
    const std::vector<std::string>& backlog() const { return back_log_; }
    uint64_t unknown_gosub_count() const { return unknown_gosub_; }   // fill16/T39
    // 当前文本快照（$_TEXT 系变量 + 最近说话人行; 渲染层消费）
    std::string current_text() const { return cur_text_; }
    std::string current_speaker() const { return cur_speaker_; }
    // fill14: 原版文字速度（es.TX.SPD.SET 74:1882 写入脚本变量 4647; 0=未设定→即时显示）。
    // 脚本的逐字延时 = speed*100/256 ms（74:1213 实证），渲染层按此做打字机揭示。
    int64_t text_speed() const {
        return vars_.has(4647) ? vars_.get_scalar(4647).as_int() : 0;
    }

private:
    struct EvalCtx { };
    Value eval(const std::vector<ystb::ExprIns>& ins, EvalCtx& ctx);
    // fill21: 子区间求值（eval_lvalue 的数组下标组不再构造 vector<vector>）
    Value eval_range(const std::vector<ystb::ExprIns>& ins, size_t b, size_t e);
    struct LRef { uint16_t ivar; int64_t flat; bool ok = false; bool arr = false; };
    LRef eval_lvalue(const std::vector<ystb::ExprIns>& ins);

    using Handler = void (Vm::*)(Task& t, const ystb::Cmd&, size_t pc);
    void bind_handlers();
    void dispatch(Task& t, const ystb::Cmd& c, size_t pc);
    Handler handler_for(const ystb::Cmd& c) const;

    // 处理器（YSCM 命令名绑定；操作当前任务 t）
    struct SearchIndex {
        uint64_t generation = 0;
        std::map<int64_t, std::vector<size_t>> integers;
        std::unordered_map<std::string, std::vector<size_t>> strings;
        std::vector<size_t> nonintegers, nonstrings;
    };
    std::unordered_map<uint16_t, SearchIndex> search_indexes_;
    std::vector<std::vector<uint8_t>> conditional_splits_;
    void compile_condition(ystb::Cmd&);
    bool eval_condition(const ystb::Cmd&);
    bool eval_condition_range(const std::vector<ystb::ExprIns>&,
                              const std::vector<uint8_t>&, size_t start, size_t end);
    bool skip_empty_chords(Task&, size_t pc);
    bool skip_dormant_effects(Task&, const ystb::Cmd&, size_t pc);
    struct StringColumnSearch {
        uint16_t key = 0, array = 0;
        std::vector<uint32_t> columns;
    };
    std::unordered_map<const ystb::Cmd*, StringColumnSearch> string_column_searches_;
    uint64_t string_column_misses_ = 0;
    bool skip_search_misses(Task&, const ystb::Cmd&, size_t pc);
    size_t scan_string_columns(const ystb::Cmd&, size_t start, size_t count) const;
    bool skip_search_rows(Task&, const ystb::Cmd&, size_t pc, size_t skipped, bool complete);
    bool skip_prefix_misses(Task&, const ystb::Cmd&, size_t pc);
    bool skip_sprite_definition_misses(Task&, const ystb::Cmd&, size_t pc);
    struct EffectScan {
        uint16_t table = 0;
        std::vector<uint16_t> keys;
        std::vector<uint8_t> miss_codes;
        std::optional<int64_t> literal, other_literal;
        std::optional<uint16_t> cursor, text_key;
        uint16_t first = 0, limit = 0, text_table = 0;
        bool clamped = false;
        uint8_t clamp_code = 0;
    };
    std::unordered_map<const ystb::Cmd*, EffectScan> effect_scans_;
    uint64_t effect_scan_steps_ = 0;
    void compile_effect_scan(std::vector<ystb::Cmd>&, size_t pc, size_t end);
    bool skip_effect_rows(Task&, const ystb::Cmd&, size_t pc);
    void h_if(Task& t, const ystb::Cmd&, size_t pc);
    void h_else(Task& t, const ystb::Cmd&, size_t pc);
    void h_ifend(Task& t, const ystb::Cmd&, size_t pc);
    void h_ifbreak(Task& t, const ystb::Cmd&, size_t pc);
    void h_ifcontinue(Task& t, const ystb::Cmd&, size_t pc);
    void h_loop(Task& t, const ystb::Cmd&, size_t pc);
    void h_loopend(Task& t, const ystb::Cmd&, size_t pc);
    void h_loopbreak(Task& t, const ystb::Cmd&, size_t pc);
    void h_loopcontinue(Task& t, const ystb::Cmd&, size_t pc);
    void h_go(Task& t, const ystb::Cmd&, size_t pc);
    void h_gosub(Task& t, const ystb::Cmd&, size_t pc);
    void prepare_eris_stand_exit() const;
    void publish_eris_background_fade() const;
    std::array<int64_t, 4> eris_background_pose(int64_t slot) const;
    void h_return(Task& t, const ystb::Cmd&, size_t pc);
    void h_let(Task& t, const ystb::Cmd&, size_t pc);
    void h_vardef(Task& t, const ystb::Cmd&, size_t pc);
    void h_word(Task& t, const ystb::Cmd&, size_t pc);
    void prepare_dialogue_assets(uint32_t script, size_t first, bool effects_only = false) const;
    bool is_background_wait(const Task& task) const;
    void h_returncode(Task& t, const ystb::Cmd&, size_t pc);
    void h_end(Task& t, const ystb::Cmd&, size_t pc);
    void h_wait(Task& t, const ystb::Cmd&, size_t pc);
    void h_task(Task& t, const ystb::Cmd&, size_t pc);
    void h_taskend(Task& t, const ystb::Cmd&, size_t pc);
    void h_taskinfo(Task& t, const ystb::Cmd&, size_t pc);
    void h_nop_cmd(Task& t, const ystb::Cmd&, size_t pc);
    void h_input(Task& t, const ystb::Cmd& c, size_t pc);
    struct ArrayTextIndex {
        uint64_t revision = 0;
        int64_t end = 0;
        std::unordered_map<std::string, std::vector<int64_t>> positions;
    };
    std::unordered_map<uint16_t, ArrayTextIndex> array_text_indexes_;
    int64_t find_array_text(uint16_t id, int64_t first, const std::string& key);
    void h_varinfo(Task& t, const ystb::Cmd& c, size_t pc);
    void h_varact(Task& t, const ystb::Cmd& c, size_t pc);
    void h_stub(Task& t, const ystb::Cmd&, size_t pc);
    void h_info_let(Task& t, const ystb::Cmd&, size_t pc);
    struct VisibilityLoop {
        std::string prefix;
        uint16_t name = 0, numeric = 0, selected = 0;
        bool alpha = false;
        std::unordered_map<std::string, std::vector<std::string>> layer_ids;
    };
    std::unordered_map<const ystb::Cmd*, VisibilityLoop> visibility_loops_;
    bool run_visibility_loop(Task&, const ystb::Cmd&, size_t pc);
    struct AlphaClearLoop {
        uint16_t prefix, group;
    };
    std::unordered_map<const ystb::Cmd*, AlphaClearLoop> alpha_clear_loops_;
    uint64_t alpha_clear_steps_ = 0;
    bool run_alpha_clear_loop(Task&, const ystb::Cmd&, size_t pc, const AlphaClearLoop&);
    struct SpriteEndLoop {
        uint16_t group;
        std::vector<uint16_t> prefixes;
    };
    std::unordered_map<const ystb::Cmd*, SpriteEndLoop> sprite_end_loops_;
    uint64_t sprite_end_steps_ = 0;
    bool run_sprite_end_loop(Task&, const ystb::Cmd&, size_t pc, const SpriteEndLoop&);
    void h_cg(Task& t, const ystb::Cmd&, size_t pc);
    void h_cgend(Task& t, const ystb::Cmd&, size_t pc);
    void h_cgact(Task& t, const ystb::Cmd&, size_t pc);
    void h_font(Task&, const ystb::Cmd&, size_t pc);
    struct ScriptFont {
        int size = 24;
        uint32_t color = 0x202020;
        bool bold = false;
    };
    ScriptFont script_font_;
    mutable std::optional<bool> eris_dialogue_sdk_;
    mutable const meta::YslbLbl* eris_log_older_ = nullptr;
    mutable const meta::YslbLbl* eris_log_newer_ = nullptr;
    mutable const meta::YslbLbl* eris_log_jump_ = nullptr;
    mutable const meta::YslbLbl* eris_log_init_ = nullptr;
    mutable const meta::YslbLbl* eris_log_voice_ = nullptr;
    mutable const meta::YslbLbl* eris_load_ = nullptr;
    int64_t eris_value(uint16_t table, size_t row, size_t column) const;
    bool eris_dialogue(const Task&) const;
    bool advance_dialogue(Task&, uint32_t elapsed_ms);
    void append_eris_history(const std::string& text);
    void capture_history_position(int64_t id);
    bool restore_history_position();
    void expire_history_positions();
    void select_history_voice(int64_t row);
    void update_history_voice();
    void stop_history_voice();
    void route_history_voice_click();
    void h_cginfo(Task& t, const ystb::Cmd&, size_t pc);
    void h_math(Task& t, const ystb::Cmd&, size_t pc);
    void h_math3d(Task& t, const ystb::Cmd&, size_t pc);
    void h_sound(Task& t, const ystb::Cmd&, size_t pc);
    void h_soundinfo(Task& t, const ystb::Cmd&, size_t pc);
    void h_text_attrs(Task& t, const ystb::Cmd&, size_t pc);
    void h_save(Task& t, const ystb::Cmd& c, size_t pc);
    void h_fileact(Task& t, const ystb::Cmd& c, size_t pc);
    void h_load(Task& t, const ystb::Cmd& c, size_t pc);
    void apply_pending_load();                   // 帧首应用挂起的读档（dispatch 中途改 tasks_ 不安全）

    void detect_param_slots();
    void reinit_vars();
    int lv_of(Task& t, const ystb::Cmd& c);
    bool parse_param_name(const std::string& n, uint8_t& kind, int& slot);
    void jump_to_label(Task& t, const std::string& name, const meta::YslbLbl* resolved = nullptr);
    std::unordered_map<const ystb::Cmd*, const meta::YslbLbl*> literal_calls_;
    struct TextLeaf {
        const meta::YslbLbl* label = nullptr;
        uint16_t result = 0;
        uint16_t count = 0;
        uint16_t length = 0;
    };
    TextLeaf text_length_;
    TextLeaf text_left_;
    TextLeaf text_right_;
    uint64_t text_leaf_calls_ = 0;
    struct PrefixSearch {
        uint16_t numbers;
        uint16_t names;
        uint16_t query;
    };
    std::unordered_map<const ystb::Cmd*, PrefixSearch> prefix_searches_;
    struct SpriteDefinitionSearch {
        uint16_t query, key, numbers;
        std::array<uint16_t, 2> names;
        std::array<uint16_t, 2> parts;
    };
    std::unordered_map<const ystb::Cmd*, SpriteDefinitionSearch> sprite_definition_searches_;
    uint64_t prefix_rows_ = 0;
    uint64_t prefix_misses_ = 0;
    uint64_t prefix_virtual_steps_ = 0;
    uint64_t prefix_time_ns_ = 0;
    void recognize_prefix_searches(std::vector<ystb::Cmd>& cmds);
    bool text_leaf_scalar(uint16_t id, uint8_t type) const;
    bool text_leaf_can_run(const meta::YslbLbl* target) const;
    bool params_available() const;
    void recognize_text_leaves(uint32_t iscr, const std::vector<ystb::Cmd>& cmds);
    bool run_text_leaf(Task&, const ystb::Cmd&, size_t pc, const meta::YslbLbl*);
    // fill16/T39: 存在性查询（GOSUB 未知标签 → 记录 no-op 继续，不再停机）
    const meta::YslbLbl* find_label(const std::string& name) const;
    // fill21: 标签名→索引（2252 标签的线性 string 比较在 GOSUB/RETURN 热路径上是主要开销）
    void build_label_index() const;
    mutable std::unordered_map<std::string, const meta::YslbLbl*> label_index_;
    mutable bool label_index_built_ = false;
    uint64_t unknown_gosub_ = 0;
    bool bt_dirty_ = false;                  // fill18/T41: BT 槽位列 POP/INIT → 渲染层重扫
    struct ParamArgument {
        uint8_t kind = 0;
        int slot = 0;
    };
    std::vector<std::vector<ParamArgument>> param_args_;
    struct ReturnedValue {
        uint16_t id;
        int slot;
        Value value;
    };
    std::vector<ReturnedValue> return_values_;
    std::array<std::shared_ptr<const ParamBlock>, 6> spare_param_blocks_{};
    ParamSnapshot current_params_{};
    std::array<uint64_t, 6> param_generations_{};
    void save_parrays(GosubFrame& frame);          // 保存 @_P/@_R 六数组
    void restore_parrays(const GosubFrame& frame);
    void set_parameter_presence(uint32_t mask);
    uint32_t parameter_presence_ = 0;
    void apply_input_state();                            // ③ 输入状态 → 系统输入变量
    void tick_frame_waits();                             // ① 帧等待源递减
    bool trace_on() const { return trace_on_; }   // 未接轨迹钩子时跳过逐步串构造
    // fill21: NUL 轨迹/quiet 时关闭注记（note 串构造是热路径大头）；默认开
    bool notes_on() const { return notes_on_ && hooks_.note != nullptr; }
    bool notes_on_ = true;
    // fill21: 内建剖析（仅 YURIS_PERF_PROFILE=1 时计时；默认零开销）
    bool perf_ = false;
    uint64_t perf_eval_ns_ = 0, perf_dispatch_ns_ = 0, perf_eval_calls_ = 0;
    uint64_t perf_pre_ns_ = 0;   // 每步预处理（脚本定位/取命令/统计）
    uint64_t ph_ns_[kPhaseCount] = {0, 0, 0, 0, 0};   // fill43/T70: 帧内阶段累加
    void trace(const std::string& s) { if (hooks_.line) hooks_.line(s); }
    void note(const std::string& s) { if (notes_on_ && hooks_.note) hooks_.note(s); }
    Task* cur() { return cur_task_; }

    const meta::Yscm& yscm_;
    const meta::Ysvr& ysvr_;
    const meta::Ystl& ystl_;
    const meta::Yslb& yslb_;
    std::map<uint32_t, ystb::Ystb> scripts_;
    std::vector<const ystb::Ystb*> script_cache_;   // fill21: iscr→脚本直查（map 值指针稳定）
    std::map<uint32_t, std::string> script_path_;
    VarTable vars_;
    std::map<std::string, Task> tasks_;          // id → task（注册表）
    std::vector<std::string> task_order_;        // 调度顺序（注册序；SYSTEM 首位）
    std::vector<std::string> order_scratch_;     // fill40/D: 每帧调度快照（仍拷贝+排序，语义不变）

    Task* cur_task_ = nullptr;
    std::map<std::string, Handler> handlers_;
    std::vector<Handler> handler_by_code_;   // 预展开 code→handler（热路径）
    // fill39: (command code, arg id) → 参数名 kind 预解析（VARINFO/VARACT 热路径
    // 不再逐参比较字符串）；0=OTHER，0x80|d=DIMSIZE d。
    std::vector<std::vector<uint8_t>> arg_kind_;
    uint8_t arg_kind(const ystb::Cmd& c, const ystb::Arg& a) const {
        return (c.code < arg_kind_.size() && a.id < arg_kind_[c.code].size())
             ? arg_kind_[c.code][a.id] : 0;
    }
    mutable RunStats stats_;
    std::vector<Value> eval_stk_;   // eval() 复用栈   // stats() const 时惰性同步（缓存计数）
    std::vector<int64_t> idx_stk_;  // fill21: IDXEND 下标栈复用（免每步堆分配）
    const std::string empty_arg_name_;   // fill21: 参数名缺省引用（免每参数 string 拷贝）
    std::vector<uint64_t> stats_counts_;   // 热路径计数（下标=命令ID）
    Hooks hooks_;
    bool trace_on_ = false;
    std::shared_ptr<InputProvider> input_ = std::make_shared<FakeInputProvider>();
    std::shared_ptr<DisplayHooks> display_ = std::make_shared<DisplayHooks>();
    InputState input_state_;
    bool wall_clock_wait_ = false;
    std::map<std::string, CgLayer> cg_layers_;      // VM 侧逻辑图层表（CGINFO 查询源）
    std::map<std::string, SoundLayer> snd_layers_;  // VM 侧声音层表（SOUNDINFO 查询源）
    int64_t text_wait_ms_ = -1;                     // TEXT[WAIT=ms]（-1=未设置）

    ParamSlots slots_;
    uint64_t max_steps_ = 50'000'000;
    uint64_t max_frames_ = 200'000;
    uint64_t empty_chord_steps_ = 0;
    uint64_t unchanged_visibility_steps_ = 0;
    uint64_t steps_ = 0;
    uint64_t frames_ = 0;
    size_t frame_quota_ = 1'000'000;             // 单任务单帧步数配额（fill12: 20k→1M——
                                                 // 真引擎任务在一帧内跑到显式让出点（WAIT/
                                                 // RETURNCODE）为止；20k 会在长函数（如
                                                 // es.BT.SET ~50k 步）中途抢占，导致跨任务
                                                 // 踩共享暂存槽（T34: staging 1219[0] 被
                                                 // 别的任务的 ES0 清 0）。仍保留上限防死循环，
                                                 // YURIS_FRAME_QUOTA 可覆盖（取证用）。
    std::string title_marker_ = "\\scene\\title\\";
    StopReason stop_ = StopReason::None;
    std::string last_error_;
    bool scenario_started_ = false;
    uint32_t start_iscr_ = 0; size_t start_pc_ = 0; std::string system_task_id_ = "SYSTEM";
    int restart_count_ = 0;

    // ---- 填充#4: backlog / 文本快照 / 存档 ----
    std::vector<std::string> back_log_;      // $_TEXT 历史（h_word 追加, 上限 400）
    struct HistoryValues {
        size_t size = 0;
        std::vector<std::pair<size_t, Value>> runs;
    };
    struct HistoryPosition {
        int64_t id = 0;
        int64_t clock = 0;
        int64_t jump_count = 0;
        std::vector<std::pair<uint16_t, std::shared_ptr<const HistoryValues>>> values;
        std::map<uint16_t, int64_t> lengths;
        std::map<std::string, Task> tasks;
        std::vector<std::string> order;
        std::map<std::string, CgLayer> layers;
        std::map<std::string, SoundLayer> sounds;
        std::vector<std::string> backlog;
        std::string text, speaker;
        int64_t text_wait = -1;
        uint32_t parameters = 0;
    };
    std::deque<HistoryPosition> history_positions_;
    std::vector<std::pair<uint64_t, std::weak_ptr<const HistoryValues>>> history_values_;
    std::shared_ptr<size_t> history_value_bytes_ = std::make_shared<size_t>(0);
    std::string history_voice_;
    std::deque<std::string> history_replay_queue_;
    std::string history_replay_file_;
    int64_t history_replay_row_ = 0;
    int history_voice_press_row_ = 0;
    int64_t history_next_id_ = 1;
    int64_t history_pending_id_ = 0;
    uint32_t history_clock_offset_ = 0;
    bool history_release_input_ = false;
    std::string cur_text_;                   // 最近一条文本（渲染层快照）
    std::string cur_speaker_;                // 最近说话人（NAME 族变量, 未定案前=空）
    std::string save_dir_ = "saves";         // SAVE/LOAD 落盘目录
    std::string last_load_file_;             // fill14: 最近一次 LOAD[FILE] 名称（MEM 窗口读复用）
    bool gsd_embed_ = false;                 // fill15: SAVE[DNO=99999] → 提交时嵌入 DNO=1024 完整副本
    std::string root_dir_;                   // FILEINFO 解析根（游戏目录; fill11）
    // fill9: MEM/DNO 槽选择性存档（引擎 gsd/kidoku 语义; 全状态快照走
    // save_state_file/load_state_file, shell --save-file/--load-file 直调不经此处）
    std::map<int64_t, YssdWin> gsd_buf_;                           // DNO → 窗口（待提交）
    std::map<std::string, std::map<int64_t, YssdWin>> gsd_files_;  // 文件 → DNO → 窗口
    std::string pending_load_path_;          // h_load 挂起路径（帧首 apply_pending_load）
    bool pending_load_ = false;
    // _INP 键位码（YSVR @512/513/514/515 初值播种; -1=未知→不写 _INP 槽）
    int64_t key_code_enter_ = -1, key_code_space_ = -1, key_code_shift_ = -1, key_code_ctrl_ = -1;
    // 读档恢复数据（save_state_file 的镜像; serialize.cpp 填充, run() 入口套用）
    struct RestoreData {
        uint64_t steps = 0, frames = 0, tsets = 0;
        bool scenario = false;
        int restart = 0;
        uint32_t start_iscr = 0;
        size_t start_pc = 0;
        std::string sys_task = "SYSTEM";
        int64_t text_wait = -1;
        std::vector<std::pair<uint16_t, std::vector<Value>>> store;   // ivar → elems
        std::vector<std::pair<uint16_t, int64_t>> live1;
        std::vector<std::pair<std::string, Task>> tasks;              // task_order_ 顺序
        std::vector<std::pair<std::string, CgLayer>> cgs;
        std::vector<std::pair<std::string, SoundLayer>> snds;
    };
    std::unique_ptr<RestoreData> pending_restore_;
};

} // namespace ynx::vm
