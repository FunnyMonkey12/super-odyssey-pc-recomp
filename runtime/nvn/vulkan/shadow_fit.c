#include "shadow_fit.h"
// The sun's shadow map is fitted to the camera's view from its near end to the end of the shadows (hle/odyssey_draw.c
// odyssey_shadow_far), whatever is in it: seen from above, all of a map that reaches 320 m went to ground 10 m away, and a
// shadow's edge there was as wide as Mario. So the scene's depth is looked through once a frame - one pixel in 8 x 8 -
// for the nearest and the farthest thing in it, and the map laid over those. The answer is there a few frames later
// (never waited for). The sky and what lies beyond the shadows' end don't count, nor does a last tenth
// of the picture that is 8 times as far away as the rest, with nothing between: New Donk City's pier seen from above has
// something 270 m away under the sea around it, too small for a shadow to be seen.
// Only with a longer Shadow distance than the Switch's. ODYSSEY_SHADOW_FIT=0: as before.
#ifndef __APPLE__
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../settings.h"

enum { SLOTS = 4, STEP = 8, BINS = 64, GAP = 12, FRESH = 12 };  // (GAP: to 8 times the distance; FRESH: frames an answer holds)
static float p5, p10, p11;
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout layout;
static VkPipeline pipe;
static bool failed;
static VkBuffer res_buf;
static VmaAllocation res_mem;
static uint32_t *res;  // (per slot: pixels by distance, four steps to its double)
static struct { uint64_t seq, frame; bool pending; } slot[SLOTS];
static _Atomic uint64_t answer = 0;  // (nearest << 32 | farthest, whole game units)
static _Atomic uint64_t answer_frame, zoom_frame;  // (zoom_frame: the last one that was zoomed in or out)
static _Atomic uint32_t limit_units = 0;

static const char fit_cs[] =
    "#version 450\n"
    "layout(local_size_x=8, local_size_y=8) in;\n"
    "layout(binding=0) uniform sampler2D depthTex;\n"
    "layout(std430, binding=1) buffer R { uint n[64]; } r;\n"
    "layout(push_constant) uniform P { float p10, p11, limit; int step; } pc;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_GlobalInvocationID.xy) * pc.step + pc.step / 2;\n"
    "    if (any(greaterThanEqual(p, textureSize(depthTex, 0)))) return;\n"
    "    float d = texelFetch(depthTex, p, 0).r, z = abs(pc.p11 / (d * 2.0 - 1.0 + pc.p10));\n"
    "    if (d < 0.999999 && z < pc.limit) atomicAdd(r.n[clamp(int(log2(max(z, 1.0)) * 4.0), 0, 63)], 1u);\n"
    "}\n";

bool vk_shadow_fit_enabled(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ODYSSEY_SHADOW_FIT"); on = !e || !*e || atoi(e) != 0; }
    return on && !failed && g_settings.shadow_distance > 0 && !g_settings.stereo_mode;
}

void vk_shadow_fit_projection(const float p[16]) { p5 = p[5], p10 = p[10], p11 = p[11]; }

static bool prepare(void) {
    if (pipe) return true;
    VkShaderModule m = vk_compile_glsl(fit_cs, STAGE_COMPUTE, "shadow_fit");
    VkDescriptorSetLayoutBinding b[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SLOTS * BINS * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    bool ok = m && vkCreateDescriptorSetLayout(g_vk.dev, &si, NULL, &set_layout) == VK_SUCCESS &&
              vkCreatePipelineLayout(g_vk.dev, &li, NULL, &layout) == VK_SUCCESS &&
              vmaCreateBuffer(g_vk.vma, &bi, &ai, &res_buf, &res_mem, &info) == VK_SUCCESS;
    if (ok) {
        res = info.pMappedData;
        VkComputePipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .module = m, .pName = "main"}};
        ok = vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe) == VK_SUCCESS;
    }
    if (m) vkDestroyShaderModule(g_vk.dev, m, NULL);
    if (!ok) { LOG("[shadow] the map can't be fitted to the picture: left as it is\n"); pipe = VK_NULL_HANDLE, failed = true; }
    return ok;
}

