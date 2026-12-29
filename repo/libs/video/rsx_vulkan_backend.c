/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan by dlopen, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL2 + swapchain; a present blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4) -- the stage names in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Deliberately synchronous: every clear, draw and present is one one-shot
 * command buffer, submitted and waited on. Slow and trivially correct; it is
 * what lets the engine's submit_and_wait and staging reuse cost nothing, and
 * batching is the first thing to change once correctness is settled.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces.
 */

#if !defined(_WIN32) || defined(PS3_MINGW)

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "rsx_vulkan_backend.h"
#include "rsx_vk_fps_hud.h"
#include "rsx_vk_bench.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "rsx_async_backend.h"
#include "ps3emu/ps3_ftrace.h"
#include "ps3emu/log_first.h"
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"
#include "vulkan/rsx_vk_depth_argb_comp.spv.h"
#include "vulkan/rsx_vk_edges_comp.spv.h"
#include "vulkan/rsx_vk_warp_comp.spv.h"
#include "vulkan/rsx_vk_scale_comp.spv.h"

/* SDL2 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>

#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef PS3_MINGW
#define PS3_RENAME ps3_mingw_rename
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
#else
#define PS3_RENAME rename
#define O_BINARY 0
#endif

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core only)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreateComputePipelines) X(vkCmdDispatch) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdClearAttachments) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetDepthBounds) \
    X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage) \
    X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) \
    X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdFillBuffer)
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    VkImageView    dview;          /* depth targets: the depth alone, to be read in a shader */
    VkImageView    sview;          /* and the stencil alone: the numbers of the objects */
} vk_image;

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */
#define VK_FPS_HUD_MAX_REGIONS (7 * RSX_VK_FPS_H * ((RSX_VK_FPS_W + 1) / 2))

typedef struct vk_state {
    void*            lib;
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    VkPipelineCache  pso_cache;
    char             pso_path[1024];
    u32              pso_generation;  /* incremented from the FIFO/renderer */
    u32              pso_saved;       /* main host pump or backend shutdown */
    u32              pso_next_ms;
    int              pso_readonly;
    int              pso_stats;
    int              reuse_graphics_bind;
    int              bind_stats;
    int              fuse_guest_readback;
    u64              bind_draws, bind_reused;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT or fallback         */
    VkFormat         depth_format;
    VkImageAspectFlags depth_aspect;  /* DEPTH, plus STENCIL if it has one  */

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    /* Guest path only: each unit's sampler, built from its wrap, filter and
     * LOD registers (the fallback path keeps `sampler`, the null backend's
     * nearest + repeat). Cached by register value; VK_NULL_HANDLE = use
     * `sampler`. */
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    /* A present records and submits on its own pool, command buffer and
     * fences, so its second half can run on a host thread of its own while
     * the FIFO walker records the next frame (rsx_vulkan_backend.h,
     * present_begin/_finish). The queue is shared, and Vulkan wants every
     * vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle on it externally
     * synchronised: queue_mu. present_mu keeps the present's own objects to
     * one present at a time, which matters when a flip in the command stream
     * presents on the walker's thread while a host thread finishes the last. */
    VkCommandPool    present_pool;
    /* MotorStorm port: a ring of VK_PRES_RING presents, so a present no longer
     * waits for the GPU. A slot's fence is waited only when the slot comes round
     * again (or for a frame dump / readback, PS3RECOMP_VK_READBACK=1). */
#define VK_PRES_RING 3
    VkCommandBuffer  present_cmd;     /* = pres_cmd[pres_slot]                  */
    VkFence          present_fence;   /* = pres_fence[pres_slot]                */
    VkCommandBuffer  pres_cmd[VK_PRES_RING];
    VkFence          pres_fence[VK_PRES_RING];   /* the copy / engine blit      */
    VkCommandBuffer  win_cmd[VK_PRES_RING];
    VkFence          win_fence[VK_PRES_RING];    /* the blit into the swapchain */
    VkSemaphore      win_acq[VK_PRES_RING];
    u32              pres_slot, win_slot;
    int              pres_rb;         /* this present copies the frame back     */
    int              readback_always; /* PS3RECOMP_VK_READBACK=1 / headless      */
    VkPresentModeKHR present_mode;
    int              present_inflight;/* copy submitted, not yet finished      */
    int              present_split;   /* inside rsx_vulkan_backend_present_begin */
    int              present_order;   /* the walker's next command buffer waits */
    pthread_mutex_t  queue_mu;
    pthread_mutex_t  present_mu;

    /* Optional window (PS3RECOMP_VK_WINDOW=1). Rendering stays offscreen
     * either way -- readback and the tests are unchanged -- and a present
     * additionally blits the frame into the window's swapchain. */
    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              depth_bounds_ok; /* depthBounds enabled                */
    int              ext_formats_ok;  /* shaderStorageImageExtendedFormats  */
    int              count_ok;        /* occlusionQueryPrecise enabled      */
    int              indep_blend_ok;  /* independentBlend: per-target MRT state */
    float            max_sampler_anisotropy;
    float            sampler_anisotropy; /* 1.0 means disabled; fixed at device init */
    u32              max_dim;         /* maxImageDimension2D of the device  */
    int              windowed;
    volatile int     sc_resize;   /* MotorStorm port: window resized / fullscreen toggled */
    SDL_Window*      window;
    volatile int     screen_hz;   /* MotorStorm port: of the screen the window is on */
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    VkFormat         sc_format;
    VkQueue          queue2;          /* the in-between frames' own, of the same family; null: none */
    u32              sc_count;
    VkImage          sc_images[8];
    /* Constant transfer-source atlas; dynamic text only changes CPU-side
     * copy regions, so swapchain frames can all read it in parallel. */
    vk_buffer        hud_atlas;
    uint16_t         hud_mask[RSX_VK_FPS_NGLYPHS][RSX_VK_FPS_H];
    VkBufferImageCopy hud_regions[VK_FPS_HUD_MAX_REGIONS];
    u32              hud_region_count, hud_ms, hud_frames, hud_last_present;
    int              hud_enabled, hud_format_ok, hud_started;   /* enabled: 0 off, 1 counter, 2 panel (F9) */
    vk_buffer        bench_buf[BENCH_BUFS];
    int              bench_now, bench_bgr, bench_big;           /* bench_now: the buffer to show, -1 = none yet */
    int              hud_value, hud_region_value, hud_x, hud_y;
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;

    const rsx_state* state;           /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
    u32              dump_every;       /* write every nth presented frame */
} vk_state;

static vk_state s_vk;

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* The translated SPIR-V cache is separate. This optional cache contains
 * driver-specific pipeline data and never changes a descriptor or shader. */
#define VK_PSO_CACHE_LIMIT (64u * 1024u * 1024u)
#define VK_PSO_HEADER_BYTES (16u + VK_UUID_SIZE)

static u32 vk_pso_le32(const u8* b)
{
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

static u8* vk_pso_read(const VkPhysicalDeviceProperties* props, size_t* size)
{
    const int fd = open(s_vk.pso_path, O_RDONLY | O_BINARY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return NULL;
    FILE* in = fdopen(fd, "rb");
    if (!in) { close(fd); return NULL; }
    struct stat st;
    u8 hdr[VK_PSO_HEADER_BYTES];
    u8* data = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) &&
        st.st_size >= (off_t)sizeof hdr && st.st_size <= VK_PSO_CACHE_LIMIT &&
        fread(hdr, 1, sizeof hdr, in) == sizeof hdr &&
        vk_pso_le32(hdr) == sizeof hdr &&
        vk_pso_le32(hdr + 4) == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
        vk_pso_le32(hdr + 8) == props->vendorID && vk_pso_le32(hdr + 12) == props->deviceID &&
        !memcmp(hdr + 16, props->pipelineCacheUUID, VK_UUID_SIZE)) {
        const size_t n = (size_t)st.st_size;
        data = (u8*)malloc(n);
        if (data) {
            memcpy(data, hdr, sizeof hdr);
            if (fread(data + sizeof hdr, 1, n - sizeof hdr, in) == n - sizeof hdr)
                *size = n;
            else { free(data); data = NULL; }
        }
    }
    fclose(in);
    if (!data) VK_LOG("pipeline cache file ignored (invalid or unreadable)\n");
    return data;
}

static void vk_pso_init(void)
{
    const char* stats = getenv("VK_PSO_STATS");
    s_vk.pso_stats = stats && !strcmp(stats, "1");
    const char* dir = getenv("PS3RECOMP_VK_PIPELINE_CACHE");
    if (!dir || !*dir) return;
    const char* ro = getenv("PS3RECOMP_VK_PIPELINE_CACHE_RO");
    s_vk.pso_readonly = ro && !strcmp(ro, "1");
    VkPhysicalDeviceProperties props;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &props);
    static const char hex[] = "0123456789abcdef";
    char uuid[VK_UUID_SIZE * 2 + 1];
    for (u32 i = 0; i < VK_UUID_SIZE; ++i) {
        uuid[2 * i] = hex[props.pipelineCacheUUID[i] >> 4];
        uuid[2 * i + 1] = hex[props.pipelineCacheUUID[i] & 15];
    }
    uuid[sizeof uuid - 1] = '\0';
    const int n = snprintf(s_vk.pso_path, sizeof s_vk.pso_path, "%s/%08x-%08x-%08x-%s.bin",
                           dir, props.vendorID, props.deviceID, props.driverVersion, uuid);
    if (n < 0 || (size_t)n >= sizeof s_vk.pso_path) {
        VK_LOG("pipeline cache path too long; disabled\n");
        return;
    }
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    size_t loaded = 0;
    u8* data = vk_pso_read(&props, &loaded);
    ci.initialDataSize = loaded;
    ci.pInitialData = data;
    VkResult rc = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_vk.pso_cache);
    free(data);
    if (rc != VK_SUCCESS && loaded) {
        ci.initialDataSize = loaded = 0;
        ci.pInitialData = NULL;
        rc = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_vk.pso_cache);
    }
    if (rc != VK_SUCCESS) {
        s_vk.pso_cache = VK_NULL_HANDLE;
        VK_LOG("pipeline cache disabled (VkResult %d)\n", (int)rc);
        return;
    }
    s_vk.pso_next_ms = SDL_GetTicks();
    VK_LOG("pipeline cache: loaded %zu bytes%s\n", loaded,
           s_vk.pso_readonly ? " (no disk writes)" : "");
}

static void vk_pso_checkpoint(int final)
{
    if (!s_vk.pso_cache || s_vk.pso_readonly) return;
    const u32 gen = __atomic_load_n(&s_vk.pso_generation, __ATOMIC_ACQUIRE);
    if (gen == s_vk.pso_saved) return;
    const u32 now = SDL_GetTicks();
    if (!final && !SDL_TICKS_PASSED(now, s_vk.pso_next_ms)) return;
    s_vk.pso_next_ms = now + 10000u;
    const u64 t0 = s_vk.pso_stats ? ps3_ft_now() : 0;
    size_t size = 0;
    /* With flags=0 Vulkan internally synchronizes access. If creation grows
     * the cache between these calls, keep our previous complete snapshot. */
    if (pvkGetPipelineCacheData(s_vk.device, s_vk.pso_cache, &size, NULL) != VK_SUCCESS)
        return;
    if (size <= VK_PSO_HEADER_BYTES || size > VK_PSO_CACHE_LIMIT) {
        if (s_vk.pso_stats) VK_LOG("pipeline cache: no usable snapshot (%zu bytes)\n", size);
        s_vk.pso_saved = gen;
        return;
    }
    u8* data = (u8*)malloc(size);
    if (!data) return;
    const VkResult rc = pvkGetPipelineCacheData(s_vk.device, s_vk.pso_cache, &size, data);
    int saved = 0;
    if (rc == VK_SUCCESS && size > VK_PSO_HEADER_BYTES) {
        char temp[sizeof s_vk.pso_path + sizeof ".tmp.XXXXXX"];
        snprintf(temp, sizeof temp, "%s.tmp.XXXXXX", s_vk.pso_path);
        int fd = mkstemp(temp);
        if (fd >= 0) {
            FILE* out = fdopen(fd, "wb");
            if (out) {
                const int wrote = fwrite(data, 1, size, out) == size;
                const int closed = fclose(out) == 0;
                if (wrote && closed && !PS3_RENAME(temp, s_vk.pso_path)) saved = 1;
            } else close(fd);
            if (!saved) unlink(temp);
        }
    }
    free(data);
    if (saved) s_vk.pso_saved = gen;
    if (s_vk.pso_stats)
        VK_LOG("pipeline cache: %s %zu bytes in %.3f ms\n",
               saved ? "saved" : "kept previous; attempted", size,
               (double)(ps3_ft_now() - t0) / 1e6);
}

enum { VK_PSO_FIXED, VK_PSO_GUEST, VK_PSO_ENGINE, VK_PSO_DEPTH };
static u64 vk_pso_start(void)
{
    return (s_vk.pso_stats || PS3_FT_ON()) ? ps3_ft_now() : 0;
}

static VkResult vk_pso_done(u64 t0, u32 path, u32 identity, u32 variant, VkResult rc)
{
    if (rc == VK_SUCCESS && s_vk.pso_cache && !s_vk.pso_readonly)
        __atomic_add_fetch(&s_vk.pso_generation, 1u, __ATOMIC_RELEASE);
    if (t0) {
        const u64 t1 = ps3_ft_now();
        if (PS3_FT_ON()) ps3_ft_span(PS3_FT_VK_PSO, path, identity, variant, t0, t1);
        if (s_vk.pso_stats)
            VK_LOG("pso path=%u id=%u variant=%u result=%d ns=%llu\n",
                   path, identity, variant, (int)rc, (unsigned long long)(t1 - t0));
    }
    return rc;
}

static VkResult vk_pso_graphics(const VkGraphicsPipelineCreateInfo* ci, VkPipeline* pipe,
                                u32 path, u32 identity, u32 variant)
{
    const u64 t0 = vk_pso_start();
    return vk_pso_done(t0, path, identity, variant,
                       pvkCreateGraphicsPipelines(s_vk.device, s_vk.pso_cache, 1, ci, NULL, pipe));
}

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
static int vk_load_library(void)
{
    #ifdef _WIN32
    static const char* names[] = { "vulkan-1.dll" };
#else
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
#endif
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen %s: %s)\n", names[0], dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
    if (!pvkGetInstanceProcAddr) { VK_LOG("libvulkan has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else the first discrete GPU,
 * else integrated, else anything that is not a CPU rasteriser, else whatever
 * is there (llvmpipe/lavapipe on a GPU-less CI runner).
 * -------------------------------------------------------------------------*/
static int vk_device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return 1;
    }
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1, any = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        const int rank = vk_device_rank(p.deviceType);
        if (rank > best_rank) { any = (int)i; best_rank = rank; }
        if (forced) {
            /* A number is the index above; anything else is matched against the
             * device name, case-insensitively (MotorStorm port: the launcher passes
             * the name, because vulkaninfo's order is not always this one). */
            const int numeric = forced[0] >= '0' && forced[0] <= '9';
            int match = numeric ? (u32)atoi(forced) == i : 0;
            if (!numeric) {
                char a[256], b[256]; size_t k;
                for (k = 0; forced[k] && k < 255; k++) a[k] = (char)tolower((unsigned char)forced[k]);
                a[k] = 0;
                for (k = 0; p.deviceName[k] && k < 255; k++) b[k] = (char)tolower((unsigned char)p.deviceName[k]);
                b[k] = 0;
                match = strstr(b, a) != NULL;
            }
            if (match) { best = (int)i; break; }
        }
    }
    if (best < 0) {
        if (any < 0) { VK_LOG("no device with a graphics queue\n"); return -1; }
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device: the best one instead\n", forced);     /* a card that was replaced, another driver's name */
        best = any;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    /* Vulkan guarantees 4096; the engine's targets and textures may use what
     * the device really has (a title's 4608-wide target on RADV). */
    s_vk.max_dim = p.limits.maxImageDimension2D >= 4096u ? p.limits.maxImageDimension2D : 4096u;
    s_vk.max_sampler_anisotropy = p.limits.maxSamplerAnisotropy;
    VK_LOG("using device %d: %s\n", best, p.deviceName);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem), "vkAllocateMemory(image)");
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, 0), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    return 0;
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static void vk_present_wait_gpu(void);
static int vw_want(void);            /* rsx_vk_warp.inc */
static int vw_running(void);
static int vw_numbers(void);
enum { AA_OFF, AA_EDGES, AA_SMAA, AA_FSR };
static int aa_mode(void);            /* rsx_vk_aa.inc */
static void aa_batch_done(u32 lane);
static int aa_jitter(u32 depth, const rsx_be_render_state* rs, float* x, float* y);
static void vw_shutdown(void);
static int vw_tagged(const rsx_be_render_state* rs, u32 rt_count);

/* VK_DRAW_BATCH (vk_eng_draw): operations since the last synchronous flush,
 * including any submitted prefix. Anything that destroys an object or reads
 * results flushes them first, so everything else keeps the invariant that
 * all earlier work has completed. */
static u32 s_eb_pending;
/* Render-pass merging (batched draws; VK_RP_MERGE=0 turns it off): a batched
 * draw leaves its render pass open, and the next one into the same render pass
 * and framebuffer records straight into it -- no full memory barrier, no
 * image barriers, no end/begin. Draws inside one render pass instance are
 * ordered by the rasterization-order guarantee, which covers blending and
 * depth testing against earlier draws. Before ANY other command is recorded
 * (copy, clear, blit, upload, snapshot, submit) the pass is closed with
 * vk_rp_close(), so everything outside draws keeps the old ordering. With a
 * barrier before every draw the GPU ran them strictly one at a time, ~17 us
 * each on a desktop GPU: the FIFO thread then waited ~8.5 ms per 512 draws. */
/* open is set only for an existing merged pass in the current command
 * buffer. vk_begin and vk_rp_close clear it before the binding can be stale. */
static struct {
    int open;
    VkRenderPass rp;
    VkFramebuffer fb;
    VkPipeline bound_pipe;
    u32 w, h;
} s_rpo;
static void vk_rp_close(void);
static void vk_dac_batch_done(u32 lane);   /* depth_as_color: the batch's sets are free again */
static int vk_eng_flush_line(int line);
#define vk_eng_flush() vk_eng_flush_line(__LINE__)
/* MotorStorm port: batches in flight. A batch used to end with a wait for the GPU, because its
 * rings, sets, command buffers and the images it retired exist once: ~40% of what the backend thread
 * did in a race. Each lane has its own; vk_eng_next() submits the open batch and goes on in the next
 * lane, waiting only when that one is still on the GPU. vk_eng_flush() is as before: everything ever
 * submitted is complete on return. VK_LANES=1 restores the wait after every batch. */
#define VK_LANES_MAX 4u
static u32 s_lane, s_lanes = 1;      /* the open one, how many there are */
static u32 s_flying;                 /* bit per lane: submitted, not known to be complete */
static u64 s_batch = 1, s_batch_done;    /* number of the open batch; all up to here are complete */
/* What this command buffer already has set (dynamic state, buffers, set): not said twice. */
static struct { int vp, sc, st, bias, bounds; VkViewport v; VkRect2D s; u32 stencil; float b[2], z[2];
                VkBuffer vb, ib; VkDeviceSize vo, io; VkDescriptorSet set; VkPipelineLayout pl; u32 off[2]; } s_said;
static void vk_said_nothing(void) { memset(&s_said, 0, sizeof s_said); }
static void vk_eng_keep_free(void);
static int vk_eng_next_line(int line);
#define vk_eng_next() vk_eng_next_line(__LINE__)
static int vk_busy(void) { return s_eb_pending || s_flying; }
static int vk_eb_active(void);       /* batching decided on and on */
static int vk_eb_on(void);           /* decides it */
/* MotorStorm port: targets and textures created inside the open batch. */
static int vk_batch_create(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_BATCH_CREATE"); on = !(e && *e == '0'); }
    return on;
}
static u32 vk_eb_max(void);
static void vk_eb_recorded(void);   /* one more command in the open batch */
static void vk_eb_release(void);    /* engine shutdown: rings and pool */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes);   /* -2: not batched, do it the old way */

/* Images released while a batch is open (feedback copies' crossbar views,
 * replaced depth conversions, retired textures) used to flush the batch -- a
 * GPU wait each, ~2000 per 20 s in a MotorStorm race. Commands already
 * recorded may still use them, so they wait here and are destroyed once the
 * batch has completed (vk_zombies_reap, after every flush). VK_DEFER_DESTROY=0
 * restores the flush. */
#define VK_ZOMBIES 512
static vk_image s_zombies[VK_LANES_MAX][VK_ZOMBIES];
static u32 s_zombie_n[VK_LANES_MAX];
static void vk_destroy_image_idle(vk_image* im);
/* The lane's fence was signalled, and with it everything submitted earlier, presents included. */
static void vk_zombies_reap(u32 lane)
{
    const u32 n = s_zombie_n[lane];
    s_zombie_n[lane] = 0;
    for (u32 i = 0; i < n; i++) vk_destroy_image_idle(&s_zombies[lane][i]);
}

static void vk_destroy_image(vk_image* im)
{
    static int defer = -1;
    if (defer < 0) { const char* e = getenv("VK_DEFER_DESTROY"); defer = !(e && *e == '0'); }
    if (vk_busy() && defer && (im->img || im->view)) {
        if (s_zombie_n[s_lane] == VK_ZOMBIES) vk_eng_flush();     /* reaps them all */
        else { s_zombies[s_lane][s_zombie_n[s_lane]++] = *im; memset(im, 0, sizeof *im); return; }
    }
    if (vk_busy()) vk_eng_flush();
    /* Never under a present's copy that may still read it. */
    if (im->img) vk_present_wait_gpu();
    vk_destroy_image_idle(im);
}

