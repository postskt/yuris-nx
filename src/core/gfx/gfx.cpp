// gfx.cpp — SDL2 渲染后端与合成器实现
#include "gfx.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <iostream>
#include <limits>
#include <string_view>
#include <unordered_set>
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>
#if defined(__SWITCH__)
#include <GLES2/gl2.h>
#include <png.h>
#endif
#include <chrono>

namespace ynx::gfx {

// fill19/T43: SP 缓冲编号。YU-RIS 的 SPLBUF<N> 是分层精灵缓冲（101/201/401=背景系、
// 601/701/801=立绘系），缓冲之间按 N 顺序合成；脚本写的层 z（如背景 10100000、
// 立绘 8900001）只在缓冲内部有效。SPLBUFa<N> 是 alpha/mask 伴生缓冲（A=1 常驻），
// 不直接上屏，由合成/过渡消费。
// 返回: >=0 缓冲号; -2 = a 伴生缓冲; -1 = 非 SP 缓冲。
static int64_t sp_buffer_of(const std::string& id) {
    size_t p = 0;
    if (id.compare(0, 6, "SPLBUF") == 0) p = 6;
    else if (id.compare(0, 5, "SPBUF") == 0) p = 5;
    else return -1;
    if (p == 6 && id.size() > 7 && id[6] == 'a') return -2;   // SPLBUFa<N>
    size_t q = p;
    int64_t n = 0;
    while (q < id.size() && id[q] >= '0' && id[q] <= '9') { n = n * 10 + (id[q] - '0'); ++q; }
    return q == p ? -1 : n;
}

static bool foreground_background(int64_t buffer) {
    return buffer > 400 && buffer <= 500;
}

static int64_t layer_order(const Layer& layer) {
    const int64_t buffer = sp_buffer_of(layer.id);
    if (buffer < 0) return layer.z;
    // ERIS slot 4 (BGF) draws the incoming background over the old cast.
    // Keep its image order and the relative priority of the ordinary sprites.
    // The 100 logical sprite slots reserve 100 image positions each.
    const int64_t priority = foreground_background(buffer) ? buffer + 10000 : buffer;
    return priority * 20000000LL + layer.z;
}

static bool layer_before(const Layer* a, const Layer* b) {
    const int64_t ka = layer_order(*a), kb = layer_order(*b);
    return ka == kb ? a->id < b->id : ka < kb;
}

static bool stand_buffer(const Layer& layer) {
    const auto buffer = sp_buffer_of(layer.id);
    return buffer >= 600 && buffer <= 999 &&
           (layer.file.rfind("cg\\stand\\", 0) == 0 || layer.file.rfind("cg/stand/", 0) == 0);
}

void Renderer::prepare_stand_exit(const std::string& id, uint32_t duration) {
    if (stand_fade_.duration || scene_reveal_ != EntryReveal::None) return;
    const auto* outgoing = find_layer(id);
    if (!outgoing || !outgoing->visible || outgoing->alpha != 256 ||
        !stand_buffer(*outgoing) || !texture_ready(outgoing->file)) return;
    stand_fade_.outgoing = *outgoing;
    for (const auto& [layer_id, layer] : layers_) {
        if (layer.visible && layer.alpha > 0 && stand_buffer(layer))
            stand_fade_.visible_at_request.push_back(layer_id);
    }
    stand_fade_.requested_at = SDL_GetTicks();
    stand_fade_.duration = duration;
}

int Renderer::update_stand_fade(std::vector<const Layer*>& visible) {
    auto& fade = stand_fade_;
    if (!fade.duration) return 256;
    const uint32_t now = SDL_GetTicks();
    const auto& outgoing = fade.outgoing;
    const auto* current = find_layer(outgoing.id);
    const bool old_still_at_pose = current && current->visible && current->file == outgoing.file &&
        current->x == outgoing.x && current->y == outgoing.y &&
        current->x_fraction == outgoing.x_fraction && current->y_fraction == outgoing.y_fraction &&
        current->scale_x == outgoing.scale_x && current->scale_y == outgoing.scale_y;
    if (current && current->visible && current->alpha > 0 && !old_still_at_pose) {
        fade = {};
        return 256;
    }
    if (fade.incoming.empty()) {
        if (!old_still_at_pose || current->alpha != 256 || now - fade.requested_at > fade.duration + 750) {
            fade = {};
            return 256;
        }
        // ERIS can publish the new cast fully opaque when a slow frame skips
        // its fade samples. Match only the sprite named by the script's exit.
        bool replacing = false;
        std::vector<std::pair<std::string, std::string>> incoming;
        for (const auto* layer : visible) {
            if (layer->alpha <= 0 || !stand_buffer(*layer) || !texture_ready(layer->file)) continue;
            if (std::find(fade.visible_at_request.begin(), fade.visible_at_request.end(), layer->id) !=
                fade.visible_at_request.end()) continue;
            if (layer->file == outgoing.file &&
                (layer->x != outgoing.x || layer->y != outgoing.y ||
                 layer->x_fraction != outgoing.x_fraction || layer->y_fraction != outgoing.y_fraction)) {
                if (layer->alpha < 256) {
                    fade = {};
                    return 256;
                }
                replacing = true;
            }
            if (layer->alpha == 256) incoming.emplace_back(layer->id, layer->file);
        }
        if (!replacing) return 256;
        fade.incoming = std::move(incoming);
        fade.tick = now;
    }
    // A stalled render frame must not skip the intermediate opacity samples
    // that this recovery supplies. The VM and its authored effects keep their clock.
    constexpr uint32_t max_fade_step_ms = 80;
    const uint32_t frame_ms = now - fade.tick;
    fade.tick = now;
    fade.elapsed += std::min(frame_ms, max_fade_step_ms);
    const uint32_t elapsed = fade.elapsed;
    if (old_still_at_pose)
        visible.erase(std::remove(visible.begin(), visible.end(), current), visible.end());
    if (elapsed >= fade.duration) {
        // The SDK can remove the old layer later than its visual fade.
        if (!old_still_at_pose || current->alpha == 0 || elapsed >= fade.duration + 750) fade = {};
        return 256;
    }
    visible.push_back(&outgoing);
    const int progress = int(elapsed * 256 / fade.duration);
    static const bool log = std::getenv("YURIS_SCENE_LOG") != nullptr;
    if (log) std::cerr << "[stand-fade] f=" << frames_ + 1 << " elapsed_ms=" << elapsed
                       << " duration_ms=" << fade.duration << " new_alpha=" << progress
                       << " old_alpha=" << 256 - progress << " layer=" << outgoing.id
                       << " incoming=" << fade.incoming.size() << " frame_ms=" << frame_ms << '\n';
    return progress;
}

// ---- SdlBackend ----
struct SdlBackend::Impl {
    SDL_Window* window = nullptr;
    SDL_Renderer* ren = nullptr;
    std::map<std::string, SDL_Texture*> tex;
    std::unordered_set<std::string> cut_overlays;
    std::map<std::string, WipeRule> wipe_rules;
    int w = 0, h = 0;
};

SdlBackend::~SdlBackend() { shutdown(); }

bool SdlBackend::init(int w, int h, const char* title) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return false;
    impl_ = new Impl;
    impl_->w = w; impl_->h = h;
    impl_->window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     w, h, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!impl_->window) return false;
    // GLES2 缝: PC 用 SDL_Renderer（内部 D3D/OpenGL）；Switch 换 GLES2 直接绘制实现
    // fill40/A5: YURIS_NOVSYNC=1（nx_input: novsync 1）不请求 PRESENTVSYNC，用于
    // 对比输入延迟；默认仍开。创建后打印实际 renderer flags。
    static const bool novsync = [] {
        const char* s = std::getenv("YURIS_NOVSYNC");
        return s && std::atoi(s) != 0;
    }();
    Uint32 rflags = SDL_RENDERER_ACCELERATED;
    if (!novsync) rflags |= SDL_RENDERER_PRESENTVSYNC;
    impl_->ren = SDL_CreateRenderer(impl_->window, -1, rflags);
    if (!impl_->ren) impl_->ren = SDL_CreateRenderer(impl_->window, -1, 0);
    // fill20: Switch 的 SDL2 渲染器默认视口/裁剪可能小于窗口（实测标题被裁在左侧 320px）。
    // 显式复位视口/裁剪/逻辑尺寸，并打印窗口/输出/视口诊断（PC 语义不变）。
    if (impl_->ren) {
        SDL_RenderSetLogicalSize(impl_->ren, w, h);
        SDL_RenderSetViewport(impl_->ren, nullptr);
        SDL_RenderSetClipRect(impl_->ren, nullptr);
        int ww = 0, wh = 0, ow = 0, oh = 0;
        SDL_GetWindowSize(impl_->window, &ww, &wh);
        SDL_GetRendererOutputSize(impl_->ren, &ow, &oh);
        SDL_Rect vp{0, 0, 0, 0};
        SDL_RenderGetViewport(impl_->ren, &vp);
        SDL_RendererInfo ri{};
        SDL_GetRendererInfo(impl_->ren, &ri);
        std::cerr << "[gfx] drv=" << SDL_GetCurrentVideoDriver()
                  << " win=" << ww << "x" << wh
                  << " out=" << ow << "x" << oh
                  << " vp=" << vp.x << "," << vp.y << "," << vp.w << "x" << vp.h
                  << " name=" << (ri.name ? ri.name : "-")
                  << " flags=0x" << std::hex << ri.flags << std::dec
                  << " vsync=" << ((ri.flags & SDL_RENDERER_PRESENTVSYNC) ? 1 : 0)
                  << " req_novsync=" << (novsync ? 1 : 0) << "\n";
    }
    return impl_->ren != nullptr;
}

bool SdlBackend::load_texture(const std::string& key, const uint8_t* png, size_t n,
                              int& w, int& h) {
    static bool no_tex = std::getenv("YURIS_NO_TEX") != nullptr;
    if (no_tex) { w = 16; h = 16; return true; }   // 实验: 跳过 IMG 解码
    if (!impl_ || !impl_->ren) return false;
    SDL_RWops* rw = SDL_RWFromConstMem(png, static_cast<int>(n));
    if (!rw) return false;
    SDL_Surface* surf = IMG_Load_RW(rw, 1);
    if (!surf) return false;
    const bool loaded = upload_texture(key, surf, w, h);
    SDL_FreeSurface(surf);
    return loaded;
}

static bool is_background_cut(const std::string& key) {
    return (key.rfind("cg\\bg\\", 0) == 0 || key.rfind("cg/bg/", 0) == 0) &&
           key.find("_cut", 6) != std::string::npos;
}

// A transparent aperture in an authored background cut reveals the lower layers.
static bool has_cut_aperture(const std::string& key, SDL_Surface& surface) {
    if (!is_background_cut(key) || !surface.format ||
        (!surface.format->Amask && !surface.format->palette && !SDL_HasColorKey(&surface))) return false;
    SDL_Surface* rgba = &surface;
    if (surface.format->format != SDL_PIXELFORMAT_RGBA32)
        rgba = SDL_ConvertSurfaceFormat(&surface, SDL_PIXELFORMAT_RGBA32, 0);
    bool transparent = false, opaque = false;
    if (rgba && SDL_LockSurface(rgba) == 0) {
        for (int y = 0; y < rgba->h && !(transparent && opaque); ++y) {
            const auto* alpha = static_cast<const Uint8*>(rgba->pixels) + y * rgba->pitch + 3;
            for (int x = 0; x < rgba->w && !(transparent && opaque); ++x, alpha += 4) {
                transparent |= *alpha == 0;
                opaque |= *alpha == 255;
            }
        }
        SDL_UnlockSurface(rgba);
    }
    if (rgba != &surface) SDL_FreeSurface(rgba);
    return transparent && opaque;
}

static WipeRule decode_wipe_rule(const std::string& key, SDL_Surface& surface) {
    if (key.rfind("cg\\tr\\", 0) != 0 && key.rfind("cg/tr/", 0) != 0) return {};
    SDL_Surface* rgba = &surface;
    if (surface.format->format != SDL_PIXELFORMAT_RGBA32)
        rgba = SDL_ConvertSurfaceFormat(&surface, SDL_PIXELFORMAT_RGBA32, 0);
    WipeRule rule;
    if (rgba && SDL_LockSurface(rgba) == 0) {
        rule.w = std::min(rgba->w, 640);
        rule.h = std::min(rgba->h, 360);
        rule.luma.resize(size_t(rule.w) * rule.h);
        for (int y = 0; y < rule.h; ++y) {
            const auto* row = static_cast<const Uint8*>(rgba->pixels) +
                              (y * rgba->h / rule.h) * rgba->pitch;
            for (int x = 0; x < rule.w; ++x) {
                const auto* pixel = row + (x * rgba->w / rule.w) * 4;
                rule.luma[size_t(y) * rule.w + x] =
                    Uint8((77 * pixel[0] + 150 * pixel[1] + 29 * pixel[2] + 128) >> 8);
            }
        }
        SDL_UnlockSurface(rgba);
    }
    if (rgba != &surface) SDL_FreeSurface(rgba);
    return rule;
}

