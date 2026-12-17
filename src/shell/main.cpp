#include <cctype>
#include <cstdlib>
// main.cpp — yuris-nx PC 壳（解析层阶段）
// 模式:
//   ynx --root <game_dir> --config <config.json>            信息模式: 卷统计 + YSCM 命令表 + 待命主循环
//   ynx --root ... --config ... --selfcheck                 解析层 roundtrip 逐字节自检（JSON 汇总）
//   ynx --root ... --config ... --disasm <out.txt>          全部 YSTB 反汇编（docs/disasm-format.md 规范）
//   ynx --disasm-file <f.ybn> --key <hex> [--plain]         单文件反汇编（fixture 对拍）
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/util.hpp"
#include "../core/config.hpp"
#include "../core/ypf/ypf.hpp"
#include "../core/ystb/ystb.hpp"
#include "../core/ystb/meta.hpp"
#include "../core/vm/vm.hpp"
#include "../core/vfs.hpp"
#include "../core/gfx/gfx.hpp"
#include "../core/audio/audio.hpp"
#include "cp932_table.hpp"
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#ifdef __SWITCH__
#include <switch.h>   // fill33: libnx 原生手柄/触摸兜底（SDL Switch 手柄后端不可靠）
#endif
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

#ifdef _WIN32
#include <windows.h>
#endif


using namespace ynx;

#include "forensics.hpp"   // 堆取证/env 开关（迁出 main.cpp, 上级裁定 2026-11-21）

struct VolumeFile {
    std::string name;
    ypf::Archive arc;
    Bytes raw;
};

// ---- 真实输入桥（填充#4）: SDL 事件 → ※1 协议（按下=正帧递增/释放=负帧递减/跨零=边沿） ----
// 替换 FakeInputProvider（headless 仍用假输入）。键盘快进: Space/Enter=点击, Ctrl 按住=每帧正递增。
// fill14: SDL keysym → Windows VK（与新播种的 _CODE_* 表一致；原版只有这些键被脚本 KEY.SET 使用，
// 未定义键不发明——见表 docs/vm-semantics.md「原版键位表」）。
static int vk_of_sym(SDL_Keycode s) {
    if (s >= SDLK_a && s <= SDLK_z) return 'A' + int(s - SDLK_a);
    if (s >= SDLK_0 && s <= SDLK_9) return '0' + int(s - SDLK_0);
    if (s >= SDLK_F1 && s <= SDLK_F12) return 112 + int(s - SDLK_F1);
    switch (s) {
        case SDLK_BACKSPACE: return 8;
        case SDLK_TAB: return 9;
        case SDLK_RETURN: case SDLK_KP_ENTER: return 13;
        case SDLK_LSHIFT: case SDLK_RSHIFT: return 16;
        case SDLK_LCTRL: case SDLK_RCTRL: return 17;
        case SDLK_LALT: case SDLK_RALT: return 18;
        case SDLK_ESCAPE: return 27;
        case SDLK_SPACE: return 32;
        case SDLK_PAGEUP: return 33;
        case SDLK_PAGEDOWN: return 34;
        case SDLK_END: return 35;
        case SDLK_HOME: return 36;
        case SDLK_LEFT: return 37;
        case SDLK_UP: return 38;
        case SDLK_RIGHT: return 39;
        case SDLK_DOWN: return 40;
        case SDLK_INSERT: return 45;
        case SDLK_DELETE: return 46;
        case SDLK_KP_0: return 96;
        default: return -1;
    }
}
class SdlInputProvider : public vm::InputProvider {
public:
    uint64_t autoclick_ms = 0;
    uint32_t autoclick_delay_ms = 0;   // 首次点击前静默（fill9: 避免扰动开篇演出）
    uint64_t key_adv_ms = 0;           // 键盘专用自动推进（fill13 验收: 只发 Space，不发鼠标键）
    uint64_t autoclick_frames = 0;     // fill21: 帧号驱动的确定性推进（每 N 帧一次）
    uint64_t pageup_at = 0;            // 无人值守 backlog 呼出（fill11 验收: 该帧合成 PageUp）
    size_t pageup_after_lines = 0;     // fill13: backlog 里累计 ≥N 行时自动呼出（比定帧稳）
    bool pageup_fired = false;         // 只触发一次（避免关窗后每帧重开）
    // fill14: 原版键表采样——SDL 键 → VK 码（与 VM 播种的 _CODE_* 一致），※1 计数写 _INP
    std::map<int, int64_t> key_cnt;    // VK → ※1 计数
    std::set<int> key_down;            // 物理按住的 VK
    std::map<int, uint32_t> key_synth; // 合成按键（验收旋钮 YURIS_KEY_AT）：VK → 剩余帧
    std::vector<std::tuple<uint64_t,int,uint32_t>> key_at;   // (帧, VK, 保持帧)
    // fill14: 定帧定点点按（验收：打开菜单/点槽位）；先悬停一拍再按下（同 fill11 两拍制）
    std::vector<std::tuple<uint64_t,int,int>> click_at;      // (帧, x, y)
    bool click_armed = false;
    int click_px = 0, click_py = 0;
    uint64_t rclick_at = 0;   // fill29: 定帧合成右键（游戏内菜单/隐藏文本框）
    // fill16: 模式条件触发（等目标画面出现后再点/按键，避开 boot 时序漂移）
    struct UntilClick { std::string mode; int x = 0, y = 0; uint64_t period = 120, next = 0;
                        bool hovered = false, done = false; };
    struct UntilKey   { std::string mode; int vk = 0; uint64_t period = 60, next = 0;
                        bool done = false; };
    struct InModeClick { std::string mode; int x = 0, y = 0; uint64_t period = 120, next = 0;
                         int left = 1; bool hovered = false; };
    std::vector<UntilClick> click_until;
    std::vector<UntilKey> key_until;
    std::vector<InModeClick> click_in_mode;
    std::function<std::pair<int,int>()> live_rect;   // 当前按钮矩形（shell 读 VM 变量提供）          // 无人值守验收: 定时合成点击
    std::function<std::string()> mode_get;           // 当前屏幕名（1046 空则读 1047, fill13）
    std::function<std::string()> active_menu;
    int screen_width = 1280;
    int screen_height = 720;
    std::function<std::vector<std::pair<int, gfx::SrcRect>>()> history_buttons;
    // fill37: [click] 诊断（YURIS_CLICK_LOG=1）——读 VM 变量反查指针下按钮与门控位
    std::function<int64_t(int,int)> var_i;
    std::function<std::string(int,int)> var_s;
    // fill40/T64: 焦点候选的"可悬停"判据——按钮层存活/层坐标（renderer 为空时不设，
    // headless 退化为"1216 名 + 矩形在屏"）。
    std::function<bool(const std::string&)> slot_layer_alive;
    std::function<bool(const std::string&, int64_t&, int64_t&, int64_t&, int64_t&)> slot_layer_rect;
    std::function<void()> focus_prepare;   // 每次焦点移动前重建 name→层索引（避免 1384×全层扫描）
    bool focus_log_ = false;            // fill40: YURIS_FOCUS_LOG=1（nx_input focuslog 1）
    uint64_t poll_ns_total_ = 0;        // fill40/A3: poll 累计耗时
    bool pause_opening_clock = false;
    uint32_t previous_clock_sample = 0;
    uint32_t opening_clock_offset = 0;
    // fill37: PC headless 对照用——只走合成输入，忽略宿主真实手柄/键盘/鼠标事件
    bool synthetic_only = false;
    bool quit_requested = false;
    // fill20: 手柄/触摸 → 规范化输入（Switch 必需；PC 下同路径可用）
    SDL_GameController* ctrl_ = nullptr;
    bool ctrl_init_done_ = false;
    bool skip_down_ = false;
    // fill33: 输入诊断/热插拔（[input] 行进 run.log；Switch 上 cerr 已重定向）
    bool input_scan_announced_ = false;
    std::string last_scan_summary_;
    bool pointer_set_ = false;
    uint64_t pointer_frame_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
#ifdef __SWITCH__
    PadState pad_{};
    bool pad_ready_ = false;
    bool pad_connected_ = false;
    bool touch_prev_ = false;
#ifdef YNX_MAID_READABLE
    unsigned peak_contacts = 0;
    bool touch_skip = false, pad_skip = false;
    int shortcut_ticks = 0;
    int64_t shortcut_x = 0, shortcut_y = 0;
    void queue_shortcut(const std::string& action) {
        if (!focus_prepare || !slot_layer_rect) return;
        focus_prepare();
        int64_t x,y,w,h;
        if (!slot_layer_rect("ES.GAMEMAIN.BTN."+action+"=0=",x,y,w,h)) {
            if (click_log_) input_log("unavailable "+action);
            return;
        }
        // These are VM layer coordinates, before the replay icon's visual offset.
        shortcut_x = x + (action=="VOICE" ? 23 : 35);
        shortcut_y = y + (action=="VOICE" ? 17 : 40);
        shortcut_ticks = 6;
        if (click_log_) input_log("shortcut "+action+" "+std::to_string(shortcut_x)+","+std::to_string(shortcut_y));
    }
#endif
#endif
    static void input_log(const std::string& s) {
        std::cerr << "[input] " << s << "\n" << std::flush;
    }
    // fill33: 首次 poll + 无手柄时每 60 帧重扫；热插拔事件也走这里。
    // 记录 SDL 侧数量/名称与 libnx pad 连接态，区分"没检测到设备/检测到但没事件"。
    void scan_controllers(bool announce) {
        if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER)) SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
        int n = SDL_NumJoysticks();
        if (!ctrl_) {
            for (int i = 0; i < n; ++i) {
                if (!SDL_IsGameController(i)) continue;
                ctrl_ = SDL_GameControllerOpen(i);
                if (ctrl_) break;
            }
        }
        if (announce || !input_scan_announced_) {
            const char* nm = ctrl_ ? SDL_GameControllerName(ctrl_) : nullptr;
            std::string line = "controllers=" + std::to_string(n) +
                               " name=" + (nm ? nm : "-");
#ifdef __SWITCH__
            line += " libnx=" + std::to_string(pad_connected_ ? 1 : 0);
#endif
            // 同一个 summary 只记一次（Ryujinx/SDL 会为 8 个 HID pad 连续发 ADDED）
            if (!input_scan_announced_ || line != last_scan_summary_) {
                input_log(line);
                last_scan_summary_ = line;
            }
            input_scan_announced_ = true;
        }
    }
    // fill39/T61: 按钮焦点吸附。fill40/T64: 候选判据从"TASK.MAIN 点击门"改为
    // "可见/可悬停"——1216 名非空 + 矩形在屏 + 按钮层 bt_alive。对话期工具栏多数
    // 槽 1219/1220=0（fill29/34 [bt] 实测 0/1/1、0/0/1），旧门只剩 2 键可选。
    // 槽矩形宽高为 0 时用按钮层坐标 + 32×32 派生（兼容 1237/1238=0）。
    // 当前指针所在矩形排除（连发时继续跳到下一个）。无候选返回 false → 固定步进。
    int place_slot_rect(int s, const std::string& nm, int64_t& x0, int64_t& y0,
                        int64_t& w, int64_t& h) {
        int64_t g = var_i(1281, s);
        x0 = var_i(1304, int(g)) + var_i(1288, s) + var_i(1230, s);
        y0 = var_i(1305, int(g)) + var_i(1289, s) + var_i(1231, s);
        w = var_i(1237, s); h = var_i(1238, s);
#ifdef YNX_MAID_READABLE
        if (nm.rfind("ES.GAMEMAIN.BTN.VOICE=",0)==0) y0-=52;
#endif
        if (w > 0 && h > 0) return 1;
        if (!slot_layer_rect) return 0;
        int64_t lx = 0, ly = 0, lw = 0, lh = 0;
        if (!slot_layer_rect(nm, lx, ly, lw, lh) || lw <= 0 || lh <= 0) return 0;
        x0 = lx; y0 = ly; w = lw; h = lh;
#ifdef YNX_MAID_READABLE
        if (nm.rfind("ES.GAMEMAIN.BTN.VOICE=",0)==0) y0-=52;
#endif
        return 1;
    }
    int focus_slot_rect(int s, int64_t& x0, int64_t& y0, int64_t& w, int64_t& h) {
        if (!var_i || !var_s) return 0;
        std::string nm = var_s(1216, s);
        if (nm.empty()) return 0;
        if (!place_slot_rect(s, nm, x0, y0, w, h)) return 0;
        if (w < 8 || h < 8) return 0;   // 排除 ERASE 等 1×1 热区
        if (x0 >= screen_width || y0 >= screen_height || x0 + w <= 0 || y0 + h <= 0) return 0;
        // fill40/T64: 只要求按钮层可见/可悬停，不再套点击门。
        if (slot_layer_alive && !slot_layer_alive(nm)) return 0;
        return 1;
    }
    void log_focus_all(uint64_t frame, int dir, int best) {
        if (!var_i || !var_s) return;
        for (int s = 1; s <= 1384; ++s) {
            std::string nm = var_s(1216, s);
            if (nm.empty()) continue;
            int64_t x0 = 0, y0 = 0, w = 0, h = 0;
            int cand = focus_slot_rect(s, x0, y0, w, h);
            int alive = slot_layer_alive ? (slot_layer_alive(nm) ? 1 : 0) : -1;
            std::cerr << "[focusslot] f=" << frame << " dir=" << dpad_name(dir)
                      << " s=" << s << " name=" << nm
                      << " rect=" << x0 << "," << y0 << "," << w << "," << h
                      << " gates=" << var_i(1219, s) << "/" << var_i(1220, s) << "/"
                      << var_i(1221, s) << "/" << var_i(1222, s) << "/" << var_i(1248, s)
                      << " layer=" << alive << " cand=" << cand
                      << (s == best ? " SEL" : "") << "\n";
        }
        std::cerr << std::flush;
    }
    bool focus_move(int dir, uint64_t frame) {
        if (!var_i || !var_s) return false;
        if (focus_prepare) focus_prepare();
        int cur = -1;
        for (int s = 1; s <= 1384; ++s) {
            int64_t x0, y0, w, h;
            if (!focus_slot_rect(s, x0, y0, w, h)) continue;
            if (mx_ >= x0 && mx_ < x0 + w && my_ >= y0 && my_ < y0 + h) { cur = s; break; }
        }
        int best = -1;
        int64_t bx = 0, by = 0;
        double best_score = 1e18;
        for (int s = 1; s <= 1384; ++s) {
            if (s == cur) continue;
            int64_t x0, y0, w, h;
            if (!focus_slot_rect(s, x0, y0, w, h)) continue;
            int64_t cx = x0 + w / 2, cy = y0 + h / 2;
            int64_t dx = cx - mx_, dy = cy - my_;
            int64_t primary = 0, secondary = 0;
            switch (dir) {
                case 0: primary = -dy; secondary = std::llabs(dx); break;   // Up
                case 1: primary = dy;  secondary = std::llabs(dx); break;    // Down
                case 2: primary = -dx; secondary = std::llabs(dy); break;    // Left
                default: primary = dx; secondary = std::llabs(dy); break;    // Right
            }
            if (primary <= 8) continue;
            double score = double(primary) + 2.0 * double(secondary);
            if (score < best_score) { best_score = score; best = s; bx = cx; by = cy; }
        }
        last_focus_slot_ = best;
        if (best < 0) return false;
        mx_ = int(std::clamp<int64_t>(bx, 0, screen_width - 1));
        my_ = int(std::clamp<int64_t>(by, 0, screen_height - 1));
        last_pointer_move_ = frame;
        if (click_log_ || focus_log_) {
            int64_t x0, y0, w, h;
            focus_slot_rect(best, x0, y0, w, h);
            std::cerr << "[focus] f=" << frame << " dir=" << dpad_name(dir)
                      << " slot=" << best << " name=" << var_s(1216, best)
                      << " rect=" << x0 << "," << y0 << "," << w << "," << h
                      << " pointer=" << mx_ << "," << my_ << "\n" << std::flush;
        }
        return true;
    }
    bool focus_menu_buttons(const std::string& menu, int dir, uint64_t frame) {
        if (!var_i || !var_s) return false;
#ifdef YNX_MAID_READABLE
        if (menu=="ES.QSAVE" || menu=="ES.QLOAD" || menu=="ES.QLOADCONF") {
            // Original yes/no row. Focus can be initialized before the VM registers slots.
            const bool yes = dir==4 || dir==2 || (dir!=3 && mx_ < screen_width/2);
            mx_ = yes ? 805 : 1115;
            my_ = 578;
            focus_bounds = {mx_-137,548,274,60};
            last_pointer_move_ = frame;
            return true;
        }
#endif
        const bool grid = menu == "ES.SAVE" || menu == "ES.LOAD";
        const std::string prefix = menu + ".BTN.";
        int selected = -1;
        int64_t best = INT64_MAX;
        gfx::SrcRect bounds;
        auto consider = [&](int slot, bool first_grid_slot, int64_t x, int64_t y, int64_t w, int64_t h) {
            if (w < 8 || h < 8 || x < 0 || y < 0 || x + w > screen_width || y + h > screen_height) return;
            const int64_t dx = x + w / 2 - mx_, dy = y + h / 2 - my_;
            int64_t score;
            if (last_focus_slot_ < 0 && dir == 4 && grid) {
                score = first_grid_slot ? y * screen_width + x : int64_t(screen_width) * screen_height;
            } else if (dir == 4 || last_focus_slot_ < 0) {
                score = dx * dx + dy * dy;
            } else {
                const bool vertical = dir < 2;
                const int64_t distance = dir == 0 ? -dy : dir == 1 ? dy : dir == 2 ? -dx : dx;
                if (slot == last_focus_slot_ || distance <= 8) return;
                const int64_t cross = std::llabs(vertical ? dx : dy);
                const int64_t band = vertical ? w / 2 : h / 2;
                score = (cross > band ? 10000 : 0) + distance + 2 * cross;
            }
            if (score >= best) return;
            best = score;
            selected = slot;
            bounds = {int(x), int(y), int(w), int(h)};
        };
        const int64_t registered = var_i(1384, -1);
        const int64_t last_slot = registered > 0 ? std::min<int64_t>(registered, 1384) : 1384;
        for (int slot = 1; slot <= last_slot; ++slot) {
            const auto name = var_s(1216, slot);
            if (name.rfind(prefix, 0) != 0) continue;
            if (menu != "ES.GAMEMAIN" && (!var_i(1219, slot) || !var_i(1220, slot)))
                continue;
            if (menu == "ES.GAMEMAIN" && (name.rfind(prefix + "ERASE", 0) == 0 ||
                                         name.rfind(prefix + "LOUPE", 0) == 0))
                continue;
            int64_t x, y, w, h;
            if (place_slot_rect(slot, name, x, y, w, h))
                consider(slot, name.rfind(prefix + "PLATE=", 0) == 0, x, y, w, h);
        }
        if (menu == "ES.LOG" && history_buttons)
            for (const auto& [slot, rect] : history_buttons())
                consider(slot, false, rect.x, rect.y, rect.w, rect.h);
        if (selected < 0) return last_focus_slot_ >= 0;
        mx_ = bounds.x + bounds.w / 2;
        my_ = bounds.y + bounds.h / 2;
        if (selected != last_focus_slot_) last_pointer_move_ = frame;
        last_focus_slot_ = selected;
        focus_bounds = bounds;
        if (focus_log_ || click_log_)
            input_log("menu focus f=" + std::to_string(frame) + " " +
                      (selected >= 2000 ? (selected >= 2100 ? "ES.LOG.JUMP" : "ES.LOG.VOICE")
                                        : var_s(1216, selected)));
        return true;
    }
    void refresh_menu_focus(uint64_t frame) {
        const auto menu = active_menu ? active_menu() : std::string();
        if (menu == focused_menu_) return;
        focused_menu_ = menu;
        last_focus_slot_ = -1;
        focus_bounds = {};
        pending_click_name_.clear();
#ifdef YNX_MAID_READABLE
        if (menu=="ES.QSAVE" || menu=="ES.QLOAD" || menu=="ES.QLOADCONF") {
            controller_mode_ = true;
            focus_menu_buttons(menu,4,frame);
            return;
        }
#endif
        if (menu == "ES.TITLE" && controller_mode_) {
            focus_title(4, frame);
        } else if (controller_mode_ && (menu == "ES.SAVE" || menu == "ES.LOAD" ||
                                 menu == "ES.SAVECONF" || menu == "ES.LOADCONF" || menu == "ES.LOGJUMPCONF"))
            focus_menu_buttons(menu, 4, frame);
    }
    bool in_title_menu() const {
        return active_menu && active_menu() == "ES.TITLE";
    }
    bool focus_title(int dir, uint64_t frame) {
        if (!var_i || !var_s) return false;
        struct Button { int slot; int64_t x, y, w, h; };
        std::vector<Button> buttons;
        const int64_t registered = var_i(1384, -1);
        const int64_t last_slot = registered > 0 ? std::min<int64_t>(registered, 1384) : 1384;
        for (int slot = 1; slot <= last_slot; ++slot) {
            const auto name = var_s(1216, slot);
            if (name.rfind("ES.TITLE.BTN.", 0) != 0 ||
                name.rfind("ES.TITLE.BTN.WEB", 0) == 0 ||
                !var_i(1219, slot) || !var_i(1220, slot)) continue;
            Button b{slot, 0, 0, 0, 0};
            if (place_slot_rect(slot, name, b.x, b.y, b.w, b.h) &&
                b.w >= 8 && b.h >= 8 && b.x >= 0 && b.y >= 0 &&
                b.x + b.w <= screen_width && b.y + b.h <= screen_height) buttons.push_back(b);
        }
        if (buttons.empty()) return false;
        std::stable_sort(buttons.begin(), buttons.end(),
                         [](const Button& a, const Button& b) { return a.y < b.y; });
        auto current = std::find_if(buttons.begin(), buttons.end(), [this](const Button& b) {
            return mx_ >= b.x && mx_ < b.x + b.w && my_ >= b.y && my_ < b.y + b.h;
        });
        size_t index = 0;
        if (current != buttons.end()) {
            index = size_t(current - buttons.begin());
            if (dir < 2)
                index = (index + (dir == 0 ? buttons.size() - 1 : 1)) % buttons.size();
        }
        const auto& b = buttons[index];
        mx_ = int(b.x + b.w / 2);
        my_ = int(b.y + b.h / 2);
        const bool changed = last_focus_slot_ != b.slot;
        if (changed) last_pointer_move_ = frame;
        last_focus_slot_ = b.slot;
        focus_bounds = {int(b.x), int(b.y), int(b.w), int(b.h)};
        if (changed && (focus_log_ || click_log_))
            input_log("title focus f=" + std::to_string(frame) + " " + var_s(1216, b.slot));
        return true;
    }
    // fill34: 方向键=指针；fill39: 优先按钮焦点吸附，无候选退回固定步进。
    static const char* dpad_name(int i) {
        static const char* n[4] = {"Up", "Down", "Left", "Right"};
        return n[i & 3];
    }
    void dpad_move(int i, uint64_t frame, bool repeat) {
        controller_mode_ = true;
        refresh_menu_focus(frame);
        const bool title = in_title_menu();
        const bool scoped = !focused_menu_.empty();
        bool focused = title ? focus_title(i, frame) :
                         scoped ? focus_menu_buttons(focused_menu_, i, frame) : focus_move(i, frame);
        if (focus_log_ && !title && !scoped) log_focus_all(frame, i, focused ? last_focus_slot_ : -1);
        if (!focused) {
            switch (i) {
                case 0: my_ = std::max(0, my_ - dpad_step_y_); break;
                case 1: my_ = std::min(screen_height - 1, my_ + dpad_step_y_); break;
                case 2: mx_ = std::max(0, mx_ - dpad_step_x_); break;
                default: mx_ = std::min(screen_width - 1, mx_ + dpad_step_x_); break;
            }
            last_pointer_move_ = frame;
        }
        if (click_log_ || focus_log_)
            input_log(std::string("pad ") + dpad_name(i) + (repeat ? " repeat f=" : " down f=") +
                      std::to_string(frame) + " mouse=" + std::to_string(mx_) + "," +
                      std::to_string(my_) + (focused ? " focus=1" : " focus=0"));
    }
    void set_dpad(int i, bool down, uint64_t frame) {
        if (down && !dpad_held_[i]) {
            dpad_held_[i] = true;
            dpad_move(i, frame, false);
            dpad_next_[i] = frame + uint64_t(dpad_step_frames());
        } else if (!down && dpad_held_[i]) {
            dpad_held_[i] = false;
            dpad_next_[i] = 0;
        }
    }
    void repeat_dpad(uint64_t frame) {
        for (int i = 0; i < 4; ++i) {
            if (!dpad_held_[i]) continue;
            if (frame >= dpad_next_[i]) {
                dpad_move(i, frame, true);
                dpad_next_[i] = frame + uint64_t(dpad_step_frames());
            }
        }
    }
    uint64_t click_hover_frames() const {
        return hover_frames_ == 2 && focus_bounds.w > 0 && frame_ms_est_ >= 65.0
            ? 1 : uint64_t(hover_frames_);
    }
    void trigger_pad_click(const char* name, uint64_t frame) {
        // fill35: 标题所有按钮统一走"鼠标点击 + Enter 脉冲"（yssd 去异常后 LOAD/
        // CONFIG 不再因 throw 崩）。游戏内/CSEL 仍用纯鼠标（推进/OK，避免双推进）。
        bool enter = in_title_menu() || focused_menu_ == "ES.SAVE" ||
                     focused_menu_ == "ES.LOAD" || focused_menu_ == "ES.SAVECONF" ||
                     focused_menu_ == "ES.LOADCONF" || focused_menu_ == "ES.LOG" ||
                     focused_menu_ == "ES.LOGJUMPCONF" ||
                     (focused_menu_ == "ES.GAMEMAIN" && focus_bounds.w > 0);
        if (enter) {
            click_enter_suppress_ = 0;
            key_synth[13] = 2;
            pad_enter_left_ = 2;
        } else {
            click_enter_suppress_ = 4;   // 抑制 auto_phase 的 Enter/244
        }
        // fill37: 有效按下 2 帧（本帧末 -- 后 auto_left_ 2→1，下一帧 1→0）。
        // fill35 的 2 在低帧率/任务顺序下只产生 1 帧 _MOUSE_L==1，标题按钮会漏点。
        auto_phase_ = true; auto_left_ = 3;
        next_pad_click_frame_ = frame + 3; // Two pressed samples, then one released sample.
        if (click_log_ || focus_log_)
            input_log(std::string("pad ") + name + " down f=" + std::to_string(frame) +
                      " mouse=" + std::to_string(mx_) + "," + std::to_string(my_) +
                      (enter ? " enter=1" : " enter=0"));
    }
    void request_pad_click(const char* name, uint64_t frame) {
        controller_mode_ = true;
        if (click_log_ && !confirm_time) confirm_time = SDL_GetTicks();
        refresh_menu_focus(frame);
        if (frame < next_pad_click_frame_) {
            // Coalesce repeat presses without extending the active mouse pulse.
            // A second event on the original frame may be the same physical press.
            if (frame + 3 != next_pad_click_frame_ && focused_menu_ == "ES.GAMEMAIN" &&
                focus_bounds.w == 0) pending_click_name_ = name;
            return;
        }
        if (in_title_menu()) focus_title(4, frame);
        if (!pending_click_name_.empty()) pending_click_name_.clear();
        if (frame - last_pointer_move_ < click_hover_frames()) {
            pending_click_name_ = name;
        } else {
            trigger_pad_click(name, frame);
        }
    }
    // fill37: [click] 诊断——A/B 按下/释放帧逐字段打印，PC/Switch 用同一格式对照。
    // slot 反查：与 es.BT.MOUSECHECK (0:2360-2363) 同款矩形公式
    //   x0=1304[1281[s]]+1288[s]+1230[s], y0=1305[1281[s]]+1289[s]+1231[s], w/h=1237/1238[s]
    // 在 1..1384 活槽内找包含指针的第一行；gates 读该槽 1219/1220/1221/1222/1248/1302。
    void log_click_diag(uint64_t frame, bool l, bool r, const std::string& ev,
                        const vm::InputState& io) {
        std::string mode = mode_get ? mode_get() : std::string();
        int hit = -1;
        int64_t rx = 0, ry = 0, rw = 0, rh = 0;
        int64_t g1219 = 0, g1220 = 0, g1221 = 0, g1222 = 0, g1248 = 0, g1302 = 0;
        int first = -1;                       // 几何命中的第一槽（可能是 TIP.BG 背景）
        int64_t fx = 0, fy = 0, fw = 0, fh = 0;
        int bt_named = 0;
        std::string first_name = "-";
        if (var_i) {
            for (int s = 1; s <= 1384; ++s) {
                int64_t g = var_i(1281, s);
                int64_t x0 = var_i(1304, int(g)) + var_i(1288, s) + var_i(1230, s);
                int64_t y0 = var_i(1305, int(g)) + var_i(1289, s) + var_i(1231, s);
                int64_t w = var_i(1237, s), h = var_i(1238, s);
                if (w <= 0 || h <= 0) continue;
                if (var_s) {
                    std::string nm = var_s(1214, s);
                    if (!nm.empty()) ++bt_named;
                }
                if (mx_ < x0 || mx_ > x0 + w || my_ < y0 || my_ > y0 + h) continue;
                if (first < 0) {
                    first = s; fx = x0; fy = y0; fw = w; fh = h;
                    if (var_s) first_name = var_s(1216, s);
                }
                // 与 BT.TASK.MAIN 门（0:407）同判据：1219 && 1220 && !1221 && 1222 && 1248>0
                int64_t a = var_i(1219, s), b = var_i(1220, s), c = var_i(1221, s),
                        d = var_i(1222, s), t = var_i(1248, s);
                if (a && b && !c && d && t > 0) {
                    hit = s; rx = x0; ry = y0; rw = w; rh = h;
                    g1219 = a; g1220 = b; g1221 = c; g1222 = d; g1248 = t;
                    g1302 = var_i(1302, s);
                    break;
                }
            }
        }
        std::string name;
        if (hit < 0 && first > 0) {   // 没有可动作槽：退回几何命中槽（便于对比 TIP.BG）
            hit = first; rx = fx; ry = fy; rw = fw; rh = fh;
            if (var_i) {
                g1219 = var_i(1219, hit); g1220 = var_i(1220, hit);
                g1221 = var_i(1221, hit); g1222 = var_i(1222, hit);
                g1248 = var_i(1248, hit); g1302 = var_i(1302, hit);
            }
        }
        std::string gates = "0/0/0/0/0/0";
        if (hit > 0) {
            if (var_s) name = var_s(1216, hit);
            char gb[128];
            std::snprintf(gb, sizeof gb, "%lld/%lld/%lld/%lld/%lld/%lld",
                          (long long)g1219, (long long)g1220, (long long)g1221,
                          (long long)g1222, (long long)g1248, (long long)g1302);
            gates = gb;
        }
        char rb[64];
        std::snprintf(rb, sizeof rb, "%lld,%lld,%lld,%lld",
                      (long long)rx, (long long)ry, (long long)rw, (long long)rh);
        std::cerr << "[click] f=" << frame << " ev=" << ev << " mode=" << mode
                  << " mx,my=" << mx_ << "," << my_
                  << " mouse_l=" << io.mouse_l << " inp256=" << io.keys[256]
                  << " inp257=" << io.keys[257] << " enter=" << io.key_enter
                  << " slot=" << hit << " name=" << (name.empty() ? "-" : name.c_str())
                  << " rect=" << rb << " gates=" << gates
                  << " first=" << first << ":" << first_name << " bt=" << bt_named
                  << " vm147=" << (var_i ? var_i(147, -1) : int64_t(-999))
                  << " vm256=" << (var_i ? var_i(144, 256) : int64_t(-999))
                  << " scan=" << (var_i ? var_i(1487, -1) : int64_t(-999))
                  << "@" << (var_i ? var_i(1489, -1) : int64_t(0))
                  << "," << (var_i ? var_i(1490, -1) : int64_t(0))
                  << " key=" << (var_i ? var_i(60, 1) : int64_t(-999))
                  << ":" << (var_i ? var_i(1399, -1) : int64_t(0))
                  << ":" << (var_i ? var_i(1065, -1) : int64_t(0))
                  << ":" << (var_i ? var_i(1223, hit > 0 ? hit : 0) : int64_t(0))
                  << "/" << (var_i ? var_i(1224, hit > 0 ? hit : 0) : int64_t(0))
                  << ":" << (var_i ? var_i(1378, -1) : int64_t(0))
                  << ":" << (var_i ? var_i(1258, -1) : int64_t(0))
                  << ":" << (var_i ? var_i(1402, -1) : int64_t(0))
                  << ":" << (var_i ? var_i(1075, -1) : int64_t(0))
                  << " k1215=" << (var_s && hit > 0 ? var_s(1215, hit) : std::string("-"))
                  << " v13=" << (var_i ? var_i(144, 13) : int64_t(-999))
                  << "\n" << std::flush;
    }
