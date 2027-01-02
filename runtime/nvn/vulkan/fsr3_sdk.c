// AMD's official Vulkan runtime, loaded optionally. SDK headers: third_party/fsr3_sdk.
// Linux: AMD ships no runtime there. A library with the same API can stand in for FSR 4 (fsr4-vk,
// github.com/Astyyyyy/fsr4-vk: amd_fidelityfx_upscaler_vk.so): ODYSSEY_FSR4_LIB=<its path>. Not shipped, no FSR 3.1
// (fsr31.c has it) and no frame generation from it.
#include "fsr3_sdk.h"
#include "dlss_probe.h"
#if defined(_WIN32) || defined(__linux__)
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
typedef void *HMODULE;
#define __declspec(x)  // (ffx_api.h)
#endif
#include "../../../third_party/fsr3_sdk/api/include/vk/ffx_api_vk.h"
#include "../../../third_party/fsr3_sdk/upscalers/include/ffx_upscale.h"
#ifdef _WIN32
#include "../../../third_party/fsr3_sdk/framegeneration/include/ffx_framegeneration.h"
typedef struct VkQueueInfoFFXAPI VkQueueInfoFFXAPI;  // (the SDK header names it the C++ way)
#include "../../../third_party/fsr3_sdk/framegeneration/include/vk/ffx_api_framegeneration_vk.h"
#endif
#include "../../settings.h"

static struct {
    HMODULE loader, runtime;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    PfnFfxConfigure configure;
    uint64_t version[2];
    _Alignas(8) ffxContext context;  // (from here on: one eye's in stereo 3D, vk_fsr3_eye)
    bool ml, hdr;
    uint32_t w, h, ow, oh;  // (w / h: the largest render size the context takes - maxRenderSize; ow / oh: the output)
    uint32_t last_w, last_h;  // (the render size of the last frame dispatched)
} fsr;
void vk_fsr3_eye(int eye) {
    static void *other;
    static int now;
    vk_eye_swap(&fsr.context, sizeof fsr - offsetof(__typeof__(fsr), context), eye, &other, &now);
}
static atomic_bool ready[2];

bool vk_fsr3_available(void) { return atomic_load_explicit(&ready[0], memory_order_acquire); }
bool vk_fsr4_available(void) { return atomic_load_explicit(&ready[1], memory_order_acquire); }

void vk_fsr3_init(void) {
#ifndef _WIN32
    const char *lib = getenv("ODYSSEY_FSR4_LIB");
    if (!lib || !*lib) return;
    if (!g_vk.descriptor_buffer) { LOG("[fsr4] %s: this driver has no VK_EXT_descriptor_buffer\n", lib); return; }
    fsr.loader = fsr.runtime = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!fsr.loader) { LOG("[fsr4] %s\n", dlerror()); return; }
#define GetProcAddress dlsym
#else
    wchar_t path[2048];
    DWORD len = GetModuleFileNameW(NULL, path, sizeof path / sizeof *path);
    if (!len || len >= sizeof path / sizeof *path) return;
    wchar_t *name = wcsrchr(path, L'\\');
    if (!name || name - path > 1900) return;
    wcscpy(name + 1, L"amd_fidelityfx_upscaler_vk.dll");
    fsr.runtime = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!fsr.runtime) { LOG("[fsr3] optional AMD Vulkan runtime absent\n"); return; }
    wcscpy(name + 1, L"amd_fidelityfx_loader_vk.dll");
    fsr.loader = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!fsr.loader) { LOG("[fsr3] AMD Vulkan loader unavailable\n"); return; }
