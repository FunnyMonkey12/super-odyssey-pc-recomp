#include "occlusion.h"
// The game's occlusion culling (agl::cull::OcclusionQueryDrawer). For each model with a query box in view - ~900 a frame
// in New Donk City - it resets the SAMPLES_PASSED counter, draws the box against the frame's depth without writing
// anything and has the counter reported to memory. al::ModelCtrl::calcView reads it a few ticks later: a model whose box
// passed no sample is left out of the depth pre-pass (it is still drawn in the picture itself, so nothing goes missing).
//
// The port answered "seen" to all of them: the boxes were drawn for nothing (14% of the draws there), and the pre-pass
// kept every model behind a building. Now the boxes are collected instead of drawn, and drawn all at once, one instance
// each, when the game goes on to something else. The fragment shader, behind the depth test, marks the box in a buffer,
// which is copied to memory and read once the submission is done.
//
// The answers are kept here, by the address the game wants them at, and written there only with the next report to the
// same address (it cycles through three per box, one a tick): later on the memory may be another object's.
//
// A box counts as hidden after HIDE answers in a row and as seen at once - also when it can't be asked about. A seen one
// is asked about only every AGAIN-th time: it is left out a little later, and the GPU doesn't mark the same large boxes
// again and again.
// ODYSSEY_OCCLUSION=0: always seen, as before. ODYSSEY_LOG_OCCLUSION=1: counts.
#ifndef __APPLE__
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../settings.h"

#define BOXES 4096   // (a submission)
#define SLOTS 32     // (more than the submissions in flight: exec.c SUBS)
#define HIDE 2
#define AGAIN 4
#define KNOWN 16384  // (a power of two; New Donk City: ~2,800)
#define FORGET 60    // (frames without a report: another box's address now)

typedef struct { const uint64_t *out; uint64_t frame; uint8_t row, since; } Known;  // (hidden answers in a row; reports since the last question)
static Known known[KNOWN];
static uint32_t nknown;
typedef struct { uint64_t seq; uint32_t n; bool live; const uint64_t *out[BOXES]; } Slot;
static Slot slots[SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static VkBuffer res_buf;  // the answers: BOXES per slot
static VmaAllocation res_mem;
static uint32_t *res_ptr;
_Static_assert(KNOWN == 1 << (32 - 18), "find()");

static OccBox box[BOXES];
static const uint64_t *box_out[BOXES];
static uint32_t nbox;
static bool box_open;     // box[nbox] is filled, its report is to come
static float viewproj[16];
static OccTarget target;
static uint64_t target_frame = ~0ull;
static uint64_t stat_answers, stat_hidden, stat_kept, stat_unasked, stat_back, stat_batches;


bool vk_occ_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ODYSSEY_OCCLUSION");
        on = (!e || !*e || atoi(e) != 0) && g_vk.has_dyn_rendering && !g_vk.legacy_renderpass && g_vk.features_depth_clamp &&
             g_vk.feat_fragment_stores;
    }
    return on && !g_settings.stereo_mode;  // (stereo 3D: two cameras a frame would share the answers)
}

static Known *find(const uint64_t *out) {  // its entry or a free one
    uint32_t i = (uint32_t)(((uintptr_t)out >> 4) * 0x9E3779B1u) >> 18;
    while (known[i].out && known[i].out != out) i = (i + 1) & (KNOWN - 1);
    return &known[i];
}

static void answer(const uint64_t *out, bool seen) {
    Known *k = find(out);
    if (!k->out) return;
    stat_answers++, stat_hidden += !seen, stat_back += seen && k->row >= HIDE;
    if (seen) k->row = 0;
    else if (k->row < HIDE) k->row++;
}

void vk_occ_resolve(uint64_t done) {
    pthread_mutex_lock(&lock);
    for (;;) {
        Slot *s = NULL;  // (the oldest first)
        for (int i = 0; i < SLOTS; i++)
            if (slots[i].live && slots[i].seq <= done && (!s || slots[i].seq < s->seq)) s = &slots[i];
        if (!s) break;
        const uint32_t *v = res_ptr + (s - slots) * BOXES;
        vmaInvalidateAllocation(g_vk.vma, res_mem, (VkDeviceSize)(s - slots) * BOXES * 4, s->n * 4ull);
        for (uint32_t i = 0; i < s->n; i++) answer(s->out[i], v[i] != 0);
        s->live = false, s->n = 0;
    }
    pthread_mutex_unlock(&lock);
}