#ifdef __SWITCH__
    // fill33: libnx 原生输入（devkitPro SDL2 的 Switch 手柄后端可能完全不出事件）。
    // 按钮映射沿用 SPL→规范化层：A/Plus=推进(Enter)、B=取消(右键)、X/Minus=菜单(Esc)、
    // Y=backlog(PageUp)、L/R/ZL/ZR=快进(Ctrl)、方向键=滚轮/指针；左摇杆=指针速度。
    void poll_libnx(uint64_t frame) {
        if (!pad_ready_) {
            padInitializeDefault(&pad_);   // No1 + Handheld
            hidInitializeTouchScreen();
            pad_ready_ = true;
        }
        padUpdate(&pad_);
        bool conn = padIsConnected(&pad_);
        if (conn != pad_connected_) {
            pad_connected_ = conn;
            if (input_scan_announced_) {
                input_log(std::string("libnx pad=") + (conn ? "1" : "0"));
            }
        }
        u64 down = padGetButtonsDown(&pad_);
#ifdef YNX_MAID_READABLE
        // Route scripted pad tests through the same bindings as physical input.
        static constexpr u64 buttons[] = {HidNpadButton_Y, HidNpadButton_X, HidNpadButton_R,
            HidNpadButton_L, HidNpadButton_ZL, HidNpadButton_ZR, HidNpadButton_Plus, HidNpadButton_Minus};
        bool test_skip = false;
        for (const auto& [start, key, duration] : key_at) {
            if (key >= 1006 && key <= 1013 && frame == start) down |= buttons[key-1006];
            if (key == 1008 && frame >= start && frame-start < duration) test_skip = true;
        }
#endif
        const u64 up = padGetButtonsUp(&pad_);
        auto log_btn = [&](const char* name) {
            input_log(std::string("pad ") + name + " down f=" + std::to_string(frame) +
                      " mouse=" + std::to_string(mx_) + "," + std::to_string(my_));
        };
        if (up & HidNpadButton_A) { adv_down_ = false; key_down.erase(13); }
#ifdef YNX_MAID_READABLE
        if ((down & HidNpadButton_B) && (picture_only || suppress_ ||
            (active_menu && active_menu() == "ES.GAMEMAIN"))) {
            picture_key = true;
        } else
#endif
        if (down & HidNpadButton_B) {
            // fill35: 取消/返回是边沿触发——2 帧右鼠标脉冲 + 可选 Esc 脉冲，不按住。
            r_down_ = true;
            r_pulse_left_ = 2;
            key_synth[27] = 2;
            ev_esc = true;
            log_btn("B");
        }
        // B 释放不立即清 r_down_；由 r_pulse_left_ 在 poll 尾部收尾。
#ifdef YNX_MAID_READABLE
        const bool story = !suppress_ && !picture_only && !block_frames &&
                           active_menu && active_menu()=="ES.GAMEMAIN";
        pad_skip = story && (test_skip || (padGetButtons(&pad_) & HidNpadButton_R));
        if (suppress_) {
            if (down & HidNpadButton_ZL) ev_wheel_up = true;
            if (down & HidNpadButton_ZR) ev_wheel_dn = true;
        } else if (story && !pad_skip && !shortcut_ticks) {
            if (down & HidNpadButton_ZL) ev_page_up = true;
            else if (down & HidNpadButton_Y) queue_shortcut("AUTO");
            else if (down & HidNpadButton_X) queue_shortcut("VOICE");
            else if (down & HidNpadButton_L) queue_shortcut("LOAD");
            else if (down & HidNpadButton_ZR) queue_shortcut("SAVE");
            else if (down & HidNpadButton_Plus) queue_shortcut("QSAVE");
            else if (down & HidNpadButton_Minus) queue_shortcut("QLOAD");
        }
#else
        if (down & HidNpadButton_X) { key_down.insert(27); ev_esc = true; log_btn("X"); }
        if (up & HidNpadButton_X) key_down.erase(27);
        if (down & HidNpadButton_Y) { ev_page_up = true; log_btn("Y"); }
        // fill34: L/R=快进；ZL/ZR=滚轮（backlog/翻页），不再占用快进。
        if (down & (HidNpadButton_L | HidNpadButton_R)) {
            fast_down_ = true;
            key_down.insert(17);
            log_btn((down & HidNpadButton_L) ? "L" : "R");
        }
        if (up & (HidNpadButton_L | HidNpadButton_R)) {
            if (!(padGetButtons(&pad_) & (HidNpadButton_L | HidNpadButton_R))) {
                fast_down_ = false;
                key_down.erase(17);
            }
        }
        if (down & HidNpadButton_ZL) { ev_wheel_up = true; wheel_u_frame_ = true; log_btn("ZL"); }
        if (down & HidNpadButton_ZR) { ev_wheel_dn = true; wheel_d_frame_ = true; log_btn("ZR"); }
        if (up & HidNpadButton_Plus) { adv_down_ = false; key_down.erase(13); }
        if (down & HidNpadButton_Minus) { key_down.insert(27); ev_esc = true; log_btn("Minus"); }
        if (up & HidNpadButton_Minus) key_down.erase(27);
#endif
        // fill34: 方向键全部移动指针（上/下不再当滚轮轮询，避免 backlog 误开）。
        const u64 held = padGetButtons(&pad_);
        HidAnalogStickState st = padGetStickPos(&pad_, 0);
        const bool title = in_title_menu();
        set_dpad(0, (held & HidNpadButton_Up) != 0 || (title && st.y > 16000), frame);
        set_dpad(1, (held & HidNpadButton_Down) != 0 || (title && st.y < -16000), frame);
        set_dpad(2, (held & HidNpadButton_Left) != 0, frame);
        set_dpad(3, (held & HidNpadButton_Right) != 0, frame);
        // 左摇杆：速度式指针（满偏 32767 → 16px/帧）。
        if (!title && (std::abs(st.x) > 6000 || std::abs(st.y) > 6000)) {
            focus_bounds = {};
            last_focus_slot_ = -1;
            int dx = int(st.x / 2048), dy = int(st.y / 2048);
            mx_ = std::clamp(mx_ + dx, 0, screen_width - 1);
            my_ = std::clamp(my_ + dy, 0, screen_height - 1);
            last_pointer_move_ = frame;
        }
        // Resolve the new focus before handling a simultaneous direction and confirm press.
        if (down & HidNpadButton_A) request_pad_click("A", frame);
#ifndef YNX_MAID_READABLE
        if (down & HidNpadButton_Plus) request_pad_click("Plus", frame);
#endif
        // 触摸：libnx HID 优先（与 SDL_FINGER 二选一，__SWITCH__ 下忽略 SDL_FINGER）
        HidTouchScreenState ts{};
        size_t tn = hidGetTouchScreenStates(&ts, 1);
#ifdef YNX_MAID_READABLE
        // Commit taps on release. A second contact cancels the tap until all lift.
        if (!tn) { touch_skip = false; return; }
        const unsigned contacts = ts.count;
        touch_skip = contacts >= 3 && !suppress_ && !picture_only && active_menu &&
                     active_menu() == "ES.GAMEMAIN";
        if (contacts == 1 && peak_contacts < 2) {
            controller_mode_ = false;
            focus_bounds = {};
            last_focus_slot_ = -1;
            mx_ = std::clamp(int(ts.touches[0].x) * screen_width / 1280, 0, screen_width - 1);
            my_ = std::clamp(int(ts.touches[0].y) * screen_height / 720, 0, screen_height - 1);
            last_pointer_move_ = frame;
        }
        if (!contacts && peak_contacts == 1) {
            ev_click_edge = true;
            auto_phase_ = true;
            auto_left_ = 3;
            click_enter_suppress_ = 4;
        }
        peak_contacts = contacts ? std::max(peak_contacts, contacts) : 0;
#else
        bool touching = tn > 0 && ts.count > 0;
        if (touching) {
            controller_mode_ = false;
            focus_bounds = {};
            last_focus_slot_ = -1;
            mx_ = std::clamp(int(ts.touches[0].x) * screen_width / 1280, 0, screen_width - 1);
            my_ = std::clamp(int(ts.touches[0].y) * screen_height / 720, 0, screen_height - 1);
            last_pointer_move_ = frame;
            if (!touch_prev_) {
                l_down_ = true;
                ev_click_edge = true;
                input_log("touch " + std::to_string(mx_) + "," + std::to_string(my_) +
                          " f=" + std::to_string(frame));
            }
            touch_prev_ = true;
        } else if (touch_prev_) {
            l_down_ = false;
            touch_prev_ = false;
        }
#endif
    }
#endif
    // UI 边缘事件（shell 每帧读取后清; backlog 呼出/滚动用）
    bool ev_wheel_up = false, ev_wheel_dn = false;
    bool ev_page_up = false, ev_page_dn = false, ev_esc = false;
    bool ev_click_edge = false;
    size_t history_end = 0;
    bool picture_only = false;
    bool picture_key = false;
    int block_frames = 0;
    void poll(uint64_t frame, vm::InputState& io) override {
        // fill40/A3: poll 总耗时（帧级仪表用；含 libnx padUpdate 与合成输入处理）
        auto poll_t0 = std::chrono::steady_clock::now();
        // fill43/T69: 连发周期改成"按时间"(默认 180ms/格)，不再固定 6 帧。
        // 帧率只有 6–10fps 时，6 帧 = 0.6–1.0 秒/格，手感就是"方向键按很久才动一格"。
        {
            if (have_prev_poll_) {
                double dt = std::chrono::duration<double, std::milli>(poll_t0 - prev_poll_t_).count();
                if (dt > 1.0 && dt < 1000.0) frame_ms_est_ = frame_ms_est_ * 0.7 + dt * 0.3;
            }
            prev_poll_t_ = poll_t0;
            have_prev_poll_ = true;
        }
        // fill34: dpad 连发周期（帧），env YURIS_DPAD_REPEAT 可调（默认 6）
        if (!dpad_cfg_) {
            dpad_cfg_ = true;
            if (const char* r = std::getenv("YURIS_DPAD_REPEAT")) {
                int v = std::atoi(r);
                if (v >= 1 && v <= 120) { dpad_repeat_ = v; dpad_repeat_fixed_ = true; }
            }
            if (const char* st = std::getenv("YURIS_DPAD_STEP")) {
                int y = 0, x = 0;
                if (std::sscanf(st, "%d,%d", &y, &x) == 2) {
                    if (y > 0) dpad_step_y_ = y;
                    if (x > 0) dpad_step_x_ = x;
                } else {
                    int v = std::atoi(st);
                    if (v > 0) { dpad_step_y_ = v; dpad_step_x_ = v; }
                }
            }
            if (const char* ne = std::getenv("YURIS_CLICK_NOENTER"))
                click_no_enter_ = std::atoi(ne) != 0;
            if (const char* hf = std::getenv("YURIS_CLICK_HOVER_FRAMES")) {
                int v = std::atoi(hf);
                hover_frames_ = v < 0 ? 0 : (v > 30 ? 30 : v);
            }
            click_log_ = forensics::env_flag("YURIS_CLICK_LOG");   // fill37
            focus_log_ = forensics::env_flag("YURIS_FOCUS_LOG");   // fill40/T64
            if (const char* nm = std::getenv("YURIS_NO_MOUSE"))
                no_mouse_ = std::atoi(nm) != 0;
            if (const char* w = std::getenv("YURIS_WHEEL_AT")) {
                unsigned long long f = 0;
                int d = 0;
                if (std::sscanf(w, "%llu:%d", &f, &d) == 2) {
                    wheel_at_ = f;
                    wheel_dir_ = d;
                }
            }
            // fill37: PC 上复现 Switch 手柄 A —— 走 request_pad_click（含 _INP[13]/Enter 脉冲）
            if (const char* pa = std::getenv("YURIS_PAD_A_AT")) {
                unsigned long long f = 0; int p = 9, c = 1;
                int n = std::sscanf(pa, "%llu:%d:%d", &f, &p, &c);
                if (n >= 1) {
                    pad_a_at_ = f; pad_a_period_ = p > 0 ? p : 9;
                    pad_a_count_ = n >= 3 ? c : 1;
                }
            }
        }
        if (wheel_at_ && frame == wheel_at_) {
            if (wheel_dir_ > 0) wheel_u_frame_ = true;
            else if (wheel_dir_ < 0) wheel_d_frame_ = true;
        }
        // fill33: 验收旋钮——把指针预置到标题按钮（控制器 A 需要指针落在按钮内）。
        // nx_input: "pointer f:x:y" → YURIS_POINTER_AT=f,x,y。只预置指针，不产生点击。
        if (!pointer_set_) {
            pointer_set_ = true;
            if (const char* p = std::getenv("YURIS_POINTER_AT")) {
                int pf = 0, px = 0, py = 0;
                if (std::sscanf(p, "%d,%d,%d", &pf, &px, &py) == 3) {
                    pointer_frame_ = uint64_t(pf);
                    pointer_x_ = px;
                    pointer_y_ = py;
                }
            }
        }
        if (pointer_frame_ && frame == pointer_frame_) {
            mx_ = std::clamp(pointer_x_, 0, screen_width - 1);
            my_ = std::clamp(pointer_y_, 0, screen_height - 1);
            last_pointer_move_ = frame;
            input_log("pointer " + std::to_string(mx_) + "," +
                      std::to_string(my_) + " f=" + std::to_string(frame));
        }
        // fill37: PC 复现 Switch A 短点击（同 request_pad_click 路径，含 _INP[13]）
        if (pad_a_at_ && frame >= pad_a_at_ && pad_a_done_ < pad_a_count_ &&
            (frame - pad_a_at_) % uint64_t(pad_a_period_) == 0) {
            ++pad_a_done_;
            request_pad_click("A", frame);
        }
#ifdef __SWITCH__
        poll_libnx(frame);
#endif
        // 手柄子系统（首次 poll 初始化；无手柄时每 60 帧重扫——热插拔兜底）
        // fill40/A1: Switch 输入只走 libnx（pad/touch）；SDL 手柄子系统每帧/60 帧扫描
        // 会经 applet/HID 服务做 IPC，纯多余，且会把延迟叠加到 libnx 采样之前。
#ifndef __SWITCH__
        if (!synthetic_only) {
        if (!ctrl_init_done_) {
            ctrl_init_done_ = true;
            scan_controllers(true);
        } else if (!ctrl_ && frame % 60 == 0) {
            scan_controllers(false);
        }
        }
#endif
        // fill33: 无任何输入设备时每 300 帧留痕（区分"没设备"与"有设备但没事件"）
        if (frame && frame % 300 == 0) {
#ifdef __SWITCH__
            if (!pad_connected_) {
                input_log("no controller (libnx pad=0) f=" + std::to_string(frame));
            }
#else
            if (SDL_NumJoysticks() == 0) {
                input_log("no controller (SDL n=0) f=" + std::to_string(frame));
            }
#endif
        }
        // 无人值守 backlog 呼出（fill11 验收）: 指定帧合成一次 PageUp（与真实按键同路径）
        if (pageup_at && frame == pageup_at) ev_page_up = true;
        // fill40/A1: Switch 上完全不碰 SDL 事件泵（SDL_Switch 走 applet/hid IPC；
        // Ryujinx 下每次 pump 可能 10-20ms，且发生在 libnx 采样之前）。Switch 的
        // 关闭/退出由 nx_input 计划或 HOME 菜单完成，不需要 SDL_QUIT。
#ifndef __SWITCH__
        SDL_PumpEvents();
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (synthetic_only) continue;   // fill37: headless 对照只走合成输入
            switch (e.type) {
#ifndef __SWITCH__
                // fill34: Switch 上彻底忽略 SDL 鼠标（幽灵鼠标会把指针重置到 0,0）；
                // 指针只由 libnx（dpad/stick/touch）驱动。PC 路径不变。
                case SDL_MOUSEMOTION:
                    if (no_mouse_) break;
                    mx_ = e.motion.x; my_ = e.motion.y; last_pointer_move_ = frame; break;
                case SDL_MOUSEBUTTONDOWN:
                    if (no_mouse_) break;
                    if (e.button.button == SDL_BUTTON_LEFT) { l_down_ = true; ev_click_edge = true; }
                    if (e.button.button == SDL_BUTTON_RIGHT) r_down_ = true;
                    break;
                case SDL_MOUSEBUTTONUP:
                    if (no_mouse_) break;
                    if (e.button.button == SDL_BUTTON_LEFT) l_down_ = false;
                    if (e.button.button == SDL_BUTTON_RIGHT) r_down_ = false;
                    break;
                case SDL_MOUSEWHEEL:
                    if (no_mouse_) break;
                    if (e.wheel.y > 0) { ev_wheel_up = true; wheel_u_frame_ = true; }
                    if (e.wheel.y < 0) { ev_wheel_dn = true; wheel_d_frame_ = true; }
                    break;
#endif
                case SDL_KEYDOWN: {
                    int vk = vk_of_sym(e.key.keysym.sym);
                    if (vk >= 0 && !e.key.repeat) key_down.insert(vk);
                    switch (e.key.keysym.sym) {
                        case SDLK_SPACE: case SDLK_RETURN: case SDLK_KP_ENTER: adv_down_ = true; break;
                        case SDLK_LCTRL: case SDLK_RCTRL: fast_down_ = true; break;
                        case SDLK_PAGEUP: ev_page_up = true; break;
                        case SDLK_PAGEDOWN: ev_page_dn = true; break;
                        case SDLK_ESCAPE: ev_esc = true; break;
                    }
                    break;
                }
                case SDL_KEYUP: {
                    int vk = vk_of_sym(e.key.keysym.sym);
                    if (vk >= 0) key_down.erase(vk);
                    switch (e.key.keysym.sym) {
                        case SDLK_SPACE: case SDLK_RETURN: case SDLK_KP_ENTER: adv_down_ = false; break;
                        case SDLK_LCTRL: case SDLK_RCTRL: fast_down_ = false; break;
                    }
                    break;
                }
#ifndef __SWITCH__
                case SDL_CONTROLLERBUTTONDOWN:
                case SDL_CONTROLLERBUTTONUP: {   // fill20: 手柄（A 推进/B 取消·右键/X 菜单/Y backlog/L·R 快进）
                    bool down = (e.type == SDL_CONTROLLERBUTTONDOWN);
                    switch (e.cbutton.button) {
                        case SDL_CONTROLLER_BUTTON_A:
                            if (down) request_pad_click("A", frame);
                            else { adv_down_ = false; key_down.erase(13); }
                            break;
                        case SDL_CONTROLLER_BUTTON_B:
                            if (down) {
                                r_down_ = true;
                                r_pulse_left_ = 2;
                                key_synth[27] = 2;
                                ev_esc = true;
                            }
                            break;
                        case SDL_CONTROLLER_BUTTON_X:
                            if (down) { key_down.insert(27); ev_esc = true; } else key_down.erase(27);
                            break;
                        case SDL_CONTROLLER_BUTTON_Y:
                            if (down) ev_page_up = true;
                            break;
                        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                            fast_down_ = down;
                            if (down) key_down.insert(17); else key_down.erase(17);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_UP:    set_dpad(0, down, frame); break;
                        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  set_dpad(1, down, frame); break;
                        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  set_dpad(2, down, frame); break;
                        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: set_dpad(3, down, frame); break;
                        case SDL_CONTROLLER_BUTTON_START:
                            if (down) request_pad_click("Plus", frame);
                            else { adv_down_ = false; key_down.erase(13); }
                            break;
                        default: break;
                    }
                    break;
                }
                case SDL_CONTROLLERAXISMOTION: {   // 左摇杆 → 指针（1280x720 逻辑坐标）
                    static int lx = 0, ly = 0;
                    // fill34: ZL/ZR（扳机）→ 滚轮；不再占用快进（L/R 才是快进）。
                    if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
                        bool on = e.caxis.value > 16384;
                        if (on && !sdl_zl_) {
                            ev_wheel_up = true;
                            wheel_u_frame_ = true;
                            input_log("pad ZL down (sdl)");
                        }
                        sdl_zl_ = on;
                        break;
                    }
                    if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                        bool on = e.caxis.value > 16384;
                        if (on && !sdl_zr_) {
                            ev_wheel_dn = true;
                            wheel_d_frame_ = true;
                            input_log("pad ZR down (sdl)");
                        }
                        sdl_zr_ = on;
                        break;
                    }
                    if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) lx = e.caxis.value;
                    else if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) ly = e.caxis.value;
                    else break;
                    if (std::abs(lx) > 6000 || std::abs(ly) > 6000) {
                        mx_ = screen_width / 2 + lx * (screen_width / 2) / 32768;
                        my_ = screen_height / 2 + ly * (screen_height / 2) / 32768;
                        last_pointer_move_ = frame;
                    }
                    break;
                }
