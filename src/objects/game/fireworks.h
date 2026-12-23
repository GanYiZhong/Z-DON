#pragma once

#include <optional>

#include "../../libs/gfx/texture.h"
#include "../../libs/math/animation.h"

class Fireworks {
private:
    TextureChangeAnimation* explosion_anim = nullptr;
    TextureObject* t_explosion = nullptr;
    // skin_config zdon_gogo_explosion_add: the burst adds onto the scene (glow art, colour at full strength)
    std::optional<int> blend;

public:
    Fireworks();

    void update(double current_ms);
    void draw();

    bool is_finished() const;
};