static const char box_vs[] =
    "#version 450\n"
    "struct Box { vec4 centre, size; };\n"
    "layout(std430, binding = 0) readonly buffer B { Box b[]; };\n"
    "layout(push_constant) uniform P { vec4 row[4]; float minus_one; } pc;\n"
    "layout(location = 0) flat out uint id;\n"
    "const int corner[36] = int[36](0,1,3, 0,3,2, 4,6,7, 4,7,5, 0,4,5, 0,5,1, 2,3,7, 2,7,6, 0,2,6, 0,6,4, 1,5,7, 1,7,3);\n"
    "void main() {\n"
    "  int c = corner[gl_VertexIndex];\n"
    "  vec4 p = vec4(b[gl_InstanceIndex].centre.xyz + b[gl_InstanceIndex].size.xyz * (vec3(c & 1, c >> 1 & 1, c >> 2) - 0.5), 1.0);\n"
    "  gl_Position = vec4(dot(pc.row[0], p), dot(pc.row[1], p), dot(pc.row[2], p), dot(pc.row[3], p));\n"
    "  if (pc.minus_one > 0.5) gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n"
    "  id = gl_InstanceIndex;\n"
    "}\n";
static const char box_fs[] =
    "#version 450\n"
    "layout(early_fragment_tests) in;\n"
    "layout(location = 0) flat in uint id;\n"
    "layout(std430, binding = 1) buffer V { uint v[]; };\n"
    "void main() { if (v[id] == 0u) v[id] = 1u; }\n";

static VkDescriptorSetLayout set_layout;
static VkPipelineLayout layout;

static VkPipeline pipeline(VkFormat depth, VkCompareOp cmp) {
    static struct { VkFormat f; VkCompareOp c; VkPipeline p; } made[8];
    static int n;
    static VkShaderModule vs, fs;
    for (int i = 0; i < n; i++) if (made[i].f == depth && made[i].c == cmp) return made[i].p;
    if (n == 8) return VK_NULL_HANDLE;
    if (!layout) {
        VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT, 0, 68};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
        vs = vk_compile_glsl(box_vs, STAGE_VERTEX, "occlusion_vs"), fs = vk_compile_glsl(box_fs, STAGE_FRAGMENT, "occlusion_fs");
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && fs) {
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .depthClampEnable = VK_TRUE, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                    .depthTestEnable = VK_TRUE, .depthCompareOp = cmp};
        VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = depth};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
                                           .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                           .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    }
    if (!p) LOG("[occlusion] no pipeline (depth format %d): the boxes count as seen\n", (int)depth);
    made[n].f = depth, made[n].c = cmp, made[n++].p = p;
    return p;
}

static bool results_buffer(void) {
    static bool tried;
    if (tried) return res_ptr != NULL;
    tried = true;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SLOTS * BOXES * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &res_buf, &res_mem, &info) == VK_SUCCESS) res_ptr = info.pMappedData;
    return res_ptr != NULL;
}

void vk_occ_target(const OccTarget *t) { target = *t, target_frame = vk_frame_counter(); }
bool vk_occ_target_known(void) { return target_frame == vk_frame_counter(); }

bool vk_occ_add(const float vp[16], const OccBox *b) {
    box_open = false;
    if (nbox && memcmp(viewproj, vp, sizeof viewproj)) vk_occ_draw();  // (another view's)
    if (nbox == BOXES) return false;
    memcpy(viewproj, vp, sizeof viewproj);
    box[nbox] = *b;
    return box_open = true;
}

static void log_counts(void) {  // (holds the lock)
    static int log = -1;
    static uint64_t frame0;
    if (log < 0) log = getenv("ODYSSEY_LOG_OCCLUSION") != NULL;
    uint64_t f = vk_frame_counter() - frame0;
    if (!log || f < 200) return;
    LOG("[occlusion] %llu frames, a frame: %.1f answers, %.1f of them hidden, %.1f kept, %.1f not asked, %.2f back in view, %.2f batches\n",
        (unsigned long long)f, (double)stat_answers / f, (double)stat_hidden / f, (double)stat_kept / f, (double)stat_unasked / f,
        (double)stat_back / f, (double)stat_batches / f);
    stat_answers = stat_hidden = stat_kept = stat_unasked = stat_back = stat_batches = 0;
    frame0 += f;
}