#endif
                // fill33: 热插拔。ADDED 时立即打开；REMOVED 关闭对应 instance。
                // Switch 上按钮事件改走 libnx（见 poll_libnx），这里只维护诊断。
                case SDL_CONTROLLERDEVICEADDED: {
                    if (!ctrl_) ctrl_ = SDL_GameControllerOpen(e.cdevice.which);
                    scan_controllers(true);
                    break;
                }
                case SDL_CONTROLLERDEVICEREMOVED: {
                    if (ctrl_) {
                        SDL_Joystick* js = SDL_GameControllerGetJoystick(ctrl_);
                        if (js && SDL_JoystickInstanceID(js) == e.cdevice.which) {
                            SDL_GameControllerClose(ctrl_);
                            ctrl_ = nullptr;
                        }
                    }
                    scan_controllers(true);
                    break;
                }
#ifndef __SWITCH__
                case SDL_FINGERDOWN:   // 触摸 = 点击（归一化坐标 → 逻辑 1280x720）
                    mx_ = int(e.tfinger.x * screen_width); my_ = int(e.tfinger.y * screen_height);
                    l_down_ = true; ev_click_edge = true; break;
                case SDL_FINGERMOTION:
                    mx_ = int(e.tfinger.x * screen_width); my_ = int(e.tfinger.y * screen_height); break;
                case SDL_FINGERUP:
                    l_down_ = false; break;
                case SDL_JOYBUTTONDOWN:
                case SDL_JOYBUTTONUP: {   // 兜底：无 GameController 映射时的原始 joystick 事件
                    bool down = (e.type == SDL_JOYBUTTONDOWN);
                    switch (e.jbutton.button) {
                        case 0: adv_down_ = down;
                                if (down) key_down.insert(13); else key_down.erase(13); break;
                        case 1: r_down_ = down; break;
                        case 2: if (down) { key_down.insert(27); ev_esc = true; } else key_down.erase(27); break;
                        case 3: if (down) ev_page_up = true; break;
                        case 4: case 5: fast_down_ = down;
                                if (down) key_down.insert(17); else key_down.erase(17); break;
                        default: break;
                    }
                    break;
                }
#endif
                case SDL_QUIT: quit_requested = true; break;
            }
        }
#endif
        refresh_menu_focus(frame);
        for (const auto& [f, vk, hold] : key_at) {
            #ifdef YNX_MAID_READABLE
            if (frame == f && vk == 1005) {
                if (suppress_ || picture_only || (active_menu && active_menu()=="ES.GAMEMAIN")) picture_key = true;
                else { r_down_=true; r_pulse_left_=2; key_synth[27]=2; ev_esc=true; }
                continue;
            }
#endif
            if (frame != f || vk < 1000 || vk > 1004) continue;
            if (vk == 1004) request_pad_click("A", frame);
            else dpad_move(vk - 1000, frame, false);
        }
        // fill34: dpad 按住连发（每 dpad_repeat_ 帧）；pending A/Plus 等 hover 刷新后再点。
        repeat_dpad(frame);
        if (!pending_click_name_.empty() && frame >= next_pad_click_frame_ && frame - last_pointer_move_ >= click_hover_frames()) {
            std::string n = pending_click_name_;
            pending_click_name_.clear();
            trigger_pad_click(n.c_str(), frame);
        }
        // fill29: 定帧合成右键（按下 2 帧后释放）——打开游戏内菜单/隐藏文本框
        if (rclick_at && frame == rclick_at) {
#ifdef YNX_MAID_READABLE
            if (picture_only || suppress_ || (active_menu && active_menu() == "ES.GAMEMAIN")) picture_key = true;
            else
#endif
            r_down_ = true;
        }
        if (rclick_at && frame == rclick_at + 2) r_down_ = false;
        // fill14: 定帧定点点按（验收）——先定位悬停一拍，下一帧按下（fill11 两拍制）
        for (const auto& [f, x, y] : click_at) {
            if (frame == f) { mx_ = x; my_ = y; click_armed = true; click_px = x; click_py = y; }
            else if (click_armed && frame == f + 1) {
                mx_ = click_px; my_ = click_py;
                auto_phase_ = true; auto_left_ = 2; ev_click_edge = true; click_armed = false;
            }
        }
        // AUTOCLICK（无人值守验收）: 每 autoclick_ms 合成"按住 2 帧→松开"。
        // 位置扫掠: 按钮命中要求 _MOUSE_X/Y 落在按钮矩形内（es.BT.MOUSECHECK 0:2363），
        // 固定点会永远 miss——按位置表轮转。
        // autoclick_delay_ms: 首次点击前静默（fill9: 开篇演出期点击会扰动 es.EF 效果
        // 等待状态机 → 69:4958 "演出が終了出来ません" 超时 END——boot/开篇不点）。
        if (autoclick_ms > 0 || key_adv_ms > 0) {
            const uint64_t period = autoclick_ms > 0 ? autoclick_ms : key_adv_ms;
            uint32_t now = SDL_GetTicks();
            if (now < autoclick_delay_ms) { /* 静默期 */ }
            else if (!auto_phase_ && !key_phase_ && now - last_click_ >= period) {
                last_click_ = now;
                if (!hover_armed_) {
                    // 第一拍: 只移动鼠标（悬停）——真机按钮的可见/命中态（1219/1248 等）
                    // 由上一帧 BTLOOP 依鼠标位置计算; 同帧移动+点击会让"刚落点"的按钮
                    // 尚未转为可命中态 → 永远 miss（fill11 实测: 标题 START 扫描数千次
                    // 0 消费, 而鼠标从未在"按下帧"之前落在按钮上）。
                    hover_armed_ = true;
                    bool hit_live = false;
                    static const bool sweep_live = forensics::env_flag("YURIS_SWEEP_LIVE");
                    if (sweep_live && live_rect) {
                        auto rc = live_rect();
                        if (rc.first > 0 && rc.second > 0 && rc.first < screen_width && rc.second < screen_height) {
                            mx_ = rc.first + 2;
                            my_ = rc.second + 2;
                            hit_live = true;
                        }
                    }
                    if (!hit_live) {
                        // fill13: 固定点旋钮（取证/单项验收）——YURIS_SWEEP_POINT=x,y 时
                        // 每次点击都落在同一点（如标题 NEW GAME 940,200），排除扫掠噪声。
                        static const char* fixed_pt = std::getenv("YURIS_SWEEP_POINT");
                        bool hit_fixed = false;
                        if (fixed_pt && *fixed_pt) {
                            int fx = 0, fy = 0;
                            if (std::sscanf(fixed_pt, "%d,%d", &fx, &fy) == 2) {
                                mx_ = fx; my_ = fy; hit_fixed = true;
                            }
                        }
                        if (hit_fixed) { /* 固定点已设，跳过扫掠 */ }
                        else {
                        // fill11: 模式感知选点（YURIS_SWEEP_SAFE=1）——标题期只点 NEW GAME
                        // 位置（避免点到常驻注册的 CONFIG 控件/菜单栏，把点击耗掉）；
                        // 其他模式按安全表轮转（CSEL 选区/通用推进位）。
                        static const bool sweep_safe = forensics::env_flag("YURIS_SWEEP_SAFE");
                        std::string mode = mode_get ? mode_get() : "";
                        if (sweep_safe && mode.find("ES.TITLE") != std::string::npos) {
                            mx_ = 940; my_ = 200;
                        } else {
                        static const int safe_pts[][2] = {
                            {940, 200}, {450, 529}, {400, 300}, {450, 170}, {450, 240},
                            {940, 200}, {600, 460}, {640, 455}, {560, 445}, {700, 470},
                            {940, 200}, {600, 450}, {640, 529}, {450, 310}, {350, 400},
                            {940, 200}, {600, 500}, {700, 500}, {500, 400}, {640, 400},
                        };
                        static const int pts[][2] = {
                            // fill10: 标题 NEW GAME 点位加密分布（每 ~10 点一枚）
                            {940, 200}, {450, 529}, {400, 300}, {450, 170}, {450, 240},
                            {940, 200}, {450, 310}, {949, 266}, {1089, 616}, {499, 216},
                            {940, 200}, {359, 216}, {499, 517}, {499, 566}, {359, 566},
                            {940, 200}, {359, 166}, {499, 166}, {949, 616}, {965, 319},
                            {940, 200}, {965, 372}, {696, 482}, {965, 422}, {934, 163},
                            {940, 200}, {499, 591}, {360, 591}, {360, 541}, {600, 460},
                            {940, 200}, {640, 455}, {560, 445}, {700, 470}, {600, 450},
                            {940, 200}, {640, 529}, {600, 240}, {600, 300}, {600, 170},
                            {1020, 210}, {600, 450},
                            {1105, 295}, {1140, 300}, {1060, 230},
                        };
                        if (sweep_safe) {
                            mx_ = safe_pts[sweep_ % (sizeof safe_pts / sizeof safe_pts[0])][0];
                            my_ = safe_pts[sweep_ % (sizeof safe_pts / sizeof safe_pts[0])][1];
                        } else {
                            mx_ = pts[sweep_ % (sizeof pts / sizeof pts[0])][0];
                            my_ = pts[sweep_ % (sizeof pts / sizeof pts[0])][1];
                        }
                        ++sweep_;
                        }
                        }
                    }
                } else {
                    // 第二拍: 位置不动, 按下（引擎已在上一帧看到了悬停）
                    hover_armed_ = false;
                    if (key_adv_ms > 0 && autoclick_ms == 0) {
                        // fill13 键盘路径验收: 只合成 Space（key_space 计数），不发鼠标键；
                        // shell 的输入桥把 adv/key_pulse 并入点击通道（fill4 语义）。
                        key_phase_ = true; key_left_ = 2;
                    } else {
                        auto_phase_ = true; auto_left_ = 2;
                    }
                    ev_click_edge = true;
                }
            }
        }
        if (auto_phase_ && --auto_left_ == 0) auto_phase_ = false;
        if (key_phase_ && --key_left_ == 0) key_phase_ = false;
        bool l = (l_down_ || adv_down_ || fast_down_ || auto_phase_ || key_phase_) && !suppress_;
        adv(io.mouse_l, l);
        // fill37: 合成点击脉冲保持 _MOUSE_L==1（而非 2/3…）。Switch 上按钮扫描
        // 读到的鼠标态可能比输入晚一帧（es.BT.MOUSECHECK 只认 ==1），2 帧脉冲的
        // 第二帧若是 2 就会被漏掉 → 标题 A 时灵时不灵。这里让脉冲期每帧都是 1。
        bool synth_l = auto_phase_ && l;
        if (synth_l) io.mouse_l = 1;
        io.menu_confirm = synth_l && controller_mode_ && focused_menu_ == "ES.GAMEMAIN" &&
                          focus_bounds.w > 0 && mx_ >= focus_bounds.x && my_ >= focus_bounds.y &&
                          mx_ < focus_bounds.x + focus_bounds.w && my_ < focus_bounds.y + focus_bounds.h;
        io.dialogue_paused = suppress_;
        adv(io.mouse_r, r_down_);
        if (r_down_ && r_pulse_left_ > 0) io.mouse_r = 1;   // fill37: 同上，B 脉冲保持 ==1
        // fill34: 滚轮 → _MOUSE_U/_MOUSE_D（一帧脉冲）；此前 VM 从未收到滚轮。
        adv(io.mouse_u, wheel_u_frame_ && !suppress_);
        adv(io.mouse_d, wheel_d_frame_ && !suppress_);
        wheel_u_frame_ = wheel_d_frame_ = false;
        // fill29: YSCD 把鼠标键也放进 _CODE_MOUSE_L/R=256/257，es.BT.KEY.SET/KEYCHECK 读
        // _INP[256/257]；此前只写 0..255，游戏内菜单右键（KEY.SET MOUSE_R）永远不触发。
        auto adv_key = [&](int code, bool down) {
            adv(key_cnt[code], down && !suppress_);
            if (key_cnt[code] > 3) key_cnt[code] = 3;
            if (key_cnt[code] < -2) key_cnt[code] = -2;
            io.keys[code] = key_cnt[code];
        };
        adv_key(256, l);
        if (synth_l) { key_cnt[256] = 1; io.keys[256] = 1; }   // fill37: 同上
        adv_key(257, r_down_);
        if (r_down_ && r_pulse_left_ > 0) { key_cnt[257] = 1; io.keys[257] = 1; }   // fill37
        io.mouse_x = mx_; io.mouse_y = my_;
#ifdef YNX_MAID_READABLE
        // Map the visible replay button back to the script's original hit box.
        if (mx_ >= 458 && mx_ < 505 && my_ >= 861 && my_ < 948 &&
            active_menu && active_menu()=="ES.GAMEMAIN") {
            if (my_ < 896) io.mouse_y += 52;
            else if (my_ >= 913) io.mouse_y = 900;
        }
#endif
        const uint32_t now = SDL_GetTicks();
        // Critical artwork can be decoding while the scene is still hidden.
        // Keep that time out of script animation, without changing input or UI time.
        if (pause_opening_clock) opening_clock_offset += now - previous_clock_sample;
        previous_clock_sample = now;
        io.os_time[1] = static_cast<int64_t>(uint32_t(now - opening_clock_offset));
        // fill29: 合成键也驱动文本推进/快进（PC 上 key CTRL/SPACE 之前只进 _INP，不进 *_ctrl/*_space）
        bool space_synth = key_synth.count(32) != 0;
        bool ctrl_synth = key_synth.count(17) != 0;
        adv(io.key_space, (adv_down_ || key_phase_ || space_synth) && !suppress_);
        adv(io.key_ctrl, (fast_down_ || ctrl_synth) && !suppress_);
        bool enter_pulse = (auto_phase_ || key_phase_ || pad_enter_left_ > 0) &&
                           click_enter_suppress_ == 0 && !click_no_enter_;
        adv(io.key_enter, enter_pulse);   // AUTOCLICK/键盘推进脉冲 Enter（_KEY_ENTER@244）
        if (pad_enter_left_ > 0) --pad_enter_left_;
        if (click_enter_suppress_ > 0) --click_enter_suppress_;
        if (r_pulse_left_ > 0 && --r_pulse_left_ == 0) r_down_ = false;   // fill35: B 2 帧脉冲
        // fill37: [click] 诊断——鼠标左/右键在 VM 可见侧的边沿（按下=1、释放=-1）。
        if (click_log_ && (l != prev_l_ || r_down_ != prev_r_)) {
            std::string ev;
            if (l != prev_l_) ev += std::string("L") + (l ? "down" : "up");
            if (r_down_ != prev_r_) {
                if (!ev.empty()) ev += ",";
                ev += std::string("R") + (r_down_ ? "down" : "up");
            }
            log_click_diag(frame, l, r_down_, ev, io);
            prev_l_ = l; prev_r_ = r_down_;
        }
        adv(io.key_shift, false);
        // fill16: 模式条件触发——mode_get 命中目标 → 停止；否则每 period 帧悬停+按下
        if (mode_get) {
            std::string m = mode_get();
            if (click_log_) {
                static std::string lastm;
                if (m != lastm) { std::cerr << "[mode] f=" << frame << " " << m << "\n"; lastm = m; }
            }
            for (auto& u : click_until) {
                if (u.done) continue;
                if (!u.mode.empty() && m.find(u.mode) != std::string::npos) { u.done = true; continue; }
                if (frame < u.next) continue;
                if (!u.hovered) { mx_ = u.x; my_ = u.y; u.hovered = true; }
                else {
                    mx_ = u.x; my_ = u.y; auto_phase_ = true; auto_left_ = 2;
                    ev_click_edge = true; u.hovered = false; u.next = frame + u.period;
                    if (click_log_) {
                        auto rc = live_rect ? live_rect() : std::pair<int,int>(0, 0);
                        std::cerr << "[clk] f=" << frame << " mode=" << m
                                  << " at=" << u.x << "," << u.y
                                  << " live=" << rc.first << "," << rc.second << "\n";
                    }
                }
            }
            for (auto& k : key_until) {
                if (k.done) continue;
                if (!k.mode.empty() && m.find(k.mode) != std::string::npos) { k.done = true; continue; }
                if (frame < k.next) continue;
                key_synth[k.vk] = 1;
                k.next = frame + k.period;
            }
            for (auto& c : click_in_mode) {
                if (c.left <= 0) continue;
                if (c.mode.empty() || m.find(c.mode) == std::string::npos) { c.hovered = false; continue; }
                // fill25: 悬停 8 帧后再按下。Switch/Ryubing 上 1 帧悬停太短：
                // 按钮命中态由上一帧 BTLOOP 依鼠标位置计算，按下帧到达时尚未生效 → 永远 miss。
                if (!c.hovered) {
                    if (frame < c.next) continue;
                    c.hovered = true; c.next = frame + 8;
                    mx_ = c.x; my_ = c.y;
                    continue;
                }
                if (frame < c.next) { mx_ = c.x; my_ = c.y; continue; }
                mx_ = c.x; my_ = c.y; auto_phase_ = true; auto_left_ = 2;
                ev_click_edge = true;
                // fill26/T51: 仅 CSEL 的 OK 只发鼠标（它的 Enter 脉冲会泄漏到标题默认
                // 焦点 START，导致标题被跳过）。TITLE/CONFIG/CGMODE 等菜单点击保留
                // Enter —— PC 上按钮（含 BACK/滑块）依赖该脉冲，fill25 全局抑制后
                // Switch 上 BACK/滑块点击无响应。
                if (c.mode.find("ES.CSEL") != std::string::npos) click_enter_suppress_ = 4;
                c.hovered = false; --c.left; c.next = frame + c.period;
            }
        }
        // fill14: 全键位采样（合成按键 + 物理键）→ ※1 计数 → io.keys（VM 写 _INP）
        for (const auto& [f, vk, hold] : key_at)
            if (frame == f && vk < 256) {
                key_synth[vk] = hold;
                // fill25: 合成键也驱动 shell 级 UI 边缘（backlog PageUp / 菜单 Esc）
                if (vk == 33) ev_page_up = true;
                if (vk == 27) ev_esc = true;
            }
        for (int vk = 0; vk < 256; ++vk) {
            bool down = key_down.count(vk) != 0 || key_synth.count(vk) != 0;
            adv(key_cnt[vk], down && !suppress_);
            if (key_cnt[vk] > 3) key_cnt[vk] = 3;      // 按住上限 3（防溢出；>0 语义不变）
            if (key_cnt[vk] < -2) key_cnt[vk] = -2;
            io.keys[vk] = key_cnt[vk];
        }
        for (auto it = key_synth.begin(); it != key_synth.end();) {
            if (--it->second == 0) it = key_synth.erase(it); else ++it;
        }
#ifdef YNX_MAID_READABLE
        if (picture_key) {
            if (suppress_) ev_esc = true;
            else picture_only = !picture_only;
            picture_key = false;
            block_frames = 3;
            input_log("picture=" + std::to_string(picture_only) + " f=" + std::to_string(frame));
        } else if (picture_only && (auto_phase_ || ev_esc || ev_click_edge)) {
            picture_only = false;
            block_frames = 3;
        }
        if (!suppress_ && !picture_only && !block_frames && auto_phase_ && my_ > screen_height * 9 / 10 &&
            active_menu && active_menu() == "ES.GAMEMAIN" && focus_prepare && slot_layer_rect) {
            focus_prepare();
            int64_t x=0,y=0,w=0,h=0;
            if (slot_layer_rect("ES.GAMEMAIN.BTN.LOG=0=",x,y,w,h) &&
                mx_ >= x+10 && mx_ < x+60 && my_ >= y+18 && my_ < y+58) {
                ev_page_up = true;
                auto_phase_ = false;
                auto_left_ = pad_enter_left_ = 0;
                key_synth.erase(13);
            }
        }
        if (suppress_ && auto_phase_) ev_click_edge = true;
        if (picture_only) ev_page_up = ev_wheel_up = false;
        if (picture_only || suppress_ || block_frames > 0 || ((ev_page_up || ev_wheel_up) && active_menu && active_menu() == "ES.GAMEMAIN")) {
            io.dialogue_paused = true;
            io.menu_confirm = false;
            io.mouse_l = io.mouse_r = io.mouse_u = io.mouse_d = 0;
            io.key_enter = io.key_space = io.key_ctrl = io.key = 0;
            io.keys.fill(0);
            if (block_frames > 0) --block_frames;
            shortcut_ticks = 0;
        } else if (shortcut_ticks) {
            // Hover, press and release without moving the user's controller focus.
            if (!active_menu || active_menu()!="ES.GAMEMAIN") shortcut_ticks = 0;
            else {
                io.mouse_x = shortcut_x; io.mouse_y = shortcut_y;
                io.menu_confirm = true;
                io.mouse_l = shortcut_ticks>=3 && shortcut_ticks<=4 ? 1 : -1;
                --shortcut_ticks;
            }
        } else if (touch_skip || pad_skip) {
            io.keys[17] = io.key_ctrl = 1;
        }
#endif
        poll_ns_total_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - poll_t0).count());
    }
    void suppress(bool on) {
#ifdef YNX_MAID_READABLE
        if (!on && suppress_) {
            focus_bounds = {};
            last_focus_slot_ = -1;
            pending_click_name_.clear();
            mx_ = screen_width / 2;
            my_ = screen_height / 2;
            block_frames = 3;
        }
#endif
        suppress_ = on;
    }   // backlog 打开时拦截 VM 输入
    uint32_t confirm_time = 0;
    std::string presented_line, presented_screen;
    gfx::SrcRect focus_bounds;
private:
    static void adv(int64_t& c, bool down) {
        if (down) c = c < 0 ? 1 : c + 1;     // 跨零=按下边沿（※1 语义）
        else      c = c > 0 ? -1 : c - 1;
    }
    int mx_ = 0, my_ = 0;
    int last_focus_slot_ = -1;   // fill40/T64: 最近一次焦点吸附的槽（focuslog 用）
    std::string focused_menu_;
    bool controller_mode_ = false;
    bool l_down_ = false, r_down_ = false, adv_down_ = false, fast_down_ = false, suppress_ = false;
    bool auto_phase_ = false;
    bool key_phase_ = false;     // fill13: 键盘专用推进脉冲（只发 Space）
    uint32_t click_enter_suppress_ = 0;   // fill25: CSEL 的 OK 只发鼠标，不带 Enter（防泄漏到标题 START）
    uint32_t pad_enter_delay_ = 0;        // fill34: 菜单 A：先鼠标点选，2 帧后再 Enter 确认
    uint32_t r_pulse_left_ = 0;           // fill35: B = 2 帧右鼠标脉冲（引擎取消边沿）
    bool click_no_enter_ = false;         // fill34 取证: YURIS_CLICK_NOENTER=1 时合成点击不带 Enter
    bool click_log_ = false;              // fill37: YURIS_CLICK_LOG=1 → [click] 诊断行
    int hover_frames_ = 2;                // fill40/A4: 指针移动后等 hover 刷新的帧数（可 env 覆盖）
    bool prev_l_ = false, prev_r_ = false;   // fill37: [click] 边沿检测用的上帧鼠标态
    uint64_t pad_a_at_ = 0;               // fill37: PC 复现 Switch A（帧:周期:次数）
    int pad_a_period_ = 9, pad_a_count_ = 1, pad_a_done_ = 0;
    uint32_t pad_enter_left_ = 0;         // fill33: 手柄 A/Plus 的 Enter 脉冲（标题按钮确认用）
    // fill34: dpad 指针移动 + 连发；hover 停留 2 帧后才允许 A/Plus 点击
    int dpad_repeat_ = 6;                 // YURIS_DPAD_REPEAT（帧；显式给出时按帧，覆盖时间制）
    bool dpad_repeat_fixed_ = false;
    double frame_ms_est_ = 100.0;         // fill43: poll 间隔滑动平均（时间制连发用）
    bool have_prev_poll_ = false;
    std::chrono::steady_clock::time_point prev_poll_t_;
    // fill43/T69: 连发/首次延迟换算成帧。默认 180ms 一格；帧率低时自动退化到 1 帧。
    int dpad_step_frames() const {
        if (dpad_repeat_fixed_) return dpad_repeat_;
        double ms = frame_ms_est_ > 1.0 ? frame_ms_est_ : 16.0;
        int n = int(180.0 / ms + 0.5);
        return n < 1 ? 1 : (n > 60 ? 60 : n);
    }
    int dpad_step_y_ = 96;                // fill35: 标题项中心纵向间距 ~96
    int dpad_step_x_ = 160;               // fill35: 横向步长
    bool dpad_cfg_ = false;
    bool dpad_held_[4] = {false, false, false, false};   // Up/Down/Left/Right
    uint64_t dpad_next_[4] = {0, 0, 0, 0};
    uint64_t last_pointer_move_ = 0;
    uint64_t next_pad_click_frame_ = 0;
    std::string pending_click_name_;
    bool sdl_zl_ = false, sdl_zr_ = false;   // SDL 扳机边沿（PC）
    bool no_mouse_ = false;                  // fill34 取证: PC 上忽略 SDL 鼠标（复现 Switch 指针）
    // fill34: 滚轮事件 → _MOUSE_U/_MOUSE_D（VM 之前从未被喂过）；一帧脉冲
    bool wheel_u_frame_ = false, wheel_d_frame_ = false;
    uint64_t wheel_at_ = 0;
    int wheel_dir_ = 0;
    bool wheel_cfg_ = false;
    bool hover_armed_ = false;   // fill11 两拍制: 已悬停, 下一拍按下
    uint32_t auto_left_ = 0, key_left_ = 0, last_click_ = 0, sweep_ = 0;
};