const WipeRule* SdlBackend::wipe_rule(const std::string& key) const {
    const auto it = impl_->wipe_rules.find(key);
    return it == impl_->wipe_rules.end() ? nullptr : &it->second;
}

bool SdlBackend::is_cut_overlay(const std::string& key) const {
    return impl_->cut_overlays.count(key) != 0;
}

bool SdlBackend::upload_texture(const std::string& key, SDL_Surface* surf, int& w, int& h,
                                const bool* prepared_cut_overlay,
                                WipeRule rule) {
    SDL_Texture* tex = SDL_CreateTextureFromSurface(impl_->ren, surf);
    w = surf->w; h = surf->h;
    if (!tex) return false;
    if (prepared_cut_overlay ? *prepared_cut_overlay : has_cut_aperture(key, *surf))
        impl_->cut_overlays.insert(key);
    else
        impl_->cut_overlays.erase(key);
    if (!prepared_cut_overlay) rule = decode_wipe_rule(key, *surf);
    if (!rule.luma.empty()) impl_->wipe_rules[key] = std::move(rule);
    auto it = impl_->tex.find(key);
    if (it != impl_->tex.end()) { SDL_DestroyTexture(it->second); impl_->tex.erase(it); }
    impl_->tex[key] = tex;
    return true;
}

void SdlBackend::draw(const std::string& tex_key, double x, double y,
                      int alpha255, int blend_mode, const SrcRect& src,
                      int64_t scale_x, int64_t scale_y) {
    if (scale_x == 0 || scale_y == 0) return;
    auto it = impl_->tex.find(tex_key);
    if (it == impl_->tex.end()) return;
    SDL_Texture* tex = it->second;
    SDL_SetTextureAlphaMod(tex, static_cast<uint8_t>(alpha255));
    // 混合模式映射（手册 MODE 0~18 → SDL BlendMode 子集; 其余按通常处理）
    switch (blend_mode) {
        case 0: SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND); break;
        case 1: SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_ADD); break;   // 加算
        case 5: SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_MOD); break;   // スクリーン≈MOD 近似
        case 3: SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_MOD); break;   // 乗算
        default: SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND); break;
    }
    // SDL's integer path stays exact for untransformed layers.
    x = std::clamp(x, -100000.0, 100000.0);
    y = std::clamp(y, -100000.0, 100000.0);
    SDL_Rect dst { static_cast<int>(x), static_cast<int>(y), 0, 0 };
    SDL_Rect srcr { 0, 0, 0, 0 };
    const SDL_Rect* psrc = nullptr;
    if (src.w > 0 || src.h > 0) {   // fill18/T41: CGACT COPY2 裁切（0=该轴整图）
        int tw = 0, th = 0;
        SDL_QueryTexture(tex, nullptr, nullptr, &tw, &th);
        srcr = { src.x, src.y, src.w > 0 ? src.w : tw, src.h > 0 ? src.h : th };
        psrc = &srcr;
        dst.w = srcr.w; dst.h = srcr.h;
    } else {
        SDL_QueryTexture(tex, nullptr, nullptr, &dst.w, &dst.h);
    }
#ifdef YNX_MAID_READABLE
    // Keep the speaker strip aligned with the raised message panel.
    if (tex_key.find("main\\button\\btn_voice_") != std::string::npos ||
        tex_key.find("tip_namewindow") != std::string::npos) {
        y -= 52;
        dst.y -= 52;
    }
    if (tex_key.find("tip_meswindow_back") != std::string::npos && scale_y == 10000 && dst.h > 0) {
        y -= 52;
        dst.y -= 52;
        scale_y += (520000 + dst.h / 2) / dst.h;
    }
#endif
    // 坐标钳制: VM 侧垃圾值可能达 ±2^31（sdl2-compat/SDL3 对极端 dst 无防护）
    if (dst.w > 16384) dst.w = 16384;
    if (dst.h > 16384) dst.h = 16384;
    static bool no_copy = std::getenv("YURIS_NOCOPY") != nullptr;
    if (!no_copy) {
        const bool scaled = scale_x != 10000 || scale_y != 10000;
        int rc;
        if (!scaled && x == dst.x && y == dst.y) {
            rc = SDL_RenderCopy(impl_->ren, tex, psrc, &dst);
        } else {
            const auto w = std::clamp(dst.w * (double(scale_x) / 10000.0), -16384.0, 16384.0);
            const auto h = std::clamp(dst.h * (double(scale_y) / 10000.0), -16384.0, 16384.0);
            const SDL_FRect rect{float(x + std::min(0.0, w)), float(y + std::min(0.0, h)),
                                 float(std::abs(w)), float(std::abs(h))};
            SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
            if (w >= 0 && h >= 0) {
                rc = SDL_RenderCopyF(impl_->ren, tex, psrc, &rect);
            } else {
                const auto flip = SDL_RendererFlip((w < 0 ? SDL_FLIP_HORIZONTAL : 0) |
                                                   (h < 0 ? SDL_FLIP_VERTICAL : 0));
                rc = SDL_RenderCopyExF(impl_->ren, tex, psrc, &rect, 0, nullptr, flip);
            }
        }
        static bool draw_log = std::getenv("YURIS_DRAW_LOG") != nullptr;
        if (draw_log) {
            static int logged = 0;
            if (logged < 12) {
                SDL_Rect cr{0, 0, 0, 0};
                SDL_RenderGetClipRect(impl_->ren, &cr);
                float sx = 0, sy = 0;
                SDL_RenderGetScale(impl_->ren, &sx, &sy);
                char dbuf[640];
                std::snprintf(dbuf, sizeof dbuf,
                              "[draw] %s dst=%d,%d %dx%d a=%d src=%d,%d,%d,%d rc=%d "
                              "clip=%d,%d,%dx%d scale=%.2fx%.2f err=%s\n",
                              tex_key.c_str(), dst.x, dst.y, dst.w, dst.h, alpha255,
                              srcr.x, srcr.y, srcr.w, srcr.h, rc,
                              cr.x, cr.y, cr.w, cr.h, sx, sy,
                              rc == 0 ? "-" : SDL_GetError());
                std::cerr << dbuf;
                ++logged;
            }
        }
    }
}

void SdlBackend::draw_image(SDL_Texture* image, const std::string& base_key, double x, double y,
                            int alpha, const SrcRect& crop, int64_t scale_x, int64_t scale_y) {
    int w = 0, h = 0;
    auto base = impl_->tex.find(base_key);
    SDL_QueryTexture(base != impl_->tex.end() ? base->second : image, nullptr, nullptr, &w, &h);
    if (crop.w > 0) w = crop.w;
    if (crop.h > 0) h = crop.h;
    if (w <= 0 || h <= 0 || scale_x <= 0 || scale_y <= 0 || alpha <= 0) return;
    SDL_SetTextureAlphaMod(image, Uint8(alpha));
    const SDL_FRect bounds{float(x), float(y), float(w * (scale_x / 10000.0)),
                                               float(h * (scale_y / 10000.0))};
    SDL_RenderCopyF(impl_->ren, image, nullptr, &bounds);
}

void SdlBackend::begin_frame() {
    if (impl_ && impl_->ren) SDL_SetRenderDrawColor(impl_->ren, 0, 0, 0, 255);
    if (impl_ && impl_->ren) SDL_RenderClear(impl_->ren);
}

void SdlBackend::end_frame() {
    if (impl_ && impl_->ren) SDL_RenderPresent(impl_->ren);
}

void SdlBackend::shutdown() {
    if (!impl_) return;
    for (auto& kv : impl_->tex) SDL_DestroyTexture(kv.second);
    if (impl_->ren) SDL_DestroyRenderer(impl_->ren);
    if (impl_->window) SDL_DestroyWindow(impl_->window);
    delete impl_; impl_ = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

void* SdlBackend::native_renderer() { return impl_ ? impl_->ren : nullptr; }

// ---- Renderer ----
struct Renderer::BackgroundDecode {
    Queued asset;
    SDL_Thread* thread = nullptr;
    SDL_Surface* surface = nullptr;
    std::atomic<bool> finished{false};
    uint32_t decode_ms = 0;
    uint32_t analysis_ms = 0;
    bool cut_overlay = false;
    WipeRule rule;

    ~BackgroundDecode() {
        if (thread) SDL_WaitThread(thread, nullptr);
        if (surface) SDL_FreeSurface(surface);
    }

#if defined(__SWITCH__)
    static int run(void* data) {
        auto& job = *static_cast<BackgroundDecode*>(data);
        const uint32_t start = SDL_GetTicks();
        png_image image{};
        image.version = PNG_IMAGE_VERSION;
        const auto& bytes = job.asset.bytes;
        if (png_image_begin_read_from_memory(&image, bytes.data(), bytes.size()) &&
            image.width <= 4096 && image.height <= 4096) {
            image.format = PNG_FORMAT_RGBA;
            auto* surface = SDL_CreateRGBSurfaceWithFormat(0, image.width, image.height, 32,
                                                           SDL_PIXELFORMAT_RGBA32);
            if (surface && png_image_finish_read(&image, nullptr, surface->pixels, surface->pitch, nullptr))
                job.surface = surface;
            else if (surface)
                SDL_FreeSurface(surface);
        }
        png_image_free(&image);
        const uint32_t decoded_at = SDL_GetTicks();
        job.decode_ms = decoded_at - start;
        if (job.surface) {
            job.cut_overlay = has_cut_aperture(job.asset.key, *job.surface);
            job.rule = decode_wipe_rule(job.asset.key, *job.surface);
        }
        job.analysis_ms = SDL_GetTicks() - decoded_at;
        job.finished.store(true, std::memory_order_release);
        return 0;
    }
#endif
};

Renderer::Renderer() = default;
Renderer::~Renderer() { shutdown(); }

bool Renderer::init(int w, int h, const char* title) {
    backend_ = std::make_unique<SdlBackend>();
    inited_ = backend_->init(w, h, title);
    width_ = w; height_ = h;
#if defined(__SWITCH__)
    if (inited_) warm_cut_wipe();
#endif
    fps_t0_ = static_cast<uint32_t>(SDL_GetTicks());
    return inited_;
}

void Renderer::shutdown() {
    background_decode_.reset();
    if (composite_target_) { SDL_DestroyTexture(composite_target_); composite_target_ = nullptr; }
    if (thumbnail_target_) { SDL_DestroyTexture(thumbnail_target_); thumbnail_target_ = nullptr; }
    for (auto& entry : layers_) {
        entry.second.image.reset();
        entry.second.text_image.reset();
    }
    if (wipe_alpha_) { SDL_DestroyTexture(wipe_alpha_); wipe_alpha_ = nullptr; }
    cut_previous_layers_.clear();
    wipe_rule_key_.clear();
    composite_target_attempted_ = false;
    previous_layers_.clear();
    previous_overlays_.clear();
    cut_scene_file_.clear();
    cut_staged_ = false;
    if (text_tex_) { SDL_DestroyTexture((SDL_Texture*)text_tex_); text_tex_ = nullptr; }
    if (name_tex_) { SDL_DestroyTexture((SDL_Texture*)name_tex_); name_tex_ = nullptr; }
    free_line_texs();
    close_text_font();
    if (text_initialized_) {
        TTF_Quit();
        text_initialized_ = false;
    }
    if (backend_) backend_->shutdown();
    backend_.reset();
    inited_ = false;
}

void Renderer::set_layer(const Layer& l) {
    auto it = layers_.find(l.id);
    if (it == layers_.end()) {
        layers_.emplace(l.id, l);
        ++layers_version_;
        return;
    }
    it->second = l;
}

namespace {
constexpr int thumbnail_width = 192;
constexpr int thumbnail_height = 108;
constexpr size_t thumbnail_header = 8;
}

std::vector<uint8_t> Renderer::capture_thumbnail() {
    if (!backend_ || previous_layers_.empty()) return {};
    auto* renderer = static_cast<SDL_Renderer*>(backend_->native_renderer());
    if (!renderer || SDL_GetRenderTarget(renderer)) return {};
#if !defined(__SWITCH__)
    if (!thumbnail_target_)
        thumbnail_target_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
            SDL_TEXTUREACCESS_TARGET, thumbnail_width, thumbnail_height);
    if (!thumbnail_target_ || SDL_SetRenderTarget(renderer, thumbnail_target_) != 0) return {};

    SDL_RenderSetViewport(renderer, nullptr);
    SDL_RenderSetClipRect(renderer, nullptr);
    SDL_RenderSetScale(renderer, float(thumbnail_width) / width_, float(thumbnail_height) / height_);
#endif
    backend_->begin_frame();
    const bool was_recording = record_scene_;
    record_scene_ = false;
    draw_previous_scene(renderer);
    record_scene_ = was_recording;

    std::vector<uint8_t> image(thumbnail_header + thumbnail_width * thumbnail_height * 4);
    std::memcpy(image.data(), "YNXT", 4);
    image[4] = thumbnail_width & 255;
    image[5] = thumbnail_width >> 8;
    image[6] = thumbnail_height & 255;
    image[7] = thumbnail_height >> 8;
#if defined(__SWITCH__)
    // The emulated GLES texture target returns only a partial frame. Use
    // the same tiled backbuffer readback as screenshots and downsample each
    // tile directly into the thumbnail, before the next frame clears it.
    SDL_RenderFlush(renderer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    constexpr int tile_width = 256;
    std::vector<uint8_t> tile(size_t(tile_width) * height_ * 4);
    int x = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int left = 0; left < width_; left += tile_width) {
        const int count = std::min(tile_width, width_ - left);
        glReadPixels(left, 0, count, height_, GL_RGBA, GL_UNSIGNED_BYTE, tile.data());
        if (glGetError() != GL_NO_ERROR) return {};
        for (; x < thumbnail_width; ++x) {
            const int source_x = (2 * x + 1) * width_ / (2 * thumbnail_width);
            if (source_x >= left + count) break;
            for (int y = 0; y < thumbnail_height; ++y) {
                const int source_y = height_ - 1 - (2 * y + 1) * height_ / (2 * thumbnail_height);
                auto* dst = image.data() + thumbnail_header + (y * thumbnail_width + x) * 4;
                const auto* src = tile.data() + (source_y * count + source_x - left) * 4;
                std::memcpy(dst, src, 3);
                dst[3] = 255;
            }
        }
    }
    const bool read = x == thumbnail_width;
    if (std::getenv("YURIS_SCENE_LOG"))
        std::cerr << "[thumbnail-readback] ms="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start).count() << '\n';
