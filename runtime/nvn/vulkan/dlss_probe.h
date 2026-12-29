#pragma once

#include "vk.h"

#ifndef __APPLE__
typedef struct { float view[12], projection[16]; } DlssCamera;
void vk_dlss_probe_instance(const char **ext, uint32_t *count, uint32_t capacity);
void vk_dlss_probe_device(const VkExtensionProperties *have, uint32_t available,
                          const char **ext, uint32_t *count, uint32_t capacity);
void vk_dlss_probe_run(void);
bool vk_temporal_enabled(void);
double vk_temporal_scale(void);
void vk_temporal_render_size(double vw, double vh, double scale, double *rw, double *rh);
bool vk_temporal_active_info(uint32_t *in_w, uint32_t *in_h, uint32_t *out_w, uint32_t *out_h);
void vk_dlss_queue_camera(const DlssCamera *camera);
void vk_dlss_set_camera(const DlssCamera *camera);
void vk_dlss_capture_depth(const TexBackend *depth, uint64_t frame);
void vk_dlss_viewport_jitter(const TexBackend *depth, uint64_t frame, float offset[2]);
uint64_t vk_dlss_eye_frame(uint64_t frame);  // stereo 3D: the picture's number, two a window frame (else the frame's)
uint64_t vk_dlss_frame_step(void);           // from one eye's picture to its next: 2 (else 1)
int vk_dlss_eye(void);                       // whose history: 1 the right eye's, else 0
// An upscaler's per-eye state (size a multiple of 8) becomes eye e's; the other's waits in *other
void vk_eye_swap(void *state, size_t size, int e, void **other, int *now);
float vk_dlss_surface_lod_bias(const TexBackend *depth);
VkImageView vk_dlss_upscale(VkCommandBuffer cb, const TexBackend *color, VkImageView view,
                            uint32_t ow, uint32_t oh, uint64_t frame);
#endif
