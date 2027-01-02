#pragma once

#include "vk.h"

#ifndef __APPLE__
// How near and how far the picture really reaches, for the sun's shadow map (shadow_fit.c; hle/odyssey_draw.c)
bool vk_shadow_fit_enabled(void);
void vk_shadow_fit_projection(const float projection[16]);   // this frame's camera (render thread)
void vk_shadow_fit_measure(NvnTexture *depth, uint64_t frame);  // the scene's depth, once it is complete (render thread)
bool vk_shadow_fit_range(float limit, float *near_z, float *far_z, bool *zoomed);  // the last answer (game thread); limit: the farthest that counts; zoomed: just now
#endif