#else
    SDL_RenderSetScale(renderer, 1.0f, 1.0f);
    const SDL_Rect rect{0, 0, thumbnail_width, thumbnail_height};
    const bool read = SDL_RenderReadPixels(renderer, &rect, SDL_PIXELFORMAT_RGBA32,
        image.data() + thumbnail_header, thumbnail_width * 4) == 0;
    SDL_SetRenderTarget(renderer, nullptr);
#endif
    if (!read) return {};
    return image;
}

void Renderer::set_layer_image(const std::string& id, const std::vector<uint8_t>& image) {
    auto found = layers_.find(id);
    if (found == layers_.end()) return;
    if (image.size() < thumbnail_header || std::memcmp(image.data(), "YNXT", 4) != 0) {
        found->second.image.reset();
        return;
    }
    const int w = image[4] | (image[5] << 8);
    const int h = image[6] | (image[7] << 8);
    if (w < 1 || h < 1 || w > 512 || h > 512 ||
        image.size() != thumbnail_header + size_t(w) * h * 4) return;
    auto* renderer = static_cast<SDL_Renderer*>(backend_->native_renderer());
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STATIC, w, h);
    if (!texture) return;
    if (SDL_UpdateTexture(texture, nullptr, image.data() + thumbnail_header, w * 4) != 0) {
        SDL_DestroyTexture(texture);
        return;
    }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear);
    found->second.image.reset(texture, SDL_DestroyTexture);
}

void Renderer::paint_layer_text(const std::string& id, const std::string& text, int x, int y,
                                int size, uint32_t rgb, bool bold, int outline) {
    auto* layer = find_layer(id);
    if (!layer || layer->sx < 1 || layer->sx > width_ * 2 ||
        layer->sy < 1 || layer->sy > height_ * 2 || font_path_.empty()) return;
    auto& font_slot = layer_fonts_[size];
    if (!font_slot && font_data_size_) {
        if (auto* source = SDL_RWFromConstMem(font_data_, int(font_data_size_)))
            font_slot = TTF_OpenFontRW(source, 1, size);
    }
    if (!font_slot) font_slot = TTF_OpenFont(font_path_.c_str(), size);
    auto* font = static_cast<TTF_Font*>(font_slot);
    if (!font) return;
    const auto key = std::make_tuple(text, size, rgb, bold, outline);
    auto glyph = layer_glyphs_.find(key);
    if (glyph == layer_glyphs_.end()) {
        TTF_SetFontStyle(font, bold ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL);
        TTF_SetFontOutline(font, outline);
        const SDL_Color color{Uint8(rgb >> 16), Uint8(rgb >> 8), Uint8(rgb), 255};
        auto* surface = TTF_RenderUTF8_Blended(font, text.c_str(), color);
        if (!surface) return;
        if (layer_glyphs_.size() >= 512) layer_glyphs_.clear();
        glyph = layer_glyphs_.emplace(key, std::shared_ptr<SDL_Surface>(surface, SDL_FreeSurface)).first;
    }
    if (!layer->text_canvas) {
        auto* canvas = SDL_CreateRGBSurfaceWithFormat(0, int(layer->sx), int(layer->sy), 32, SDL_PIXELFORMAT_RGBA32);
        if (!canvas) return;
        SDL_FillRect(canvas, nullptr, 0);
        layer->text_canvas.reset(canvas, SDL_FreeSurface);
    }
    SDL_Rect target{x - outline, y - outline, 0, 0};
    SDL_BlitSurface(glyph->second.get(), nullptr, layer->text_canvas.get(), &target);
    layer->text_dirty = true;
}

void Renderer::clear_layer_text(const std::string& id) {
    if (auto* layer = find_layer(id)) {
        layer->text_canvas.reset();
        layer->text_image.reset();
        layer->text_dirty = false;
    }
}

void Renderer::remove_layer(const std::string& id) {
    if (layers_.erase(id)) ++layers_version_;
}

const Layer* Renderer::find_layer(const std::string& id) const {
    auto it = layers_.find(id);
    return it == layers_.end() ? nullptr : &it->second;
}

Layer* Renderer::find_layer(const std::string& id) {
    auto it = layers_.find(id);
    return it == layers_.end() ? nullptr : &it->second;
}

void Renderer::request_texture(const std::string& key, std::vector<uint8_t> png_bytes) {
    if (ready_.count(key) || !pending_texture_keys_.insert(key).second) return;
    load_queue_.push_back({key, std::move(png_bytes)});
}

bool Renderer::texture_ready(const std::string& key) const { return ready_.count(key) != 0; }
bool Renderer::texture_pending(const std::string& key) const { return pending_texture_keys_.count(key) != 0; }

void Renderer::set_background_fade_sample(const std::string& id, int alpha,
                                          uint32_t elapsed, uint32_t duration,
                                          const std::array<int64_t, 4>& pose) {
    const auto* layer = find_layer(id);
    if (!layer || layer->file.empty() || !duration) return;
    static const bool log = std::getenv("YURIS_SCENE_LOG") != nullptr;
    if (log) std::cerr << "[background-sample] f=" << frames_ + 1
                       << " tick=" << SDL_GetTicks() << " elapsed=" << elapsed
                       << " duration=" << duration << " alpha=" << alpha
                       << " ready=" << texture_ready(layer->file) << " visible=" << layer->visible
                       << " layer=" << id << " file=" << layer->file << '\n';
    auto& sample = background_fade_;
    if (sample.id != id || sample.file != layer->file || elapsed < sample.elapsed ||
        duration != sample.duration)
        sample = {};
    sample.id = id;
    sample.file = layer->file;
    sample.elapsed = elapsed;
    sample.duration = duration;
    sample.alpha = alpha;
    sample.frame = frames_ + 1;
    sample.presented_at = 0;
    if (alpha == 0 && pose[2] > 0 && pose[3] > 0 && !layer->has_crop && layer->mode == 0) {
        sample.stage = *layer;
        sample.stage.alpha = 0;
        sample.stage.x = pose[0] / 100;
        sample.stage.y = pose[1] / 100;
        sample.stage.x_fraction = int8_t(pose[0] % 100);
        sample.stage.y_fraction = int8_t(pose[1] % 100);
        sample.stage.scale_x = pose[2];
        sample.stage.scale_y = pose[3];
    } else {
        sample.stage = {};
    }
}

void Renderer::begin_scene_reveal(EntryReveal screen) {
    scene_reveal_ = screen;
    background_dialogue_ = {};
    scene_reveal_ms_ = 0;
    scene_reveal_ready_ = false;
    opening_art_pending_ = false;
    opening_background_ = {};
    scene_artwork_ready_at_ = 0;
    scene_menu_stable_frames_ = 0;
    scene_menu_layout_ = 0;
    scene_reveal_tick_ = scene_reveal_start_ = SDL_GetTicks();
}

static bool dialogue_layer(const Layer& layer) {
    return (layer.id.compare(0, 3, "BT.") == 0 &&
            layer.id.find("ES.GAMEMAIN.") != std::string::npos) ||
           layer.file.find("tip_meswindow") != std::string::npos ||
           layer.file.find("tip_namewindow") != std::string::npos;
}

static constexpr int scene_fade_ms = 420;
static constexpr int dialogue_delay_ms = 950;
static constexpr int menu_fade_ms = 320;

void Renderer::update_scene_reveal(const std::vector<const Layer*>& visible) {
    const uint32_t now = SDL_GetTicks();
    const auto elapsed = std::min<uint32_t>(now - scene_reveal_tick_, 70);
    scene_reveal_tick_ = now;
    const bool menu = scene_reveal_ == EntryReveal::Save || scene_reveal_ == EntryReveal::Load;
    const bool opening = scene_reveal_ == EntryReveal::Gameplay;
    const char* name = scene_reveal_ == EntryReveal::Save ? "ES.SAVE."
                       : menu ? "ES.LOAD." : "ES.GAMEMAIN";
    if (menu || !scene_reveal_ready_) {
        bool artwork = false, plates = false, pending = false, background_pending = false;
        const Layer* foreground = nullptr;
        size_t layout = 0;
        for (const Layer* layer : visible) {
            if (layer->file.empty()) continue;
            if (menu) {
                if (layer->id.find(name) == std::string::npos &&
                    layer->id.compare(0, 7, "SLTHUMB") != 0) continue;
                pending |= texture_pending(layer->file);
                if (layer->alpha <= 0) continue;
                const bool ready = texture_ready(layer->file);
                artwork |= ready && layer->id.find(".TIP.BG") != std::string::npos;
                plates |= ready && layer->id.find(".BTN.PLATE") != std::string::npos;
                layout = layout * 31 + std::hash<std::string>{}(layer->id);
                layout = layout * 31 + std::hash<std::string>{}(layer->file);
                layout = layout * 31 + std::hash<int64_t>{}(layer->x);
                layout = layout * 31 + std::hash<int64_t>{}(layer->y);
            } else {
                if (layer->alpha <= 0 || (opening && dialogue_layer(*layer))) continue;
                const bool background = (layer->file.compare(0, 6, "cg\\bg\\") == 0 ||
                                         layer->file.compare(0, 6, "cg/bg/") == 0) &&
                                        layer->file.find("black") == std::string::npos;
                const bool waiting = texture_pending(layer->file);
                pending |= waiting;
                background_pending |= background && waiting;
                if (background && texture_ready(layer->file)) {
                    artwork = true;
                    if (opening && (!foreground || layer_before(foreground, layer)))
                        foreground = layer;
                }
            }
        }
        const bool complete = artwork && !pending;
        if (!complete) scene_artwork_ready_at_ = 0;
        else if (!scene_artwork_ready_at_) scene_artwork_ready_at_ = now;
        bool ready;
        bool camera_moving = false;
        if (menu) {
            const bool composed = complete && plates;
            scene_menu_stable_frames_ = composed
                ? (scene_menu_layout_ == layout ? std::min(scene_menu_stable_frames_ + 1, 2) : 1)
                : 0;
            scene_menu_layout_ = layout;
            // Keep the outgoing scene while late thumbnails or menu textures load.
            ready = composed && (scene_reveal_ready_ || scene_menu_stable_frames_ == 2);
            if (!ready) scene_reveal_ms_ = 0;
        } else {
            // A preview can be staged during loading. Start the fade when
            // the composed foreground background begins its camera move.
            if (complete && foreground) {
                const std::array<int64_t, 6> pose{
                    foreground->x, foreground->y, foreground->x_fraction,
                    foreground->y_fraction, foreground->scale_x, foreground->scale_y
                };
                const bool same = opening_background_.id == foreground->id &&
                                  opening_background_.file == foreground->file;
                camera_moving = same && opening_background_.pose != pose;
                if (!same) {
                    opening_background_.id = foreground->id;
                    opening_background_.file = foreground->file;
                }
                opening_background_.pose = pose;
            } else if (opening) {
                opening_background_.id.clear();
                opening_background_.file.clear();
            }
            // A still opening can use its dialogue cue or stable artwork.
            const uint32_t settle = opening ? 3000u : 750u;
            ready = (complete && (camera_moving || text_visible_ ||
                                  now - scene_artwork_ready_at_ >= settle)) ||
                    now - scene_reveal_start_ >= 18000;
            opening_art_pending_ = opening && !ready && background_pending;
        }
        if (!scene_reveal_ready_ && ready) {
            static const bool log_reveal = std::getenv("YURIS_SCENE_LOG") != nullptr;
            if (log_reveal) {
                std::cerr << "[reveal] frame=" << frames_ << " screen=" << name
                          << " wait_ms=" << now - scene_reveal_start_ << " ready=" << complete;
                if (foreground)
                    std::cerr << " camera_moving=" << camera_moving << " layer=" << foreground->id
                              << " x=" << foreground->x + foreground->x_fraction * 0.01
                              << " y=" << foreground->y + foreground->y_fraction * 0.01
                              << " sx=" << foreground->scale_x << " sy=" << foreground->scale_y;
                std::cerr << '\n';
            }
            scene_reveal_ready_ = true;
            return;
        }
        scene_reveal_ready_ = ready;
    }
    if (!scene_reveal_ready_) return;
    scene_reveal_ms_ += int(elapsed);
    static const bool log_phase = std::getenv("YURIS_SCENE_LOG") != nullptr;
    if (opening && log_phase && scene_reveal_ms_ >= scene_fade_ms &&
        scene_reveal_ms_ - int(elapsed) < scene_fade_ms)
        std::cerr << "[reveal-art] frame=" << frames_ << "\n";
    const int duration = menu ? menu_fade_ms : scene_fade_ms + (opening ? dialogue_delay_ms : 0);
    if (scene_reveal_ms_ < duration) return;
    scene_reveal_ = EntryReveal::None;
    if (opening) {
        text_t0_ = now;
        if (log_phase) std::cerr << "[reveal-ui] frame=" << frames_ << "\n";
    }
}