// fill20（Switch）: 大卷按需装载名单。fill27: env YURIS_LAZY_VOL 优先；未设置时
// 读 config.json 的 lazy_volumes（package.py --lazy 写入）。命中的卷不进内存，
// 改由 VFS 文件后端按需 seek 读条目。
static bool vol_is_lazy(const Config& cfg, const std::string& name) {
    const char* v = std::getenv("YURIS_LAZY_VOL");
    std::string list = v ? std::string(v) : std::string();
    if (list.empty()) {
        for (size_t i = 0; i < cfg.lazy_volumes.size(); ++i) {
            if (i) list += ',';
            list += cfg.lazy_volumes[i];
        }
    }
    if (list.empty()) return false;
    for (size_t p = 0; p <= list.size();) {
        size_t q = list.find(',', p);
        std::string tok = list.substr(p, q == std::string::npos ? std::string::npos : q - p);
        if (!tok.empty() && name.find(tok) != std::string::npos) return true;
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return false;
}

static std::vector<VolumeFile> open_volumes(const Config& cfg, const std::string& root) {
    std::vector<VolumeFile> vols;
    for (const auto& vol : cfg.volumes) {
        if (vol_is_lazy(cfg, vol)) {
            std::cerr << "[run] lazy volume (skip full load): " << vol << "\n";
            continue;
        }
        std::string full = root + "/" + vol;
        try {
            VolumeFile vf;
            vf.name = vol;
            vf.raw = read_file(full);
            vf.arc = ypf::read(vf.raw, ypf::Variant::for_version(cfg.engine_version));
            std::cerr << "[run] volume " << vol << " (full, " << vf.raw.size()
                      << "B, entries=" << vf.arc.entries.size() << ")\n";
            vols.push_back(std::move(vf));
        } catch (const std::exception& e) {
            std::cerr << "volume load failed: " << vol << ": " << e.what() << "\n";
        }
    }
    return vols;
}

static Bytes fetch(const std::vector<VolumeFile>& vols, const std::string& vpath) {
    for (const auto& v : vols) {
        const ypf::Entry* e = v.arc.find(vpath);
        if (e) return ypf::entry_plain(v.raw, *e);
    }
    throw std::runtime_error("not found in volumes: " + vpath);
}

static std::vector<std::pair<std::string, Bytes>> list_ysbin(const std::vector<VolumeFile>& vols) {
    std::set<std::string> names;
    for (const auto& v : vols)
        for (const auto& e : v.arc.entries)
            if (e.name.compare(0, 6, "ysbin\\") == 0) names.insert(e.name);
    std::vector<std::pair<std::string, Bytes>> out;
    for (const auto& n : names) out.emplace_back(n, fetch(vols, n));
    return out;
}

static bool is_script_name(const std::string& base) {
    // ystNNNNN.ybn（12 字节, NNNNN 全数字）——排除 yst_list.ybn / yst.ybn
    if (base.size() != 12 || base.compare(0, 3, "yst") != 0 || base.compare(8, 4, ".ybn") != 0)
        return false;
    for (int i = 3; i < 8; ++i) if (!isdigit(static_cast<unsigned char>(base[i]))) return false;
    return true;
}

static ystb::CommandMap build_cmap(const meta::Yscm& yscm, std::vector<std::string>& names) {
    for (const auto& c : yscm.cmds) names.push_back(c.name);
    return ystb::CommandMap::from_names(names);
}

static int run_selfcheck(const Config& cfg, const std::string& root) {
    auto vols = open_volumes(cfg, root);
    if (vols.empty()) { std::cerr << "no volumes\n"; return 2; }
    auto ysbin = list_ysbin(vols);
    meta::Yscm yscm = meta::Yscm::parse(fetch(vols, cfg.yscm_path));
    std::vector<std::string> names;
    auto cmap = build_cmap(yscm, names);

    int ok = 0, total = 0;
    std::vector<std::string> fail;
    for (const auto& [name, plain] : ysbin) {
        std::string base = name.substr(6);   // 去 "ysbin\"
        if (!is_script_name(base)) continue;
        ++total;
        try {
            auto y = ystb::parse(plain, cfg.ystb_key, cfg.ystb_encrypted, cmap);
            Bytes re = ystb::serialize(y);
            if (re == plain) ++ok;
            else fail.push_back(base);
        } catch (const std::exception& e) {
            fail.push_back(base + " (" + e.what() + ")");
        }
    }
    std::cout << "{\"selfcheck\": {\"ok\": " << ok << ", \"total\": " << total << ", \"fail\": [";
    for (size_t i = 0; i < fail.size(); ++i) std::cout << (i ? ", " : "") << "\"" << fail[i] << "\"";
    std::cout << "]}}\n";

    // 元数据 7 件套：解析 → 重序列化 → 与原解压字节比对
    const char* metas[] = {"ysc.ybn","yscfg.ybn","yse.ybn","ysl.ybn","yst_list.ybn","yst.ybn","ysv.ybn"};
    std::cout << "{";
    bool first = true;
    for (const char* m : metas) {
        std::string vp = std::string("ysbin\\") + m;
        bool identical = false, consumed = false;
        try {
            Bytes plain = fetch(vols, vp);
            std::string f = m;
            Bytes re;
            if (f == "ysc.ybn")      { auto v = meta::Yscm::parse(plain); re = v.serialize(); }
            else if (f == "yscfg.ybn"){ auto v = meta::Yscf::parse(plain); re = v.serialize(); }
            else if (f == "yse.ybn") { auto v = meta::Yse::parse(plain);  re = v.serialize(); }
            else if (f == "ysl.ybn") { auto v = meta::Yslb::parse(plain); re = v.serialize(); }
            else if (f == "yst_list.ybn"){ auto v = meta::Ystl::parse(plain); re = v.serialize(); }
            else if (f == "yst.ybn") { auto v = meta::Ystd::parse(plain); re = v.serialize(); }
            else                     { auto v = meta::Ysvr::parse(plain); re = v.serialize(); }
            identical = (re == plain);
            consumed = true;
        } catch (const std::exception& e) {
            std::cerr << "meta " << m << ": " << e.what() << "\n";
        }
        std::cout << (first ? "" : ", ") << "\"" << m << "\": {\"reemit_identical\": "
                  << (identical ? "true" : "false") << ", \"consumed_exact\": "
                  << (consumed ? "true" : "false") << "}";
        first = false;
    }
    std::cout << "}\n";
    return (ok == total && total > 0) ? 0 : 1;
}

static int run_disasm_all(const Config& cfg, const std::string& root, const std::string& out_path) {
    auto vols = open_volumes(cfg, root);
    auto ysbin = list_ysbin(vols);
    meta::Yscm yscm = meta::Yscm::parse(fetch(vols, cfg.yscm_path));
    std::vector<std::string> names;
    auto cmap = build_cmap(yscm, names);
    std::string out;
    for (const auto& [name, plain] : ysbin) {
        std::string base = name.substr(6);
        if (!is_script_name(base)) continue;
        try {
            auto y = ystb::parse(plain, cfg.ystb_key, cfg.ystb_encrypted, cmap);
            out += ystb::disasm(y, base, names);
        } catch (const std::exception& e) {
            std::cerr << "disasm " << base << ": " << e.what() << "\n";
        }
    }
    write_file(out_path, Bytes(out.begin(), out.end()));
    std::cout << "disasm written: " << out_path << "\n";
    return 0;
}

// ---- --run：headless VM（启动入口 → 标题场景） ----
// fill26/T52: PC/Switch 共用静态 CP932 表（tools/gen_cp932_table.py 生成）。
// 不用 MultiByteToWideChar/libiconv（devkitPro 无 Shift_JIS），只影响显示层。
static std::string cp932_to_utf8(const uint8_t* p, size_t n) {
    return ynx::cp932_to_utf8_builtin(p, n);
}

static std::string gbk_to_utf8(const Bytes& table, const uint8_t* data, size_t size) {
    std::string text;
    text.reserve(size);
    for (size_t i = 0; i < size;) {
        const uint8_t lead = data[i++];
        if (lead < 0x80) {
            text.push_back(char(lead));
            continue;
        }
        uint16_t code = lead == 0x80 ? 0x20AC : 0xFFFD;
        if (lead >= 0x81 && lead <= 0xFE && i < size) {
            const uint8_t trail = data[i];
            if (trail >= 0x40 && trail <= 0xFE && trail != 0x7F) {
                ++i;
                const size_t offset = 2 * ((lead - 0x81) * 190 + trail - 0x40 - (trail > 0x7F));
                const auto glyph = rd_u16(table.data() + offset);
                if (glyph) code = glyph;
            }
        }
        if (code < 0x800) {
            text.push_back(char(0xC0 | (code >> 6)));
        } else {
            text.push_back(char(0xE0 | (code >> 12)));
            text.push_back(char(0x80 | ((code >> 6) & 0x3F)));
        }
        text.push_back(char(0x80 | (code & 0x3F)));
    }
    return text;
}

// fill18/T41: BT 层 id → 槽位名（去状态前缀与末尾状态数字）; 非 BT 层返回空。
// 层 id 构成 = "BT.<STATE>" + 1216[slot] + <状态数字>（0:2290 实证：
// "BT.OFF" + "ES.TITLE.BTN.START=1=" + "1"）。槽位名集合用于判活。
static std::string bt_slot_name(const std::string& id) {
    if (id.compare(0, 3, "BT.") != 0) return {};
    static const char* pfx[] = {"BT.ONOVER", "BT.ONOV", "BT.OVER", "BT.NA",
                                "BT.OFF", "BT.ON", "BT.MASK"};
    for (const char* p : pfx) {
        size_t n = std::strlen(p);
        if (id.compare(0, n, p) == 0) {
            std::string rest = id.substr(n);
            if (!rest.empty()) rest.pop_back();   // 末尾状态数字
            return rest;
        }
    }
    return {};
}

static int run_vm(const Config& cfg, const std::string& root,
                  const std::string& trace_path, uint64_t max_steps,
                  const std::string& coverage_path, const std::string& entry,
                  uint64_t max_frames, bool video,
                  const std::string& save_file, const std::string& load_file,
                  const std::string& save_dir, uint64_t autoclick_ms, uint64_t autoclick_delay_ms,
                  const std::string& font_path) {
    auto vols = open_volumes(cfg, root);
    if (vols.empty()) { std::cerr << "no volumes\n"; return 2; }
    auto ysbin = list_ysbin(vols);
    meta::Yscm yscm = meta::Yscm::parse(fetch(vols, cfg.yscm_path));
    meta::Ysvr ysvr = meta::Ysvr::parse(fetch(vols, "ysbin\\ysv.ybn"));
    meta::Ystl ystl = meta::Ystl::parse(fetch(vols, "ysbin\\yst_list.ybn"));
    meta::Yslb yslb = meta::Yslb::parse(fetch(vols, "ysbin\\ysl.ybn"));
    // fill38 诊断：YURIS_LABELS=substr → 打印匹配的脚本标签（定位 es.TIP/工具栏更新函数）
    if (const char* lf = std::getenv("YURIS_LABELS")) {
        std::string sub = lf;
        for (const auto& l : yslb.labels)
            if (l.name.find(sub) != std::string::npos)
                std::cerr << "[label] " << l.name << " iscr=" << l.iscr
                          << " pc=" << l.pos << "\n";
    }
    std::vector<std::string> names;
    auto cmap = build_cmap(yscm, names);

    vm::Vm vm(yscm, ysvr, ystl, yslb);
    vm.set_root_dir(root);            // FILEINFO 解析根（fill11, headless/video 两条路径都设）
    vm.set_save_dir(save_dir);        // fill15: headless 也按 --save-dir（此前只 video 路径设）
    std::filesystem::create_directories(save_dir);
    // YSCF(projectconfig 编译产物) → 引擎原生环境量播种（屏幕尺寸/调试模式）
    {
        meta::Yscf yscf = meta::Yscf::parse(fetch(vols, "ysbin\\yscfg.ybn"));
        vm.seed_engine_env(int(yscf.screen_w), int(yscf.screen_h), int(yscf.debug_mode));
        std::cerr << "[run] yscf screen=" << yscf.screen_w << "x" << yscf.screen_h
                  << " debug=" << yscf.debug_mode << "\n";
    }
    int loaded = 0;
    for (const auto& [name, plain] : ysbin) {
        std::string base = name.substr(6);
        if (!is_script_name(base)) continue;
        uint32_t iscr = uint32_t(std::stoi(base.substr(3, 5)));
        try {
            auto y = ystb::parse(plain, cfg.ystb_key, cfg.ystb_encrypted, cmap);
            vm.load_script(iscr, std::move(y));
            ++loaded;
        } catch (const std::exception& e) {
            std::cerr << "vm load " << base << ": " << e.what() << "\n";
        }
    }
    // 轨迹落地（YURIS_NOTE_ONLY=1: 只记 note/文本行, 丢逐步行——长跑验收取证用, fill8）
    std::ofstream tf;
    std::ostream* tr = &std::cout;
    if (!trace_path.empty()) { tf.open(trace_path, std::ios::binary | std::ios::trunc); tr = &tf; }
    vm::Vm::Hooks hooks;
    bool note_only = forensics::env_flag("YURIS_NOTE_ONLY");
    bool quiet = forensics::env_flag("YURIS_QUIET");   // fill20: Switch 长跑只留状态行
    // fill21: --trace NUL = 丢弃轨迹 → 不装 line 钩子（trace_on_=false）。此前仍每步构造
    // 完整轨迹串再写 NUL，是纯 VM 步速的最大单项开销。
    const bool trace_nul = (trace_path == "NUL");
    if (!trace_nul && !quiet) {
        hooks.line = [tr, note_only, quiet](const std::string& s) {
            if (quiet) return;                                   // 丢弃逐步轨迹
            if (note_only && s.compare(0, 1, "#") == 0) return;   // 逐步行丢弃
            *tr << s << "\n";
        };
    }
    hooks.note = [tr, quiet](const std::string& s) {
        if (quiet) return;                                   // 丢弃注记（保留 [video]/[run] 状态行）
        // 轨迹注记过滤（fill13 取证）: YURIS_TRACE_KEEP=子串1,子串2 → 只保留含任一子串的注记。
        // 长跑 trace 曾达数百 MB（每条 LET/IF 都记），按需裁剪；未设置时行为不变。
        static const std::string keep = [] {
            const char* k = std::getenv("YURIS_TRACE_KEEP");
            return k ? std::string(k) : std::string();
        }();
        if (!keep.empty()) {
            bool hit = false;
            for (size_t p = 0; p <= keep.size();) {
                size_t q = keep.find(',', p);
                std::string tok = keep.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!tok.empty() && s.find(tok) != std::string::npos) { hit = true; break; }
                if (q == std::string::npos) break;
                p = q + 1;
            }
            if (!hit) return;
        }
        *tr << "  .. " << s << "\n";
    };
    hooks.cp932 = [](const uint8_t* p, size_t n) { return cp932_to_utf8(p, n); };
    if (cfg.gbk_text) {
        auto table = std::make_shared<Bytes>(read_file(root + "/gbk-table.bin"));
        if (table->size() != 126 * 190 * 2) throw std::runtime_error("invalid GBK table size");
        hooks.cp932 = [table](const uint8_t* data, size_t size) { return gbk_to_utf8(*table, data, size); };
        hooks.word_text = [table, &cfg](uint32_t script, const uint8_t* data, size_t size) {
            const auto& japanese = cfg.cp932_word_scripts;
            return std::find(japanese.begin(), japanese.end(), script) != japanese.end()
                ? cp932_to_utf8(data, size) : gbk_to_utf8(*table, data, size);
        };
    }
    vm.set_hooks(hooks);
    // fill21: 轨迹丢弃（NUL）或 quiet 时关闭注记串构造（热路径；注记不可见）
    vm.set_notes_enabled(!(quiet || trace_path == "NUL"));
    vm.set_max_steps(max_steps);
    vm.set_max_frames(max_frames);
    if (const char* fq = std::getenv("YURIS_FRAME_QUOTA"))
        vm.set_frame_quota(size_t(std::strtoull(fq, nullptr, 10)));   // 取证旋钮（fill12）
    // 验收旋钮（fill8）: 标题到达即停是 boot 里程碑判据; 可玩闭环验收要"标题→点击→
    // 对话"一路走下去, 置 YURIS_NO_TITLE_STOP=1 把标题路径标记换成永不匹配串。
    if (forensics::env_flag("YURIS_NO_TITLE_STOP"))
        vm.set_title_path_marker("\x01no-title-stop\x01");

    // --video: gfx/audio 接线（DisplayHooks -> VFS -> SDL2）
    std::unique_ptr<gfx::Renderer> renderer;
    std::unique_ptr<audio::AudioManager> audio_mgr;
    std::unique_ptr<Vfs> vfs;
    int tex_miss = 0;
    int snd_loads = 0, snd_plays = 0;
    // 生命周期须覆盖 set_display 的共享 DisplayHooks：钩子 lambda 按引用捕获以下对象，
    // 必须与钩子同寿（声明在 video 块内 → 块退出即析构 → use-after-scope，曾致 SIGSEGV）。
    std::unordered_map<std::string, std::string> gfx_base;   // CG basename → VFS 路径
    uint64_t rescan_count = 0;
    std::function<bool(const std::string&, std::string&)> resolve_gfx;
    std::function<bool(const std::string&, std::string&, std::vector<uint8_t>&)> resolve_snd;
    bool no_gfx = forensics::env_flag("YURIS_NO_GFX");
    // ---- 填充#4: 真实输入桥 / backlog / 存档目录 ----
    std::shared_ptr<SdlInputProvider> sdl_input;      // video 模式替换 FakeInputProvider
    bool backlog_open_ = false;
    if (video) {
        sdl_input = std::make_shared<SdlInputProvider>();
        sdl_input->autoclick_ms = autoclick_ms;
        sdl_input->autoclick_delay_ms = uint32_t(autoclick_delay_ms);
        if (const char* ka = std::getenv("YURIS_KB_AUTOCLICK"))   // fill13: 键盘专用自动推进（验收）
            sdl_input->key_adv_ms = std::strtoull(ka, nullptr, 10);
        if (const char* af = std::getenv("YURIS_AUTOCLICK_FRAMES")) {  // fill21: 帧驱动确定性输入
            // 复用点击验收路径（标题 940,200 / 对话正文区 640,450），周期以帧计
            uint64_t n = std::strtoull(af, nullptr, 10);
            if (n > 0) {
                SdlInputProvider::InModeClick a;
                a.mode = "ES.TITLE"; a.x = 940; a.y = 200; a.period = n; a.left = 1000000;
                sdl_input->click_in_mode.push_back(a);
                a.mode = "ES.GAMEMAIN"; a.x = 640; a.y = 450;
                sdl_input->click_in_mode.push_back(a);
            }
        }
        if (const char* kat = std::getenv("YURIS_KEY_AT")) {      // fill14: 定帧合成按键（验收）
            std::string s(kat); size_t p = 0;
            while (p < s.size()) {
                size_t q = s.find(',', p);
                std::string tok = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
                unsigned long long f = 0, h = 3; int vk = -1;
                if (std::sscanf(tok.c_str(), "%llu:%d:%llu", &f, &vk, &h) == 3 &&
                    ((vk >= 0 && vk < 256) || (vk >= 1000 && vk <= 1013)))
                    sdl_input->key_at.emplace_back(uint64_t(f), vk, uint32_t(h));
                if (q == std::string::npos) break;
                p = q + 1;
            }
        }
        if (const char* cat = std::getenv("YURIS_CLICK_AT")) {     // fill14: 定帧定点点按（验收）
            std::string s(cat); size_t p = 0;
            while (p < s.size()) {
                size_t q = s.find(',', p);
                std::string tok = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
                unsigned long long f = 0; int x = 0, y = 0;
                if (std::sscanf(tok.c_str(), "%llu:%d:%d", &f, &x, &y) == 3)
                    sdl_input->click_at.emplace_back(uint64_t(f), x, y);
                if (q == std::string::npos) break;
                p = q + 1;
            }
        }
        if (const char* rct = std::getenv("YURIS_RCLICK_AT")) {   // fill29: 定帧合成右键
            sdl_input->rclick_at = std::strtoull(rct, nullptr, 10);
        }
        if (const char* cu = std::getenv("YURIS_CLICK_UNTIL_MODE")) {   // fill16 验收
            std::string s2(cu); size_t p2 = 0;
            while (p2 < s2.size()) {
                size_t q2 = s2.find(',', p2);
                std::string tok = s2.substr(p2, q2 == std::string::npos ? std::string::npos : q2 - p2);
                size_t c1 = tok.find(':');
                size_t c2p = c1 == std::string::npos ? std::string::npos : tok.find(':', c1 + 1);
                size_t c3 = c2p == std::string::npos ? std::string::npos : tok.find(':', c2p + 1);
                if (c3 != std::string::npos) {
                    SdlInputProvider::UntilClick u;
                    u.mode = tok.substr(0, c1);
                    u.x = std::atoi(tok.substr(c1 + 1, c2p - c1 - 1).c_str());
                    u.y = std::atoi(tok.substr(c2p + 1, c3 - c2p - 1).c_str());
                    u.period = std::strtoull(tok.substr(c3 + 1).c_str(), nullptr, 10);
                    if (u.period == 0) u.period = 120;
                    sdl_input->click_until.push_back(u);
                }
                if (q2 == std::string::npos) break;
                p2 = q2 + 1;
            }
        }
        if (const char* ci = std::getenv("YURIS_CLICK_IN_MODE")) {      // fill16 验收
            std::string s2(ci); size_t p2 = 0;
            while (p2 < s2.size()) {
                size_t q2 = s2.find(',', p2);
                std::string tok = s2.substr(p2, q2 == std::string::npos ? std::string::npos : q2 - p2);
                size_t c1 = tok.find(':');
                size_t c2p = c1 == std::string::npos ? std::string::npos : tok.find(':', c1 + 1);
                size_t c3 = c2p == std::string::npos ? std::string::npos : tok.find(':', c2p + 1);
                size_t c4 = c3 == std::string::npos ? std::string::npos : tok.find(':', c3 + 1);
                if (c4 != std::string::npos) {
                    SdlInputProvider::InModeClick u;
                    u.mode = tok.substr(0, c1);
                    u.x = std::atoi(tok.substr(c1 + 1, c2p - c1 - 1).c_str());
                    u.y = std::atoi(tok.substr(c2p + 1, c3 - c2p - 1).c_str());
                    u.period = std::strtoull(tok.substr(c3 + 1, c4 - c3 - 1).c_str(), nullptr, 10);
                    u.left = std::atoi(tok.substr(c4 + 1).c_str());
                    if (u.period == 0) u.period = 120;
                    if (u.left <= 0) u.left = 1;
                    sdl_input->click_in_mode.push_back(u);
                }
                if (q2 == std::string::npos) break;
                p2 = q2 + 1;
            }
        }
        if (const char* ku = std::getenv("YURIS_KEY_UNTIL_MODE")) {     // fill16 验收
            std::string s2(ku); size_t p2 = 0;
            while (p2 < s2.size()) {
                size_t q2 = s2.find(',', p2);
                std::string tok = s2.substr(p2, q2 == std::string::npos ? std::string::npos : q2 - p2);
                size_t c1 = tok.find(':');
                size_t c2p = c1 == std::string::npos ? std::string::npos : tok.find(':', c1 + 1);
                if (c2p != std::string::npos) {
                    SdlInputProvider::UntilKey k;
                    k.mode = tok.substr(0, c1);
                    k.vk = std::atoi(tok.substr(c1 + 1, c2p - c1 - 1).c_str());
                    k.period = std::strtoull(tok.substr(c2p + 1).c_str(), nullptr, 10);
                    if (k.period == 0) k.period = 60;
                    sdl_input->key_until.push_back(k);
                }
                if (q2 == std::string::npos) break;
                p2 = q2 + 1;
            }
        }
        // fill24: 延迟 in-mode 点击（每行 mode:x:y:period:count:start）
        if (const char* im = std::getenv("YURIS_IMCLICK")) {
            std::string s2(im); size_t p2 = 0;
            while (p2 <= s2.size()) {
                size_t q2 = s2.find(';', p2);
                std::string tok = s2.substr(p2, q2 == std::string::npos ? std::string::npos : q2 - p2);
                if (!tok.empty()) {
                    int v[5] = {0, 0, 0, 0, 0};
                    size_t c1 = tok.find(':');
                    if (c1 != std::string::npos) {
                        std::string mode = tok.substr(0, c1);
                        size_t k = c1 + 1;
                        int n = 0;
                        while (n < 5 && k <= tok.size()) {
                            size_t c2 = tok.find(':', k);
                            std::string num = tok.substr(k, c2 == std::string::npos ? std::string::npos : c2 - k);
                            v[n++] = std::atoi(num.c_str());
                            if (c2 == std::string::npos) break;
                            k = c2 + 1;
                        }
                        SdlInputProvider::InModeClick u;
                        u.mode = mode; u.x = v[0]; u.y = v[1];
                        u.period = v[2] > 0 ? uint64_t(v[2]) : 60;
                        u.left = v[3] > 0 ? v[3] : 1;
                        u.next = v[4] > 0 ? uint64_t(v[4]) : 0;
                        sdl_input->click_in_mode.push_back(u);
                    }
                }
                if (q2 == std::string::npos) break;
                p2 = q2 + 1;
            }
        }
        if (const char* pu = std::getenv("YURIS_PAGEUP_AT"))
            sdl_input->pageup_at = std::strtoull(pu, nullptr, 10);
        if (const char* pl = std::getenv("YURIS_PAGEUP_AFTER"))   // fill13: 累计行数触发 backlog
            sdl_input->pageup_after_lines = size_t(std::strtoull(pl, nullptr, 10));
        // 活矩形: es.BT.MOUSECHECK 的命中矩形缓存（var1489=x, var1490=y——语料 0:2360-2363 实证）
        sdl_input->live_rect = [&vm, &cfg]() -> std::pair<int,int> {
            int64_t x = vm.vars().get_scalar(cfg.shell_var(1489)).as_int();
            int64_t y = vm.vars().get_scalar(cfg.shell_var(1490)).as_int();
            return { (int)x, (int)y };
        };
        // 当前模式（var1046 = "ES.FIRST"/"ES.TITLE"/"ES.GAMEMAIN" 等）——fill11 扫掠选点
        // fill13: es.ERIS 分派循环每轮把 1046 清空（8:20），故 1046 大多为空；1047 由
        // es.S.GO/es.S.GOSUB/es.S.RETURN 同步为"当前屏幕名"且不被清空 → 优先 1047。
        const auto gallery_screen = [](const std::string& name) {
            return name == "ES.CGMODE" || name == "ES.RPMODE";
        };
        // Some ERIS builds push CONFIG on the screen stack. In those builds
        // the overlay name can survive RETURN, even after starting a new game.
        auto config_on_stack = std::make_shared<bool>(false);
        sdl_input->mode_get = [&vm, &cfg, gallery_screen, config_on_stack]() -> std::string {
            // fill17: 1047 只覆盖 S.GO 栈屏；CONFIG/CGMODE 等以 1211 记当前屏幕。
            // 组合三者在场名（截图/条件点击/扫掠共用），空段跳过。
            std::string m = vm.vars().get_scalar(cfg.shell_var(1046)).as_str();
            std::string a = vm.vars().get_scalar(cfg.shell_var(1047)).as_str();
            std::string b = vm.vars().get_scalar(cfg.shell_var(1211)).as_str();
            // The script can leave the previous stack screen in 1211 after RETURN.
            if (a == "ES.CONFIG") *config_on_stack = true;
            const bool stack_screen = (*config_on_stack && b == "ES.CONFIG") ||
                                      b == "ES.QSAVE" || b == "ES.QLOAD" || b == "ES.QLOADCONF" ||
                                      b == "ES.TITLE" || b == "ES.SAVE" || b == "ES.LOAD" ||
                                      b == "ES.SAVECONF" || b == "ES.LOADCONF" || b == "ES.LOG" || gallery_screen(b);
            if (stack_screen && !a.empty() && a != b && m != b) b.clear();
            if (!a.empty()) { if (!m.empty()) m += "|"; m += a; }
            if (!b.empty()) { if (!m.empty()) m += "|"; m += b; }
            return m;
        };
        sdl_input->active_menu = [&vm, &cfg, gallery_screen, config_on_stack]() -> std::string {
            const auto screen = vm.vars().get_scalar(cfg.shell_var(1047)).as_str();
            const auto overlay = vm.vars().get_scalar(cfg.shell_var(1211)).as_str();
#ifdef YNX_MAID_READABLE
            if (screen=="ES.QSAVE" || screen=="ES.QLOAD" || screen=="ES.QLOADCONF") return screen;
#endif
            if (screen == "ES.TITLE") return screen;
            if (overlay == "ES.LOGJUMPCONF" || screen == "ES.LOGJUMPCONF")
                return std::string("ES.LOGJUMPCONF");
            auto supported = [](const std::string& name) {
                return name == "ES.SAVE" || name == "ES.LOAD" ||
                       name == "ES.SAVECONF" || name == "ES.LOADCONF" || name == "ES.LOG";
            };
            if (supported(screen)) return screen;
            if (screen.empty() && supported(overlay)) return overlay;
            if (screen == "ES.GAMEMAIN" &&
                (overlay.empty() || overlay == screen || overlay == "ES.TITLE" ||
                 overlay=="ES.QSAVE" || overlay=="ES.QLOAD" || overlay=="ES.QLOADCONF" ||
                 supported(overlay) || gallery_screen(overlay) ||
                 (*config_on_stack && overlay == "ES.CONFIG" &&
                  vm.vars().get_scalar(cfg.shell_var(1046)).as_str() != overlay)))
                return screen;
            return {};
        };
        // fill37: [click] 诊断的 VM 变量探针（slot 反查 / 门控位）
        sdl_input->var_i = [&vm, &cfg](int i, int k) { return vm.vars().get(cfg.shell_var(i), k).as_int(); };
        sdl_input->var_s = [&vm, &cfg](int i, int k) { return vm.vars().get(cfg.shell_var(i), k).as_str(); };
        vm.set_input(sdl_input);
#ifdef __SWITCH__
        vm.set_wall_clock_wait(true);
#endif
        vm.set_save_dir(save_dir);
        vm.set_root_dir(root);            // FILEINFO 解析根（fill11）
        std::filesystem::create_directories(save_dir);
        if (!load_file.empty()) {
            if (vm.load_state_file(load_file))
                std::cerr << "[run] loaded state: " << load_file << "\n";
            else { std::cerr << "[run] load state FAILED: " << load_file << "\n"; return 2; }
        }
    }
    if (video) {
        // 取证旋钮: SKIP_SDL=不建窗口/音频; SKIP_FIND=resolve 不查 VFS; SKIP_SCAN=gfx_base 置空
        bool skip_sdl  = forensics::env_flag("YURIS_SKIP_SDL");
        bool skip_find = forensics::env_flag("YURIS_SKIP_FIND");
        bool skip_scan = forensics::env_flag("YURIS_SKIP_SCAN");
        vfs = std::make_unique<Vfs>();
        auto var = ypf::Variant::for_version(cfg.engine_version);
        bool skip_gfxvol = forensics::env_flag("YURIS_NO_GFXVOL");
        // fill20: 按 config 卷序注册；lazy 卷走文件后端（头部+条目表驻留，条目按需读）
        for (const auto& volname : cfg.volumes) {
            if (skip_gfxvol && volname.find("Graphics") != std::string::npos) {
                std::cerr << "[video] skip Graphics volume (bisect)\n";
                continue;
            }
            if (vol_is_lazy(cfg, volname)) {
                try {
                    vfs->adopt_file_volume(volname, root + "/" + volname, var);
                    std::cerr << "[video] file volume " << volname << " (lazy, entries="
                              << vfs->volumes().back().arc->entries.size() << ")\n";
                } catch (const std::exception& e) {
                    std::cerr << "[video] file volume failed: " << volname << ": " << e.what() << "\n";
                }
                continue;
            }
            for (const auto& vol : vols)
                if (vol.name == volname) { vfs->adopt_volume(vol.name, vol.arc, vol.raw); break; }
        }
        int sw = 1280, sh = 720;
        try {
            meta::Yscf yscfv = meta::Yscf::parse(fetch(vols, "ysbin\\yscfg.ybn"));
            sw = int(yscfv.screen_w); sh = int(yscfv.screen_h);
        } catch (...) {}
        if (sdl_input) {
            sdl_input->screen_width = sw;
            sdl_input->screen_height = sh;
        }
        renderer = skip_sdl ? nullptr : std::make_unique<gfx::Renderer>();
        if (renderer && !renderer->init(sw, sh, "yuris-nx --video")) {
            std::cerr << "[video] renderer init failed";
            renderer.reset();
        }
        // ---- 填充#4: 文本字体（回退链: --font > 游戏目录/pac TTF > msgothic > meiryo; 记 §8） ----
        if (renderer) {
            std::vector<std::string> font_cands;
            if (!font_path.empty()) font_cands.push_back(font_path);
#ifdef _WIN32
            WIN32_FIND_DATAA fd;
            HANDLE fh = FindFirstFileA((root + "/*.ttf").c_str(), &fd);
            if (fh != INVALID_HANDLE_VALUE) {
                font_cands.push_back(root + "/" + fd.cFileName);
                FindClose(fh);
            }
            font_cands.push_back("C:\\Windows\\Fonts\\msgothic.ttc");
            font_cands.push_back("C:\\Windows\\Fonts\\meiryo.ttc");
#else
            // fill20: 非 Windows（Switch）字体回退——游戏根目录 *.ttf/*.ttc（枚举）+ 预设路径。
            // 游戏本身不带字体（fill4 结论），缺字体只影响我们的文本覆盖层，不影响画面/立绘。
            {
                std::error_code ec;
                for (const auto& de : std::filesystem::directory_iterator(root, ec)) {
                    std::string p = de.path().string();
                    std::string low = p;
                    for (auto& c : low) c = char(std::tolower((unsigned char)c));
                    if (low.size() > 4 &&
                        (low.compare(low.size() - 4, 4, ".ttf") == 0 ||
                         low.compare(low.size() - 4, 4, ".ttc") == 0 ||
                         low.compare(low.size() - 4, 4, ".otf") == 0))
                        font_cands.push_back(p);
                }
            }
            font_cands.push_back("sdmc:/switch/yuris-nx/font.ttf");
            font_cands.push_back("sdmc:/switch/yuris-nx/font.ttc");
#endif
            bool font_ok = false;
            for (const auto& f : font_cands)
                if (renderer->init_text(f.c_str(), 24)) {
                    std::cerr << "[video] font: " << f << "\n";
                    font_ok = true;
                    break;
                }
            if (!font_ok) std::cerr << "[video] no TTF font found — text rendering off\n";
        }
        if (!skip_sdl && std::getenv("YURIS_NO_AUDIO") == nullptr) {
            audio_mgr = std::make_unique<audio::AudioManager>();
            if (!audio_mgr->init()) {
                // fill38: 失败回退静音（audio_mgr 置空）；原因由 audio.cpp 打印
                std::cerr << "[video] audio init failed — mute fallback\n";
                audio_mgr.reset();
            } else {
                std::cerr << "[video] audio ok backend=sdl2_mixer\n";
            }
        } else std::cerr << "[video] audio disabled (YURIS_NO_AUDIO)\n";

        // CG FILE 名 -> VFS 解析（原样/加 .png/按 basename 查索引）
        // 注意: 存 VFS 路径副本（字符串），不存 Entry 指针（曾出现 RB-tree 节点损坏）
        // gfx_base/resolve_gfx/resolve_snd/no_gfx 本体声明在 video 块外（run_vm 作用域）:
        // 钩子 lambda 按引用捕获它们，若声明在块内则块退出即析构 → use-after-scope
        // （6.5MB 大块释放即去映射，首个 CG resolve 即 SIGSEGV，见 REPORT-assets-fill3）。
        if (!skip_scan) for (const auto& vol : vfs->volumes())
            for (const auto& e : vol.arc->entries) {
                std::string nm = e.name;
                size_t slash = nm.find_last_of("\\/");
                if (slash != std::string::npos) nm = nm.substr(slash + 1);
                // 键=去扩展名（脚本的 CG FILE 无扩展名; 值=卷内全名——否则 basename 比较永不命中）
                size_t dot = nm.rfind('.');
                if (dot != std::string::npos && nm.size() - dot <= 4) nm = nm.substr(0, dot);
                for (auto& c : nm) c = char(std::toupper(unsigned(c)));
                gfx_base.try_emplace(std::move(nm), e.name);
            }
        resolve_gfx = [&gfx_base, &vfs, skip_find](const std::string& file, std::string& out_path) -> bool {
            if (skip_find) return false;   // 取证: 隔离 vfs->find 与 gfx_base 扫描
            auto try_one = [&](const std::string& cand) -> bool {
                std::string c = cand;
                for (auto& ch : c) if (ch == '/') ch = '\\';
                static const char* exts[] = {"", ".png", ".PNG"};
                // fill18/T41 修正: 先尝试全扩展的精确路径；basename 索引回退只在精确
                // 未命中时使用——否则 "cgsys/title/back"（无扩展首试）会命中 basename
                // 索引里同名的 cgsys\extra\back.png，标题背景被换成 EXTRA 图。
                for (const char* ext : exts) {
                    std::string full = c + ext;
                    if (vfs->find(full)) { out_path = full; return true; }
                }
                size_t slash = c.find_last_of("\\/");
                std::string bn = slash == std::string::npos ? c : c.substr(slash + 1);
                for (auto& ch : bn) ch = char(std::toupper(unsigned(ch)));
                const auto found = gfx_base.find(bn);
                if (found != gfx_base.end()) { out_path = found->second; return true; }
                return false;
            };
            if (try_one(file)) return true;
            // 状态后缀回退（fill8, 判定树路径 c 最小放行）: 语料按钮态图
            //（back_off/hair_off/tip_meswindow_off 等）在本游戏数据中不存在
            //（T29 清点 10 类 miss）——按钮命中链依赖 CGINFO[SX] 实测图像尺寸,
            // 商业版可玩 ⇒ 引擎对缺失态图按基础名出图（0-based VFS 解析族,
            // 同 resolve_audio 的 无扩展→.OGG→.WAV 链）。规则: 去掉末尾状态段
            // 重试; 长段优先防 _on 吞 _onover。
            static const char* states[] = {"_onover", "_leave", "_off", "_over", "_on", "_na"};
            std::string low = file;
            for (auto& ch : low) ch = char(std::tolower(unsigned(ch)));
            for (const char* st : states) {
                size_t n = std::strlen(st);
                if (low.size() > n && low.compare(low.size() - n, n, st) == 0) {
                    std::string base = file.substr(0, file.size() - n);
                    if (try_one(base)) return true;
                }
            }
            return false;
        };
        resolve_snd = [&](const std::string& file, std::string& out_path,
                          std::vector<uint8_t>& bytes) -> bool {
            if (vfs->resolve_audio(file, out_path, bytes)) return true;
            size_t slash = file.find_last_of("\\/");
            std::string bn = slash == std::string::npos ? file : file.substr(slash + 1);
            std::string rp; std::vector<uint8_t> b2;
            if (vfs->resolve_audio(bn, rp, b2)) { out_path = rp; bytes = b2; return true; }
            return false;
        };
        // 显示/声音钩子经 set_display（外层 DisplayHooks）; 轨迹钩子保持 set_hooks
        vm::DisplayHooks dh;
        // CG 尺寸查询（填充#4: CGINFO[SX/SY]→按钮 hit-test 几何）: PNG IHDR 头解析 + 缓存
        // Only images actually queried by scripts need CPU-readable pixels.
        dh.sample_rgba = [&vfs, &resolve_gfx, cache = std::map<std::string, std::shared_ptr<SDL_Surface>>{},
                          cached_bytes = size_t(0)](const std::string& file, int64_t x, int64_t y,
                                                   uint32_t& result) mutable {
            auto hit = cache.find(file);
            std::shared_ptr<SDL_Surface> pixels;
            if (hit != cache.end()) pixels = hit->second;
            else {
                std::string path;
                Bytes bytes;
                if (!resolve_gfx(file, path) || !vfs->read_plain(path, bytes) || bytes.empty()) return false;
                auto* stream = SDL_RWFromConstMem(bytes.data(), int(bytes.size()));
                auto* src = stream ? IMG_Load_RW(stream, 1) : nullptr;
                if (!src) return false;
                pixels.reset(SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_RGBA32, 0), SDL_FreeSurface);
                SDL_FreeSurface(src);
                if (!pixels) return false;
                size_t size = size_t(pixels->pitch) * pixels->h;
                constexpr size_t limit = 32 * 1024 * 1024;
                if (size <= limit) {
                    if (cached_bytes + size > limit) { cache.clear(); cached_bytes = 0; }
                    cache.emplace(file, pixels);
                    cached_bytes += size;
                }
            }
            if (x < 0 || y < 0 || x >= pixels->w || y >= pixels->h) return false;
            const auto* px = static_cast<const uint8_t*>(pixels->pixels) + y * pixels->pitch + x * 4;
            result = uint32_t(px[0]) | uint32_t(px[1]) << 8 | uint32_t(px[2]) << 16 | uint32_t(px[3]) << 24;
            return true;
        };
        dh.cg_size = [&vfs, &resolve_gfx, cg_size_cache = std::map<std::string, std::pair<int64_t, int64_t>>{}](
                           const std::string& vpath, int64_t& w, int64_t& h) mutable -> bool {
            auto it = cg_size_cache.find(vpath);
            if (it != cg_size_cache.end()) { w = it->second.first; h = it->second.second; return true; }
            std::vector<uint8_t> b;
            std::string rp2 = vpath;
            // 按钮脚本用相对路径（config/...）而卷内真名在 cgsys/config/ —— basename 解析回退
            if (!vfs || (!vfs->read_plain(vpath, b) &&
                         (!(resolve_gfx(vpath, rp2)) || !vfs->read_plain(rp2, b)))) {
                return false;
            }
            if (b.size() > 24 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') {
                w = (int64_t)(((uint32_t)b[16] << 24) | ((uint32_t)b[17] << 16) |
                              ((uint32_t)b[18] << 8) | (uint32_t)b[19]);
                h = (int64_t)(((uint32_t)b[20] << 24) | ((uint32_t)b[21] << 16) |
                              ((uint32_t)b[22] << 8) | (uint32_t)b[23]);
                cg_size_cache[rp2] = {w, h};
                if (rp2 != vpath) cg_size_cache[vpath] = {w, h};
                return w > 0 && h > 0;
            }
            return false;   // JPG 等: 按钮 CG 均为 PNG, 暂不解析（记 frozen-spec §8）
        };
        sdl_input->history_buttons = [&vm, sh, size_of = dh.cg_size] {
            std::vector<std::pair<int, gfx::SrcRect>> buttons;
            const auto& layers = vm.cg_layers();
            const auto rows = std::clamp<int64_t>(vm.vars().get_scalar(2442).as_int(), 0, 12) + 2;
            for (int row = 1; row <= rows; ++row) {
                for (bool jump : {false, true}) {
                    if (jump ? vm.vars().get(2463, row).as_int() <= 0
                             : vm.vars().get(2459, row).as_str().empty()) continue;
                    for (int state = 1; state <= 4; ++state) {
                        const auto it = layers.find(std::string(jump ? "LOG.JMP" : "LOG.VO") +
                                                    std::to_string(state) + std::to_string(row));
                        if (it == layers.end() || !it->second.visible || it->second.alpha <= 0 ||
                            it->second.x < 0 || it->second.y < 0 || it->second.y >= sh) continue;
                        const auto& layer = it->second;
                        int64_t w = 0, h = 0;
                        if (size_of(layer.file, w, h)) {
                            buttons.emplace_back((jump ? 2100 : 2000) + row,
                                gfx::SrcRect{int(layer.x), int(layer.y), int(w), int(h)});
                            break;
                        }
                    }
                }
            }
            return buttons;
        };
        // SOUNDINFO[PLAY] 真态查询（fill10）: 音频层 Mix_Playing 通道态——es.SVO.ENDWAIT
        // 等语音播完依赖它; headless/YURIS_NO_AUDIO 时 audio_mgr 为空 → 回退 VM flag
        dh.query_sound_playing = [&audio_mgr](const std::string& id) -> bool {
            return audio_mgr && audio_mgr->playing(id);
        };
        // FILEINFO 归档层存在性（fill11）: 按钮态图等在 Graphics.ypf 内——只查磁盘会把
        // 它们判缺失（script 0:1197 FILEINFO→1200/1201/1202 列空→按钮类型 0→扫描全灭）。
        // 精确匹配归档条目（含大小写兜底），不做态后缀回退（那是几何链专用放松）。
        dh.file_exists = [&vfs, &gfx_base, skip_find](const std::string& name) -> bool {
            if (!vfs || skip_find) return false;
            std::string c = name;
            for (auto& ch : c) if (ch == '/') ch = '\\';
            if (vfs->find(c)) return true;
            size_t slash = c.find_last_of("\\/");
            std::string bn = slash == std::string::npos ? c : c.substr(slash + 1);
            for (auto& ch : bn) ch = char(std::toupper(unsigned(ch)));
            return gfx_base.count(bn) != 0;
        };
        auto prepared_scene_images = std::make_shared<std::unordered_set<std::string>>();
        dh.on_cg_load = [&, prepared_scene_images](const std::string& id, const std::string& file) {
            static const bool no_cgload = forensics::env_flag("YURIS_NO_CGLOAD");
            if (no_gfx || no_cgload) return;
            if (file.empty()) {          // 手册: FILE="" = 1x1 黑占位
                if (renderer) { gfx::Layer l; l.id = id; l.visible = true; l.alpha = 256; renderer->set_layer(l); }
                return;
            }
            static bool no_queue = forensics::env_flag("YURIS_NO_QUEUE");
            std::string vpath;
            if (resolve_gfx(file, vpath)) {
                if (renderer && std::getenv("YURIS_CLICK_LOG") && vpath.rfind("cg\\bg\\",0)==0)
                    std::cerr << "[bg-request] frame=" << vm.frames() << " ready=" << renderer->texture_ready(vpath) << " file=" << vpath << "\n";
                if (!prepared_scene_images->empty()) {
                    const auto* entry = vfs->find(vpath);
                    if (entry && prepared_scene_images->erase(entry->name)) vpath = entry->name;
                }
                if (no_queue) {
                    if (renderer) { gfx::Layer l; l.id = id; l.visible = true; l.alpha = 256; renderer->set_layer(l); }
                    return;
                }
                // fill39: 纹理已在池中 → 直接挂层，不读 PNG/不重复入队
                if (renderer && (renderer->texture_ready(vpath) || renderer->texture_pending(vpath))) {
                    gfx::Layer l; l.id = id; l.file = vpath; l.visible = true; l.alpha = 256;
                    renderer->set_layer(l);
                    return;
                }
                std::vector<uint8_t> png;
                if (vfs->read_plain(vpath, png)) {
                    if (renderer) {
                        renderer->request_texture(vpath, std::move(png));
                        gfx::Layer l; l.id = id; l.file = vpath; l.visible = true; l.alpha = 256;
                        renderer->set_layer(l);
                    }
                    return;
                }
            }
            ++tex_miss;
            if (tex_miss <= 10) std::cerr << "[video] cg file not in VFS: " << file << "\n";
        };
        // fill18/T41: CG/CGACT 后把 VM 层属性（X/Y/Z/A/MODE/E）同步到渲染层。
        // 注意 file 保持 gfx 侧的 VFS 路径（on_cg_load 解析结果），此钩子只写属性。
        if (renderer) {
            dh.capture_screen = [&] { return renderer->capture_thumbnail(); };
            dh.dialogue_revealed = [&] { return renderer->dialogue_revealed(); };
            dh.on_stand_exit = [&](const std::string& id, uint32_t duration) {
                renderer->prepare_stand_exit(id, duration);
            };
            dh.on_background_fade = [&](const std::string& id, int alpha, uint32_t elapsed,
                                        uint32_t duration, const std::array<int64_t, 4>& pose) {
                renderer->set_background_fade_sample(id, alpha, elapsed, duration, pose);
            };
            dh.on_cg_image = [&](const std::string& id, const std::shared_ptr<const Bytes>& image) {
                if (image) renderer->set_layer_image(id, *image);
            };
            dh.on_cg_text = [&](const vm::CgLayer& layer, const std::string& text, int x, int y,
                                int size, uint32_t rgb, bool bold, int outline) {
                renderer->paint_layer_text(layer.id, text, x, y, size, rgb, bold, outline);
            };
            dh.clear_cg_text = [&](const std::string& id) { renderer->clear_layer_text(id); };
        }
        if (renderer) dh.on_cg_wipe = [&](const std::string& rule, int old_coverage, int precision, bool reversed) {
            renderer->set_scene_wipe(rule, old_coverage, precision, reversed);
        };
        dh.on_cg_attr = [&renderer, &no_gfx](const vm::CgLayer& c) {
            if (!renderer || no_gfx) return;
            // fill38 诊断：YURIS_CG_LOG=substr1,substr2 → 打印匹配层的每次属性更新
            static const std::string cg_log = [] {
                const char* s = std::getenv("YURIS_CG_LOG");
                return s ? std::string(s) : std::string();
            }();
            if (!cg_log.empty()) {
                bool hit = false;
                for (size_t p = 0; p <= cg_log.size();) {
                    size_t q = cg_log.find(',', p);
                    std::string tok = cg_log.substr(p, q == std::string::npos ? std::string::npos : q - p);
                    if (!tok.empty() && c.id.find(tok) != std::string::npos) { hit = true; break; }
                    if (q == std::string::npos) break;
                    p = q + 1;
                }
                if (hit)
                    std::cerr << "[cgl] f=" << renderer->frames() << " id=" << c.id
                              << " E=" << int(c.visible) << " a=" << (long long)c.alpha
                              << " z=" << (long long)c.z << " xy=" << (long long)c.x << ","
                              << (long long)c.y << " file=" << c.file << "\n" << std::flush;
            }
            auto* current = renderer->find_layer(c.id);
            gfx::Layer fresh;
            auto& l = current ? *current : fresh;
            l.x = c.x; l.y = c.y; l.z = c.z;
            l.authored_x = c.authored_x;
            l.x_fraction = c.x_fraction; l.y_fraction = c.y_fraction;
            l.scale_x = c.scale_x; l.scale_y = c.scale_y;
            l.alpha = c.alpha; l.mode = c.mode;
            l.visible = c.visible;
            l.has_crop = c.has_crop;   // fill18/T41: COPY2 裁切
            l.cleared = c.cleared;
            l.cx = c.cx; l.cy = c.cy; l.cw = c.cw; l.ch = c.ch;
            l.sx = c.sx; l.sy = c.sy;   // fill23/T48: SX/SY 透传到层（dump 取证）
            if (!current) {
                fresh.id = c.id;
                renderer->set_layer(fresh);
            }
        };
        dh.cg_matches = [&renderer](const vm::CgLayer& c) {
            const auto* l = renderer ? renderer->find_layer(c.id) : nullptr;
            return l && l->x == c.x && l->y == c.y && l->z == c.z && l->alpha == c.alpha &&
                   l->x_fraction == c.x_fraction && l->y_fraction == c.y_fraction &&
                   l->authored_x == c.authored_x &&
                   l->scale_x == c.scale_x && l->scale_y == c.scale_y &&
                   l->mode == c.mode && l->visible == c.visible && l->has_crop == c.has_crop &&
                   l->cleared == c.cleared &&
                   l->cx == c.cx && l->cy == c.cy && l->cw == c.cw && l->ch == c.ch &&
                   l->sx == c.sx && l->sy == c.sy;
        };
        dh.on_cg_end = [&renderer](const std::string& id) {
            if (renderer) renderer->remove_layer(id);
        };
        // fill18/T41: 槽位表变化（VARACT POP/INIT）→ 重扫 1216 存活按钮名，
        // 标记层存活。原版按活槽位绘制按钮；脚本不会逐层 E=0（s.S.RETURN 只压槽）。
        // fill40/A6: 名字扫描改免拷贝访问器；调用方按脏标记 + 最短 5 帧合并。
        auto rescan_bt = [&vm, &cfg, &renderer, &no_gfx, &rescan_count]() {
            if (!renderer || no_gfx) return;
            std::unordered_set<std::string> live;
            const auto count = vm.vars().get_scalar(cfg.shell_var(1384)).as_int();
            const auto name_id = cfg.shell_var(1216);
            const int last = count > 0 && count < 1400 ? int(count) : 1399;
            for (int s = 1; s <= last; ++s) {
                const std::string* r = vm.vars().get_str_ref(name_id, s);
                if (r) { if (!r->empty()) live.insert(*r); }
                else {
                    std::string n = vm.vars().get(name_id, s).as_str();
                    if (!n.empty()) live.insert(std::move(n));
                }
            }
            std::vector<std::pair<std::string, bool>> upd;
            for (const auto& kv : renderer->layers()) {
                if (kv.first.compare(0, 3, "BT.") != 0) continue;
                std::string nm = bt_slot_name(kv.first);
                bool alive = !nm.empty() && live.count(nm) != 0;
                if (alive != kv.second.bt_alive) upd.emplace_back(kv.first, alive);
            }
            for (const auto& u : upd) renderer->set_layer_bt_alive(u.first, u.second);
            ++rescan_count;
        };
        if (renderer) dh.prepare_scene_image = [&, prepared_scene_images](const std::string& file, vm::SceneImage kind) {
            static const bool disabled = std::getenv("YURIS_NO_QUEUE") || std::getenv("YURIS_NO_CGLOAD") ||
                                         std::getenv("YURIS_NO_TEX");
            if (disabled || no_gfx || (kind == vm::SceneImage::Stand && !renderer->can_prepare_textures()))
                return true;
            std::string path;
            if (kind == vm::SceneImage::Background) {
                if (!renderer->can_prepare_textures()) return true;
                path = "cg\\bg\\" + file + ".png";
                for (char& c : path) if (c >= 'A' && c <= 'Z') c += 'a'-'A';
                if (renderer->texture_ready(path) || renderer->texture_pending(path)) return false;
            } else if (!resolve_gfx(file, path)) return false;
            const auto* entry = vfs->find(path);
            if (!entry) return false;
            if (kind == vm::SceneImage::Background) {
                if (entry->name.rfind("cg\\bg\\",0)!=0 || renderer->texture_ready(entry->name) ||
                    renderer->texture_pending(entry->name)) return false;
            } else if (kind == vm::SceneImage::Cut) {
                if (entry->name.rfind("cg\\bg\\", 0) != 0 ||
                    entry->name.find("_cut", 6) == std::string::npos) return false;
            } else if (kind == vm::SceneImage::Wipe) {
                if (entry->name.rfind("cg\\tr\\", 0) != 0) return false;
            } else if (entry->name.rfind("cg\\stand\\", 0) != 0) return false;
            auto prepare = [&](const ypf::Entry& image) {
                if (image.size_uncompressed > (kind == vm::SceneImage::Background ? 8 : 2) * 1024 * 1024 ||
                    renderer->texture_ready(image.name) || renderer->texture_pending(image.name)) return;
                // Ready assets remain in the texture cache even if conditional script paths never use them.
                if (prepared_scene_images->size() >= 6) {
                    for (auto it = prepared_scene_images->begin(); it != prepared_scene_images->end();) {
                        if (!renderer->texture_pending(*it)) it = prepared_scene_images->erase(it);
                        else ++it;
                    }
                    if (prepared_scene_images->size() >= 6) return;
                }
                Bytes bytes;
                if (!vfs->read_plain(image.name, bytes)) return;
                renderer->request_texture(image.name, std::move(bytes));
                prepared_scene_images->insert(image.name);
                static const bool timings = std::getenv("YURIS_CLICK_LOG") != nullptr;
                if (timings) std::cerr << (kind == vm::SceneImage::Background ? "[bg-preload] frame=" : kind == vm::SceneImage::Wipe ? "[wipe-preload] frame=" :
                                      kind == vm::SceneImage::Cut ? "[cut-preload] frame=" : "[stand-preload] frame=")
                                      << vm.frames()
                                      << " file=" << image.name << '\n';
            };
            if (kind != vm::SceneImage::Stand) {
                prepare(*entry);
                return true;
            }
            // Stand expressions can name a face part. Queue its body first
            // when the archive also contains the corresponding base image.
            const auto stem = std::string_view(entry->name).substr(0, entry->name.rfind('.'));
            const auto suffix = stem.rfind('_');
            if (suffix != std::string_view::npos && suffix + 2 < stem.size() &&
                stem[suffix + 1] >= 'a' && stem[suffix + 1] <= 'z' &&
                std::all_of(stem.begin() + suffix + 2, stem.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                const auto* body = vfs->find(std::string(stem.substr(0, suffix)) + ".png");
                if (body) prepare(*body);
            }
            prepare(*entry);
            return true;
        };
        if (audio_mgr) dh.prepare_effect = [&](const std::string& file) {
            if (file.empty()) return false;
            std::string path;
            if (!vfs->find_audio(file, path) &&
                (file.find_first_of("/\\") != std::string::npos ||
                 !vfs->find_audio("se/" + file, path))) return false;
            const auto* entry = vfs->find(path);
            if (!entry || entry->name.size() < 4 ||
                entry->size_uncompressed > audio::AudioManager::max_prepared_effect_bytes ||
                std::tolower(static_cast<unsigned char>(entry->name[0])) != 's' ||
                std::tolower(static_cast<unsigned char>(entry->name[1])) != 'e' ||
                (entry->name[2] != '/' && entry->name[2] != '\\')) return false;
            if (!audio_mgr->can_prepare_effect(entry->name)) return true;
            Bytes bytes;
            if (!vfs->read_plain(path, bytes) || !audio_mgr->prepare_effect(entry->name, std::move(bytes)))
                return false;
            static const bool timings = std::getenv("YURIS_CLICK_LOG") != nullptr;
            if (timings) std::cerr << "[audio-preload] frame=" << vm.frames() << " file=" << path << '\n';
            return true;
        };
        // fill39: 音频去重读盘——脚本输入 (id|file) → 已加载 key (id|resolved)
        dh.on_sound = [&, snd_key_cache = std::map<std::string, std::string>{}](
                          const std::string& id, const std::string& file,
                          int64_t play, int64_t loop, int64_t volume, int64_t fade) mutable {
            static const bool no_audio = std::getenv("YURIS_NO_AUDIO") != nullptr;
            if (!audio_mgr || no_audio) return;
            // fill14: 音量基座命令（VM 侧特别转发）——":/S0/"=总音量；"BGM/"/"SE/"/"VO/"=分类基座
            if (id == ":/S0/") { audio_mgr->set_master_volume(volume); return; }
            if (!id.empty() && id.back() == '/') {
                audio_mgr->set_base_volume(audio::AudioManager::classify_sound_id(id), volume);
                return;
            }
            if (file.empty()) return;
            static const bool click_log_for_history = std::getenv("YURIS_CLICK_LOG") != nullptr;
            const auto* mode = vm.vars().get_str_ref(1047, -1);
            const bool log_history_voice = click_log_for_history && mode && *mode == "ES.LOG" &&
                                           play == 1 && id.rfind("VO/", 0) == 0;
            auto report_history_voice = [&](const std::string& key) {
#ifdef YNX_MAID_READABLE
                if (std::getenv("YURIS_CLICK_LOG") && key.rfind("VO/",0)==0)
                    std::cerr << "[replay-check] f=" << vm.frames() << " key=" << key << "\n";
#endif
                if (log_history_voice)
                    std::cerr << "[history-voice] f=" << vm.frames() << " playing="
                              << audio_mgr->playing(key) << " key=" << key << '\n';
            };
            // Futakoi's opening announcement should end while the first line waits for input.
            if (play == 1 && loop == 0 && id == "EVO/B1" && file == "voice/HAN/HAN_R_0A_001")
                loop = 1;
            // fill39: 命中缓存且层仍存活 → 只做 音量/播放/停止，不读字节、不重新解码
            std::string cache_id = id + "|" + file;
            auto cit = snd_key_cache.find(cache_id);
            if (cit != snd_key_cache.end() && audio_mgr->find(cit->second)) {
                audio_mgr->set_volume(cit->second, volume);
                if (play != 0) { ++snd_plays; audio_mgr->play(cit->second, loop, fade); report_history_voice(cit->second); }
                else audio_mgr->stop(cit->second, fade);
                return;
            }
            // 未命中：只按扩展名链找路径（不读字节），层不存在时才读+解码
            std::string resolved;
            if (!vfs->find_audio(file, resolved)) {
                size_t slash = file.find_last_of("\\/");
                std::string bn = slash == std::string::npos ? file : file.substr(slash + 1);
                if (!vfs->find_audio(bn, resolved)) {
                    std::cerr << "[video] sound file not in VFS: " << file << "\n";
                    return;
                }
            }
            std::string key = id + "|" + resolved;
            bool trace_effect = false;
            if (!audio_mgr->find(key)) {
                const auto channel = audio::AudioManager::classify_sound_id(id);
                const auto* entry = channel == audio::Channel::SE ? vfs->find(resolved) : nullptr;
                const std::string resource = entry ? entry->name : std::string{};
                static const bool timings = std::getenv("YURIS_CLICK_LOG") != nullptr;
                trace_effect = timings && channel == audio::Channel::SE;
                const auto read_start = SDL_GetTicks();
                bool prepared = false;
                if (entry && audio_mgr->load_cached_effect(key, resource, &prepared)) {
                    if (timings) std::cerr << "[audio-load] frame=" << vm.frames()
                        << " read_ms=0 decode_ms=" << SDL_GetTicks() - read_start
                        << " source=" << (prepared ? "prepared-pcm" : "pcm-cache")
                        << " key=" << key << "\n";
                } else {
                    std::vector<uint8_t> bytes;
                    if (!vfs->read_plain(resolved, bytes)) {
                        std::cerr << "[video] sound read failed: " << resolved << "\n";
                        return;
                    }
                    const auto load_start = SDL_GetTicks();
                    audio_mgr->load(key, bytes, channel, resource);
                    if (timings) std::cerr << "[audio-load] frame=" << vm.frames() << " read_ms="
                        << load_start - read_start << " decode_ms=" << SDL_GetTicks() - load_start
                        << " key=" << key << "\n";
                }
                ++snd_loads;
            }
            snd_key_cache[cache_id] = key;
            if (play != 0) ++snd_plays;
            audio_mgr->set_volume(key, volume);
            if (play != 0) {
                audio_mgr->play(key, loop, fade);
                report_history_voice(key);
                if (trace_effect) std::cerr << "[audio-cue] frame=" << vm.frames()
                    << " playing=" << audio_mgr->playing(key)
                    << " loop=" << loop << " volume=" << volume << " fade=" << fade
                    << " key=" << key << "\n";
            } else audio_mgr->stop(key, fade);
        };
        dh.on_frame = [&vfs, tr, &renderer, &no_gfx, &vm, &cfg, sdl_input, &backlog_open_, rescan_bt,
                       &audio_mgr, &rescan_count, &names, title_seen = false,
                       previous_screen = std::string{}](uint64_t f) mutable {
            auto of_t0 = std::chrono::steady_clock::now();
            static uint64_t of_ns_accum = 0;   // fill40/A3: on_frame 累计耗时
            static bool dump_next_frame = false;   // fill22/T47: 下一帧自动 dump（立绘布局/文本锚点）
            // fill40/A6: 每帧 getenv 改为一次性缓存（Switch 上 getenv 走 newlib 锁）
            static const bool text_log = std::getenv("YURIS_TEXT_LOG") != nullptr;
            static const char* sp_log = std::getenv("YURIS_SP_LOG");
            static const bool dup_log = std::getenv("YURIS_DUP_LOG") != nullptr;
            static const bool shot_on_dup = std::getenv("YURIS_SHOT_ON_DUP") != nullptr;
#if defined(YNX_PLATFORM_NX)
            // fill20: Switch 平台每帧钩子（内存/帧时间采样、无链接错误的最小注入口）
            { extern void ynx_platform_tick(uint64_t); ynx_platform_tick(f); }
#endif
            // fill39: 帧级性能仪表（每 300 帧一行，始终开）。帧周期=on_frame 间隔；
            // present/tex/text 由 Renderer 累计 ns；steps 用 Vm::steps() 增量。
            // fill40/A3: 增加 poll_ms / onframe_ms / vm_core_ms（frame−poll−onframe）/
            // audio_q（音频查询次数）/ rescan（rescan_bt 次数）。
            {
                static uint64_t p_last_f = ~uint64_t(0);
                static uint64_t p_last_steps = 0, p_last_present = 0;
                static uint64_t p_last_tex = 0, p_last_text = 0;
                static uint64_t p_last_poll = 0, p_last_of = 0;
                static uint64_t p_last_aq = 0, p_last_rescan = 0;
                static auto p_last_t = std::chrono::steady_clock::now();
                if (p_last_f == ~uint64_t(0)) {
                    p_last_f = f;
                    p_last_steps = vm.steps();
                    p_last_poll = sdl_input ? sdl_input->poll_ns_total_ : 0;
                    p_last_aq = audio_mgr ? audio_mgr->query_count() : 0;
                    p_last_rescan = rescan_count;
                    if (renderer) { p_last_present = renderer->present_ns();
                                    p_last_tex = renderer->tex_ns();
                                    p_last_text = renderer->text_ns(); }
                    p_last_t = std::chrono::steady_clock::now();
                } else if (f >= p_last_f + 300) {
                    auto now = std::chrono::steady_clock::now();
                    double wall_ms = std::chrono::duration<double, std::milli>(now - p_last_t).count();
                    uint64_t frames = f - p_last_f;
                    uint64_t steps = vm.steps();
                    double dsteps = double(steps - p_last_steps);
                    double frame_ms = wall_ms / (frames ? frames : 1);
                    char line[512];
                    double present_ms = 0, tex_ms = 0, text_ms = 0;
                    if (renderer) {
                        present_ms = double(renderer->present_ns() - p_last_present) / 1e6 / frames;
                        tex_ms = double(renderer->tex_ns() - p_last_tex) / 1e6 / frames;
                        text_ms = double(renderer->text_ns() - p_last_text) / 1e6 / frames;
                    }
                    uint64_t poll_ns = sdl_input ? sdl_input->poll_ns_total_ : 0;
                    uint64_t aq = audio_mgr ? audio_mgr->query_count() : 0;
                    double poll_ms = double(poll_ns - p_last_poll) / 1e6 / frames;
                    double of_ms = double(of_ns_accum - p_last_of) / 1e6 / frames;
                    double vm_core_ms = frame_ms - poll_ms - of_ms;
                    if (vm_core_ms < 0) vm_core_ms = 0;
                    std::snprintf(line, sizeof line,
                        "[perf] f=%llu fps=%.1f frame_ms=%.2f present_ms=%.2f tex_ms=%.2f "
                        "text_ms=%.2f poll_ms=%.2f onframe_ms=%.2f vm_core_ms=%.2f "
                        "steps=%.0f steps_s=%.0f audio_q=%.1f rescan=%llu tasks=%zu layers=%zu\n",
                        (unsigned long long)f, wall_ms > 0 ? frames * 1000.0 / wall_ms : 0.0,
                        frame_ms, present_ms, tex_ms, text_ms, poll_ms, of_ms, vm_core_ms,
                        dsteps, wall_ms > 0 ? dsteps * 1000.0 / wall_ms : 0.0,
                        frames ? double(aq - p_last_aq) / frames : 0.0,
                        (unsigned long long)(rescan_count - p_last_rescan),
                        vm.task_order().size(),
                        renderer ? renderer->layers().size() : size_t(0));
                    std::cerr << line << std::flush;
                    std::cerr << "[button-work] f=" << f << " empty_chord_saved=" << vm.empty_chord_steps()
                              << " unchanged_visibility_saved=" << vm.unchanged_visibility_steps() << "\n";
                    // fill43/T70: 帧内阶段分解（vm 侧 5 段，单位 ms/帧）。
                    // load=套用挂起读档 poll+inp=输入轮询+变量同步 sort=任务排序
                    // steps=命令步进 tail=任务清理。fill42 实测标题期 steps≈1/帧
                    // 而 vm_core≈52ms → 用它看那 52ms 到底在哪一段。
                    {
                        static uint64_t p_last_ph[5] = {0, 0, 0, 0, 0};
                        const uint64_t* ph = vm.phase_ns();
                        char pl[256];
                        std::snprintf(pl, sizeof pl,
                            "[ph] f=%llu load=%.2f inp=%.2f sort=%.2f steps=%.2f tail=%.2f\n",
                            (unsigned long long)f,
                            double(ph[0] - p_last_ph[0]) / 1e6 / frames,
                            double(ph[1] - p_last_ph[1]) / 1e6 / frames,
                            double(ph[2] - p_last_ph[2]) / 1e6 / frames,
                            double(ph[3] - p_last_ph[3]) / 1e6 / frames,
                            double(ph[4] - p_last_ph[4]) / 1e6 / frames);
                        for (int i = 0; i < 5; ++i) p_last_ph[i] = ph[i];
                        std::cerr << pl << std::flush;
                    }
                    // fill42: 命令计数 top（YURIS_CMD_COUNT=1；只统计次数，不插计时器）。
                    // 用来判断 8000 步/帧 到底花在哪些命令上（TASK/BT 轮询 vs 文本/图层）。
                    static const bool cmd_count = std::getenv("YURIS_CMD_COUNT") != nullptr;
                    if (cmd_count) {
                        const auto& st = vm.stats();
                        std::vector<std::pair<uint64_t, size_t>> top;
                        for (size_t i = 0; i < st.seen.size(); ++i)
                            if (st.seen[i]) top.emplace_back(st.seen[i], i);
                        std::sort(top.begin(), top.end(),
                                  [](const auto& a, const auto& b) { return a.first > b.first; });
                        std::string tl = "[cmdcnt] f=" + std::to_string(f);
                        for (size_t i = 0; i < top.size() && i < 12; ++i) {
                            const std::string& nm = top[i].second < names.size()
                                                        ? names[top[i].second] : std::string("?");
                            tl += " " + nm + "=" + std::to_string(top[i].first);
                        }
                        std::cerr << tl << "\n" << std::flush;
                    }
                    p_last_f = f; p_last_steps = steps;
                    p_last_poll = poll_ns; p_last_of = of_ns_accum;
                    p_last_aq = aq; p_last_rescan = rescan_count;
                    if (renderer) { p_last_present = renderer->present_ns();
                                    p_last_tex = renderer->tex_ns();
                                    p_last_text = renderer->text_ns(); }
                    p_last_t = now;
                }
            }
            if (audio_mgr) audio_mgr->tick();   // fill40/A2: playing() 一帧缓存版本推进
            bool hide_text_ui = false;          // fill42: 模态界面（存档/读档/设置/CG/标题）上不画文字
            if (renderer && !no_gfx) {
                // fill38: 游戏内文本 UI。原版由文本任务把 1040 置 1，TIP 循环据此
                // ES1 消息窗/工具栏；我方 WORD 是原生实现、没有该任务 → 这里补
                // "文本窗 active" 状态（1040=1），并把脚本已创建但未落 E 的
                // tip_meswindow*/tip_namewindow* 层置可见（真实游戏资源，非假 UI）。
                std::string m38 = sdl_input && sdl_input->mode_get ? sdl_input->mode_get()
                                                                   : std::string();
                const auto screen = vm.vars().get_scalar(cfg.shell_var(1047)).as_str();
                title_seen = title_seen || screen == "ES.TITLE";
                const bool history_ui = screen == "ES.LOG" || screen == "ES.LOGJUMPCONF";
                const bool picture = sdl_input && sdl_input->picture_only && screen == "ES.GAMEMAIN";
                if (sdl_input && screen != "ES.GAMEMAIN") sdl_input->picture_only = false;
                renderer->set_gameplay_ui_visible(title_seen && !history_ui && !picture && !backlog_open_);
                if (history_ui) {
                    const auto& layers = vm.cg_layers();
                    for (auto it = layers.lower_bound("LOG.VO"); it != layers.end() &&
                         it->first.rfind("LOG.VO", 0) == 0; ++it) {
                        if (it->first.size() <= 7) continue;
                        const auto row = std::strtol(it->first.c_str() + 7, nullptr, 10);
                        const auto* voice = row > 0 ? vm.vars().get_str_ref(2459, row) : nullptr;
                        if (auto* layer = renderer->find_layer(it->first))
                            layer->visible = it->second.visible && voice && !voice->empty();
                    }
                }
                // fill42: 模态界面判定。mode 是"屏幕栈"拼接（如 ES.GAMEMAIN|ES.SAVE），
                // 只要栈里有存档/读档/设置/CGMODE/标题，就属于"盖在游戏上的 UI"：
                //  ① 撤销上一帧对消息窗/名字窗层的强制可见（否则对话框残留在存档界面上）；
                //  ② 文字覆盖层不绘制（引擎自己的文本框也应由 1040 停用，见下）。
                const bool modal_ui = history_ui ||
                    m38.find("ES.SAVE") != std::string::npos ||
                    m38.find("ES.LOAD") != std::string::npos ||
                    m38.find("ES.CONFIG") != std::string::npos ||
                    m38.find("ES.CGMODE") != std::string::npos ||
                    m38.find("ES.RPMODE") != std::string::npos ||
                    m38.find("ES.TITLE") != std::string::npos;
                const bool dialogue_ui = title_seen && !modal_ui &&
                    screen == "ES.GAMEMAIN" && !vm.current_text().empty();
                static std::unordered_set<std::string> forced_tip_ids;
                if (!dialogue_ui && !forced_tip_ids.empty()) {
                    for (const std::string& id : forced_tip_ids)
                        if (const gfx::Layer* cur = renderer->find_layer(id)) {
                            gfx::Layer c = *cur;
                            c.visible = false;
                            renderer->set_layer(c);
                        }
                    forced_tip_ids.clear();
                }
                hide_text_ui = modal_ui || !title_seen || picture;
                if (dialogue_ui) {
                    vm.debug_set_var(cfg.shell_var(1040), -1, vm::Value::Int(1));
                    // fill40/A6: 层 id 列表缓存（层集合变化或每 30 帧重扫），
                    // 不再每帧遍历全部层；名字窗的有无说话人判断放在应用循环里。
                    static std::vector<std::string> tip_ids;
                    static uint64_t tip_scan_f = ~uint64_t(0);
                    static uint64_t tip_ver = ~uint64_t(0);
                    uint64_t ver = renderer->layers_version();
                    if (tip_scan_f == ~uint64_t(0) || f % 30 == 0 || ver != tip_ver) {
                        tip_ids.clear();
                        for (const auto& kv : renderer->layers()) {
                            const gfx::Layer& l = kv.second;
                            if (l.id.rfind("BT.OFF", 0) != 0 || l.file.empty()) continue;
                            if (l.id.find(".GAMEMAIN.TIP.MESW") == std::string::npos &&
                                l.id.find(".GAMEMAIN.TIP.NAMEW") == std::string::npos) continue;
                            tip_ids.push_back(l.id);
                        }
                        tip_scan_f = f;
                        tip_ver = ver;
                    }
                    bool has_spk = renderer->has_speaker();
                    for (const auto& id : tip_ids) {
                        // 名字窗只在有名字时显示，避免空白名牌
                        if (id.find(".GAMEMAIN.TIP.NAMEW") != std::string::npos && !has_spk) continue;
                        if (const gfx::Layer* cur = renderer->find_layer(id)) {
                            if (cur->visible && cur->bt_alive) continue;
                            gfx::Layer c = *cur;
                            c.visible = true;
                            c.bt_alive = true;
                            renderer->set_layer(c);
                            forced_tip_ids.insert(id);
                        }
                    }
                }
                // fill38 诊断：YURIS_VARS_AT=frame:id1,id2,... → 该帧打印变量标量
                {
                    static const char* va = std::getenv("YURIS_VARS_AT");
                    static const uint64_t vf = va ? std::strtoull(va, nullptr, 10) : ~uint64_t(0);
                    if (va && f == vf) {
                        const char* colon = std::strchr(va, ':');
                        std::string ids = colon ? colon + 1 : "";
                        std::string line = "[vars] f=" + std::to_string(f);
                        for (size_t p = 0; p <= ids.size();) {
                            size_t q = ids.find(',', p);
                            std::string tok = ids.substr(p, q == std::string::npos ? std::string::npos : q - p);
                            if (!tok.empty()) {
                                // 支持 id 或 id[idx]（fill38: 60[1] 等数组元素）
                                size_t br = tok.find('[');
                                if (br != std::string::npos) {
                                    int id = std::atoi(tok.substr(0, br).c_str());
                                    int idx = std::atoi(tok.c_str() + br + 1);
                                    line += " " + tok + "=" +
                                            vm.vars().get(id, idx).as_str();
                                } else {
                                    line += " " + tok + "=" +
                                            vm.vars().get_scalar(int(std::atoi(tok.c_str()))).as_str();
                                }
                            }
                            if (q == std::string::npos) break;
                            p = q + 1;
                        }
                        std::cerr << line << "\n" << std::flush;
                        std::string tl = "[tasks] f=" + std::to_string(f);
                        for (const auto& tid : vm.task_order())
                            if (const vm::Task* t = vm.find_task(tid))
                                tl += " " + tid + ":scr" + std::to_string(t->iscr) +
                                      "@" + std::to_string(t->pc) +
                                      (t->enabled ? "" : "(off)") +
                                      (t->ended ? "(end)" : "") +
                                      (t->sleep_frames ? "(slp)" : "");
                        std::cerr << tl << "\n" << std::flush;
                    }
                }
                // ---- 填充#4: backlog UI（滚轮上/PageUp 呼出, 点击/PageDown/Esc 关闭） ----
                if (!backlog_open_ && !sdl_input->pageup_fired && sdl_input->pageup_after_lines &&
                    vm.backlog().size() >= sdl_input->pageup_after_lines) {
                    sdl_input->ev_page_up = true;   // fill13: 行数触发（验收确定性, 只一次）
                    sdl_input->pageup_fired = true;
                }
                if (!backlog_open_) {
                    // fill34: 只在游戏内开 backlog；标题/LOAD/CONFIG 上的滚轮要留给
                    // 引擎菜单选择（否则 dpad/ZL 一按就把标题盖成 backlog）。
                    std::string bmode = sdl_input->mode_get ? sdl_input->mode_get() : std::string();
                    bool backlog_ok = bmode.find("ES.GAMEMAIN") != std::string::npos && !modal_ui && !picture;
                    if (backlog_ok && (sdl_input->ev_wheel_up || sdl_input->ev_page_up)) {
#ifdef YNX_MAID_READABLE
                        {
                            const std::string path = "cgsys\\backlog\\back_backlog.png";
                            std::vector<uint8_t> data;
                            if (!renderer->texture_ready(path) && !renderer->texture_pending(path) && vfs->read_plain(path,data))
                                renderer->request_texture(path,std::move(data));
                        }
#endif
                        backlog_open_ = true;
                        sdl_input->history_end = vm.backlog().size();
                        renderer->set_backlog(vm.backlog());
                        renderer->set_backlog_open(true);
                        sdl_input->suppress(true);   // 拦截 VM 输入（背后文本不推进）
                        std::cerr << "[ui] backlog open (" << vm.backlog().size() << " lines)\n";
                    }
                } else {
                    const auto& log = vm.backlog();
                    auto& end = sdl_input->history_end;
                    if ((sdl_input->ev_wheel_up || sdl_input->ev_page_up) && end > 1) {
                        --end;
                        renderer->set_backlog(std::vector<std::string>(log.begin(), log.begin() + std::min(log.size(), end)));
                    } else if (sdl_input->ev_wheel_dn && end < log.size()) {
                        ++end;
                        renderer->set_backlog(std::vector<std::string>(log.begin(), log.begin() + end));
                    } else if (sdl_input->ev_click_edge || sdl_input->ev_wheel_dn ||
                        sdl_input->ev_page_dn || sdl_input->ev_esc) {
                        backlog_open_ = false;
                        renderer->set_backlog_open(false);
                        sdl_input->suppress(false);

                        std::cerr << "[ui] backlog close\n";
                    }
                }
                sdl_input->ev_wheel_up = sdl_input->ev_wheel_dn = false;
                sdl_input->ev_page_up = sdl_input->ev_page_dn = false;
                sdl_input->ev_click_edge = false;
                sdl_input->ev_esc = false;
                // 文本框: 说话人=@127(_CHR, CP932→UTF-8), 正文=vm.current_text()
                std::string spk = vm.vars().get_scalar(cfg.shell_var(127)).as_str();
                std::string spk_u8 = cp932_to_utf8((const uint8_t*)spk.data(), spk.size());
#ifdef YNX_MAID_READABLE
                std::string body = vm.current_text();
                if (body.rfind("【", 0) == 0) {
                    auto end = body.find("】");
                    if (end != std::string::npos && end > 3 && end <= 30 && end + 3 < body.size()) {
                        spk_u8 = body.substr(3, end - 3);
                        body.erase(0, end + 3);
                    }
                }
                renderer->set_text(spk_u8, body, vm.text_speed());
#else
                renderer->set_text(spk_u8, vm.current_text(), vm.text_speed());
#endif   // fill14 文字速度
                // fill42: 模态界面（存档/读档/设置/CGMODE/标题）上不画文字覆盖层。
                // 只抑制绘制、不动文本状态：返回游戏后同一行文本仍是"已显示完"，
                // 打字机不会重放（set_text 的 reset 只在文本变化时触发）。
                if (hide_text_ui || backlog_open_) renderer->set_text_visible(false);
                // fill23/T48: 文本行→帧号锚点（调试；文本变化时打印）
                if (text_log) {
                    static std::string last_txt;
                    if (!vm.current_text().empty() && vm.current_text() != last_txt) {
                        last_txt = vm.current_text();
                        std::cerr << "[text] f=" << f << " spk=" << spk_u8
                                  << " text=" << last_txt << "\n";
                    }
                }
                // fill23/T48: 文本锚点自动截图+dump（env "needle:dir"，或 needle 文件避免编码问题）
                if (const char* tsf = std::getenv("YURIS_TEXT_SHOT_FILE")) {
                    static const std::string needle = [tsf]() {
                        Bytes b = read_file(tsf);
                        std::string s(b.begin(), b.end());
                        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                        return s;
                    }();
                    const char* dd = std::getenv("YURIS_TEXT_SHOT_DIR");
                    static const std::string tdir = dd ? std::string(dd) : std::string();
                    static bool fired = false;
                    if (!fired && !needle.empty() && !tdir.empty() &&
                        vm.current_text().find(needle) != std::string::npos) {
                        fired = true;
                        std::cerr << "[textshot] f=" << f << " hit(file)=" << needle << "\n";
                        renderer->request_screenshot(tdir + "/text_" + std::to_string(f) + ".png");
                        dump_next_frame = true;
                    }
                }
                if (const char* ts = std::getenv("YURIS_TEXT_SHOT")) {
                    static const std::string cfg = ts;
                    static const size_t sep = cfg.find(':');
                    static bool fired = false;
                    static const std::string needle = cfg.substr(0, sep);
                    static const std::string tdir =
                        sep == std::string::npos ? std::string() : cfg.substr(sep + 1);
                    if (!fired && !needle.empty() && !tdir.empty() &&
                        vm.current_text().find(needle) != std::string::npos) {
                        fired = true;
                        std::cerr << "[textshot] f=" << f << " hit=" << needle << "\n";
                        renderer->request_screenshot(tdir + "/text_" + std::to_string(f) + ".png");
                        dump_next_frame = true;
                    }
                }
                // ---- fill17: 无人值守截图（YURIS_SHOT_AT=帧号|模式名 列表; 落 YURIS_SHOT_DIR）----
                static const std::string shot_dir = [] {
                    const char* d = std::getenv("YURIS_SHOT_DIR");
                    return (d && *d) ? std::string(d) : std::string("scratch/futakoi/shots");
                }();
                static const std::vector<std::string> shot_tokens = [] {
                    std::vector<std::string> v;
                    const char* at = std::getenv("YURIS_SHOT_AT");
                    if (!at) return v;
                    std::string s(at); size_t p = 0;
                    while (p <= s.size()) {
                        size_t q = s.find(',', p);
                        std::string tok = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
                        if (!tok.empty()) v.push_back(tok);
                        if (q == std::string::npos) break;
                        p = q + 1;
                    }
                    return v;
                }();
                static std::vector<char> shot_done(shot_tokens.size(), 0);
                static std::string shot_last_mode; static uint64_t shot_mode_stable = 0;
                if (!shot_tokens.empty()) {
                    std::string mode = sdl_input && sdl_input->mode_get ? sdl_input->mode_get() : "";
                    if (mode != shot_last_mode) { shot_last_mode = mode; shot_mode_stable = 0; }
                    else ++shot_mode_stable;
                    auto upper = [](std::string x) {
                        for (auto& c : x) c = char(std::toupper((unsigned char)c));
                        return x;
                    };
                    std::string up = upper(mode);
                    for (size_t ti = 0; ti < shot_tokens.size(); ++ti) {
                        if (shot_done[ti]) continue;
                        const std::string& tok = shot_tokens[ti];
                        bool want_shot = false;
                        if (!tok.empty() && std::all_of(tok.begin(), tok.end(), ::isdigit))
                            want_shot = (f == std::strtoull(tok.c_str(), nullptr, 10));
                        else {
                            std::string w = upper(tok);
                            bool match = false;
                            if (w == "TITLE") match = up.find("ES.TITLE") != std::string::npos;
                            else if (w == "CONFIG") match = up.find("ES.CONFIG") != std::string::npos;
                            else if (w == "GALLERY") match = up.find("CGMODE") != std::string::npos;
                            else if (w == "SAVELOAD")
                                match = up.find("SAVELOAD") != std::string::npos ||
                                        up.find("ES.LOAD") != std::string::npos ||
                                        up.find("ES.SAVE") != std::string::npos;
                            else if (w == "DIALOG")
                                match = up.find("ES.GAMEMAIN") != std::string::npos &&
                                        !vm.current_text().empty();
                            else if (w == "MENU") match = up.find("ES.MENU") != std::string::npos;
                            else match = up.find(w) != std::string::npos;
                            static const uint64_t shot_delay = [] {
                                const char* d = std::getenv("YURIS_SHOT_DELAY");
                                return (d && *d) ? std::strtoull(d, nullptr, 10) : uint64_t(90);
                            }();
                            static const uint64_t shot_min_frame = [] {
                                const char* d = std::getenv("YURIS_SHOT_MIN_FRAME");
                                return (d && *d) ? std::strtoull(d, nullptr, 10) : uint64_t(0);
                            }();
                            want_shot = match && shot_mode_stable >= shot_delay && f >= shot_min_frame;
                        }
                        if (!want_shot) continue;
                        std::string tag = mode.empty() ? tok : mode;
                        for (auto& c : tag)
                            if (!std::isalnum((unsigned char)c) && c != '-' && c != '_') c = '_';
                        // fill19: 运行标识（YURIS_SHOT_TAG），防多次运行同名帧互相覆盖
                        static const std::string shot_tag = [] {
                            const char* t = std::getenv("YURIS_SHOT_TAG");
                            std::string s = (t && *t) ? std::string(t) : std::string();
                            for (auto& c : s)
                                if (!std::isalnum((unsigned char)c) && c != '-' && c != '_') c = '_';
                            return s;
                        }();
                        std::string path = shot_dir + "/shot_" + std::to_string(f) + "_" +
                                           tag + (shot_tag.empty() ? "" : "_" + shot_tag) + ".png";
                        std::error_code ec;
                        std::filesystem::create_directories(shot_dir, ec);
                        renderer->request_screenshot(path);
                        shot_done[ti] = 1;
                        std::cerr << "[shot] request " << path << " mode=" << mode << "\n";
                    }
                }
                // fill17: 图层实测（YURIS_LAYER_DUMP=<frame>）——截图黑屏取证
                static const uint64_t layer_dump_at = [] {
                    const char* d = std::getenv("YURIS_LAYER_DUMP");
                    return (d && *d) ? std::strtoull(d, nullptr, 10) : ~uint64_t(0);
                }();
                static const std::string layer_filter = [] {
                    const char* d = std::getenv("YURIS_LAYER_DUMP_FILTER");
                    return d ? std::string(d) : std::string();
                }();
                auto dump_sp_layers = [&]() {
                    int n = 0;
                    std::vector<const gfx::Layer*> dump;
                    for (const auto& kv : renderer->layers()) {
                        const auto& l = kv.second;
                        // fill42: 预置过滤器。@sp = 精灵缓冲层且已绑定纹理（立绘取证）；
                        // @draw = 实际会画出来的层（有纹理/可见/alpha>0）；@file = 任意有纹理层。
                        const bool is_sp = l.id.rfind("SPLBUF", 0) == 0 || l.id.rfind("SPBUF", 0) == 0;
                        if (layer_filter == "@sp") {
                            if (!is_sp || l.file.empty()) continue;
                        } else if (layer_filter == "@draw") {
                            if (l.file.empty() || !l.visible || l.alpha <= 0) continue;
                        } else {
                            if (!layer_filter.empty() && layer_filter != "@file" &&
                                l.id.find(layer_filter) == std::string::npos &&
                                l.file.find(layer_filter) == std::string::npos) continue;
                            if (layer_filter == "@file" && l.file.empty()) continue;
                        }
                        dump.push_back(&l);
                    }
                    std::sort(dump.begin(), dump.end(), [](const gfx::Layer* a, const gfx::Layer* b) {
                        if (a->z != b->z) return a->z < b->z;
                        return a->id < b->id;
                    });
                    for (const gfx::Layer* lp : dump) {
                        const auto& l = *lp;
                        // fill23/T48: 背景 cut 片在渲染层被跳过（FSD 分块效果未实现）
                        bool draw = true;
                        {
                            std::string cf = l.file;
                            for (auto& ch : cf) if (ch == '/') ch = '\\';
                        }
                        char lb[512];
                        std::snprintf(lb, sizeof lb,
                            "[layer] id=%s file=%s vis=%d a=%lld z=%lld xy=%lld,%lld dx=0 "
                            "sx=%lld sy=%lld draw=%d "
                            "mode=%lld alive=%d crop=%d(%lld,%lld,%lld,%lld) tex=%d "
                            "fraction=%d,%d scale=%lld,%lld authored_x=%d\n",
                            l.id.c_str(), l.file.c_str(), int(l.visible),
                            (long long)l.alpha, (long long)l.z,
                            (long long)l.x, (long long)l.y,
                            (long long)l.sx, (long long)l.sy, int(draw), (long long)l.mode,
                            int(l.bt_alive), int(l.has_crop),
                            (long long)l.cx, (long long)l.cy,
                            (long long)l.cw, (long long)l.ch,
                            int(renderer->texture_ready(l.file)), int(l.x_fraction), int(l.y_fraction),
                            (long long)l.scale_x, (long long)l.scale_y, int(l.authored_x));
                        std::cerr << lb;
                        if (++n > 2000) break;
                    }
                    std::cerr << "[layer] total=" << n << "\n";
                };
                if (f == layer_dump_at) dump_sp_layers();
                // fill42: 周期层 dump（YURIS_LAYER_EVERY=N）。必须同时给
                // YURIS_LAYER_DUMP_FILTER（如 SPLBUF / @file），否则每 N 帧全量
                // dump（上限 2000 行）会把 8MB run.log 撑爆。
                static const uint64_t layer_every = [] {
                    const char* e = std::getenv("YURIS_LAYER_EVERY");
                    return (e && *e) ? std::strtoull(e, nullptr, 10) : uint64_t(0);
                }();
                if (layer_every && f % layer_every == 0 && !layer_filter.empty()) {
                    std::cerr << "[layer] periodic f=" << f << " filter=" << layer_filter << "\n";
                    dump_sp_layers();
                }
                if (dump_next_frame) { dump_sp_layers(); dump_next_frame = false; }
                // fill17: 按钮列实测（YURIS_BT_DUMP=<frame>）——定位 hit-test 坐标
                static const uint64_t bt_dump_at = [] {
                    const char* d = std::getenv("YURIS_BT_DUMP");
                    return (d && *d) ? std::strtoull(d, nullptr, 10) : ~uint64_t(0);
                }();
                if (f == bt_dump_at) {
                    for (int sl = 0; sl < 1400; ++sl) {
                        std::string nm = vm.vars().get(1214, sl).as_str();
                        std::string nm16 = vm.vars().get(1216, sl).as_str();   // fill38: TIP 窗等无 1214
                        if (nm.empty() && nm16.empty()) continue;
                        int64_t g = vm.vars().get(1281, sl).as_int();
                        char bb[512];
                        std::snprintf(bb, sizeof bb,
                            "[bt] s=%d name=%s g=%lld xoff=%lld gx=%lld extra=%lld w=%lld "
                            "yoff=%lld gy=%lld extraY=%lld h=%lld vis=%lld/%lld/%lld k1216=%s"
                            " k1221=%lld k1248=%lld u159=%lld d163=%lld\n",
                            sl, nm.c_str(), (long long)g,
                            (long long)vm.vars().get(1288, sl).as_int(),
                            (long long)vm.vars().get(1304, g).as_int(),
                            (long long)vm.vars().get(1230, sl).as_int(),
                            (long long)vm.vars().get(1237, sl).as_int(),
                            (long long)vm.vars().get(1289, sl).as_int(),
                            (long long)vm.vars().get(1305, g).as_int(),
                            (long long)vm.vars().get(1231, sl).as_int(),
                            (long long)vm.vars().get(1238, sl).as_int(),
                            (long long)vm.vars().get(1219, sl).as_int(),
                            (long long)vm.vars().get(1220, sl).as_int(),
                            (long long)vm.vars().get(1222, sl).as_int(),
                            vm.vars().get(1216, sl).as_str().c_str(),
                            (long long)vm.vars().get(1221, sl).as_int(),
                            (long long)vm.vars().get(1248, sl).as_int(),
                            (long long)vm.vars().get(159, -1).as_int(),
                            (long long)vm.vars().get(163, -1).as_int());
                        std::cerr << bb;
                    }
                }
                // fill18/T41: 按钮槽位表被 POP/INIT 压实 → 重扫存活槽（死槽层不绘制）
                // fill40/A6: 脏标记合并 + 最短 5 帧一次（新层默认 bt_alive=true，
                // 延迟只会让已销毁按钮多留 ≤5 帧，不会隐藏新按钮）。
                if (vm.take_bt_dirty()) rescan_bt();
                // fill22/T47: es.SP 槽位坐标表诊断（3399/3400=2x 坐标, 3402/3403=/2）
                if (const char* spf = sp_log) {
                    static uint64_t sp_at = std::strtoull(spf, nullptr, 10);
                    if (sp_at && f == sp_at) {
                        std::cerr << "[spvar] 4057=" << vm.vars().get(4057, 0).as_int()
                                  << " 4058=" << vm.vars().get(4058, 0).as_int()
                                  << " 4059=" << vm.vars().get(4059, 0).as_int() << "\n";
                        for (int s = 1; s <= 10; ++s)
                            std::cerr << "[spvar] slot=" << s
                                      << " x=" << vm.vars().get(3399, s).as_int()
                                      << " y=" << vm.vars().get(3400, s).as_int()
                                      << " cx=" << vm.vars().get(3402, s).as_int()
                                      << " cy=" << vm.vars().get(3403, s).as_int()
                                      << " state=" << vm.vars().get(3477, s).as_int()
                                      << " name=" << vm.vars().get(3482, s).as_str() << "\n";
                        for (int s : {6, 7}) {
                            std::string dump = "[spall] slot=" + std::to_string(s);
                            for (int iv = 3380; iv <= 3540; ++iv) {
                                auto v = vm.vars().get(iv, s);
                                int64_t n = v.as_int();
                                std::string str = v.typ == 3 ? v.s : std::string();
                                if (n != 0 || !str.empty())
                                    dump += " " + std::to_string(iv) + "=" +
                                            (str.empty() ? std::to_string(n) : str);
                            }
                            std::cerr << dump << "\n";
                        }
                    }
                }
                // fill28/T53: 同一角色目录（cg\stand\<dir>\…，dir=han/man）≥2 张不同
                // 立绘同时在屏 → 姿势/表情交叉淡化的瞬帧被旧布局误判为两个角色。
                // YURIS_DUP_LOG: 帧号 + 两张文件名/alpha；YURIS_SHOT_ON_DUP: 自动截图
                // （文件名含帧号 + 两张 basename），每个文件对首次命中拍一张。
                if (dup_log || shot_on_dup) {
                    struct SLine { std::string id, file, dir, base; int alpha = 0; };
                    std::vector<SLine> ss;
                    for (const auto& kv : renderer->layers()) {
                        const gfx::Layer& l = kv.second;
                        if (!l.visible || !l.bt_alive || l.file.empty()) continue;
                        if (!renderer->texture_ready(l.file)) continue;
                        if (l.alpha <= 0) continue;
                        std::string f2 = l.file;
                        for (auto& c : f2) if (c == '/') c = '\\';
                        size_t p = f2.find("\\stand\\");
                        if (p == std::string::npos) continue;
                        std::string rest = f2.substr(p + 7);
                        size_t q = rest.find('\\');
                        std::string dir = (q == std::string::npos) ? std::string() : rest.substr(0, q);
                        std::string base = (q == std::string::npos) ? rest : rest.substr(q + 1);
                        ss.push_back({l.id, f2, dir.empty() ? base : dir, base, (int)l.alpha});
                    }
                    std::map<std::string, std::vector<const SLine*>> g;
                    for (auto& s : ss) g[s.dir].push_back(&s);
                    for (auto& gv : g) {
                        std::map<std::string, int> fa;   // file → max alpha
                        for (const SLine* s : gv.second) {
                            auto it = fa.find(s->file);
                            if (it == fa.end() || s->alpha > it->second) fa[s->file] = s->alpha;
                        }
                        if (fa.size() < 2) continue;      // 同文件双缓冲 = 正常交叉淡化
                        std::vector<std::pair<int, std::string>> top;
                        for (auto& fv : fa) top.emplace_back(fv.second, fv.first);
                        std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) {
                            if (x.first != y.first) return x.first > y.first;
                            return x.second < y.second;
                        });
                        // 文件名按字典序固定，避免淡入淡出过程中 a/b 交换
                        std::string fa1 = top[0].second, fa2 = top[1].second;
                        if (fa1 > fa2) std::swap(fa1, fa2);
                        std::string key = gv.first + "|" + fa1 + "|" + fa2;
                        static std::map<std::string, std::string> last;
                        static std::set<std::string> shot_done;
                        if (last[gv.first] != key) {
                            last[gv.first] = key;
                            if (dup_log)
                                std::cerr << "[dup] f=" << f << " dir=" << gv.first
                                          << " a=" << top[0].second << "(" << top[0].first << ")"
                                          << " b=" << top[1].second << "(" << top[1].first << ")\n";
                        }
                        if (shot_on_dup && top[0].first >= 64 &&
                            top[1].first >= 64 && !shot_done.count(key)) {
                            shot_done.insert(key);
                            auto base_of = [](const std::string& p) {
                                size_t q = p.rfind('\\');
                                return q == std::string::npos ? p : p.substr(q + 1);
                            };
                            auto sane = [](std::string s) {
                                for (auto& c : s)
                                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                          (c >= '0' && c <= '9'))) c = '_';
                                return s;
                            };
                            renderer->request_screenshot(
                                shot_dir + "/dup_f" + std::to_string(f) + "_" +
                                sane(base_of(fa1)) + "__" + sane(base_of(fa2)) + ".png");
                        }
                    }
                }
                // fill22/T47: 双人（两张不同立绘都完成淡入）自动截图 + 下一帧 dump 生效坐标
                if (const char* ds = std::getenv("YURIS_DUP_SHOT")) {
                    const gfx::Layer* a = renderer->find_layer("SPLBUF601");
                    const gfx::Layer* b = renderer->find_layer("SPLBUF701");
                    auto is_stand = [](std::string s) {
                        for (auto& c : s) if (c == '/') c = '\\';
                        return s.find("\\stand\\") != std::string::npos;
                    };
                    if (a && b && a->visible && b->visible && a->alpha >= 200 && b->alpha >= 200 &&
                        !a->file.empty() && !b->file.empty() && a->file != b->file &&
                        is_stand(a->file) && is_stand(b->file) &&
                        renderer->texture_ready(a->file) && renderer->texture_ready(b->file)) {
                        static std::string last_pair;
                        std::string k = a->file + "|" + b->file;
                        if (k != last_pair) {
                            last_pair = k;
                            renderer->request_screenshot(std::string(ds) + "/pair_" +
                                                         std::to_string(f) + ".png");
                            dump_next_frame = true;
                        }
                    }
                }
                // fill22/T47: 单立绘回归取证——首个"仅 1 张 stand 立绘且淡入完成"帧截图+dump
                if (const char* os = std::getenv("YURIS_ONE_SHOT")) {
                    auto is_stand = [](std::string s) {
                        for (auto& c : s) if (c == '/') c = '\\';
                        return s.find("\\stand\\") != std::string::npos;
                    };
                    const gfx::Layer* only = nullptr;
                    int cnt = 0;
                    for (const auto& kv : renderer->layers()) {
                        const auto& l = kv.second;
                        int64_t b = 0;
                        if (l.id.compare(0, 6, "SPLBUF") != 0) continue;
                        if (l.id.size() > 7 && l.id[6] == 'a') continue;
                        for (size_t i = 6; i < l.id.size() && l.id[i] >= '0' && l.id[i] <= '9'; ++i)
                            b = b * 10 + (l.id[i] - '0');
                        if (b < 600 || b > 999) continue;
                        if (!l.visible || l.file.empty() || l.alpha < 200) continue;
                        if (!is_stand(l.file) || !renderer->texture_ready(l.file)) continue;
                        only = &l; ++cnt;
                    }
                    if (cnt == 1 && only) {
                        static std::string last_one;
                        if (only->file != last_one) {
                            last_one = only->file;
                            renderer->request_screenshot(std::string(os) + "/one_" +
                                                         std::to_string(f) + ".png");
                            dump_next_frame = true;
                        }
                    }
                }
                // fill21: 场景切换审计——mode / 系统脚本号变化 → 日志 + 自动截图
                {
                    static std::string s_last_mode;
                    static uint32_t s_last_scr = 0xFFFFFFFFu;
                    static int s_n = 0;
                    static uint64_t s_last_shot_frame = 0;
                    std::string smode = sdl_input && sdl_input->mode_get ? sdl_input->mode_get() : "";
                    uint32_t sscr = vm.active_iscr();
                    bool changed = (smode != s_last_mode) || (sscr != s_last_scr);
                    if (changed) {
                        // fill39: scene 日志最短间隔 15 帧（标题 scr 8↔69 每 2 帧翻转，
                        // 逐帧 flush 到 sdmc 是帧率杀手）；同一 mode/scr 连续重复只记一次。
                        static uint64_t s_last_scene_log = 0;
                        if (std::getenv("YURIS_SCENE_LOG") && f - s_last_scene_log >= 15) {
                            s_last_scene_log = f;
                            std::cerr << "[scene] f=" << f << " n=" << s_n
                                      << " scr=" << sscr << " mode=" << smode << "\n";
                        }
                        if (const char* sd = std::getenv("YURIS_SCENE_SHOT")) {
                            if (f - s_last_shot_frame >= 20) {   // 防抖（过渡期间 mode 抖动）
                                s_last_shot_frame = f;
                                ++s_n;
                                std::string clean = smode;
                                for (auto& ch : clean)
                                    if (!(ch >= 'A' && ch <= 'Z') && !(ch >= 'a' && ch <= 'z') &&
                                        !(ch >= '0' && ch <= '9')) ch = '_';
                                renderer->request_screenshot(
                                    std::string(sd) + "/scene_" + std::to_string(s_n) +
                                    "_f" + std::to_string(f) + "_s" + std::to_string(sscr) +
                                    "_" + clean + ".png");
                            }
                        }
                        s_last_mode = smode;
                        s_last_scr = sscr;
                    }
                }
                // fill25: 帧计划显式命名截图（frame:name）与 quit
                {
                    static const std::vector<std::pair<uint64_t, std::string>> shot_plan = [] {
                        std::vector<std::pair<uint64_t, std::string>> v;
                        const char* sp = std::getenv("YURIS_SHOT_PLAN");
                        if (!sp) return v;
                        std::string s(sp); size_t p = 0;
                        while (p < s.size()) {
                            size_t q = s.find(',', p);
                            std::string tok = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
                            size_t c = tok.find(':');
                            if (c != std::string::npos)
                                v.emplace_back(std::strtoull(tok.substr(0, c).c_str(), nullptr, 10),
                                               tok.substr(c + 1));
                            if (q == std::string::npos) break;
                            p = q + 1;
                        }
                        return v;
                    }();
                    for (auto& sp : shot_plan)
                        if (f == sp.first)
                            renderer->request_screenshot(shot_dir + "/" + sp.second + ".png");
                    static const uint64_t quit_at = [] {
                        const char* q = std::getenv("YURIS_QUIT_AT");
                        return (q && *q) ? std::strtoull(q, nullptr, 10) : uint64_t(0);
                    }();
                    if (quit_at && f == quit_at) {
                        std::cerr << "[ui] quit at f=" << f << "\n";
                        vm.request_quit();
                    }
                }
                const auto& focus = sdl_input->focus_bounds;
                renderer->set_controller_focus(picture || backlog_open_ || screen == "ES.TITLE" ? gfx::SrcRect{} : focus);
                if (!screen.empty() && screen != previous_screen) {
                    auto reveal = gfx::EntryReveal::None;
                    if (title_seen && screen == "ES.GAMEMAIN")
                        reveal = previous_screen == "ES.TITLE" ? gfx::EntryReveal::Gameplay
                                                               : gfx::EntryReveal::ResumeGameplay;
                    else if (screen == "ES.SAVE" && previous_screen != "ES.SAVECONF")
                        reveal = gfx::EntryReveal::Save;
                    else if (screen == "ES.LOAD" && previous_screen != "ES.LOADCONF")
                        reveal = gfx::EntryReveal::Load;
                    renderer->begin_scene_reveal(reveal);
                    previous_screen = screen;
                }
                int drawn = renderer->present();
                sdl_input->pause_opening_clock = renderer->opening_art_pending();
                if (std::getenv("YURIS_CLICK_LOG")) {
                    static uint64_t last_vm = 0, last_present = 0, last_text = 0, last_texture = 0;
                    auto& input = *sdl_input;
                    const uint64_t steps_time = vm.phase_ns()[3];
                    const auto present = renderer->present_ns();
                    const auto text_time = renderer->text_ns();
                    const auto texture = renderer->tex_ns();
                    if (input.confirm_time) {
                        const auto elapsed = SDL_GetTicks() - input.confirm_time;
                        if (screen == "ES.GAMEMAIN" && std::getenv("YURIS_VM_TASK_TIMES"))
                            std::cerr << "[response-cost] f=" << f << " ms=" << elapsed
                                      << " vm=" << (steps_time-last_vm)/1000000.0
                                      << " gfx=" << (present-last_present)/1000000.0
                                      << " text=" << (text_time-last_text)/1000000.0
                                      << " tex=" << (texture-last_texture)/1000000.0 << '\n';
                        if (elapsed >= 200 && screen == "ES.GAMEMAIN") {
                            std::cerr << "[dialog-wait] f=" << f << " ms=" << elapsed;
                            for (const auto& id : vm.task_order()) {
                                const auto* task = vm.find_task(id);
                                if (task) std::cerr << " " << id << "=" << task->iscr << ":" << task->pc
                                    << "/" << task->steps_in_frame << "/" << task->sleep_frames;
                            }
                            std::cerr << "\n";
                        }
                        if (input.presented_line != vm.current_text() || input.presented_screen != screen) {
                            std::cerr << "[response] f=" << f << " ms=" << elapsed << " screen=" << screen << "\n";
                            input.confirm_time = 0;
                        } else if (elapsed > 1500) input.confirm_time = 0;
                    }
                    input.presented_screen = screen;
                    input.presented_line = vm.current_text();
                    last_vm = steps_time;
                    last_present = present;
                    last_text = text_time;
                    last_texture = texture;
                }
                if (f % 30 == 0) {
                    // fill21: YURIS_VIDEO_LOG=1 → 状态行改到 stderr（--trace NUL 时取 fps 用）
                    std::ostream& vout = std::getenv("YURIS_VIDEO_LOG") ? std::cerr : *tr;
                    vout << "[video] frame=" << f << " drawn=" << drawn
                        << " fps=" << int(renderer->fps())
                        << " tex_bytes=" << renderer->texture_bytes()
                        << " e244=" << vm.vars().get_scalar(244).as_int()
                        << " l147=" << vm.vars().get_scalar(147).as_int()
                        << " mx133=" << vm.vars().get_scalar(133).as_int()
                        << " my138=" << vm.vars().get_scalar(138).as_int()
                        << " w1237_1=" << vm.vars().get(1237, 1).as_int()
                        << " h1238_1=" << vm.vars().get(1238, 1).as_int()
                        << " btnslot=" << vm.vars().get_scalar(1487).as_int()
                        << " w_hit=" << vm.vars().get(1237, vm.vars().get_scalar(1487).as_int()).as_int()
                        << " h_hit=" << vm.vars().get(1238, vm.vars().get_scalar(1487).as_int()).as_int()
                        << " tspeed=" << renderer->text_speed()
                        << " trev=" << renderer->text_revealed()
                        << " ox=" << vm.vars().get_scalar(1489).as_int()
                        << " oy=" << vm.vars().get_scalar(1490).as_int() << "\n";
                }
            }
            of_ns_accum += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - of_t0).count());
        };
        // fill40/T64: 焦点候选的层判据（可见/可悬停）。层 id = BT.<前缀><1216 名><末位>；
        // bt_slot_name() 还原名字。槽矩形缺失时用层坐标 + 32×32（按钮图尺寸）。
        // focus_prepare 每次 dpad 按下重建一次 name→(x,y,alive)，避免每槽全层扫描。
        if (sdl_input && renderer && !skip_sdl) {
            static thread_local std::map<std::string, std::array<int64_t, 3>> focus_idx;
            sdl_input->focus_prepare = [&renderer]() {
                focus_idx.clear();
                for (const auto& kv : renderer->layers()) {
                    const gfx::Layer& l = kv.second;
                    if (l.file.empty()) continue;
                    // fill43/T69: 只认"当前屏幕真的在画"的按钮层。此前只看 bt_alive，
                    // 标题界面上游戏内工具栏（ES.GAMEMAIN.BTN.*）虽然没显示却仍是候选
                    // → Up/Down 在标题 5 项和隐藏工具栏之间来回跳，用户要按很多次才停住。
                    if (!l.visible || !l.bt_alive) continue;
                    std::string nm = bt_slot_name(l.id);
                    if (nm.empty()) continue;
                    auto it = focus_idx.find(nm);
                    if (it == focus_idx.end()) focus_idx[nm] = { l.x, l.y, 1 };
                    else if (!it->second[2]) it->second = { l.x, l.y, 1 };
                }
            };
            sdl_input->slot_layer_alive = [](const std::string& name) {
                auto it = focus_idx.find(name);
                return it != focus_idx.end() && it->second[2] != 0;
            };
            sdl_input->slot_layer_rect = [](const std::string& name,
                                            int64_t& x, int64_t& y,
                                            int64_t& w, int64_t& h) {
                auto it = focus_idx.find(name);
                if (it == focus_idx.end()) return false;
                x = it->second[0]; y = it->second[1]; w = 32; h = 32;
                return true;
            };
        }
        vm.set_display(std::make_shared<vm::DisplayHooks>(std::move(dh)));
