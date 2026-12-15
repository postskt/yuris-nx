// gfx.hpp — SDL2 渲染层：窗口/图层合成/纹理池/异步加载
// Switch 移植缝: RenderBackend 接口预留 GLES2 后端（PC=SDL_Renderer，Switch 同接口换实现）。
// 图层语义来源: YU-RIS 官方手册 cg/cg.html（ID 字符串层级、A=0~256 不透明度、Z 优先度、
// 层级文件夹组、MODE 0=通常/1=加算/5=スクリーン 等 19 种混合模式）。
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

struct SDL_Surface;
struct SDL_Renderer;
struct SDL_RWops;
struct SDL_Texture;

namespace ynx::gfx {

// ---- 逻辑图层（VM CG 命令的镜像状态；与 SDL 对象解耦） ----
struct Layer {
    std::shared_ptr<SDL_Texture> image;
    std::shared_ptr<SDL_Surface> text_canvas;
    std::shared_ptr<SDL_Texture> text_image;
    bool text_dirty = false;
    bool authored_x = false;
    std::string id;
    std::string file;            // 关联资源 VFS 路径（空 = 占位层）
    // fill18/T41: BT 按钮层存活标记——原版按"活槽位表"绘制按钮; 槽位被
    // es.BT.POP.NO.SET 压实删除后即不再绘制（脚本不逐层 E=0）。shell 在
    // VARACT[POP] 后重扫 1216 槽位名并更新此位。
    bool bt_alive = true;
    // fill18/T41: CGACT COPY2 裁切源矩形（宽高<=0 = 整图）
    bool has_crop = false;
    bool cleared = false;
    int64_t cx = 0, cy = 0, cw = 0, ch = 0;
    int64_t x = 0, y = 0;
    int64_t z = 0;
    int8_t x_fraction = 0, y_fraction = 0;
    int64_t scale_x = 10000, scale_y = 10000;
    int64_t alpha = 256;         // 手册: 0~256
    bool visible = false;        // E
    int64_t mode = 0;            // 混合模式 0~18
    int64_t sx = 0, sy = 0;      // 层级文件夹尺寸（mask 用）
};

// 源矩形（fill18/T41: CGACT COPY2 的裁切拷贝；空/宽高<=0 = 整图）
struct WipeRule { int w = 0, h = 0; std::vector<uint8_t> luma; };

struct SrcRect { int x = 0, y = 0, w = 0, h = 0; };
enum class EntryReveal { None, Gameplay, ResumeGameplay, Save, Load };

// 渲染后端接口（PC=SDL2；Switch=GLES2 同接口换实现）
class RenderBackend {
public:
    virtual ~RenderBackend() = default;
    virtual bool init(int w, int h, const char* title) = 0;
    virtual bool load_texture(const std::string& key, const uint8_t* png, size_t n,
                              int& w, int& h) = 0;               // PNG/JPG 解码
    virtual void draw(const std::string& tex_key, double x, double y,
                      int alpha255, int blend_mode, const SrcRect& src,
                      int64_t scale_x, int64_t scale_y) = 0;  // 单层绘制
    virtual void begin_frame() = 0;
    virtual void end_frame() = 0;
    virtual void shutdown() = 0;
    virtual void* native_renderer() = 0;   // PC=SDL_Renderer*（Switch GLES2=返回 nullptr）
};

class SdlBackend : public RenderBackend {
public:
    ~SdlBackend() override;
    bool init(int w, int h, const char* title) override;
    bool load_texture(const std::string& key, const uint8_t* png, size_t n,
                      int& w, int& h) override;
    void draw(const std::string& tex_key, double x, double y,
              int alpha255, int blend_mode, const SrcRect& src,
              int64_t scale_x, int64_t scale_y) override;
    void begin_frame() override;
    void end_frame() override;
    void shutdown() override;
    void* native_renderer() override;
    void draw_image(SDL_Texture*, const std::string& base_key, double x, double y,
                    int alpha, const SrcRect& crop, int64_t scale_x, int64_t scale_y);
    bool upload_texture(const std::string& key, SDL_Surface* surface, int& w, int& h,
                        const bool* prepared_cut_overlay = nullptr, WipeRule rule = {});
    const WipeRule* wipe_rule(const std::string& key) const;
    bool is_cut_overlay(const std::string& key) const;
private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// ---- 合成器：图层状态表 + 纹理池 + 异步加载队列 ----
class Renderer {
public:
    Renderer();
    ~Renderer();
    bool init(int w, int h, const char* title);
    void shutdown();