void Renderer::remember_overlay(const SceneOverlayDraw& draw) {
    if (record_scene_) previous_overlays_.push_back(draw);
}

void Renderer::scene_rect(SDL_Renderer* renderer, const SrcRect& rect, uint32_t rgba, bool outline) {
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, uint8_t(rgba >> 24), uint8_t(rgba >> 16),
                          uint8_t(rgba >> 8), uint8_t(rgba));
    const SDL_Rect dst{rect.x, rect.y, rect.w, rect.h};
    if (outline) SDL_RenderDrawRect(renderer, &dst);
    else SDL_RenderFillRect(renderer, &dst);
    remember_overlay({outline ? SceneOverlayDraw::Kind::Outline : SceneOverlayDraw::Kind::Fill,
                      rect, {}, nullptr, rgba});
}

void Renderer::draw_previous_scene(SDL_Renderer* renderer, bool art_only) {
    for (const auto& layer : previous_layers_) {
        if (art_only && layer.dialogue) continue;
        backend_->draw(*layer.key, layer.x, layer.y, layer.alpha, layer.mode, layer.crop,
                       layer.scale_x, layer.scale_y);
        if (layer.image)
            backend_->draw_image(layer.image.get(), *layer.key, layer.x, layer.y, layer.alpha,
                                 layer.crop, layer.scale_x, layer.scale_y);
    }
    if (art_only) return;
    // Text uses the same line textures as the last presented frame. The menu
    // pass does not rebuild dialogue textures while this frame is in use.
    for (const auto& op : previous_overlays_) {
        if (op.kind == SceneOverlayDraw::Kind::Copy) {
            const SDL_Rect clip{op.clip.x, op.clip.y, op.clip.w, op.clip.h};
            const SDL_Rect dst{op.rect.x, op.rect.y, op.rect.w, op.rect.h};
            SDL_RenderSetClipRect(renderer, op.clipped ? &clip : nullptr);
            SDL_RenderCopy(renderer, op.texture, nullptr, &dst);
        } else {
            SDL_RenderSetClipRect(renderer, nullptr);
            scene_rect(renderer, op.rect, op.rgba, op.kind == SceneOverlayDraw::Kind::Outline);
        }
    }
    SDL_RenderSetClipRect(renderer, nullptr);
}

bool Renderer::begin_composite_target(SDL_Renderer* renderer) {
    if (!composite_target_attempted_) {
        composite_target_attempted_ = true;
        if (SDL_RenderTargetSupported(renderer))
            composite_target_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
                                             SDL_TEXTUREACCESS_TARGET, width_, height_);
        if (composite_target_) SDL_SetTextureBlendMode(composite_target_, SDL_BLENDMODE_BLEND);
    }
    if (!composite_target_ || SDL_SetRenderTarget(renderer, composite_target_) != 0) return false;
    backend_->begin_frame();
    return true;
}

void Renderer::set_scene_wipe(const std::string& rule_layer, int old_coverage,
                              int precision, bool reversed) {
    const auto* layer = find_layer(rule_layer);
    if (!layer || layer->file.empty()) return;
    const auto& file = layer->file;
    if (file.rfind("cg\\tr\\", 0) != 0 && file.rfind("cg/tr/", 0) != 0) return;
    const int coverage = std::clamp(old_coverage, 0, 256);
    const int softness = std::clamp(precision, 1, 256);
    wipe_alpha_dirty_ |= wipe_rule_key_ != file || coverage != wipe_coverage_ ||
                         softness != wipe_precision_ || reversed != wipe_reversed_;
    wipe_rule_key_ = file;
    wipe_coverage_ = coverage;
    wipe_precision_ = softness;
    wipe_reversed_ = reversed;
    wipe_frame_ = frames_;
}

void Renderer::draw_scene_art(const std::vector<SceneLayerDraw>& layers) {
    for (const auto& layer : layers) {
        if (layer.dialogue) continue;
        backend_->draw(*layer.key, layer.x, layer.y, layer.alpha, layer.mode, layer.crop,
                       layer.scale_x, layer.scale_y);
        if (layer.image)
            backend_->draw_image(layer.image.get(), *layer.key, layer.x, layer.y, layer.alpha,
                                 layer.crop, layer.scale_x, layer.scale_y);
    }
}

bool Renderer::prepare_wipe_alpha(SDL_Renderer* renderer, int width, int height) {
    if (wipe_alpha_ && width == wipe_alpha_w_ && height == wipe_alpha_h_) return true;
    if (wipe_alpha_) SDL_DestroyTexture(wipe_alpha_);
    wipe_alpha_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                    SDL_TEXTUREACCESS_STREAMING, width, height);
    if (!wipe_alpha_) return false;
    wipe_alpha_dirty_ = true;
    wipe_alpha_w_ = width;
    wipe_alpha_h_ = height;
    SDL_SetTextureScaleMode(wipe_alpha_, SDL_ScaleModeLinear);
    const auto blend = SDL_ComposeCustomBlendMode(
        SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD,
        SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
    if (SDL_SetTextureBlendMode(wipe_alpha_, blend) == 0) return true;
    SDL_DestroyTexture(wipe_alpha_);
    wipe_alpha_ = nullptr;
    return false;
}

void Renderer::warm_cut_wipe() {
    auto* renderer = static_cast<SDL_Renderer*>(backend_->native_renderer());
    if (!renderer || !prepare_wipe_alpha(renderer, std::min(width_, 640), std::min(height_, 360)) ||
        !begin_composite_target(renderer)) return;

    // Initialize the framebuffer and blend pipelines before the first story wipe.
    const SDL_Rect pixel{0, 0, 1, 1};
    const Uint32 transparent = 0;
    SDL_UpdateTexture(wipe_alpha_, &pixel, &transparent, sizeof(transparent));
    SDL_RenderCopy(renderer, wipe_alpha_, &pixel, &pixel);
    SDL_SetRenderTarget(renderer, nullptr);
    SDL_RenderCopy(renderer, composite_target_, &pixel, &pixel);
    SDL_RenderFlush(renderer);
}

bool Renderer::draw_cut_wipe(SDL_Renderer* renderer) {
    if (wipe_coverage_ <= 0 || frames_ - wipe_frame_ > 2 || cut_previous_layers_.empty()) return false;
    if (wipe_coverage_ >= 256) {
        draw_scene_art(cut_previous_layers_);
        return true;
    }
    const auto* rule = backend_->wipe_rule(wipe_rule_key_);
    if (!rule) return false;
    if (!prepare_wipe_alpha(renderer, rule->w, rule->h)) return false;
    if (wipe_alpha_dirty_) {
        std::array<Uint8, 256> alpha{};
        const int threshold = (256 - wipe_coverage_) * (256 + wipe_precision_);
        for (int i = 0; i < 256; ++i) {
            const int level = wipe_reversed_ ? i : 255 - i;
            alpha[i] = Uint8(255 - std::clamp((threshold - level * 256) / wipe_precision_, 0, 255));
        }
        void* pixels = nullptr;
        int pitch = 0;
        if (SDL_LockTexture(wipe_alpha_, nullptr, &pixels, &pitch) != 0) return false;
        for (int y = 0; y < rule->h; ++y) {
            auto* row = reinterpret_cast<Uint32*>(static_cast<Uint8*>(pixels) + y * pitch);
            const auto* levels = rule->luma.data() + size_t(y) * rule->w;
            for (int x = 0; x < rule->w; ++x) row[x] = Uint32(alpha[levels[x]]) << 24;
        }
        SDL_UnlockTexture(wipe_alpha_);
        wipe_alpha_dirty_ = false;
    }
    if (!begin_composite_target(renderer)) return false;
    draw_scene_art(cut_previous_layers_);
    SDL_RenderCopy(renderer, wipe_alpha_, nullptr, nullptr);
    SDL_SetRenderTarget(renderer, nullptr);
    SDL_SetTextureAlphaMod(composite_target_, 255);
    SDL_RenderCopy(renderer, composite_target_, nullptr, nullptr);
    return true;
}

