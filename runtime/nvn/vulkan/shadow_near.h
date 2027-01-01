// The sun's shadows near the camera: a second map of their own (shadow_near.c)
#pragma once
#include "vk.h"

enum { SHADOW_ENV_FLOATS = 40 };  // (the start of agl's view block: view 3x4, its inverse 3x4, view x projection 4x4)
bool vk_shadow_near_enabled(void);
bool vk_shadow_near_wanted(const NvnTexture *t);          // a shadow map to be made twice as high, the near one below
void vk_shadow_near_camera(const float view[12]);         // this frame's camera (render thread)
// A draw into the sun's map with this view block: false, nothing to draw near. *changed: another light or camera than the
// draw before. near16: this map's view x projection, for the block's floats 24 to 39.
bool vk_shadow_near_light(const float env[SHADOW_ENV_FLOATS], bool minus_one, bool flip_y, uint32_t texels, const float **near16, bool *changed);
void vk_shadow_near_params(float rows[5][4], float quality, float reach, bool soft);  // rscale[60..64] (translate.c nearShadow)
