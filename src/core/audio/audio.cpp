// audio.cpp — SDL2_mixer 三通道音频实现
#include "audio.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_mixer.h>

namespace ynx::audio {

// 声音层 → 通道归类（ID 命名约定: 含 BGM→BGM, VOICE 前缀→VOICE, 其余→SE）
static Channel classify(const std::string& id) {
    std::string u;
    for (char c : id) u += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (u.find("BGM") != std::string::npos) return Channel::BGM;
    if (u.find("VO") != std::string::npos) return Channel::VOICE;   // fill14: VO/ 与 VOICE（S2VO/A1 等）
    return Channel::SE;
}

// 资源持有（OGG=流式 Music / 短 WAV=Chunk）
static std::map<std::string, Mix_Music*>& musics() {
    static std::map<std::string, Mix_Music*> m;
    return m;
}
static std::map<std::string, Mix_Chunk*>& chunks() {
    static std::map<std::string, Mix_Chunk*> m;
    return m;
}

struct AudioManager::Impl {
    // A layer has its own mixer chunk identity, while the decoded samples can
    // be shared by all layers bound to the same resource.
    std::map<std::string, std::weak_ptr<Mix_Chunk>> effect_cache;
    std::map<std::string, std::shared_ptr<Mix_Chunk>> effect_buffers;

    struct EffectPreparation {
        std::string resource;
        std::vector<uint8_t> bytes;
        SDL_Thread* worker = nullptr;
        Mix_Chunk* decoded = nullptr;
        std::atomic<bool> ready{false};

        void join() {
            if (!worker) return;
            SDL_WaitThread(worker, nullptr);
            worker = nullptr;
            bytes.clear();
        }

        ~EffectPreparation() {
            join();
            if (decoded) Mix_FreeChunk(decoded);
        }

        static int decode(void* pointer) {
            auto& job = *static_cast<EffectPreparation*>(pointer);
            auto* rw = SDL_RWFromConstMem(job.bytes.data(), int(job.bytes.size()));
            auto* chunk = rw ? Mix_LoadWAV_RW(rw, 1) : nullptr;
            // One speculative job may hold a short multi-second stereo cue.
            constexpr size_t pcm_budget = 2 * 1024 * 1024;
            if (chunk && chunk->alen > pcm_budget) {
                Mix_FreeChunk(chunk);
                chunk = nullptr;
            }
            job.decoded = chunk;
            job.ready.store(true, std::memory_order_release);
            return 0;
        }
    };
    std::unique_ptr<EffectPreparation> effect_preparation;

    void bind_chunk(const std::string& id, Mix_Chunk* chunk,
                    std::shared_ptr<Mix_Chunk> samples = {}) {
        auto it = chunks().find(id);
        if (it != chunks().end()) {
            Mix_HaltChannel(-1);
            Mix_FreeChunk(it->second);
        }
        chunks()[id] = chunk;
        if (samples) effect_buffers[id] = std::move(samples);
        else effect_buffers.erase(id);
    }

