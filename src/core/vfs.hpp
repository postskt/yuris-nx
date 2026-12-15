// vfs.hpp — 多卷 YPF 虚拟文件系统（解析层消费者，不改 ypf 对外接口）
// Switch 侧对应 romfs+sdmc 双源，PC 侧=多卷文件。资源访问一律走 VFS（frozen-spec 铁律）。
// v2: 非拥有引用式装载——卷字节流/目录只驻留一份（3.7GB 级卷不可双拷贝；
//     曾用深拷贝 adopt 时 PC 端 NT 堆大块段被修剪/损坏，触发 SIGSEGV，见 REPORT-assets-fill3）。
//     调用方必须保证被引用的 Archive/Bytes 生存期覆盖本 Vfs 的生存期。
#pragma once
#include "util.hpp"
#include "ypf/ypf.hpp"
#include <sys/types.h>
#include <list>
#include <unordered_map>

namespace ynx {

// fill20: 平台按需读钩子（Switch 用 libnx fsFileRead，绕开 newlib 大偏移/大文件路径问题）
using PreadFn = bool (*)(const char* path, uint64_t off, void* dst, size_t n);
inline PreadFn g_pread_hook = nullptr;

class Vfs {
public:
    struct Volume {
        std::string name;                    // 卷名（pac\Graphics.ypf）
        const ypf::Archive* arc = nullptr;   // 非拥有
        const Bytes* raw = nullptr;          // 非拥有（内存卷）；文件后端=nullptr
        std::string file;                    // fill20: 文件后端路径（按需读）
    };

    // 自有装载（读取文件并长期持有；--assets-test 等独立路径用）
    void add_volume(const std::string& name, const std::string& full_path,
                    const ypf::Variant& v) {
        owned_.emplace_back();
        auto& own = owned_.back();
        own.first = read_file(full_path);
        own.second = ypf::read(own.first, v);
        Volume vol;
        vol.name = name;
        vol.arc = &own.second;
        vol.raw = &own.first;
        vols_.push_back(vol);
        index_volume(vols_.size() - 1);
    }

    // 引用式装载: 复用调用方已解析的卷（零拷贝，单驻留）
    void adopt_volume(const std::string& name, const ypf::Archive& arc, const Bytes& raw) {
        Volume vol;
        vol.name = name;
        vol.arc = &arc;
        vol.raw = &raw;
        vols_.push_back(vol);
        index_volume(vols_.size() - 1);
    }

    // fill20（Switch 内存策略）: 文件后端卷——只读入头部+条目表，条目按需 seek 读+解压。
    // 用于 Graphics/Sounds 这类大卷（3.0GB/0.66GB），避免整卷驻留。
    void adopt_file_volume(const std::string& name, const std::string& path,
                           const ypf::Variant& v) {
        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("vfs: cannot open volume: " + path);
        // 顺序读头部 32B + 条目表（不用 seek/tell——newlib devoptab 上 tellg 不可靠）
        Bytes head(32);
        f.read(reinterpret_cast<char*>(head.data()), 32);
        if (!f) throw std::runtime_error("vfs: short header: " + path);
        uint32_t hs = uint32_t(head[12]) | (uint32_t(head[13]) << 8) |
                      (uint32_t(head[14]) << 16) | (uint32_t(head[15]) << 24);
        size_t prefix = v.header_size_includes_header ? size_t(hs) : size_t(32) + hs;
        if (prefix < 32 || prefix > (64u << 20))
            throw std::runtime_error("vfs: bad header_size: " + path);
        head.resize(prefix);
        if (prefix > 32) {
            f.read(reinterpret_cast<char*>(head.data() + 32), std::streamsize(prefix - 32));
            if (!f) throw std::runtime_error("vfs: short entry table: " + path);
        }
        file_owned_.push_back({ypf::read_header(head, v, 0), path});
        Volume vol;
        vol.name = name;
        vol.arc = &file_owned_.back().first;
        vol.raw = nullptr;
        vol.file = path;
        vols_.push_back(vol);
        index_volume(vols_.size() - 1);
    }

