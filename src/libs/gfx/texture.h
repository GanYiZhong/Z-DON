#pragma once

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../gfx.h" // IWYU pragma: keep
#include "../math/animation.h"
#include "../skin_config.h"
#include "../texture_lazy.h"
#include "color_utils.h"

namespace fs = std::filesystem;

enum class Mirror : uint8_t {
    NONE,
    HORIZONTAL,
    VERTICAL
};

inline Mirror mirror_from_string(const std::string& s) {
    if (s == "horizontal") {
        return Mirror::HORIZONTAL;
    }
    if (s == "vertical") {
        return Mirror::VERTICAL;
    }
    return Mirror::NONE;
}

struct DrawTextureParams {
    Color color = Color::WHITE;
    int frame = 0;
    float scale = 1.0f;
    bool center = false;
    Mirror mirror = Mirror::NONE;
    float x = 0, y = 0, x2 = 0, y2 = 0;
    Vec2 origin = {0, 0};
    float rotation = 0;
    double fade = 1.1f;
    int index = 0;
    std::optional<Rect> src = std::nullopt;
    std::optional<int> blend = std::nullopt;
};

struct SkinInfo {
    float x;
    float y;
    int font_size;
    float width;
    float height;
    std::map<std::string, std::string> text;
    float outline = -1.0f;

    // Where this entry came from, so the debug menu can write edits back.
    std::filesystem::path json_path;
    float json_scale = 1.0f;

    SkinInfo(float x = 0, float y = 0, int font_size = 0, float width = 0, float height = 0,
             const std::map<std::string, std::string>& text = {}, float outline = -1.0f)
        : x(x), y(y), font_size(font_size), width(width), height(height), text(text), outline(outline) {}
};

struct Chara3DConfig {
    float scale = 650.0f;
    float rot_x = 181.25f;
    float rot_y = 27.5f;
    float rot_z = 0.0f;
    float game_puchi_scale = 1.0f; // puchi size and offset in the game lanes
};

struct TextureObject {
    std::string name;
    int width;
    int height;
    std::vector<int> x;
    std::vector<int> y;
    std::vector<int> x2;
    std::vector<int> y2;
    std::optional<std::vector<Rect>> crop_data;
    // Z-DON (trim_crop_atlas, texture.cpp): crop frames packed without their empty margins. Per frame the part of
    // the crop kept (ox, oy from the crop's corner, w x h; w == 0: the frame is empty) and where it sits in the
    // packed texture (px, py). draw_texture draws only that part, where the whole crop would have drawn it.
    struct CropTrim {
        float ox = 0, oy = 0, w = 0, h = 0, px = 0, py = 0;
    };
    std::optional<std::vector<CropTrim>> crop_trim;

    // Where x/y/x2/y2 came from, so the debug menu can write edits back.
    std::filesystem::path json_path;
    std::string json_key;
    float json_scale = 1.0f;

    float opaque_right = 0.0f;
    // Z-DON texture density (screen.texture_density): the image's pixels per unit of width / height /
    // x / y / x2 / y2, which are logical. Only the source rect is scaled by it (crop_data is in image pixels).
    int density = 1;
    TextureObject(const std::string& name, int width, int height)
        : name(name), width(width), height(height), x{0}, y{0}, x2{width}, y2{height} {}
    virtual ~TextureObject() = default;

    float scissor_right() const {
        if (opaque_right > 0.0f) {
            return opaque_right;
        }
        return x2.empty() ? 0.0f : static_cast<float>(x2[0]);
    }

    // The frame's GL texture, uploaded first if it still waits for its first use (texture_lazy.h):
    // everything that hands the texture to GL goes through here.
    const Texture* frame_texture(int frame) const {
        const Texture* t = frame_texture_raw(frame);
        if (t && t->id == 0) {
            texture_lazy::upload(t);
        }
        if (zdon_tex_use_stats && t) {
            zdon_tex_used().insert(t);
        }
        return t;
    }

    // Z-DON dev stat (ZDON_TEX_USE_STATS=1): the textures handed to GL since the screen loaded; the unload logs
    // the uploaded ones that never were (TextureWrapper::unload_textures)
    static inline const bool zdon_tex_use_stats = [] {
        const char* v = std::getenv("ZDON_TEX_USE_STATS");
        return v && *v == '1';
    }();
    static std::unordered_set<const Texture*>& zdon_tex_used() {
        static auto* s = new std::unordered_set<const Texture*>();
        return *s;
    }

    // The frame's texture as it is (id 0 while the upload is pending; width / height / format are set):
    // for bookkeeping that must not upload it.
    virtual const Texture* frame_texture_raw(int frame) const { return nullptr; }

    virtual int frame_count() const { return 1; }
};

struct SingleTexture : public TextureObject {
    std::shared_ptr<Texture> texture;