int Renderer::present() {
    if (!inited_) return 0;
    auto t_present0 = std::chrono::steady_clock::now();
    static bool no_draw = std::getenv("YURIS_NO_DRAW") != nullptr;
    // fill39: 纹理解码时间预算（默认 4ms/帧，至少解 1 张；超预算留到下一帧）。
    // 此前固定 8 张会让同帧多张 1280×720 PNG 解码把帧时间拉到 100ms+。
    static const int tex_budget_ms = [] {
        const char* s = std::getenv("YURIS_TEX_BUDGET_MS");
        int v = s ? std::atoi(s) : 4;
        return v < 0 ? 0 : v;
    }();
    auto t_tex0 = std::chrono::steady_clock::now();
    int decoded = 0;
    auto keep_texture = [&](const Queued& q, int w, int h) {
        ready_[q.key] = true;
        texture_bytes_ += q.bytes.size();
    };
#if defined(__SWITCH__)
    static const bool async_backgrounds = !std::getenv("YURIS_SYNC_BACKGROUND") &&
                                          !std::getenv("YURIS_NO_TEX");
    if (background_decode_ && background_decode_->finished.load(std::memory_order_acquire)) {
        auto job = std::move(background_decode_);
        const auto& q = job->asset;
        const uint32_t start = SDL_GetTicks();
        int w = 0, h = 0;
        if (job->surface && backend_->upload_texture(q.key, job->surface, w, h, &job->cut_overlay, std::move(job->rule))) {
            pending_texture_keys_.erase(q.key);
            keep_texture(q, w, h);
            ++decoded;
            std::cerr << "[tex] background " << q.key << " decode_ms=" << job->decode_ms
                      << " upload_ms=" << SDL_GetTicks() - start << " analysis_ms=" << job->analysis_ms << "\n";
        } else {
            pending_texture_keys_.erase(q.key);
            if (backend_->load_texture(q.key, q.bytes.data(), q.bytes.size(), w, h))
                keep_texture(q, w, h);
            ++decoded;
        }
    }
#endif
    if (load_queue_.size() > 1) {
        std::set<std::string_view> visible_keys;
        for (const auto& [id, layer] : layers_) {
            if (layer.visible && layer.bt_alive && !layer.file.empty() &&
                pending_texture_keys_.count(layer.file))
                visible_keys.insert(layer.file);
        }
        if (!visible_keys.empty())
            std::stable_partition(load_queue_.begin(), load_queue_.end(),
                                  [&](const Queued& q) { return visible_keys.count(q.key) != 0; });
    }
    while (!load_queue_.empty()) {
        if (decoded > 0 && tex_budget_ms >= 0) {
            auto el = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_tex0).count();
            if (el >= tex_budget_ms) break;
        }
        auto next = load_queue_.begin();
#if defined(__SWITCH__)
        auto expensive_png = [](const Queued& q) {
            // Read IHDR dimensions without decoding. Compressed size can be tiny
            // for a large transparent sprite or a flat-colour menu background.
            const auto& bytes = q.bytes;
            if (!async_backgrounds || bytes.size() < 33 ||
                png_sig_cmp(bytes.data(), 0, 8) != 0 ||
                std::memcmp(bytes.data() + 12, "IHDR", 4) != 0) return false;
            const auto width = png_get_uint_32(bytes.data() + 16);
            const auto height = png_get_uint_32(bytes.data() + 20);
            return width > 0 && height > 0 && width <= 4096 && height <= 4096 &&
                   (uint64_t(width) * height >= 512 * 1024 || bytes.size() >= 1024 * 1024);
        };
        if (background_decode_) {
            next = std::find_if(next, load_queue_.end(),
                                [&](const Queued& q) { return !expensive_png(q); });
            if (next == load_queue_.end()) break;
        }
#endif
        Queued q = std::move(*next);
        load_queue_.erase(next);
#if defined(__SWITCH__)
        if (expensive_png(q)) {
            auto job = std::make_unique<BackgroundDecode>();
            job->asset = std::move(q);
            job->thread = SDL_CreateThreadWithStackSize(BackgroundDecode::run, "PNG decode",
                                                        128 * 1024, job.get());
            if (job->thread) {
                background_decode_ = std::move(job);
                continue;
            }
            q = std::move(job->asset);
        }
#endif
        pending_texture_keys_.erase(q.key);
        auto t_one = std::chrono::steady_clock::now();
        int w = 0, h = 0;
        if (backend_->load_texture(q.key, q.bytes.data(), q.bytes.size(), w, h)) {
            keep_texture(q, w, h);
        }
        auto one_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_one).count();
        if (one_ms > 50 && slow_tex_logged_.insert(q.key).second)
            std::cerr << "[tex] slow key=" << q.key << " ms=" << one_ms << "\n";
        ++decoded;
    }
    tex_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t_tex0).count());
    if (no_draw) { ++frames_; return 0; }
    // 绘制顺序: 普通层按 Z; SP 缓冲层按 (缓冲号, 内部 Z)；SPLBUFa 伴生层不上屏。
    std::vector<const Layer*> vis;
    const Layer* cut = nullptr;
    const Layer* background_blend = nullptr;
    const uint64_t frame = frames_ + 1;
    for (auto& kv : layers_) {
        auto& l = kv.second;
        if (!l.visible || !l.bt_alive || (l.cleared && !l.text_canvas)) continue;
        // Keep empty VM slots addressable but out of sorting and transitions.
        if (l.file.empty() && !l.image && !l.text_image && !l.text_dirty) continue;
        if (l.text_dirty) {
            auto* renderer = static_cast<SDL_Renderer*>(backend_->native_renderer());
            auto* texture = SDL_CreateTextureFromSurface(renderer, l.text_canvas.get());
            if (texture) {
                SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
                l.text_image.reset(texture, SDL_DestroyTexture);
            }
            l.text_dirty = false;
        }
        if (!gameplay_ui_visible_ && l.id.rfind("BT.", 0) == 0 &&
            l.id.find("ES.GAMEMAIN.") != std::string::npos) continue;
        const auto buffer = sp_buffer_of(l.id);
        if (buffer == -2) continue;    // fill19/T43: alpha 伴生缓冲不直接绘制
        if (is_background_cut(l.file)) {
            if (!backend_->is_cut_overlay(l.file)) continue;
            if (!cut || layer_before(cut, &l)) cut = &l;
        } else if (l.alpha >= 0 && l.alpha < 256 && foreground_background(buffer)) {
            // The SDK publishes zero when it starts the dissolve. That frame
            // anchors interpolation even though the new background is transparent.
            const auto& sample = background_fade_;
            const bool starts_dissolve = sample.duration && sample.alpha == 0 &&
                frame - sample.frame <= 1 && sample.id == l.id && sample.file == l.file;
            if ((l.alpha > 0 || starts_dissolve) && texture_ready(l.file)) background_blend = &l;
        }
        vis.push_back(&l);
    }
    auto* overlay = static_cast<SDL_Renderer*>(backend_->native_renderer());
    if (overlay && scene_reveal_ != EntryReveal::None) update_scene_reveal(vis);
    const bool menu = overlay && (scene_reveal_ == EntryReveal::Save || scene_reveal_ == EntryReveal::Load);
    const bool opening = scene_reveal_ == EntryReveal::Gameplay;
    // The SDK keeps freshly staged art hidden at zero. Draw the projected
    // pose only while that exact file is still in the transition buffer.
    const auto& sample = background_fade_;
    if (!background_blend && !menu && !opening && !cut &&
        !sample.stage.file.empty() && frame - sample.frame <= 1) {
        const auto* staged = find_layer(sample.id);
        if (staged && staged->file == sample.file && staged->alpha == 0 &&
            texture_ready(staged->file)) {
            background_blend = &sample.stage;
            vis.push_back(background_blend);
        }
    }
    // The script can commit the stand before raising the authored cut's alpha.
    // Keep the previous artwork during that interval so the stand never
    // appears outside the aperture before the cut is active.
    if (menu || opening || !cut) {
        cut_scene_file_.clear();
        cut_staged_ = false;
        cut_previous_layers_.clear();
    } else if (cut_scene_file_ != cut->file) {
        cut_scene_file_ = cut->file;
        cut_staged_ = cut->alpha <= 0 && !previous_layers_.empty();
        cut_stage_frame_ = frames_;
        cut_text_sequence_ = text_sequence_;
        if (cut_staged_) cut_previous_layers_ = previous_layers_;
    }
    const bool cut_in_progress = cut_staged_ && frames_ - cut_stage_frame_ < 12;
    bool hold_art = cut_in_progress && cut && cut->alpha <= 0;
#ifdef YNX_MAID_READABLE
    // Keep the last complete art while an incoming visible BG is decoding.
    // Never hold on a failed request, an intentional white plate or a menu.
    if (!menu && !opening && !cut && !previous_layers_.empty() && !pending_texture_keys_.empty()) {
        for (auto* l : vis) {
            if (l->alpha <= 0 || l->file.rfind("cg\\bg\\bg",0)!=0 ||
                !texture_pending(l->file) || l->file.find("white")!=std::string::npos) continue;
            hold_art = true;
            break;
        }
    }
