#include "combo_announce.h"

#include "../../libs/audio/audio.h"

ComboAnnounce::ComboAnnounce(int combo, double current_ms, PlayerNum player_num, bool voice)
    : combo(combo), wait(current_ms), player_num(player_num) {
    PlayerSoundScope audio_owner(player_num);

    fade = tex.require_animation<FadeAnimation>(65, true);
    fade->start();
    audio_played = !voice;

    if (load("ComboAnnounce", "combo_announce", combo, static_cast<int>(player_num))) {
        fn_draw = lua_object["draw"];
        // skins whose plate only has the hundreds get the voice alone
        shown = combo >= 100 || lua_object["any_number"].get_or(false);
    }
}

void ComboAnnounce::update(double current_ms) {
    PlayerSoundScope audio_owner(player_num);
    if (is_finished && fade->is_finished) {
        return;
    }

    if (current_ms >= wait + 1666.67f && !is_finished) {
        fade->start();
        is_finished = true;
    }

    fade->update(current_ms);

    if (!audio_played) {
        audio_played = true;
        std::string sound_name =
            "combo_" + std::to_string(combo) + "_" + std::to_string(static_cast<int>(player_num)) + "p";
        if (audio.has_sound(sound_name)) {
            audio.play_player_sound(sound_name, player_num, VolumePreset::VOICE);
        }
    }
}

void ComboAnnounce::draw(float y) {
    PlayerSoundScope audio_owner(player_num);
    if (combo == 0 || !shown) {
        return;
    }

    if (is_finished && fade->is_finished) {
        return;
    }

    float fade_value = is_finished ? fade->attribute : 1 - fade->attribute;

    call(fn_draw, "ComboAnnounce:draw", y, fade_value);
}