    // VM CG 命令驱动：设置/更新逻辑图层（CG[ID=... FILE=... A=...] 语义）
    void set_layer(const Layer& l);
    std::vector<uint8_t> capture_thumbnail();
    void set_layer_image(const std::string& id, const std::vector<uint8_t>& image);
    void paint_layer_text(const std::string& id, const std::string& text, int x, int y,
                          int size, uint32_t rgb, bool bold, int outline);
    void clear_layer_text(const std::string& id);
    void remove_layer(const std::string& id);
    const Layer* find_layer(const std::string& id) const;
    Layer* find_layer(const std::string& id);
    const std::map<std::string, Layer>& layers() const { return layers_; }   // fill17 取证
    // fill40/A6: 层集合版本（仅新增/删除时递增；属性更新不变）——TIP 层 id 缓存用
    uint64_t layers_version() const { return layers_version_; }
    // fill18/T41: 按钮槽位存活标记（dead-slot 层不绘制）；shell 在槽位表变化后调用
    void set_layer_bt_alive(const std::string& id, bool alive) {
        auto it = layers_.find(id);
        if (it != layers_.end()) it->second.bt_alive = alive;
    }

    void request_texture(const std::string& key, std::vector<uint8_t> png_bytes);
    bool texture_ready(const std::string& key) const;
    bool texture_pending(const std::string& key) const;
    bool can_prepare_textures() const { return load_queue_.size() + bool(background_decode_) < 6; }

    // ---- 文本（填充#4）: SDL_ttf; 缺字回退链记 frozen-spec §8 ----
    // 字体回退链: 游戏自带 TTF → C:\Windows\Fonts\msgothic.ttc → meiryo.ttc（首个可开者）
    bool init_text(const char* font_path, int px);
    // 当前文本框内容（on_text → shell 中转; speaker 空=无名字框）
    // fill14: speed>0 时按原版逐字速度（speed*100/256 ms/字符, 74:1213）做打字机揭示
    void set_text(const std::string& speaker, const std::string& text, int64_t speed = 0);
    void set_text_visible(bool v) { text_visible_ = v; }
    bool has_speaker() const { return !cur_speaker_.empty(); }   // fill38: 名字窗按需显示
    int64_t text_speed() const { return text_speed_; }
    size_t text_revealed() const { return revealed_; }   // 已显示码点数（验收证据）
    bool dialogue_revealed() const { return text_visible_ && revealed_ >= text_chars_; }
    // backlog 覆盖层（滚轮/键盘呼出）
    void set_backlog(const std::vector<std::string>& lines) { backlog_ = lines; }
    void set_backlog_open(bool v) { backlog_open_ = v; }

    // 每帧: 消费加载队列 → 按 Z 排序绘制可见层 → 文本框 → 翻转
    // 返回: 本帧实际绘制层数
    int present();
    void set_controller_focus(SrcRect bounds) { controller_focus_ = bounds; }
    void set_gameplay_ui_visible(bool visible) { gameplay_ui_visible_ = visible; }
    void begin_scene_reveal(EntryReveal screen);
    void set_scene_wipe(const std::string& rule_layer, int old_coverage, int precision, bool reversed);
    void prepare_stand_exit(const std::string& id, uint32_t duration);
    void set_background_fade_sample(const std::string& id, int alpha, uint32_t elapsed, uint32_t duration,
                                    const std::array<int64_t, 4>& pose = {});
    bool opening_art_pending() const { return opening_art_pending_; }
    // fill17: 无人值守截图（SDL_RenderReadPixels + IMG_SavePNG；在 Present 前读回缓冲）
    void request_screenshot(const std::string& path) { shot_path_ = path; }