    SingleTexture(const std::string& name, std::shared_ptr<Texture> tex)
        : TextureObject(name, tex->width, tex->height), texture(std::move(tex)) {
        texture_lazy::set_wrap(texture.get(), texture_wrap::CLAMP);
    }

    const Texture* frame_texture_raw(int) const override { return texture.get(); }
};

struct FramedTexture : public TextureObject {
    std::vector<std::shared_ptr<Texture>> textures;

    FramedTexture(const std::string& name, std::vector<std::shared_ptr<Texture>> texs)
        : TextureObject(name, texs.empty() ? 0 : texs[0]->width, texs.empty() ? 0 : texs[0]->height),
          textures(std::move(texs)) {
        for (auto& tex : textures) {
            texture_lazy::set_wrap(tex.get(), texture_wrap::CLAMP);
        }
    }

    int frame_count() const override { return static_cast<int>(textures.size()); }

    const Texture* frame_texture_raw(int frame) const override {
        if (frame < 0 || frame >= static_cast<int>(textures.size())) {
            throw std::runtime_error("Frame " + std::to_string(frame) + " not available in framed texture " + name);
        }
        return textures[frame].get();
    }
};

// Writes obj's x/y/x2/y2 at index back into the texture.json it was loaded from.
bool save_texture_position(const TextureObject& obj, int index);

class OutlinedText;

struct DrawLogEntry {
    std::string name;
    Rect rect;
    TextureObject* tex_obj = nullptr;
    OutlinedText* text_obj = nullptr;
    int index = 0;
    float offset_x = 0.0f;
    float offset_y = 0.0f;
    float scale = 1.0f;
    bool center = false;
    Vec2 origin = {0, 0};
    float rotation = 0.0f;
    bool from_lua = false;
    std::string lua_source;
    int lua_line = 0;
    std::string lua_function;
    int lua_defined_line = 0;
};

// Z-DON: hash for string-keyed maps that are also searched with string_views / literals (no temporary
// std::string). Same hash values as std::hash<std::string>, so the maps iterate in the same order.
struct TexNameHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

inline bool debug_log_draws = false;
inline std::vector<DrawLogEntry> debug_draw_log;
inline std::vector<DrawLogEntry> debug_draw_log_prev;

class TextureWrapper {
private:
    // Z-DON: shared, because scripts keep what tex.get_animation returned. A script module lives as long as the
    // skin: one that kept an animation read freed memory from the next screen on.
    std::unordered_map<int, std::shared_ptr<BaseAnimation>> animations;
    uint64_t animations_generation = 0; // changes whenever `animations` does
    std::string animations_screen;      // the screen `animations` were loaded for (named in require_animation's error)
    std::vector<std::shared_ptr<BaseAnimation>> copied_animations;
    std::unordered_map<std::string, std::unordered_map<int, std::shared_ptr<BaseAnimation>>> screen_animations;
    fs::path graphics_path;
    fs::path parent_graphics_path;
    std::vector<fs::path> ancestor_graphics_paths;
    std::vector<float> ancestor_scales;
    std::unordered_set<std::string> loaded_subsets;
    std::unordered_map<std::string, int> tex_id_refcount;
    std::unordered_map<std::string, std::unordered_set<std::string>> subset_loaded_ids;
    // set while load_screen_textures runs: the screen's PNGs, decoded ahead of load_folder
    class ImagePrefetch* image_prefetch = nullptr;
    // set while load_screen_textures runs: the skin folders' listings, read once for the screen
    class DirIndex* dir_index = nullptr;
    // Z-DON: the screen load_screen_textures loaded last (texture_ondemand.h); empty after unload_textures
    std::string screen_loaded;
    // Z-DON: texture objects of the folders loaded ahead for on-demand use (load_screen_textures), and
    // where load_folder puts them while it makes them; dropped with unload_textures
    std::vector<std::shared_ptr<TextureObject>> ondemand_stash;
    std::vector<std::shared_ptr<TextureObject>>* stash = nullptr;
    // Z-DON: set while prewarm_tick loads a folder: only when all its images are at hand
    bool stash_ready_only = false;
    // Z-DON: game folders only another play mode draws (practice, AI battle, dan, tutorial), left out of this
    // screen's load (deferred_game_subsets); a lookup of one of their textures loads the folder then
    std::vector<std::pair<std::string, std::string>> deferred_folders; // (screen, subset)
    bool load_deferred(std::string_view name);
    // Z-DON: the images texture_lazy::evict_all freed for the textures this screen now holds
    void refill_evicted(class ImagePrefetch& prefetch, const std::vector<fs::path>& planned);