    // 卷内路径查找（大小写不敏感；路径分隔符归一为 \）
    const ypf::Entry* find(const std::string& vpath) const {
        auto it = index_.find(norm(vpath));
        if (it == index_.end()) return nullptr;
        return &vols_[it->second.vol].arc->entries[it->second.eidx];
    }

    // 读取解压后的文件内容；不存在返回 false
    bool read_plain(const std::string& vpath, Bytes& out) const {
        auto it = index_.find(norm(vpath));
        if (it == index_.end()) return false;
        const Volume& vol = vols_[it->second.vol];
        const ypf::Entry& e = vol.arc->entries[it->second.eidx];
        if (vol.raw) {
            out = ypf::entry_plain(*vol.raw, e);
            return true;
        }
        // fill20: 文件后端——64 位偏移 seek 到条目数据区，读 data_size 字节后解压。
        // 注意 Graphics.ypf 有 10848/12805 条目 offset>=2GB；newlib 的 ifstream/filebuf
        // 在大偏移上不可靠（实测 Switch 上这些条目全部读不到 → 纹理缺失），改 stdio 64 位。
        Bytes stored;
        if (!pread_stored(vol.file, e.data_offset, e.data_size, stored)) return false;
        out = ypf::entry_plain_from(e, std::move(stored));
        return true;
    }

    // 音频解析顺序（手册 sound.html）: 无扩展名 → .OGG → .WAV
    bool resolve_audio(const std::string& base, std::string& resolved, Bytes& out) const {
        return find_audio(base, resolved) && read_plain(resolved, out);
    }
    // fill39: 只解析路径不读字节（同一语音重复播放时避免每次读盘+解码）
    bool find_audio(const std::string& base, std::string& resolved) const {
        static const char* exts[] = {"", ".OGG", ".ogg", ".WAV", ".wav"};
        for (const char* ext : exts) {
            std::string p = base + ext;
            if (find(p)) { resolved = p; return true; }
        }
        return false;
    }

    const std::vector<Volume>& volumes() const { return vols_; }

private:
    struct Idx { size_t vol; size_t eidx; };
    void index_volume(size_t vol_idx) {
        const auto& entries = vols_[vol_idx].arc->entries;
        index_.reserve(index_.size() + entries.size());
        for (size_t k = 0; k < entries.size(); ++k)
            index_[norm(entries[k].name)] = {vol_idx, k};   // eidx = 当前条目下标（曾误存 size-1）
    }
    static std::string norm(std::string s) {
        for (auto& c : s) {
            if (c == '/') c = '\\';
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return s;
    }
    // fill20: 64 位 offset 读（Switch newlib ifstream 在大偏移不可靠；Graphics 卷多数
    // 条目 offset>=2GB）。Switch→fseeko64；MinGW→_fseeki64；其它→fseeko。
    static bool pread_stored(const std::string& path, uint64_t off, uint32_t n, Bytes& out) {
        out.resize(n);
        if (g_pread_hook) return g_pread_hook(path.c_str(), off, out.data(), n);
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        bool ok;
#if defined(_WIN32)
        ok = _fseeki64(f, static_cast<long long>(off), SEEK_SET) == 0;
#else
        // aarch64 newlib 的 long 为 64 位 → fseek 支持 >2GB 偏移（fseeko 默认未声明）
        ok = std::fseek(f, static_cast<long>(off), SEEK_SET) == 0;
#endif
        if (ok && n) ok = std::fread(out.data(), 1, n, f) == n;
        std::fclose(f);
        return ok;
    }
    std::list<std::pair<Bytes, ypf::Archive>> owned_;   // add_volume 的自有存储（list 保证地址稳定）
    std::list<std::pair<ypf::Archive, std::string>> file_owned_;  // 文件后端卷（archive+路径）
    std::vector<Volume> vols_;
    std::unordered_map<std::string, Idx> index_;
};

} // namespace ynx