    std::string voice_id;
    std::vector<uint8_t> voice_bytes;
    SDL_Thread* worker = nullptr;
    Mix_Chunk* decoded = nullptr;
    std::atomic<bool> ready{false};
    bool requested = false;
    int64_t loop = 1, fade = 0;
    static int decode_voice(void* pointer) {
        auto& job = *static_cast<Impl*>(pointer);
        auto* rw = SDL_RWFromConstMem(job.voice_bytes.data(), int(job.voice_bytes.size()));
        job.decoded = rw ? Mix_LoadWAV_RW(rw, 1) : nullptr;
        job.ready.store(true, std::memory_order_release);
        return 0;
    }
};

AudioManager::~AudioManager() {
    if (inited_) shutdown();
}

bool AudioManager::init(int mix_rate) {
    // fill38: 初始化日志（Switch/Ryubing 音频后端差异排查；失败由 shell 回退静音）
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        std::cerr << "[audio] SDL_InitSubSystem(AUDIO) failed: " << SDL_GetError() << "\n";
        return false;
    }
    // fill40/A2: 输出缓冲 2048→1024（~23ms；Switch 上输入/点击延迟的一半来自这里）。
    // YURIS_AUDIO_BUFFER 可覆盖（256..8192；失败仍由 shell 回退静音）。
    int buf = 1024;
    if (const char* b = std::getenv("YURIS_AUDIO_BUFFER")) {
        int v = std::atoi(b);
        if (v >= 256 && v <= 8192) buf = v;
    }
    if (Mix_OpenAudio(mix_rate, MIX_DEFAULT_FORMAT, 2, buf) != 0) {
        std::cerr << "[audio] Mix_OpenAudio(" << mix_rate << ", buf=" << buf
                  << ") failed: " << Mix_GetError() << "\n";
        return false;
    }
    Mix_AllocateChannels(16);
    Mix_ReserveChannels(3);
    Mix_GroupChannels(0, 0, static_cast<int>(Channel::BGM));
    Mix_GroupChannel(1, static_cast<int>(Channel::VOICE));
    Mix_GroupChannels(2, 15, static_cast<int>(Channel::SE));
    std::cerr << "[audio] backend=sdl2_mixer rate=" << mix_rate << " fmt=" << std::hex
              << unsigned(MIX_DEFAULT_FORMAT) << std::dec << " ch=2 mixch=16 buf=" << buf
              << "\n";
    impl_ = new Impl;
    inited_ = true;
    return true;
}

void AudioManager::shutdown() {
    if (!inited_) return;
    impl_->effect_preparation.reset();
    if (impl_ && impl_->worker) {
        SDL_WaitThread(impl_->worker, nullptr);
        if (impl_->decoded) Mix_FreeChunk(impl_->decoded);
    }
    if (inited_) { Mix_HaltChannel(-1); Mix_HaltMusic(); }
    for (auto& kv : musics()) Mix_FreeMusic(kv.second);
    for (auto& kv : chunks()) Mix_FreeChunk(kv.second);
    musics().clear(); chunks().clear();
    impl_->effect_buffers.clear();
    impl_->effect_cache.clear();
    for (const auto& f : temp_files_) std::remove(f.c_str());
    temp_files_.clear();
    if (inited_) { Mix_CloseAudio(); Mix_Quit(); }
    inited_ = false;
    delete impl_; impl_ = nullptr;
}

SoundLayer& AudioManager::register_layer(const std::string& id) {
    bump_state();
    SoundLayer& l = layers_[id];
    l.id = id;
    l.loaded = false;
    // fill40/A2: id|file → base id 别名（旧 playing() 前缀扫描取 map 首个；这里保留
    // 字典序最小 key，结果与 std::map 前缀命中一致，但 O(log n) 且不建临时串）。
    {
        size_t bar = id.find('|');
        if (bar != std::string::npos) {
            std::string base = id.substr(0, bar);
            auto ait = alias_.find(base);
            if (ait == alias_.end() || id < ait->second) alias_[base] = id;
        }
    }
    return l;
}

bool AudioManager::can_prepare_effect(const std::string& resource) const {
    if (!inited_ || resource.empty() || impl_->worker) return false;
    const auto& preparation = impl_->effect_preparation;
    if (preparation && (preparation->resource == resource ||
                        !preparation->ready.load(std::memory_order_acquire))) return false;
    const auto cached = impl_->effect_cache.find(resource);
    return cached == impl_->effect_cache.end() || cached->second.expired();
}

bool AudioManager::prepare_effect(const std::string& resource, std::vector<uint8_t> bytes) {
    if (bytes.empty() || bytes.size() > max_prepared_effect_bytes || !can_prepare_effect(resource))
        return false;
    auto preparation = std::make_unique<Impl::EffectPreparation>();
    preparation->resource = resource;
    preparation->bytes = std::move(bytes);
    preparation->worker = SDL_CreateThreadWithStackSize(Impl::EffectPreparation::decode,
                                                        "Effect decode", 256 * 1024, preparation.get());
    if (!preparation->worker) return false;
    impl_->effect_preparation = std::move(preparation);
    return true;
}

