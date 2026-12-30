#pragma once

#include "../../libs/gfx/text.h"

class SongNum {
private:
    std::unique_ptr<OutlinedText> text;

public:
    float width = 0.0f;
    float height = 0.0f;
    SongNum() = default;
    SongNum(int song_num, float outline_override = -1.0f);
    // `config_key`: the name of the text_config / skin_config entry, for its label
    SongNum(int value, SC key, const std::string& config_key);

    void draw(float x, float y, float fade);
};

class SongInfo {
private:
    std::string song_name;
    int genre = 0;
    FadeAnimation* fade = nullptr;
    double start_ms = -1.0; // Z-DON: the first update's clock (the AI stage's own title / counter cycle)
    double now_ms = 0.0;
    std::unique_ptr<OutlinedText> song_title;
    std::unique_ptr<OutlinedText> song_subtitle;
    std::unique_ptr<OutlinedText> genre_text;
    std::unique_ptr<SongNum> song_num;
    std::unique_ptr<SongNum> song_max;

    TextureObject* t_genre = nullptr;
    TextureObject* t_song_num_plate = nullptr;
    Shader genre_shader;
    bool genre_shader_loaded = false;
    bool keep_title = false;  // Z-DON: skin_config zdon_song_title_always
    bool short_title = false; // Z-DON: at most 5 characters (the arcade centres those)

public:
    SongInfo() = default;
    SongInfo(const std::string& song_name, const std::string& subtitle, bool show_subtitle, int genre, int song_num,
             int song_total = 0, const std::string& genre_label = "");
    SongInfo(const SongInfo&) = delete;
    SongInfo& operator=(const SongInfo&) = delete;
    SongInfo(SongInfo&& other) noexcept;
    SongInfo& operator=(SongInfo&& other) noexcept;
    ~SongInfo();

    void restart(); // the title / song number cycle from its start
    void update(double current_ms);
    void draw(float, float) { draw(); } // merge 09db50f: upstream's Lua song info took a position
    void draw();
};