static void vk_destroy_image_idle(vk_image* im)
{
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->dview) pvkDestroyImageView(s_vk.device, im->dview, NULL);
    if (im->sview) pvkDestroyImageView(s_vk.device, im->sview, NULL);
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    if (im->mem)  pvkFreeMemory(s_vk.device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    /* A buffer the GPU only copies into is one the CPU reads back, and the
     * first coherent type is usually write-combined and uncached (RADV's
     * GTT): there the readback memcpy was 82% of the FIFO thread's time in
     * Twisted Metal. Take a cached type for it when there is one; reads
     * invalidate, so a non-coherent one is fine. */
    const VkMemoryPropertyFlags cached = vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const int readback = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (readback && vk_find_memory_type(req.memoryTypeBits, cached | coh, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer only the GPU touches (copies through it stay in VRAM). */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) { VK_LOG("no memory for a device buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(device buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    b->ptr = NULL; b->coherent = 0; b->size = size;
    return 0;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    if (vk_busy() && b->buf) vk_eng_flush();
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Host writes to non-coherent memory need a flush; there is no
 * vkFlushMappedMemoryRanges loaded, so writes only ever go to coherent
 * buffers (every desktop/L4T driver exposes one). Reads invalidate. */
static VkResult vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return VK_SUCCESS;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    return pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * One-shot command submission
 *
 * The queue is shared with the present (see present_mu in vk_state), so every
 * operation on it goes through these.
 * -------------------------------------------------------------------------*/
static VkResult vk_queue_submit(const VkSubmitInfo* si, VkFence fence)
{
    /* Include host queue-lock contention, but not the later fence wait. */
    const uint64_t ft_submit = ps3_ft_rsx_every() ? ps3_ft_now() : 0;
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueueSubmit(s_vk.queue, 1, si, fence);
    pthread_mutex_unlock(&s_vk.queue_mu);
    if (ft_submit) ps3_ft_rsx_stage(PS3_FT_RSX_VK_SUBMIT, 1, ft_submit);
    return r;
}

static VkResult vk_queue_present(const VkPresentInfoKHR* pi)
{
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, pi);
    pthread_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static void vk_device_idle(void)
{
    if (!s_vk.device || !pvkDeviceWaitIdle) return;
    pthread_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    pthread_mutex_unlock(&s_vk.queue_mu);
}

/* A full execution and memory dependency on everything submitted before
 * this command buffer, the present's copy included. */
static void vk_cmd_after_everything(VkCommandBuffer cb)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

/* VK_GPU_TIMES=<pictures>: where the video card's time goes. Every pass stands behind a full barrier, so
 * the time from one mark to the next belongs to the first; "idle" is the wait for the next submission.
 * Printed per shown picture: ms, times, draws. VK_GPU_TIMES_BY=<directory>: passes apart by the pixel program
 * of their first draw, the text of each program in <directory>/<its number>.hlsl, and
 * 300 marks in their order after every report. The query pool lives until
 * the process ends. */
#define VK_GT_N 8192u
typedef struct { const char* what; u16 w, h, n; u32 ps, draws; } vk_gt_label;
static struct {
    int every; VkQueryPool pool; u32 at, read, pics; double ns; u64 last;
    vk_gt_label lab[VK_GT_N];
    struct { vk_gt_label l; double ms; u32 times; } sum[256]; u32 n_sum;
    const char* by; u32 trace;             /* passes of one picture still to print in their order */
} s_gt = { .every = -1 };
static void vk_gt_read(u32 until)
{
    for (; (s32)(until - s_gt.read) > 0; s_gt.read++) {
        const u32 q = s_gt.read & (VK_GT_N - 1u);
        u64 t = 0;
        if (pvkGetQueryPoolResults(s_vk.device, s_gt.pool, q, 1, sizeof t, &t, sizeof t, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) { s_gt.last = 0; continue; }
        const vk_gt_label* l = &s_gt.lab[(q - 1u) & (VK_GT_N - 1u)];
        if (s_gt.trace && s_gt.last && t >= s_gt.last) {
            s_gt.trace--;
            fprintf(stderr, "[gpu one] %7.3f ms %3u draws  %s %ux%u:%u %08X\n", (double)(t - s_gt.last) * s_gt.ns / 1e6, l->draws, l->what, l->w, l->h, l->n, l->ps);
        }
        if (s_gt.last && t >= s_gt.last) {
            u32 i = 0;
            while (i < s_gt.n_sum && !(s_gt.sum[i].l.what == l->what && s_gt.sum[i].l.w == l->w && s_gt.sum[i].l.h == l->h && s_gt.sum[i].l.n == l->n && s_gt.sum[i].l.ps == l->ps)) i++;
            if (i == s_gt.n_sum && i < 256u) { memset(&s_gt.sum[i], 0, sizeof s_gt.sum[i]); s_gt.sum[i].l = *l; s_gt.sum[i].l.draws = 0; s_gt.n_sum++; }
            if (i < 256u) { s_gt.sum[i].ms += (double)(t - s_gt.last) * s_gt.ns / 1e6; s_gt.sum[i].times++; s_gt.sum[i].l.draws += l->draws; }
        }
        s_gt.last = t;
    }
}
static void vk_gt_mark(const char* what, u32 w, u32 h, u32 n)
{
    if (!s_gt.every) return;
    if (s_gt.every < 0) {
        const char* e = getenv("VK_GPU_TIMES");
        s_gt.every = e ? atoi(e) : 0;
        if (s_gt.every <= 0) { s_gt.every = 0; return; }
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
        s_gt.ns = p.limits.timestampPeriod;
        VkQueryPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = VK_GT_N };
        if (pvkCreateQueryPool(s_vk.device, &ci, NULL, &s_gt.pool) != VK_SUCCESS) { s_gt.every = 0; return; }
    }
    if (s_gt.at - s_gt.read > VK_GT_N * 3u / 4u) vk_gt_read(s_gt.at - VK_GT_N / 2u);
    const u32 q = s_gt.at++ & (VK_GT_N - 1u);
    pvkCmdResetQueryPool(s_vk.cmd, s_gt.pool, q, 1);
    pvkCmdWriteTimestamp(s_vk.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_gt.pool, q);
    s_gt.lab[q] = (vk_gt_label){ what, (u16)w, (u16)h, (u16)n, 0, 0 };
}
static void vk_gt_picture(void)
{
    if (s_gt.every <= 0 || (int)++s_gt.pics < s_gt.every) return;
    double all = 0;
    for (u32 i = 0; i < s_gt.n_sum; i++) all += s_gt.sum[i].ms;
    fprintf(stderr, "[gpu] %.2f ms per picture\n", all / s_gt.pics);
    for (u32 k = 0; k < (s_gt.by ? 32u : 16u); k++) {
        u32 b = 0;
        for (u32 i = 1; i < s_gt.n_sum; i++) if (s_gt.sum[i].ms > s_gt.sum[b].ms) b = i;
        if (!s_gt.n_sum || s_gt.sum[b].ms <= 0) break;
        fprintf(stderr, "[gpu]   %6.3f ms %5.1f x %5.0f draws  %s %ux%u:%u %08X\n", s_gt.sum[b].ms / s_gt.pics, (double)s_gt.sum[b].times / s_gt.pics,
                (double)s_gt.sum[b].l.draws / s_gt.pics, s_gt.sum[b].l.what, s_gt.sum[b].l.w, s_gt.sum[b].l.h, s_gt.sum[b].l.n, s_gt.sum[b].l.ps);
        s_gt.sum[b].ms = 0;
    }
    s_gt.n_sum = 0; s_gt.pics = 0;
    if (s_gt.by) s_gt.trace = 300u;
}

/* The number of a pixel program in that list, 0 when nobody asks. */
static u32 vk_fnv1a32(const u8* p, u32 n);
static u32 vk_gt_program(const char* hlsl, const char* scaled)
{
    static int asked;
    if (!asked) { asked = 1; s_gt.by = getenv("VK_GPU_TIMES_BY"); }
    if (!s_gt.by || !*s_gt.by) return 0;
    const u32 id = vk_fnv1a32((const u8*)hlsl, (u32)strlen(hlsl));
    char path[400];
    snprintf(path, sizeof path, "%s/%08X.hlsl", s_gt.by, id);
    FILE* const f = fopen(path, "w");
    if (f) { fputs(scaled ? scaled : hlsl, f); fclose(f); }
    return id;
}

static int vk_begin(void)
{
    if (s_eb_pending) vk_eng_next();
    s_rpo.open = 0;                 /* a fresh buffer has no pass open */
    vk_said_nothing();
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    /* A present's copy may still be reading the surface this frame is about
     * to draw over: order everything here after it. Set only by a present,
     * which never runs alongside the walker's recording. */
    if (s_vk.present_order || s_flying) { vk_cmd_after_everything(s_vk.cmd); s_vk.present_order = 0; }
    return 0;
}

/* Measure the actual fence wait, not queue recording or graphics execution. */
static VkResult vk_wait_fences(u32 count, const VkFence* fences, u32 kind, int line)
{
    const uint64_t t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    const VkResult result = pvkWaitForFences(s_vk.device, count, fences, VK_TRUE, UINT64_MAX);
    if (t0) {
        const uint64_t t1 = ps3_ft_now();
        if (t1 - t0 >= ps3_ft_min_ns())
            ps3_ft_span(PS3_FT_GPU_WAIT, 0, kind, (u32)line, t0, t1);
    }
    return result;
}

static int vk_submit_and_wait_line(int line)
{
    vk_rp_close();
    VK_CHECK(pvkEndCommandBuffer(s_vk.cmd), "vkEndCommandBuffer");
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &s_vk.fence), "vkResetFences");
    VK_CHECK(vk_queue_submit(&si, s_vk.fence), "vkQueueSubmit");
    VK_CHECK(vk_wait_fences(1, &s_vk.fence, 0, line), "vkWaitForFences");
    return 0;
}
#define vk_submit_and_wait() vk_submit_and_wait_line(__LINE__)

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image_on(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout old_layout)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    vk_barrier_image_on(s_vk.cmd, img, aspect, old_layout);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias (FILTER [12:0]) is not applied, as in Metal.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    const u64 key  = (u64)minf | ((u64)magf << 3)
                   | ((u64)(t->address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    /* With stencil first -- titles use it for shadows, reflections and UI
     * masks -- and D32 first within each group: a D32 depth aspect copies out
     * as 32-bit floats, which is what depth snapshots are built from. */
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
chosen:
    s_vk.depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
        s_vk.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
        s_vk.depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return 0;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,     /* ignored without stencil */
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vk_pso_graphics(&gci, &p, VK_PSO_FIXED, 0, 0);
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
    return rsx_hlsl_to_spirv_available() && v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    u32 n = 0;
    if (rsx_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                          s_g.log, sizeof s_g.log) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vk_pso_graphics(&gci, &p, VK_PSO_GUEST, 0, 0);
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[4] = {
        { RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES,
          both, NULL },                    /* the vertex program too: rsx_vp_apply_drawn_input */
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, s_g.ps_off, fp_len },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                             0, 1, &s_g.set, 2, (const u32[2]){ 0, 0 });
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL2 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

static void vk_window_drop(const char* why)
{
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        vk_device_idle();
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        for (u32 k = 0; k < VK_PRES_RING; k++)
            if (s_vk.win_acq[k]) { pvkDestroySemaphore(s_vk.device, s_vk.win_acq[k], NULL); s_vk.win_acq[k] = VK_NULL_HANDLE; }
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
    if (s_vk.window) {
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    s_vk.window = NULL;
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}

/* MotorStorm port: internal resolution (PS3RECOMP_RES_HEIGHT, default 720; 1080, 1440, 2160...).
 * Every colour and depth target -- and every GPU copy of one -- is created S = height/720 times
 * larger. The guest and the draw engine never see it: vk_eng_obj.w/h, viewports, scissors and
 * copy rectangles stay in guest pixels and are multiplied here, where Vulkan is called. Bytes
 * that cross to or from guest memory go through a guest-sized image (vk_res_temp). One factor for
 * all targets keeps colour/depth pairs matched. Except the small ones: a target no larger than
 * PS3RECOMP_RES_MIN (256, as RPCS3's resolution scale threshold) both ways stays as it is. Those
 * are tables, not pictures -- 128x1 with the light of a particle in every texel, 8x8, 16x16 -- and
 * a program that reads texel n finds another one in a stretched table. */
static u32 s_res_num = 1, s_res_den = 1;
/* A screen wider than 16:9 (PS3RECOMP_ASPECT=21:9, 32:9, 3440x1440...). The game goes on believing in 1280x720. While a race runs its
 * camera sees more on both sides (port/wide.cpp), and what the scene is drawn into is s_wide_num/s_wide_den times wider here: a guest
 * pixel of the scene is that much wider than tall. The display buffer is as wide, but everything drawn onto it -- the HUD, menus,
 * films -- keeps its shape and stands in the middle 16:9 of it. Only the scene's own copy covers all of it, while a race runs. */
static u32 s_wide_num = 1, s_wide_den = 1;
static int s_wide_scene;                         /* a race runs: from the game's thread */
static int vk_wide_on(void) { return s_wide_num != s_wide_den; }
static int vk_res_on(void) { return s_res_num != s_res_den || vk_wide_on(); }
static u32 RW(u32 v) { return (u32)(((u64)v * s_wide_num + s_wide_den / 2u) / s_wide_den); }
static u32 RS(u32 v) { return (u32)(((u64)v * s_res_num + s_res_den / 2u) / s_res_den); }
static u32 s_res_min = 256;
/* MotorStorm draws its scene 1240x1048 (in 1280x1080, and halves and quarters of it) and squeezes the rows into 720 for the picture.
 * Scaled like the rest, 1080p meant 1572 rows for 1048 on the screen: a third of all pixels, some 10 W of the video card, which on a
 * laptop come out of the processor's clock. Such a target gets two thirds of the scale in height, so one row of it is one row of the
 * picture. PS3RECOMP_RES_TALL=1: all the rows, as before (a little smoother on nearly level edges). */
enum { VK_SCALED, VK_ONE, VK_TALL, VK_WIDE, VK_CANVAS };   /* the last two only on a wide screen: the scene's targets; the display buffer.
                                                  * vk_eng_obj.one; depth takes the kind of the colour it is bound with */
static int s_res_tall;                           /* targets of that shape are VK_TALL */
static int vk_res_kind(u32 w, u32 h)
{
    if (w <= s_res_min && h <= s_res_min) return VK_ONE;
    if (vk_wide_on()) return w * 27u == h * 32u ? VK_WIDE : w == 1280u && h == 720u ? VK_CANVAS : VK_SCALED;
    return s_res_tall && w * 27u == h * 32u ? VK_TALL : VK_SCALED;
}
static int vk_res_short(int one) { return s_res_tall && (one == VK_TALL || one == VK_WIDE); }     /* two thirds of the rows */
/* A width, and a column of anything but the display buffer. */
static u32 RX(int one, u32 v) { return one == VK_ONE ? v : one >= VK_WIDE ? RW(RS(v)) : RS(v); }
/* Where the middle of the display buffer begins; a column there. */
static u32 vk_wide_edge(void) { return vk_wide_on() ? (RW(RS(1280u)) - RS(1280u)) / 2u : 0u; }
static u32 PX(int one, u32 v) { return one == VK_CANVAS ? vk_wide_edge() + RS(v) : RX(one, v); }
/* The same for a range: what goes from side to side of the display buffer covers all of it. */
static void vk_span(const int one, u32 full, u32 x, u32 w, u32* at, u32* n)
{
    if (one == VK_CANVAS && !x && w >= full) { *at = 0; *n = RX(one, full); return; }
    *at = PX(one, x); *n = PX(one, x + w) - *at;
}
static u32 RY(int one, u32 v)
{
    if (!vk_res_short(one)) return one == VK_ONE ? v : RS(v);
    return (u32)(((u64)v * 2u * s_res_num + 3u * s_res_den / 2u) / (3u * s_res_den));
}
static float vk_res_f(void) { return (float)s_res_num / (float)s_res_den; }
static VkImageBlit vk_res_blit(VkImageAspectFlags aspect, u32 sx, u32 sy, u32 sw, u32 sh,
                               u32 dx, u32 dy, u32 dw, u32 dh)
{
    return (VkImageBlit){
        .srcSubresource = { aspect, 0, 0, 1 },
        .srcOffsets = { { (int32_t)sx, (int32_t)sy, 0 }, { (int32_t)(sx + sw), (int32_t)(sy + sh), 1 } },
        .dstSubresource = { aspect, 0, 0, 1 },
        .dstOffsets = { { (int32_t)dx, (int32_t)dy, 0 }, { (int32_t)(dx + dw), (int32_t)(dy + dh), 1 } },
    };
}
/* "21:9", "3440x1440", "2.37"; "auto": the shape of the desktop. Between 16:9 and 4:1, else nothing changes. */
static void vk_wide_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* e = getenv("PS3RECOMP_ASPECT");
    if (!e || !*e) return;
    double w = 0, h = 0;
    if (!strcmp(e, "auto")) {
        SDL_DisplayMode dm;
        if (vk_env_on("PS3RECOMP_VK_WINDOW") && !SDL_InitSubSystem(SDL_INIT_VIDEO) && !SDL_GetDesktopDisplayMode(0, &dm)) { w = dm.w; h = dm.h; }
        else { w = 16; h = 9; }
    } else if (sscanf(e, "%lf%*[:x]%lf", &w, &h) != 2) { w = atof(e); h = 1; }
    if (w == 21 && h == 9) { w = 43; h = 18; }      /* what is sold as 21:9 */
    const double r = h > 0 ? w / h * 9.0 / 16.0 : 0;
    if (r < 1.02 || r > 2.26) { if (strcmp(e, "auto") && strcmp(e, "16:9")) VK_LOG("PS3RECOMP_ASPECT=%s: 16:9\n", e); return; }
    s_wide_num = (u32)(r * 720.0 + 0.5); s_wide_den = 720;
    VK_LOG("wide screen: %.3f to 1, %.3f of the usual width\n", w / h, r);
}
double rsx_vk_wide(void) { vk_wide_init(); return (double)s_wide_num / (double)s_wide_den; }
void rsx_vk_wide_scene(int on) { __atomic_store_n(&s_wide_scene, on, __ATOMIC_RELAXED); }
static void vk_res_init(void)
{
    const char* e = getenv("PS3RECOMP_RES_HEIGHT");
    const long h = e ? strtol(e, NULL, 10) : 720;
    const char* m = getenv("PS3RECOMP_RES_MIN");
    if (m && *m) s_res_min = (u32)strtoul(m, NULL, 10);
    s_res_num = s_res_den = 1;
    vk_wide_init();
    if (h == 720 || h <= 0) return;
    if (h < 720 || h > 4320) { VK_LOG("PS3RECOMP_RES_HEIGHT=%s ignored (720..4320)\n", e); return; }
    s_res_num = (u32)h; s_res_den = 720;
    const char* t = getenv("PS3RECOMP_RES_TALL");
    s_res_tall = h >= 1080 && !(t && *t == '1');
}

static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    const char* hud = getenv("PS3RECOMP_VK_FPS_HUD");
    s_vk.hud_enabled = hud && *hud ? atoi(hud) : 1;
    if (s_vk.hud_enabled < 0 || s_vk.hud_enabled > 2) s_vk.hud_enabled = 1;
    s_vk.bench_now = -1;
    s_vk.hud_value = -1;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    /* MotorStorm port: resizable; F11 / Alt+Enter toggle full screen (pump_messages). */
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    /* A window of the internal resolution when the desktop has room for it, else 1280x720. */
    int ww = (int)s_vk.width, wh = (int)s_vk.height;
    SDL_DisplayMode dm;
    if (vk_res_on() && (SDL_GetDesktopDisplayMode(0, &dm) || ww > dm.w || wh > dm.h)) {
        ww = (int)((u64)s_vk.width * s_res_den / s_res_num); wh = (int)(s_vk.height * s_res_den / s_res_num);
    }
    s_vk.window = SDL_CreateWindow(title && title[0] ? title : "ps3recomp",
                                   SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   ww, wh, flags);
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    unsigned n = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, NULL) || n == 0 || n > 16 ||
        !SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, s_vk.inst_exts)) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_vk.inst_ext_count = n;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
}

/* The panel. Painted on its own thread into one of a few buffers, copied into the window's picture at
 * full size on tall windows and at half size below 1800 lines. */
static pthread_mutex_t s_bench_mu = PTHREAD_MUTEX_INITIALIZER;
extern u32 cellGcm_flip_request_count(void);
static void vk_bench_painted(const uint32_t* px)
{
    pthread_mutex_lock(&s_bench_mu);
    const int i = (__atomic_load_n(&s_vk.bench_now, __ATOMIC_RELAXED) + 1) % BENCH_BUFS;
    uint32_t* const out = (uint32_t*)s_vk.bench_buf[i].ptr;
    const int big = __atomic_load_n(&s_vk.bench_big, __ATOMIC_RELAXED), step = big ? 1 : 2;
    if (out) {
        for (int y = 0; y < BENCH_H / step; y++) for (int x = 0; x < BENCH_W / step; x++) {
            uint32_t c = px[y * step * BENCH_W + x * step];
            if (!big) {
                const uint32_t* const p = px + y * 2 * BENCH_W + x * 2;
                uint32_t rb = 0, g = 0;
                for (int k = 0; k < 4; k++) { const uint32_t v = p[(k & 1) + (k >> 1) * BENCH_W]; rb += v & 0xFF00FFu; g += v & 0xFF00u; }
                c = 0xFF000000u | (rb >> 2 & 0xFF00FFu) | (g >> 2 & 0xFF00u);
            }
            if (!s_vk.bench_bgr) c = (c & 0xFF00FF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16;
            out[y * (BENCH_W / step) + x] = c;
        }
        *(volatile uint32_t*)(out + BENCH_W * BENCH_H) = (uint32_t)step;   /* how this one was painted */
        __atomic_store_n(&s_vk.bench_now, i, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_bench_mu);
}
/* A w x h picture with corners of radius r, as copies: one a row at the corners, one for the middle. */
static u32 vk_round_regions(int x, int y, int w, int h, int r, VkBufferImageCopy* out)
{
    u32 n = 0;
    for (int row = 0; row < h;) {
        const int from_edge = row < r ? row : h - 1 - row;
        int cut = 0, rows = 1;
        if (from_edge < r) { const float d = r - from_edge - 0.5f; cut = (int)(r - sqrtf((float)(r * r) - d * d) + 0.5f); }
        else rows = h - 2 * r;
        out[n++] = (VkBufferImageCopy){
            .bufferOffset = (VkDeviceSize)(row * w + cut) * 4u, .bufferRowLength = (u32)w,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { x + cut, y + row, 0 }, .imageExtent = { (u32)(w - 2 * cut), (u32)rows, 1 },
        };
        row += rows;
    }
    return n;
}
static u32 vk_bench_regions(int x, int y, int max_x, int max_y, VkBufferImageCopy* out, VkBuffer* buf)
{
    __atomic_store_n(&s_vk.bench_big, max_y - y >= 1800, __ATOMIC_RELAXED);
    const int i = __atomic_load_n(&s_vk.bench_now, __ATOMIC_ACQUIRE);
    if (i < 0 || !s_vk.bench_buf[i].ptr) return 0;
    const int step = (int)*(volatile uint32_t*)((uint32_t*)s_vk.bench_buf[i].ptr + BENCH_W * BENCH_H);
    const int w = BENCH_W / step, h = BENCH_H / step, r = BENCH_R / step;
    if (max_x - x < w || max_y - y < h) return 0;
    *buf = s_vk.bench_buf[i].buf;
    return vk_round_regions(x, y, w, h, r, out);
}
/* The on-screen keyboard (port/osk.cpp paints it): in the middle of the window's picture. */
#if (defined(__linux__) || defined(PS3_MINGW))
__attribute__((weak)) int  msa_osk_active(void);
__attribute__((weak)) int  msa_osk_event(SDL_Window* win, const SDL_Event* e);
__attribute__((weak)) void msa_osk_window(void);
__attribute__((weak)) void msa_osk_size(int* w, int* h, int* r);
__attribute__((weak)) int  msa_osk_picture(uint32_t* out, int step, int bgr, int x, int y, int ew, int eh);
#define OSK_BUFS 4
#define OSK_R_MAX 40
static vk_buffer s_osk_buf[OSK_BUFS];
static int s_osk_now;
static u32 vk_osk_regions(int x0, int y0, int x1, int y1, VkBufferImageCopy* out, VkBuffer* buf)
{
    if (!msa_osk_active || !msa_osk_active() || !s_vk.hud_format_ok) return 0;
    int w, h, r;
    msa_osk_size(&w, &h, &r);
    const int step = y1 - y0 >= 1800 && x1 - x0 >= w ? 1 : y1 - y0 >= h / 2 && x1 - x0 >= w / 2 ? 2 : 4;
    if (!s_osk_buf[0].buf)
        for (int i = 0; i < OSK_BUFS; i++)
            if (vk_create_host_buffer(&s_osk_buf[i], (VkDeviceSize)w * (VkDeviceSize)h * 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !s_osk_buf[i].coherent) return 0;
    if (!s_osk_buf[OSK_BUFS - 1].ptr) return 0;
    w /= step; h /= step; r /= step;
    if (x1 - x0 < w || y1 - y0 < h || r > OSK_R_MAX) return 0;
    const int x = (x0 + x1 - w) / 2, y = (y0 + y1 - h) / 2, next = (s_osk_now + 1) % OSK_BUFS;
    if (msa_osk_picture((uint32_t*)s_osk_buf[next].ptr, step, s_vk.bench_bgr, x, y, (int)s_vk.sc_extent.width, (int)s_vk.sc_extent.height)) s_osk_now = next;
    *buf = s_osk_buf[s_osk_now].buf;
    return vk_round_regions(x, y, w, h, r, out);
}
#endif
/* Over the picture in img (TRANSFER_DST), in the rectangle it takes: for both ways a picture gets to the window, vk_present_window and vw_show. */
/* A compositor may keep every image of a window it does not show (another desktop, minimised). Waiting for one without
 * end would hold the picture's lock and stop the whole game. */
#define VK_HIDDEN_WAIT_NS 20000000ull
static void vk_osk_draw(VkCommandBuffer cb, VkImage img, int x0, int y0, int x1, int y1)
{
#if (defined(__linux__) || defined(PS3_MINGW))
    VkBufferImageCopy osk[2 * OSK_R_MAX + 1];
    if (vk_wide_on()) { const int m = (int)((u64)(x1 - x0) * vk_wide_edge() / s_vk.width); x0 += m; x1 -= m; }     /* over the menus, in the middle */
    VkBuffer buf = VK_NULL_HANDLE;
    const u32 n = vk_osk_regions(x0, y0, x1, y1, osk, &buf);
    if (!n) return;
    const VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    pvkCmdCopyBufferToImage(cb, buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, osk);
#else
    (void)cb; (void)img; (void)x0; (void)y0; (void)x1; (void)y1;
#endif
}

static void vk_fps_hud_configure(VkFormat format)
{
    /* Copying raw pixels is valid for these four-byte formats. */
    s_vk.hud_format_ok = 0;
    if ((format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_B8G8R8A8_UNORM &&
         format != VK_FORMAT_R8G8B8A8_SRGB && format != VK_FORMAT_B8G8R8A8_SRGB)) return;
    if (!s_vk.hud_atlas.buf) {
        if (vk_create_host_buffer(&s_vk.hud_atlas, RSX_VK_FPS_ATLAS_BYTES,
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
            !s_vk.hud_atlas.coherent) {
            VK_LOG("FPS HUD disabled: no coherent atlas buffer\n");
            s_vk.hud_enabled = 0;
            return;
        }
        /* The channel order is that of the first swapchain; a later one has the same. */
        uint8_t c[3] = { 0, 255, 0 };
        const char* e = getenv("PS3RECOMP_VK_FPS_COLOR");
        if (e && *e && !rsx_vk_fps_hud_color(e, c)) VK_LOG("PS3RECOMP_VK_FPS_COLOR=%s ignored (RRGGBB)\n", e);
        const u32 accent = (u32)c[0] << 16 | (u32)c[1] << 8 | c[2];
        s_vk.bench_bgr = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
        if (s_vk.bench_bgr) { const uint8_t r = c[0]; c[0] = c[2]; c[2] = r; }
        int ok = 1;
        for (int i = 0; i < BENCH_BUFS && ok; i++)
            ok = !vk_create_host_buffer(&s_vk.bench_buf[i], BENCH_W * BENCH_H * 4u + 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) && s_vk.bench_buf[i].coherent;
        if (!ok) VK_LOG("performance panel disabled: no coherent buffer\n");
        s_bench.visible = s_vk.hud_enabled == 2;
        bench_start(cellGcm_flip_request_count, ok ? vk_bench_painted : NULL, accent);
        rsx_vk_fps_hud_atlas(s_vk.hud_atlas.ptr, s_vk.hud_mask, c);
    }
    s_vk.hud_format_ok = 1;
#if (defined(__linux__) || defined(PS3_MINGW))
    if (msa_osk_window) msa_osk_window();
#endif
}

static void vk_fps_hud_presented(void)
{
    /* Only new frames that successfully reached the window path. Don't
     * count the repeated present during the optional shutdown hold. */
    if (!s_vk.hud_format_ok || s_vk.hud_last_present == s_vk.presented) return;
    s_vk.hud_last_present = s_vk.presented;
    const u32 ms = SDL_GetTicks();
    if (!s_vk.hud_started) {
        s_vk.hud_started = 1;
        s_vk.hud_ms = ms;
        return;
    }
    s_vk.hud_frames++;
    const u32 elapsed = ms - s_vk.hud_ms;
    if (elapsed >= 500u) {
        const u64 fps = ((u64)s_vk.hud_frames * 1000u + elapsed / 2u) / elapsed;
        s_vk.hud_value = fps < 999u ? (int)fps : 999;
        s_vk.hud_frames = 0;
        s_vk.hud_ms = ms;
    }
}

/* Copy only occupied pixels; no opaque rectangle behind the text. Consecutive
 * rows with the same occupancy share a region (colors can still differ).
 * The output regions do not overlap, and are rebuilt only on text or origin
 * changes. The same immutable source buffer is safe across all ring slots. */
static u32 vk_fps_hud_regions(int x, int y, int max_x, int max_y)
{
    if (!s_vk.hud_format_ok || s_vk.hud_enabled != 1 || max_y - y < RSX_VK_FPS_H ||
        max_x - x < RSX_VK_FPS_ADVANCE * 7) return 0;
    if (s_vk.hud_region_count && s_vk.hud_region_value == s_vk.hud_value &&
        s_vk.hud_x == x && s_vk.hud_y == y) return s_vk.hud_region_count;

    char text[8];
    if (s_vk.hud_value < 0) memcpy(text, "FPS --", sizeof("FPS --"));
    else snprintf(text, sizeof text, "FPS %u", (unsigned)s_vk.hud_value);
    u32 count = 0;
    for (u32 i = 0; text[i]; i++) {
        const int glyph = rsx_vk_fps_hud_glyph(text[i]);
        if (glyph < 0) continue;
        const uint16_t* rows = s_vk.hud_mask[glyph];
        for (u32 row = 0; row < RSX_VK_FPS_H;) {
            u32 h = 1;
            while (row + h < RSX_VK_FPS_H && rows[row + h] == rows[row]) h++;
            for (u32 col = 0; col < RSX_VK_FPS_W;) {
                if (!(rows[row] & (1u << col))) { col++; continue; }
                const u32 first = col++;
                while (col < RSX_VK_FPS_W && (rows[row] & (1u << col))) col++;
                s_vk.hud_regions[count++] = (VkBufferImageCopy){
                    .bufferOffset = ((glyph * RSX_VK_FPS_H + row) * RSX_VK_FPS_W + first) * 4u,
                    .bufferRowLength = RSX_VK_FPS_W,
                    .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                    .imageOffset = { x + (int)(i * RSX_VK_FPS_ADVANCE + first), y + (int)row, 0 },
                    .imageExtent = { col - first, h, 1 },
                };
            }
            row += h;
        }
    }
    s_vk.hud_region_value = s_vk.hud_value;
    s_vk.hud_region_count = count;
    s_vk.hud_x = x;
    s_vk.hud_y = y;
    return count;
}

static int vk_create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    u32 nf = 0;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    if (nf > 256) nf = 256;
    VkSurfaceFormatKHR fmts[256];
    const VkResult got = pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts);
    if (got != VK_INCOMPLETE) VK_CHECK(got, "vkGetPhysicalDeviceSurfaceFormatsKHR");     /* incomplete: more of them than room, no error */
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    /* UNORM, not SRGB: the offscreen target holds the guest's values as-is. */
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (size_t k = 0; k < 2 && !found; k++)
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].format == pref[k]) { fmt = fmts[i]; found = 1; break; }
    }
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w = 0, hh = 0;
        SDL_Vulkan_GetDrawableSize(s_vk.window, &w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) { VK_LOG("window has no drawable area\n"); return -1; }

    u32 count = caps.minImageCount + 1;
    if (count < 3) count = 3;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    /* MotorStorm port: PS3RECOMP_VK_PRESENT_MODE=mailbox|immediate|fifo. Default
     * mailbox (no tearing, never blocks the walker on vblank), else FIFO. */
    {
        const char* pm = getenv("PS3RECOMP_VK_PRESENT_MODE");
        VkPresentModeKHR want = VK_PRESENT_MODE_MAILBOX_KHR;
        if (pm && !strcmp(pm, "fifo"))      want = VK_PRESENT_MODE_FIFO_KHR;
        if (pm && !strcmp(pm, "immediate")) want = VK_PRESENT_MODE_IMMEDIATE_KHR;
        VkPresentModeKHR modes[16]; u32 nm = 16;
        s_vk.present_mode = VK_PRESENT_MODE_FIFO_KHR;
        if (pvkGetPhysicalDeviceSurfacePresentModesKHR &&
            pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &nm, modes) >= 0)
            for (u32 k = 0; k < nm; k++) if (modes[k] == want) s_vk.present_mode = want;
        VK_LOG("present mode %d\n", (int)s_vk.present_mode);
    }
    VkSwapchainKHR old = s_vk.swapchain;
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = s_vk.present_mode,   /* vk_pick_present_mode: FIFO unless asked/available */
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_format = fmt.format;
    s_vk.sc_count = n;
    vk_fps_hud_configure(fmt.format);
    VK_LOG("window swapchain %ux%u, %u images, format %d\n", ext.width, ext.height, n, (int)fmt.format);
    return 0;
}

static void vk_swapchain_lost(void)
{
    vk_device_idle();
    if (vk_create_swapchain()) vk_window_drop("the swapchain could not be recreated");
}

#include "rsx_vk_scale.inc"