bool AudioManager::load_cached_effect(const std::string& id, const std::string& resource, bool* prepared) {
    if (prepared) *prepared = false;
    if (!inited_ || resource.empty()) return false;
    std::shared_ptr<Mix_Chunk> samples;
    const auto it = impl_->effect_cache.find(resource);
    if (it != impl_->effect_cache.end()) {
        samples = it->second.lock();
        if (!samples) impl_->effect_cache.erase(it);
    }
    auto& pending = impl_->effect_preparation;
    if (!samples && pending && pending->resource == resource) {
        // A rapid advance can reach the cue before predecode completes. Finish
        // this job at the point where a synchronous decode would have run.
        pending->join();
        if (pending->decoded) {
            samples = std::shared_ptr<Mix_Chunk>(pending->decoded, Mix_FreeChunk);
            pending->decoded = nullptr;
            if (prepared) *prepared = true;
        }
        pending.reset();
    }
    if (!samples) return false;
    auto* chunk = Mix_QuickLoad_RAW(samples->abuf, samples->alen);
    if (!chunk) return false;
    impl_->effect_cache[resource] = samples;
    impl_->bind_chunk(id, chunk, std::move(samples));
    register_layer(id).loaded = true;
    return true;
}

bool AudioManager::load(const std::string& id, const std::vector<uint8_t>& bytes, Channel ch,
                        const std::string& resource) {
    if (!inited_) return false;
    SoundLayer& l = register_layer(id);
#if defined(__SWITCH__)
    if (ch == Channel::VOICE && !impl_->worker && !chunks().count(id) && !bytes.empty()) {
        impl_->voice_bytes = bytes;
        impl_->voice_id = id;
        impl_->requested = false;
        impl_->ready.store(false, std::memory_order_relaxed);
        impl_->worker = SDL_CreateThreadWithStackSize(Impl::decode_voice, "Voice decode", 256 * 1024, impl_);
        if (impl_->worker) return true;
        impl_->voice_bytes.clear();
        impl_->voice_id.clear();
    }
#endif
    SDL_RWops* rw = SDL_RWFromConstMem(bytes.data(), static_cast<int>(bytes.size()));
    if (!rw) return false;
    bool as_music = ch == Channel::BGM;
    if (as_music) {
        // 实证: sdl2-compat(→SDL3_mixer) 桥接下, 常量内存 RWops 的 OGG 在 Mix_PlayMusic 时
        // ov_time_seek: OV_EREAD 而失败; 磁盘路径装载播放正常。故 music 一律落盘装载。
        static int seq = 0;
        const char* tmp = std::getenv("TEMP");
        std::string dir = tmp ? tmp : ".";
        std::string path = dir + "/ynx_audio_" + std::to_string(seq++) + ".bin";
        {
            FILE* f = std::fopen(path.c_str(), "wb");
            if (!f) return false;
            std::fwrite(bytes.data(), 1, bytes.size(), f);
            std::fclose(f);
        }
        Mix_Music* m = Mix_LoadMUS(path.c_str());
        SDL_FreeRW(rw);
        if (!m) { std::remove(path.c_str()); return false; }
        temp_files_.push_back(path);
        auto it = musics().find(id);
        if (it != musics().end()) {
            Mix_HaltMusic();                 // 混音线程可能仍持有旧指针——先停后释放
            Mix_FreeMusic(it->second);
        }
        musics()[id] = m;
        l.loaded = true;
        return true;
    }
    Mix_Chunk* c = Mix_LoadWAV_RW(rw, 0);   // freesrc=0 同上
    SDL_FreeRW(rw);
    if (!c) return false;
    if (ch == Channel::SE && !resource.empty()) {
        if (auto* layer = Mix_QuickLoad_RAW(c->abuf, c->alen)) {
            auto samples = std::shared_ptr<Mix_Chunk>(c, Mix_FreeChunk);
            impl_->effect_cache[resource] = samples;
            impl_->bind_chunk(id, layer, std::move(samples));
            l.loaded = true;
            return true;
        }
    }
    impl_->bind_chunk(id, c);
    l.loaded = true;
    return true;
}