#endif
    fsr.create = (void *)GetProcAddress(fsr.loader, "ffxCreateContext");
    fsr.destroy = (void *)GetProcAddress(fsr.loader, "ffxDestroyContext");
    fsr.query = (void *)GetProcAddress(fsr.loader, "ffxQuery");
    fsr.dispatch = (void *)GetProcAddress(fsr.loader, "ffxDispatch");
    fsr.configure = (void *)GetProcAddress(fsr.loader, "ffxConfigure");
    if (!fsr.create || !fsr.destroy || !fsr.query || !fsr.dispatch) return;
    VkDeviceContext device = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr};
    uint64_t count = 16, ids[16] = {0};
    const char *names[16] = {0};
    struct ffxQueryDescGetVersions versions = {.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS,
        .createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, .device = &device,
        .outputCount = &count, .versionIds = ids, .versionNames = names};
    ffxReturnCode_t r = fsr.query(NULL, &versions.header);
    if (r) { LOG("[fsr3] provider query failed: %u\n", r); return; }
    if (count > 16) count = 16;
    for (uint64_t i = 0; i < count; i++) {
        LOG("[fsr-sdk] provider %llu: %s\n", (unsigned long long)ids[i], names[i] ? names[i] : "unknown");
        unsigned major = 0, minor = 0;
        if (names[i]) sscanf(names[i], "%u.%u", &major, &minor);
        if (major == 3 && minor == 1 && !fsr.version[0]) fsr.version[0] = ids[i];
        if (major == 4 && !fsr.version[1]) fsr.version[1] = ids[i];
    }
    // FSR 4 wherever AMD's runtime offers it on an AMD GPU: RDNA 4, and RX 6000 / 7000 (RDNA 2 / 3), where AMD's
    // runtime offers its 4.x provider too. 0.4.1 to 1.0.5 took it on RDNA 4 only: on an RX 6700 XT the picture broke
    // whenever the game changed its render size (#66) - the context was made for one render size and a frame of
    // another wasn't upscaled at all (vk_fsr3_dispatch: now the largest size, the real one each frame, history reset).
    // ODYSSEY_FSR4_ANY_GPU=1: also on another vendor's GPU; =0: RDNA 4 only, as before (tests).
    {
        const char *e = getenv("ODYSSEY_FSR4_ANY_GPU");
        uint32_t vendor = g_vk.props.vendorID, id = g_vk.props.deviceID;
        bool rdna4 = vendor == 0x1002 && id >= 0x7550 && id <= 0x75ff;
        bool ok = e ? (atoi(e) ? true : rdna4) : vendor == 0x1002;
        if (fsr.version[1] && !ok) {
            LOG("[fsr4] offered for %04x:%04x: FSR 3.1 instead%s\n", vendor, id, e ? " (ODYSSEY_FSR4_ANY_GPU=0)" : "");
            fsr.version[1] = 0;
        }
    }
    atomic_store_explicit(&ready[0], fsr.version[0] != 0, memory_order_release);
    atomic_store_explicit(&ready[1], fsr.version[1] != 0, memory_order_release);
    if (!fsr.version[1]) LOG("[fsr4] no ML provider supports this GPU; FSR 3.1 fallback is %s\n", fsr.version[0] ? "available" : "unavailable");
}

void vk_fsr3_release(void) {
    if (fsr.context) fsr.destroy(&fsr.context, NULL);
    fsr.context = NULL;
    fsr.w = fsr.h = fsr.ow = fsr.oh = 0;
}

static uint32_t surface_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_D32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

static struct FfxApiResource resource(VkImage image, VkFormat format, uint32_t w, uint32_t h, bool output) {
    return (struct FfxApiResource){.resource = (void *)(uintptr_t)image,
        .description = {.type = FFX_API_RESOURCE_TYPE_TEXTURE2D, .format = surface_format(format),
            .width = w, .height = h, .depth = 1, .mipCount = 1,
            .usage = output ? FFX_API_RESOURCE_USAGE_UAV : format == VK_FORMAT_D32_SFLOAT ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0},
        .state = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ};
}

