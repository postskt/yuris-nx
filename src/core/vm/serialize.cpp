// serialize.cpp — VM 全状态存档（自有格式 YNXSAVE1; 上级裁定: PC 版存档兼容=stretch goal）
// 行式文本: 键值对 + tab 分隔字段。字符串转义: \\ \n \r \t \=。
// 覆盖面（读档恢复语义）: 变量表(store/live1/total_sets)、任务表(id/iscr/pc/enabled/z/
//   sleep/wait_input/ended/if·loop·gosub 栈含 P/R 槽)、调度顺序、CG/SOUND 逻辑层、
//   steps/frames/scenario/restart/start 位点/text_wait。
// 已知未覆盖（恢复后靠引擎自愈或重建）: graphics 纹理缓存（shell 侧按层 file 重建）、
//   mixer 播放态（声音层 playing 标志恢复后 shell 重新 load+play）、hook/轨迹。
#include "vm.hpp"
#include "../../core/util.hpp"
#include <cstdio>
#include <sstream>

namespace ynx::vm {

// ---- 转义 ----
static std::string esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            case '=':  o += "\\="; break;
            default:   o += c;
        }
    }
    return o;
}
static std::string unesc(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            switch (c) {
                case '\\': o += '\\'; break;
                case 'n':  o += '\n'; break;
                case 'r':  o += '\r'; break;
                case 't':  o += '\t'; break;
                case '=':  o += '='; break;
                default:   o += c;
            }
        } else o += s[i];
    }
    return o;
}
static void wval(std::ostream& os, const Value& v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "val t=%d i=%lld f=%.17g s=%s r=%u",
                  int(v.typ), (long long)v.i, v.f, esc(v.s).c_str(), unsigned(v.ref_ivar));
    os << buf << "\n";
}
static Value rval(const std::string& line) {
    Value v;
    size_t p = 0;
    while (p < line.size()) {
        size_t sp = line.find(' ', p);
        if (sp == std::string::npos) sp = line.size();
        std::string tok = line.substr(p, sp - p);
        p = (sp < line.size()) ? sp + 1 : line.size();
        size_t eq = tok.find('=');
        if (eq == std::string::npos) continue;
        std::string k = tok.substr(0, eq), val = tok.substr(eq + 1);
        if (k == "t") v.typ = (uint8_t)std::strtoul(val.c_str(), nullptr, 10);
        else if (k == "i") v.i = std::strtoll(val.c_str(), nullptr, 10);
        else if (k == "f") v.f = std::strtod(val.c_str(), nullptr);
        else if (k == "s") v.s = unesc(val);
        else if (k == "r") v.ref_ivar = (uint16_t)std::strtoul(val.c_str(), nullptr, 10);
    }
    return v;
}

