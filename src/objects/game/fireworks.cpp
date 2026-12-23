#include "fireworks.h"

#include <algorithm>
#include <cmath>

static constexpr int GOGO_EXPLOSION_ANIM_ID = 23;

Fireworks::Fireworks() {
    explosion_anim = tex.require_animation<TextureChangeAnimation>(GOGO_EXPLOSION_ANIM_ID, true);

    explosion_anim->start();
    t_explosion = tex.get_texture("gogo_time/explosion");
    if (const auto it = tex.skin_config_by_name.find("zdon_gogo_explosion_add");
        it != tex.skin_config_by_name.end() && it->second.x > 0) {
        blend = blend_mode::ADDITIVE;
    }
}

void Fireworks::update(double current_ms) {
    explosion_anim->update(current_ms);
}

void Fireworks::draw() {
    if (!t_explosion) { // a skin without gogo_time/explosion art
        return;
    }
    if (!explosion_anim->is_finished) {
        if (const SkinInfo* t = tex.get_skin_config(SC::GAME_GOGO_EXPLOSION_TILT);
            t && std::isfinite(t->x) && t->x > 0) {
            static constexpr int ANGLE[6] = {2, 1, 0, 0, -1, -2};
            for (int i = 0; i < 6; i++) {
                float w = t_explosion->x2[i], h = t_explosion->y2[i];
                tex.draw_texture(t_explosion, {.frame = static_cast<int>(explosion_anim->attribute),
                                               .mirror = i >= 4 ? Mirror::HORIZONTAL : Mirror::NONE,
                                               .origin = {w / 2, h / 2},
                                               .rotation = ANGLE[i] * t->x,
                                               .index = i,
                                               .blend = blend});
            }
            return;
        }
        int slots = 5;
        int mirror_from = -1;
        constexpr int MAX_EXPLOSION_SLOTS = 32;
        if (const SkinInfo* s = tex.get_skin_config(SC::GAME_GOGO_EXPLOSION_SLOTS);
            s && std::isfinite(s->x) && s->x > 0) {
            slots = static_cast<int>(std::clamp(s->x, 1.0f, static_cast<float>(MAX_EXPLOSION_SLOTS)));
            if (std::isfinite(s->y) && s->y > 0) {
                mirror_from = static_cast<int>(std::min(s->y, static_cast<float>(slots)));
            }
        }
        for (int i = 0; i < slots; i++) {
            tex.draw_texture(t_explosion,
                             {.frame = static_cast<int>(explosion_anim->attribute),
                              .mirror = (mirror_from >= 0 && i >= mirror_from) ? Mirror::HORIZONTAL : Mirror::NONE,
                              .index = i,
                              .blend = blend});
        }
    }
}

bool Fireworks::is_finished() const {
    return explosion_anim->is_finished;
}
