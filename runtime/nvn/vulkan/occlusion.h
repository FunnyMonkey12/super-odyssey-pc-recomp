#pragma once

#include "vk.h"

#ifndef __APPLE__
// The game's occlusion culling (occlusion.c). All on the render thread, but vk_occ_resolve.
typedef struct { float centre[4], size[4]; } OccBox;           // (as in the game's uniform block)
typedef struct { NvnTexture *depth; NvnTextureView view; bool has_view; VkViewport vp; VkRect2D sc; VkCompareOp cmp; bool minus_one; } OccTarget;
bool vk_occ_enabled(void);
void vk_occ_target(const OccTarget *t);                        // where the frame's boxes are tested, once a frame
bool vk_occ_target_known(void);
bool vk_occ_add(const float viewproj[16], const OccBox *box);  // the box now asked about; false: not possible
bool vk_occ_report(const uint64_t *out, bool asked);           // the game wants its answer at `out`: seen, as far as is known
bool vk_occ_waiting(void);                                     // boxes collected, not drawn yet
void vk_occ_draw(void);                                        // draws them: outside a pass, state is lost
void vk_occ_drop(void);
void vk_occ_reset(void);                                       // (the game starts again)
void vk_occ_resolve(uint64_t done);                            // the submissions up to this one are done: their answers
#endif