void vk_shadow_fit_measure(NvnTexture *depth, uint64_t frame) {
    static uint64_t last = ~0ull;
    float limit = (float)atomic_load(&limit_units);
    if (frame == last || !(fabsf(p11) > 1e-6f) || limit <= 0) return;
    last = frame;
    static float zoom;  // (in steps of a hundredth)
    if (fabsf(p5 - zoom) > 0.01f * fabsf(zoom)) zoom = p5, atomic_store(&zoom_frame, frame);
    uint64_t done = vk_completed_seq();
    int at = -1;
    for (int i = 0; i < SLOTS; i++) {
        if (slot[i].pending && slot[i].seq <= done) {
            vmaInvalidateAllocation(g_vk.vma, res_mem, i * BINS * 4, BINS * 4);
            slot[i].pending = false;
            const uint32_t *n = res + i * BINS;
            uint32_t all = 0, beyond = 0;
            int lo = 0, hi = BINS - 1;
            for (int b = 0; b < BINS; b++) all += n[b];
            while (lo < BINS && !n[lo]) lo++;
            while (hi > lo && (beyond += n[hi]) <= all / 1000) hi--;
            beyond = 0;
            for (int b = hi, empty = 0; b > lo && beyond <= all / 10; b--) {
                empty = n[b] <= all / 2000 ? empty + 1 : 0;
                if (empty == GAP) { while (b > lo && n[b] <= all / 2000) b--; hi = b; break; }
                beyond += n[b];
            }
            if (lo < BINS && slot[i].frame >= atomic_load(&answer_frame)) {
                atomic_store(&answer, (uint64_t)exp2f(lo / 4.0f) << 32 | (uint64_t)exp2f((hi + 1) / 4.0f));
                atomic_store(&answer_frame, slot[i].frame);
                if (getenv("ODYSSEY_LOG_SHADOW_FIT") && slot[i].frame % 100 < 1) {
                    char t[1024]; int k = 0;
                    for (int b = lo; b < BINS && k < 1000; b++) k += snprintf(t + k, sizeof t - k, " %.0f:%.2f", exp2f((b + 1) / 4.0f), 100.0f * n[b] / all);
                    LOG("[shadow-fit] frame %llu, %% of the picture up to:%s\n", (unsigned long long)slot[i].frame, t);
                }
            }
        }
        if (!slot[i].pending) at = i;
    }
    TexBackend *b = depth->backend;
    if (at < 0 || !b || b->samples > 1 || !prepare()) return;
    VkImageView view = vk_view(depth, NULL, false, false, TEXTYPE_2D);
    if (!view) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkSpan out = vk_gpu_scratch(BINS * 4, 256);
    if (!out.buf) return;
    vkCmdFillBuffer(cb, out.buf, out.off, BINS * 4, 0);
    vk_full_barrier(cb);
    VkDescriptorSet set = vk_alloc_set(set_layout);
    VkDescriptorImageInfo zi = {vk_default_sampler(false), view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo oi = {out.buf, out.off, BINS * 4};
    VkWriteDescriptorSet wr[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &zi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &oi}};
    vkUpdateDescriptorSets(g_vk.dev, 2, wr, 0, NULL);
    struct { float p10, p11, limit; int32_t step; } pc = {p10, p11, limit, STEP};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, b->width / STEP / 8 + 1, b->height / STEP / 8 + 1, 1);
    vk_full_barrier(cb);
    VkBufferCopy c = {out.off, (VkDeviceSize)at * BINS * 4, BINS * 4};
    vkCmdCopyBuffer(cb, out.buf, res_buf, 1, &c);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    slot[at].seq = vk_pending_seq(), slot[at].frame = frame, slot[at].pending = true;
}

bool vk_shadow_fit_range(float limit, float *near_z, float *far_z, bool *zoomed) {
    extern uint64_t renderer_present_count(void);
    atomic_store(&limit_units, (uint32_t)limit);
    uint64_t v = atomic_load(&answer), f = atomic_load(&answer_frame);
    if (!vk_shadow_fit_enabled() || !v || f + FRESH < renderer_present_count()) return false;
    *near_z = (float)(v >> 32), *far_z = (float)(uint32_t)v;
    *zoomed = atomic_load(&zoom_frame) + FRESH >= renderer_present_count();
    return true;
}
#endif