    bool read_screen_animations(const std::string& screen_name, rapidjson::Document& out);

public:
    std::unordered_map<std::string, std::shared_ptr<TextureObject>, TexNameHash, std::equal_to<>> textures;
    // Z-DON: get_texture / has_texture results for names that are not in `textures` themselves (a language
    // fallback or a miss), so a miss no longer builds the variant names and logs a warning on every call.
    // Emptied with lua_texture_lookup, and when the language changes.
    struct TextureFallback {
        std::shared_ptr<TextureObject> found; // nullptr: no variant exists
        bool warned = false;
    };
    std::unordered_map<std::string, TextureFallback, TexNameHash, std::equal_to<>> texture_fallbacks;
    std::string texture_fallbacks_lang;
    // SCO::LANGUAGE_VARIANTS: name -> its <name>_<lang> texture (nullptr: none), for names the C++ draws
    // without a language suffix. Cleared with texture_fallbacks.
    std::unordered_map<std::string, std::shared_ptr<TextureObject>, TexNameHash, std::equal_to<>> language_preferred;
    std::shared_ptr<TextureObject> preferred_variant(std::string_view name);
    // Lua tex.get_texture(path) results by the exact path string (nullptr = not found): skins call
    // it every frame. Emptied whenever `textures` changes, and when the language changes.
    std::unordered_map<std::string, std::shared_ptr<TextureObject>> lua_texture_lookup;
    std::string lua_texture_lookup_lang;
    // indexed by SC (read every frame, per note): set_skin_config / get_skin_config
    std::vector<std::optional<SkinInfo>> skin_info;
    std::unordered_map<std::string, SkinInfo> skin_config_by_name;
    std::unordered_map<SCO, bool> options;
    Chara3DConfig chara_3d_config;
    std::map<std::string, std::pair<float, float>, std::less<>> chara_positions;
    std::map<std::string, std::pair<float, float>, std::less<>> nameplate_positions;

    std::pair<float, float> chara_xy(std::string_view name, std::string_view fallback = "") const {
        return lookup_xy(chara_positions, name, fallback);
    }

    std::pair<float, float> nameplate_xy(std::string_view name, std::string_view fallback = "") const {
        return lookup_xy(nameplate_positions, name, fallback);
    }
    static std::pair<float, float> lookup_xy(const std::map<std::string, std::pair<float, float>, std::less<>>& m,
                                             std::string_view name, std::string_view fallback) {
        auto it = m.find(name);
        if (it == m.end()) {
            it = m.find(fallback);
        }
        return it == m.end() ? std::pair<float, float>{0.0f, 0.0f} : it->second;
    }
    fs::path font_path;
    int screen_width{1280};
    int screen_height{720};
    float screen_scale{1.0};
    // Z-DON: skin_config screen.texture_density (default 1). With d > 1 this skin's own PNGs and their
    // texture.json numbers are in physical pixels (d per logical unit); the frame renders at d x the screen
    // size (libs/density.h). skin_config and animation.json stay logical.
    int texture_density{1};
    // Z-DON: skin_config screen.font_base (e.g. "font.ttf"): the skin's language fonts (font_cn.ttf ...)
    // hold only the glyphs that differ from this base font, which supplies every other glyph
    std::string font_base;
    float draw_zoom = 0.0f; // target pixels per unit of the frame's camera; 0: not one that maps pixel for pixel
    float draw_offset_x = 0.0f;
    float draw_offset_y = 0.0f;

    TextureWrapper() = default;

    void init(const fs::path& skin_path);

    const SkinInfo* get_skin_config(SC key) const {
        const size_t k = static_cast<size_t>(key);
        return k < skin_info.size() && skin_info[k] ? &*skin_info[k] : nullptr;
    }
    // overwrite = false keeps a value already set (std::map::try_emplace)
    void set_skin_config(SC key, SkinInfo info, bool overwrite = true) {
        const size_t k = static_cast<size_t>(key);
        if (k >= skin_info.size()) {
            skin_info.resize(k + 1);
        }
        if (overwrite || !skin_info[k]) {
            skin_info[k] = std::move(info);
        }
    }

    // text_config label for `key` in exactly `language` (see font_manager.get_text_label)
    std::string skin_text(const std::string& key, const std::string& language, const std::string& fallback = "") const;

    fs::path skin_root() const { return graphics_path.parent_path(); }
    // Graphics dirs of the skin and all its ancestors, nearest first
    std::vector<fs::path> all_graphics_roots() const {
        std::vector<fs::path> r{graphics_path};
        r.insert(r.end(), ancestor_graphics_paths.begin(), ancestor_graphics_paths.end());
        return r;
    }

    fs::path resolve_skin_path(const fs::path& relative_path) const {
        if (relative_path.is_absolute()) {
            return {};
        }
        for (const auto& part : relative_path) {
            if (part == "..") {
                return {};
            }
        }
        fs::path child = skin_root() / relative_path;
        if (fs::exists(child)) {
            return child;
        }
        for (const fs::path& ancestor : ancestor_graphics_paths) {
            fs::path p = ancestor.parent_path() / relative_path;
            if (fs::exists(p)) {
                return p;
            }
        }
        return child;
    }