void AudioManager::play(const std::string& id, int64_t loop, int64_t fade_ms) {
    auto it = layers_.find(id);
    if (it == layers_.end()) return;
    if (classify(id) == Channel::VOICE) {
        const auto bar = id.find('|');
        if (bar != std::string::npos) alias_[id.substr(0, bar)] = id;
        if (impl_->worker) {
            impl_->requested = (impl_->voice_id == id);
            bump_state();
            if (impl_->requested) {
                impl_->loop = loop;
                impl_->fade = fade_ms;
                return;
            }
        }
    }
    if (!it->second.loaded) return;
    bump_state();
    Channel ch = classify(id);
    // YU-RIS counts total plays. SDL_mixer counts repeats after the first play.
    const int loops = loop == 0 ? -1 : static_cast<int>(
        loop <= 1 ? 0 : std::min<int64_t>(loop - 1, std::numeric_limits<int>::max()));
    // fill43/T68: 幂等播放。原版 SOUND PLAY=1 对"已在播的同一层"是续播，
    // 我们此前无条件 Mix_PlayMusic/Mix_PlayChannel 从 0 重来——引擎的 es.SND/BGM
    // 轮询每帧重发 SOUND 时，听感就是"同一段音频反复从头播"（用户 fill42 实测）。
    static const bool snd_log = std::getenv("YURIS_SND_LOG") != nullptr;
    static int snd_log_n = 0;
    if (ch == Channel::BGM) {
        auto mit = musics().find(id);
        if (mit == musics().end()) return;
        if (fade_ms <= 0 && id == music_layer_ && Mix_PlayingMusic() && !Mix_PausedMusic()) {
            it->second.playing = true;
            it->second.paused = false;
            it->second.ch = -2;
            if (snd_log && snd_log_n < 200) { ++snd_log_n; std::cerr << "[snd] keep id=" << id << "\n"; }
            return;
        }
        if (snd_log && snd_log_n < 200) { ++snd_log_n; std::cerr << "[snd] play id=" << id
            << " loop=" << loop << " fade=" << fade_ms << "\n"; }
        // SDL_mixer waits synchronously for an outgoing fade when replacing
        // music. An explicit new play supersedes the outgoing music.
        if (Mix_FadingMusic() == MIX_FADING_OUT) Mix_HaltMusic();
        Mix_VolumeMusic(static_cast<int>(eff(it->second.volume, Channel::BGM) * MIX_MAX_VOLUME / 256));
        if (fade_ms > 0) Mix_FadeInMusic(mit->second, loops, static_cast<int>(fade_ms));
        else Mix_PlayMusic(mit->second, loops);
        it->second.playing = true;
        it->second.paused = false;
        it->second.ch = -2;              // BGM 走 music 通道（真态查询判据）
        music_layer_ = id;
        return;
    }
    auto cit = chunks().find(id);
    if (cit == chunks().end()) return;
    int group = static_cast<int>(ch);
    // fill43/T68: 同一 chunk 正在播 → 不重发（SE/VOICE 被脚本轮询重发的典型表现）。
    {
        int total = Mix_AllocateChannels(-1);
        for (int c = 0; c < total; ++c) {
            if (Mix_Playing(c) && Mix_GetChunk(c) == cit->second) {
                if (snd_log && snd_log_n < 200) { ++snd_log_n; std::cerr << "[snd] keep id=" << id << "\n"; }
                return;
            }
        }
    }
    int chn = Mix_GroupAvailable(group);
    if (chn < 0) chn = Mix_GroupOldest(group);
    if (chn < 0) return;
    Mix_Volume(chn, static_cast<int>(eff(it->second.volume, ch) * MIX_MAX_VOLUME / 256));
    const int started = fade_ms > 0
        ? Mix_FadeInChannel(chn, cit->second, loops, static_cast<int>(fade_ms))
        : Mix_PlayChannel(chn, cit->second, loops);
    if (started < 0) return;
    if (snd_log && snd_log_n < 200) {
        ++snd_log_n;
        std::cerr << "[snd] play id=" << id << " loop=" << loop
                  << " repeats=" << loops << " channel=" << started << "\n";
    }
    it->second.playing = true;
    it->second.ch = started;             // 记录通道——playing() 据此查真态（fill10）
}

