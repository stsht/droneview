#pragma once

namespace dv::minimap {

void set_enabled(bool enabled);
void render();
void shutdown();
void reset_for_context_loss();

void set_position(float x, float y);
void set_size(float width, float height);
void set_icon_size(float size);
void set_flip(bool enabled);

}