bool vk_occ_report(const uint64_t *out, bool asked) {
    pthread_mutex_lock(&lock);
    log_counts();
    Known *k = find(out);
    if (!k->out && nknown >= KNOWN / 2) memset(known, 0, sizeof known), nknown = 0, k = find(out);
    if (!k->out) k->out = out, nknown++, k->frame = 0;
    uint64_t now = vk_frame_counter();
    if (!k->frame || k->frame + FORGET < now) k->row = 0, k->since = AGAIN;
    k->frame = now;
    if (!asked) stat_unasked++, k->row = 0;
    else if (!k->row && ++k->since < AGAIN) stat_kept++;
    else if (box_open) k->since = 0, box_out[nbox++] = out;
    box_open = false;
    bool seen = k->row < HIDE;
    pthread_mutex_unlock(&lock);
    return seen;
}

bool vk_occ_waiting(void) { return nbox != 0; }
void vk_occ_drop(void) {  // (not drawn: they count as seen)
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < nbox; i++) answer(box_out[i], true);
    nbox = 0, box_open = false;
    pthread_mutex_unlock(&lock);
}

void vk_occ_reset(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < SLOTS; i++) slots[i].live = false, slots[i].n = 0;
    memset(known, 0, sizeof known);
    nknown = nbox = 0, box_open = false, target_frame = ~0ull;
    pthread_mutex_unlock(&lock);
}

void vk_occ_draw(void) {
    uint32_t n = nbox;
    TexBackend *b = target.depth ? target.depth->backend : NULL;
    if (!n || !b || b->samples > 1 || !results_buffer()) { vk_occ_drop(); return; }
    VkPipeline pipe = pipeline(b->format, target.cmp);
    VkImageView view = pipe ? vk_view(target.depth, &target.view, target.has_view, true, TEXTYPE_2D) : VK_NULL_HANDLE;
    if (!view) { vk_occ_drop(); return; }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkSpan in = vk_transient_copy(box, n * sizeof *box, 256), mark = vk_gpu_scratch(n * 4, 256);
    if (!mark.buf) { vk_occ_drop(); return; }
    Slot *s = &slots[vk_pending_seq() % SLOTS];
    if (s->live && s->seq != vk_pending_seq()) vk_occ_resolve(s->seq);  // (done long since)
    pthread_mutex_lock(&lock);
    if (!s->live) s->seq = vk_pending_seq(), s->n = 0, s->live = true;
    uint32_t at = s->n;
    if (at + n > BOXES) { pthread_mutex_unlock(&lock); vk_occ_drop(); return; }
    memcpy(s->out + at, box_out, n * sizeof *box_out);
    s->n += n;
    nbox = 0, box_open = false;
    stat_batches++;
    pthread_mutex_unlock(&lock);

    vkCmdFillBuffer(cb, mark.buf, mark.off, n * 4, 0);
    vk_full_barrier(cb);
    uint32_t lv = target.has_view && (target.view.setmask & 1) ? target.view.base_level : 0;
    uint32_t w = b->width >> lv ? b->width >> lv : 1, h = b->height >> lv ? b->height >> lv : 1;
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .pDepthAttachment = &da};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(set_layout);
    VkDescriptorBufferInfo i0 = {in.buf, in.off, n * sizeof *box}, i1 = {mark.buf, mark.off, n * 4};
    VkWriteDescriptorSet wr[2] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &i0},
                                 {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &i1}};
    vkUpdateDescriptorSets(g_vk.dev, 2, wr, 0, NULL);
    struct { float row[16], minus_one; } pc;
    memcpy(pc.row, viewproj, sizeof pc.row);
    pc.minus_one = target.minus_one ? 1.0f : 0.0f;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
    vkCmdSetViewport(cb, 0, 1, &target.vp);
    vkCmdSetScissor(cb, 0, 1, &target.sc);
    vkCmdDraw(cb, 36, n, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkBufferCopy c = {mark.off, ((VkDeviceSize)(s - slots) * BOXES + at) * 4, n * 4};
    vkCmdCopyBuffer(cb, mark.buf, res_buf, 1, &c);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
#endif