    // 水位
    uint64_t texture_bytes() const { return texture_bytes_; }
    uint64_t frames() const { return frames_; }
    double fps() const { return fps_; }
    // fill39: 性能仪表（present/纹理解码/文本重建累计 ns；shell 每 300 帧读差值）
    uint64_t present_ns() const { return present_ns_; }
    uint64_t tex_ns() const { return tex_ns_; }
    uint64_t text_ns() const { return text_ns_; }

private:
    struct Queued { std::string key; std::vector<uint8_t> bytes; };
    struct BackgroundDecode;
    std::unique_ptr<SdlBackend> backend_;
    std::unique_ptr<BackgroundDecode> background_decode_;
    std::map<std::string, Layer> layers_;
    uint64_t layers_version_ = 0;   // fill40/A6: 层集合版本（insert/erase 时 ++）
    std::deque<Queued> load_queue_;
    std::set<std::string> pending_texture_keys_;
    std::map<std::string, bool> ready_;          // key → 纹理已就绪
    uint64_t texture_bytes_ = 0;
    std::string shot_path_;   // fill17: 待截图路径（present 内消费）
    uint64_t frames_ = 0;
    double fps_ = 0;
    uint32_t fps_t0_ = 0;
    uint32_t fps_frames_ = 0;
    bool inited_ = false;
    int width_ = 0, height_ = 0;
    SrcRect controller_focus_;
    bool gameplay_ui_visible_ = true;
    EntryReveal scene_reveal_ = EntryReveal::None;
    int scene_reveal_ms_ = 0;
    bool scene_reveal_ready_ = false;
    bool opening_art_pending_ = false;
    uint32_t scene_reveal_tick_ = 0;
    uint32_t scene_reveal_start_ = 0;
    uint32_t scene_artwork_ready_at_ = 0;
    struct OpeningBackground {
        std::string id;
        std::string file;
        std::array<int64_t, 6> pose{};
    } opening_background_;
    int scene_menu_stable_frames_ = 0;
    size_t scene_menu_layout_ = 0;
    struct SceneLayerDraw {
        const std::string* key;
        double x, y;
        int alpha, mode;
        SrcRect crop;
        int64_t scale_x, scale_y;
        bool dialogue;
        std::shared_ptr<SDL_Texture> image;
    };
    struct SceneOverlayDraw {
        enum class Kind { Copy, Fill, Outline };
        Kind kind;
        SrcRect rect;
        SrcRect clip{};
        SDL_Texture* texture = nullptr;
        uint32_t rgba = 0;
        bool clipped = false;
    };
    std::vector<SceneLayerDraw> previous_layers_;
    std::vector<SceneOverlayDraw> previous_overlays_;
    bool record_scene_ = false;
    SDL_Texture* composite_target_ = nullptr;
    SDL_Texture* thumbnail_target_ = nullptr;
    bool composite_target_attempted_ = false;
    void update_scene_reveal(const std::vector<const Layer*>& visible);
    void remember_overlay(const SceneOverlayDraw& draw);
    void scene_rect(SDL_Renderer* renderer, const SrcRect& rect, uint32_t rgba, bool outline = false);
    void draw_previous_scene(SDL_Renderer* renderer, bool art_only = false);
    std::string cut_scene_file_;
    uint64_t cut_stage_frame_ = 0;
    uint64_t text_sequence_ = 0, cut_text_sequence_ = 0;
    bool cut_staged_ = false;
    std::vector<SceneLayerDraw> cut_previous_layers_;
    struct StandFade {
        uint32_t requested_at = 0, duration = 0, tick = 0, elapsed = 0;
        Layer outgoing;
        std::vector<std::string> visible_at_request;
        std::vector<std::pair<std::string, std::string>> incoming;
    } stand_fade_;
    bool transition_dialogue_held_ = false;
    uint64_t transition_dialogue_sequence_ = 0;
    struct BackgroundDialogue {
        bool active = false, authored_fade = false, scene_complete = false;
        uint32_t completed_at = 0;
        uint64_t previous_line = 0;
    } background_dialogue_;
    struct BackgroundFadeSample {
        std::string id, file;
        Layer stage;
        uint32_t elapsed = 0, duration = 0, presented_at = 0;
        uint32_t started_at = 0;
        bool has_start = false;
        uint64_t frame = 0;
        int alpha = 0, last_drawn_alpha = 0;
    } background_fade_;
    int update_stand_fade(std::vector<const Layer*>& visible);
    std::string wipe_rule_key_;
    int wipe_coverage_ = 0, wipe_precision_ = 0;
    uint64_t wipe_frame_ = 0;
    bool wipe_reversed_ = false, wipe_alpha_dirty_ = true;
    SDL_Texture* wipe_alpha_ = nullptr;
    int wipe_alpha_w_ = 0, wipe_alpha_h_ = 0;
    bool prepare_wipe_alpha(SDL_Renderer*, int width, int height);
    void warm_cut_wipe();
    bool draw_cut_wipe(SDL_Renderer*);
    void draw_scene_art(const std::vector<SceneLayerDraw>& layers);
    bool begin_composite_target(SDL_Renderer* renderer);
    // 文本（填充#4）
    void* font_ = nullptr;                       // TTF_Font*（void* 避免 hpp 依赖 SDL_ttf）
    std::string font_path_;
    std::map<int, void*> layer_fonts_;
    std::map<std::tuple<std::string, int, uint32_t, bool, int>, std::shared_ptr<SDL_Surface>> layer_glyphs_;
    void* font_data_ = nullptr;
    size_t font_data_size_ = 0;
    SDL_RWops* font_stream_ = nullptr;
    bool text_initialized_ = false;
    void close_text_font();
    // fill21: 文本框/名字框纹理缓存（原每帧 TTF_RenderUTF8+CreateTexture，打字机期间几乎每帧重建）
    void* text_tex_ = nullptr; int text_tex_w_ = 0, text_tex_h_ = 0;
    void* name_tex_ = nullptr; int name_tex_w_ = 0, name_tex_h_ = 0;
    std::string text_tex_key_, name_tex_key_;
    // fill39: 打字机按“整文一行一纹理”缓存；揭示时只 clip 最后一行，绝不逐帧重建。
    struct LineTex { void* tex = nullptr; int w = 0, h = 0; };
    struct DialogueLine {
        std::string text;
        size_t chars = 0;
        LineTex raster;
        bool raster_attempted = false;
        size_t clipped_chars = 0;
        int clip_width = 0;
    };
    std::vector<DialogueLine> dialogue_lines_;
    std::string line_tex_key_;
    int line_wrap_width_ = 0;
    // fill39: backlog 20 行同样缓存（内容/尺寸变化才重建）
    std::vector<LineTex> backlog_texs_;
    std::string backlog_tex_key_;
    // fill39: 仪表累计
    uint64_t present_ns_ = 0, tex_ns_ = 0, text_ns_ = 0;
    std::set<std::string> slow_tex_logged_;
    void free_line_texs();
    std::string cur_speaker_, cur_text_, cur_text_shown_;
    bool text_visible_ = false;
    bool backlog_open_ = false;
    std::vector<std::string> backlog_;
    // fill14: 打字机揭示状态（speed*100/256 ms/字符；0=即时）
    int64_t text_speed_ = 0;
    uint32_t text_t0_ = 0;
    size_t text_chars_ = 0;                      // 当前文本码点数
    size_t revealed_ = 0;                        // 已显示码点数
    void update_reveal();                        // 由 present 每帧推进
    void draw_text_box();                        // present 末尾调用（impl 在 gfx.cpp）
};

} // namespace ynx::gfx