/* Put the offscreen target into the next swapchain image and present it. */
static void vk_present_window(void)
{
    if (!s_vk.windowed || !s_vk.swapchain || vw_running()) return;
    if (s_vk.sc_resize) {
        s_vk.sc_resize = 0;
        vk_swapchain_lost();
        if (!s_vk.windowed || !s_vk.swapchain) return;
    }

    /* Ring slot: wait only for the blit VK_PRES_RING presents ago, which also
     * frees its acquire semaphore. */
    const u32 ws = s_vk.win_slot = (s_vk.win_slot + 1) % VK_PRES_RING;
    vk_wait_fences(1, &s_vk.win_fence[ws], 2, __LINE__);
    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, VK_HIDDEN_WAIT_NS,
                                        s_vk.win_acq[ws], VK_NULL_HANDLE, &idx);
    if (r == VK_TIMEOUT || r == VK_NOT_READY) return;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    /* The present's own command buffer: free, since every caller has waited
     * for its copy (present_fence) first. */
    VkCommandBuffer cb = s_vk.win_cmd[ws];
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) { VK_LOG("vkResetCommandBuffer (window) failed\n"); return; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { VK_LOG("vkBeginCommandBuffer (window) failed\n"); return; }
    vk_cmd_after_everything(cb);
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    /* MotorStorm port: keep the frame's aspect in a resized / full-screen window --
     * black bars around the largest rectangle of the frame's shape that fits. */
    int32_t dx0 = 0, dy0 = 0, dx1 = (int32_t)s_vk.sc_extent.width, dy1 = (int32_t)s_vk.sc_extent.height;
    const u64 sw = s_vk.width, sh = s_vk.height, ew = s_vk.sc_extent.width, eh = s_vk.sc_extent.height;
    const int bars = sw && sh && ew * sh != eh * sw;
    if (bars && ew * sh > eh * sw) { const int32_t w = (int32_t)(eh * sw / sh); dx0 = (int32_t)(ew - (u64)w) / 2; dx1 = dx0 + w; }
    else if (bars)                 { const int32_t h = (int32_t)(ew * sh / sw); dy0 = (int32_t)(eh - (u64)h) / 2; dy1 = dy0 + h; }
    const VkImage fit = sc_record(cb, ws, (u32)(dx1 - dx0), (u32)(dy1 - dy0));
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (bars) {
        static const VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
        const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        pvkCmdClearColorImage(cb, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1, &mb, 0, NULL, 0, NULL);
    }
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { fit ? dx1 - dx0 : (int32_t)s_vk.width, fit ? dy1 - dy0 : (int32_t)s_vk.height, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { dx0, dy0, 0 }, { dx1, dy1, 1 } },
    };
    pvkCmdBlitImage(cb, fit ? fit : s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, fit ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    VkBufferImageCopy panel[2 * BENCH_R + 1];
    VkBuffer hud_buf = s_vk.hud_atlas.buf;
    const int panel_on = s_vk.hud_format_ok && s_vk.hud_enabled == 2;
    const u32 hud_regions = panel_on ? vk_bench_regions(dx0 + 12, dy0 + 12, dx1, dy1, panel, &hud_buf)
                                     : vk_fps_hud_regions(dx0 + 12, dy0 + 12, dx1, dy1);
    if (hud_regions) {
        /* Order writes to the overlapping swapchain region after the
         * full-frame blit; readback continues to see the untouched source. */
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
        pvkCmdCopyBufferToImage(cb, hud_buf, s_vk.sc_images[idx],
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               hud_regions, panel_on ? panel : s_vk.hud_regions);
    }
    vk_osk_draw(cb, s_vk.sc_images[idx], dx0, dy0, dx1, dy1);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.win_acq[ws],
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    pvkResetFences(s_vk.device, 1, &s_vk.win_fence[ws]);
    if (vk_queue_submit(&si, s_vk.win_fence[ws]) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed\n"); return;
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) vk_fps_hud_presented();
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
}

/* PS3RECOMP_VK_DUMP_SEQ=<first>:<count>:<dir>  presented frames in a row, <dir>/fNNNNNN.ppm;
 * <first> may be "@<file>": start once that file exists. */
static int vk_dump_seq_now(char* path, size_t size, u32 frame)
{
    static int on = -1, count; static u32 first; static char dir[512], gate[512];
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_VK_DUMP_SEQ");
        on = e && (sscanf(e, "@%511[^:]:%d:%511s", gate, &count, dir) == 3 || sscanf(e, "%u:%d:%511s", &first, &count, dir) == 3);
    }
    if (!on) return 0;
    if (gate[0]) { FILE* g = fopen(gate, "rb"); if (!g) return 0; fclose(g); gate[0] = 0; first = frame; }
    if (frame < first || frame >= first + (u32)count) return 0;
    if (path) snprintf(path, size, "%s/f%06u.ppm", dir, frame);
    return 1;
}

static void vk_dump_ppm_to(const char* path, const unsigned char* rgba);
static void vk_dump_ppm(const unsigned char* rgba) { vk_dump_ppm_to(s_vk.dump_path, rgba); }
static void vk_dump_ppm_to(const char* path, const unsigned char* rgba)
{
    FILE* f = fopen(path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", path); return; }
    fprintf(f, "P6\n%u %u\n255\n", s_vk.width, s_vk.height);
    /* A 720p dump used to acquire the stdio lock 921600 times, adding
     * over 30 ms to every sampled frame. Keep bounded scratch space and
     * pack consecutive RGB triplets, including an odd final block. */
    unsigned char rgb[4096 * 3];
    size_t remaining = (size_t)s_vk.width * s_vk.height;
    while (remaining) {
        const size_t n = remaining < sizeof(rgb) / 3 ? remaining : sizeof(rgb) / 3;
        for (size_t i = 0; i < n; ++i)
            memcpy(rgb + 3 * i, rgba + 4 * i, 3);
        if (fwrite(rgb, 3, n, f) != n) {
            VK_LOG("short write to frame dump %s\n", path);
            break;
        }
        remaining -= n;
        rgba += 4 * n;
    }
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Present
 *
 * In two halves. The first records, on the present's own command buffer,
 * whatever puts the frame into the offscreen target (the engine's blit of
 * the flipped surface) and the copy of that target into `readback`, and
 * submits it without waiting. The second waits for it, reads the centre
 * pixel and the frame dump back, and blits the target into the window.
 *
 * The first half reads the frame, so it must not run while the walker is
 * recording; the second touches only the target, `readback` and the
 * present's own objects, none of which the engine path draws into, so a host
 * can run it on a thread of its own beside the walker
 * (rsx_vulkan_backend_present_begin / _finish). On the fixed-function path
 * the walker draws into the target itself, so there the second half always
 * follows the first at once.
 * -------------------------------------------------------------------------*/

/* Wait until the GPU is done with a present's copy. Safe from any thread:
 * present_fence is reset only when a present starts, which never runs
 * alongside the walker. */
static void vk_present_wait_gpu(void)
{
    /* Fences start signalled, so waiting on all of them is always safe. */
    if (s_vk.pres_fence[0])
        vk_wait_fences(VK_PRES_RING, s_vk.pres_fence, 2, __LINE__);
    if (s_vk.win_fence[0] && !vw_running())          /* else they belong to the screen's thread, and so does what they guard */
        vk_wait_fences(VK_PRES_RING, s_vk.win_fence, 2, __LINE__);
}

/* present_mu held. */
static void vk_present_complete_locked(void)
{
    if (!s_vk.present_inflight) return;
    __atomic_store_n(&s_vk.present_inflight, 0, __ATOMIC_RELEASE);
    s_vk.presented++;
    if (s_vk.pres_rb) {
        vk_wait_fences(1, &s_vk.present_fence, 1, __LINE__);
        vk_invalidate(&s_vk.readback);
        const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
        size_t c = ((size_t)(s_vk.height / 2) * s_vk.width + s_vk.width / 2) * 4;
        s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
        if (s_vk.dump_path && (s_vk.presented % s_vk.dump_every) == 0) vk_dump_ppm(px);
        char seq[600];
        if (vk_dump_seq_now(seq, sizeof seq, s_vk.presented)) vk_dump_ppm_to(seq, px);
    }
    vk_present_window();
    if (!s_vk.windowed) bench_start(cellGcm_flip_request_count, NULL, 0);     /* no window: the log alone, if asked for */
    bench_shown();
}

/* present_mu held: a previous present finished, the present's command
 * buffer begun and ordered after everything submitted so far. */
static VkCommandBuffer vk_present_record_begin(void)
{
    vk_present_complete_locked();
    /* Next slot of the ring: its previous use is VK_PRES_RING presents old. */
    s_vk.pres_slot = (s_vk.pres_slot + 1) % VK_PRES_RING;
    s_vk.present_cmd = s_vk.pres_cmd[s_vk.pres_slot];
    s_vk.present_fence = s_vk.pres_fence[s_vk.pres_slot];
    vk_wait_fences(1, &s_vk.present_fence, 2, __LINE__);
    s_vk.pres_rb = s_vk.readback_always ||
                   (s_vk.dump_path && ((s_vk.presented + 1) % s_vk.dump_every) == 0) ||
                   vk_dump_seq_now(NULL, 0, s_vk.presented + 1);
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_cmd_after_everything(cb);
    return cb;
}

/* present_mu held: copy the target out, submit, and finish at once unless a
 * host asked for the halves separately on the engine path. */
static void vk_present_record_end(VkCommandBuffer cb)
{
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (s_vk.pres_rb) {
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { s_vk.width, s_vk.height, 1 },
    };
    pvkCmdCopyImageToBuffer(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.readback.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    }
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer (present) failed\n"); return; }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (present) failed\n"); return;
    }
    __atomic_store_n(&s_vk.present_inflight, 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    if (!(s_vk.present_split && s_vk.eng_active)) vk_present_complete_locked();
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) vk_present_record_end(cb);
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
#define VK_ENG_MAX_OBJ 2048          /* the engine's texture cache is 1024 */

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h;
    vk_image im;                     /* a VIEW owns only im.view            */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC     */
    u32      view_link;              /* COLOR: first view, VIEW: next sibling */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of          */
    u8       cube;                   /* TEXTURE: 1 six layers, a CUBE view; 2 a volume, a 3D view */
    u32      slices;                 /* TEXTURE: depth of a volume       */
    u8       snapshot;               /* COLOR: a feedback copy, never a target */
    u8       one;                    /* VK_SCALED, VK_ONE (a small target or a copy of one) or VK_TALL */
    u32      rows, cols;             /* a depth target: the size of its image */
    u32      mips;                   /* TEXTURE: levels the image was created with */
} vk_eng_obj;

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];

/* Defined with the E2 pipeline state further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* Colour formats the E2 passes render into: RGBA8 for ordinary and display
 * targets, RGBA16F for SET_SURFACE_FORMAT 0xB HDR targets. Both are required
 * colour attachment formats with blending in Vulkan 1.0. */
/* MotorStorm port: also RGBA32F (SET_SURFACE_FORMAT 0xC; MotorStorm renders its
 * 128x1 exposure/luminance strip into one, and dropping those draws overexposes
 * the scene) and R32F. Neither is a required attachment format, so a device
 * without them fails the target's creation, as before. */
#define VK_ENG_RT_FORMATS 4
static int vk_eng_rt_index(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:      return 0;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 1;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 2;
    case VK_FORMAT_R32_SFLOAT:          return 3;
    default:                            return -1;
    }
}

/* The largest image side the engine creates: the device's own limit once a
 * device is picked, the 4096 Vulkan guarantees before. */
static u32 vk_max_dim(void) { return s_vk.max_dim ? s_vk.max_dim : 4096u; }

static u32 vk_eng_alloc(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_FREE) return i;
    VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ);
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Host staging kept across readbacks and uploads. One buffer allocated,
 * mapped and freed per call is three driver round trips, and on Windows
 * those took from tens of milliseconds to seconds each under load. Each
 * grows to the largest request and is reused after its submission
 * completes; every user waits for that before returning. */
static vk_buffer s_rb_stage, s_up_stage;
static vk_buffer* vk_stage_get(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return b;
    if (b->buf) vk_destroy_buffer(b);
    VkDeviceSize cap = (VkDeviceSize)1 << 20;
    while (cap < size) cap *= 2u;
    if (vk_create_host_buffer(b, cap, usage)) { vk_destroy_buffer(b); return NULL; }
    return b;
}

/* Copy `rows` rows of `w` texels from host memory into a w x h rectangle at
 * (x, y) of one level / layer of an image that is in GENERAL. */
static int vk_eng_upload_region(VkImage img, u32 layer, u32 mip, u32 x, u32 y, u32 z,
                                u32 w, u32 h, size_t tight, u32 rows,
                                const void* src, u32 row_bytes)
{
    if (tight > row_bytes) tight = row_bytes;
    {   /* VK_DRAW_BATCH: staged in a ring and recorded into the open batch. */
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, (int32_t)z },
            .imageExtent = { w, h, 1 },
        };
        const int b = vk_eb_upload(img, &region, src, tight, rows, row_bytes);
        if (b != -2) return b;
    }
    /* Unbatched: #552's reused upload staging rather than a buffer created and
     * destroyed per region. */
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, (int32_t)z },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    return rc;
}

/* The same into the whole of a level, from its origin. */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes)
{
    return vk_eng_upload_region(img, layer, mip, 0, 0, 0, w, h, tight, rows, src, row_bytes);
}

static int vk_eng_upload(VkImage img, u32 layer, u32 mip, u32 w, u32 h, u32 bpp,
                         const void* src, u32 row_bytes)
{
    return vk_eng_upload_rows(img, layer, mip, w, h, (size_t)w * bpp, h, src, row_bytes);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, VkComponentMapping map,
                            int cube, VkImageView* out)
{
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = cube == 2 ? VK_IMAGE_VIEW_TYPE_3D : cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0, cube == 1 ? 6u : 1u },
    };
    return pvkCreateImageView(s_vk.device, &vci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

static int vk_eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    return s_vk.device ? 0 : -1;
}

static void vk_eng_snapshot_recycle(vk_eng_obj* o);
static void vk_sets_stale(void);

static void vk_eng_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    vk_sets_stale();                       /* a bound handle may come to mean another image */
    /* Only crossbar views of this attachment can reference it. Walking
     * the entire object table per feedback copy was hot in races. */
    vk_eng_obj* o = &s_eobj[handle];
    if (o->kind == VK_ENG_COLOR) {
        while (o->view_link) {
            vk_eng_obj* v = &s_eobj[o->view_link];
            o->view_link = v->view_link;
            vk_destroy_image(&v->im);
            memset(v, 0, sizeof *v);
        }
    } else if (o->kind == VK_ENG_VIEW) {
        u32* link = &s_eobj[o->surface].view_link;
        while (*link && *link != handle) link = &s_eobj[*link].view_link;
        if (*link) *link = o->view_link;
    }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].surface) {
        const u32 snap = s_eobj[handle].surface;
        s_eobj[handle].surface = 0;
        if (vk_eng_get(snap, VK_ENG_TEXTURE)) vk_eng_release(user, snap);
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot) {
        /* Never an attachment, so no framebuffer names it; the image goes
         * back to the pool for the next feedback draw. */
        vk_eng_snapshot_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH)
        vk_eng_drop_framebuffers();
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

static void vk_eng_snapshot_pool_drain(void);
static void vk_res_temps_drain(void);

static void vk_eng_shutdown(void* user)
{
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_eng_snapshot_pool_drain();
    vk_res_temps_drain();
    vk_eb_release();
    vk_destroy_buffer(&s_rb_stage);
    vk_destroy_buffer(&s_up_stage);
}

static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;
    extern int g_rsx_flush_site, g_rsx_flush_caller;
    if (vk_busy()) vk_eng_flush_line(100000 + g_rsx_flush_site * 10 + (g_rsx_flush_caller ? 1 : 0));
}

/* A guest-sized image for bytes on their way to or from a scaled target. In GENERAL; its
 * contents are only good until the next user, all of which are in command order. */
#define VK_RES_TEMPS 12
static struct { vk_image im; VkFormat fmt; u32 w, h, used; } s_res_temp[VK_RES_TEMPS];
static vk_image* vk_res_temp(VkFormat fmt, VkImageAspectFlags aspect, u32 w, u32 h)
{
    static u32 clock;
    u32 at = 0;
    for (u32 i = 0; i < VK_RES_TEMPS; i++) {
        if (s_res_temp[i].im.img && s_res_temp[i].fmt == fmt && s_res_temp[i].w == w && s_res_temp[i].h == h) {
            s_res_temp[i].used = ++clock;
            return &s_res_temp[i].im;
        }
        if (s_res_temp[i].used < s_res_temp[at].used) at = i;
    }
    vk_image* const im = &s_res_temp[at].im;
    vk_destroy_image(im);
    memset(&s_res_temp[at], 0, sizeof s_res_temp[at]);
    if (vk_create_image(im, fmt, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        (aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_USAGE_SAMPLED_BIT
                                                             : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT), aspect)) {
        vk_destroy_image(im);
        return NULL;
    }
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) { vk_destroy_image(im); return NULL; }
    vk_rp_close();
    vk_barrier_image(im->img, aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    if (batched) vk_eb_recorded();
    else if (vk_submit_and_wait()) { vk_destroy_image(im); return NULL; }
    s_res_temp[at].fmt = fmt; s_res_temp[at].w = w; s_res_temp[at].h = h; s_res_temp[at].used = ++clock;
    return im;
}
static void vk_res_temps_drain(void)
{
    for (u32 i = 0; i < VK_RES_TEMPS; i++) vk_destroy_image(&s_res_temp[i].im);
    memset(s_res_temp, 0, sizeof s_res_temp);
}

/* Guest rows into the guest rectangle of a colour target of any scale. */
static void vk_eng_target_upload(vk_eng_obj* o, u32 x, u32 y, u32 w, u32 h,
                                 const void* rows, u32 row_bytes, VkFilter filter)
{
    if (!vk_res_on() || o->one == VK_ONE) {
        vk_eng_upload_region(o->im.img, 0, 0, x, y, 0, w, h, (size_t)w * o->bpp, h, rows, row_bytes);
        return;
    }
    vk_image* const t = vk_res_temp(o->fmt, VK_IMAGE_ASPECT_COLOR_BIT, w, h);
    if (!t || vk_eng_upload(t->img, 0, 0, w, h, o->bpp, rows, row_bytes)) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    const VkImageBlit b = vk_res_blit(VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, w, h, PX(o->one, x), RY(o->one, y),
                                      PX(o->one, x + w) - PX(o->one, x), RY(o->one, y + h) - RY(o->one, y));
    pvkCmdBlitImage(s_vk.cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
    vk_cmd_after_everything(s_vk.cmd);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    /* Only formats the E2 passes are built for (vk_eng_rt_index). */
    int rt_ok = vk_eng_rt_index(vf) >= 0;
    if (rt_ok && vf != VK_FORMAT_R8G8B8A8_UNORM && vf != VK_FORMAT_R16G16B16A16_SFLOAT) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, vf, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        rt_ok = (fp.optimalTilingFeatures & need) == need;
    }
    const int one = vk_res_kind(w, h);
    if (!rt_ok || !w || !h || RW(RS(w)) > vk_max_dim() || RS(h) > vk_max_dim()) {
        static u32 said;
        if (said++ < 8)
            VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, vf, RX(one, w), RY(one, h),
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h; o->one = (u8)one;
    /* UNDEFINED -> GENERAL, then the guest's own bytes when the engine could
     * resolve them, else transparent black so the contents are defined. */
    /* MotorStorm port: batched -- the clear joins the open batch instead of a
     * flush plus a submission and a wait of its own (VK_BATCH_CREATE=0: old). */
    const int batch = vk_eb_active() && vk_batch_create();
    if (batch ? (!s_eb_pending && vk_begin()) : vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_rp_close();
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) vk_eb_recorded();
    else if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes)
        vk_eng_target_upload(o, 0, 0, w, h, seed, seed_row_bytes, VK_FILTER_NEAREST);
    return hd;
}

static u32 vk_eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!w || !h || RW(RS(w)) > vk_max_dim() || RS(h) > vk_max_dim()) return 0;
    const int one = vk_res_kind(w, h);
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    /* VK_DEPTH_COPY=1: depth_as_color reads a copy of the depth, not the depth itself. */
    static int direct = -1;
    if (direct < 0) {
        const char* e = getenv("VK_DEPTH_COPY");
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
        direct = !(e && *e == '1') && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    }
    if (vk_create_image(&o->im, s_vk.depth_format, RX(one, w), RY(one, h),
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (direct ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        s_vk.depth_aspect)) {
        vk_destroy_image(&o->im); return 0;
    }
    if (direct) {
        VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = o->im.img,
                                      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
                                      .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
        if (pvkCreateImageView(s_vk.device, &vci, NULL, &o->im.dview) != VK_SUCCESS) o->im.dview = VK_NULL_HANDLE;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        if ((s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && aa_mode() == AA_FSR &&
            pvkCreateImageView(s_vk.device, &vci, NULL, &o->im.sview) != VK_SUCCESS) o->im.sview = VK_NULL_HANDLE;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h; o->one = (u8)one; o->rows = RY(one, h); o->cols = RX(one, w);
    /* Far plane, for the reason the display depth starts there. */
    const int batch = vk_eb_active() && vk_batch_create();
    if (batch ? (!s_eb_pending && vk_begin()) : vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_rp_close();
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) vk_eb_recorded();
    else if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    /* The debug hook reports the last colour asked for, as Metal's does. */
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_rp_close();
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_gt_mark("clear", o->w, o->h, 0);
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_rp_close();
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    vk_gt_mark("clear depth", o->w, o->h, 0);
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* The named surface becomes the frame: blit it onto the display image, then
 * the existing present does the readback, the PPM dump and the window. */
static void vk_lanes_poll(void);
static u32 s_wide_filled;                        /* the display buffer whose sides show the scene of this frame */
static void vk_eng_clear_rect(u32 obj, int depth, VkImageAspectFlags aspect, VkClearValue value, u32 x, u32 y, u32 w, u32 h);
static int s_clear_sides;
/* A frame with no race in it: black on both sides of the middle. */
static void vk_wide_sides(u32 surface)
{
    vk_eng_obj* o = vk_wide_on() ? vk_eng_get(surface, VK_ENG_COLOR) : NULL;
    if (!o || o->one != VK_CANVAS || s_wide_filled == surface) return;
    const VkClearValue v = { .color = { .float32 = { 0, 0, 0, 1 } } };
    s_clear_sides = 1; vk_eng_clear_rect(surface, 0, VK_IMAGE_ASPECT_COLOR_BIT, v, 0, 0, o->w, o->h); s_clear_sides = 0;
}
static void vk_eng_present(void* user, u32 surface)
{
    vk_gt_picture();
    (void)user;
    if (!s_vk.device) return;
    vk_wide_sides(surface); s_wide_filled = 0;
    vk_eng_next();                      /* the present records on its own buffer */
    vk_lanes_poll();
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) {
        if (o) {
            vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)RX(o->one, o->w), (int32_t)RY(o->one, o->h), 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
            };
            pvkCmdBlitImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                            (RX(o->one, o->w) == s_vk.width && RY(o->one, o->h) == s_vk.height) ? VK_FILTER_NEAREST
                                                                        : VK_FILTER_LINEAR);
        }
        vk_present_record_end(cb);
    }
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* Pixels a 2D transfer put into guest memory, pushed into the colour target
 * that rectangle belongs to. */
static void vk_eng_color_target_write(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, const void* rows, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;   /* rows are R,G,B,A */
    if (!rows || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_eng_target_upload(o, x, y, w, h, rows, row_bytes, VK_FILTER_LINEAR);
}

/* MotorStorm port: one colour target scaled onto another, in command order. */
static VkImage vk_edges(vk_eng_obj* o);
static VkImage vk_smaa(vk_eng_obj* o);
static VkImage vk_fsr(vk_eng_obj* o, u32 w, u32 h, u32 uw, u32 uh);
static void fs_rest(void);
static void vk_eng_color_target_blit(void* user, u32 src, u32 sx, u32 sy, u32 sw, u32 sh,
                                     u32 dst, u32 dx, u32 dy, u32 dw, u32 dh, int linear)
{
    (void)user;
    vk_eng_obj* S = vk_eng_get(src, VK_ENG_COLOR);
    vk_eng_obj* D = vk_eng_get(dst, VK_ENG_COLOR);
    if (!S || !D || S == D || !sw || !sh || !dw || !dh) return;
    if (sx + sw > S->w || sy + sh > S->h || dx + dw > D->w || dy + dh > D->h) return;
    const int batched = vk_eb_active();
    const int side = D->one == VK_CANVAS && !((linear & RSX_BE_BLIT_EDGES) && __atomic_load_n(&s_wide_scene, __ATOMIC_RELAXED));
    VkImage from = S->im.img; double gx = 1, gy = 1; int fsr = 0;      /* fsr: `from` is this much larger than the scene, as large as its place */
    if (linear & RSX_BE_BLIT_EDGES) {
        const int aa = batched ? aa_mode() : AA_EDGES;
        VkImage v = VK_NULL_HANDLE;
        const int part = sw * 5u < S->w * 3u || sh * 5u < S->h * 3u;       /* one player's part of a split screen; a small screen size is still more */
        if (aa == AA_FSR && part) fs_rest();
        if (aa == AA_FSR && !side && !part) {
            /* The scene stands in the middle of its picture, a dark rim around it: FSR gets all of it, so that texels keep their places. */
            const u32 w = RX(S->one, S->w), h = RY(S->one, S->h);
            const double kx = (double)(RX(D->one, dx + dw) - RX(D->one, dx)) / (double)(RX(S->one, sx + sw) - RX(S->one, sx)),
                         ky = (double)(RY(D->one, dy + dh) - RY(D->one, dy)) / (double)(RY(S->one, sy + sh) - RY(S->one, sy));
            u32 uw = (u32)((double)w * kx + 0.5), uh = (u32)((double)h * ky + 0.5);
            const int less = uw < w || uh < h;       /* 720 lines: the game's scene has 1080. FSR never makes it smaller, the blit below does. */
            if (less) { uw = w; uh = h; }
            if ((v = vk_fsr(S, w, h, uw, uh)) && !less) { fsr = 1; gx = (double)uw / (double)w; gy = (double)uh / (double)h; }
        }
        if (!v && aa >= AA_SMAA) v = vk_smaa(S);
        if (v) from = v; else if (aa != AA_OFF) from = vk_edges(S);
    }
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    u32 ax = RX(D->one, dx), an = RX(D->one, dx + dw) - RX(D->one, dx);         /* the scene of a race: over the whole width */
    if (side) { ax = PX(D->one, dx); an = PX(D->one, dx + dw) - ax; }
    else if (D->one == VK_CANVAS) s_wide_filled = dst;
    const u32 from_x = side ? PX(S->one, sx) : RX(S->one, sx), from_n = (side ? PX(S->one, sx + sw) : RX(S->one, sx + sw)) - from_x;
    const u32 dst_h = RY(D->one, dy + dh) - RY(D->one, dy);
    const VkImageBlit b = vk_res_blit(VK_IMAGE_ASPECT_COLOR_BIT, (u32)((double)from_x * gx + 0.5), (u32)((double)RY(S->one, sy) * gy + 0.5), fsr ? an : from_n,
        fsr ? dst_h : RY(S->one, sy + sh) - RY(S->one, sy), ax, RY(D->one, dy), an, RY(D->one, dy + dh) - RY(D->one, dy));
    vk_gt_mark("blit", D->w, D->h, 0);
    pvkCmdBlitImage(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, D->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    1, &b, (linear & 1) && !fsr ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    vk_cmd_after_everything(s_vk.cmd);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_record_color_readback(vk_eng_obj* o, vk_buffer* st, VkDeviceSize at,
                                     u32 x, u32 y, u32 w, u32 h, const vk_image* small)
{
    VkImage from = o->im.img;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (small) {        /* nearest: the texels may be packed data, not colour */
        vk_cmd_after_everything(s_vk.cmd);
        const VkImageBlit b = vk_res_blit(VK_IMAGE_ASPECT_COLOR_BIT, PX(o->one, x), RY(o->one, y),
                                          PX(o->one, x + w) - PX(o->one, x), RY(o->one, y + h) - RY(o->one, y), 0, 0, w, h);
        pvkCmdBlitImage(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, small->img, VK_IMAGE_LAYOUT_GENERAL,
                        1, &b, VK_FILTER_NEAREST);
        vk_cmd_after_everything(s_vk.cmd);
        from = small->img; x = y = 0;
    }
    VkBufferImageCopy region = {
        .bufferOffset = at,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyImageToBuffer(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &hb, 0, NULL);
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->w || y + h > o->h) return;
    const size_t tight = (size_t)w * o->bpp;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)tight * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return;
    const int scaled = vk_res_on() && o->one != VK_ONE;
    const vk_image* const small = scaled ? vk_res_temp(o->fmt, VK_IMAGE_ASPECT_COLOR_BIT, w, h) : NULL;
    if (scaled && !small) return;
    if (!vk_begin()) {
        vk_record_color_readback(o, st, 0, x, y, w, h, small);
        if (!vk_submit_and_wait()) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st->ptr + (size_t)row * tight, tight);
        }
    }
}

/* Keep the original fallback completely intact when disabled or when a
 * staging allocation would be needed. An eligible read copies after the
 * current pass in the SAME command buffer and still waits for guest bytes. */
static int vk_try_guest_color_readback(void* user, u32 surface, u32 x, u32 y,
                                       u32 w, u32 h, void* out, u32 pitch)
{
    (void)user;
    if (!s_vk.fuse_guest_readback || !s_eb_pending) return 0;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !w || !h || x > o->w || w > o->w - x ||
        y > o->h || h > o->h - y) return 0;
    const VkDeviceSize tight = (VkDeviceSize)w * o->bpp;
    vk_buffer* st = &s_rb_stage;
    if (!tight || tight > pitch || !st->buf || !st->ptr ||
        tight > st->size / h) return 0;
    const vk_image* small = NULL;
    if (vk_res_on() && o->one != VK_ONE) {
        small = vk_res_temp(o->fmt, VK_IMAGE_ASPECT_COLOR_BIT, w, h);
        if (!small || !s_eb_pending) return 0;      /* creating it may have flushed the batch */
    }
    vk_rp_close();
    vk_record_color_readback(o, st, 0, x, y, w, h, small);
    /* Distinct fence tag, preserving the same guest read/caller attribution. */
    extern int g_rsx_flush_site, g_rsx_flush_caller;
    if (vk_eng_flush_line(200000 + g_rsx_flush_site * 10 + (g_rsx_flush_caller ? 1 : 0)) ||
        vk_invalidate(st) != VK_SUCCESS) return -1;
    for (u32 row = 0; row < h; row++)
        memcpy((u8*)out + (size_t)row * pitch,
               (const u8*)st->ptr + (size_t)row * (size_t)tight, (size_t)tight);
    static int logged;
    if (PS3_LOG_FIRST(logged, 1)) VK_LOG("fused guest color readback active\n");
    return 1;
}