static void input_layouts(VkCommandBuffer cb, const Fsr3Frame *f, bool reading) {
    VkImageMemoryBarrier2 b[3] = {0};
    VkImage images[3] = {f->color, f->depth, f->motion};
    for (int i = 0; i < 3; i++) b[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = reading ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .newLayout = reading ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = images[i], .subresourceRange = {i == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 3, .pImageMemoryBarriers = b};
    vkCmdPipelineBarrier2(cb, &d);
}

bool vk_fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *f) {
    bool ml = f->ml && vk_fsr4_available();
    if (!ml && !vk_fsr3_available()) return false;
    // The context takes any render size up to the largest it was made for (the output's, or the render's when that is
    // larger): the game lowers its own render size in some scenes (the opening cutscene: 800x450), and a context made
    // for one size skipped every frame of another (#66). A larger render size or another output: a new context.
    uint32_t mw = f->w > f->ow ? f->w : f->ow, mh = f->h > f->oh ? f->h : f->oh;
    if (fsr.context && (f->w > fsr.w || f->h > fsr.h || fsr.ow != f->ow || fsr.oh != f->oh || fsr.ml != ml || fsr.hdr != f->hdr)) vk_fsr3_release();
    if (!fsr.context) {
        struct ffxCreateBackendVKDesc backend = {.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK,
            .deviceContext = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr}};
#ifndef _WIN32
        // (fsr4-vk is written to the SDK before 2.4.0, which had another type number for the same description: both)
        struct ffxCreateBackendVKDesc_DEPRECATED before = {.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED,
            .vkDevice = g_vk.dev, .vkPhysicalDevice = g_vk.phys, .vkDeviceProcAddr = vkGetDeviceProcAddr};
        backend.header.pNext = &before.header;
#endif
        struct ffxOverrideVersion version = {.header = {FFX_API_DESC_TYPE_OVERRIDE_VERSION, &backend.header}, .versionId = fsr.version[ml]};
        struct ffxCreateContextDescUpscaleVersion api = {.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &version.header}, .version = FFX_UPSCALER_VERSION};
        struct ffxCreateContextDescUpscale desc = {.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, ml ? &api.header : &version.header},
            .flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | (f->hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE),
            .maxRenderSize = {mw, mh}, .maxUpscaleSize = {f->ow, f->oh}};
        ffxReturnCode_t r = fsr.create(&fsr.context, &desc.header, NULL);
        if (r) {
            LOG("[fsr%d] context creation failed: %u\n", ml ? 4 : 3, r);
            atomic_store(&ready[ml], false);
            vk_fsr3_release();
            if (ml && vk_fsr3_available()) return vk_fsr3_dispatch(cb, f);
            return false;
        }
        fsr.ml = ml;
        fsr.hdr = f->hdr;
        fsr.w = mw; fsr.h = mh; fsr.ow = f->ow; fsr.oh = f->oh;
        fsr.last_w = fsr.last_h = 0;
        struct ffxQueryGetProviderVersion provider = {.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION};
        fsr.query(&fsr.context, &provider.header);
        LOG("[fsr%d] context created: up to %ux%u -> %ux%u%s, provider %s%s\n", ml ? 4 : 3, mw, mh, f->ow, f->oh,
            f->hdr ? " (HDR)" : "", provider.versionName ? provider.versionName : "unknown",
            f->ml && !ml ? " (FSR 4 unavailable: analytical fallback)" : "");
    }
    // (a new render size: the history of the old one doesn't line up with it - started again)
    bool resized = fsr.last_w && (fsr.last_w != f->w || fsr.last_h != f->h);
    if (resized) {
        static int n;
        if (n++ < 8) LOG("[fsr%d] render size %ux%u -> %ux%u: history reset\n", fsr.ml ? 4 : 3, fsr.last_w, fsr.last_h, f->w, f->h);
    }
    fsr.last_w = f->w, fsr.last_h = f->h;
    struct ffxDispatchDescUpscale desc = {.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE, .commandList = cb,
        .color = resource(f->color, f->color_format, f->w, f->h, false),
        .depth = resource(f->depth, VK_FORMAT_D32_SFLOAT, f->w, f->h, false),
        .motionVectors = resource(f->motion, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, false),
        .output = resource(f->output, VK_FORMAT_R16G16B16A16_SFLOAT, f->ow, f->oh, true),
        .jitterOffset = {f->jitter[0], f->jitter[1]}, .motionVectorScale = {1, 1},
        .renderSize = {f->w, f->h}, .upscaleSize = {f->ow, f->oh},
        .enableSharpening = f->sharpness > 0, .sharpness = f->sharpness,
        .frameTimeDelta = f->dt_ms, .preExposure = 1, .reset = f->reset || resized,
        .cameraNear = f->near_z, .cameraFar = f->far_z, .cameraFovAngleVertical = f->fov_y, .viewSpaceToMetersFactor = 0.01f,
        .flags = f->hdr ? 0u : FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB};
    input_layouts(cb, f, true);
    ffxReturnCode_t r = fsr.dispatch(&fsr.context, &desc.header);
    input_layouts(cb, f, false);
    if (r) { LOG("[fsr%d] dispatch failed: %u\n", fsr.ml ? 4 : 3, r); atomic_store(&ready[fsr.ml], false); return false; }
    return true;
}