#ifndef __SWITCH__
        SDL_PumpEvents();   // fill40/A1: Switch 不碰 SDL 事件泵（见 poll 注释）
#endif
    }
    else {
        // fill37: PC 对照路径——headless（不开窗口）也支持 YURIS_CLICK_IN_MODE 合成点击，
        // 与 --video 共用 SdlInputProvider 的 click_in_mode/[click] 诊断（SDL 无窗口时
        // 手柄/鼠标事件为空，只有合成路径生效）。不设该 env 时仍走 FakeInputProvider。
        // fill40/A4: YURIS_SYNTH_INPUT=1 只启用合成输入装置（无 imclick），用于
        // "指针预置 N 帧后 A" 的点击延迟对照（PC headless）。
        const char* ci = std::getenv("YURIS_CLICK_IN_MODE");
        const char* synth_in = std::getenv("YURIS_SYNTH_INPUT");
        if (ci || synth_in) {
            sdl_input = std::make_shared<SdlInputProvider>();
            sdl_input->synthetic_only = true;   // 忽略宿主真实手柄/键盘（避免 B 键噪声）
            if (ci) {
            std::string s2(ci); size_t p2 = 0;
            while (p2 < s2.size()) {
                size_t q2 = s2.find(',', p2);
                std::string tok = s2.substr(p2, q2 == std::string::npos ? std::string::npos : q2 - p2);
                size_t c1 = tok.find(':');
                size_t c2p = c1 == std::string::npos ? std::string::npos : tok.find(':', c1 + 1);
                size_t c3 = c2p == std::string::npos ? std::string::npos : tok.find(':', c2p + 1);
                size_t c4 = c3 == std::string::npos ? std::string::npos : tok.find(':', c3 + 1);
                if (c4 != std::string::npos) {
                    SdlInputProvider::InModeClick u;
                    u.mode = tok.substr(0, c1);
                    u.x = std::atoi(tok.substr(c1 + 1, c2p - c1 - 1).c_str());
                    u.y = std::atoi(tok.substr(c2p + 1, c3 - c2p - 1).c_str());
                    u.period = std::strtoull(tok.substr(c3 + 1, c4 - c3 - 1).c_str(), nullptr, 10);
                    u.left = std::atoi(tok.substr(c4 + 1).c_str());
                    if (u.period == 0) u.period = 120;
                    if (u.left <= 0) u.left = 1;
                    sdl_input->click_in_mode.push_back(u);
                }
                if (q2 == std::string::npos) break;
                p2 = q2 + 1;
            }
            }
            sdl_input->live_rect = [&vm]() -> std::pair<int,int> {
                return { (int)vm.vars().get_scalar(1489).as_int(),
                         (int)vm.vars().get_scalar(1490).as_int() };
            };
            sdl_input->mode_get = [&vm]() -> std::string {
                std::string m = vm.vars().get_scalar(1046).as_str();
                std::string a = vm.vars().get_scalar(1047).as_str();
                std::string b = vm.vars().get_scalar(1211).as_str();
                if (!a.empty()) { if (!m.empty()) m += "|"; m += a; }
                if (!b.empty()) { if (!m.empty()) m += "|"; m += b; }
                return m;
            };
            sdl_input->var_i = [&vm](int i, int k) { return vm.vars().get(i, k).as_int(); };
            sdl_input->var_s = [&vm](int i, int k) { return vm.vars().get(i, k).as_str(); };
            vm.set_input(sdl_input);
            std::cerr << "[click] headless synthetic input: " << (ci ? ci : "synth") << "\n";
        }
        vm.set_hooks(hooks);
        vm.set_max_steps(max_steps);
        vm.set_max_frames(max_frames);
    }
    if (sdl_input && sdl_input->quit_requested) { std::cerr << "[run] quit requested\n"; return 0; }
    // 启动入口：SYSTEM_START 标签，或 --entry <label> / --entry <iscr>
    uint32_t start_iscr = 0; size_t start_pc = 0; bool found = false;
    for (const auto& l : yslb.labels)
        if (l.name == "SYSTEM_START") { start_iscr = l.iscr; start_pc = l.pos; found = true; break; }
    if (!found) { std::cerr << "SYSTEM_START label not found\n"; return 2; }
    if (!entry.empty()) {
        size_t colon = entry.find(':');
        if (colon != std::string::npos) {
            // --entry iscr:pc（填充#4: 跳入指定脚本的指定 pc——BGM 触发实证用）
            start_iscr = uint32_t(std::strtoul(entry.substr(0, colon).c_str(), nullptr, 10));
            start_pc = std::strtoull(entry.substr(colon + 1).c_str(), nullptr, 10);
        } else if (all_of(entry.begin(), entry.end(), ::isdigit)) {
            start_iscr = uint32_t(std::stoi(entry)); start_pc = 0;
        } else {
            bool hit = false;
            for (const auto& l : yslb.labels)
                if (l.name == entry) { start_iscr = l.iscr; start_pc = l.pos; hit = true; break; }
            if (!hit) { std::cerr << "entry label not found: " << entry << "\n"; return 2; }
        }
    }
    std::cerr << "[run] start scr=" << start_iscr << " pc=" << start_pc
              << " scripts=" << loaded << "\n";
    auto reason = vm.run(start_iscr, start_pc);
    const char* rs = reason == vm::Vm::StopReason::TitleReached ? "TitleReached"
                   : reason == vm::Vm::StopReason::StepLimit ? "StepLimit"
                   : reason == vm::Vm::StopReason::ScriptEnd ? "ScriptEnd"
                   : reason == vm::Vm::StopReason::ReturnWithoutFrame ? "ReturnWithoutFrame"
                   : reason == vm::Vm::StopReason::UnknownLabel ? "UnknownLabel"
                   : reason == vm::Vm::StopReason::InputWait ? "InputWait"
                   : reason == vm::Vm::StopReason::MaxFrames ? "MaxFrames" : "None";
    if (audio_mgr)
        std::cerr << "[video] sound loads=" << snd_loads << " plays=" << snd_plays
                  << " active_ch=" << audio_mgr->active_channels()
                  << " gain master=" << audio_mgr->master_volume()
                  << " bgm=" << audio_mgr->base_volume(audio::Channel::BGM)
                  << " se=" << audio_mgr->base_volume(audio::Channel::SE)
                  << " vo=" << audio_mgr->base_volume(audio::Channel::VOICE) << "\n";