/* ---- E3: textures ---------------------------------------------------------
 * The engine decodes every level to host rows (rsx_texture_decode) and hands
 * them over one upload each; the crossbar is a property of the view, so it
 * becomes the image view's component mapping. A cube map (faces == 6) is a
 * six-layer cube-compatible image, each face uploaded into its layer, sampled
 * through a CUBE view; the pipelines that sample one use the split set layout
 * (vk_eng_split_layout). */
static u32 vk_eng_texture_make(rsx_be_format fmt, u32 w, u32 h, u32 slices,
                               u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > vk_max_dim() || h > vk_max_dim() ||
        (bc && !s_vk.bc_ok))
        return 0;
    if ((faces != 1 && faces != 6) || (faces == 6 && w != h)) return 0;   /* cube faces are square */
    if (slices && (bc || faces != 1 || slices > 2048u)) return 0;
    const int cube = slices ? 2 : faces == 6;          /* the kind of view, vk_eng_obj.cube */
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = cube == 1 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, .imageType = slices ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { w, h, slices ? slices : 1 }, .mipLevels = mips, .arrayLayers = faces,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, 0) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), cube, &o->im.view))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->cube = (u8)cube; o->slices = slices; o->mips = mips;
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    /* UNDEFINED -> GENERAL for every level and face before the uploads arrive. */
    {
        const int batch = vk_eb_active() && vk_batch_create();
        if (batch ? (!s_eb_pending && vk_begin()) : vk_begin()) goto fail;
        vk_rp_close();
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (batch) { vk_eb_recorded(); return hd; }
        if (vk_submit_and_wait()) goto fail;
    }
    return hd;
fail:
    vk_destroy_image(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    return vk_eng_texture_make(fmt, w, h, 0, mips, faces, remap, rsx_fmt);
}

/* A volume, sampled with all three coordinates: MotorStorm keeps the soft shading round every car in one (16x16
 * and a few slices). Read as its first slice it showed the edges of the box it is drawn in. */
static u32 vk_eng_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h,
                                    u32 depth, u32 mips, u32 remap, u32 rsx_fmt)
{
    (void)user;
    return depth ? vk_eng_texture_make(fmt, w, h, depth, mips, 1, remap, rsx_fmt) : 0;
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || o->slices || face >= (o->cube ? 6u : 1u) || mip >= o->mips) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes);
}

static void vk_eng_texture_upload_3d(void* user, u32 texture, u32 z, u32 mip, u32 w, u32 h,
                                     const void* src, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || mip >= o->mips) return;
    const u32 d = o->slices >> mip;
    if (!o->slices || z >= (d ? d : 1u)) return;
    vk_eng_upload_region(o->im.img, 0, mip, 0, 0, z, w, h, (size_t)w * o->bpp, h, src, row_bytes);
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    const u32 base = rsx_format & 0x9fu;
    if (remap == 0xaae4u && (base == 0x85u || base == 0x9au || base == 0x9bu))
        return surface;
    /* VK_VIEW_IDENTITY=1: sample render targets without the unit's crossbar,
     * as the D3D12 backends do (diagnostic for the white race frame). */
    { static int ident = -1;
      if (ident < 0) { const char* e = getenv("VK_VIEW_IDENTITY"); ident = e ? atoi(e) : 0; }
      if (ident && (base == 0x85u || base == 0x9au || base == 0x9bu)) return surface; }
    for (u32 i = t->view_link; i; i = s_eobj[i].view_link)
        if (s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
            return i;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, 1, vk_remap(remap, rsx_format), 0, &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h;
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    o->view_link = t->view_link;
    t->view_link = hd;
    return hd;
}
/* ---- colour feedback snapshots ---------------------------------------------
 * A draw that samples a colour target it is also writing (in-place deferred
 * lighting: read the albedo, write the lit colour over it) gets a copy of
 * that target taken just before it. The engine asks for one per such draw
 * (rsx_draw_backend.color_snapshot) and releases the previous one; without
 * this hook it falls back to the guest-memory bytes at the target's address,
 * which hold whatever was last stored there -- for Twisted Metal the previous
 * frame's UI, lit and composited into the next frame.
 *
 * Every operation here is one synchronous submission, so the copy is already
 * in command order: after the draws before it, before the draw that samples
 * it. The copy is a COLOR object marked `snapshot` so the engine can take a
 * crossbar view of it (vk_eng_surface_view); it is never an attachment.
 * Released copies keep their images in a small pool, since a lit frame asks
 * for one per light. */
#define VK_SNAP_POOL 24
static struct { vk_image im; VkFormat fmt; u32 w, h; u8 one; } s_snap_pool[VK_SNAP_POOL];
static u32 s_snap_pool_n;
static vk_image s_packed_bgra;
static u32 s_packed_w, s_packed_h;
static vk_buffer s_snap_st;         /* depth snapshot bounce buffer (vk_eng_depth_snapshot) */

static void vk_dac_recycle(vk_eng_obj* o);
static void vk_eng_snapshot_recycle(vk_eng_obj* o)
{
    if (o->snapshot == 2) { vk_dac_recycle(o); return; }
    /* Dynamic resolution changes every few frames. A full pool of old
     * sizes used to force allocation/free on every subsequent snapshot. */
    if (s_snap_pool_n == VK_SNAP_POOL && o->im.img) {
        static u32 victim;
        const u32 i = victim++ % VK_SNAP_POOL;
        vk_destroy_image(&s_snap_pool[i].im);
        s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
    }
    if (s_snap_pool_n < VK_SNAP_POOL && o->im.img) {
        s_snap_pool[s_snap_pool_n].im = o->im;
        s_snap_pool[s_snap_pool_n].fmt = o->fmt;
        s_snap_pool[s_snap_pool_n].w = o->w;
        s_snap_pool[s_snap_pool_n].h = o->h;
        s_snap_pool[s_snap_pool_n].one = o->one;
        s_snap_pool_n++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static void vk_eng_snapshot_pool_drain(void)
{
    for (u32 i = 0; i < s_snap_pool_n; i++) vk_destroy_image(&s_snap_pool[i].im);
    s_snap_pool_n = 0;
    vk_destroy_image(&s_packed_bgra);
    s_packed_w = s_packed_h = 0;
    vk_destroy_buffer(&s_snap_st);
}

/* A packed half2 is unpacked into bytes, then exported with .zyxw.
 * RGBA8 therefore stores [Ylo,Xhi,Xlo,Yhi]. A nearest blit to BGRA8
 * gives [Xlo,Xhi,Ylo,Yhi]. A size-compatible raw copy into RG16F keeps
 * all bits, including subnormals. No guest-memory round trip. */
static u32 vk_eng_color_as_rg16f(void* user, u32 surface, u32 w, u32 h)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* e = getenv("VK_PACKED_MOTION");
        enabled = e ? atoi(e) : 1;
    }
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!enabled || !vk_eb_active() || !t || t->fmt != VK_FORMAT_R8G8B8A8_UNORM) return 0;
    if (!w || w > t->w) return 0;
    if (!h || h > t->h) return 0;
    const int fresh = RX(t->one, w) > s_packed_w || h > s_packed_h;
    if (fresh) {
        VkFormatProperties prop;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, VK_FORMAT_B8G8R8A8_UNORM, &prop);
        if (!(prop.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) return 0;
        vk_destroy_image(&s_packed_bgra);
        s_packed_w = s_packed_h = 0;
        if (vk_create_image(&s_packed_bgra, VK_FORMAT_B8G8R8A8_UNORM, RX(t->one, w), RS(h),
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&s_packed_bgra); return 0;
        }
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; ++i)
        if (s_snap_pool[i].fmt == VK_FORMAT_R16G16_SFLOAT && s_snap_pool[i].w == w && s_snap_pool[i].h == h && s_snap_pool[i].one == t->one) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, VK_FORMAT_R16G16_SFLOAT, RX(t->one, w), RY(t->one, h),
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1;
    o->fmt = VK_FORMAT_R16G16_SFLOAT; o->bpp = 4; o->w = w; o->h = h; o->one = t->one;
    if (!s_eb_pending && vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(s_packed_bgra.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    if (fresh) { s_packed_w = RX(t->one, w); s_packed_h = h; }
    VkImageBlit b = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { {0,0,0}, {(int32_t)RX(t->one, w),(int32_t)RY(t->one, h),1} },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { {0,0,0}, {(int32_t)RX(t->one, w),(int32_t)RY(t->one, h),1} },
    };
    vk_gt_mark("rg16f", w, h, 0);
    pvkCmdBlitImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL, s_packed_bgra.img,
                    VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    vk_barrier_image(s_packed_bgra.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = {RX(t->one, w),RY(t->one, h),1},
    };
    pvkCmdCopyImage(s_vk.cmd, s_packed_bgra.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_cmd_after_everything(s_vk.cmd);
    vk_eb_recorded();
    return hd;
}

static u32 vk_eng_color_copy(void* user, u32 surface, u32 cw, u32 ch);
static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    return vk_eng_color_copy(user, surface, 0, 0);
}
/* rsx_draw_backend.color_subrect: the snapshot of only the top-left w x h. */
static u32 vk_eng_color_subrect(void* user, u32 surface, u32 w, u32 h)
{
    return (w && h) ? vk_eng_color_copy(user, surface, w, h) : 0;
}
static u32 vk_eng_color_copy(void* user, u32 surface, u32 cw, u32 ch)
{
    (void)user;
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot) return 0;
    const u32 w = (cw && cw < t->w) ? cw : t->w, h = (ch && ch < t->h) ? ch : t->h;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++)
        if (s_snap_pool[i].fmt == t->fmt && s_snap_pool[i].w == w && s_snap_pool[i].h == h && s_snap_pool[i].one == t->one) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, t->fmt, RX(t->one, w), RY(t->one, h),
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = w; o->h = h; o->one = t->one;
    /* Batched: the copy joins the open batch in command order (after the
     * draws that wrote the target, before the draw that samples the copy;
     * full barriers on both sides) instead of a flush plus a submission and
     * a wait of its own -- ~10000 of each per 20 s of a MotorStorm race. */
    const int batch = vk_eb_active();
    if (batch ? (!s_eb_pending && vk_begin()) : vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_rp_close();
    if (batch) vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { RX(t->one, w), RY(t->one, h), 1 },
    };
    vk_gt_mark("snapshot", w, h, s_gt.by ? surface : 0);
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    /* The copy, made visible to whatever samples it next. */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) { vk_cmd_after_everything(s_vk.cmd); vk_eb_recorded(); return hd; }
    if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    return hd;
}

/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Each depth target keeps ONE snapshot texture (its handle in `surface`),
 * refilled on every request, so nothing accumulates however often the engine
 * invalidates and asks again; it goes when the depth target goes.
 *
 * MotorStorm port: asked for the whole target, the snapshot is a view of the depth itself. The engine
 * never samples the target it is drawing into, takes the snapshot anew after a write, and every pass
 * starts behind a full barrier, so the reads see what the copy held. The copy of the scaled shadow map
 * was 1.4 ms of the video card's 7.5 a frame. VK_DEPTH_COPY=1: the copy, always. */
static u32 vk_eng_depth_view(void* user, vk_eng_obj* z)
{
    vk_eng_obj* t = vk_eng_get(z->surface, VK_ENG_TEXTURE);
    if (t && !t->im.img) return z->surface;
    static int ok = -1;
    if (ok < 0) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
        ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    }
    if (!ok) return 0;
    if (t) vk_eng_release(user, z->surface);
    z->surface = 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageViewCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = z->im.img,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
                                 .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    if (pvkCreateImageView(s_vk.device, &ci, NULL, &o->im.view) != VK_SUCCESS) { memset(o, 0, sizeof *o); return 0; }
    o->kind = VK_ENG_TEXTURE; o->fmt = VK_FORMAT_R32_SFLOAT; o->bpp = 4; o->w = z->w; o->h = z->h; o->one = z->one;
    z->surface = hd;
    return hd;
}
static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return 0;
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        static int warned_fmt;
        if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                                  (int)s_vk.depth_format); warned_fmt = 1; }
        return 0;
    }
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!w || !h) return 0;
    if (z->im.dview && w == z->w && h == z->h && RY(z->one, h) == z->rows) {
        const u32 view = vk_eng_depth_view(user, z);
        if (view) return view;
    }

    u32 snap = z->surface;
    vk_eng_obj* t = vk_eng_get(snap, VK_ENG_TEXTURE);
    if (!t || t->w != w || t->h != h || !t->im.img) {
        if (t) vk_eng_release(user, snap);
        z->surface = 0;
        snap = vk_eng_alloc();
        if (!snap) return 0;
        t = &s_eobj[snap];
        if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, RX(z->one, w), RY(z->one, h),
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
        }
        t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h; t->one = z->one;
        z = vk_eng_get(depth, VK_ENG_DEPTH);          /* same slot; reload for clarity */
        z->surface = snap;
        if (vk_begin()) return 0;
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_submit_and_wait()) return 0;
    }

    /* The bounce buffer stays (device-local when the device has it, grown as
     * needed): a fresh host buffer per snapshot cost ~4.8 ms each, 375 times
     * in 20 s of God of War: Ascension's first level. With draw batching the
     * copies join the open batch instead of a submission of their own; the
     * draws that sample the snapshot come after them in the same buffer, and
     * each batched draw starts with a full memory barrier. */
    const VkDeviceSize need = (VkDeviceSize)RX(z->one, w) * RY(z->one, h) * 4u;
    if (s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);                   /* flushes a pending batch first */
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    vk_buffer st = s_snap_st;
    const int batch = vk_eb_active();
    int rc = (batch && s_eb_pending) ? 0 : vk_begin();
    vk_rp_close();
    if (!rc && batch) vk_cmd_after_everything(s_vk.cmd);
    if (!rc) {
        vk_gt_mark("depth copy", w, h, 0);
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { RX(z->one, w), RY(z->one, h), 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { RX(z->one, w), RY(z->one, h), 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        if (batch) {
            vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (++s_eb_pending >= vk_eb_max()) vk_eng_next();
        } else
            rc = vk_submit_and_wait();
    }
    return rc ? 0 : snap;
}
/* The depth aspect of a D32_SFLOAT target copies out as 32-bit floats, which
 * is what the engine asks for; other depth formats report failure. */
static int vk_eng_depth_readback(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                                 float* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !out || !w || !h || x + w > z->w || y + h > z->h ||
        out_pitch < w * 4u || (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
                                  s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
        return -1;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)w * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return -1;
    const int scaled = vk_res_on() && z->one != VK_ONE;
    const vk_image* const small = scaled ? vk_res_temp(s_vk.depth_format, s_vk.depth_aspect, w, h) : NULL;
    if (scaled && !small) return -1;
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        VkImage from = z->im.img;
        u32 fx = x, fy = y;
        if (small) {
            const VkImageBlit b = vk_res_blit(VK_IMAGE_ASPECT_DEPTH_BIT, PX(z->one, x), RY(z->one, y),
                                              PX(z->one, x + w) - PX(z->one, x), RY(z->one, y + h) - RY(z->one, y), 0, 0, w, h);
            vk_cmd_after_everything(s_vk.cmd);
            pvkCmdBlitImage(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, small->img, VK_IMAGE_LAYOUT_GENERAL,
                            1, &b, VK_FILTER_NEAREST);
            vk_cmd_after_everything(s_vk.cmd);
            from = small->img; fx = fy = 0;
        }
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)fx, (int32_t)fy, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        rc = vk_submit_and_wait();
        if (!rc) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch,
                       (const u8*)st->ptr + (size_t)row * w * 4u, (size_t)w * 4u);
        }
    }
    return rc ? -1 : 0;
}
/* ---- E2: pipelines and draws ---------------------------------------------
 * A pipeline handle carries the two translated modules and the render state
 * the engine keyed it on. Topology is not part of that key (Metal sets it on
 * the encoder), but Vulkan 1.0 bakes it into the pipeline, so each handle
 * builds its VkPipeline per topology on first use.
 *
 * Bindings are the translator's contract (rsx_shader_spirv.h), and the set
 * layout, pipeline layout, descriptor set and constant UBO are the ones the
 * vtable guest path already creates. Vertex inputs are the engine's compact
 * layout: slot n is a float4 at n*16, at location n, as Metal reads it.
 * Known gaps, stated rather than guessed: vertex-texture units (their
 * samplers s0..s3 would alias the pixel samplers' binding), colour targets
 * other than RGBA8 and RGBA16F, depth-only passes, and stencil (the depth format
 * has no stencil aspect yet, so the test is inert). */
/* As many as the engine keeps (ENG_MAX_PIPELINES in rsx_draw_engine.c). God of
 * War: Ascension selects ~740 distinct fragment programs in its first level on
 * top of the menu's; with 512 slots every later pipeline failed silently and the
 * level drew nothing but its clears. */
#define VK_ENG_MAX_PIPE   32768
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_FB_CACHE   64

typedef struct vk_eng_pipe {
    int                 used;
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    VkFormat            rt_fmt;          /* picks the render pass it is built against */
    u32                 cube_mask;       /* TextureCube units, << 16 Texture3D ones: the split set layout */
    VkPipeline          variant[VK_ENG_TOPOLOGIES];
    int                 pending;         /* atomic: its shaders are still being translated */
    u64                 vs_blocks[2];    /* vertex constants it can read, a bit per 8 registers */
    int                 vertex_id;       /* counts vertices itself: the draw must start at 0 */
    u32                 ps_id;           /* vk_gt_program */
} vk_eng_pipe;

/* Most vertex programs name a few dozen of the 512 registers; only those that index (skinned ones)
 * need the lot. The names are in the translated text. */
#define VK_VS_BLOCK (8u * 16u)           /* bytes */
static void vk_vs_reads(vk_eng_pipe* P, const char* hlsl)
{
    P->vertex_id = strstr(hlsl, "SV_VertexID") != NULL;
    P->vs_blocks[0] = 0; P->vs_blocks[1] = 1;               /* 512, 513: the viewport transform */
    for (const char* c = hlsl; (c = strstr(c, "vp_c[")) != NULL; ) {
        c += 5;
        char* end;
        const unsigned long k = strtoul(c, &end, 10);
        if (end == c || *end != ']' || k > 512u) { P->vs_blocks[0] = P->vs_blocks[1] = ~0ull; return; }
        if (k < 512u) P->vs_blocks[0] |= 1ull << (k >> 3);  /* 512: the declaration */
    }
}

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];

static struct {
    VkRenderPass rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1]; /* by format, colour count */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    u8*          ucpu;                /* the constants, in the shared UBO's layout */
    /* MotorStorm port: a draw whose constants equal the previous draw's reuses
     * that draw's slice of the batch's UB ring (no 8 KB copy into WC memory). */
    /* vs_gen/ps_gen: s_eb.gen + 1 while last_uvs/last_ups (slices of the open
     * batch) hold exactly ucpu's constants; 0 once ucpu changes. */
    u32          vs_gen, ps_gen;
    const u8*    vs_ref;              /* the vertex constants, where the caller keeps them; NULL: ucpu */
    u64          vs_have[2];          /* blocks already in last_uvs */
    u32          tex_gen;             /* ++ when a bound texture or sampler may have changed */
    VkDeviceSize last_uvs, last_ups;
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          tag;                /* warp_tag */
    u32          stencil_ref;
    float        bias_units, bias_slope;
    float        depth_bounds[2];     /* min, max for the next draw */
    vk_buffer    indices;
    u32          warned;
    /* The split set layout (vk_eng_split_layout) and its one set, made the
     * first time a pipeline samples a cube map; the 1x1 cube a cube unit
     * with nothing bound samples. */
    VkDescriptorSetLayout split_layout;
    VkDescriptorPool      split_pool;
    VkDescriptorSet       split_set;
    VkPipelineLayout      split_pipe_layout;
    u32                   dummy_cube, dummy_3d;
} s_e2;

#define VK_ENG_SAMP_CACHE 64
static struct { u64 key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;
#define VK_ENG_SAMP_INDEX_SIZE (2u * VK_ENG_SAMP_CACHE)
/* The ownership array is unchanged. Zero denotes no entry, not key zero. */
static u8 s_esamp_index[VK_ENG_SAMP_INDEX_SIZE];
static int s_esamp_index_on;

static u32 vk_eng_sampler_bucket(u64 key)
{
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    return (u32)key & (VK_ENG_SAMP_INDEX_SIZE - 1u);
}

static void vk_eng_drop_framebuffers(void)
{
    if (vk_busy() && s_e2.fb_count) vk_eng_flush();
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) pvkDestroyFramebuffer(s_vk.device, s_e2.fb[i].fb, NULL);
    s_e2.fb_count = 0;
}

/* The render pass for `n` colour attachments of format `cf` plus depth,
 * LOAD/STORE in GENERAL like the vtable path's: clears are separate
 * operations. An MRT set shares target A's format (engine contract). */
static VkRenderPass vk_eng_render_pass_make(VkFormat cf, u32 n)
{
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i <= n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? cf : s_vk.depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            /* Stencil lives across draws like depth does (a title writes it in
             * one pass and tests it in the next); ignored for colour and for
             * depth formats without stencil. */
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n + 1, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return rp;
}

/* Objects made on first use by the drawing thread or a shader thread. */
static pthread_mutex_t s_lazy_mu = PTHREAD_MUTEX_INITIALIZER;
static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    VkRenderPass rp = __atomic_load_n(&s_e2.rp[fi][n], __ATOMIC_ACQUIRE);
    if (rp) return rp;
    pthread_mutex_lock(&s_lazy_mu);
    rp = s_e2.rp[fi][n];
    if (!rp && (rp = vk_eng_render_pass_make(cf, n)))
        __atomic_store_n(&s_e2.rp[fi][n], rp, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lazy_mu);
    return rp;
}

/* Tables carried from the Metal backend, itself copied from the D3D12 live
 * draw engine a title has shipped on. */
static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;                  /* FUNC_ADD 0x8006 */
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

/* The game draws one surface several times with different programs (depth, shading, layers of the
 * road) and compares the depths. RSX computes c0..c3 * position the same way in each; a host
 * compiler may fuse a multiply and an add in one and not in another, and the last bit then decides
 * which layer is seen: patches of the road flicker. Marks gl_Position Invariant, as RPCS3 does.
 * Returns the new length. VK_INVARIANT=0: left as translated. */
static u32 vk_spv_invariant(u32* spv, u32 words, u32 cap)
{
    if (words < 6u || words + 4u > cap) return words;
    for (u32 at = 5; at < words; ) {
        const u32 n = spv[at] >> 16, op = spv[at] & 0xFFFFu;
        if (!n || at + n > words || op == 54u) break;            /* OpFunction: past the decorations */
        const int var = op == 71u && n == 4u && spv[at + 2] == 11u && spv[at + 3] == 0u;      /* OpDecorate BuiltIn Position */
        const int mem = op == 72u && n == 5u && spv[at + 3] == 11u && spv[at + 4] == 0u;      /* OpMemberDecorate */
        at += n;
        if (!var && !mem) continue;
        const u32 add = n - 1u;
        memmove(spv + at + add, spv + at, (size_t)(words - at) * 4u);
        memcpy(spv + at, spv + at - n, (size_t)add * 4u);
        spv[at] = (add << 16) | op; spv[at + add - 1u] = 18u;    /* Invariant */
        return words + add;
    }
    return words;
}
static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out)
{
    /* Runs on any thread, so nothing of s_g's scratch here. */
    static _Thread_local u32* spv;
    static _Thread_local char log[1024];
    u32 words = 0;
    if (!spv && !(spv = (u32*)malloc(VK_SPV_WORDS * sizeof(u32)))) return -1;
    log[0] = 0;
    if (rsx_hlsl_to_spirv(hlsl, stage, spv, VK_SPV_WORDS, &words, log, sizeof log) || !words) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", log);
        return -1;
    }
    if (stage == RSX_SHADER_STAGE_VERTEX) {
        const char* e = getenv("VK_INVARIANT");
        const u32 was = words;
        if (!(e && *e == '0')) words = vk_spv_invariant(spv, words, VK_SPV_WORDS);
        if (words == was && !(e && *e == '0')) VK_LOG("engine: vertex program without a position to mark invariant\n");
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = spv };
    return pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* ---- shader translation threads ----
 * A shader seen for the first time takes 20-150 ms to translate, and a new
 * scene brings dozens in one frame. pipeline_create queues the pair and
 * returns; the first draw that needs the pipeline waits for it, translating
 * queued shaders itself meanwhile. The picture is the same as with
 * RSX_SHADER_THREADS=0, which translates in pipeline_create. */
typedef struct vk_shjob { struct vk_shjob* next; vk_eng_pipe* P; char *vs, *ps; } vk_shjob;
static struct {
    pthread_mutex_t mu; pthread_cond_t work, done;
    vk_shjob *head, *tail;
    int threads;                         /* -1: not started */
} s_sh = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, -1 };

static VkPipeline vk_eng_variant_make(vk_eng_pipe* P, u32 topo_idx);
static u32 vk_eng_cube_units(const char* ps_hlsl);

/* ---- pipelines of earlier runs ----
 * <PS3RECOMP_SPIRV_CACHE>/pipelines.bin lists every pipeline a run has built.
 * The next run builds them all again in the background from its first
 * pipeline on, and pipeline_create's job takes the finished one from here.
 * RSX_PIPELINE_WARM=0 turns it off. */
typedef struct {
    u64 vs, ps;                          /* rsx_spirv_cache_id */
    rsx_be_render_state rs;
    u32 nslots, stride, rt_count, rt_fmt;
} vk_warm_rec;
#define VK_WARM_MAGIC 0x31505752u        /* "RWP1" */
#define VK_WARM_MAX   16384u
#define VK_WARM_THREADS 3
static struct {
    VkPipeline* pipe;                    /* pipe[i]: rec[i] built and not taken yet */
    vk_warm_rec* rec; u32 n, next, cap;  /* rec[0..n): known; [next..loaded): still to build */
    u32 loaded, active, built;
    int fd;                              /* -1: no list */
    u64 t0;
} s_warm = { .fd = -1 };

static void vk_warm_load(void)           /* s_sh.mu held */
{
    const char* e = getenv("RSX_PIPELINE_WARM");
    const char* dir = getenv("PS3RECOMP_SPIRV_CACHE");
    if ((e && *e == '0') || !dir || !*dir) return;
    char path[1200];
    if (snprintf(path, sizeof path, "%s/pipelines.bin", dir) >= (int)sizeof path) return;
    const u32 want[2] = { VK_WARM_MAGIC, (u32)sizeof(vk_warm_rec) };
    u32 have[2] = { 0, 0 };
    int fd = open(path, O_RDWR | O_BINARY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return; }
    if (st.st_size && (pread(fd, have, sizeof have, 0) != sizeof have || memcmp(have, want, sizeof want))) {
        if (ftruncate(fd, 0)) { close(fd); return; }     /* another build's layout */
        st.st_size = 0;
    }
    if (!st.st_size && write(fd, want, sizeof want) != sizeof want) { close(fd); return; }
    s_warm.rec = (vk_warm_rec*)malloc(VK_WARM_MAX * sizeof(vk_warm_rec));
    s_warm.pipe = (VkPipeline*)calloc(VK_WARM_MAX, sizeof(VkPipeline));
    if (!s_warm.rec || !s_warm.pipe) { free(s_warm.rec); s_warm.rec = NULL; close(fd); return; }
    s_warm.cap = VK_WARM_MAX;
    if (st.st_size > (off_t)sizeof want) {
        const ssize_t got = pread(fd, s_warm.rec, VK_WARM_MAX * sizeof(vk_warm_rec), sizeof want);
        s_warm.n = s_warm.loaded = got > 0 ? (u32)((size_t)got / sizeof(vk_warm_rec)) : 0;
    }
    s_warm.fd = fd;
    s_warm.t0 = ps3_ft_now();
}

/* s_sh.mu held. Lists the pipeline if it is new; else hands over the one built for it, if any. */
static VkPipeline vk_warm_take(const vk_warm_rec* r)
{
    for (u32 i = 0; i < s_warm.n; i++)
        if (!memcmp(&s_warm.rec[i], r, sizeof *r)) {
            const VkPipeline p = s_warm.pipe[i];
            s_warm.pipe[i] = VK_NULL_HANDLE;
            return p;
        }
    if (s_warm.fd >= 0 && s_warm.n < s_warm.cap) {
        s_warm.rec[s_warm.n++] = *r;
        if (write(s_warm.fd, r, sizeof *r) != sizeof *r) { close(s_warm.fd); s_warm.fd = -1; }
    }
    return VK_NULL_HANDLE;
}