#ifdef _WIN32
// ================================================================== frame generation
// AMD's frame generation swapchain (amd_fidelityfx_framegeneration_vk.dll, next to the loader): it owns the real
// swapchain and a presenter of its own (threads, and the queues device.c set aside: g_vk.fgq), and puts a generated
// frame between each two we present, paced evenly. Each frame we present must come with its depth and motion vectors
// (vk_fg_prepare, from the temporal upscaler's inputs) under the same frame ID as its configuration (vk_fg_present);
// a frame without them (menus, loading, no 3D scene found) is presented with generation off.
// The game still renders 60 FPS: with VSync on, 120 on a 120 Hz+ display. ODYSSEY_FG=0/1 overrides the setting.
static struct {
    ffxContext sc_ctx, fg_ctx;          // the swapchain context, the frame generation context
    VkSwapchainKHR sc;                  // the frame generation swapchain
    struct ffxQueryDescSwapchainReplacementFunctionsVK fn;
    uint32_t dw, dh, rw, rh;            // the frame generation context's display / max render size
    uint64_t id, prepared;              // this frame's ID; the last one prepared (+1: 0 = none)
    VkImage plain;                      // the window's picture without the HUD and overlays (vk_fg_plain), of frame plain_id (+1)
    uint64_t plain_id;
    uint64_t st_t0, st_id0, st_shown0, st_gen0, st_gen;  // ([fg] stats: from the swapchain's start)
    bool failed;
    _Atomic uint32_t shown;             // pictures a second on the screen, generated ones too (x 10; the overlay)
} fg;
float vk_fg_shown_fps(void) { return fg.sc_ctx ? atomic_load(&fg.shown) * 0.1f : 0; }

static int fg_env(void) {
    static int v = -2;
    if (v == -2) { const char *e = getenv("ODYSSEY_FG"); v = e && *e ? atoi(e) != 0 : -1; }
    return v;
}
bool vk_fg_wanted(void) {
    int e = fg_env();
    // (not with the 90 / 120 FPS modes or 120 FPS interpolation: those make the extra frames themselves)
    bool want = e >= 0 ? e : g_settings.frame_gen == FG_FSR && !g_settings.temporal_off && settings_game_hz() == 60 &&
                             !g_settings.frame_interp;
    if (g_settings.stereo_mode > STEREO_OFF && g_settings.stereo_mode < STEREO_COUNT) return false;  // (two pictures in one)
    return want && !fg.failed && fsr.loader && fsr.configure && g_vk.fgfam[0] != UINT32_MAX && g_vk.fgfam[1] != UINT32_MAX;
}
bool vk_fg_active(void) { return fg.sc_ctx != NULL; }

// The swapchain keeps the last configuration it was given: generation is switched off there first, and what it still has to
// present waited for. Without that it went on using the destroyed context and its picture without the HUD: a crash in AMD's
// DLL at the next present, after changing the upscaler with frame generation on (#297).
static void fg_release_context(void) {
    if (fg.fg_ctx) {
        struct ffxConfigureDescFrameGeneration off = {.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION,
            .swapChain = (void *)fg.sc, .frameID = fg.id};
        ffxReturnCode_t r = fsr.configure(&fg.fg_ctx, &off.header);
        if (r) LOG("[fg] switching off failed: %u\n", r);
        vk_fg_wait();
        fsr.destroy(&fg.fg_ctx, NULL);
    }
    fg.fg_ctx = NULL;
    fg.prepared = 0;
    fg.plain = VK_NULL_HANDLE, fg.plain_id = 0;
    fg.dw = fg.dh = fg.rw = fg.rh = 0;
}