// ---- 保存 ----
bool Vm::save_state_file(const std::string& path) const {
    std::ostringstream os;
    os << "YNXSAVE1\n";
    os << "meta steps=" << steps_ << " frames=" << frames_
       << " scenario=" << (scenario_started_ ? 1 : 0)
       << " restart=" << restart_count_
       << " start_iscr=" << start_iscr_
       << " start_pc=" << start_pc_
       << " sys=" << esc(system_task_id_)
       << " text_wait=" << text_wait_ms_
       << " tsets=" << vars_.total_sets << "\n";
    // 变量表（稀疏+游程: typ0 跳过; 连续同值合并为 vrun——大数组被显式写满 0 曾致 80MB 存档）
    for (const auto& [ivar, elems] : vars_.store_ref()) {
        auto lit = vars_.live1_ref().find(ivar);
        int64_t lv = lit != vars_.live1_ref().end() ? lit->second : 1;
        size_t nondef = 0;
        for (const auto& v : elems) if (v.typ != 0) ++nondef;
        os << "v " << ivar << " " << lv << " " << elems.size()
           << " nd=" << nondef << "\n";
        auto same = [](const Value& a, const Value& b) {
            return a.typ == b.typ && a.i == b.i && a.f == b.f && a.s == b.s &&
                   a.ref_ivar == b.ref_ivar;
        };
        for (size_t k = 0; k < elems.size(); ) {
            if (elems[k].typ == 0) { ++k; continue; }
            size_t j = k + 1;
            while (j < elems.size() && same(elems[j], elems[k])) ++j;
            char buf[96];
            const Value& v = elems[k];
            if (j - k > 1)
                std::snprintf(buf, sizeof buf, "vrun %zu %zu t=%d i=%lld f=%.17g s=%s r=%u\n",
                              k, j - k, int(v.typ), (long long)v.i, v.f,
                              esc(v.s).c_str(), unsigned(v.ref_ivar));
            else
                std::snprintf(buf, sizeof buf, "val %zu t=%d i=%lld f=%.17g s=%s r=%u\n",
                              k, int(v.typ), (long long)v.i, v.f,
                              esc(v.s).c_str(), unsigned(v.ref_ivar));
            os << buf;
            k = j;
        }
    }
    os << "vend\n";
    // 任务（按调度顺序; gosub 栈含 P/R 槽与 if/loop 子栈）
    for (const auto& id : task_order_) {
        auto it = tasks_.find(id);
        if (it == tasks_.end()) continue;
        const Task& t = it->second;
        os << "task " << esc(t.id) << " iscr=" << t.iscr << " pc=" << t.pc
           << " en=" << (t.enabled ? 1 : 0) << " z=" << t.z
           << " sleep=" << t.sleep_frames << " wi=" << (t.wait_input ? 1 : 0)
           << " dialogue_read=" << t.dialogue_read
           << " sleepms=" << t.sleep_ms
           << " ended=" << (t.ended ? 1 : 0)
           << " sif=" << t.if_stack.size() << " sloop=" << t.loop_stack.size()
           << " sgosub=" << t.gosub.size() << "\n";
        for (const auto& f : t.if_stack)
            os << "if " << f.if_pc << " " << f.ifend_idx << " " << (f.taken ? 1 : 0) << "\n";
        for (const auto& l : t.loop_stack)
            os << "loop " << l.loop_pc << " " << l.remaining << " " << (l.has_src ? 1 : 0)
               << " " << l.src_ivar << " " << l.src_flat << " " << l.lc << " " << l.saved_lc << "\n";
        for (const auto& g : t.gosub) {
            os << "gosub " << g.iscr << " " << g.return_pc
               << " sif=" << g.saved_if.size() << " sloop=" << g.saved_loop.size()
               << " pflags=" << g.parameter_presence << "\n";
            if (g.params[0]) {
                os << "parr " << g.params.size() * g.params[0]->size() << "\n";
                for (const auto& block : g.params)
                    for (const auto& value : *block) wval(os, value);
            } else {
                os << "parr " << g.saved_parrays.size() << "\n";
                for (const auto& v : g.saved_parrays) wval(os, v);
            }
            for (const auto& f : g.saved_if)
                os << "gif " << f.if_pc << " " << f.ifend_idx << " " << (f.taken ? 1 : 0) << "\n";
            for (const auto& l : g.saved_loop)
                os << "gloop " << l.loop_pc << " " << l.remaining << " " << (l.has_src ? 1 : 0)
                   << " " << l.src_ivar << " " << l.src_flat << " " << l.lc << " " << l.saved_lc << "\n";
        }
    }
    os << "tend\n";
    // 演出层
    for (const auto& [id, l] : cg_layers_)
        os << "cg " << esc(id) << " file=" << esc(l.file) << " x=" << l.x << " y=" << l.y
           << " z=" << l.z << " a=" << l.alpha << " vis=" << (l.visible ? 1 : 0)
           << " mode=" << l.mode << " sx=" << l.sx << " sy=" << l.sy
           << " hf=" << (l.has_file ? 1 : 0)
           << " xf=" << int(l.x_fraction) << " yf=" << int(l.y_fraction)
           << " bx=" << l.scale_x << " by=" << l.scale_y << " reverse=" << l.reversed
           << " authored_x=" << l.authored_x << " cleared=" << l.cleared << "\n";
    for (const auto& [id, l] : snd_layers_)
        os << "snd " << esc(id) << " file=" << esc(l.file) << " ld=" << (l.loaded ? 1 : 0)
           << " pl=" << (l.playing ? 1 : 0) << " pa=" << (l.paused ? 1 : 0)
           << " loop=" << l.loop << " vol=" << l.volume << " fade=" << l.fade_ms
           << " cvol=" << l.chan_vol << "\n";
    os << "END\n";
    std::string data = os.str();
    write_file(path, Bytes(data.begin(), data.end()));
    return true;
}