#endif
    const bool hide_dialogue = cut_in_progress && text_sequence_ == cut_text_sequence_;
    backend_->begin_frame();
    record_scene_ = !menu && !hold_art;
    if (record_scene_) {
        previous_layers_.clear();
        previous_overlays_.clear();
    } else {
        draw_previous_scene(overlay, hold_art);
    }
    const bool blend_menu = menu && scene_reveal_ready_ && scene_reveal_ms_ > 0 &&
                            begin_composite_target(overlay);
    const bool draw_scene = (!menu && !hold_art) || blend_menu;
    if (menu || opening || cut) stand_fade_ = {};
    const int stand_progress = update_stand_fade(vis);
    const bool background_hides_dialogue = background_blend && !menu && !opening && !cut;
    static const bool log_transitions = std::getenv("YURIS_SCENE_LOG") != nullptr;
    static uint32_t previous_frame_tick = 0;
    static uint64_t previous_present_ns = 0;
    int background_alpha = 0;
    if (background_hides_dialogue) {
        auto& sample = background_fade_;
        const auto now = SDL_GetTicks();
        background_alpha = int(background_blend->alpha);
        int sampled_alpha = background_alpha;
        if (sample.duration && sample.id == background_blend->id &&
            sample.file == background_blend->file && sample.alpha == background_alpha) {
            const auto sample_age = frame - sample.frame;
            if (sample_age == 0) {
                sample.presented_at = now;
                if (!sample.has_start && sample.elapsed == 0 && sample.alpha == 0) {
                    sample.started_at = now;
                    sample.has_start = true;
                }
            } else if (sample_age == 1 && sample.presented_at) {
                const uint64_t elapsed = uint64_t(sample.elapsed) + (now - sample.presented_at);
                sampled_alpha = std::max(sampled_alpha,
                    int(std::min<uint64_t>(255, elapsed * 256 / sample.duration)));
            }
            // A script update belongs to the VM clock. Re-anchoring the
            // display clock on that frame exposes the gap between the polls.
            // Preserve the initial rendered clock while the effect is active.
            if (sample_age > 1) sample.has_start = false;
            background_alpha = sampled_alpha;
            if (sample.has_start) {
                const uint32_t elapsed = now - sample.started_at;
                background_alpha = int(uint64_t(std::min(elapsed, sample.duration)) * 256 / sample.duration);
            }
            background_alpha = std::max(background_alpha, sample.last_drawn_alpha);
            sample.last_drawn_alpha = background_alpha;
        } else if (sample.frame < frame) {
            sample = {};
        }
        if (log_transitions)
            std::cerr << "[background-fade] f=" << frame << " tick=" << now
                      << " alpha=" << background_blend->alpha << " drawn_alpha=" << background_alpha
                      << " sampled_alpha=" << sampled_alpha
                      << " authored_frame=" << sample.frame << " duration=" << sample.duration
                      << " frame_ms=" << now - previous_frame_tick
                      << " previous_present_ms=" << (present_ns_ - previous_present_ns) / 1000000
                      << " pose=" << background_blend->x * 100 + background_blend->x_fraction << ","
                      << background_blend->y * 100 + background_blend->y_fraction << ","
                      << background_blend->scale_x << "," << background_blend->scale_y
                      << " layer=" << background_blend->id << '\n';
    } else if (background_fade_.frame < frames_ + 1 || menu || opening || cut) {
        background_fade_ = {};
    }
    if (log_transitions) {
        previous_frame_tick = SDL_GetTicks();
        previous_present_ns = present_ns_;
    }
    auto& dialogue = background_dialogue_;
    const auto dialogue_tick = SDL_GetTicks();
    if (background_hides_dialogue && background_fade_.frame == frame &&
        background_fade_.elapsed == 0) {
        // A scene dissolve that retires the on-screen cast keeps the old
        // line hidden after the incoming background has covered it.
        const bool has_cast = std::any_of(vis.begin(), vis.end(), [](const Layer* layer) {
            return layer->alpha > 0 && stand_buffer(*layer);
        });
        if (has_cast && text_visible_) dialogue = {true, false, false, 0, text_sequence_};
    }
    if (dialogue.active && background_hides_dialogue && background_blend->alpha > 0)
        dialogue.authored_fade = true;
    if (dialogue.active && !background_hides_dialogue && !dialogue.authored_fade)
        dialogue = {};
    if (dialogue.active && !dialogue.scene_complete &&
        (!background_hides_dialogue || background_alpha == 256)) {
        dialogue.scene_complete = true;
        dialogue.completed_at = dialogue_tick;
        if (log_transitions) std::cerr << "[background-ui-art] f=" << frame << " tick=" << dialogue_tick << '\n';
    }
    // The original gives the completed scene a beat before showing the
    // message window and controls. This runs off presentation, not VM polls.
    constexpr uint32_t background_dialogue_pause_ms = 100;
    const bool background_blank = dialogue.active && dialogue.scene_complete &&
        dialogue_tick - dialogue.completed_at < background_dialogue_pause_ms;
    const bool transition_hides_dialogue = stand_progress < 256 || background_hides_dialogue || background_blank;
    const bool stale_background_line = dialogue.active && dialogue.previous_line == text_sequence_;
    if (transition_hides_dialogue != transition_dialogue_held_) {
        if (transition_hides_dialogue) {
            transition_dialogue_sequence_ = text_sequence_;
        } else if (transition_dialogue_sequence_ != text_sequence_ && text_speed_ > 0) {
            // The next line may have been issued by the VM while the art
            // finished crossfading. Its typewriter starts when it can be seen.
            text_t0_ = SDL_GetTicks();
        }
        transition_dialogue_held_ = transition_hides_dialogue;
        if (log_transitions) std::cerr << "[transition-ui] f=" << frames_ + 1
                                      << " hidden=" << transition_hides_dialogue << '\n';
    }
    // Use the authored coordinates through sprite and expression fades.
    std::sort(vis.begin(), vis.end(), layer_before);
    int drawn = !draw_scene ? int(previous_layers_.size()) : 0;
    int dialogue_drawn = 0;
    if (draw_scene) for (const Layer* l : vis) {
        const bool dialogue = dialogue_layer(*l);
        if ((opening || hide_dialogue || transition_hides_dialogue) && dialogue) continue;
        if (l->file.empty() && !l->image && !l->text_image) continue;
        const auto texture = ready_.find(l->file);
        if (texture == ready_.end() && !l->image && !l->text_image) continue;
        static const std::string empty_key;
        const auto& key = texture != ready_.end() ? texture->first : empty_key;
        int64_t visible_alpha = background_hides_dialogue && l == background_blend ? background_alpha : l->alpha;
        if (stand_progress < 256) {
            if (l == &stand_fade_.outgoing) {
                visible_alpha = visible_alpha * (256 - stand_progress) / 256;
            } else if (std::any_of(stand_fade_.incoming.begin(), stand_fade_.incoming.end(),
                    [&](const auto& stand) { return stand.first == l->id && stand.second == l->file; })) {
                visible_alpha = visible_alpha * stand_progress / 256;
            }
        }
        int alpha = static_cast<int>(visible_alpha * 255 / 256);
        if (alpha < 0) alpha = 0;
        if (alpha > 255) alpha = 255;
        if (log_transitions && dialogue && alpha > 0) ++dialogue_drawn;
        SrcRect src;
        if (l->has_crop && (l->cw > 0 || l->ch > 0)) {
            src.x = static_cast<int>(l->cx); src.y = static_cast<int>(l->cy);
            src.w = static_cast<int>(l->cw); src.h = static_cast<int>(l->ch);  // 0=整轴
        }
        const double x = double(l->x) + l->x_fraction * 0.01;
        const double y = double(l->y) + l->y_fraction * 0.01;
        const int mode = static_cast<int>(l->mode);
        if (!l->cleared) {
            backend_->draw(key, x, y, alpha, mode, src, l->scale_x, l->scale_y);
            if (l->image) backend_->draw_image(l->image.get(), key, x, y, alpha, src, l->scale_x, l->scale_y);
        }
        if (l->text_image) backend_->draw_image(l->text_image.get(), empty_key, x, y, alpha, {}, l->scale_x, l->scale_y);
        if (record_scene_ && !l->cleared) previous_layers_.push_back({&key, x, y, alpha, mode, src,
                                                      l->scale_x, l->scale_y, dialogue, l->image});
        ++drawn;
    }
    if (overlay && cut_in_progress && !hold_art && hide_dialogue) {
        const bool wiped = draw_cut_wipe(overlay);
        if (wiped && wipe_coverage_ < 256) {
            static const char* capture_rule = std::getenv("YURIS_WIPE_SHOT");
            static const char* shot_dir = std::getenv("YURIS_SHOT_DIR");
            static bool captured = false;
            if (!captured && capture_rule && shot_dir && wipe_rule_key_.find(capture_rule) != std::string::npos) {
                shot_path_ = std::string(shot_dir) + "/wipe-stage.png";
                captured = true;
            }
        }
        if (wiped && std::getenv("YURIS_SCENE_LOG"))
            std::cerr << "[cut-wipe] f=" << frames_ + 1 << " coverage=" << wipe_coverage_
                      << " precision=" << wipe_precision_ << " reversed=" << wipe_reversed_ << " file=" << wipe_rule_key_ << '\n';
    }
    const bool draw_dialogue_text = !menu && !opening && !hide_dialogue && !hold_art &&
        !transition_hides_dialogue && !stale_background_line;
    if (draw_dialogue_text) draw_text_box();
    if (dialogue.active && dialogue.scene_complete && log_transitions)
        std::cerr << "[background-ui] f=" << frame << " tick=" << dialogue_tick
                  << " controls=" << dialogue_drawn << " old_line=" << stale_background_line
                  << " text=" << (draw_dialogue_text && text_visible_) << '\n';
    if (dialogue.active && !transition_hides_dialogue && !stale_background_line)
        dialogue = {};
    if (blend_menu) {
        SDL_SetRenderTarget(overlay, nullptr);
        SDL_SetTextureAlphaMod(composite_target_, Uint8(255 * scene_reveal_ms_ / menu_fade_ms));
        SDL_RenderCopy(overlay, composite_target_, nullptr, nullptr);
    }
    if (overlay && (opening || scene_reveal_ == EntryReveal::ResumeGameplay) &&
        scene_reveal_ms_ < scene_fade_ms) {
        const auto alpha = uint8_t(255 * (scene_fade_ms - scene_reveal_ms_) / scene_fade_ms);
        scene_rect(overlay, {0, 0, width_, height_}, alpha);
    }
    if (overlay && controller_focus_.w > 0 && scene_reveal_ == EntryReveal::None && !transition_hides_dialogue) {
        const auto& outer = controller_focus_;
        const SrcRect inner{outer.x + 1, outer.y + 1, outer.w - 2, outer.h - 2};
        scene_rect(overlay, outer, 0x6B41D3FF, true);
        scene_rect(overlay, inner, 0xEBE0FFFF, true);
    }
    if (!shot_path_.empty()) {
        // fill17: Present 前读回当前渲染目标，保存 PNG（截图取证）
        SDL_Renderer* ren = (SDL_Renderer*)backend_->native_renderer();
        bool ok = false;
#if defined(__SWITCH__)
        // fill25/T46: Switch GLES2 的整幅 SDL/GL 读回只填左 320px（Ryujinx 上实测）；
        // 分块（256px）按 x 偏移读回再按 stride 拼接，验证是否为单次读回宽度限制。
        {
            int w = width_, h = height_;
            if (w > 0 && h > 0) {
                if (ren) SDL_RenderFlush(ren);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                std::vector<uint8_t> flip(size_t(w) * size_t(h) * 4);
                const size_t stride = size_t(w) * 4;
                const int tile = 256;
                std::vector<uint8_t> tmp(size_t(tile) * size_t(h) * 4);
                for (int x0 = 0; x0 < w; x0 += tile) {
                    int tw = (w - x0 < tile) ? (w - x0) : tile;
                    glReadPixels(x0, 0, tw, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
                    for (int y = 0; y < h; ++y)
                        std::memcpy(flip.data() + size_t(y) * stride + size_t(x0) * 4,
                                    tmp.data() + size_t(h - 1 - y) * size_t(tw) * 4,
                                    size_t(tw) * 4);
                }
                glFinish();
                SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
                    flip.data(), w, h, 32, int(stride), SDL_PIXELFORMAT_RGBA32);
                if (surf) {
                    ok = (IMG_SavePNG(surf, shot_path_.c_str()) == 0);
                    SDL_FreeSurface(surf);
                }
            }
        }
#else
        if (ren) {
            int w = 0, h = 0;
            SDL_GetRendererOutputSize(ren, &w, &h);
            if (w > 0 && h > 0) {
                SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(
                    0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
                if (surf) {
                    if (SDL_RenderReadPixels(ren, nullptr, SDL_PIXELFORMAT_ARGB8888,
                                             surf->pixels, surf->pitch) == 0)
                        ok = (IMG_SavePNG(surf, shot_path_.c_str()) == 0);
                    SDL_FreeSurface(surf);
                }
            }
        }
#endif
        std::cerr << "[shot] " << shot_path_ << " " << (ok ? "ok" : "FAIL") << "\n";
        shot_path_.clear();
    }
    backend_->end_frame();
    ++frames_;
    // FPS 统计（1 秒窗口）
    ++fps_frames_;
    uint32_t now = static_cast<uint32_t>(SDL_GetTicks());
    uint32_t dt = now - fps_t0_;
    if (dt >= 1000) {
        fps_ = fps_frames_ * 1000.0 / dt;
        fps_t0_ = now; fps_frames_ = 0;
    }
    present_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - t_present0).count());
    return drawn;
}

// ---- 文本（填充#4）----
void Renderer::close_text_font() {
    for (const auto& [size, font] : layer_fonts_) if (font) TTF_CloseFont(static_cast<TTF_Font*>(font));
    layer_fonts_.clear();
    layer_glyphs_.clear();
    if (font_) TTF_CloseFont(static_cast<TTF_Font*>(font_));
    if (font_stream_) SDL_RWclose(font_stream_);
    SDL_free(font_data_);
    font_ = nullptr;
    font_stream_ = nullptr;
    font_data_ = nullptr;
    font_data_size_ = 0;
}

bool Renderer::init_text(const char* font_path, int px) {
    if (!text_initialized_) {
        if (TTF_Init() != 0) return false;
        text_initialized_ = true;
    }
    previous_overlays_.clear();
    close_text_font();
    font_path_ = font_path;
    text_tex_key_.clear(); name_tex_key_.clear();   // fill21: 字体变更 → 缓存失效
    free_line_texs();                                // fill39: 行纹理随字体失效
    // fill40/T63: 默认 24px/正常字重（原版参考帧字高≈23、字距≈22）；env 可覆盖。
    int size = px;
    if (const char* s = std::getenv("YURIS_FONT_SIZE")) {
        int v = std::atoi(s);
        if (v >= 6 && v <= 96) size = v;
    }
    bool bold = false;
    if (const char* s = std::getenv("YURIS_FONT_BOLD")) bold = std::atoi(s) != 0;
    // Font tables and glyphs are read on demand. Keep one sequential copy so
    // rendering a new glyph does not seek through the ROM filesystem.
    const uint32_t started = SDL_GetTicks();
    size_t font_bytes = 0;
    font_data_ = SDL_LoadFile(font_path, &font_bytes);
    if (font_data_ && font_bytes > 0 && font_bytes <= size_t(std::numeric_limits<int>::max())) {
        font_data_size_ = font_bytes;
        font_stream_ = SDL_RWFromConstMem(font_data_, int(font_bytes));
    }
    if (font_stream_) font_ = TTF_OpenFontRW(font_stream_, 0, size);
    if (!font_) {
        close_text_font();
        font_ = TTF_OpenFont(font_path, size);
        if (!font_) return false;
    }
    auto* f = static_cast<TTF_Font*>(font_);
    TTF_SetFontStyle(f, bold ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL);
    std::cerr << "[gfx] font size=" << size << " bold=" << (bold ? 1 : 0) << "\n";
    if (std::getenv("YURIS_VM_TASK_TIMES"))
        std::cerr << "[font-load] memory_bytes=" << (font_data_ ? font_bytes : 0)
                  << " ms=" << SDL_GetTicks() - started << '\n';
    return true;
}

// UTF-8 逐码点折行（日文全角近似等宽, 按字符数截行; 渲染层不做整形——语义优先）
static size_t utf8_char_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c >> 5) == 0x6) return 2;
    if ((c >> 4) == 0xE) return 3;
    if ((c >> 3) == 0x1E) return 4;
    return 1;
}

// fill14: 文字速度 → 打字机揭示。原版逐字延时 = speed*100/256 ms（es.TX.BUFSET.SPD
// 74:1213 实证; speed 来自 es.TX.SPD.SET ← 配置 1139[120][1]）。speed=0 → 即时。
void Renderer::set_text(const std::string& speaker, const std::string& text, int64_t speed) {
    if (text != cur_text_ || speaker != cur_speaker_) ++text_sequence_;
    bool reset = (text != cur_text_) || (speed != text_speed_);
    cur_speaker_ = speaker;
    cur_text_ = text;
    text_visible_ = !text.empty();
    if (reset) {
        text_speed_ = speed;
        text_t0_ = SDL_GetTicks();
        text_chars_ = 0;
        for (size_t i = 0; i < text.size(); ) { i += utf8_char_len((unsigned char)text[i]); ++text_chars_; }
        revealed_ = speed > 0 ? 0 : text_chars_;
        cur_text_shown_ = speed > 0 ? std::string() : text;
    }
}