/* Builds one listed pipeline; called and returns with s_sh.mu held. */
static void vk_warm_run(void)
{
    const u32 at = s_warm.next++;
    const vk_warm_rec r = s_warm.rec[at];
    s_warm.active++;
    pthread_mutex_unlock(&s_sh.mu);
    vk_eng_pipe P;
    memset(&P, 0, sizeof P);
    char* vs = rsx_spirv_cache_source(r.vs, RSX_SHADER_STAGE_VERTEX);
    char* ps = rsx_spirv_cache_source(r.ps, RSX_SHADER_STAGE_FRAGMENT);
    const u32 tri = (u32)RSX_TOPOLOGY_TRIANGLES - 1u;
    if (vs && ps && r.nslots <= VK_GUEST_ATTRS && r.rt_count >= 1 && r.rt_count <= RSX_BE_MAX_COLOR_TARGETS &&
        !vk_eng_translate(vs, RSX_SHADER_STAGE_VERTEX, &P.vs) &&
        !vk_eng_translate(ps, RSX_SHADER_STAGE_FRAGMENT, &P.fs)) {
        P.rs = r.rs; P.nslots = r.nslots; P.stride = r.stride; P.rt_count = r.rt_count;
        P.rt_fmt = (VkFormat)r.rt_fmt;
        P.cube_mask = vk_eng_cube_units(ps);
        vk_eng_variant_make(&P, tri);
    }
    free(vs); free(ps);
    const int ok = P.variant[tri] != VK_NULL_HANDLE;
    if (P.vs) pvkDestroyShaderModule(s_vk.device, P.vs, NULL);
    if (P.fs) pvkDestroyShaderModule(s_vk.device, P.fs, NULL);
    pthread_mutex_lock(&s_sh.mu);
    s_warm.pipe[at] = P.variant[tri];
    s_warm.active--;
    s_warm.built += (u32)ok;
    if (s_warm.next >= s_warm.loaded && !s_warm.active) {
        VK_LOG("engine: %u of %u pipelines of earlier runs ready after %.1f s\n",
               s_warm.built, s_warm.loaded, (double)(ps3_ft_now() - s_warm.t0) / 1e9);
        pthread_cond_broadcast(&s_sh.done);
    }
}
static void vk_warm_stop(void)
{
    pthread_mutex_lock(&s_sh.mu);
    s_warm.next = s_warm.loaded;
    while (s_warm.active) pthread_cond_wait(&s_sh.done, &s_sh.mu);
    for (u32 i = 0; i < s_warm.loaded; i++)
        if (s_warm.pipe[i]) { pvkDestroyPipeline(s_vk.device, s_warm.pipe[i], NULL); s_warm.pipe[i] = VK_NULL_HANDLE; }
    pthread_mutex_unlock(&s_sh.mu);
}

/* Takes the oldest job and runs it; called and returns with s_sh.mu held. */
static void vk_shjob_run(void)
{
    vk_shjob* j = s_sh.head;
    s_sh.head = j->next;
    if (!s_sh.head) s_sh.tail = NULL;
    pthread_mutex_unlock(&s_sh.mu);
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (vk_eng_translate(j->vs, RSX_SHADER_STAGE_VERTEX, &vs)) vs = VK_NULL_HANDLE;
    else if (vk_eng_translate(j->ps, RSX_SHADER_STAGE_FRAGMENT, &fs)) {
        pvkDestroyShaderModule(s_vk.device, vs, NULL);
        vs = fs = VK_NULL_HANDLE;
    }
    j->P->vs = vs; j->P->fs = fs;        /* both null: draws with it are dropped */
    vk_warm_rec rec;
    memset(&rec, 0, sizeof rec);
    if (fs && s_warm.rec) {
        rec.vs = rsx_spirv_cache_id(j->vs, RSX_SHADER_STAGE_VERTEX);
        rec.ps = rsx_spirv_cache_id(j->ps, RSX_SHADER_STAGE_FRAGMENT);
        rec.rs = j->P->rs;
        /* Registers the pipeline does not read would only make duplicates. */
        rsx_be_render_state* q = &rec.rs;
        q->alpha_test_enable = q->alpha_func = q->alpha_ref_raw = q->alpha_ref_format = q->rt_fp16 = 0;
        if (!q->depth_test) q->depth_write = 0;
        if (!q->cull_enable) q->cull_face = 0;
        if (!q->stencil_enable) {
            q->stencil_two_sided = q->s_func = q->s_func_mask = q->s_write_mask = 0;
            q->s_fail = q->s_zfail = q->s_zpass = 0;
        }
        if (!q->stencil_two_sided) q->bs_func = q->bs_fail = q->bs_zfail = q->bs_zpass = 0;
        rec.nslots = j->P->nslots; rec.stride = j->P->stride;
        rec.rt_count = j->P->rt_count; rec.rt_fmt = (u32)j->P->rt_fmt;
    }
    /* The driver's own compile, another 10-100 ms: nearly every draw is a
     * triangle list. Other topologies are built by their first draw. */
    const u32 tri = (u32)RSX_TOPOLOGY_TRIANGLES - 1u;
    if (rec.vs) {
        pthread_mutex_lock(&s_sh.mu);
        j->P->variant[tri] = vk_warm_take(&rec);
        pthread_mutex_unlock(&s_sh.mu);
    }
    if (fs && !j->P->variant[tri]) vk_eng_variant_make(j->P, tri);
    pthread_mutex_lock(&s_sh.mu);
    __atomic_store_n(&j->P->pending, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_sh.done);
    free(j->vs); free(j->ps); free(j);
}

static void* vk_shader_thread(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "rsx-shader");
    pthread_mutex_lock(&s_sh.mu);
    for (;;) {
        if (s_sh.head) vk_shjob_run();
        else if (s_warm.next < s_warm.loaded && s_warm.active < VK_WARM_THREADS) vk_warm_run();
        else pthread_cond_wait(&s_sh.work, &s_sh.mu);
    }
    return NULL;
}

static void vk_eng_pipe_wait(vk_eng_pipe* P)
{
    if (!__atomic_load_n(&P->pending, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&s_sh.mu);
    while (__atomic_load_n(&P->pending, __ATOMIC_ACQUIRE)) {
        if (s_sh.head) vk_shjob_run();
        else pthread_cond_wait(&s_sh.done, &s_sh.mu);
    }
    pthread_mutex_unlock(&s_sh.mu);
}

/* 1: queued. 0: the caller translates. Only the engine's thread calls it. */
static int vk_shader_queue(vk_eng_pipe* P, const char* vs, const char* ps)
{
    if (s_sh.threads < 0) {
        const char* e = getenv("RSX_SHADER_THREADS");
        int want = e ? atoi(e) : 6;
        if (want > 16) want = 16;
        s_sh.threads = 0;
        if (want > 0) { pthread_mutex_lock(&s_sh.mu); vk_warm_load(); pthread_mutex_unlock(&s_sh.mu); }
        for (int i = 0; i < want; i++) {
            pthread_t t;
            if (!pthread_create(&t, NULL, vk_shader_thread, NULL)) { pthread_detach(t); s_sh.threads++; }
        }
    }
    if (!s_sh.threads) return 0;
    vk_shjob* j = (vk_shjob*)calloc(1, sizeof *j);
    if (!j) return 0;
    j->P = P; j->vs = strdup(vs); j->ps = strdup(ps);
    if (!j->vs || !j->ps) { free(j->vs); free(j->ps); free(j); return 0; }
    pthread_mutex_lock(&s_sh.mu);
    P->pending = 1;
    if (s_sh.tail) s_sh.tail->next = j; else s_sh.head = j;
    s_sh.tail = j;
    pthread_cond_signal(&s_sh.work);
    pthread_mutex_unlock(&s_sh.mu);
    return 1;
}

/* A pixel program with a cube unit declares all sixteen units one by one
 * (TextureCube or Texture2D rsx_texN : register(tN)) instead of the
 * Texture2D array, and register(tN) is binding RSX_SPIRV_TEXTURE_BINDING + N
 * (rsx_shader_spirv.h): sixteen single bindings, where the shared layout has
 * one binding of sixteen. Those pipelines use this layout, made on first use
 * so a title without cube maps never builds it. */
static VkPipelineLayout vk_eng_split_layout_make(void)
{
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[3 + RSX_MAX_TEXTURES];
    b[0] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL };
    b[1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL };
    b[2] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER,
                                           RSX_MAX_TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        b[3 + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 3 + RSX_MAX_TEXTURES, .pBindings = b };
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_e2.split_layout) != VK_SUCCESS ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_e2.split_pool) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_e2.split_pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_e2.split_set) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &pl) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return pl;
}
static VkPipelineLayout vk_eng_split_layout(void)
{
    VkPipelineLayout pl = __atomic_load_n(&s_e2.split_pipe_layout, __ATOMIC_ACQUIRE);
    if (pl) return pl;
    pthread_mutex_lock(&s_lazy_mu);
    pl = s_e2.split_pipe_layout;
    if (!pl && (pl = vk_eng_split_layout_make()))
        __atomic_store_n(&s_e2.split_pipe_layout, pl, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lazy_mu);
    return pl;
}

/* Which units a pixel program declares as TextureCube, and in the upper half as Texture3D. */
static u32 vk_eng_cube_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
        snprintf(decl, sizeof decl, "Texture3D   rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 0x10000u << u;
    }
    return mask;
}

/* Two kinds of MotorStorm programs depend on whether a guest pixel is odd or even, and scaled pixels are
 * neither. NULL = use `hlsl` as it is. VK_GRID_FIX=0: leave them alone.
 *  - Soft shadow edges move their four taps by a 2x2 pattern. Scaled, that is a comb three pixels wide that
 *    stays with the screen while the road runs under it. All four places of the pattern are taken instead.
 *  - Joining the half-size particles to the scene picks bilinear weights (9 3 3 1, of 16) by the pattern.
 *    Scaled, the edge of smoke turns into steps. The four taps get equal weights instead. */
static char* vk_res_grid(const char* hlsl)
{
    static const char wpos[] = "_rsx_wpos(input.position)", entry[] = "PSOutput main(PSInput input) {\n",
                      weights[] = "(frac((r[0]).zwzz)) * 2.0;", equal[] = "(float4(0.5, 0.0, 0.5, 0.5));";
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_GRID_FIX"); on = !(e && *e == '0'); }
    if (!vk_res_on() || !on) return NULL;
    const size_t cap = strlen(hlsl) + 900;
    const char* at = strstr(hlsl, weights);
    if (at && !strstr(hlsl, wpos)) {
        char* const out = (char*)malloc(cap);
        if (out) snprintf(out, cap, "%.*s%s%s", (int)(at - hlsl), hlsl, equal, at + strlen(weights));
        return out;
    }
    const char* const use = strstr(hlsl, wpos);
    at = strstr(hlsl, entry);
    if (!use || !at || strstr(use + 1, wpos) || !strstr(hlsl, "float4 _rsx_shadow") || !strstr(use, "(frac((r[0]).xyzw)) * 2.0;")) return NULL;
    char* const out = (char*)malloc(cap);
    if (!out) return NULL;
    int n = snprintf(out, cap, "%.*sPSOutput _rsx_one(PSInput input) {\n%s\n"
                     "PSOutput main(PSInput input) {\n    PSOutput sum = (PSOutput)0;\n"
                     "    [unroll] for (uint i = 0u; i < 4u; i++) {\n"
                     "        input.position.xy = float2(i & 1u, i >> 1) + 0.5;\n        PSOutput one = _rsx_one(input);\n",
                     (int)(at - hlsl), hlsl, at + strlen(entry));
    for (u32 t = 0; t < RSX_BE_MAX_COLOR_TARGETS; t++) {
        char decl[24];
        snprintf(decl, sizeof decl, "SV_TARGET%u;", t);
        if (strstr(hlsl, decl)) n += snprintf(out + n, cap - (size_t)n, "        sum.t%u += one.t%u * 0.25;\n", t, t);
    }
    snprintf(out + n, cap - (size_t)n, "    }\n    return sum;\n}\n");
    return out;
}

/* The four texels of a shadow lookup (fp_shadow_helper) in one fetch, the same four: the point asked for is the corner
 * they share. Soft shadows take 16 lookups a pixel. `hlsl` or a changed copy of it, `was` freed. VK_SHADOW_GATHER=0: one by one. */
static char* vk_shadow_gather(const char* hlsl, char* was)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_SHADOW_GATHER"); on = !(e && *e == '0'); }
    if (!on || !strstr(hlsl, "float4 _rsx_shadow")) return was;
    char* const out = strdup(hlsl);
    if (!out) return was;
    int n = 0;
    for (u32 u = 0; u < 16u; u++) for (int k = 0; k < 2; k++) {
        char tex[24], old[900], now[600];
        snprintf(tex, sizeof tex, k ? "rsx_tex%u" : "rsx_tex[%u]", u);
        size_t at = 0;
        for (u32 tap = 0; tap < 4u; tap++)
            at += (size_t)snprintf(old + at, sizeof old - at, "    float d%u = %s.SampleLevel(rsx_samp[%u], (base + float2(%s, %s)) / size, 0.0).r;\n"
                                   "    float c%u = _rsx_shadow_cmp%u(reference, d%u);\n", tap, tex, u, (tap & 1u) ? "1.5" : "0.5", (tap & 2u) ? "1.5" : "0.5", tap, u, tap);
        char* const hit = strstr(out, old);
        if (!hit) continue;
        const size_t len = (size_t)snprintf(now, sizeof now, "    float4 four = %s.Gather(rsx_samp[%u], (base + 1.0) / size);\n"
            "    float c0 = _rsx_shadow_cmp%u(reference, four.w); float c1 = _rsx_shadow_cmp%u(reference, four.z);\n"
            "    float c2 = _rsx_shadow_cmp%u(reference, four.x); float c3 = _rsx_shadow_cmp%u(reference, four.y);\n", tex, u, u, u, u, u);
        memcpy(hit, now, len);                  /* shorter than what it replaces */
        memmove(hit + len, hit + at, strlen(hit + at) + 1u);
        n++;
    }
    if (!n) { free(out); return was; }
    free(was);
    return out;
}

/* WPOS counts guest pixels: divide the scaled position first thing in main. A program without
 * WPOS keeps its text, so its cached translation too. NULL = use `hlsl` as it is. */
static char* vk_res_wpos(const char* hlsl)
{
    static const char* const entries[] = { "main(PSInput input) : SV_TARGET {\n", "main(PSInput input) {\n" };
    if (!vk_res_on() || !strstr(hlsl, "_rsx_wpos(input.position)")) return NULL;
    const char* body = NULL;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0] && !body; ++i) {
        const char* at = strstr(hlsl, entries[i]);
        if (at) body = at + strlen(entries[i]);
    }
    if (!body) { VK_LOG("engine: WPOS program without a known entry, position left unscaled\n"); return NULL; }
    const size_t cap = strlen(hlsl) + 460;
    char* const out = (char*)malloc(cap);
    if (out && vk_wide_on()) {                  /* the last number is the kind of the target here */
        const double k = (double)s_res_den / (double)s_res_num, w = k * (double)s_wide_den / (double)s_wide_num, y = s_res_tall ? 1.5 * k : k;
        snprintf(out, cap, "%.*s    input.position.xy = fp_alpha.w == %u.0 ? input.position.xy * float2(%.9f, %.9f) : fp_alpha.w == %u.0 ? (input.position.xy - float2(%u.0, 0.0)) * %.9f"
                 " : fp_alpha.w == %u.0 ? input.position.xy : input.position.xy * %.9f;\n%s",
                 (int)(body - hlsl), hlsl, (unsigned)VK_WIDE, w, y, (unsigned)VK_CANVAS, vk_wide_edge(), k, (unsigned)VK_ONE, k, body);
    } else if (out) snprintf(out, cap, "%.*s    input.position.xy *= float2(abs(fp_alpha.w), fp_alpha.w < 0.0 ? fp_alpha.w * -1.5 : fp_alpha.w);\n%s",
                      (int)(body - hlsl), hlsl, body);
    return out;
}

static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    /* Same gate as Metal: no guest programs, no engine pipelines. */
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout || !vertex_stride) return 0;
    u32 rt_bpp;
    const VkFormat cf = vk_eng_format(rt_fmt, &rt_bpp);
    if (vk_eng_rt_index(cf) < 0) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    static u32 next;
    u32 slot = next;
    while (slot < VK_ENG_MAX_PIPE && s_epipe[slot].used) ++slot;
    if (slot == VK_ENG_MAX_PIPE) {
        for (u32 i = 0; i < next; ++i)
            if (!s_epipe[i].used) { slot = i; break; }
    }
    if (slot == VK_ENG_MAX_PIPE) {
        if (!(s_e2.warned & 128u)) {
            VK_LOG("engine: pipeline table full (%u), draws will drop\n", (unsigned)VK_ENG_MAX_PIPE);
            s_e2.warned |= 128u;
        }
        return 0;
    }
    vk_eng_pipe* P = &s_epipe[slot];
    char* scaled = vk_res_grid(ps_hlsl);
    if (!scaled) scaled = vk_res_wpos(ps_hlsl);
    scaled = vk_shadow_gather(scaled ? scaled : ps_hlsl, scaled);
    const u32 ps_id = vk_gt_program(ps_hlsl, scaled);
    if (scaled) ps_hlsl = scaled;
    memset(P, 0, sizeof *P);
    P->ps_id = ps_id;
    P->rs = *rs;
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    P->rt_fmt = cf;
    P->cube_mask = vk_eng_cube_units(ps_hlsl);
    vk_vs_reads(P, vs_hlsl);
    if (!vk_shader_queue(P, vs_hlsl, ps_hlsl)) {
        if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs)) { memset(P, 0, sizeof *P); free(scaled); return 0; }
        if (vk_eng_translate(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs)) {
            pvkDestroyShaderModule(s_vk.device, P->vs, NULL); memset(P, 0, sizeof *P); free(scaled); return 0;
        }
    }
    free(scaled);
    P->used = 1;
    next = slot + 1u;
    return slot + 1u;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    if (vk_busy()) vk_eng_flush();
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    vk_eng_pipe_wait(P);
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)
        if (P->variant[t]) pvkDestroyPipeline(s_vk.device, P->variant[t], NULL);
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
}

static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx)
{
    vk_eng_pipe_wait(P);
    if (P->variant[topo_idx]) return P->variant[topo_idx];
    return P->vs && P->fs ? vk_eng_variant_make(P, topo_idx) : VK_NULL_HANDLE;
}

static VkPipeline vk_eng_variant_make(vk_eng_pipe* P, u32 topo_idx)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, P->rt_count);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    const VkPipelineLayout layout = P->cube_mask ? vk_eng_split_layout() : s_g.pipe_layout;
    if (!layout) return VK_NULL_HANDLE;
    const rsx_be_render_state* rs = &P->rs;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = P->fs, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, P->stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < P->nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = P->nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[topo_idx] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* CULL_FACE FRONT 0x0404 / BACK 0x0405 / FRONT_AND_BACK 0x0408 (front, as
     * in D3D12 and Metal); FRONT_FACE CCW 0x0901 maps directly: both APIs
     * judge winding on screen, and the Y flip in the vertex stage makes this
     * screen the same one D3D's viewport produces. */
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .depthBiasEnable = VK_TRUE, /* zero factors when polygon offset is off */
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    const int tagged = vw_tagged(rs, P->rt_count);
    if (tagged)                      /* the object's number, for the frames in between */
        front = back = (VkStencilOpState){ .failOp = VK_STENCIL_OP_KEEP, .depthFailOp = VK_STENCIL_OP_KEEP, .passOp = VK_STENCIL_OP_REPLACE,
                                           .compareOp = VK_COMPARE_OP_ALWAYS, .compareMask = 0xFFu, .writeMask = 0xFFu };
    if (rs->stencil_enable && P->rt_count > 1u && !(s_e2.warned & 1024u) && vw_numbers()) {
        VK_LOG("a pass with %u targets uses the stencil itself\n", P->rt_count); s_e2.warned |= 1024u;
    }
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .stencilTestEnable = rs->stencil_enable || tagged ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        /* The bounds themselves are dynamic (vk_eng_set_depth_bounds). */
        .depthBoundsTestEnable = (rs->depth_bounds_test && s_vk.depth_bounds_ok) ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    if (rs->depth_bounds_test && !s_vk.depth_bounds_ok && !(s_e2.warned & 64u)) {
        VK_LOG("engine: the device has no depthBounds; the depth bounds test is ignored\n");
        s_e2.warned |= 64u;
    }
    /* nv40 COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31], any bit set.
     * Target A takes COLOR_MASK and BLEND_ENABLE; targets B..D their own
     * nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of
     * BLEND_ENABLE_MRT, the hardware rule the Metal backend follows. With A's
     * state on every target, a light pass that adds into A with B and C
     * masked off added every light into the G-buffer, and a material pass
     * that writes B and C's alpha with A's alpha masked left them stale.
     * PS3RECOMP_VK_MRT_MASK takes the same values as PS3RECOMP_METAL_MRT_MASK:
     * 1 (default) the hardware rule; 0 target A's state everywhere, the old
     * behaviour; 2 only a target masked off entirely is off, with per-target
     * blend. A device without independentBlend keeps A's state everywhere. */
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    static int mrt_mode_ = -1;      /* any thread: the same value */
    int mrt_mode = __atomic_load_n(&mrt_mode_, __ATOMIC_RELAXED);
    if (mrt_mode < 0) {
        const char* e = getenv("PS3RECOMP_VK_MRT_MASK");
        mrt_mode = e ? atoi(e) : 1;
        __atomic_store_n(&mrt_mode_, mrt_mode, __ATOMIC_RELAXED);
    }
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 r = 0; r < P->rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode != 0 && s_vk.indep_blend_ok) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4u)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = 0;
                if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
                if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
                if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
                if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = P->rt_count, .pAttachments = cba };
    VkDynamicState dyn[5] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
                              VK_DYNAMIC_STATE_DEPTH_BOUNDS };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = s_vk.depth_bounds_ok ? 5u : 4u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = layout, .renderPass = rp, .subpass = 0 };
    if (vk_pso_graphics(&gci, &P->variant[topo_idx], VK_PSO_ENGINE,
                        (u32)(P - s_epipe) + 1u, topo_idx) != VK_SUCCESS) {
        VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        P->variant[topo_idx] = VK_NULL_HANDLE;
    }
    return P->variant[topo_idx];
}

static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_e2.pipeline = pipeline; }

static void vk_eng2_shutdown(void* user)
{
    vk_warm_stop();
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            if (s_e2.rp[f][n]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[f][n], NULL);
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    if (s_e2.split_pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_e2.split_pipe_layout, NULL);
    if (s_e2.split_pool)        pvkDestroyDescriptorPool(s_vk.device, s_e2.split_pool, NULL);
    if (s_e2.split_layout)      pvkDestroyDescriptorSetLayout(s_vk.device, s_e2.split_layout, NULL);
    free(s_e2.ucpu);
    memset(&s_e2, 0, sizeof s_e2);
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
    memset(s_esamp_index, 0, sizeof s_esamp_index);
}

/* Constants are kept in ordinary memory laid out like the shared UBO (vertex
 * at 0, pixel at ps_off) and copied to the GPU per draw: into the draw's ring
 * slice when batched, into the shared UBO otherwise (every such draw is waited
 * on, so overwriting it is safe). Writing them straight into the UBO meant a
 * batched draw read them back out of it, and that memory is host-coherent,
 * i.e. write-combined and uncached on most drivers. */
static u8* vk_eng_ucpu(void)
{
    if (!s_e2.ucpu && s_g.ubo.size) s_e2.ucpu = (u8*)calloc(1, (size_t)s_g.ubo.size);
    return s_e2.ucpu;
}
/* The same without the copy: `data` stays as it is until the next bind of either kind. */
static void vk_eng_bind_vs_constants_ref(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu() || bytes > (u32)s_g.ps_off) { s_e2.vs_bytes = 0; s_e2.vs_gen = 0; s_e2.vs_ref = NULL; return; }
    s_e2.vs_ref = data; s_e2.vs_bytes = bytes; s_e2.vs_gen = 0;
}
static const u8* vk_eng_vs_data(void) { return s_e2.vs_ref ? s_e2.vs_ref : vk_eng_ucpu(); }
/* The blocks P reads and the slice does not have yet. */
static void vk_eng_put_vs(const vk_eng_pipe* P, u8* to, u32 bytes)
{
    const u8* from = vk_eng_vs_data();
    for (u32 w = 0; w < 2u; w++) {
        u64 m = P->vs_blocks[w] & ~s_e2.vs_have[w];
        s_e2.vs_have[w] |= m;
        while (m) {
            const u32 a = (u32)__builtin_ctzll(m);
            const u64 run = ~(m >> a);
            const u32 n = run ? (u32)__builtin_ctzll(run) : 64u;
            u32 at = (w * 64u + a) * VK_VS_BLOCK, len = n * VK_VS_BLOCK;
            if (at < bytes) memcpy(to + at, from + at, len < bytes - at ? len : bytes - at);
            if (a + n >= 64u) break;
            m &= ~0ull << (a + n);
        }
    }
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (s_e2.vs_ref) { s_e2.vs_ref = NULL; s_e2.vs_gen = 0; }
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.vs_bytes = 0; s_e2.vs_gen = 0; return; }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    if (!(bytes == s_e2.vs_bytes && !memcmp(s_e2.ucpu, data, bytes))) {
        memcpy(s_e2.ucpu, data, bytes);
        s_e2.vs_gen = 0;
    }
    s_e2.vs_bytes = bytes;
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.ps_bytes = 0; s_e2.ps_gen = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    if (!(bytes == s_e2.ps_bytes && !memcmp(s_e2.ucpu + s_g.ps_off, data, bytes >= 16u ? bytes - 4u : bytes))) {   /* the last number: vk_res_ps */
        memcpy(s_e2.ucpu + s_g.ps_off, data, bytes);
        s_e2.ps_gen = 0;
    }
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    int same = mask == s_e2.tex_mask;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        const u32 t = on ? textures[u] : 0;
        if (t != s_e2.tex[u]) { s_e2.tex[u] = t; same = 0; }
        if (on && samplers && memcmp(&s_e2.samp[u], &samplers[u], sizeof samplers[u])) { s_e2.samp[u] = samplers[u]; same = 0; }
    }
    s_e2.tex_mask = mask;
    if (!same) s_e2.tex_gen++;
}
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user; (void)textures; (void)samplers;
    if (mask && !(s_e2.warned & 8u)) { VK_LOG("engine: vertex textures not supported yet\n"); s_e2.warned |= 8u; }
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_e2.stencil_ref = ref; }

/* Vulkan wants the bounds inside [0, 1] without VK_EXT_depth_range_unrestricted;
 * a NaN clamps to the open end so a garbage register cannot reject a draw. */
static float vk_depth_bound(float v, float open)
{
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

/* The draw engine selects the RSX point, line or fill offset per draw.
 * Slope is dimensionless. Convert a fixed guest depth step to host units.
 * With D32 float the step varies with the primitive exponent, so use the
 * same Z24 approximation as Metal. MotorStorm's shadow passes use slope
 * alone (factor 3.5, constant 0), independent of that approximation. */
static void vk_eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    const u32 host_bits = s_vk.depth_format == VK_FORMAT_D16_UNORM ? 16u : 24u;
    if (host_bits != depth_bits)
        units *= depth_bits == 16u ? 256.0f : 1.0f / 256.0f;
    s_e2.bias_units = units;
    s_e2.bias_slope = slope;
}

static void vk_eng_set_depth_bounds(void* user, float min, float max)
{
    (void)user;
    s_e2.depth_bounds[0] = vk_depth_bound(min, 0.0f);
    s_e2.depth_bounds[1] = vk_depth_bound(max, 1.0f);
}

static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i];
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (!memcmp(s_e2.fb[i].key, key, sizeof key)) return s_e2.fb[i].fb;
    if (s_e2.fb_count >= VK_ENG_FB_CACHE) vk_eng_drop_framebuffers();
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = s_eobj[rt[i]].im.view;
    if (dview) views[n] = dview;        /* none: a colour-only partial clear */
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + (dview != VK_NULL_HANDLE), .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    return fb;
}

/* A clear limited to a rectangle, in a render pass of its own on the one image. The shadow atlas
 * needs it: MotorStorm clears each of its four 1024x768 cascades just before drawing it, and with
 * whole-target clears only the last (distant) cascade survived, so vehicles cast no shadow. */
static VkRenderPass vk_clear_pass(VkFormat fmt, int depth)
{
    static struct { VkFormat fmt; VkRenderPass rp; } made[8];
    u32 i = 0;
    for (; i < 8 && made[i].rp; i++) if (made[i].fmt == fmt) return made[i].rp;
    if (i == 8) return VK_NULL_HANDLE;
    VkAttachmentDescription att = {
        .format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = depth ? 0u : 1u,
                                 .pColorAttachments = depth ? NULL : &ref,
                                 .pDepthStencilAttachment = depth ? &ref : NULL };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1, .pAttachments = &att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &made[i].rp) != VK_SUCCESS) return made[i].rp = VK_NULL_HANDLE;
    made[i].fmt = fmt;
    return made[i].rp;
}