VkResult vk_fg_swapchain(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    // Resize, VSync, another upscaler: all of it is made anew. Remade in place (AMD's replacement for vkCreateSwapchainKHR,
    // until 1.8.0) the driver crashed in it on a change of VSync (#297); switching frame generation off and on didn't.
    if (fg.sc_ctx) vk_fg_teardown(sc);
    VkQueueInfoFFXAPI none = {0};
    struct ffxCreateContextDescFrameGenerationSwapChainVersionVK ver = {
        .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK, NULL},
        .version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION};
    struct ffxCreateContextDescFrameGenerationSwapChainVK d = {
        .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, &ver.header},
        .physicalDevice = g_vk.phys, .device = g_vk.dev, .swapchain = sc, .createInfo = *ci,
        .gameQueue = {g_vk.queue, g_vk.qfam, NULL},
        .presentQueue = {g_vk.fgq[0], g_vk.fgfam[0], NULL},
        .imageAcquireQueue = {g_vk.fgq[1], g_vk.fgfam[1], NULL},
        .asyncComputeQueue = none};
    if (g_vk.fgfam[2] != UINT32_MAX) d.asyncComputeQueue = (VkQueueInfoFFXAPI){g_vk.fgq[2], g_vk.fgfam[2], NULL};
    d.createInfo.oldSwapchain = *sc;  // (none after the teardown above)
    ffxReturnCode_t r = fsr.create(&fg.sc_ctx, &d.header, NULL);
    if (r || !*sc) {
        LOG("[fg] frame generation swapchain failed: %u (frame generation off)\n", r);
        fg.sc_ctx = NULL;
        fg.failed = true;
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    fg.sc = *sc;
    atomic_store(&fg.shown, 0);
    fg.fn = (struct ffxQueryDescSwapchainReplacementFunctionsVK){.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK};
    fsr.query(&fg.sc_ctx, &fg.fn.header);
    fg.prepared = 0;
    fg.st_t0 = fg.st_shown0 = 0;
    LOG("[fg] frame generation swapchain: %ux%u\n", ci->imageExtent.width, ci->imageExtent.height);
    return VK_SUCCESS;
}

void vk_fg_wait(void) {  // (before a device wait idle: its presenter's queues quiet)
    if (!fg.sc_ctx) return;
    struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK w = {.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK};
    fsr.dispatch(&fg.sc_ctx, &w.header);
}

void vk_fg_teardown(VkSwapchainKHR *sc) {
    if (!fg.sc_ctx) return;
    struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK w = {.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK};
    fsr.dispatch(&fg.sc_ctx, &w.header);
    fg_release_context();
    fsr.destroy(&fg.sc_ctx, NULL);
    fg.sc_ctx = NULL;
    if (fg.sc) fg.fn.pOutDestroySwapchainFFXAPI(g_vk.dev, fg.sc, NULL, NULL);
    fg.sc = VK_NULL_HANDLE;
    *sc = VK_NULL_HANDLE;
    LOG("[fg] frame generation off\n");
}

VkResult vk_fg_get_images(VkSwapchainKHR sc, uint32_t *n, VkImage *images) { return fg.fn.pOutGetSwapchainImagesKHR(g_vk.dev, sc, n, images); }
VkResult vk_fg_acquire(VkSwapchainKHR sc, VkSemaphore sem, uint32_t *image) {
    return fg.fn.pOutAcquireNextImageKHR(g_vk.dev, sc, UINT64_MAX, sem, VK_NULL_HANDLE, image);
}

void vk_fg_set_hdr_metadata(VkSwapchainKHR sc, const VkHdrMetadataEXT *meta) {
    if (fg.fn.pOutSetHdrMetadataEXT) fg.fn.pOutSetHdrMetadataEXT(g_vk.dev, 1, &sc, meta);
}