void AudioManager::stop(const std::string& id, int64_t fade_ms) {
    if (impl_->worker && impl_->voice_id == id) { impl_->requested = false; bump_state(); }
    auto it = layers_.find(id);
    if (it == layers_.end()) return;
    bump_state();
    Channel ch = classify(id);
    if (ch == Channel::BGM) {
        if (fade_ms > 0) Mix_FadeOutMusic(static_cast<int>(fade_ms));
        else Mix_HaltMusic();
    } else {
        if (fade_ms > 0) Mix_FadeOutGroup(static_cast<int>(ch), static_cast<int>(fade_ms));
        else Mix_HaltGroup(static_cast<int>(ch));
    }
    it->second.playing = false;
    it->second.ch = -1;
    if (ch == Channel::BGM && music_layer_ == id) music_layer_.clear();
}

void AudioManager::pause(const std::string& id, bool on) {
    auto it = layers_.find(id);
    if (it == layers_.end()) return;
    bump_state();
    Channel ch = classify(id);
    if (ch == Channel::BGM) on ? Mix_PauseMusic() : Mix_ResumeMusic();
    else on ? Mix_HaltGroup(static_cast<int>(ch)) : Mix_HaltGroup(static_cast<int>(ch));
    it->second.paused = on; // SDL_mixer 无组暂停 API, 降级为停
}

void AudioManager::set_volume(const std::string& id, int64_t vol256) {
    auto it = layers_.find(id);
    if (it != layers_.end()) it->second.volume = vol256;
    Channel ch = classify(id);
    int64_t v = eff(vol256, ch);
    if (ch == Channel::BGM) {
        if (music_layer_.empty() || music_layer_ == id)
            Mix_VolumeMusic(static_cast<int>(v * MIX_MAX_VOLUME / 256));
    } else if (it != layers_.end() && it->second.playing && it->second.ch >= 0) {
        Mix_Volume(it->second.ch, static_cast<int>(v * MIX_MAX_VOLUME / 256));
    }
}

// fill14: 总音量 / 分类基座（SOUND ":/S0/" / "BGM/" 等）——生效到正在播的所有通道
void AudioManager::set_master_volume(int64_t vol256) {
    master_ = vol256 < 0 ? 0 : (vol256 > 256 ? 256 : vol256);
    refresh_volumes();
}
void AudioManager::set_base_volume(Channel ch, int64_t vol256) {
    base_[static_cast<int>(ch)] = vol256 < 0 ? 0 : (vol256 > 256 ? 256 : vol256);
    refresh_volumes();
}
void AudioManager::refresh_volumes() {
    if (!music_layer_.empty()) {
        auto mit = layers_.find(music_layer_);
        int64_t v = mit != layers_.end() ? eff(mit->second.volume, Channel::BGM) : 0;
        Mix_VolumeMusic(static_cast<int>(v * MIX_MAX_VOLUME / 256));
    }
    for (auto& kv : layers_) {
        if (!kv.second.playing || kv.second.ch < 0) continue;
        int64_t v = eff(kv.second.volume, classify(kv.first));
        Mix_Volume(kv.second.ch, static_cast<int>(v * MIX_MAX_VOLUME / 256));
    }
}