static void vk_eng_clear_rect(u32 obj, int depth, VkImageAspectFlags aspect, VkClearValue value,
                              u32 x, u32 y, u32 w, u32 h)
{
    vk_eng_obj* o = vk_eng_get(obj, depth ? VK_ENG_DEPTH : VK_ENG_COLOR);
    if (!o || !aspect || x >= o->w || y >= o->h) return;
    if (w > o->w - x) w = o->w - x;
    if (h > o->h - y) h = o->h - y;
    if (!w || !h) return;
    const VkRenderPass rp = vk_clear_pass(depth ? s_vk.depth_format : o->fmt, depth);
    /* Neither key can be a draw's: those name a colour target and a zeta (or the scratch one). */
    const VkFramebuffer fb = !rp ? VK_NULL_HANDLE
        : vk_eng_framebuffer(rp, &obj, depth ? 0u : 1u, depth ? o->im.view : VK_NULL_HANDLE,
                             depth ? obj : 0u, RX(o->one, o->w), depth ? o->rows : RY(o->one, o->h));
    if (!fb) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = fb,
                                  .renderArea = { { 0, 0 }, { RX(o->one, o->w), RY(o->one, o->h) } } };
    vk_gt_mark("clear a part", o->w, o->h, 0);
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const VkClearAttachment ca = { .aspectMask = aspect, .colorAttachment = 0, .clearValue = value };
    u32 cx, cn;
    vk_span(o->one, o->w, x, w, &cx, &cn);
    VkClearRect cr[2] = { { .rect = { { (int32_t)cx, (int32_t)RY(o->one, y) }, { cn, RY(o->one, y + h) - RY(o->one, y) } },
                            .baseArrayLayer = 0, .layerCount = 1 } };
    if (s_clear_sides) {
        cr[1] = cr[0]; cr[0].rect.extent.width = vk_wide_edge();
        cr[1].rect.offset.x = (int32_t)PX(o->one, o->w); cr[1].rect.extent.width = RX(o->one, o->w) - PX(o->one, o->w);
    }
    pvkCmdClearAttachments(s_vk.cmd, 1, &ca, s_clear_sides ? 2 : 1, cr);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_cmd_after_everything(s_vk.cmd);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_eng_clear_color_rect(void* user, u32 surface, const float rgba[4],
                                    u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    VkClearValue v;
    memcpy(v.color.float32, rgba, sizeof v.color.float32);
    vk_eng_clear_rect(surface, 0, VK_IMAGE_ASPECT_COLOR_BIT, v, x, y, w, h);
}

static void vk_eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                            u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    const VkClearValue v = { .depthStencil = { depth_value, stencil } };
    vk_eng_clear_rect(depth, 1, aspect, v, x, y, w, h);
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        s_vk.depth_aspect) || vk_begin())
        return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* Mirror the engine's Metal backend for non-representable border colours. */
static VkSamplerAddressMode vk_eng_wrap(u32 wrap, unsigned border)
{
    if (border == 3u && (wrap & 0xFu) == 4u)
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    return vk_gcm_wrap(wrap);
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates. */
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    const unsigned border = ((d->wrap_s & 0xFu) == 4u || (d->wrap_t & 0xFu) == 4u ||
                             (d->wrap_r & 0xFu) == 4u) ? (d->border & 3u) : 0u;
    u32 lo, hi;
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    const u64 key = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
                  | ((u64)d->mip_present << 3) | ((u64)(d->wrap_s & 0xF) << 4)
                  | ((u64)(d->wrap_t & 0xF) << 8) | ((u64)(d->wrap_r & 0xF) << 12)
                  | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32) | ((u64)border << 48)
                  | ((u64)((u32)(s32)(d->lod_bias * 256.0f) & 0x1FFFu) << 51);
    u32 slot = VK_ENG_SAMP_INDEX_SIZE;
    if (s_esamp_index_on) {
        u32 bucket = vk_eng_sampler_bucket(key);
        for (u32 probe = 0; probe < VK_ENG_SAMP_INDEX_SIZE; probe++) {
            const u32 entry = s_esamp_index[bucket];
            if (!entry) { slot = bucket; break; }
            if (s_esamp[entry - 1u].key == key) return s_esamp[entry - 1u].s;
            bucket = (bucket + 1u) & (VK_ENG_SAMP_INDEX_SIZE - 1u);
        }
    }
    if (slot == VK_ENG_SAMP_INDEX_SIZE)
        for (u32 i = 0; i < s_esamp_count; i++)
            if (s_esamp[i].key == key) return s_esamp[i].s;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) return s_vk.sampler;
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    /* MotorStorm asks for a bias of -0.8 on its scenery, to sharpen what a console without anisotropic
     * filtering would blur; on top of that filtering, which is always on here, it only makes the road
     * shimmer. -1 and below picks a level on purpose and is kept. Between levels the filter is linear for
     * the same reason: with the nearest one, lines run ahead of the car over the ground.
     * VK_LOD_BIAS=1: exactly as the game asks, 0: no bias at all. VK_SAMPLER_LOG=1: every new sampler. */
    static int say = -1, biased;
    if (say < 0) { const char* b = getenv("VK_LOD_BIAS"); biased = b && *b ? atoi(b) : 2; say = vk_env_on("VK_SAMPLER_LOG"); }
    const int sharp = d->min_linear && d->mip_present && s_vk.sampler_anisotropy > 1.0f;
    const int calm = biased == 2 && sharp && d->lod_bias > -1.0f;
    const float bias = !biased || !d->mip_present || (calm && d->lod_bias < 0.0f) ? 0.0f : d->lod_bias;
    if (say) VK_LOG("sampler %u: min %s mag %s mip %s lod %.2f..%.2f bias %+.3f wrap %u/%u\n", s_esamp_count,
                    d->min_linear ? "linear" : "nearest", d->mag_linear ? "linear" : "nearest",
                    !d->mip_present ? "none" : d->mip_linear ? "linear" : "nearest", min_lod, max_lod, d->lod_bias, d->wrap_s, d->wrap_t);
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .mipLodBias = bias,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear || calm ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_eng_wrap(d->wrap_s, border), .addressModeV = vk_eng_wrap(d->wrap_t, border),
        .addressModeW = vk_eng_wrap(d->wrap_r, border),
        /* Do not override point filtering or unmipped lookups, including UI. */
        .anisotropyEnable = sharp,
        .maxAnisotropy = s_vk.sampler_anisotropy,
        .minLod = min_lod, .maxLod = max_lod,
        /* Depth maps can request a far-plane border rather than zero. */
        .borderColor = border == 2u ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                     : border == 1u ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                    : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return s_vk.sampler;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count++].s = smp;
    if (slot != VK_ENG_SAMP_INDEX_SIZE) s_esamp_index[slot] = (u8)s_esamp_count;
    return smp;
}

/* The view a bound engine handle samples through: an uploaded texture, a
 * colour target (bound directly when surface_view was not asked), or a view.
 * A unit gets a view of its own kind only -- a cube for a TextureCube unit, a volume for a Texture3D one, a
 * 2D one otherwise -- and NULL for anything else, which then samples the
 * dummy of the unit's kind. */
static VkImageView vk_eng_sample_view(u32 handle, int want_cube)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind != VK_ENG_TEXTURE && o->kind != VK_ENG_COLOR && o->kind != VK_ENG_VIEW)
        return VK_NULL_HANDLE;
    return ((int)o->cube == want_cube) ? o->im.view : VK_NULL_HANDLE;
}

/* What a cube unit with nothing bound samples: a 1x1 cube, magenta on every
 * face like the 2D dummy, made on first use. */
static VkImageView vk_eng_dummy_cube_view(void)
{
    if (!vk_eng_get(s_e2.dummy_cube, VK_ENG_TEXTURE)) {
        static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
        s_e2.dummy_cube = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 6,
                                                0xAAE4u, 0x85u);
        if (!s_e2.dummy_cube) return VK_NULL_HANDLE;
        for (u32 f = 0; f < 6; f++)
            vk_eng_texture_upload(NULL, s_e2.dummy_cube, f, 0, 1, 1, magenta, 4, 1);
    }
    return s_eobj[s_e2.dummy_cube].im.view;
}

/* The same for a volume unit; white, which the shading round the cars takes as "nothing here". */
static VkImageView vk_eng_dummy_3d_view(void)
{
    if (!vk_eng_get(s_e2.dummy_3d, VK_ENG_TEXTURE)) {
        static const u8 white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
        s_e2.dummy_3d = vk_eng_texture_create_3d(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 1, 0xAAE4u, 0x85u);
        if (!s_e2.dummy_3d) return VK_NULL_HANDLE;
        vk_eng_texture_upload_3d(NULL, s_e2.dummy_3d, 0, 0, 1, 1, white, 4);
    }
    return s_eobj[s_e2.dummy_3d].im.view;
}
/* Both exist, where a pipeline may need them. Making one may flush the batch. */
static int vk_eng_dummies(u32 mask)
{
    return (!(mask & 0xFFFFu) || vk_eng_dummy_cube_view()) && (!(mask >> 16) || vk_eng_dummy_3d_view());
}

/* ---------------------------------------------------------------------------
 * Draw batching (VK_DRAW_BATCH=1)
 *
 * Every vk_eng_draw used to submit its own command buffer and wait on a
 * fence, because the vertex, index and uniform buffers and the descriptor set
 * are single objects rewritten per draw. In God of War: Ascension's first level
 * that was 54,759 draws in 20 s at ~168 us each: the FIFO walker spent 46% of
 * its time blocked on the GPU, the RSX ring drained one draw at a time and the
 * SPU geometry jobs waited for ring space. Batched, a draw takes slices of
 * three ring buffers and a descriptor set from a pool, records into the open
 * command buffer, and only s_eb_pending grows. vk_eng_flush() submits, waits
 * once, and resets the rings and the pool; vk_begin, every object destroy, the
 * present and the engine's own submit point call it first, so all other work
 * keeps seeing everything before it complete. Between batched draws a full
 * memory barrier keeps render-to-texture ordering without tracking.
 * VK_DRAW_BATCH_MAX (default 512) caps the draws per submission.
 * -------------------------------------------------------------------------*/
/* per lane */
#define VK_EB_VB_BYTES   (32u << 20)
#define VK_EB_IB_BYTES   (8u << 20)
#define VK_EB_UB_BYTES   (16u << 20)
#define VK_EB_SB_BYTES   (32u << 20)   /* texture upload staging */
#define VK_EB_RB_BYTES   (4u << 20)    /* deferred readbacks */
#define VK_EB_MAX_SETS   1024u
#define VK_EB_PREFIXES   15u

static struct {
    int              on;            /* -1 undecided, 0 off, 1 on */
    u32              max_draws;
    vk_buffer        vb, ib, ub, sb;
    VkDeviceSize     vb_head, ib_head, ub_head, sb_head, ub_align;
    u32              gen;             /* ++ whenever the rings are emptied */
    VkDescriptorPool pool;
    u32              sets;
    VkCommandBuffer  spare[VK_EB_PREFIXES];
    u32              interval, used, last_cut;
    int              failed;
    unsigned long long prefixes;
    unsigned long long draws, flushes;
} s_eb = { .on = -1 };

/* What a lane owns. The open lane's rings, pool and command buffers are the ones in s_eb and s_vk.cmd. */
#define VK_LANE_READS 16u
typedef struct {
    vk_buffer        vb, ib, ub, sb, rb;
    VkDescriptorPool pool;
    VkCommandBuffer  cmd, spare[VK_EB_PREFIXES];
    VkFence          fence;
    u64              batch;             /* the number of its last submission */
    int              used_pool;
    VkDeviceSize     rb_head;
    u32              reads;
    struct { VkDeviceSize at; void (*done)(const void*, u8*); u8 ctx[128]; } read[VK_LANE_READS];
} vk_lane;
static vk_lane s_lanev[VK_LANES_MAX];

static int vk_lane_make(vk_lane* L, const VkDescriptorPoolCreateInfo* pci)
{
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return vk_create_host_buffer(&L->vb, VK_EB_VB_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !L->vb.coherent ||
           vk_create_host_buffer(&L->ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !L->ib.coherent ||
           vk_create_host_buffer(&L->ub, VK_EB_UB_BYTES + 65536u /* the fixed ranges may reach past the last slice */, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !L->ub.coherent ||
           vk_create_host_buffer(&L->sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !L->sb.coherent ||
           vk_create_host_buffer(&L->rb, VK_EB_RB_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
           pvkCreateDescriptorPool(s_vk.device, pci, NULL, &L->pool) != VK_SUCCESS ||
           pvkCreateFence(s_vk.device, &fci, NULL, &L->fence) != VK_SUCCESS;
}
static void vk_lane_free(vk_lane* L)
{
    vk_destroy_buffer(&L->vb); vk_destroy_buffer(&L->ib); vk_destroy_buffer(&L->ub);
    vk_destroy_buffer(&L->sb); vk_destroy_buffer(&L->rb);
    if (L->pool)  pvkDestroyDescriptorPool(s_vk.device, L->pool, NULL);
    if (L->fence) pvkDestroyFence(s_vk.device, L->fence, NULL);
    memset(L, 0, sizeof *L);                /* its command buffers go with the command pool */
}
/* s_eb takes lane i's things; the open lane's command buffers moved about, so they are put back first. */
static void vk_lane_open(u32 i)
{
    vk_lane* L = &s_lanev[i];
    s_lane = i;
    s_eb.vb = L->vb; s_eb.ib = L->ib; s_eb.ub = L->ub; s_eb.sb = L->sb; s_eb.pool = L->pool;
    s_vk.cmd = L->cmd; memcpy(s_eb.spare, L->spare, sizeof s_eb.spare);
    s_eb.vb_head = s_eb.ib_head = s_eb.ub_head = s_eb.sb_head = 0;
    s_eb.sets = 0; s_eb.gen++;
}
static void vk_lane_put(void)
{
    vk_lane* L = &s_lanev[s_lane];
    L->cmd = s_vk.cmd; memcpy(L->spare, s_eb.spare, sizeof L->spare);
    if (s_eb.sets) L->used_pool = 1;
}
/* ---- visible pixels (NV4097 zpass pixel count) ----
 * Every draw between count_begin and count_end has a query of its own, for a query may not cross a render pass. When the GPU is through
 * with the lane the numbers are added up; a group is handed over once it is closed and none of its queries is out any more. */
#define VK_CQ 1024u                      /* queries a lane (a batch ends after 512 draws); number 0 only says that the lane's pool has been reset */
#define VK_CG 8192u                      /* groups on the way: a street at night asks 1900 times a frame */
static struct {
    int state;                           /* 0: not looked at, 1: ready, -1: impossible */
    VkQueryPool pool[VK_LANES_MAX];
    u32 used[VK_LANES_MAX];
    struct { u16 group, small; } of[VK_LANES_MAX][VK_CQ];
    struct { void (*done)(u32, u32); u32 key, out; double sum; int lost; } g[VK_CG];
    u32 at; int on;                      /* on: g[at] is being drawn */
} s_cq;
static void vk_count_give(u32 k)
{
    void (*const done)(u32, u32) = s_cq.g[k].done;
    s_cq.g[k].done = NULL;
    done(s_cq.g[k].key, s_cq.g[k].lost ? 0xFFFFu : (u32)(s_cq.g[k].sum + 0.5));
}
static void vk_count_lane(u32 i)
{
    const u32 n = s_cq.used[i];
    s_cq.used[i] = 0;
    if (n < 2u) return;
    static u64 got[VK_CQ];
    const int ok = pvkGetQueryPoolResults(s_vk.device, s_cq.pool[i], 1, n - 1u, sizeof got, got, sizeof got[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    const double f = (double)vk_res_f(), wide = (double)s_wide_den / (double)s_wide_num;
    const double small[5] = { 1.0, 1.0 / (f * f), 1.5 / (f * f), (s_res_tall ? 1.5 : 1.0) * wide / (f * f), 1.0 / (f * f) };     /* a guest pixel in host pixels */
    for (u32 q = 1; q < n; q++) {
        const u32 k = s_cq.of[i][q].group;
        if (ok) s_cq.g[k].sum += (double)got[q - 1u] * small[s_cq.of[i][q].small];
        else s_cq.g[k].lost = 1;
        if (!--s_cq.g[k].out && s_cq.g[k].done) vk_count_give(k);
    }
}
static void vk_eng_count_begin(void* user)
{
    (void)user;
    if (!s_cq.state) {
        s_cq.state = -1;
        if (s_vk.count_ok && vk_eb_on()) {
            const VkQueryPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = VK_CQ };
            u32 i = 0;
            while (i < s_lanes && pvkCreateQueryPool(s_vk.device, &ci, NULL, &s_cq.pool[i]) == VK_SUCCESS) i++;
            if (i == s_lanes) s_cq.state = 1;
        }
        VK_LOG("visible pixels: %s\n", s_cq.state > 0 ? "counted" : "not counted");
    }
    if (!s_cq.on) s_cq.at = (s_cq.at + 1u) % VK_CG;    /* else the count begins anew: what is out is no longer asked for */
    if (s_cq.g[s_cq.at].out || s_cq.g[s_cq.at].done) s_cq.at = (s_cq.at + 1u) % VK_CG;
    s_cq.on = !s_cq.g[s_cq.at].out && !s_cq.g[s_cq.at].done;
    if (s_cq.on) { s_cq.g[s_cq.at].sum = 0; s_cq.g[s_cq.at].lost = 0; }
}
static void vk_eng_count_end(void* user, void (*done)(u32, u32), u32 key)
{
    (void)user;
    if (!s_cq.on) { done(key, 0xFFFFu); return; }
    s_cq.on = 0;
    s_cq.g[s_cq.at].done = done; s_cq.g[s_cq.at].key = key;
    if (!s_cq.g[s_cq.at].out) vk_count_give(s_cq.at);
}
/* The batch's command buffer is open and a counted draw comes next: a pool is reset outside a render pass, once a batch. */
static void vk_count_ready(void)
{
    if (s_cq.state <= 0 || s_cq.used[s_lane]) return;
    vk_rp_close();
    pvkCmdResetQueryPool(s_vk.cmd, s_cq.pool[s_lane], 0, VK_CQ);
    s_cq.used[s_lane] = 1;
}
static u32 vk_count_query(int batched, int small)      /* the draw's query, 0: none */
{
    if (s_cq.state <= 0 || !batched || !s_cq.used[s_lane] || s_cq.used[s_lane] == VK_CQ) { s_cq.g[s_cq.at].lost = 1; return 0; }
    const u32 q = s_cq.used[s_lane]++;
    s_cq.of[s_lane][q].group = (u16)s_cq.at; s_cq.of[s_lane][q].small = (u16)small;
    s_cq.g[s_cq.at].out++;
    return q;
}

/* The GPU is through with everything lane i submitted. */
static void vk_lane_done(u32 i)
{
    vk_count_lane(i);
    vk_lane* L = &s_lanev[i];
    s_flying &= ~(1u << i);
    if (L->batch > s_batch_done) s_batch_done = L->batch;
    if (L->reads) {
        const u32 n = L->reads;
        vk_invalidate(&L->rb);
        for (u32 k = 0; k < n; k++) L->read[k].done(L->read[k].ctx, (u8*)L->rb.ptr + L->read[k].at);
        L->reads = 0;
    }
    L->rb_head = 0;
    vk_dac_batch_done(i);
    vk_zombies_reap(i);
    if (L->used_pool) { pvkResetDescriptorPool(s_vk.device, L->pool, 0); L->used_pool = 0; }
}
/* Until every batch up to `batch` is complete; the open one is not waited for but submitted. */
static void vk_lanes_through(u64 batch)
{
    if (batch <= s_batch_done) return;
    if (batch >= s_batch) vk_eng_next();
    for (u32 k = 1; k <= s_lanes && batch > s_batch_done; k++) {
        const u32 i = (s_lane + k) % s_lanes;
        if (!((s_flying >> i) & 1u)) continue;
        vk_wait_fences(1, &s_lanev[i].fence, 0, __LINE__);
        vk_lane_done(i);
    }
}
/* Those that are done by now, oldest first. */
static void vk_lanes_poll(void)
{
    for (u32 k = 1; k < s_lanes && s_flying; k++) {
        const u32 i = (s_lane + k) % s_lanes;
        if (!((s_flying >> i) & 1u)) continue;
        if (pvkWaitForFences(s_vk.device, 1, &s_lanev[i].fence, VK_TRUE, 0) != VK_SUCCESS) return;
        vk_lane_done(i);
    }
}

static int vk_eb_on(void)
{
    if (s_eb.on >= 0) return s_eb.on;
    const char* e = getenv("VK_DRAW_BATCH");
    s_eb.on = 0;
    /* On unless VK_DRAW_BATCH=0 (was: only with VK_DRAW_BATCH=1 from run_port.sh). */
    if ((e && *e == '0') || !s_g.on) return 0;
    const char* m = getenv("VK_DRAW_BATCH_MAX");
    s_eb.max_draws = m && atoi(m) > 0 ? (u32)atoi(m) : 512u;
    if (s_eb.max_draws > VK_EB_MAX_SETS) s_eb.max_draws = VK_EB_MAX_SETS;
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_eb.ub_align = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_EB_MAX_SETS, .poolSizeCount = 3, .pPoolSizes = ps };
    const char* le = getenv("VK_LANES");
    u32 want = le && atoi(le) > 0 ? (u32)atoi(le) : VK_LANES_MAX;
    if (want > VK_LANES_MAX) want = VK_LANES_MAX;
    s_lanes = 0;
    for (u32 i = 0; i < want; i++) {
        s_lanev[i].cmd = s_vk.cmd;
        VkCommandBufferAllocateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s_vk.pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        if (vk_lane_make(&s_lanev[i], &pci) ||
            (i && pvkAllocateCommandBuffers(s_vk.device, &ci, &s_lanev[i].cmd) != VK_SUCCESS)) { vk_lane_free(&s_lanev[i]); break; }
        s_lanes++;
    }
    if (!s_lanes) {
        s_lanes = 1;
        VK_LOG("draw batching: no host-coherent ring memory, staying off\n");
        return 0;
    }
    VK_LOG("draw batching: on (up to %u draws per submission, %u in flight)\n", s_eb.max_draws, s_lanes);
    /* Start GPU work while the CPU still builds the batch. The optional
     * primary buffers share the FIFO command pool and are freed with it. */
    const char* early = getenv("VK_BATCH_EARLY_OPS");
    const int interval = early ? atoi(early) : 0;
    if (interval > 0 && (u32)interval < s_eb.max_draws) {
        u32 count = (s_eb.max_draws - 1u) / (u32)interval;
        if (count > VK_EB_PREFIXES) count = VK_EB_PREFIXES;
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = s_vk.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = count };
        u32 ok = 1;
        for (u32 i = 0; i < s_lanes && ok; i++) ok = pvkAllocateCommandBuffers(s_vk.device, &ai, s_lanev[i].spare) == VK_SUCCESS;
        if (ok) s_eb.interval = (u32)interval;
        else VK_LOG("early batch allocation failed, using synchronous batches\n");
    }
    vk_lane_open(0);
    s_eb.on = 1;
    return 1;
}

/* The rings and the pool live until the engine shuts down; a later vk_eb_on
 * decides again. Also frees what a failed vk_eb_on had already created. */
static void vk_eb_release(void)
{
    vk_eng_flush();
    vk_eng_keep_free();
    if (s_eb.on == 1) for (u32 i = 0; i < s_lanes; i++) vk_lane_free(&s_lanev[i]);   /* s_vk.cmd stays */
    for (u32 i = 0; i < VK_LANES_MAX; i++) if (s_cq.pool[i]) pvkDestroyQueryPool(s_vk.device, s_cq.pool[i], NULL);
    memset(&s_cq, 0, sizeof s_cq);
    s_lane = 0; s_lanes = 1;
    memset(&s_eb, 0, sizeof s_eb);
    s_eb.on = -1;
}

static int vk_eb_active(void) { return s_eb.on == 1; }
static u32 vk_eb_max(void) { return s_eb.max_draws; }
static void vk_eb_recorded(void) { if (++s_eb_pending >= s_eb.max_draws) vk_eng_next(); }

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align);

/* A texture upload as one more batched operation: rows staged in the ring, the
 * copy recorded behind a full memory barrier (earlier draws of the batch may
 * still sample the old texels) and followed by one on the image (later draws
 * sample the new ones). Each used to allocate a host buffer and wait on its own
 * submission, ~3000 times in 20 s of God of War: Ascension's first level. */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes)
{
    if (!vk_eb_active()) return -2;
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!bytes || bytes > VK_EB_SB_BYTES) return -2;
    VkDeviceSize off = vk_eb_take(&s_eb.sb_head, VK_EB_SB_BYTES, bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_next();
        off = vk_eb_take(&s_eb.sb_head, VK_EB_SB_BYTES, bytes, 16u);
        if (off == (VkDeviceSize)-1) return -2;
    }
    u8* const dst = (u8*)s_eb.sb.ptr + off;
    /* Decoded levels normally arrive tightly packed: preserve the same
     * bytes with one staging copy instead of one memcpy per row. */
    if (row_bytes == tight)
        memcpy(dst, src, (size_t)bytes);
    else
        for (u32 y = 0; y < rows; y++)
            memcpy(dst + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if (!s_eb_pending && vk_begin()) return -1;
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    region->bufferOffset = off;
    vk_gt_mark("upload", 0, 0, 0);
    pvkCmdCopyBufferToImage(s_vk.cmd, s_eb.sb.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, region);
    vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_next();
    return 0;
}

static int vk_rp_merge_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_RP_MERGE"); on = !(e && *e == '0'); }
    return on;
}

static void vk_rp_close(void)
{
    if (!s_rpo.open) return;
    s_rpo.open = 0;
    pvkCmdEndRenderPass(s_vk.cmd);
}

/* Only cut after complete draws. Keep the rings, sets, depth conversions
 * and deferred destructions live. The final submission's fence covers all
 * earlier submissions on this queue. No buffer is reset before that wait. */
static void vk_eb_submit_prefix(void)
{
    if (s_eb.used >= VK_EB_PREFIXES || s_eb_pending - s_eb.last_cut < s_eb.interval)
        return;
    VkCommandBuffer next = s_eb.spare[s_eb.used];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    /* Prepare the continuation first so allocation/recording failures can
     * leave the open render pass and the normal flush path intact. */
    if (pvkResetCommandBuffer(next, 0) != VK_SUCCESS ||
        pvkBeginCommandBuffer(next, &bi) != VK_SUCCESS) {
        VK_LOG("early batch begin failed, disabling early submission\n");
        s_eb.interval = 0;
        return;
    }
    vk_rp_close();
    vk_gt_mark("idle", 0, 0, 0);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
    VkResult rc = pvkEndCommandBuffer(s_vk.cmd);
    if (rc == VK_SUCCESS) rc = vk_queue_submit(&si, VK_NULL_HANDLE);
    if (rc != VK_SUCCESS) {
        VK_LOG("early batch submission failed (%d), disabling early submission\n", (int)rc);
        s_eb.interval = 0;
        s_eb.failed = 1;
    } else if (++s_eb.prefixes == 1) {
        VK_LOG("early batch active, first submit after %u ops\n", s_eb_pending);
    }
    s_eb.spare[s_eb.used++] = s_vk.cmd;
    s_vk.cmd = next;
    vk_said_nothing();
    s_eb.last_cut = s_eb_pending;
    vk_cmd_after_everything(next);
}

static int vk_eb_finish(int line)
{
    s_eb_pending = 0;
    const int rc = s_eb.failed ? -1 : vk_submit_and_wait_line(line);
    if (rc) vk_device_idle();
    s_eb.failed = 0;
    s_eb.used = s_eb.last_cut = 0;
    return rc;
}

/* Every lane is complete, or is waited for: their reads and retired images, in the order submitted. */
static void vk_lanes_all(int wait)
{
    if (s_eb.on != 1) return;
    vk_lane_put();
    for (u32 k = 1; k <= s_lanes; k++) {
        const u32 i = (s_lane + k) % s_lanes;
        if (wait && ((s_flying >> i) & 1u)) vk_wait_fences(1, &s_lanev[i].fence, 0, __LINE__);
        vk_lane_done(i);
    }
    s_batch_done = s_batch++;
    vk_lane_open(s_lane);
}

/* The open batch goes to the GPU and the next lane takes over. */
static int vk_eng_next_line(int line)
{
    if (!s_eb_pending) return 0;
    if (s_lanes < 2u || s_eb.failed) return vk_eng_flush_line(line);
    vk_rp_close();
    vk_gt_mark("idle", 0, 0, 0);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
    VkFence f = s_lanev[s_lane].fence;
    if (pvkEndCommandBuffer(s_vk.cmd) != VK_SUCCESS || pvkResetFences(s_vk.device, 1, &f) != VK_SUCCESS ||
        vk_queue_submit(&si, f) != VK_SUCCESS) {
        VK_LOG("batch submission failed\n");
        s_eb.failed = 1;
        return vk_eng_flush_line(line);
    }
    s_flying |= 1u << s_lane;
    s_lanev[s_lane].batch = s_batch++;
    s_eb_pending = 0; s_eb.used = s_eb.last_cut = 0;
    vk_lane_put();
    const u32 i = (s_lane + 1u) % s_lanes;
    if ((s_flying >> i) & 1u) { vk_wait_fences(1, &s_lanev[i].fence, 0, line); vk_lane_done(i); }
    vk_lane_open(i);
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws in %llu submissions\n", s_eb.draws, s_eb.flushes);
    return 0;
}

static int vk_eng_flush_line(int line)
{
    if (!s_eb_pending) {
        if (!s_flying) return 0;
        vk_present_wait_gpu();
        vk_lanes_all(1);
        return 0;
    }
    /* VK_FLUSH_STATS=1: which call site ends each batch (source line), and how
     * many draws the batch held -- small batches mean a wait per few draws. */
    { static int st = -1; if (st < 0) { const char* e = getenv("VK_FLUSH_STATS"); st = e && *e == '1'; }
      if (st) {
        enum { NL = 32 };
        static int ln[NL]; static unsigned long long cnt[NL], ops[NL], ns[NL], tot;
        if (line < 100000 && getenv("VK_FLUSH_STATS")[1] == 'c') {
            /* VK_FLUSH_STATS=1c: key by who called the flushing helper (vk_begin, a destroy) */
            void* f[5]; const int nb = backtrace(f, 5); Dl_info di;
            if (nb >= 3 && dladdr(f[2], &di)) line = (int)((uintptr_t)f[2] - (uintptr_t)di.dli_fbase) | (int)0x40000000;
        }
        int k = 0; for (; k < NL && ln[k] && ln[k] != line; k++) {}
        const u32 pend = s_eb_pending;
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        const int rc = vk_eb_finish(line);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (k < NL) { ln[k] = line; cnt[k]++; ops[k] += pend; ns[k] += (unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)); }
        if ((++tot & 0x3FFFu) == 0) {
            for (int j = 0; j < NL && ln[j]; j++)
                if (cnt[j]) VK_LOG("flush @%x: %llu batches, %.1f ops/batch, %.0f us/wait, %.1f s total\n", ln[j], cnt[j],
                                   (double)ops[j] / (double)cnt[j], (double)ns[j] / 1000.0 / (double)cnt[j], (double)ns[j] / 1e9);
            memset(cnt, 0, sizeof cnt); memset(ops, 0, sizeof ops); memset(ns, 0, sizeof ns);
        }
        vk_lanes_all(0);
        ++s_eb.flushes;
        return rc;
      } }
    const int rc = vk_eb_finish(line);
    vk_lanes_all(0);
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws in %llu submissions\n", s_eb.draws, s_eb.flushes);
    return rc;
}

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align)
{
    const VkDeviceSize at = (*head + align - 1u) / align * align;
    if (at + bytes > cap) return (VkDeviceSize)-1;
    *head = at + bytes;
    return at;
}