#ifdef _WIN32
    {   // 内存水位（验收: 帧率/内存水位打印）
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
            std::cerr << "[run] mem=" << pmc.WorkingSetSize / (1024 * 1024) << "MB\n";
    }
#endif
    size_t kinds = 0;
    for (auto cnt : vm.stats().seen) if (cnt) ++kinds;
    std::cerr << "[run] stop=" << rs << " steps=" << kinds << " kinds,"
              << " unknown_gosub=" << vm.unknown_gosub_count()
              << " error=" << (vm.last_error().empty() ? "-" : vm.last_error()) << "\n";
    // 停点自动存档（填充#4 验收: --save-file 于干净停点落盘全状态）
    if (!save_file.empty()) {
        if (vm.save_state_file(save_file))
            std::cerr << "[run] state saved: " << save_file
                      << " (backlog=" << vm.backlog().size() << ")\n";
        else
            std::cerr << "[run] state save FAILED: " << save_file << "\n";
    }
    // 覆盖率 JSON（cmd_id → {name, count}）
    if (!coverage_path.empty()) {
        Bytes out;
        std::string j = "{\n";
        bool first = true;
        for (size_t i = 0; i < yscm.cmds.size(); ++i) {
            uint64_t cnt = i < vm.stats().seen.size() ? vm.stats().seen[i] : 0ULL;
            char buf[512];
            std::snprintf(buf, sizeof buf, "%s  \"%zu\": {\"name\": \"%s\", \"count\": %llu}",
                          first ? "" : ",\n", i, yscm.cmds[i].name.c_str(),
                          (unsigned long long)cnt);
            j += buf;
            first = false;
        }
        j += "\n}\n";
        write_file(coverage_path, Bytes(j.begin(), j.end()));
        std::cerr << "[run] coverage -> " << coverage_path << "\n";
    }
    // 干净停点（无崩溃）: 标题到达 / 脚本终了 / 步数上限 / 输入等待——均视为正常 headless 退出
    return (reason == vm::Vm::StopReason::TitleReached || reason == vm::Vm::StopReason::ScriptEnd ||
            reason == vm::Vm::StopReason::StepLimit  || reason == vm::Vm::StopReason::InputWait) ? 0 : 1;
}