// ODYSSEY_FG_SHOT=<n> (tests): the n-th generated frame, as made -> build/fg_shot.png
static struct { long n; VkBuffer buf; VmaAllocation mem; VmaAllocationInfo info; uint32_t w, h; uint64_t at; bool taken; } fg_shot = {-1};
static void fg_shot_copy(const ffxDispatchDescFrameGeneration *p) {
    if (fg_shot.n < 0) { const char *e = getenv("ODYSSEY_FG_SHOT"); fg_shot.n = e ? atol(e) : 0; }
    if (!fg_shot.n || --fg_shot.n) return;
    uint32_t w = p->outputs[0].description.width, h = p->outputs[0].description.height;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)w * h * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &fg_shot.buf, &fg_shot.mem, &fg_shot.info) != VK_SUCCESS) return;
    VkImage img = (VkImage)(uintptr_t)p->outputs[0].resource;
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(p->commandList, &d);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(p->commandList, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fg_shot.buf, 1, &c);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier2(p->commandList, &d);
    fg_shot.w = w, fg_shot.h = h, fg_shot.at = fg.id, fg_shot.taken = true;
}
static void fg_shot_save(void) {  // (a few presents later: the copy is done)
    if (!fg_shot.taken || fg.id < fg_shot.at + 8) return;
    fg_shot.taken = false;
    uint8_t *px = fg_shot.info.pMappedData;
    bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM;
    for (uint64_t i = 0; i < (uint64_t)fg_shot.w * fg_shot.h; i++) {
        if (bgr) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
        px[i * 4 + 3] = 255;
    }
    vk_save_png("build/fg_shot.png", px, fg_shot.w, fg_shot.h);
    LOG("[fg] generated frame %llu saved: build/fg_shot.png\n", (unsigned long long)fg_shot.at);
}

static ffxReturnCode_t fg_generate(ffxDispatchDescFrameGeneration *p, void *user) {
    (void)user;
    if (!fg.fg_ctx) return FFX_API_RETURN_ERROR;
    ffxReturnCode_t r = fsr.dispatch(&fg.fg_ctx, &p->header);
    if (!r) fg_shot_copy(p);
    return r;
}

static void fg_configure(bool on) {
    if (!fg.fg_ctx) return;
    struct ffxConfigureDescFrameGeneration c = {.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION,
        .swapChain = (void *)fg.sc, .frameGenerationCallback = fg_generate, .frameGenerationEnabled = on,
        .allowAsyncWorkloads = false, .generationRect = {0, 0, (int)fg.dw, (int)fg.dh}, .frameID = fg.id};
    if (fg.plain && fg.plain_id == fg.id + 1) c.HUDLessColor = resource(fg.plain, g_vk.sc_format, fg.dw, fg.dh, false);
    ffxReturnCode_t r = fsr.configure(&fg.fg_ctx, &c.header);
    static int nlog;
    if (r && nlog++ < 5) LOG("[fg] configure failed: %u\n", r);
}