/* The views and samplers of the bound textures, dummies where nothing is bound. */
typedef struct { VkImageView v[RSX_MAX_TEXTURES]; VkSampler s[RSX_MAX_TEXTURES]; u32 split, pad; } vk_set_key;
static int vk_set_resolve(const vk_eng_pipe* P, vk_set_key* k)
{
    const int split = P->cube_mask != 0;
    if (split && !vk_eng_dummies(P->cube_mask)) return 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const int cube = (P->cube_mask >> u) & 1u ? 1 : (P->cube_mask >> (16u + u)) & 1u ? 2 : 0;
        VkImageView v = ((s_e2.tex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.tex[u], cube) : VK_NULL_HANDLE;
        k->s[u] = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        k->v[u] = v ? v : cube == 2 ? s_eobj[s_e2.dummy_3d].im.view : cube ? s_eobj[s_e2.dummy_cube].im.view : s_vk.dummy.view;
    }
    k->split = split; k->pad = 0;
    return 1;
}
#define VK_PSCONST_RANGE ((RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u)

/* The sets of the open lane, by what they hold: draws of one material share one, and only the
 * uniform offsets differ. A set lives as long as its lane's pool, so s_eb.gen tells them apart. */
#define VK_SET_HASH 2048u
static struct { u32 gen, i; } s_seth[VK_SET_HASH];
static vk_set_key s_setk[VK_EB_MAX_SETS];
static VkDescriptorSet s_setv[VK_EB_MAX_SETS];
static struct { u32 gen, tex_gen, cube_mask; VkDescriptorSet set; } s_set_last;
static void vk_sets_stale(void) { s_e2.tex_gen++; }
static VkDescriptorSet vk_eng_write_descriptors_to(const vk_set_key* k, VkDescriptorSet set, VkBuffer ubo, VkDeviceSize ps_off);

/* The set for this draw; VK_NULL_HANDLE when the pool is empty. */
static VkDescriptorSet vk_set_get(const vk_eng_pipe* P)
{
    const u32 gen = s_eb.gen + 1u;
    if (s_set_last.gen == gen && s_set_last.tex_gen == s_e2.tex_gen && s_set_last.cube_mask == P->cube_mask) return s_set_last.set;
    vk_set_key k;
    if (!vk_set_resolve(P, &k)) return VK_NULL_HANDLE;
    u64 h = 0;
    const u64* q = (const u64*)&k;
    for (u32 i = 0; i < sizeof k / 8u; i++) { h = (h ^ q[i]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    u32 at = (u32)h & (VK_SET_HASH - 1u);
    VkDescriptorSet set = VK_NULL_HANDLE;
    for (; s_seth[at].gen == gen; at = (at + 1u) & (VK_SET_HASH - 1u))
        if (!memcmp(&s_setk[s_seth[at].i], &k, sizeof k)) { set = s_setv[s_seth[at].i]; break; }
    if (!set) {
        if (s_eb.sets >= VK_EB_MAX_SETS) return VK_NULL_HANDLE;
        VkDescriptorSetLayout lay = k.split ? s_e2.split_layout : s_g.set_layout;
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = s_eb.pool, .descriptorSetCount = 1, .pSetLayouts = &lay };
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        vk_eng_write_descriptors_to(&k, set, s_eb.ub.buf, 0);
        s_setk[s_eb.sets] = k; s_setv[s_eb.sets] = set;
        s_seth[at].gen = gen; s_seth[at].i = s_eb.sets++;
    }
    s_set_last.gen = gen; s_set_last.tex_gen = s_e2.tex_gen; s_set_last.cube_mask = P->cube_mask; s_set_last.set = set;
    return set;
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_set_key* k, VkDescriptorSet set, VkBuffer ubo, VkDeviceSize ps_off)
{
    const int split = k->split != 0;
    if (!set) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi[2] = { { ubo, 0, VK_VPCONST_BYTES }, { ubo, ps_off, VK_PSCONST_RANGE } };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, k->v[u], VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ k->s[u], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[3 + RSX_MAX_TEXTURES];
    u32 n = 0;
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si };
    if (split) {
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[u] };
    } else {
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
              .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, w, 0, NULL);
    return set;
}

/* Fill the set the bound pipeline uses: the shared one (sixteen textures in
 * one binding), or for a pipeline with cube units the split one (one binding
 * per unit). Returns the set, or VK_NULL_HANDLE. */
static VkDescriptorSet vk_eng_write_descriptors(const vk_eng_pipe* P)
{
    vk_set_key k;
    if (!vk_set_resolve(P, &k)) return VK_NULL_HANDLE;
    return vk_eng_write_descriptors_to(&k, k.split ? s_e2.split_set : s_g.set, s_g.ubo.buf, s_g.ps_off);
}

/* Geometry several draws of the same frame use, kept outside the lanes: the in-between frames draw
 * the arrays of one game frame two to five times over. A buffer is taken again once every batch
 * that may have read it is through. */
#define VK_KEEP 4u
#define VK_KEEP_VB (32u << 20)
#define VK_KEEP_IB (8u << 20)
static struct { vk_buffer vb, ib; u64 used; } s_keep[VK_KEEP];
static u32 s_keep_at, s_keep_gen;
static VkDeviceSize s_keep_v, s_keep_i;
static int s_keep_ok;                    /* 0 not tried, 1 ready, -1 no */
static void vk_eng_keep_begin(void* user)
{
    (void)user;
    if (!s_keep_ok) {
        s_keep_ok = vk_eb_active() && s_lanes > 1u ? 1 : -1;
        for (u32 i = 0; i < VK_KEEP && s_keep_ok > 0; i++)
            if (vk_create_host_buffer(&s_keep[i].vb, VK_KEEP_VB, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !s_keep[i].vb.coherent ||
                vk_create_host_buffer(&s_keep[i].ib, VK_KEEP_IB, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !s_keep[i].ib.coherent) s_keep_ok = -1;
    }
    if (s_keep_ok < 0) return;
    s_keep_at = (s_keep_at + 1u) % VK_KEEP;
    s_keep_v = s_keep_i = 0;
    if (!++s_keep_gen) s_keep_gen = 1;
    vk_lanes_through(s_keep[s_keep_at].used);
}
/* Geometry that stays the same over many frames (draw_home). Two halves: when the one being filled is
 * full, the other is taken once the GPU is through with it, and what is still drawn moves over as it
 * comes up. VK_HOME=0: copied into the lane's ring for every draw, as before. */
#define VK_HOME_VB (112u << 20)
#define VK_HOME_IB (28u << 20)
static struct { vk_buffer vb, ib; u64 used; } s_home[2];
static u32 s_home_at, s_home_gen = 1;
static VkDeviceSize s_home_v, s_home_i;
static int s_home_ok;                    /* 0 not tried, 1 ready, -1 no */
static int vk_home_put(const void* vertices, VkDeviceSize vbytes, u32 stride, const u32* indices, VkDeviceSize ibytes, u32* home)
{
    if (!s_home_ok) {
        const char* e = getenv("VK_HOME");
        s_home_ok = !(e && *e == '0') && vk_eb_active() && s_lanes > 1u ? 1 : -1;
        for (u32 i = 0; i < 2u && s_home_ok > 0; i++)
            if (vk_create_host_buffer(&s_home[i].vb, VK_HOME_VB, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !s_home[i].vb.coherent ||
                vk_create_host_buffer(&s_home[i].ib, VK_HOME_IB, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !s_home[i].ib.coherent) s_home_ok = -1;
    }
    if (s_home_ok < 0 || (stride & 15u)) return 0;
    if (home[0] == s_home_gen) return 1;
    for (int tries = 0; tries < 2; tries++) {
        VkDeviceSize vh = s_home_v, ih = s_home_i;
        const VkDeviceSize v = vk_eb_take(&vh, VK_HOME_VB, vbytes, stride), i = ibytes ? vk_eb_take(&ih, VK_HOME_IB, ibytes, 16u) : 0;
        if (v != (VkDeviceSize)-1 && i != (VkDeviceSize)-1) {
            memcpy((u8*)s_home[s_home_at].vb.ptr + v, vertices, (size_t)vbytes);
            if (ibytes) memcpy((u8*)s_home[s_home_at].ib.ptr + i, indices, (size_t)ibytes);
            s_home_v = vh; s_home_i = ih;
            home[0] = s_home_gen; home[1] = (u32)v; home[2] = (u32)i;
            return 1;
        }
        if (tries || s_home[s_home_at ^ 1u].used >= s_batch) return 0;      /* both full within the batch being recorded */
        s_home_at ^= 1u; s_home_v = s_home_i = 0;
        if (!++s_home_gen) s_home_gen = 1;
        vk_lanes_through(s_home[s_home_at].used);
    }
    return 0;
}
static void vk_eng_keep_free(void)
{
    for (u32 i = 0; i < 2u; i++) { vk_destroy_buffer(&s_home[i].vb); vk_destroy_buffer(&s_home[i].ib); s_home[i].used = 0; }
    s_home_ok = 0; s_home_v = s_home_i = 0; s_home_gen++;
    for (u32 i = 0; i < VK_KEEP; i++) { vk_destroy_buffer(&s_keep[i].vb); vk_destroy_buffer(&s_keep[i].ib); }
    s_keep_ok = 0;
}

/* The scale of WPOS (vk_res_wpos) in the last number of the pixel constants, which the engine leaves 0. */
static void vk_res_ps(int one)
{
    if (!vk_res_on() || s_e2.ps_bytes < 16u || !s_e2.ucpu) return;
    float* const at = (float*)(s_e2.ucpu + s_g.ps_off + s_e2.ps_bytes - 4u);
    const float k = vk_wide_on() ? (float)one : one == VK_ONE ? 1.0f : (one == VK_TALL ? -1.0f : 1.0f) * (float)s_res_den / (float)s_res_num;    /* below 0: VK_TALL */
    if (*at != k) { *at = k; s_e2.ps_gen = 0; }
}
static void vk_eng_draw_as(rsx_topology topology, const void* vertices, u32 vertex_count,
                           u32 stride, const u32* indices, u32 index_count, u32* kept, u32* home)
{
    if (!s_e2.pipeline || !vertices || !vertex_count || !stride) return;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != P->stride) return;

    /* Sample setup and recording together. Setup can contain a nested PSO,
     * submit or fence span (e.g. when a ring fills); recording ends before
     * the tail flush so that its submit/fence cost stays separate. */
    const unsigned ft_every = ps3_ft_rsx_every();
    static _Thread_local uint32_t ft_draw_count;
    const uint64_t ft_setup = ps3_ft_rsx_take(&ft_draw_count, ft_every)
                              ? ps3_ft_now() : 0;

    /* Targets: every member of a set is target A's size (engine contract). */
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return;
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return;
    if (rt0->fmt != P->rt_fmt) {
        if (!(s_e2.warned & 32u)) { VK_LOG("engine: draw into colour format %d with a pipeline built for %d skipped\n", (int)rt0->fmt, (int)P->rt_fmt); s_e2.warned |= 32u; }
        return;
    }
    const u32 w = rt0->w, h = rt0->h;
    const int one = rt0->one;
    vk_res_ps(one);
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    /* The depth goes by the colour's scale: a 640x540 pass (VK_TALL) gets a depth target of the canvas,
     * 1280x720 (VK_SCALED), and its rows have to lie where the colour's do. */
    if (zo && zo->one != one && zo->one != VK_ONE && one != VK_ONE && zo->w >= w && zo->h >= h && RY(one, h) <= zo->rows && RX(one, w) <= zo->cols) zo->one = (u8)one;
    /* So does a small target's (VK_ONE, not scaled at all): its depth target is of the canvas too. Left as they were, the two were
     * never bound together and the draw tested against the scratch depth, which nobody clears: the garage's 256x256 picture of a
     * vehicle came out with holes. Only for a draw that uses the depth: a plain copy may still name the scene's. */
    if (zo && zo->one != one && (zo->one == VK_ONE || one == VK_ONE) && zo->w >= w && zo->h >= h &&
        RX(one, w) <= zo->cols && RY(one, h) <= zo->rows &&
        (P->rs.depth_test || P->rs.stencil_enable || P->rs.depth_bounds_test)) zo->one = (u8)one;
    VkImageView dview = (zo && zo->w >= w && zo->h >= h && zo->one == one) ? zo->im.view : vk_eng_scratch_depth(RX(one, w), RS(h));
    if (!dview) return;
    const u32 dkey = (zo && dview == zo->im.view) ? s_eng_bound.depth : 0xFFFFFFFFu;

    VkPipeline pipe = vk_eng_variant(P, (u32)topology - 1u);
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, n);
    VkFramebuffer fb = vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, RX(one, w), RY(one, h));
    if (!pipe || !rp || !fb) return;

    const VkDeviceSize vbytes = (VkDeviceSize)vertex_count * stride;
    const VkDeviceSize ibytes = (indices && index_count) ? (VkDeviceSize)index_count * 4u : 0;
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    int batched = vk_eb_on() && vbytes <= VK_EB_VB_BYTES && ibytes <= VK_EB_IB_BYTES;
    if (batched && P->cube_mask && !vk_eng_dummies(P->cube_mask)) return;   /* may flush: before any slice */
    if (batched) {
        /* Slices of the rings and a set from the pool; a full one flushes the
         * batch (which empties them all) and the draw takes its slices again. */
        const int solid = !P->vertex_id && !(stride & 3u);   /* one binding, draws tell where they start */
        int have = 0;                                       /* kept[]: generation, vertex and index offset */
        if (home) {
            if (vk_home_put(vertices, vbytes, stride, indices, ibytes, home)) { have = 1; kept = home; }
            else home = NULL;
        }
        else if (kept && s_keep_ok > 0) {
            if (kept[0] == s_keep_gen) have = 1;
            else {
                VkDeviceSize vh = s_keep_v, ih = s_keep_i;
                const VkDeviceSize v = vk_eb_take(&vh, VK_KEEP_VB, vbytes, solid ? stride : 16u);
                const VkDeviceSize i = ibytes ? vk_eb_take(&ih, VK_KEEP_IB, ibytes, 16u) : 0;
                if (v != (VkDeviceSize)-1 && i != (VkDeviceSize)-1) {
                    memcpy((u8*)s_keep[s_keep_at].vb.ptr + v, vertices, (size_t)vbytes);
                    if (ibytes) memcpy((u8*)s_keep[s_keep_at].ib.ptr + i, indices, (size_t)ibytes);
                    s_keep_v = vh; s_keep_i = ih;
                    kept[0] = s_keep_gen; kept[1] = (u32)v; kept[2] = (u32)i;
                    have = 1;
                }
            }
        }
        for (int tries = 0; tries < 2; tries++) {
            VkDeviceSize vh = s_eb.vb_head, ih = s_eb.ib_head, uh = s_eb.ub_head;
            voff = have ? kept[1] : vk_eb_take(&vh, VK_EB_VB_BYTES, vbytes, solid ? stride : 16u);
            ioff = have ? kept[2] : ibytes ? vk_eb_take(&ih, VK_EB_IB_BYTES, ibytes, 16u) : 0;
            const int vs_re = s_e2.vs_gen == s_eb.gen + 1u, ps_re = s_e2.ps_gen == s_eb.gen + 1u;
            const VkDeviceSize uvs = vs_re ? s_e2.last_uvs : vk_eb_take(&uh, VK_EB_UB_BYTES, vsb, s_eb.ub_align);
            const VkDeviceSize ups = uvs == (VkDeviceSize)-1 ? uvs :
                                     ps_re ? s_e2.last_ups : vk_eb_take(&uh, VK_EB_UB_BYTES, psb, s_eb.ub_align);
            if (voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 && ups != (VkDeviceSize)-1 &&
                (set = vk_set_get(P)) != VK_NULL_HANDLE) {
                s_eb.vb_head = vh; s_eb.ib_head = ih; s_eb.ub_head = uh;
                if (!vs_re) s_e2.vs_have[0] = s_e2.vs_have[1] = 0;
                vk_eng_put_vs(P, (u8*)s_eb.ub.ptr + uvs, vsb);
                if (!ps_re) memcpy((u8*)s_eb.ub.ptr + ups, vk_eng_ucpu() + s_g.ps_off, psb);
                s_e2.last_uvs = uvs; s_e2.last_ups = ups;
                s_e2.vs_gen = s_e2.ps_gen = s_eb.gen + 1u;
                break;
            }
            if (tries || !s_eb_pending) { batched = 0; break; }
            vk_eng_next();
        }
        if (batched && !set) batched = 0;
    }
    if (batched) {
        if (home) {
            vbuf = s_home[s_home_at].vb.buf; ibuf = s_home[s_home_at].ib.buf;
            s_home[s_home_at].used = s_batch;
        } else if (kept && s_keep_ok > 0 && kept[0] == s_keep_gen) {
            vbuf = s_keep[s_keep_at].vb.buf; ibuf = s_keep[s_keep_at].ib.buf;
            s_keep[s_keep_at].used = s_batch;
        } else {
            memcpy((u8*)s_eb.vb.ptr + voff, vertices, (size_t)vbytes);
            if (ibytes) memcpy((u8*)s_eb.ib.ptr + ioff, indices, (size_t)ibytes);
            vbuf = s_eb.vb.buf; ibuf = s_eb.ib.buf;
        }
        if (!s_eb_pending && vk_begin()) return;
        if (s_cq.on) vk_count_ready();
        if (!(s_rpo.open && s_rpo.rp == rp && s_rpo.fb == fb && s_rpo.w == w && s_rpo.h == h)) {
            vk_rp_close();
            /* Earlier draws of this batch may have rendered what this one samples
             * or blends over: order it after all of them. */
            vk_cmd_after_everything(s_vk.cmd);
        }
    } else {
        if (s_eb_pending) vk_eng_next();
        if (vk_ensure_vertex_buffer(vbytes)) return;
        memcpy(s_vk.vertices.ptr, vertices, (size_t)vbytes);
        if (ibytes) {
            if (vk_eng_ensure_indices(ibytes)) return;
            memcpy(s_e2.indices.ptr, indices, (size_t)ibytes);
        }
        vbuf = s_vk.vertices.buf; ibuf = s_e2.indices.buf; voff = ioff = 0;
        if (!vk_eng_ucpu()) return;
        memcpy(s_g.ubo.ptr, vk_eng_vs_data(), vsb);
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set) return;
        if (vk_begin()) return;
    }
    if (ft_setup) ps3_ft_rsx_stage(PS3_FT_RSX_VK_SETUP, ft_every, ft_setup);
    const uint64_t ft_record = ft_setup ? ps3_ft_now() : 0;
    const int merged = batched && s_rpo.open;   /* same pass still open (checked above) */
    if (!merged) {
    /* Everything submitted before is complete (each submission is waited
     * on); this orders memory for the surfaces this draw touches. */
    for (u32 i = 0; i < n; i++)
        vk_barrier_image(s_eobj[s_eng_bound.rt[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = fb,
                                  .renderArea = { { 0, 0 }, { RX(one, w), RY(one, h) } } };
    vk_gt_mark("draw", w, h, n);
    if (s_gt.every > 0) s_gt.lab[(s_gt.at - 1u) & (VK_GT_N - 1u)].ps = P->ps_id;
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    }
    if (s_gt.every > 0) s_gt.lab[(s_gt.at - 1u) & (VK_GT_N - 1u)].draws++;
    const int reuse_bind = s_vk.reuse_graphics_bind && merged && s_rpo.bound_pipe == pipe;
    if (!reuse_bind)
        pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    if (s_vk.bind_stats) {
        s_vk.bind_reused += reuse_bind;
        if ((++s_vk.bind_draws & 0xffffu) == 0)
            VK_LOG("graphics pipeline binds reused: %llu/%llu draws\n",
                   (unsigned long long)s_vk.bind_reused, (unsigned long long)s_vk.bind_draws);
    }
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        vp.x = s_e2.vp[0]; vp.y = s_e2.vp[1]; vp.width = s_e2.vp[2]; vp.height = s_e2.vp[3];
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {                       /* clamped: Vulkan rejects negative or over-size */
        u32 x0 = s_e2.sc[0] < w ? s_e2.sc[0] : w, y0 = s_e2.sc[1] < h ? s_e2.sc[1] : h;
        u32 x1 = s_e2.sc[0] + s_e2.sc[2], y1 = s_e2.sc[1] + s_e2.sc[3];
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    if (vk_res_on() && one != VK_ONE) {
        const float k = vk_res_f(), ky = vk_res_short(one) ? k * 2.0f / 3.0f : k, kx = one == VK_WIDE ? k * (float)s_wide_num / (float)s_wide_den : k;
        vp.x *= kx; vp.y *= ky; vp.width *= kx; vp.height *= ky;
        if (one == VK_CANVAS) vp.x += (float)vk_wide_edge();
        u32 x0; const u32 y0 = RY(one, (u32)sc.offset.y);
        vk_span(one, w, (u32)sc.offset.x, sc.extent.width, &x0, &sc.extent.width);
        sc.extent.height = RY(one, (u32)sc.offset.y + sc.extent.height) - y0;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
    }
    aa_jitter(s_eng_bound.depth, &P->rs, &vp.x, &vp.y);
    if (!s_said.vp || memcmp(&s_said.v, &vp, sizeof vp)) { pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp); s_said.v = vp; s_said.vp = 1; }
    if (!s_said.sc || memcmp(&s_said.s, &sc, sizeof sc)) { pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc); s_said.s = sc; s_said.sc = 1; }
    const u32 ref = (vw_tagged(&P->rs, P->rt_count) ? s_e2.tag : s_e2.stencil_ref) & 0xFFu;
    if (!s_said.st || s_said.stencil != ref) {
        pvkCmdSetStencilReference(s_vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, ref); s_said.stencil = ref; s_said.st = 1;
    }
    if (!s_said.bias || s_said.b[0] != s_e2.bias_units || s_said.b[1] != s_e2.bias_slope) {
        pvkCmdSetDepthBias(s_vk.cmd, s_e2.bias_units, 0.0f, s_e2.bias_slope);
        s_said.b[0] = s_e2.bias_units; s_said.b[1] = s_e2.bias_slope; s_said.bias = 1;
    }
    if (s_vk.depth_bounds_ok && (!s_said.bounds || memcmp(s_said.z, s_e2.depth_bounds, sizeof s_said.z))) {
        pvkCmdSetDepthBounds(s_vk.cmd, s_e2.depth_bounds[0], s_e2.depth_bounds[1]);
        memcpy(s_said.z, s_e2.depth_bounds, sizeof s_said.z); s_said.bounds = 1;
    }
    const VkPipelineLayout pl = P->cube_mask ? s_e2.split_pipe_layout : s_g.pipe_layout;
    const u32 off[2] = { batched ? (u32)s_e2.last_uvs : 0u, batched ? (u32)s_e2.last_ups : 0u };
    if (s_said.set != set || s_said.pl != pl || s_said.off[0] != off[0] || s_said.off[1] != off[1]) {
        pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 2, off);
        s_said.set = set; s_said.pl = pl; s_said.off[0] = off[0]; s_said.off[1] = off[1];
    }
    const int whole = !P->vertex_id && !(stride & 3u) && !(voff % stride);
    const u32 vfirst = whole ? (u32)(voff / stride) : 0u;
    if (whole) voff = 0;
    if (s_said.vb != vbuf || s_said.vo != voff) {
        pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &vbuf, &voff); s_said.vb = vbuf; s_said.vo = voff;
    }
    const u32 cq = s_cq.on ? vk_count_query(batched, !vk_res_on() || one == VK_ONE ? 0 : one == VK_SCALED ? 1 : (u32)one) : 0u;
    if (cq) pvkCmdBeginQuery(s_vk.cmd, s_cq.pool[s_lane], cq, VK_QUERY_CONTROL_PRECISE_BIT);
    if (ibytes) {
        if (s_said.ib != ibuf) { const VkDeviceSize o = 0; pvkCmdBindIndexBuffer(s_vk.cmd, ibuf, o, VK_INDEX_TYPE_UINT32); s_said.ib = ibuf; }
        pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, (u32)(ioff / 4u), (int32_t)vfirst, 0);
    } else {
        pvkCmdDraw(s_vk.cmd, vertex_count, 1, vfirst, 0);
    }
    if (cq) pvkCmdEndQuery(s_vk.cmd, s_cq.pool[s_lane], cq);
    if (!batched || !vk_rp_merge_on()) pvkCmdEndRenderPass(s_vk.cmd);
    else {
        s_rpo.open = 1; s_rpo.rp = rp; s_rpo.fb = fb;
        s_rpo.w = w; s_rpo.h = h; s_rpo.bound_pipe = pipe;
    }
    if (ft_record) ps3_ft_rsx_stage(PS3_FT_RSX_VK_RECORD, ft_every, ft_record);
    if (!batched) { vk_submit_and_wait(); return; }
    s_eb.draws++;
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_next();
    else if (s_eb.interval) vk_eb_submit_prefix();
}

static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    vk_eng_draw_as(topology, vertices, vertex_count, stride, indices, index_count, NULL, NULL);
}
static void vk_eng_draw_home(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                             u32 stride, const u32* indices, u32 index_count, u32 home[3])
{
    (void)user;
    vk_eng_draw_as(topology, vertices, vertex_count, stride, indices, index_count, NULL, home);
}
static void vk_eng_draw_kept(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                             u32 stride, const u32* indices, u32 index_count, u32 kept[3])
{
    (void)user;
    vk_eng_draw_as(topology, vertices, vertex_count, stride, indices, index_count, kept, NULL);
}

