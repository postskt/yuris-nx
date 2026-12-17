// main_nx.cpp — Nintendo Switch (libnx) 平台入口（fill20 / fill30）
// 复用 src/shell 的同一套 run_vm/DisplayHooks/输入桥；本文件只做平台装配：
//   数据根（root.txt > romfs: > sdmc）、目录创建、单文件日志、环境旋钮、内存/帧时间采样。
//
// 数据布局：
//   NRO/hbmenu：sdmc:/switch/yuris-nx/{config.json,pac/*.ypf}
//   安装版 NSP：romfs:/{config.json,pac/*.ypf}（程序 NCA 内置数据）
//   辅助目录始终在 sdmc:/switch/yuris-nx/（saves/shots/tmp/run.log/nx_input.txt）
#define SDL_MAIN_HANDLED
#include <switch.h>
#include <SDL2/SDL.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <malloc.h>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include "../../core/vfs.hpp"

int ynx_shell_main(int argc, char** argv);   // src/shell/main.cpp（-DYNX_PLATFORM_MAIN 屏蔽其 main）

// 编译期构建标记（LayeredFS main mod 热替换证据用；默认 build 由 Makefile 决定）
#ifndef YNX_BUILD_TAG
#define YNX_BUILD_TAG "fill30-base"
#endif

// devkitA64 newlib 默认不暴露 POSIX setenv 原型（__POSIX_VISIBLE 未开）；libc 里有实现。
extern "C" int setenv(const char* name, const char* value, int overwrite);

namespace {

#ifndef YNX_SD_ROOT
#define YNX_SD_ROOT "sdmc:/switch/yuris-nx"
#endif
constexpr const char* kRoot = YNX_SD_ROOT;
constexpr size_t kLogCapDefault = 8u * 1024u * 1024u;   // fill30: run.log 8MB 上限
u64 g_last_tick = 0;
uint64_t g_last_frame = 0;

// ---- fill30: 单文件日志（截断写 + 上限） ----
// 不用 ofstream：需要精确统计写入字节并在 8MB 处停止（真机 SD 磨损/文件膨胀）。
// 每次启动 fopen(...,"wb") truncate；到上限后写一行 [log] capped 并丢弃后续输出。
class CappedFileBuf : public std::streambuf {
public:
    bool open(const char* path, size_t cap) {
        f_ = std::fopen(path, "wb");
        cap_ = cap;
        written_ = 0;
        capped_ = false;
        return f_ != nullptr;
    }
    bool ok() const { return f_ != nullptr; }
    FILE* file() const { return f_; }
    bool capped() const { return capped_; }
    void close() {
        if (f_) { std::fflush(f_); std::fclose(f_); f_ = nullptr; }
    }
    // 供信号处理器/致命错误使用：绕过 cap，保证 [error] 落盘。
    void write_raw(const char* s, size_t n) {
        if (!f_) return;
        std::fwrite(s, 1, n, f_);
        std::fflush(f_);
    }
protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        if (!f_ || n <= 0) return 0;
        if (capped_) return n;   // 丢弃但声称成功，避免流进入错误态
        size_t want = size_t(n);
        if (written_ + want > cap_) {
            size_t room = cap_ > written_ ? cap_ - written_ : 0;
            if (room) std::fwrite(s, 1, room, f_);
            written_ = cap_;
            static const char msg[] = "\n[log] capped (8MB): further output suppressed\n";
            std::fwrite(msg, 1, sizeof(msg) - 1, f_);
            std::fflush(f_);
            capped_ = true;
            return n;
        }
        size_t w = std::fwrite(s, 1, want, f_);
        written_ += w;
        return std::streamsize(w);
    }
    int overflow(int c) override {
        if (c == EOF) return 0;
        char ch = char(c);
        return xsputn(&ch, 1) == 1 ? c : EOF;
    }
    int sync() override { return f_ ? std::fflush(f_) : 0; }
private:
    FILE* f_ = nullptr;
    size_t written_ = 0;
    size_t cap_ = 0;
    bool capped_ = false;
};

CappedFileBuf g_cap;
std::ostream g_log(&g_cap);

void ensure_dir(const char* p) { mkdir(p, 0777); }

void diag(const char* s) { svcOutputDebugString(s, std::strlen(s)); }