void Renderer::update_reveal() {
    if (text_speed_ <= 0) { revealed_ = text_chars_; cur_text_shown_ = cur_text_; return; }
    if (revealed_ >= text_chars_) { cur_text_shown_ = cur_text_; return; }
    int64_t ms_per = text_speed_ * 100 / 256;
    if (ms_per < 1) ms_per = 1;
    uint32_t elapsed = SDL_GetTicks() - text_t0_;
    size_t n = size_t(elapsed / uint32_t(ms_per)) + 1;
    if (n >= text_chars_) { revealed_ = text_chars_; cur_text_shown_ = cur_text_; return; }
    size_t bytes = 0, cnt = 0;
    while (cnt < n && bytes < cur_text_.size()) {
        bytes += utf8_char_len((unsigned char)cur_text_[bytes]);
        ++cnt;
    }
    revealed_ = cnt;
    cur_text_shown_ = cur_text_.substr(0, bytes);
}
static std::vector<std::string> wrap_text(const std::string& s, size_t cols) {
    std::vector<std::string> out;
    size_t i = 0, count = 0;
    std::string line;
    while (i < s.size()) {
        size_t n = utf8_char_len((unsigned char)s[i]);
        std::string ch = s.substr(i, n);
        i += n;
        if (ch == "\n") { out.push_back(line); line.clear(); count = 0; continue; }
        line += ch;
        if (++count >= cols) { out.push_back(line); line.clear(); count = 0; }
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

void Renderer::free_line_texs() {
    for (const auto& line : dialogue_lines_)
        if (line.raster.tex) SDL_DestroyTexture((SDL_Texture*)line.raster.tex);
    dialogue_lines_.clear();
    line_tex_key_.clear();
    for (auto& lt : backlog_texs_)
        if (lt.tex) SDL_DestroyTexture((SDL_Texture*)lt.tex);
    backlog_texs_.clear(); backlog_tex_key_.clear();
}

static size_t utf8_count(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size();) { i += utf8_char_len((unsigned char)s[i]); ++n; }
    return n;
}
static std::string utf8_prefix(const std::string& s, size_t n) {
    size_t i = 0;
    while (n > 0 && i < s.size()) { i += utf8_char_len((unsigned char)s[i]); --n; }
    return s.substr(0, i);
}

// fill40/T63: 按像素宽度折行（原版文本区 = txspace 812px）。逐字符量宽；只在文本
// 到达时执行一次，打字机揭示过程不重排。
struct WrapMeasurements {
    size_t runs = 0;
    size_t widths = 0;
};

static std::vector<std::string> wrap_text_px_by_character(TTF_Font* f, const std::string& s,
                                                         int maxw, WrapMeasurements* stats = nullptr) {
    std::vector<std::string> out;
    std::string line;
    size_t i = 0;
    while (i < s.size()) {
        size_t n = utf8_char_len((unsigned char)s[i]);
        std::string ch = s.substr(i, n);
        i += n;
        if (ch == "\n") { out.push_back(line); line.clear(); continue; }
        std::string cand = line + ch;
        int w = 0, h = 0;
        if (stats) ++stats->widths;
        TTF_SizeUTF8(f, cand.c_str(), &w, &h);
        if (w > maxw && !line.empty()) {
            out.push_back(line);
            line = ch;
        } else {
            line.swap(cand);
        }
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

static std::vector<std::string> wrap_text_px(TTF_Font* font, const std::string& text,
                                             int maxw, WrapMeasurements* stats = nullptr) {
    const auto by_character = [&] { return wrap_text_px_by_character(font, text, maxw, stats); };
#if SDL_TTF_VERSION_ATLEAST(2, 0, 18)
    // Modern SDL_ttf can measure a run in one call. Restrict the measured path
    // to plain East Asian text and standalone ASCII punctuation/digits so
    // combining marks, joining scripts and ligatures retain prefix measurement.
    std::vector<size_t> offsets;
    offsets.reserve(text.size() + 1);
    for (size_t pos = 0; pos < text.size();) {
        const auto c = uint8_t(text[pos]);
        const size_t count = utf8_char_len(c);
        offsets.push_back(pos);
        if (count == 1) {
            if (c != '\n' && (c < 0x20 || c > 0x7E ||
                (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
                return by_character();
        } else {
            if (count != 3 || text.size() - pos < 3)
                return by_character();
            const auto b1 = uint8_t(text[pos+1]), b2 = uint8_t(text[pos+2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
                return by_character();
            const unsigned cp = ((c & 15u) << 12) | ((b1 & 63u) << 6) | (b2 & 63u);
            const bool standalone = cp == 0x2025 || cp == 0x2026 ||
                (cp >= 0x3000 && cp <= 0x303F) ||
                (cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x30A1 && cp <= 0x30FC) ||
                (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xFF01 && cp <= 0xFF60);
            if (!standalone) return by_character();
        }
        pos += count;
    }
    offsets.push_back(text.size());
    std::vector<std::string> lines;
    for (size_t paragraph = 0; paragraph + 1 < offsets.size();) {
        size_t end = paragraph;
        while (end + 1 < offsets.size() && text[offsets[end]] != '\n') ++end;
        if (end == paragraph) lines.emplace_back();
        const auto run = text.substr(offsets[paragraph], offsets[end] - offsets[paragraph]);
        for (size_t start = paragraph; start < end;) {
            const auto* p = run.c_str() + (offsets[start] - offsets[paragraph]);
            int extent = 0, count = 0;
            if (stats) ++stats->runs;
            if (TTF_MeasureUTF8(font, p, maxw, &extent, &count) != 0 ||
                count < 0 || size_t(count) > end - start)
                return by_character();
            // Preserve the original rule that the first glyph always fits.
            const auto stop = start + std::max<size_t>(1, count);
            std::string line(p, offsets[stop] - offsets[start]);
            int width = 0;
            if (stats) ++stats->widths;
            if (TTF_SizeUTF8(font, line.c_str(), &width, nullptr) != 0 ||
                (width > maxw && stop > start + 1))
                return by_character();
            if (stop < end) {
                const std::string next(p, offsets[stop + 1] - offsets[start]);
                if (stats) ++stats->widths;
                if (TTF_SizeUTF8(font, next.c_str(), &width, nullptr) != 0 || width <= maxw)
                    return by_character();
            }
            lines.push_back(std::move(line));
            start = stop;
        }
        paragraph = end + 1;
    }
    return lines;
#else
    return by_character();
#endif
}

// fill40/T63: 正文颜色（默认 30,30,34 近黑；YURIS_TEXT_COLOR=RRGGBB 覆盖）
static SDL_Color game_text_color() {
    static const SDL_Color c = [] {
        SDL_Color d { 30, 30, 34, 255 };
        const char* s = std::getenv("YURIS_TEXT_COLOR");
        if (!s || std::strlen(s) < 6) return d;
        auto hex = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        int v[6];
        for (int k = 0; k < 6; ++k) { v[k] = hex(s[k]); if (v[k] < 0) return d; }
        d.r = uint8_t(v[0] * 16 + v[1]);
        d.g = uint8_t(v[2] * 16 + v[3]);
        d.b = uint8_t(v[4] * 16 + v[5]);
        return d;
    }();
    return c;
}

void Renderer::draw_text_box() {
    if (!inited_) return;
    auto t_text0 = std::chrono::steady_clock::now();
    SDL_Renderer* ren = (SDL_Renderer*)backend_->native_renderer();
    if (!ren || !font_) return;
    auto copy_text = [&](SDL_Texture* texture, const SDL_Rect& dst, const SDL_Rect* clip = nullptr) {
        SDL_RenderCopy(ren, texture, nullptr, &dst);
        remember_overlay({SceneOverlayDraw::Kind::Copy, {dst.x, dst.y, dst.w, dst.h},
                          clip ? SrcRect{clip->x, clip->y, clip->w, clip->h} : SrcRect{},
                          texture, 0, clip != nullptr});
    };
    // backlog 覆盖层（滚轮/键盘呼出）: 半透明黑 + 最近 20 行（fill39: 行纹理缓存）
    if (backlog_open_) {
#ifdef YNX_MAID_READABLE
        if (width_ == 1920 && height_ == 1080) {
            const std::string bg = "cgsys\\backlog\\back_backlog.png";
            if (texture_ready(bg)) backend_->draw(bg,0,0,255,0,{},10000,10000);
            else scene_rect(ren,{0,0,1920,1080},0xffbaddff);
            auto& slot = layer_fonts_[-32];
            if (!slot && font_data_size_)
                if (auto* rw = SDL_RWFromConstMem(font_data_,int(font_data_size_)))
                    slot = TTF_OpenFontRW(rw,1,32);
            auto* font = static_cast<TTF_Font*>(slot ? slot : font_);
            const size_t start = backlog_.size()>7 ? backlog_.size()-7 : 0;
            std::string key = "maid:";
            for (size_t k=start;k<backlog_.size();++k) key += backlog_[k] + '\x1f';
            if (key != backlog_tex_key_) {
                for (auto& lt : backlog_texs_) SDL_DestroyTexture((SDL_Texture*)lt.tex);
                backlog_texs_.clear();
                auto label = [&](const std::string& str,SDL_Color color) {
                    LineTex lt{};
                    if (!str.empty()) {
                        if (auto* sf=TTF_RenderUTF8_Blended(font,str.c_str(),color)) {
                            lt.tex=SDL_CreateTextureFromSurface(ren,sf);
                            lt.w=sf->w; lt.h=sf->h;
                            SDL_FreeSurface(sf);
                        }
                    }
                    backlog_texs_.push_back(lt);
                };
                for (size_t k=start;k<backlog_.size();++k) {
                    std::string body=backlog_[k], name;
                    auto end=body.find("\u3011");
                    if (body.rfind("\u3010",0)==0 && end!=std::string::npos && end>=3) {
                        name=body.substr(3,end-3);
                        body.erase(0,end+3);
                    }
                    label(name,{166,51,98,255});
                    auto lines=wrap_text_px(font,body,1130,nullptr);
                    std::string rest;
                    for(size_t j=1;j<lines.size();++j) rest+=lines[j];
                    label(lines.empty() ? body : lines[0],{65,45,63,255});
                    label(rest,{65,45,63,255});
                }
                label("ZL  \u4e0a\u7ffb      ZR  \u4e0b\u7ffb      B  \u8fd4\u56de",{101,53,82,255});
                label("# " + std::to_string(backlog_.size()),{125,58,91,255});
                backlog_tex_key_=key;
            }
            auto draw = [&](size_t i,int x,int cy,int width,bool center=false){
                auto& lt=backlog_texs_[i];
                if (!lt.tex) return;
                int w=std::min(width,int(lt.w));
                copy_text((SDL_Texture*)lt.tex,{x+(center?(width-w)/2:0),cy-int(lt.h)/2,w,int(lt.h)});
            };
            size_t i=0;
            for(size_t k=start;k<backlog_.size();++k,i+=3){
                int y=112+int(k-start)*124;
                // Original idle row is fully transparent. Use a rounded wash for contrast.
                const uint32_t fill = k+1==backlog_.size() ? 0xfffcf8ef : 0xfff9fbb8;
                scene_rect(ren,{246,y+12,1428,86},fill);
                constexpr int inset[] = {9,6,5,4,3,2,2,1,1,0,0,0};
                for (int d=0;d<12;++d) {
                    const int dx=inset[d];
                    scene_rect(ren,{246+dx,y+d,1428-2*dx,1},fill);
                    scene_rect(ren,{246+dx,y+109-d,1428-2*dx,1},fill);
                }
                scene_rect(ren,{462,y+22,2,66},0xd783ab99);
                draw(i,264,y+55,180,true);
                draw(i+1,496,y+(backlog_texs_[i+2].tex?33:55),1144);
                draw(i+2,496,y+77,1144);
            }
            draw(i,460,1015,1000,true);
            draw(i+1,1530,1015,144,true);
            return;
        }
#endif
        scene_rect(ren, {0, 0, width_, height_}, 200);
        size_t start = backlog_.size() > 20 ? backlog_.size() - 20 : 0;
        std::string bkey = std::to_string(width_) + ":";
        for (size_t k = start; k < backlog_.size(); ++k) { bkey += backlog_[k]; bkey += char(0x1f); }
        if (bkey != backlog_tex_key_) {
            for (auto& lt : backlog_texs_)
                if (lt.tex) SDL_DestroyTexture((SDL_Texture*)lt.tex);
            backlog_texs_.clear();
            SDL_Color white { 230, 230, 230, 255 };
            for (size_t k = start; k < backlog_.size(); ++k) {
                for (auto& ln : wrap_text(backlog_[k], 46)) {
                    SDL_Surface* sf = TTF_RenderUTF8_Blended((TTF_Font*)font_, ln.c_str(), white);
                    if (!sf) continue;
                    LineTex lt;
                    lt.tex = SDL_CreateTextureFromSurface(ren, sf);
                    lt.w = sf->w; lt.h = sf->h;
                    SDL_FreeSurface(sf);
                    if (lt.tex) backlog_texs_.push_back(lt);
                }
            }
            backlog_tex_key_ = bkey;
        }
        int y = 40;
        size_t first = backlog_texs_.size();
        int space = height_ - 80;
        while (first && space >= backlog_texs_[first-1].h + 6) {
            space -= backlog_texs_[--first].h + 6;
        }
        for (size_t i = first; i < backlog_texs_.size(); ++i) {
            auto& lt = backlog_texs_[i];
            if (y >= height_ - 40) break;
            SDL_Rect dst { 60, y, lt.w, lt.h };
            copy_text((SDL_Texture*)lt.tex, dst);
            y += lt.h + 6;
        }
        text_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - t_text0).count());
        return;
    }
    update_reveal();
    // fill38: 游戏自带消息窗优先。卷内存在 cgsys/main/tip_meswindow*.png（渐变/圆角
    // 窗口）与 tip_namewindow*；对应层可见时只画文字，不再画我方纯色 fallback 框。
    // 文字位置取窗口的 TX（text space）层坐标；找不到时退回原有固定框。
    const Layer* mw = nullptr;
    const Layer* mtx = nullptr;
    const Layer* nw = nullptr;
    const Layer* ntx = nullptr;
#ifdef YNX_MAID_READABLE
    bool voice_visible = false;
#endif
    for (const auto& kv : layers_) {
        const Layer& l = kv.second;
        if (!l.visible || !l.bt_alive || l.file.empty()) continue;
        std::string f = l.file;
        for (auto& c : f) if (c == '/') c = '\\';
        #ifdef YNX_MAID_READABLE
        if (l.alpha > 0 && f.find("btn_voice_na") == std::string::npos && f.find("btn_voice_") != std::string::npos) voice_visible = true;
#endif
        if (f.find("tip_meswindow_txspace") != std::string::npos) mtx = &l;
        else if (f.find("tip_meswindow") != std::string::npos &&
                 f.find("_back") == std::string::npos) mw = &l;
        else if (f.find("tip_namewindow_txspace") != std::string::npos) ntx = &l;
        else if (f.find("tip_namewindow") != std::string::npos &&
                 f.find("_back") == std::string::npos) nw = &l;
    }
    const bool game_win = (mw != nullptr || mtx != nullptr);
#ifdef YNX_MAID_READABLE
    // A hidden native message layer means the script intentionally hid the
    // dialogue (e.g. quick-save prompt). Never substitute a generic overlay.
    if (!game_win) return;
#endif
    int box_y = height_ - 170;
    int bx = 40, by = box_y, bw = width_ - 80, bh = 150;
    int nx = 76, ny = box_y - 46;
    int line_h = 0;   // fill40/T63: game_win 行距 30（原版参考帧）
    if (game_win) {
        if (mtx) {
            // fill40/T63: tip_meswindow_txspace = 832×80。文字区 = (x+10, y, 812, 80)，
            // 按像素宽换行并裁剪到该区——文字永不进入右侧工具栏。
            bx = int(mtx->x) + 10;
            by = int(mtx->y);
            bw = 812;
            bh = 80;
        } else {
            bx = int(mw->x) + 190;
            by = int(mw->y) + 14;
            bw = width_ - bx - 30;
            if (bw < 320) bw = 320;
            bh = 96;
        }
        line_h = 30;
        if (ntx)      { nx = int(ntx->x) + 10; ny = int(ntx->y); }
        else if (nw)  { nx = int(nw->x) + 12; ny = int(nw->y) + 6; }
#ifdef YNX_MAID_READABLE
        if (width_ == 1920 && height_ == 1080) {
            bx = 371;
            bw = 1790 - bx;
            by = (!cur_speaker_.empty() || voice_visible) ? 900 : 875;
            bh = 1074 - by;
            line_h = 52;
        }
#endif
    }
    if (!text_visible_ || cur_text_.empty()) {
        text_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - t_text0).count());
        return;
    }
    // 名字框（@127=_CHR; 空=无名字）
    if (!cur_speaker_.empty()) {
#ifndef YNX_MAID_READABLE
        if (!game_win) {
            scene_rect(ren, {60, box_y - 52, 260, 46}, 0x141828DC);
        }
#endif
        if (cur_speaker_ != name_tex_key_) {
            if (name_tex_) { SDL_DestroyTexture((SDL_Texture*)name_tex_); name_tex_ = nullptr; }
            SDL_Color gold { 240, 220, 170, 255 };
#ifdef YNX_MAID_READABLE
            gold = game_text_color();
#endif
            SDL_Surface* sf = TTF_RenderUTF8_Blended((TTF_Font*)font_, cur_speaker_.c_str(), gold);
            if (sf) {
                name_tex_ = SDL_CreateTextureFromSurface(ren, sf);
                if (name_tex_) {
                    SDL_SetTextureBlendMode((SDL_Texture*)name_tex_, SDL_BLENDMODE_BLEND);
                    name_tex_w_ = sf->w; name_tex_h_ = sf->h;
                }
                SDL_FreeSurface(sf);
            }
            name_tex_key_ = cur_speaker_;
        }
        if (name_tex_) {
            int dy = ntx ? (44 - name_tex_h_) / 2 : 0;   // fill40: 名字也垂直居中
            if (dy < 0) dy = 0;
#ifdef YNX_MAID_READABLE
            if (game_win && width_ == 1920) { nx = 510; ny = 854; }
#endif
            SDL_Rect dst { nx, ny + dy, name_tex_w_, name_tex_h_ };
            copy_text((SDL_Texture*)name_tex_, dst);
        }
    }
    // 正文框（仅 fallback 时画）
#ifndef YNX_MAID_READABLE
    if (!game_win) {
        const SrcRect box { bx, by, bw, bh };
        scene_rect(ren, box, 0x080A12D7);
        scene_rect(ren, box, 0x788CBEFF, true);
    }
#endif
    // Lay out the full page for vertical centering. Rasterize and cache each
    // line when it becomes visible, and clip the last line for the typewriter.
    const int wrap_width = game_win ? bw + (by == 900 ? 4096 : 0) : 0;
    const int line_dx = game_win ? 0 : 24;
    const bool new_layout = wrap_width != line_wrap_width_ || cur_text_ != line_tex_key_;
    using Clock = std::chrono::steady_clock;
    static const bool log_text = std::getenv("YURIS_VM_TASK_TIMES") != nullptr;
    Clock::duration layout_time{}, raster_time{}, upload_time{};
    WrapMeasurements measurements;
    size_t raster_lines = 0;
    auto* font = static_cast<TTF_Font*>(font_);
#ifdef YNX_MAID_READABLE
    if (game_win && width_ == 1920 && height_ == 1080) {
        auto& slot = layer_fonts_[-42];
        if (!slot && font_data_size_) {
            if (auto* rw = SDL_RWFromConstMem(font_data_, int(font_data_size_)))
                slot = TTF_OpenFontRW(rw, 1, 42);
        }
        if (slot) {
            font = static_cast<TTF_Font*>(slot);
            if (new_layout) TTF_SetFontSize(font, 42);
        }
    }
#endif
    if (new_layout) {
        const auto start = log_text ? Clock::now() : Clock::time_point{};
        for (const auto& line : dialogue_lines_)
            if (line.raster.tex) SDL_DestroyTexture((SDL_Texture*)line.raster.tex);
        dialogue_lines_.clear();
        auto lines = game_win ? wrap_text_px(font, cur_text_, bw, log_text ? &measurements : nullptr)
                              : wrap_text(cur_text_, 40);
#ifdef YNX_MAID_READABLE
        if (font != font_) {
            // Only a third row reaches the page indicator at x=1508.
            if (lines.size() >= 3 || (by == 900 && lines.size() >= 2)) {
                bw = 1492 - bx;
                lines = wrap_text_px(font, cur_text_, bw, nullptr);
            }
            for (int px = 40; int(lines.size()) * (TTF_FontHeight(font) + 2) > bh && px >= 16; px -= 2) {
                if (TTF_SetFontSize(font, px) != 0) break;
                lines = wrap_text_px(font, cur_text_, bw, nullptr);
            }
        }
#endif
        dialogue_lines_.reserve(lines.size());
        for (auto& text : lines) {
            DialogueLine line;
            line.chars = utf8_count(text);
            line.text = std::move(text);
            dialogue_lines_.push_back(std::move(line));
        }
        line_tex_key_ = cur_text_;
        line_wrap_width_ = wrap_width;
        if (log_text) layout_time = Clock::now() - start;
    }
    // 垂直排布：原版文本块在 80px 内居中（单行距顶≈31px），不再贴顶。
    int lh = line_h;
#ifdef YNX_MAID_READABLE
    if (font != font_ && !dialogue_lines_.empty())
        lh = std::min(lh, bh / int(dialogue_lines_.size()));
#endif
    int y = by + 14;
    if (game_win) {
        if (lh <= 0) lh = 30;
        int total = int(dialogue_lines_.size()) * lh;
        y = by + (bh - total) / 2;
#ifdef YNX_MAID_READABLE
        // Center silent text as a block, independent of the reveal count.
        if (font != font_) {
            const int panel_center = (854 + 1074) / 2;
            y = voice_visible ? by : std::max(by, panel_center - total / 2);
        }
#endif
        if (y < by) y = by;
    }
#ifdef YNX_MAID_READABLE
    if (game_win && width_ == 1920 && height_ == 1080) {
        // Keep the original wrap budget. Slide long lines left of the preferred
        // anchor and reserve the gauge on the right. Use full raster width,
        // independent of the number of characters currently revealed.
        bx = 221;
        bw = 1419;
    }
#endif
    SDL_Rect area { bx, by, bw, bh };
    if (game_win) SDL_RenderSetClipRect(ren, &area);
    size_t left = revealed_;
    for (auto& line : dialogue_lines_) {
        if (left == 0) break;
        LineTex& lt = line.raster;
        if (!line.raster_attempted) {
            line.raster_attempted = true;
            const SDL_Color col = game_win ? game_text_color() : SDL_Color{235, 235, 240, 255};
            const auto raster_start = log_text ? Clock::now() : Clock::time_point{};
            SDL_Surface* sf = TTF_RenderUTF8_Blended(font, line.text.c_str(), col);
            const auto raster_end = log_text ? Clock::now() : Clock::time_point{};
            if (log_text) {
                raster_time += raster_end - raster_start;
                ++raster_lines;
            }
            if (sf) {
                lt.tex = SDL_CreateTextureFromSurface(ren, sf);
                if (log_text) upload_time += Clock::now() - raster_end;
                lt.w = sf->w;
                lt.h = sf->h;
                SDL_FreeSurface(sf);
            }
        }
        if (!lt.tex) continue;
#ifdef YNX_MAID_READABLE
        if (game_win && width_ == 1920 && height_ == 1080) {
            bx = dialogue_lines_.size() == 1
                ? std::clamp(1640 - int(lt.w), 221, 522) : 221;
            bw = 1640 - bx;
        }
#endif
        if (left >= line.chars) {
            SDL_Rect dst { bx + line_dx, y, lt.w, lt.h };
            copy_text((SDL_Texture*)lt.tex, dst, game_win ? &area : nullptr);
            left -= line.chars;
        } else {
            if (line.clipped_chars != left) {
                const std::string pre = utf8_prefix(line.text, left);
                line.clip_width = 0;
                TTF_SizeUTF8(font, pre.c_str(), &line.clip_width, nullptr);
                line.clipped_chars = left;
            }
            const int pw = std::min(line.clip_width, bw);
            SDL_Rect clip { bx + line_dx, y, pw, lh > 0 ? lh : lt.h };
            SDL_RenderSetClipRect(ren, &clip);
            SDL_Rect dst { bx + line_dx, y, lt.w, lt.h };
            copy_text((SDL_Texture*)lt.tex, dst, &clip);
            if (game_win) SDL_RenderSetClipRect(ren, &area);
            else SDL_RenderSetClipRect(ren, nullptr);
            left = 0;
        }
        y += lh > 0 ? lh : (lt.h + 4);
        if (y > by + bh) break;
    }
    if (game_win) SDL_RenderSetClipRect(ren, nullptr);
    if (log_text && (new_layout || raster_lines)) {
        using Milliseconds = std::chrono::duration<double, std::milli>;
        std::cerr << "[text-build] frame=" << frames_ << " lines=" << dialogue_lines_.size()
                  << " layout_ms=" << Milliseconds(layout_time).count()
                  << " raster_ms=" << Milliseconds(raster_time).count()
                  << " upload_ms=" << Milliseconds(upload_time).count()
                  << " measured_runs=" << measurements.runs << " measured_widths=" << measurements.widths
                  << " raster_lines=" << raster_lines << '\n';
    }
    text_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - t_text0).count());
}

} // namespace ynx::gfx
