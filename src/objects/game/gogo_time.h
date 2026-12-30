#pragma once

#include "../../libs/gfx/texture.h"
#include "../../libs/math/animation.h"

class GogoTime {
private:
    TextureResizeAnimation* fire_resize = nullptr;
    TextureChangeAnimation* fire_change = nullptr;
    float fire_fade;
    bool fire_additive = false; // skin_config zdon_gogo_fire_add: the flame adds onto the lane (the cabinet's rim)
    TextureObject* t_fire = nullptr;
    TextureResizeAnimation* lane_resize = nullptr;
    TextureObject* t_lane_effect = nullptr;
    bool arcade_flame = false; // skin_config game_gogo_fire_fade y > 0: the flame moves as the arcade's
    double start_ms = -1.0;
    double now_ms = 0.0;
    double end_ms = -1.0; // Z-DON: gogo time ended then: it fades out
    float out_fade = 1.0f;

public:
    GogoTime();

    void update(double current_ms);
    void end(double current_ms) { end_ms = current_ms; }
    bool is_finished() const { return out_fade <= 0.0f; }
    void draw(float judge_x, float judge_y);
};