void mem_stats(const char* tag, uint64_t frame) {
    u64 total = 0, used = 0;
    // CUR_PROCESS_HANDLE（0xFFFF8001）：InfoType_Total/UsedMemorySize 在 INVALID_HANDLE 下
    // 返回 InvalidHandle（实测 Ryubing 日志 GetInfo=InvalidHandle）。
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    struct mallinfo mi = mallinfo();
    // 计时用 SVC 读 tick（svcGetSystemTick）；libnx 的 armGetSystemTick/内联 CNTVCT_EL0
    // MRS 在 ARMeilleure 未实现（实测 Unknown MRS 0xD53B2521 崩溃）。19.2MHz。
    u64 now = svcGetSystemTick();
    double fps = 0;
    if (g_last_tick && now > g_last_tick) {
        double secs = double(now - g_last_tick) / 19200000.0;
        fps = double(frame - g_last_frame) / secs;
    }
    g_last_tick = now;
    g_last_frame = frame;
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "[nx] %s f=%llu mem total=%lluMB used=%lluMB heap_used=%lluKB fps=%.1f\n",
                  tag, (unsigned long long)frame,
                  (unsigned long long)(total >> 20), (unsigned long long)(used >> 20),
                  (unsigned long long)(mi.uordblks >> 10), fps);
    g_log << buf << std::flush;
    diag(buf);
}

// ---- fill30: 全局致命错误 ----
// 信号处理器只做 write+fflush+_exit（"能捕的范围内"；Ryubing 下 SIGSEGV 可能由模拟器
// 直接吞掉，不保证触发）。std::exception 在 main 外层 catch，写 [error] 后返回非零。
void fatal_signal(int sig) {
    char b[96];
    int n = std::snprintf(b, sizeof b, "[error] phase=signal sig=%d\n", sig);
    if (n > 0) g_cap.write_raw(b, size_t(n));
    _exit(128 + sig);
}

void install_signal_handlers() {
    std::signal(SIGABRT, fatal_signal);
    std::signal(SIGSEGV, fatal_signal);
    std::signal(SIGFPE, fatal_signal);
    std::signal(SIGILL, fatal_signal);
#ifdef SIGBUS
    std::signal(SIGBUS, fatal_signal);
#endif
}

// fill20: 64 位按需读（libnx fsFileRead）——newlib 的 stdio/ifstream 在本作 >2GB 偏移的
// Graphics 条目上读不到数据；直接走 FS 服务（s64 偏移）。文件句柄按路径缓存。
// fill30: romfs: 路径走 devoptab 的 open/lseek/read（libnx romfs 支持 64 位偏移）。
FsFileSystem g_sd_fs;
bool g_sd_ok = false;
std::map<std::string, FsFile> g_files;
std::map<std::string, int> g_rfds;

bool nx_pread(const char* path, uint64_t off, void* dst, size_t n) {
    std::string p = path;
    if (p.compare(0, 6, "romfs:") == 0) {
        auto it = g_rfds.find(p);
        if (it == g_rfds.end()) {
            int fd = ::open(p.c_str(), O_RDONLY);
            if (fd < 0) return false;
            it = g_rfds.emplace(p, fd).first;
        }
        size_t total = 0;
        while (total < n) {
            // newlib 未声明 pread；lseek+read（devoptab 的 off_t 在 aarch64 为 64 位）
            if (::lseek(it->second, off_t(off + total), SEEK_SET) < 0) break;
            ssize_t got = ::read(it->second, static_cast<char*>(dst) + total, n - total);
            if (got <= 0) break;
            total += size_t(got);
        }
        return total == n;
    }
    if (!g_sd_ok) {
        if (R_FAILED(fsOpenSdCardFileSystem(&g_sd_fs))) return false;
        g_sd_ok = true;
    }
    if (p.compare(0, 5, "sdmc:") == 0) p = p.substr(5);
    if (p.empty() || p[0] != '/') p = "/" + p;
    auto it = g_files.find(p);
    if (it == g_files.end()) {
        FsFile f;
        if (R_FAILED(fsFsOpenFile(&g_sd_fs, p.c_str(), FsOpenMode_Read, &f))) return false;
        it = g_files.emplace(p, f).first;
    }
    size_t total = 0;
    while (total < n) {
        u64 got = 0;
        if (R_FAILED(fsFileRead(&it->second, s64(off + total), static_cast<u8*>(dst) + total,
                                n - total, 0, &got)) || got == 0)
            break;
        total += size_t(got);
    }
    return total == n;
}

// 错误信息里避免把过长的路径整段打出来（保持单行）
std::string trim_line(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    return s;
}

bool config_sane(const std::string& path, std::string& why) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { why = "cannot open"; return false; }
    int c = 0;
    do { c = std::fgetc(f); } while (c == ' ' || c == '\t' || c == '\r' || c == '\n');
    std::fclose(f);
    if (c != '{') { why = "not a JSON object"; return false; }
    return true;
}

}  // namespace

// shell 每帧回调（src/shell/main.cpp: on_frame 内 YNX_PLATFORM_NX 分支调用）
void ynx_platform_tick(uint64_t f) {
    // 帧级面包屑（svcOutputDebugString，不受流缓冲影响）：确认 VM 帧在推进
    if (f == 1 || (f && f % 120 == 0)) {
        char b[64];
        std::snprintf(b, sizeof b, "[nx] frame=%llu\n", (unsigned long long)f);
        diag(b);
    }
    if (f != 0 && f % 600 == 0) mem_stats("tick", f);   // 每 ~10s @60fps
}

