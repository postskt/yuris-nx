// audio.hpp — SDL2_mixer 声音层：bgm/voice/se 三通道组 + 音量/淡入淡出
// 语义来源: YU-RIS 官方手册 sound/sound.html（声音层=字符串 ID；PLAY/LOOP/FADE/
// VOLUME=0~256/PAN=0~512/PITCH=0~512；文件解析顺序 无扩展→.OGG→.WAV）。
// SDL2_mixer 限制: PAN/PITCH 无原生支持——headless 记录参数不生效（vm-coverage 注记）。
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ynx::audio {

enum class Channel { BGM = 0, VOICE = 1, SE = 2 };

struct SoundLayer {
    std::string id;
    std::string file;          // VFS 解析后路径
    bool loaded = false;
    bool playing = false;
    bool paused = false;
    int64_t loop = 0;          // 0=无限
    int64_t volume = 256;      // 0~256
    int64_t fade_ms = 0;
    int ch = -1;               // 最近播放通道（-1=无, -2=BGM music 通道; fill10 真态查询用）
};

// 三通道音频管理器（Switch 侧换 SDL_mixer 同接口实现）
class AudioManager {
public:
    AudioManager() = default;
    ~AudioManager();
    AudioManager(const AudioManager&) = delete;
    AudioManager& operator=(const AudioManager&) = delete;

    bool init(int mix_rate = 44100);
    void shutdown();

    // 声音层加载（bytes=OGG/WAV 原始字节；is_music=OGG 流式 / 短 WAV 走 chunk）
    bool load(const std::string& id, const std::vector<uint8_t>& bytes, Channel ch,
              const std::string& resource = {});
    bool load_cached_effect(const std::string& id, const std::string& resource,
                            bool* prepared = nullptr);
    static constexpr std::size_t max_prepared_effect_bytes = 128 * 1024;
    bool can_prepare_effect(const std::string& resource) const;
    bool prepare_effect(const std::string& resource, std::vector<uint8_t> bytes);

    // 命令式播放/停止（SOUND 命令语义）
    void play(const std::string& id, int64_t loop, int64_t fade_ms);
    void stop(const std::string& id, int64_t fade_ms);
    void pause(const std::string& id, bool on);
    void set_volume(const std::string& id, int64_t vol256);      // 0~256

    // 通道音量（bgm/voice/se 三通道独立）
    void set_channel_volume(Channel ch, int64_t vol256);
    void stop_channel(Channel ch, int64_t fade_ms);
    // fill14: 原版音量三级模型（SOUND id=":/S0/"=总音量; id="BGM/"/"SE/"/"VO/"=分类基座）：
    // 有效音量 = 层音量 × 分类基座 × 总音量 / 256 / 256（播放与后续调整都走 eff）。
    void set_master_volume(int64_t vol256);
    void set_base_volume(Channel ch, int64_t vol256);
    int64_t master_volume() const { return master_; }
    int64_t base_volume(Channel ch) const { return base_[static_cast<int>(ch)]; }

    bool playing(const std::string& id) const;
    int active_channels() const;   // 当前 Mix_PlayingChannels(-1)——出声证据
    const SoundLayer* find(const std::string& id) const;
    uint64_t frames() const { return frames_; }
    uint64_t query_count() const { return q_count_; }   // fill40/A3: [perf] audio_q

    // 每帧调用（淡入淡出步进等; SDL_mixer 自带 FADE 由驱动处理, 这里只计时）
    void tick();
    // shell 便捷: 按 ID 归类（BGM/VOICE/SE 命名约定）
    static Channel classify_sound_id(const std::string& id);
    void set_channel_volume_by_id(const std::string& id, int64_t vol256);
    bool load(const std::string& id, const std::vector<uint8_t>& bytes);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::map<std::string, SoundLayer> layers_;
    std::vector<std::string> temp_files_;   // music 落盘装载的临时文件（shutdown 时清理;
                                            // sdl2-compat 桥接下常量内存 RWops 的 OGG seek 会 OV_EREAD）
    uint64_t frames_ = 0;
    int64_t chan_vol_[3] = {256, 256, 256};
    int64_t master_ = 256;               // fill14: 总音量（SOUND ":/S0/"）
    int64_t base_[3] = {256, 256, 256};  // fill14: 分类基座（SOUND "BGM/"/"SE/"/"VO/"）
    std::string music_layer_;            // 当前 BGM music 层 id（基座/总音量变化时刷新）
    // fill40/A2: id → "id|file" 别名（shell 以 id|file 装载）；playing() 的
    // (状态版本,id) 一帧缓存。状态变化（play/stop/load/tick）令版本失效。
    std::map<std::string, std::string> alias_;
    mutable std::string q_id_;
    mutable bool q_val_ = false;
    mutable uint64_t q_ver_ = ~0ull;
    mutable uint64_t q_count_ = 0;       // 查询次数（[perf] audio_q）
    void bump_state() { ++frames_; }     // 播放态可能变化 → playing() 缓存失效
    int64_t eff(int64_t layer, Channel ch) const {
        return (layer * base_[static_cast<int>(ch)] / 256) * master_ / 256;
    }
    void refresh_volumes();
    SoundLayer& register_layer(const std::string& id);
    bool inited_ = false;
};

} // namespace ynx::audio