// ---- --assets-test N：Graphics 卷 PNG 翻页上屏 + Sounds 卷 OGG 播放（资产线验收兜底） ----
static int run_assets_test(const Config& cfg, const std::string& root, int count) {
    auto vols = open_volumes(cfg, root);
    if (vols.empty()) { std::cerr << "no volumes\n"; return 2; }
    auto var = ypf::Variant::for_version(cfg.engine_version);
    gfx::Renderer ren;
    if (!ren.init(1280, 720, "yuris-nx --assets-test")) { std::cerr << "renderer fail\n"; return 2; }
    audio::AudioManager aud;
    bool audio_ok = aud.init();
    // 收集 Graphics 卷 PNG 列表（按 entry 顺序）与 Sounds 卷 OGG 首个
    std::vector<std::pair<std::string, const ypf::Entry*>> pngs;
    std::string ogg_vol, ogg_name;
    for (const auto& vol : vols) {
        for (const auto& e : vol.arc.entries) {
            std::string nm = e.name;
            for (auto& c : nm) c = char(std::toupper(unsigned(c)));
            if (nm.size() > 4 && nm.substr(nm.size() - 4) == ".PNG")
                pngs.emplace_back(vol.name, &e);
            if (audio_ok && ogg_name.empty() && nm.size() > 4 &&
                nm.substr(nm.size() - 4) == ".OGG") { ogg_vol = vol.name; ogg_name = e.name; }
        }
    }
    std::cerr << "[assets] png=" << pngs.size() << " ogg_first=" << ogg_name << "\n";
    if (count > int(pngs.size())) count = int(pngs.size());
    // 播放首个 OGG（VFS 键 = 卷内 entry 原名; 无扩展名→.OGG→.WAV 顺序由 resolve_audio 完成）
    if (!ogg_name.empty()) {
        Vfs vfs;
        vfs.add_volume(ogg_vol, root + "/" + ogg_vol, var);
        Bytes b;
        std::string rp;
        std::string base = ogg_name.substr(0, ogg_name.size() - 4);   // 去掉 .OGG 尾
        if (vfs.resolve_audio(base, rp, b) || vfs.read_plain(ogg_name, b)) {
            aud.load("TEST_BGM", b, audio::Channel::BGM);
            aud.play("TEST_BGM", 0, 0);
            std::cerr << "[assets] playing " << ogg_name
                      << " bytes=" << b.size()
                      << " sdl_err=" << SDL_GetError() << "\n";
        }
    }
    // 翻页循环: 每张 1.2 秒
    for (int i = 0; i < count; ++i) {
        std::string vpath = pngs[i].second->name;
        Vfs vfs;
        vfs.add_volume(pngs[i].first, root + "/" + pngs[i].first, var);
        Bytes b;
        if (!vfs.read_plain(vpath, b)) continue;
        gfx::Layer l; l.id = "PAGE"; l.file = vpath; l.visible = true; l.alpha = 256;
        ren.set_layer(l);
        ren.request_texture(vpath, b);
        uint32_t t0 = SDL_GetTicks();
        bool rapid = std::getenv("YURIS_RAPID") != nullptr;   // 实验: 高速无延时循环
        uint32_t frames_this = rapid ? 200u : 720u;   // rapid: 每页 200 帧高速渲染压力
        for (uint32_t fr = 0; fr < frames_this; ++fr) {
            SDL_PumpEvents();
            ren.present();
            if (!rapid) SDL_Delay(8);
        }
        std::cerr << "[assets] shown " << i << ": " << vpath
                  << " playing_ch=" << aud.active_channels() << "\n";
    }
    ren.shutdown();
    // 出声证据: 翻页期间 OGG 应持续播放（mixer 通道占用）
    std::cerr << "[assets] done: playing_ch=" << aud.active_channels()
              << " bgm_playing=" << (aud.playing("TEST_BGM") ? 1 : 0) << "\n";
    return 0;
}