    void unload_textures();

    bool has_animation(const int id) const { return animations.contains(id); }
    uint64_t get_animations_generation() const { return animations_generation; }
    // valid until the screen's textures unload; share_animation's stays valid as long as it is held
    BaseAnimation* get_animation(const int id, bool is_copy = false) { return share_animation(id, is_copy).get(); }
    BaseAnimation* get_animation(const int id, const std::string& screen_name) {
        return share_animation(id, screen_name).get();
    }
    std::shared_ptr<BaseAnimation> share_animation(const int id, bool is_copy = false);
    std::shared_ptr<BaseAnimation> share_animation(const int id, const std::string& screen_name);

    template<class T>
    T* require_animation(int id, bool is_copy = false) {
        auto* animation = dynamic_cast<T*>(get_animation(id, is_copy));
        if (!animation) {
            throw std::runtime_error(
                std::format("Animation {} in screen {} has an unexpected type", id, animations_screen));
        }
        return animation;
    }

    // density > 1: a texture of this skin with density (texture_density); default_size_scale (< 0: scale) scales the
    // default x2 / y2 (the texture's own size)
    void read_tex_obj_data(const Value& tex_mapping, TextureObject* tex_obj, float scale = 1.0f, int density = 1,
                           float default_size_scale = -1.0f);

    void load_animations(const std::string& screen_name);

    void load_folder(const std::string& screen_name, const std::string& subset);
    // merge origin/master (upstream 4d3fa54a): upstream's name for loading several folders; Z-DON's load_folder
    // already decodes through ImagePrefetch / the texture packs, so each folder is loaded in turn
    void load_folders(const std::string& screen_name, const std::vector<std::string>& subsets) {
        for (const std::string& subset : subsets) {
            load_folder(screen_name, subset);
        }
    }

    void unload_folder(const std::string& screen_name, const std::string& subset);

    void load_screen_textures(const std::string& screen_name, std::span<const std::string> skip_subsets = {});

    // Z-DON predecode: the textures of the screen likely to come next, decoded from its texture pack on background
    // jobs (ZDON_PREDECODE=<jobs>, default 4, 0 = off; ZDON_PREDECODE_MB caps the images, default 512) while the
    // current screen idles. Its load takes the decoded images where it would decode the file (the file's size and
    // time checked against the load's own listing), uploads stay on the main thread; a load of any other screen
    // but those in `via` drops them. end_predecode frees what the screen did not need once it has started.
    // also: folders of Graphics/background the target loads from its start
    void start_predecode(const std::string& target, std::vector<std::string> via = {},
                         std::span<const std::string> also = {});
    void cancel_predecode(const std::string& target);
    // Z-DON: lists the target's folders and reads their texture.json on a job; its load uses that (within two minutes).
    // start_predecode does it too. backgrounds: as `also` there
    void list_ahead(const std::string& target, std::span<const std::string> backgrounds = {});
    static void drop_listings();
    void end_predecode();
    // once per frame after its present: for the game screen, uploads predecoded images ahead (ZDON_PREUPLOAD_MS of
    // the frame, default 1.0, 0 = off), a band of rows at a time like the warm-up (texture_lazy.h); its load
    // takes those textures instead of uploading the same pixels again
    void predecode_tick();
    // Z-DON: once per frame after its present: makes the texture objects of a retained screen (texture_retain.h) whose
    // predecode is done, a folder at a time (ZDON_PREWARM_MS of the frame, default 1.0, 0 = off), while the entry
    // screen shows; the screen's load then reuses them. A folder with an image not decoded yet is left to the load.
    void prewarm_tick();
    // ends it: the objects it made, held no longer than the caller does (evict: another screen loads)
    std::vector<std::shared_ptr<TextureObject>> drop_prewarm(bool evict);

    const std::string& loaded_screen() const { return screen_loaded; }
    bool has_folder(const std::string& screen_name, const std::string& subset) const {
        return loaded_subsets.contains(screen_name + "/" + fs::path(subset).filename().string());
    }

    TextureObject* get_texture(std::string_view name);

    std::shared_ptr<TextureObject> get_texture_shared(std::string_view name);
    std::vector<std::string> language_variants(std::string_view name) const;

    bool has_texture(std::string_view name);
    TextureFallback& texture_fallback(std::string_view name);

    void draw_texture(TextureObject* tex_obj, const DrawTextureParams& = {});
};

// Z-DON: the play mode (global_data.current_screen to be) that a start_predecode("game") from the screen
// showing leads to
std::string next_game_mode(const std::string& showing);

extern TextureWrapper tex;

extern TextureWrapper global_tex;