int main(int, char**) {
    fsdevMountSdmc();   // 幂等：已挂载时返回错误，忽略

    ensure_dir("sdmc:/switch");
    ensure_dir(kRoot);
    ensure_dir(YNX_SD_ROOT "/shots");
    ensure_dir(YNX_SD_ROOT "/saves");
    ensure_dir(YNX_SD_ROOT "/tmp");

    const char* cap_env = std::getenv("YURIS_LOG_CAP");
    size_t log_cap = kLogCapDefault;
    if (cap_env && *cap_env) {
        unsigned long v = std::strtoul(cap_env, nullptr, 10);
        if (v >= 4096) log_cap = size_t(v);
    }
    bool log_ok = g_cap.open((std::string(kRoot) + "/run.log").c_str(), log_cap);
    if (!log_ok)   // 兜底：SD 根（用于定位 sdmc 写入路径问题）
        log_ok = g_cap.open("sdmc:/yuris-nx.log", log_cap);
    install_signal_handlers();
    {
        char b[128];
        std::snprintf(b, sizeof b, "[nx] log_open=%d cap=%u\n", log_ok ? 1 : 0,
                      (unsigned)log_cap);
        diag(b);
    }
    if (log_ok) {
        // 必须先关 stdio 同步再换 rdbuf：shell 内也会调 sync_with_stdio(false)；
        // 若在换 rdbuf 之后再调，libstdc++ 会重建流缓冲 → 重定向失效（实测日志只剩直写行）。
        std::ios::sync_with_stdio(false);
        std::cout.rdbuf(g_log.rdbuf());
        std::cout.setf(std::ios::unitbuf);   // 状态行立即落盘（cout 默认全缓冲，看不到帧行）
        std::cerr.rdbuf(g_log.rdbuf());
        g_log << "[nx] log started " << YNX_BUILD_TAG << "\n" << std::flush;
        // 启动号/时间戳：证明每次启动 truncate 覆盖（两次运行内容不同）
        {
            std::time_t now = std::time(nullptr);
            std::tm tmv{};
#ifdef _WIN32
            gmtime_s(&tmv, &now);
#else
            if (std::tm* p = std::gmtime(&now)) tmv = *p;
#endif
            char ts[40] = "?";
            std::strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tmv);
            g_log << "[nx] boot ts=" << ts << " tick=" << (unsigned long long)svcGetSystemTick()
                  << " tag=" << YNX_BUILD_TAG << "\n" << std::flush;
        }
    }

    SDL_SetMainReady();
    SDL_InitSubSystem(SDL_INIT_TIMER);
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);

    // fill30: romfs 探测。envIsNso() 由 loader 环境块判定：安装版 NSP = NSO（true），
    // hbmenu/title-takeover 的 NRO = false。仅 NSO 才调用 romfsInit：
    // 无 RomFS 的 NRO 调用它会触发 OpenDataStorageByCurrentProcess（Ryubing 抛
    // KeyNotFound → 进程崩溃，fill20 教训）。romfsInit 失败只记录并回退 sdmc。
    bool nso = envIsNso();
    bool has_next = envHasNextLoad();
    bool has_argv = envHasArgv();
    u64 loader_sz = envGetLoaderInfoSize();
    // Ryujinx 把 NRO 也报成 NSO（envIsNso=1），因此必须再排除 homebrew loader 环境：
    // hbmenu/title-takeover 的 NRO 带 NextLoadPath / argv / loader info；安装版 NSP 没有。
    // Ryujinx 把 NRO 也报成 NSO，且不提供 NextLoadPath/argv/loader info（探测值相同），
    // 没有安全的运行期 RomFS 存在性检查（OpenDataStorageByCurrentProcess 抛 KeyNotFound
    // 会直接终止模拟器）。因此用编译期分型：
    //   默认构建 = NRO/hbmenu（绝不调用 romfsInit）
    //   -DYNX_ROMFS_BUILD=1 = 安装版 NSP（Program NCA 必有 RomFS）
    // 仍保留 env YURIS_ROMFS=0/1 用于取证时强制覆盖。
#if defined(YNX_ROMFS_BUILD)
    bool romfs_should = nso;
#else
    bool romfs_should = false;