/* ---- depth_as_color ---------------------------------------------------------
 * A Z24S8 depth target read as a linear A8R8G8B8 texture (MotorStorm samples
 * its 1280x1080 and half/quarter-size depth that way, several times a frame).
 * Without this hook the engine stored the depth into guest memory: a GPU wait,
 * a readback, a per-pixel conversion on the FIFO thread and a texture decode
 * and upload -- ~10% of that thread. Here it stays on the GPU, in command
 * order inside the open batch: the depth's R32F snapshot (two copies), then a
 * compute pass (vulkan/rsx_vk_depth_argb.comp) writing the texels the guest
 * decode would give into an RGBA8 image, which the engine samples through
 * surface_view like a feedback snapshot (a COLOR object, `snapshot` 2, never
 * an attachment; released images go to their own small pool).
 * Batched mode only; anything else returns 0 and the engine stores as before.
 * VK_DEPTH_AS_COLOR=0 turns it off. */
#define VK_DAC_SETS 128
#define VK_DAC_POOL 8
static struct {
    int state;                       /* 0 not tried, 1 ready, -1 failed/off */
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool pool[VK_LANES_MAX];
    u32 sets[VK_LANES_MAX];
    struct { vk_image im; u32 w, h; u8 one; } free[VK_DAC_POOL];
    u32 nfree;
    struct { vk_image im; u32 w, h; u8 one; } scratch[VK_DAC_POOL];   /* R32F copies of the depth, by size */
    u32 nscratch;
    unsigned long long n;
} s_dac;

static void vk_dac_batch_done(u32 lane)
{
    if (s_dac.sets[lane]) { pvkResetDescriptorPool(s_vk.device, s_dac.pool[lane], 0); s_dac.sets[lane] = 0; }
    aa_batch_done(lane);
}

static void vk_dac_recycle(vk_eng_obj* o)
{
    if (s_dac.nfree == VK_DAC_POOL && o->im.img) {
        static u32 victim;
        const u32 i = victim++ % VK_DAC_POOL;
        vk_destroy_image(&s_dac.free[i].im);
        s_dac.free[i] = s_dac.free[--s_dac.nfree];
    }
    if (s_dac.nfree < VK_DAC_POOL && o->im.img) {
        s_dac.free[s_dac.nfree].im = o->im;
        s_dac.free[s_dac.nfree].w = o->w; s_dac.free[s_dac.nfree].h = o->h; s_dac.free[s_dac.nfree].one = o->one;
        s_dac.nfree++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static int vk_dac_init(void)
{
    if (s_dac.state) return s_dac.state > 0;
    s_dac.state = -1;
    const char* e = getenv("VK_DEPTH_AS_COLOR");
    if (e && *e == '0') return 0;
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 2, .pBindings = b };
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DAC_SETS },
                                   { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DAC_SETS } };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_DAC_SETS, .poolSizeCount = 2, .pPoolSizes = ps };
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                     .codeSize = sizeof rsx_vk_depth_argb_comp_spv,
                                     .pCode = rsx_vk_depth_argb_comp_spv };
    VkShaderModule sm = VK_NULL_HANDLE;
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        VK_LOG("depth_as_color: RGBA8 storage images unsupported, off\n"); return 0;
    }
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dci, NULL, &s_dac.dsl) != VK_SUCCESS) return 0;
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_dac.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    if (pvkCreatePipelineLayout(s_vk.device, &lci, NULL, &s_dac.pl) != VK_SUCCESS) return 0;
    for (u32 i = 0; i < s_lanes; i++)
        if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_dac.pool[i]) != VK_SUCCESS) return 0;
    if (pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = s_dac.pl,
    };
    const u64 pso_t0 = vk_pso_start();
    const VkResult r = vk_pso_done(pso_t0, VK_PSO_DEPTH, 0, 0,
        pvkCreateComputePipelines(s_vk.device, s_vk.pso_cache, 1, &cpi, NULL, &s_dac.pipe));
    pvkDestroyShaderModule(s_vk.device, sm, NULL);
    if (r != VK_SUCCESS) { VK_LOG("depth_as_color: compute pipeline failed (%d)\n", (int)r); return 0; }
    VK_LOG("depth_as_color: on (GPU conversion of depth read as A8R8G8B8)\n");
    s_dac.state = 1;
    return 1;
}

static u32 vk_eng_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt)
{
    if (rsx_fmt != RSX_TEX_FMT_A8R8G8B8 || !vk_eb_active() || !vk_dac_init()) return 0;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !w || !h || w > z->w || h > z->h) return 0;
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) return 0;
    /* The shader reads the depth itself. Without a view of it, a copy:
     * the depth as R32F floats: depth -> buffer -> an image of exactly w x h,
     * one per size kept here. (vk_eng_depth_snapshot's single per-target
     * snapshot was recreated -- with a wait -- whenever one target was read
     * at two sizes, as MotorStorm reads its half- and quarter-size depth.) */
    const int one = z->one;
    const int direct = z->im.dview != VK_NULL_HANDLE;
    vk_image* S = direct ? &z->im : NULL; int s_new = 0;
    for (u32 i = 0; i < s_dac.nscratch && !direct; i++)
        if (s_dac.scratch[i].w == w && s_dac.scratch[i].h >= h && s_dac.scratch[i].one == one) { S = &s_dac.scratch[i].im; break; }
    if (!S) {
        if (s_dac.nscratch == VK_DAC_POOL) return 0;
        vk_image* n = &s_dac.scratch[s_dac.nscratch].im;
        if (vk_create_image(n, VK_FORMAT_R32_SFLOAT, RX(one, w), RY(one, h),
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image(n); return 0; }
        s_dac.scratch[s_dac.nscratch].w = w; s_dac.scratch[s_dac.nscratch].h = h; s_dac.scratch[s_dac.nscratch].one = (u8)one;
        s_dac.nscratch++;
        S = n; s_new = 1;
    }
    const VkDeviceSize need = (VkDeviceSize)RX(one, w) * RY(one, h) * 4u;
    if (!direct && s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);                   /* flushes a pending batch first */
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_dac.nfree; i++)
        if (s_dac.free[i].w == w && s_dac.free[i].h == h && s_dac.free[i].one == one) {
            o->im = s_dac.free[i].im;
            s_dac.free[i] = s_dac.free[--s_dac.nfree];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, VK_FORMAT_R8G8B8A8_UNORM, RX(one, w), RY(one, h),
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 2;
    o->fmt = VK_FORMAT_R8G8B8A8_UNORM; o->bpp = 4; o->w = w; o->h = h; o->one = (u8)one;
    if (s_dac.sets[s_lane] >= VK_DAC_SETS) vk_eng_next();         /* a lane with free sets */
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_dac.pool[s_lane], .descriptorSetCount = 1,
                                        .pSetLayouts = &s_dac.dsl };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) {
        vk_eng_release(user, hd); return 0;
    }
    s_dac.sets[s_lane]++;
    VkDescriptorImageInfo si = { s_vk.sampler, direct ? S->dview : S->view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo di = { VK_NULL_HANDLE, o->im.view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &si },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &di },
    };
    pvkUpdateDescriptorSets(s_vk.device, 2, wr, 0, NULL);
    if (!s_eb_pending && vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    vk_gt_mark("depth as colour", w, h, 0);
    if (!direct) {   /* depth -> s_snap_st -> S, all in command order */
        z = vk_eng_get(depth, VK_ENG_DEPTH);
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(S->img, VK_IMAGE_ASPECT_COLOR_BIT,
                         s_new ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { RX(one, w), RY(one, h), 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, s_snap_st.buf, 1, &out);
        vk_cmd_after_everything(s_vk.cmd);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { RX(one, w), RY(one, h), 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, s_snap_st.buf, S->img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        vk_cmd_after_everything(s_vk.cmd);
    }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_dac.pipe);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_dac.pl, 0, 1, &set, 0, NULL);
    const u32 pc[2] = { RX(one, w), RY(one, h) };
    pvkCmdPushConstants(s_vk.cmd, s_dac.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    pvkCmdDispatch(s_vk.cmd, (pc[0] + 7u) / 8u, (pc[1] + 7u) / 8u, 1);
    vk_cmd_after_everything(s_vk.cmd);         /* the texels, before whatever samples them */
    s_dac.n++;
    if (++s_eb_pending >= vk_eb_max()) vk_eng_next();
    return hd;
}

/* The scene with its edges smoothed (vulkan/rsx_vk_edges.comp), in an image of our own; the scene's
 * image itself when that is off (MSA_MLAA=0) or not possible. Same set layout as depth_as_color. */
static struct { int state; VkPipeline pipe; VkSampler smp; vk_image im; u32 w, h; } s_edges;
static VkImage vk_edges(vk_eng_obj* o)
{
    if (!s_edges.state) {
        s_edges.state = -1;
        const char* e = getenv("MSA_MLAA");
        if (!(e && *e == '0') && vk_eb_active() && vk_dac_init()) {
            VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                             .codeSize = sizeof rsx_vk_edges_comp_spv, .pCode = rsx_vk_edges_comp_spv };
            VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
            VkShaderModule sm = VK_NULL_HANDLE;
            if (pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) == VK_SUCCESS) {
                VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                    .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                               .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
                    .layout = s_dac.pl };
                if (pvkCreateComputePipelines(s_vk.device, s_vk.pso_cache, 1, &cpi, NULL, &s_edges.pipe) == VK_SUCCESS &&
                    pvkCreateSampler(s_vk.device, &sci, NULL, &s_edges.smp) == VK_SUCCESS) s_edges.state = 1;
                pvkDestroyShaderModule(s_vk.device, sm, NULL);
            }
        }
        VK_LOG("scene edge smoothing: %s\n", s_edges.state > 0 ? "on" : "off");
    }
    if (s_edges.state < 0 || !vk_eb_active() || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return o->im.img;
    int fresh = 0;
    if (!s_edges.im.img || s_edges.w != o->w || s_edges.h != o->h) {
        if (s_edges.im.img) { vk_eng_flush(); vk_destroy_image(&s_edges.im); }   /* batches in flight may read it */
        if (vk_create_image(&s_edges.im, VK_FORMAT_R8G8B8A8_UNORM, RX(o->one, o->w), RY(o->one, o->h),
                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&s_edges.im); return o->im.img;
        }
        s_edges.w = o->w; s_edges.h = o->h; fresh = 1;
    }
    if (s_dac.sets[s_lane] >= VK_DAC_SETS) vk_eng_next();
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_dac.pool[s_lane], .descriptorSetCount = 1, .pSetLayouts = &s_dac.dsl };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS || (!s_eb_pending && vk_begin())) {
        if (fresh) { vk_destroy_image(&s_edges.im); s_edges.w = 0; }
        return o->im.img;
    }
    s_dac.sets[s_lane]++;
    VkDescriptorImageInfo si = { s_edges.smp, o->im.view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo di = { VK_NULL_HANDLE, s_edges.im.view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &si },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &di },
    };
    pvkUpdateDescriptorSets(s_vk.device, 2, wr, 0, NULL);
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    if (fresh) vk_barrier_image(s_edges.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_edges.pipe);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_dac.pl, 0, 1, &set, 0, NULL);
    const u32 pc[2] = { RX(o->one, o->w), RY(o->one, o->h) };
    vk_gt_mark("edges", o->w, o->h, 0);
    pvkCmdPushConstants(s_vk.cmd, s_dac.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    pvkCmdDispatch(s_vk.cmd, (pc[0] + 7u) / 8u, (pc[1] + 7u) / 8u, 1);
    s_eb_pending++;                        /* the blit that follows ends the batch if it is full */
    return s_edges.im.img;
}

/* A readback whose rows are wanted some time after the copy, not now: done() runs when the lane is through. */
static int vk_eng_readback_defer(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, u32 bpp,
                                 void (*done)(const void*, u8*), const void* ctx, u32 ctx_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (s_lanes < 2u || !vk_eb_active() || !o || o->bpp != bpp || !w || !h || x + w > o->w || y + h > o->h) return 0;
    const int scaled = vk_res_on() && o->one != VK_ONE;
    const vk_image* const small = scaled ? vk_res_temp(o->fmt, VK_IMAGE_ASPECT_COLOR_BIT, w, h) : NULL;
    if (scaled && !small) return 0;
    vk_lane* L = &s_lanev[s_lane];                  /* only now: the line above may end a batch */
    const VkDeviceSize at = (L->rb_head + 255u) & ~(VkDeviceSize)255u, need = (VkDeviceSize)w * h * bpp;
    if (L->reads == VK_LANE_READS || at + need > VK_EB_RB_BYTES || ctx_bytes > sizeof L->read[0].ctx) return 0;
    if (!s_eb_pending && vk_begin()) return 0;
    vk_rp_close();
    vk_record_color_readback(o, &L->rb, at, x, y, w, h, small);
    L->rb_head = at + need;
    L->read[L->reads].at = at; L->read[L->reads].done = done;
    memcpy(L->read[L->reads++].ctx, ctx, ctx_bytes);
    vk_eb_recorded();
    return 1;
}

#include "rsx_vk_warp.inc"
#include "rsx_vk_aa.inc"

static const rsx_draw_backend s_vk_engine_backend = {
    .warp_start           = vk_eng_warp_start,
    .warp_tag             = vk_eng_warp_tag,
    .warp_scene           = vk_eng_warp_scene,
    .warp_publish         = vk_eng_warp_publish,
    .scene_motion         = vk_eng_scene_motion,
    .readback_defer       = vk_eng_readback_defer,
    .count_begin          = vk_eng_count_begin,
    .vs_reads_textures    = 1,
    .count_end            = vk_eng_count_end,
    .bind_vs_constants_ref = vk_eng_bind_vs_constants_ref,
    .keep_begin           = vk_eng_keep_begin,
    .draw_kept            = vk_eng_draw_kept,
    .draw_home            = vk_eng_draw_home,
    .user                 = NULL,
    .init                 = vk_eng_init,
    .shutdown             = vk_eng_shutdown,
    .submit_and_wait      = vk_eng_submit_and_wait,
    .texture_create       = vk_eng_texture_create,
    .texture_upload       = vk_eng_texture_upload,
    .texture_release      = vk_eng_release,
    .texture_create_3d    = vk_eng_texture_create_3d,
    .texture_upload_3d    = vk_eng_texture_upload_3d,
    .color_target_create  = vk_eng_color_target_create,
    .color_target_release = vk_eng_release,
    .surface_view         = vk_eng_surface_view,
    .depth_as_color       = vk_eng_depth_as_color,
    .color_subrect        = vk_eng_color_subrect,
    .color_as_rg16f       = vk_eng_color_as_rg16f,
    .ignore_unused_mrt_state = 1,
    .depth_target_create  = vk_eng_depth_target_create,
    .depth_target_release = vk_eng_release,
    .depth_snapshot       = vk_eng_depth_snapshot,
    .color_snapshot       = vk_eng_color_snapshot,
    .pipeline_create      = vk_eng_pipeline_create,
    .pipeline_create_direct = 1,
    .pipeline_release     = vk_eng_pipeline_release,
    .bind_targets         = vk_eng_bind_targets,
    .bind_pipeline        = vk_eng_bind_pipeline,
    .bind_vs_constants    = vk_eng_bind_vs_constants,
    .bind_ps_constants    = vk_eng_bind_ps_constants,
    .bind_textures        = vk_eng_bind_textures,
    .bind_vertex_textures = vk_eng_bind_vertex_textures,
    .set_viewport         = vk_eng_set_viewport,
    .set_scissor          = vk_eng_set_scissor,
    .set_stencil_ref      = vk_eng_set_stencil_ref,
    .set_depth_bounds     = vk_eng_set_depth_bounds,
    .set_depth_bias       = vk_eng_set_depth_bias,
    .draw                 = vk_eng_draw,
    .clear_color          = vk_eng_clear_color,
    .clear_depth_stencil  = vk_eng_clear_depth_stencil,
    .clear_color_rect     = vk_eng_clear_color_rect,
    .clear_depth_stencil_rect = vk_eng_clear_depth_stencil_rect,
    .present              = vk_eng_present,
    .readback             = vk_eng_readback,
    .try_guest_color_readback = vk_try_guest_color_readback,
    .depth_readback       = vk_eng_depth_readback,
    .color_target_write   = vk_eng_color_target_write,
    .color_target_blit    = vk_eng_color_target_blit,
    /* Every draw and every upload submits and waits, so an upload runs after
     * each earlier draw that sampled the old bytes has completed. */
    .texture_upload_ordered = 1,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
static int vk_init_all(u32 width, u32 height, const char* title)
{
    pthread_mutex_init(&s_vk.queue_mu, NULL);
    pthread_mutex_init(&s_vk.present_mu, NULL);
    vk_res_init();
    s_vk.width  = RW(RS(width ? width : 1280));   /* the frame shown, dumped and read back */
    s_vk.height = RS(height ? height : 720);
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* Writing a full frame to disk on every present costs more than the
     * present itself and slows a title enough to change what it does; a
     * live title wants one now and then, not all of them. */
    { const char* e = getenv("PS3RECOMP_VK_DUMP_EVERY");
      s_vk.dump_every = (e && atoi(e) > 0) ? (u32)atoi(e) : 1; }

    vk_window_open(title);           /* no-op unless PS3RECOMP_VK_WINDOW is set */
    if (vk_load_library()) return -1;

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "ps3recomp", .pEngineName = "ps3recomp RSX",
                              .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    if (s_vk.windowed) {
        ci.enabledExtensionCount   = s_vk.inst_ext_count;
        ci.ppEnabledExtensionNames = s_vk.inst_exts;
    }
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else if (!SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface)) {
            char why[256];
            snprintf(why, sizeof why, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            vk_window_drop(why);
        }
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }

    const float prio[2] = { 0.5f, 1.0f };
    u32 nq = 1;
    if (vw_want()) {                 /* the in-between frames want a queue of their own */
        VkQueueFamilyProperties qf[16]; u32 k = 16;
        pvkGetPhysicalDeviceQueueFamilyProperties(s_vk.phys, &k, qf);
        const char* e = getenv("PS3RECOMP_WARP_QUEUE");
        if (s_vk.queue_family < k && qf[s_vk.queue_family].queueCount > 1u && !(e && *e == '1')) nq = 2;
    }
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = nq, .pQueuePriorities = prio };
    static const char* dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* Match Metal's opt-in PS3_ANISO. Preserve guest filtering by default. */
    s_vk.sampler_anisotropy = 1.0f;
    const char* sampler_index = getenv("PS3RECOMP_VK_SAMPLER_INDEX");
    s_esamp_index_on = sampler_index && !strcmp(sampler_index, "1");
    const char* aniso_env = getenv("PS3_ANISO");
    char* aniso_end;
    const long aniso = aniso_env ? strtol(aniso_env, &aniso_end, 10) : 0;
    if (aniso_env && aniso_end != aniso_env && !*aniso_end && aniso > 1) {
        if (have.samplerAnisotropy && s_vk.max_sampler_anisotropy > 1.0f) {
            const float requested = (float)(aniso > 16 ? 16 : aniso);
            s_vk.sampler_anisotropy = requested < s_vk.max_sampler_anisotropy
                                   ? requested : s_vk.max_sampler_anisotropy;
            want.samplerAnisotropy = VK_TRUE;
            VK_LOG("anisotropic filtering %.1fx (PS3_ANISO)\n", s_vk.sampler_anisotropy);
        } else {
            VK_LOG("PS3_ANISO ignored: sampler anisotropy is not supported\n");
        }
    }
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    /* The depth bounds test: a deferred renderer bounds its light pass to
     * the geometry and its sky to the far plane with it. Optional in
     * Vulkan; without it the test stays off, as before. */
    want.depthBounds = have.depthBounds;
    want.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;     /* what FSR keeps its pictures in */
    s_vk.ext_formats_ok = have.shaderStorageImageExtendedFormats ? 1 : 0;
    s_vk.depth_bounds_ok = have.depthBounds ? 1 : 0;
    want.occlusionQueryPrecise = have.occlusionQueryPrecise;     /* numbers, not just seen or not seen */
    s_vk.count_ok = have.occlusionQueryPrecise ? 1 : 0;
    /* Per-target colour mask and blend enable (an MRT set's targets B..D
     * have their own); without it every target takes target A's. */
    want.independentBlend = have.independentBlend;
    s_vk.indep_blend_ok = have.independentBlend ? 1 : 0;
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = s_vk.windowed ? 1u : 0u,
                               .ppEnabledExtensionNames = s_vk.windowed ? dev_exts : NULL,
                               .pEnabledFeatures = &want };
    VK_CHECK(pvkCreateDevice(s_vk.phys, &dci, NULL, &s_vk.device), "vkCreateDevice");
    if (vk_load_device_functions()) return -1;
    vk_pso_init();
    const char* reuse = getenv("VK_REUSE_PIPELINE_BIND");
    s_vk.reuse_graphics_bind = !(reuse && !strcmp(reuse, "0"));
    s_vk.bind_stats = vk_env_on("VK_PIPELINE_BIND_STATS");
    s_vk.fuse_guest_readback = vk_env_on("VK_GUEST_READBACK_BATCH");
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);
    if (nq > 1u) pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 1, &s_vk.queue2);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.fence), "vkCreateFence");
    /* The present's own (see vk_state). */
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.present_pool), "vkCreateCommandPool");
    cai.commandPool = s_vk.present_pool;
    {
        VkFenceCreateInfo sfci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                   .flags = VK_FENCE_CREATE_SIGNALED_BIT };
        cai.commandBufferCount = VK_PRES_RING;
        VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, s_vk.pres_cmd), "vkAllocateCommandBuffers");
        VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, s_vk.win_cmd), "vkAllocateCommandBuffers");
        cai.commandBufferCount = 1;
        for (u32 k = 0; k < VK_PRES_RING; k++) {
            VK_CHECK(pvkCreateFence(s_vk.device, &sfci, NULL, &s_vk.pres_fence[k]), "vkCreateFence");
            VK_CHECK(pvkCreateFence(s_vk.device, &sfci, NULL, &s_vk.win_fence[k]), "vkCreateFence");
        }
        s_vk.present_cmd = s_vk.pres_cmd[0];
        s_vk.present_fence = s_vk.pres_fence[0];
        const char* rb = getenv("PS3RECOMP_VK_READBACK");
        s_vk.readback_always = rb ? atoi(rb) : 0;
    }

    if (vk_pick_depth_format()) return -1;
    if (vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) return -1;
    if (vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)s_vk.width * s_vk.height * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing (the
     * null backend makes the same choice). */
    if (vk_begin()) return -1;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange dr = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        int semok = 1;
        for (u32 k = 0; k < VK_PRES_RING; k++)
            if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.win_acq[k]) != VK_SUCCESS) semok = 0;
        if (!semok || vk_create_swapchain())
            vk_window_drop("the swapchain could not be created");
    }
    return 0;
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        rsx_vulkan_backend_shutdown();
        return -1;
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows).
     *
     * With guest programs on, the engine is the default -- as it became
     * Metal's once every host mode passed through it. It builds every
     * pipeline from the guest's programs, so without them it has nothing to
     * draw with, and the vtable's fixed-function path stays the default.
     * Either way PS3RECOMP_RSX_ENGINE=dispatch|vtable overrides. */
    rsx_draw_engine_set_backend(s_g.on ? rsx_async_wrap(&s_vk_engine_backend) : &s_vk_engine_backend);
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(width ? width : 1280, height ? height : 720) == 0)
        s_vk.eng_active = 1;
    else
        rsx_set_backend(&s_vulkan_backend);
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

void rsx_vulkan_backend_shutdown(void)
{
    rsx_vulkan_backend_present_finish();   /* a host that began one and quit */
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    rsx_draw_engine_set_backend(NULL);
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
        const Uint32 end = SDL_GetTicks() + (Uint32)(s_vk.hold_seconds * 1000.0);
        while (s_vk.windowed && !SDL_TICKS_PASSED(SDL_GetTicks(), end)) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
    }
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
    if (s_vk.device) {
        vw_shutdown();
        vk_device_idle();
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        sc_shutdown();
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        vk_destroy_buffer(&s_vk.hud_atlas);
        pthread_mutex_lock(&s_bench_mu);
        for (int i = 0; i < BENCH_BUFS; i++) vk_destroy_buffer(&s_vk.bench_buf[i]);
        s_vk.bench_now = -1;
        pthread_mutex_unlock(&s_bench_mu);
#if (defined(__linux__) || defined(PS3_MINGW))
        for (int i = 0; i < OSK_BUFS; i++) if (s_osk_buf[i].buf) vk_destroy_buffer(&s_osk_buf[i]);
#endif
        if (s_vk.fence) pvkDestroyFence(s_vk.device, s_vk.fence, NULL);
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        for (u32 k = 0; k < VK_PRES_RING; k++) {
            if (s_vk.pres_fence[k]) pvkDestroyFence(s_vk.device, s_vk.pres_fence[k], NULL);
            if (s_vk.win_fence[k])  pvkDestroyFence(s_vk.device, s_vk.win_fence[k], NULL);
        }
        if (s_vk.present_pool)  pvkDestroyCommandPool(s_vk.device, s_vk.present_pool, NULL);
        if (s_vk.pso_cache) {
            vk_pso_checkpoint(1);
            pvkDestroyPipelineCache(s_vk.device, s_vk.pso_cache, NULL);
        }
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
    if (s_vk.lib) dlclose(s_vk.lib);
    free(s_vk.cpu_verts);
    pthread_mutex_destroy(&s_vk.queue_mu);
    pthread_mutex_destroy(&s_vk.present_mu);
    memset(&s_vk, 0, sizeof s_vk);
}

/* MotorStorm port: "<title> | FPS: x" in the window caption, set from the frame clock. */
static char s_vk_title[200];
static volatile int s_vk_title_dirty;
void rsx_vulkan_backend_set_caption(const char* text)
{
    snprintf(s_vk_title, sizeof s_vk_title, "%s", text ? text : "");
    s_vk_title_dirty = 1;
}

#if (defined(__linux__) || defined(PS3_MINGW))
/* MotorStorm port: the mouse in the menus (port/menu_cursor.cpp) */
__attribute__((weak)) void msa_cursor_window(SDL_Window* win, unsigned pw, unsigned ph, const SDL_Event* e);
#define VK_CURSOR(e) do { if (msa_cursor_window) msa_cursor_window(s_vk.window, s_vk.width, s_vk.height, (e)); } while (0)
#else
#define VK_CURSOR(e) ((void)0)
#endif
static void vk_ask_screen(void)
{
    SDL_DisplayMode dm;
    const int d = s_vk.window ? SDL_GetWindowDisplayIndex(s_vk.window) : -1;
    if (d >= 0 && !SDL_GetCurrentDisplayMode(d, &dm)) s_vk.screen_hz = dm.refresh_rate;
}
int rsx_vulkan_backend_pump_messages(void)
{
    /* Processes stopped by the launcher may never reach backend shutdown. */
    vk_pso_checkpoint(0);
    if (s_vk_title_dirty && s_vk.window) { s_vk_title_dirty = 0; SDL_SetWindowTitle(s_vk.window, s_vk_title); }
    if (!s_vk.windowed) return 0;
    int quit = 0;
    SDL_Event e;
    if (!s_vk.screen_hz) vk_ask_screen();
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_WINDOWEVENT || e.type == SDL_DISPLAYEVENT) vk_ask_screen();      /* moved to another screen, or its mode changed */
#if (defined(__linux__) || defined(PS3_MINGW))
        if (msa_osk_event && msa_osk_event(s_vk.window, &e)) continue;     /* text for the on-screen keyboard */
#endif
        if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP || e.type == SDL_MOUSEWHEEL) VK_CURSOR(&e);
        if (e.type == SDL_QUIT) quit = 1;
        /* MotorStorm port: Esc is the pad's circle button (cellPad keyboard mode), not quit. */
        else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                 (e.key.keysym.sym == SDLK_F11 ||
                  (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
            const int fs = (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN) != 0;
            SDL_SetWindowFullscreen(s_vk.window, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            s_vk.sc_resize = 1;
        }
        else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F9) {     /* nothing, counter, panel */
            s_vk.hud_enabled = (s_vk.hud_enabled + 1) % 3;
            __atomic_store_n(&s_bench.visible, s_vk.hud_enabled == 2, __ATOMIC_RELAXED);
        }
        else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F10) bench_key();
        else if (e.type == SDL_WINDOWEVENT &&
                 (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESIZED))
            s_vk.sc_resize = 1;
    }
#if (defined(__linux__) || defined(PS3_MINGW))
    if (msa_osk_event) msa_osk_event(s_vk.window, NULL);
#endif
    VK_CURSOR(NULL);
    return quit ? -1 : 0;
}

void rsx_vulkan_backend_present(void)
{
    rsx_vulkan_backend_present_begin();
    rsx_vulkan_backend_present_finish();
}

void rsx_vulkan_backend_present_begin(void)
{
    if (!s_vk.device) return;
    /* On its own thread the backend finishes each present itself. */
    s_vk.present_split = !rsx_async_active();
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    s_vk.present_split = 0;
}

void rsx_vulkan_backend_present_finish(void)
{
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    pthread_mutex_unlock(&s_vk.present_mu);
}

u32 rsx_vulkan_backend_presented_center(void)
{
    rsx_async_flush();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_debug_color(void) { rsx_async_flush(); return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

int rsx_vulkan_backend_depth_bounds(void)
{
    return s_vk.eng_active && s_vk.depth_bounds_ok;
}

#endif /* !_WIN32 */