static int run_info(const Config& cfg, const std::string& root) {
    std::cerr << "[info] opening volumes\n";
    auto vols = open_volumes(cfg, root);
    if (vols.empty()) { std::cerr << "no volumes loaded\n"; return 2; }
    std::cerr << "[info] volumes loaded\n";
    std::cout << "engine version: " << cfg.engine_version << "\n";
    std::cout << "ystb key: " << std::hex << cfg.ystb_key << std::dec
              << " (" << (cfg.ystb_encrypted ? "encrypted" : "plain") << ")"
              << (cfg.key_source.empty() ? "" : "  source: " + cfg.key_source) << "\n";
    for (const auto& v : vols) {
        std::map<unsigned, int> by_type;
        for (const auto& e : v.arc.entries) by_type[e.file_type]++;
        std::cout << "volume " << v.name << ": ver=" << v.arc.version
                  << " entries=" << v.arc.entry_count
                  << " header_size=" << v.arc.header_size << "  types:";
        for (auto& t : by_type) std::cout << " " << t.first << "x" << t.second;
        std::cout << "\n";
    }
    meta::Yscm yscm = meta::Yscm::parse(fetch(vols, cfg.yscm_path));
    std::cout << "yscm: version=" << yscm.version << " commands=" << yscm.cmds.size() << "\n";
    for (size_t i = 0; i < yscm.cmds.size(); ++i) {
        std::cout << "  [" << i << "] " << yscm.cmds[i].name << "(";
        for (size_t j = 0; j < yscm.cmds[i].args.size(); ++j) {
            if (j) std::cout << ", ";
            std::cout << yscm.cmds[i].args[j].name;
        }
        std::cout << ")\n";
    }
    try {
        std::cerr << "[info] meta stats\n";
        auto ystl = meta::Ystl::parse(fetch(vols, "ysbin\\yst_list.ybn"));
        auto ystd = meta::Ystd::parse(fetch(vols, "ysbin\\yst.ybn"));
        auto ysvr = meta::Ysvr::parse(fetch(vols, "ysbin\\ysv.ybn"));
        auto yslb = meta::Yslb::parse(fetch(vols, "ysbin\\ysl.ybn"));
        std::cerr << "[info] meta parsed\n";
        std::cout << "ystl: scripts=" << ystl.scrs.size() << "  ystd: vars=" << ystd.nvar
                  << " texts=" << ystd.ntxt << "  ysvr: entries=" << ysvr.vars.size()
                  << "  yslb: labels=" << yslb.labels.size() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "meta stats: " << e.what() << "\n";
    }
    std::cout << "ready. commands: quit\n";
    std::cout.flush();
    std::cerr << "[info] idle loop\n";
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line == "quit" || line == "q") break;
        if (!line.empty()) std::cout << "(idle) unknown command: " << line << "\n";
    }
    std::cerr << "[info] exiting\n";
    std::cout.flush();
    return 0;
}

// ---- --list <substr>: 列出卷内匹配 entry 名（大小写不敏感子串; 资产名考古用） ----
static int run_list(const Config& cfg, const std::string& root, const std::string& substr) {
    auto vols = open_volumes(cfg, root);
    std::string want = substr;
    for (auto& c : want) c = char(std::toupper(unsigned(c)));
    int n = 0;
    for (const auto& v : vols)
        for (const auto& e : v.arc.entries) {
            std::string nm = e.name;
            for (auto& c : nm) c = char(std::toupper(unsigned(c)));
            if (nm.find(want) != std::string::npos) { std::cout << v.name << " :: " << e.name << "\n"; ++n; }
        }
    std::cerr << "[list] " << n << " matches for '" << substr << "'\n";
    return 0;
}

int ynx_shell_main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    std::string root, cfg_path, disasm_out, disasm_file, key_str;
    std::string trace_path, coverage_path, entry;
    std::string save_file, load_file, save_dir = "saves", font_path, list_substr;
    uint64_t autoclick_ms = 0, autoclick_delay_ms = 0;
    uint64_t max_steps = 50'000'000, max_frames = 200'000;
    bool selfcheck = false, plain = false, do_run = false, do_video = false;
    int assets_test_n = 0;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--root") root = argv[++i];
        else if (a == "--config") cfg_path = argv[++i];
        else if (a == "--selfcheck") selfcheck = true;
        else if (a == "--disasm") disasm_out = argv[++i];
        else if (a == "--disasm-file") disasm_file = argv[++i];
        else if (a == "--key") key_str = argv[++i];
        else if (a == "--plain") plain = true;
        else if (a == "--run") do_run = true;
        else if (a == "--trace") trace_path = argv[++i];
        else if (a == "--coverage") coverage_path = argv[++i];
        else if (a == "--max-steps") max_steps = std::stoull(argv[++i]);
        else if (a == "--max-frames") max_frames = std::stoull(argv[++i]);
        else if (a == "--entry") entry = argv[++i];
        else if (a == "--video") do_video = true;
        else if (a == "--assets-test") assets_test_n = std::stoi(argv[++i]);
        else if (a == "--save-file") save_file = argv[++i];       // 填充#4: 停点自动存档
        else if (a == "--load-file") load_file = argv[++i];       // 填充#4: 读档启动
        else if (a == "--save-dir") save_dir = argv[++i];
        else if (a == "--autoclick") autoclick_ms = std::stoull(argv[++i]);  // 无人值守合成点击
        else if (a == "--autoclick-delay") autoclick_delay_ms = std::stoull(argv[++i]); // 首次点击前静默 ms
        else if (a == "--font") font_path = argv[++i];
        else if (a == "--list") list_substr = argv[++i];
    }
    try {
        if (!list_substr.empty()) {
            Config lcfg = Config::load(cfg_path);
            return run_list(lcfg, root, list_substr);
        }
        if (!disasm_file.empty()) {
            Bytes raw = read_file(disasm_file);
            uint32_t key = key_str.empty() ? 0 : uint32_t(std::stoul(key_str, nullptr, 0));
            // 规范的 name 字段用文件基名（与 Python 基准一致）
            std::string base = disasm_file;
            size_t pos = base.find_last_of("/\\");
            if (pos != std::string::npos) base = base.substr(pos + 1);
            // fixture 合成 YSCM 的命令名表（tools/make_fixtures.py 内建顺序）
            std::vector<std::string> names = {"WORD","RETURNCODE","S_INT","LET","IF","IFEND",
                                              "IFBLEND","ELSE","LOOP","LOOPEND","GO","GOSUB","RETURN"};
            auto cmap = ystb::CommandMap::from_names(names);
            auto y = ystb::parse(raw, key, !plain, cmap);
            std::cout << ystb::disasm(y, base, names);
            return 0;
        }
        if (cfg_path.empty() || root.empty()) {
            std::cerr << "usage: ynx --root <dir> --config <config.json> [--selfcheck|--disasm out.txt]\n";
            return 2;
        }
        Config cfg = Config::load(cfg_path);
        if (selfcheck) return run_selfcheck(cfg, root);
        if (do_run) {
            return run_vm(cfg, root, trace_path, max_steps, coverage_path, entry, max_frames, do_video,
                          save_file, load_file, save_dir, autoclick_ms, autoclick_delay_ms, font_path);
        }
        if (assets_test_n > 0) {
            return run_assets_test(cfg, root, assets_test_n);
        }
        if (!disasm_out.empty()) return run_disasm_all(cfg, root, disasm_out);
        return run_info(cfg, root);
    } catch (const std::exception& e) {
        // fill30: 统一错误标记，Switch run.log 用 [error] 检索（PC 语义不变）
        std::cerr << "[error] phase=shell what=" << e.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "[error] phase=shell what=unknown exception\n";
        return 1;
    }
}

// fill20: 平台入口分发——PC 默认 main；Switch 由 src/platform/switch/main_nx.cpp 提供
// main（编译时 -DYNX_PLATFORM_MAIN 屏蔽此包装），复用同一 shell 行为。
#ifndef YNX_PLATFORM_MAIN
int main(int argc, char** argv) { return ynx_shell_main(argc, argv); }
#endif