#endif
    if (const char* rv = std::getenv("YURIS_ROMFS")) romfs_should = std::atoi(rv) != 0;
    {
        // 先记录探测值再调用 romfsInit：无 RomFS 的进程会在调用处崩，日志必须已落盘。
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "[nx] applet=%d nso=%d next=%d argv=%d loader=%llu should=%d\n",
                      int(appletGetAppletType()), nso ? 1 : 0, has_next ? 1 : 0,
                      has_argv ? 1 : 0, (unsigned long long)loader_sz, romfs_should ? 1 : 0);
        g_log << buf << std::flush;
        diag(buf);
    }
    bool romfs_ok = false;
    Result romfs_rc = -1;
    if (romfs_should) {
        romfs_rc = romfsInit();
        romfs_ok = R_SUCCEEDED(romfs_rc);
        char buf[96];
        std::snprintf(buf, sizeof buf, "[nx] romfs_init=0x%x romfs=%d\n",
                      (unsigned)romfs_rc, romfs_ok ? 1 : 0);
        g_log << buf << std::flush;
        diag(buf);
    }

    // fill27/fill30: 数据根优先级 root.txt > romfs: > sdmc:/switch/yuris-nx
    // root.txt 第一行 = 游戏根目录（package.py 产出 <out>/switch/yuris-nx/<game>）。
    // 辅助目录（shots/saves/tmp/run.log/nx_input.txt）始终固定在 kRoot。
    std::string g_game_root = kRoot;
    bool root_from_txt = false;
    if (!romfs_ok) {
        std::ifstream rf(std::string(kRoot) + "/root.txt");
        std::string line;
        if (rf && std::getline(rf, line)) {
            line = trim_line(line);
            if (line.compare(0, 5, "sdmc:") == 0) {
                g_game_root = line;
                root_from_txt = true;
            }
        }
    }
    if (!root_from_txt && romfs_ok) g_game_root = "romfs:";   // root + "/config.json" = romfs:/config.json
    const std::string g_cfg_path = g_game_root + "/config.json";
    const std::string g_font_path = g_game_root + "/font.ttc";
    const std::string g_root_display = (g_game_root == "romfs:") ? "romfs:/" : g_game_root;

    // fill30: 配置预检——缺失/明显非法时直接 [error] + 干净退出，避免在 Ryubing 上
    // 走 C++ 异常展开（ARMeilleure 未实现 MRS 0xD53B2521，unwinder 会崩）。
    {
        std::string why;
        if (!config_sane(g_cfg_path, why)) {
            g_log << "[error] phase=config what=" << why << " path=" << g_cfg_path << "\n"
                  << std::flush;
            diag("[nx] config fatal\n");
            g_cap.close();
            return 3;
        }
    }

    g_log << "[nx] root=" << g_root_display << " (base=" << kRoot << " src="
          << (root_from_txt ? "root.txt" : (romfs_ok ? "romfs" : "sdmc"))
          << ") build=" << YNX_BUILD_TAG << "\n" << std::flush;
    mem_stats("boot", 0);

    setenv("YURIS_QUIET", "1", 1);                 // 丢弃逐步轨迹（日志只留状态行）
    // 大卷按需装载：Graphics 3.0GB / Sounds 0.66GB 整卷驻留会吃满 applet 堆（~3.2GB）。
    // VFS 只驻留头部+条目表，纹理/音频按需 seek 读+解压（fill20）。fill27: 若
    // config.json 自带 lazy_volumes（package.py --lazy），不设 env，交给 shell 读 config。
    bool cfg_has_lazy = false;
    {
        std::ifstream cf(g_cfg_path, std::ios::binary);
        if (cf) {
            std::string s;
            char buf[4096];
            while (cf.read(buf, sizeof buf) || cf.gcount() > 0)
                s.append(buf, (size_t)cf.gcount());
            cfg_has_lazy = s.find("\"lazy_volumes\"") != std::string::npos;
        }
    }
    if (!std::getenv("YURIS_LAZY_VOL") && !cfg_has_lazy)
        setenv("YURIS_LAZY_VOL", "Graphics,Sounds", 1);
    setenv("YURIS_NO_TITLE_STOP", "1", 1);         // 标题到达后继续（否则立即停）
    setenv("YURIS_SHOT_DIR", YNX_SD_ROOT "/shots", 1);
    // fill30: 默认关闭逐帧/逐条调试日志（scene/video/click）。保持 --trace NUL 等价，
    // run.log 只留里程碑 + 错误。需要诊断时显式设置 YURIS_SCENE_LOG/VIDEO_LOG/CLICK_LOG。
    setenv("TEMP", YNX_SD_ROOT "/tmp", 1);   // 音频临时文件目录（OGG 磁盘装载）
    // fill38: 默认开音频（此前 fill30 首跑为规避 Ryubing 后端差异设了 YURIS_NO_AUDIO=1）。
    // 初始化失败由 audio.cpp 打印原因、shell 回退静音（audio_mgr 置空，不崩）。
    // 排查时可显式 YURIS_NO_AUDIO=1（nx_input 的 dbg 不再影响此项）。
    // fill25: 完整帧计划 sdmc:/switch/yuris-nx/nx_input.txt（免重编，确定性可复现）:
    //   acf N                      → YURIS_AUTOCLICK_FRAMES
    //   click f:x:y                → YURIS_CLICK_AT
    //   key f:KEY:frames           → YURIS_KEY_AT（KEY: A/B/X/Y/L/R/UP/DOWN/LEFT/RIGHT/
    //                                  ENTER/ESC/SPACE/PAGEUP/PAGEDOWN/CTRL 或数字 VK）
    //   imclick MODE:x:y:period:count:start → YURIS_IMCLICK
    //   pointer f:x:y              → YURIS_POINTER_AT（只在第 f 帧预置指针，不点击；fill33）
    //   dpadrepeat N               → YURIS_DPAD_REPEAT（dpad 连发周期帧；默认 6；fill34）
    //   dpadstep Y[:X]             → YURIS_DPAD_STEP（指针步长；默认 96,160；fill35）
    //   shot f:name                → YURIS_SHOT_PLAN（应用内截图 sdmc .../shots/name.png）
    //   focuslog 1                 → YURIS_FOCUS_LOG（dpad 每次按下打印全部槽位/层判据；fill40）
    //   novsync 1                  → YURIS_NOVSYNC（不请求 PRESENTVSYNC；对比输入延迟；fill40）
    //   noaudio 1                  → YURIS_NO_AUDIO（强制静音排查；fill40）
    //   fontsize N                 → YURIS_FONT_SIZE（正文磅值 6..96，默认 24；fill41/T63）
    //   fontbold 0|1               → YURIS_FONT_BOLD（字重，默认 0=正常；fill41/T63）
    //   textcolor RRGGBB           → YURIS_TEXT_COLOR（正文颜色，默认 1e1e22；fill41/T63）
    //   layers F[:FILTER]          → YURIS_LAYER_DUMP[_FILTER]（第 F 帧全层 dump；fill42）
    //   layersevery N:FILTER       → YURIS_LAYER_EVERY（每 N 帧 dump 匹配 FILTER 的层；fill42）
    //   cmdcnt 1                   → YURIS_CMD_COUNT（每 300 帧打印命令次数 top12；fill42）
    //   perf 1                     → YURIS_PERF（退出时 steps/s + eval/dispatch 汇总；fill42）
    //   quit f                     → YURIS_QUIT_AT
    //   burn N                     → 日志上限自测（写 N 字节，验证 8MB cap）
    unsigned long long burn_bytes = 0;
    unsigned long long btdump_at = 0;
    unsigned long long rclick_at = 0;
    int pointer_f = -1, pointer_x = -1, pointer_y = -1;
    int dpad_repeat = 0;   // fill34: YURIS_DPAD_REPEAT（0=默认 6）
    int dpad_step_y = 0, dpad_step_x = 0;   // fill35: YURIS_DPAD_STEP（0=默认 96,160）
    bool dbg_logs = false;
    bool scene_log = false;
    bool focus_log = false;   // fill40/T64: YURIS_FOCUS_LOG（dpad 每次按下全槽 dump）
    bool novsync = false;     // fill40/A5: YURIS_NOVSYNC（不请求 PRESENTVSYNC）
    bool noaudio = false;     // fill40: 排查用，强制静音（不影响默认）
    // fill41/T63: 字体微调（免重编）。0/-1/空 = 不设置，沿用 gfx.cpp 默认（24px/正常/#1e1e22）。
    int font_size = 0;
    int font_bold = -1;
    char text_color[8] = {0};
    // fill42: 取证旋钮（默认全关；只影响日志，不影响游戏逻辑）
    unsigned long long layer_dump_at = 0;   // layers      → YURIS_LAYER_DUMP
    unsigned long long layer_every = 0;     // layersevery → YURIS_LAYER_EVERY
    std::string layer_filter;               // :FILTER     → YURIS_LAYER_DUMP_FILTER
    bool cmd_count = false;                 // cmdcnt 1    → YURIS_CMD_COUNT
    bool perf_profile = false;              // perf 1      → YURIS_PERF
    {
        std::ifstream inf(YNX_SD_ROOT "/nx_input.txt");
        std::string line, clicks, keys, imclicks, shots;
        unsigned long acf = 0, quit_at = 0;
        auto key_vk = [](std::string k) -> int {
            for (auto& c : k) c = char(std::toupper((unsigned char)c));
            if (k == "A" || k == "ENTER") return 13;
            if (k == "B" || k == "X" || k == "ESC") return 27;
            if (k == "Y" || k == "PAGEUP") return 33;
            if (k == "L" || k == "R" || k == "CTRL") return 17;
            if (k == "UP") return 38;
            if (k == "DOWN") return 40;
            if (k == "LEFT") return 37;
            if (k == "RIGHT") return 39;
            if (k == "SPACE") return 32;
            if (k == "PAGEDOWN") return 34;
            if (k == "PADUP") return 1000;
            if (k == "PADDOWN") return 1001;
            if (k == "PADLEFT") return 1002;
            if (k == "PADRIGHT") return 1003;
            if (k == "PADA") return 1004;
            return std::atoi(k.c_str());
        };
        while (std::getline(inf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            if (std::sscanf(line.c_str(), "acf %lu", &acf) == 1) continue;
            if (std::sscanf(line.c_str(), "btdump %llu", &btdump_at) == 1) continue;
            if (std::sscanf(line.c_str(), "rclick %llu", &rclick_at) == 1) continue;
            if (std::sscanf(line.c_str(), "pointer %d:%d:%d", &pointer_f, &pointer_x, &pointer_y) == 3) continue;
            if (std::sscanf(line.c_str(), "dpadrepeat %d", &dpad_repeat) == 1) continue;
            if (std::sscanf(line.c_str(), "dpadstep %d:%d", &dpad_step_y, &dpad_step_x) == 2) continue;
            if (std::sscanf(line.c_str(), "dpadstep %d", &dpad_step_y) == 1) {
                dpad_step_x = dpad_step_y;
                continue;
            }
            if (line == "dbg 1" || line == "dbg") { dbg_logs = true; continue; }
            if (line == "soundlog 1") { setenv("YURIS_SND_LOG", "1", 1); continue; }
            if (line == "scenelog 1" || line == "scenelog") { scene_log = true; continue; }
            if (line == "focuslog 1" || line == "focuslog") { focus_log = true; continue; }
            if (line == "textlog 1") { setenv("YURIS_TEXT_LOG", "1", 1); continue; }
            if (line == "novsync 1" || line == "novsync") { novsync = true; continue; }
            if (line == "noaudio 1" || line == "noaudio") { noaudio = true; continue; }
            // fill41/T63: 字体微调（免重编）。非法值一律忽略并回落 gfx.cpp 默认，不打断启动。
            if (std::sscanf(line.c_str(), "fontsize %d", &font_size) == 1) continue;
            if (std::sscanf(line.c_str(), "fontbold %d", &font_bold) == 1) continue;
            if (line.compare(0, 10, "textcolor ") == 0) {
                const char* t = line.c_str() + 10;
                while (*t == ' ' || *t == '\t' || *t == '#') ++t;
                size_t n = 0;
                while (t[n] && n < 6 && std::isxdigit((unsigned char)t[n])) ++n;
                if (n == 6) { std::memcpy(text_color, t, 6); text_color[6] = 0; }
                continue;
            }
            // fill42: 层 dump / 命令计数（F[:FILTER]，FILTER 可含空格则用 '@file' 之类单标记）
            if (line.compare(0, 7, "layers ") == 0) {
                std::string t = line.substr(7);
                size_t c = t.find(':');
                layer_dump_at = std::strtoull(t.substr(0, c).c_str(), nullptr, 10);
                if (c != std::string::npos) layer_filter = t.substr(c + 1);
                continue;
            }
            if (line.compare(0, 12, "layersevery ") == 0) {
                std::string t = line.substr(12);
                size_t c = t.find(':');
                layer_every = std::strtoull(t.substr(0, c).c_str(), nullptr, 10);
                if (c != std::string::npos) layer_filter = t.substr(c + 1);
                continue;
            }
            if (line == "vmtasks 1") {
                setenv("YURIS_VM_TASK_TIMES", "1", 1);
                continue;
            }
            if (line.rfind("wipe-shot ", 0) == 0 && line.size() > 10) {
                setenv("YURIS_WIPE_SHOT", line.c_str() + 10, 1);
                continue;
            }
            if (line.rfind("cgtrace ", 0) == 0 && line.size() > 8) {
                setenv("YURIS_CG_TRACE", line.c_str() + 8, 1);
                continue;
            }
            if (line.rfind("vmhot ", 0) == 0) {
                setenv("YURIS_VM_HOT_FRAMES", line.c_str() + 6, 1);
                continue;
            }
            if (line.rfind("vmwork ", 0) == 0) {
                setenv("YURIS_VM_WORK_FRAMES", line.c_str() + 7, 1);
                continue;
            }
            if (line == "cmdcnt 1" || line == "cmdcnt") { cmd_count = true; continue; }
            if (line == "perf 1" || line == "perf") { perf_profile = true; continue; }
            if (line.compare(0, 5, "burn ") == 0) {
                std::sscanf(line.c_str(), "burn %llu", &burn_bytes);
            } else if (line.compare(0, 5, "quit ") == 0) {
                std::sscanf(line.c_str(), "quit %lu", &quit_at);
            } else if (line.compare(0, 6, "click ") == 0) {
                if (!clicks.empty()) clicks += ",";
                clicks += line.substr(6);
            } else if (line.compare(0, 4, "key ") == 0) {
                std::string t = line.substr(4);
                size_t c1 = t.find(':');
                size_t c2 = c1 == std::string::npos ? std::string::npos : t.find(':', c1 + 1);
                if (c1 != std::string::npos && c2 != std::string::npos) {
                    std::string fr = t.substr(0, c1), kn = t.substr(c1 + 1, c2 - c1 - 1);
                    std::string hd = t.substr(c2 + 1);
                    if (!keys.empty()) keys += ",";
                    keys += fr + ":" + std::to_string(key_vk(kn)) + ":" + hd;
                }
            } else if (line.compare(0, 8, "imclick ") == 0) {
                if (!imclicks.empty()) imclicks += ";";
                imclicks += line.substr(8);
            } else if (line.compare(0, 5, "shot ") == 0) {
                std::string t = line.substr(5);
                size_t c = t.find(':');
                if (c != std::string::npos) {
                    if (!shots.empty()) shots += ",";
                    shots += t.substr(0, c) + ":" + t.substr(c + 1);
                }
            }
        }
        if (acf > 0) { char b[32]; std::snprintf(b, sizeof b, "%lu", acf); setenv("YURIS_AUTOCLICK_FRAMES", b, 1); }
        if (quit_at > 0) { char b[32]; std::snprintf(b, sizeof b, "%lu", quit_at); setenv("YURIS_QUIT_AT", b, 1); }
        if (!clicks.empty()) setenv("YURIS_CLICK_AT", clicks.c_str(), 1);
        if (!keys.empty()) setenv("YURIS_KEY_AT", keys.c_str(), 1);
        if (!imclicks.empty()) setenv("YURIS_IMCLICK", imclicks.c_str(), 1);
        if (!shots.empty()) setenv("YURIS_SHOT_PLAN", shots.c_str(), 1);
        if (btdump_at) {
            char b[32];
            std::snprintf(b, sizeof b, "%llu", btdump_at);
            setenv("YURIS_BT_DUMP", b, 1);
        }
        if (rclick_at) {
            char b[32];
            std::snprintf(b, sizeof b, "%llu", rclick_at);
            setenv("YURIS_RCLICK_AT", b, 1);
        }
        if (pointer_f >= 0 && pointer_x >= 0 && pointer_y >= 0) {
            char b[48];
            std::snprintf(b, sizeof b, "%d,%d,%d", pointer_f, pointer_x, pointer_y);
            setenv("YURIS_POINTER_AT", b, 1);
        }
        if (dpad_repeat > 0) {
            char b[16];
            std::snprintf(b, sizeof b, "%d", dpad_repeat);
            setenv("YURIS_DPAD_REPEAT", b, 1);
        }
        if (dpad_step_y > 0) {
            char b[24];
            std::snprintf(b, sizeof b, "%d,%d", dpad_step_y, dpad_step_x > 0 ? dpad_step_x : dpad_step_y);
            setenv("YURIS_DPAD_STEP", b, 1);
        }
        if (dbg_logs) {
            // fill39: dbg 不再打开 SCENE_LOG（标题 scr 8↔69 每 2 帧翻转 → 每帧写盘拖慢帧率）
            setenv("YURIS_VIDEO_LOG", "1", 1);
            setenv("YURIS_CLICK_LOG", "1", 1);
        }
        if (scene_log) setenv("YURIS_SCENE_LOG", "1", 1);
        if (focus_log) setenv("YURIS_FOCUS_LOG", "1", 1);
        if (novsync) setenv("YURIS_NOVSYNC", "1", 1);
        if (noaudio) setenv("YURIS_NO_AUDIO", "1", 1);
        // fill41/T63: 字体/颜色。范围外（<6 或 >96）不设置，避免 TTF 打开失败导致无字。
        if (font_size > 0) {
            if (font_size >= 6 && font_size <= 96) {
                char b[16];
                std::snprintf(b, sizeof b, "%d", font_size);
                setenv("YURIS_FONT_SIZE", b, 1);
            } else {
                g_log << "[nx] warn fontsize=" << font_size << " out of 6..96, ignored\n";
            }
        }
        if (font_bold >= 0) setenv("YURIS_FONT_BOLD", font_bold ? "1" : "0", 1);
        if (text_color[0]) setenv("YURIS_TEXT_COLOR", text_color, 1);
        // fill42: 取证旋钮
        if (layer_dump_at) {
            char b[32];
            std::snprintf(b, sizeof b, "%llu", layer_dump_at);
            setenv("YURIS_LAYER_DUMP", b, 1);
        }
        if (layer_every) {
            char b[32];
            std::snprintf(b, sizeof b, "%llu", layer_every);
            setenv("YURIS_LAYER_EVERY", b, 1);
        }
        if (!layer_filter.empty()) setenv("YURIS_LAYER_DUMP_FILTER", layer_filter.c_str(), 1);
        if (cmd_count) setenv("YURIS_CMD_COUNT", "1", 1);
        if (perf_profile) setenv("YURIS_PERF", "1", 1);
        g_log << "[nx] plan acf=" << acf << " quit=" << quit_at
              << " clicks=[" << clicks << "] keys=[" << keys << "]"
              << " imclick=[" << imclicks << "] shots=[" << shots << "]"
              << " btdump=" << btdump_at << " pointer=" << pointer_f << ":" << pointer_x
              << "," << pointer_y << " dpadrepeat=" << dpad_repeat
              << " dpadstep=" << dpad_step_y << ":" << dpad_step_x
              << " dbg=" << (dbg_logs ? 1 : 0) << " scenelog=" << (scene_log ? 1 : 0)
              << " focuslog=" << (focus_log ? 1 : 0) << " novsync=" << (novsync ? 1 : 0)
              << " noaudio=" << (noaudio ? 1 : 0)
              // fill41/T63: 0/-1/空 = 未设置（沿用默认 24px/正常字重/#1e1e22）
              << " fontsize=" << (font_size > 0 ? font_size : 24)
              << " fontbold=" << (font_bold < 0 ? 0 : (font_bold ? 1 : 0))
              << " textcolor=" << (text_color[0] ? text_color : "1e1e22")
              // fill42: 取证旋钮（0/空 = 关）
              << " layers=" << layer_dump_at
              << " layersevery=" << layer_every
              << " layerfilter=" << (layer_filter.empty() ? "-" : layer_filter.c_str())
              << " cmdcnt=" << (cmd_count ? 1 : 0) << " perf=" << (perf_profile ? 1 : 0)
              << "\n" << std::flush;
    }

    // fill30: 日志上限自测钩子（仅取证用）。nx_input: burn <bytes> 或 env YURIS_LOG_BURN；
    // 写满 cap 后验证 [log] capped。
    unsigned long long burn_total = burn_bytes;
    if (const char* be = std::getenv("YURIS_LOG_BURN")) burn_total = std::strtoull(be, nullptr, 10);
    if (burn_total > 0) {
        unsigned long long left = burn_total;
        char line[128];
        std::snprintf(line, sizeof line, "[burn] 0123456789abcdefghijklmnopqrstuvwxyz\n");
        size_t ll = std::strlen(line);
        while (left > 0) {
            size_t n = left < ll ? size_t(left) : ll;
            g_log.write(line, std::streamsize(n));
            left -= n;
        }
        g_log << std::flush;
    }

    static const char* argv[] = {
        "yuris-nx.switch",
        "--root", g_game_root.c_str(),
        "--config", g_cfg_path.c_str(),
        "--font", g_font_path.c_str(),
        "--run", "--video",
        "--trace", "NUL",              // fill21: 不构造逐步轨迹（Switch 上曾是每步 2µs）
        // Interactive sessions have no test timeout. Reserve one for VM budget + 1.
        "--max-frames", "18446744073709551615",
        "--max-steps", "18446744073709551614",
        "--save-dir", YNX_SD_ROOT "/saves",
    };
    int argc = int(sizeof argv / sizeof argv[0]);
    {
        // 面包屑：定位 shell 内首个异常点（sdmc 读取 / JSON 解析 / 卷装载）
        std::ifstream cf(g_cfg_path, std::ios::binary);
        char probe = 0;
        if (cf) cf.read(&probe, 1);
        char b[160];
        std::snprintf(b, sizeof b, "[nx] config open=%d first=%d\n",
                      cf.is_open() ? 1 : 0, int(probe));
        diag(b);
        g_log << b << std::flush;
        diag("[nx] shell call\n");
    }
    int rc = 1;
    try {
        rc = ynx_shell_main(argc, const_cast<char**>(argv));
    } catch (const std::exception& e) {
        g_log << "[error] phase=shell what=" << e.what() << "\n" << std::flush;
        diag("[nx] shell exception\n");
        rc = 4;
    } catch (...) {
        g_log << "[error] phase=shell what=unknown exception\n" << std::flush;
        diag("[nx] shell unknown exception\n");
        rc = 4;
    }

    mem_stats("exit", 0);
    g_log << "[nx] shell rc=" << rc << "\n" << std::flush;
    {
        char buf[64];
        std::snprintf(buf, sizeof buf, "[nx] shell rc=%d\n", rc);
        diag(buf);
    }
    g_cap.close();
    return rc;
}