void vk_fg_prepare(VkCommandBuffer cb, const FgFrame *f) {
    if (!fg.sc_ctx || fg.failed) return;
    uint32_t dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
    uint32_t mw = f->w > dw ? f->w : dw, mh = f->h > dh ? f->h : dh;  // (dynamic resolution: one context for all its sizes)
    if (fg.fg_ctx && (fg.dw != dw || fg.dh != dh || f->w > fg.rw || f->h > fg.rh)) fg_release_context();
    if (!fg.fg_ctx) {
        struct ffxCreateBackendVKDesc backend = {.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK,
            .deviceContext = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr}};
        struct ffxCreateContextDescFrameGenerationVersion ver = {
            .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header}, .version = FFX_FRAMEGENERATION_VERSION};
        struct ffxCreateContextDescFrameGeneration d = {.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &ver.header},
            .flags = 0, .displaySize = {dw, dh}, .maxRenderSize = {mw, mh}, .backBufferFormat = surface_format(g_vk.sc_format)};
        ffxReturnCode_t r = fsr.create(&fg.fg_ctx, &d.header, NULL);
        if (r) {
            LOG("[fg] frame generation context failed: %u\n", r);
            fg.fg_ctx = NULL;
            fg.failed = true;
            return;
        }
        fg.dw = dw, fg.dh = dh, fg.rw = mw, fg.rh = mh;
        struct ffxQueryGetProviderVersion provider = {.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION};
        fsr.query(&fg.fg_ctx, &provider.header);
        LOG("[fg] frame generation: render %ux%u, display %ux%u, provider %s\n", f->w, f->h, dw, dh,
            provider.versionName ? provider.versionName : "unknown");
    }
    fg_configure(true);
    struct ffxDispatchDescFrameGenerationPrepareV2 p = {.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2,
        .frameID = fg.id, .commandList = cb, .renderSize = {f->w, f->h}, .jitterOffset = {f->jitter[0], f->jitter[1]},
        .motionVectorScale = {1, 1}, .frameTimeDelta = f->dt_ms, .reset = f->reset, .cameraNear = f->near_z,
        .cameraFar = f->far_z, .cameraFovAngleVertical = f->fov_y, .viewSpaceToMetersFactor = 0.01f,
        .depth = resource(f->depth, VK_FORMAT_D32_SFLOAT, f->w, f->h, false),
        .motionVectors = resource(f->motion, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, false)};
    Fsr3Frame layouts = {.color = f->motion, .depth = f->depth, .motion = f->motion};  // (the inputs read: shader-read layout)
    input_layouts(cb, &layouts, true);
    ffxReturnCode_t r = fsr.dispatch(&fg.fg_ctx, &p.header);
    input_layouts(cb, &layouts, false);
    if (r) { static int nlog; if (nlog++ < 5) LOG("[fg] prepare failed: %u\n", r); return; }
    fg.prepared = fg.id + 1;
}

// (exec.c fg_keep_plain, once a frame, after vk_fg_prepare) the picture the HUD and the overlays then go over. It is left
// ready to be read; the next frame's draw into it comes after AMD's work on the same queue. ODYSSEY_FG_PLAIN=0: as before.
void vk_fg_plain(VkCommandBuffer cb, VkImage image) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ODYSSEY_FG_PLAIN"); on = !e || atoi(e) != 0; }
    if (!on) return;
    fg.plain = image, fg.plain_id = fg.id + 1;
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

VkResult vk_fg_present(VkQueue q, const VkPresentInfoKHR *pi) {
    // (no depth / motion for this frame: shown as it is. Else once more, now with the picture without the HUD)
    if (fg.prepared != fg.id + 1) fg_configure(false);
    else if (fg.plain_id == fg.id + 1) fg_configure(true);
    VkResult r = fg.fn.pOutQueuePresentKHR(q, pi);
    fg.id++;
    fg_shot_save();
    fg.st_gen += fg.prepared == fg.id;  // (frames presented with generation on)
    uint64_t now = plat_now_ns();
    if (!fg.st_t0) fg.st_t0 = now, fg.st_id0 = fg.id, fg.st_gen0 = fg.st_gen;
    if (now - fg.st_t0 >= 5000000000ull && fg.fn.pOutGetLastPresentCountFFXAPI) {  // (every 5 s: what reached the screen)
        uint64_t shown = fg.fn.pOutGetLastPresentCountFFXAPI(fg.sc);
        double s = (now - fg.st_t0) / 1e9, n = (double)(fg.id - fg.st_id0);
        LOG("[fg] %.1f s: %.1f FPS rendered (%.0f%% with frame generation), %.1f FPS presented\n", s, n / s,
            n > 0 ? 100.0 * (fg.st_gen - fg.st_gen0) / n : 0.0, fg.st_shown0 && shown >= fg.st_shown0 ? (shown - fg.st_shown0) / s : 0.0);
        atomic_store(&fg.shown, fg.st_shown0 && shown >= fg.st_shown0 ? (uint32_t)((shown - fg.st_shown0) / s * 10 + 0.5) : 0);
        fg.st_t0 = now, fg.st_id0 = fg.id, fg.st_shown0 = shown, fg.st_gen0 = fg.st_gen;
    }
    return r;
}
#endif
#endif