// ---- 载入（解析 → pending_restore_; run() 入口或帧首 apply_pending_load 套用） ----
bool Vm::load_state_file(const std::string& path) {
    Bytes raw = read_file(path);
    std::string data(raw.begin(), raw.end());
    if (data.compare(0, 8, "YNXSAVE1") != 0) { last_error_ = "save: bad magic"; return false; }

    auto rd = std::make_unique<RestoreData>();
    Task* cur_task = nullptr;          // 当前解析任务（栈条目归属）
    GosubFrame* cur_gosub = nullptr;
    std::vector<Value>* cur_parr = nullptr;
    std::vector<std::string> lines;
    {
        size_t p = 0;
        while (p < data.size()) {
            size_t e = data.find('\n', p);
            if (e == std::string::npos) e = data.size();
            lines.push_back(data.substr(p, e - p));
            p = e + 1;
        }
    }
    auto getk = [](const std::string& line, const std::string& key) -> std::string {
        // 从 "a=1 b=2" 里取 key 的值（值到空格/行尾）
        std::string pat = key + "=";
        size_t p = 0;
        while (true) {
            size_t at = line.find(pat, p);
            if (at == std::string::npos) return "";
            // 必须是行首或空格后（防前缀误配）
            if (at == 0 || line[at - 1] == ' ') {
                size_t v0 = at + pat.size();
                size_t v1 = line.find(' ', v0);
                if (v1 == std::string::npos) v1 = line.size();
                return line.substr(v0, v1 - v0);
            }
            p = at + 1;
        }
    };
    for (const auto& line : lines) {
        if (line.empty()) continue;
        char c0 = line[0];
        if (line.compare(0, 5, "meta ") == 0) {
            rd->steps = std::strtoull(getk(line, "steps").c_str(), nullptr, 10);
            rd->frames = std::strtoull(getk(line, "frames").c_str(), nullptr, 10);
            rd->scenario = getk(line, "scenario") == "1";
            rd->restart = std::atoi(getk(line, "restart").c_str());
            rd->start_iscr = (uint32_t)std::strtoul(getk(line, "start_iscr").c_str(), nullptr, 10);
            rd->start_pc = std::strtoull(getk(line, "start_pc").c_str(), nullptr, 10);
            rd->sys_task = unesc(getk(line, "sys"));
            rd->text_wait = std::strtoll(getk(line, "text_wait").c_str(), nullptr, 10);
            rd->tsets = std::strtoull(getk(line, "tsets").c_str(), nullptr, 10);
        } else if (c0 == 'v' && line.compare(0, 2, "v ") == 0) {
            // v <ivar> <live1> <count> nd=<非默认数>
            std::istringstream is(line.substr(2));
            uint32_t ivar = 0; int64_t lv = 1; size_t count = 0;
            is >> ivar >> lv >> count;
            std::vector<Value> elems(count);   // 默认 None（与 resize 默认构造等价）
            rd->store.push_back({(uint16_t)ivar, std::move(elems)});
            rd->live1.push_back({(uint16_t)ivar, lv});
            cur_parr = &rd->store.back().second;
        } else if (line.compare(0, 4, "val ") == 0) {
            if (cur_parr) {
                // 稀疏: val <idx> t=...（带下标; 旧格式无下标=顺序追加兜底）
                std::istringstream is(line.substr(4));
                size_t idx = 0;
                is >> idx;
                std::string rest;
                std::getline(is, rest);
                if (idx >= cur_parr->size()) cur_parr->resize(idx + 1);
                (*cur_parr)[idx] = rval(rest);
            }
        } else if (line.compare(0, 5, "vrun ") == 0) {
            if (cur_parr) {
                std::istringstream is(line.substr(5));
                size_t idx = 0, run = 0;
                is >> idx >> run;
                std::string rest;
                std::getline(is, rest);
                Value v = rval(rest);
                if (idx + run > cur_parr->size()) cur_parr->resize(idx + run);
                for (size_t q = 0; q < run; ++q) (*cur_parr)[idx + q] = v;
            }
        } else if (line == "vend") {
            cur_parr = nullptr;
        } else if (line.compare(0, 5, "task ") == 0) {
            std::string id = unesc(line.substr(5, line.find(' ', 5) - 5));
            Task t;
            t.id = id;
            t.iscr = (uint32_t)std::strtoul(getk(line, "iscr").c_str(), nullptr, 10);
            t.pc = std::strtoull(getk(line, "pc").c_str(), nullptr, 10);
            t.enabled = getk(line, "en") == "1";
            t.z = std::strtoll(getk(line, "z").c_str(), nullptr, 10);
            t.sleep_frames = std::strtoll(getk(line, "sleep").c_str(), nullptr, 10);
            t.sleep_ms = std::strtoll(getk(line, "sleepms").c_str(), nullptr, 10);
            t.wait_input = getk(line, "wi") == "1";
            t.dialogue_read = getk(line, "dialogue_read") == "1";
            t.ended = getk(line, "ended") == "1";
            rd->tasks.push_back({id, std::move(t)});
            cur_task = &rd->tasks.back().second;
            cur_gosub = nullptr;
            cur_parr = nullptr;
        } else if (line.compare(0, 3, "if ") == 0 && cur_task) {
            std::istringstream is(line.substr(3));
            IfFrame f;
            is >> f.if_pc >> f.ifend_idx;
            int tk = 0; is >> tk; f.taken = tk == 1;
            cur_task->if_stack.push_back(f);
        } else if (line.compare(0, 5, "loop ") == 0 && cur_task) {
            std::istringstream is(line.substr(5));
            LoopFrame l;
            int hs = 0;
            is >> l.loop_pc >> l.remaining >> hs >> l.src_ivar >> l.src_flat >> l.lc >> l.saved_lc;
            l.has_src = hs != 0;
            cur_task->loop_stack.push_back(l);
        } else if (line.compare(0, 6, "gosub ") == 0 && cur_task) {
            GosubFrame g;
            std::istringstream is(line.substr(6));
            is >> g.iscr >> g.return_pc;
            g.parameter_presence = uint32_t(std::strtoul(getk(line, "pflags").c_str(), nullptr, 10)) & 0x1FFFEu;
            cur_task->gosub.push_back(std::move(g));
            cur_gosub = &cur_task->gosub.back();
            cur_parr = nullptr;
        } else if (line.compare(0, 5, "parr ") == 0 && cur_gosub) {
            // 元素个数由行文给出; 收集到临时容器
            size_t n = std::strtoull(line.substr(5).c_str(), nullptr, 10);
            cur_gosub->saved_parrays.reserve(n);
            cur_parr = &cur_gosub->saved_parrays;
        } else if (line.compare(0, 4, "gif ") == 0 && cur_gosub) {
            std::istringstream is(line.substr(4));
            IfFrame f;
            is >> f.if_pc >> f.ifend_idx;
            int tk = 0; is >> tk; f.taken = tk == 1;
            cur_gosub->saved_if.push_back(f);
        } else if (line.compare(0, 6, "gloop ") == 0 && cur_gosub) {
            std::istringstream is(line.substr(6));
            LoopFrame l;
            int hs = 0;
            is >> l.loop_pc >> l.remaining >> hs >> l.src_ivar >> l.src_flat >> l.lc >> l.saved_lc;
            l.has_src = hs != 0;
            cur_gosub->saved_loop.push_back(l);
        } else if (line.compare(0, 3, "cg ") == 0) {
            std::istringstream is(line.substr(3));
            std::string id;
            is >> id;
            CgLayer l;
            l.id = unesc(id);
            l.file = unesc(getk(line, "file"));
            l.x = std::strtoll(getk(line, "x").c_str(), nullptr, 10);
            l.y = std::strtoll(getk(line, "y").c_str(), nullptr, 10);
            l.x_fraction = int8_t(std::strtoll(getk(line, "xf").c_str(), nullptr, 10) % 100);
            l.y_fraction = int8_t(std::strtoll(getk(line, "yf").c_str(), nullptr, 10) % 100);
            const auto bx = getk(line, "bx"), by = getk(line, "by");
            l.reversed = getk(line, "reverse") == "1";
            l.cleared = getk(line, "cleared") == "1";
            const auto authored_x = getk(line, "authored_x");
            l.authored_x = authored_x.empty() ? (l.x != 0 || l.x_fraction != 0) : authored_x == "1";
            if (!bx.empty()) l.scale_x = std::strtoll(bx.c_str(), nullptr, 10);
            if (!by.empty()) l.scale_y = std::strtoll(by.c_str(), nullptr, 10);
            l.z = std::strtoll(getk(line, "z").c_str(), nullptr, 10);
            l.alpha = std::strtoll(getk(line, "a").c_str(), nullptr, 10);
            l.visible = getk(line, "vis") == "1";
            l.mode = std::strtoll(getk(line, "mode").c_str(), nullptr, 10);
            l.sx = std::strtoll(getk(line, "sx").c_str(), nullptr, 10);
            l.sy = std::strtoll(getk(line, "sy").c_str(), nullptr, 10);
            l.has_file = getk(line, "hf") == "1";
            rd->cgs.push_back({l.id, l});
        } else if (line.compare(0, 4, "snd ") == 0) {
            std::istringstream is(line.substr(4));
            std::string id;
            is >> id;
            SoundLayer l;
            l.id = unesc(id);
            l.file = unesc(getk(line, "file"));
            l.loaded = getk(line, "ld") == "1";
            l.playing = getk(line, "pl") == "1";
            l.paused = getk(line, "pa") == "1";
            l.loop = std::strtoll(getk(line, "loop").c_str(), nullptr, 10);
            l.volume = std::strtoll(getk(line, "vol").c_str(), nullptr, 10);
            l.fade_ms = std::strtoll(getk(line, "fade").c_str(), nullptr, 10);
            l.chan_vol = std::strtoll(getk(line, "cvol").c_str(), nullptr, 10);
            rd->snds.push_back({l.id, l});
        } else if (line == "END") {
            break;
        }
    }
    // live1 已在 v 行全值携带（哨兵约定见 VarTable::live1 注记）
    pending_restore_ = std::move(rd);
    return true;
}