void AudioManager::set_channel_volume(Channel ch, int64_t vol256) {
    chan_vol_[static_cast<int>(ch)] = vol256;
    int group = static_cast<int>(ch);
    for (int c = 0; c < 16; ++c)
        if (Mix_GroupChannel(c, group))
            Mix_Volume(c, static_cast<int>(vol256 * MIX_MAX_VOLUME / 256));
    if (ch == Channel::BGM) Mix_VolumeMusic(static_cast<int>(vol256 * MIX_MAX_VOLUME / 256));
}

void AudioManager::stop_channel(Channel ch, int64_t fade_ms) {
    if (ch == Channel::VOICE && impl_->worker) impl_->requested = false;
    if (ch == Channel::BGM) {
        if (fade_ms > 0) Mix_FadeOutMusic(static_cast<int>(fade_ms));
        else Mix_HaltMusic();
    } else {
        if (fade_ms > 0) Mix_FadeOutGroup(static_cast<int>(ch), static_cast<int>(fade_ms));
        else Mix_HaltGroup(static_cast<int>(ch));
    }
}

bool AudioManager::playing(const std::string& id) const {
    // fill40/A2: (状态版本,id) 一帧缓存——es.SVO.ENDWAIT 可能每帧/每循环查同一 id，
    // 旧实现每次都取 Mix 锁；未精确命中还做 layers_ 前缀全表扫描。
    ++q_count_;
    if (q_ver_ == frames_ && q_id_ == id) return q_val_;
    auto it = layers_.find(id);
    if (it == layers_.end()) {
        auto ait = alias_.find(id);   // shell 以 "id|file" 装载时的别名
        if (ait != alias_.end()) it = layers_.find(ait->second);
        if (it == layers_.end()) {
            q_ver_ = frames_; q_id_ = id; q_val_ = false;
            return false;
        }
    }
    // fill10: 播放态查真混音器（自然播完/SOUND[PLAY=0] 后 Mix_Playing 归零）——
    // es.SVO.ENDWAIT（25:160-173 等语音通道 11 播完）依赖此真态
    bool v;
    if (impl_->worker && impl_->voice_id == it->first) v = impl_->requested;
    else if (it->second.ch == -2) v = music_layer_ == it->first && Mix_PlayingMusic() != 0;
    else if (it->second.ch >= 0) v = Mix_Playing(it->second.ch) != 0 &&
        chunks().count(it->first) && Mix_GetChunk(it->second.ch) == chunks().at(it->first);
    else v = it->second.playing;
    q_ver_ = frames_; q_id_ = id; q_val_ = v;
    return v;
}

// 正在播放的通道数（SDL2_mixer API: Mix_Playing(-1)）
int AudioManager::active_channels() const { return Mix_Playing(-1) + Mix_PlayingMusic(); }

const SoundLayer* AudioManager::find(const std::string& id) const {
    auto it = layers_.find(id);
    return it == layers_.end() ? nullptr : &it->second;
}

Channel AudioManager::classify_sound_id(const std::string& id) { return classify(id); }

void AudioManager::set_channel_volume_by_id(const std::string& id, int64_t vol256) {
    set_channel_volume(classify(id), vol256);
}

bool AudioManager::load(const std::string& id, const std::vector<uint8_t>& bytes) {
    return load(id, bytes, classify(id));
}

void AudioManager::tick() {
    ++frames_;
    if (!impl_ || !impl_->worker || !impl_->ready.load(std::memory_order_acquire)) return;
    SDL_WaitThread(impl_->worker, nullptr);
    impl_->worker = nullptr;
    auto id = std::move(impl_->voice_id);
    impl_->voice_bytes.clear();
    if (!impl_->decoded) { layers_.erase(id); return; }
    chunks()[id] = impl_->decoded;
    impl_->decoded = nullptr;
    layers_[id].loaded = true;
    if (impl_->requested) play(id, impl_->loop, impl_->fade);
}

} // namespace ynx::audio