Vm::~Vm() {}   // RestoreData 完整类型在此 TU

// ---- 套用恢复（run() 入口 / 帧首 apply_pending_load 共用） ----
void Vm::apply_pending_load() {
    if (pending_load_) {             // 游戏内 LOAD 命令挂起 → 此刻解析
        pending_load_ = false;
        load_state_file(pending_load_path_);
    }
    if (!pending_restore_) return;
    auto& rd = *pending_restore_;
    steps_ = rd.steps;
    frames_ = rd.frames;
    scenario_started_ = rd.scenario;
    restart_count_ = rd.restart;
    start_iscr_ = rd.start_iscr;
    start_pc_ = rd.start_pc;
    system_task_id_ = rd.sys_task;
    text_wait_ms_ = rd.text_wait;
    {
        std::map<uint16_t, std::vector<Value>> store;
        for (auto& [ivar, elems] : rd.store) store[(uint16_t)ivar] = std::move(elems);
        std::map<uint16_t, int64_t> live1;
        for (auto& [ivar, n] : rd.live1) live1[(uint16_t)ivar] = n;
        vars_.restore_runtime(store, live1, rd.tsets);
        parameter_presence_ = 0;
        if (slots_.pflg != 0xFFFF) {
            for (int index = 1; index <= 16; ++index) {
                const auto* flag = vars_.value_at(slots_.pflg, index);
                if (flag && flag->as_int()) parameter_presence_ |= 1u << index;
            }
        }
    }
    tasks_.clear();
    task_order_.clear();
    for (auto& [id, t] : rd.tasks) {
        task_order_.push_back(id);
        tasks_[id] = std::move(t);   // gosub/if/loop 栈已随 Task 恢复
    }
    cg_layers_.clear();
    for (auto& [id, l] : rd.cgs) cg_layers_[id] = l;
    snd_layers_.clear();
    for (auto& [id, l] : rd.snds) snd_layers_[id] = l;
    pending_restore_.reset();
    // 演出层恢复后 shell 侧重建: CG 层重放 on_cg_load（VFS→纹理→set_layer）、
    // 声音层重放 on_sound（VFS→mixer, playing 层重新 play）
    if (display_) {
        for (auto& [id, l] : cg_layers_)
            if (l.visible && !l.file.empty()) display_->on_cg_load(id, l.file);
        for (auto& [id, l] : snd_layers_)
            if (l.loaded && !l.file.empty())
                display_->on_sound(id, l.file, l.playing ? 1 : 0, l.loop, l.volume, l.fade_ms);
    }
}

} // namespace ynx::vm
