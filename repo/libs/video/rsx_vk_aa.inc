/* The scene's anti-aliasing (MotorStorm port). Included by rsx_vulkan_backend.c only.
 * PS3RECOMP_AA=edges (as before: rsx_vk_edges.comp, MSA_MLAA=0 turns it off), off, smaa, fsr.
 *  smaa: SMAA 1x, ultra preset, by its authors' own code (vulkan/smaa).
 *  fsr:  AMD's FSR 3.1.4 upscaler (vulkan/ffx_fsr3), its passes driven here in the order ffx_fsr3upscaler.cpp has. It takes the scene as
 *        the game's own post-processing left it, before the HUD, and gives the display buffer's full size. Every frame the scene is drawn
 *        moved by a part of a pixel (aa_jitter); where each texel stood before comes from its depth, the camera and the object numbers
 *        the in-between frames use too (rsx_warp.inc). PS3RECOMP_FSR_SHARP=0..1 (0.5). */
#include "vulkan/rsx_vk_smaa_edges_comp.spv.h"
#include "vulkan/rsx_vk_smaa_weights_comp.spv.h"
#include "vulkan/rsx_vk_smaa_blend_comp.spv.h"
#include "vulkan/rsx_vk_motion_comp.spv.h"
#include "vulkan/ffx_fsr3/prepare_inputs.spv.h"
#include "vulkan/ffx_fsr3/luma_pyramid.spv.h"
#include "vulkan/ffx_fsr3/shading_change_pyramid.spv.h"
#include "vulkan/ffx_fsr3/shading_change.spv.h"
#include "vulkan/ffx_fsr3/prepare_reactivity.spv.h"
#include "vulkan/ffx_fsr3/luma_instability.spv.h"
#include "vulkan/ffx_fsr3/accumulate.spv.h"
#include "vulkan/ffx_fsr3/rcas.spv.h"
#include "vulkan/smaa/AreaTex.h"
#include "vulkan/smaa/SearchTex.h"

#define AA_SETS   48u           /* a lane's descriptor sets; one picture takes 9 */
#define AA_TAKES  4u            /* a lane's pictures: constants and matrices */
#define AA_ROOM   20480u        /* 0: FSR's constants, 512: SPD's, 768: RCAS's, 1024: matrices */
typedef struct { VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; const char* kinds; int fsr; } aa_pass;
typedef struct { VkImageView v; VkDeviceSize at, n; } aa_arg;

static struct {
    int state;                                  /* of what both share */
    VkSampler nearest, smooth;
    VkDescriptorPool pool[VK_LANES_MAX]; vk_buffer room[VK_LANES_MAX]; u32 sets[VK_LANES_MAX], takes[VK_LANES_MAX];
} AA;
static struct { int state; aa_pass p[3]; vk_image area, search, edges, weights, out; u32 w, h; } SM;
enum { FI_LUMA0, FI_LUMA1, FI_ACC0, FI_ACC1, FI_HIST0, FI_HIST1, FI_UP0, FI_UP1, FI_DEPTH, FI_MOTION, FI_NEAREST, FI_FP16, FI_CHANGE, FI_LOCKS,
       FI_SPD, FI_FAR1, FI_MASKS, FI_INFO, FI_COUNT, FI_NONE, FI_EXPOSURE, FI_VEL, FI_OUT, FI_N };
static struct {
    int state; aa_pass p[9];
    vk_image im[FI_N]; VkImageView mip[6]; u32 rw, rh, uw, uh;
    int have, moving, reset; u32 depth; rsx_be_warp w; float was[VW_IDS][16];      /* of the scene about to be shown */
    float jx, jy, lx, ly; u32 phase, odd; float frame, phases; u64 last;
} FS;

/* ---- shared --------------------------------------------------------------- */

static int aa_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("PS3RECOMP_AA");
        m = !e || !*e ? AA_EDGES : !strcmp(e, "off") ? AA_OFF : !strcmp(e, "smaa") ? AA_SMAA : !strcmp(e, "fsr") ? AA_FSR : AA_EDGES;
        const char* a = getenv("RSX_ASYNC");
        if (m == AA_FSR && a && *a == '0') { VK_LOG("PS3RECOMP_AA=fsr needs RSX_ASYNC\n"); m = AA_SMAA; }
    }
    return m;
}
static void aa_batch_done(u32 lane)
{
    if (AA.sets[lane]) { pvkResetDescriptorPool(s_vk.device, AA.pool[lane], 0); AA.sets[lane] = 0; }
    AA.takes[lane] = 0;
}
static int aa_init(void)
{
    if (AA.state) return AA.state > 0;
    AA.state = -1;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .maxLod = 16.0f,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &AA.nearest) != VK_SUCCESS) return 0;
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &AA.smooth) != VK_SUCCESS) return 0;
    const VkDescriptorPoolSize ps[6] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, AA_SETS * 3u }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, AA_SETS * 9u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, AA_SETS * 9u }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, AA_SETS * 2u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, AA_SETS }, { VK_DESCRIPTOR_TYPE_SAMPLER, AA_SETS * 2u } };
    const VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = AA_SETS, .poolSizeCount = 6, .pPoolSizes = ps };
    for (u32 i = 0; i < s_lanes; i++)
        if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &AA.pool[i]) != VK_SUCCESS ||
            vk_create_host_buffer(&AA.room[i], AA_ROOM * AA_TAKES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return 0;
    AA.state = 1;
    return 1;
}
/* kinds, one letter a binding: c a picture with the smooth sampler, i a picture alone, o one written to, u constants, b numbers. */
static VkDescriptorType aa_type(char k)
{
    return k == 'c' ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : k == 'i' ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : k == 'o' ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
         : k == 'u' ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}
static int aa_make(aa_pass* p, const char* kinds, const u32* code, size_t bytes, int fsr)
{
    VkDescriptorSetLayoutBinding b[16]; u32 n = 0;
    for (; kinds[n]; n++) b[n] = (VkDescriptorSetLayoutBinding){ n, aa_type(kinds[n]), 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    if (fsr) for (u32 k = 0; k < 2u; k++, n++) b[n] = (VkDescriptorSetLayoutBinding){ 20u + k, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    const VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b };
    const VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
    const VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->dsl,
                                             .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    const VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code };
    VkShaderModule sm = VK_NULL_HANDLE;
    p->kinds = kinds; p->fsr = fsr;
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dci, NULL, &p->dsl) != VK_SUCCESS || pvkCreatePipelineLayout(s_vk.device, &lci, NULL, &p->pl) != VK_SUCCESS ||
        pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) != VK_SUCCESS) return 0;
    const VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" }, .layout = p->pl };
    const VkResult r = pvkCreateComputePipelines(s_vk.device, s_vk.pso_cache, 1, &cpi, NULL, &p->pipe);
    pvkDestroyShaderModule(s_vk.device, sm, NULL);
    return r == VK_SUCCESS;
}
/* Room for one more picture in the open batch, and the batch open. */
static int aa_begin(void)
{
    if (AA.sets[s_lane] + 10u > AA_SETS || AA.takes[s_lane] == AA_TAKES) vk_eng_next();
    if (!s_eb_pending && vk_begin()) return 0;
    vk_rp_close();
    vk_cmd_after_everything(s_vk.cmd);
    AA.takes[s_lane]++;
    return 1;
}
static u32 aa_room(void) { return (AA.takes[s_lane] - 1u) * AA_ROOM; }
static int aa_run(const aa_pass* p, const aa_arg* a, const void* push, u32 push_bytes, u32 gx, u32 gy)
{
    VkDescriptorSet set = VK_NULL_HANDLE;
    const VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = AA.pool[s_lane],
                                             .descriptorSetCount = 1, .pSetLayouts = &p->dsl };
    if (pvkAllocateDescriptorSets(s_vk.device, &ai, &set) != VK_SUCCESS) return 0;
    AA.sets[s_lane]++;
    VkDescriptorImageInfo ii[18]; VkDescriptorBufferInfo bi[16]; VkWriteDescriptorSet wr[18]; u32 n = 0;
    for (; p->kinds[n]; n++) {
        const VkDescriptorType t = aa_type(p->kinds[n]);
        ii[n] = (VkDescriptorImageInfo){ p->kinds[n] == 'c' ? AA.smooth : VK_NULL_HANDLE, a[n].v, VK_IMAGE_LAYOUT_GENERAL };
        bi[n] = (VkDescriptorBufferInfo){ AA.room[s_lane].buf, a[n].at, a[n].n };
        wr[n] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = n, .descriptorCount = 1,
                                        .descriptorType = t, .pImageInfo = &ii[n], .pBufferInfo = &bi[n] };
    }
    if (p->fsr) for (u32 k = 0; k < 2u; k++, n++) {
        ii[n] = (VkDescriptorImageInfo){ k ? AA.smooth : AA.nearest, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL };
        wr[n] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 20u + k, .descriptorCount = 1,
                                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii[n] };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, wr, 0, NULL);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pl, 0, 1, &set, 0, NULL);
    if (push_bytes) pvkCmdPushConstants(s_vk.cmd, p->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes, push);
    pvkCmdDispatch(s_vk.cmd, gx, gy, 1);
    vk_cmd_after_everything(s_vk.cmd);
    return 1;
}
#define AA_PICTURE (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
static void aa_clear(vk_image* im, float a, float b)
{
    const VkClearColorValue v = { .float32 = { a, b, 0, 0 } };
    const VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
}

/* ---- SMAA ----------------------------------------------------------------- */

static int sm_table(vk_image* im, VkFormat f, u32 w, u32 h, u32 bpp, const void* px)
{
    if (vk_create_image(im, f, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    if (!s_eb_pending && vk_begin()) return 0;
    vk_rp_close();
    vk_barrier_image(im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_eb_recorded();
    return !vk_eng_upload(im->img, 0, 0, w, h, bpp, px, w * bpp);
}
/* The scene smoothed, in an image of our own; 0: not possible. */
static VkImage vk_smaa(vk_eng_obj* o)
{
    if (!SM.state) {
        SM.state = -1;
        if (vk_eb_active() && aa_init() &&
            aa_make(&SM.p[0], "co", rsx_vk_smaa_edges_comp_spv, sizeof rsx_vk_smaa_edges_comp_spv, 0) &&
            aa_make(&SM.p[1], "ccco", rsx_vk_smaa_weights_comp_spv, sizeof rsx_vk_smaa_weights_comp_spv, 0) &&
            aa_make(&SM.p[2], "cco", rsx_vk_smaa_blend_comp_spv, sizeof rsx_vk_smaa_blend_comp_spv, 0) &&
            sm_table(&SM.area, VK_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, 2, areaTexBytes) &&
            sm_table(&SM.search, VK_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, searchTexBytes)) SM.state = 1;
        VK_LOG("SMAA: %s\n", SM.state > 0 ? "on" : "not possible here");
    }
    if (SM.state < 0 || !vk_eb_active() || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return VK_NULL_HANDLE;
    const u32 w = RX(o->one, o->w), h = RY(o->one, o->h);
    vk_image* const own[3] = { &SM.edges, &SM.weights, &SM.out };
    int fresh = 0;
    if (SM.w != w || SM.h != h) {
        for (u32 k = 0; k < 3u; k++) vk_destroy_image(own[k]);
        SM.w = SM.h = 0;
        for (u32 k = 0; k < 3u; k++)
            if (vk_create_image(own[k], VK_FORMAT_R8G8B8A8_UNORM, w, h, AA_PICTURE, VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image(own[k]); return VK_NULL_HANDLE; }
        SM.w = w; SM.h = h; fresh = 1;
    }
    if (!aa_begin()) { SM.w = 0; return VK_NULL_HANDLE; }
    if (fresh) for (u32 k = 0; k < 3u; k++) vk_barrier_image(own[k]->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    const float m[4] = { 1.0f / (float)w, 1.0f / (float)h, (float)w, (float)h };
    const u32 gx = (w + 7u) / 8u, gy = (h + 7u) / 8u;
    vk_gt_mark("smaa", w, h, 0);
    const aa_arg a0[2] = { { o->im.view }, { SM.edges.view } }, a1[4] = { { SM.edges.view }, { SM.area.view }, { SM.search.view }, { SM.weights.view } },
                 a2[3] = { { o->im.view }, { SM.weights.view }, { SM.out.view } };
    if (!aa_run(&SM.p[0], a0, m, sizeof m, gx, gy) || !aa_run(&SM.p[1], a1, m, sizeof m, gx, gy) || !aa_run(&SM.p[2], a2, m, sizeof m, gx, gy)) return VK_NULL_HANDLE;
    s_eb_pending++;
    return SM.out.img;
}

/* ---- FSR 3.1 -------------------------------------------------------------- */

static float fs_halton(u32 i, u32 base)
{
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base) { f /= (float)base; r += f * (float)(i % base); }
    return r;
}
/* What is drawn into the scene now stands this far to the right and down, in its texels. Only draws that test its depth: what goes over
 * the whole picture reads other pictures texel by texel. */
static int aa_jitter(u32 depth, const rsx_be_render_state* rs, float* x, float* y)
{
    if (!FS.moving || depth != FS.depth || !rs->depth_test) return 0;
    *x += FS.jx; *y += FS.jy;
    return 1;
}
/* The scene's camera and objects, before it is put on the display buffer (rsx_warp.inc). */
static void vk_eng_scene_motion(void* user, u32 depth, const rsx_be_warp* w)
{
    (void)user;
    if (aa_mode() != AA_FSR) return;
    FS.have = 1; FS.depth = depth; FS.w = *w; FS.w.was = FS.was;
    if (FS.w.ids > VW_IDS) FS.w.ids = VW_IDS;
    memcpy(FS.was, w->was, FS.w.ids * sizeof FS.was[0]);
}
static int fs_init(void)
{
    if (FS.state) return FS.state > 0;
    FS.state = -1;
    if (!s_vk.ext_formats_ok || !(s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) { VK_LOG("FSR 3.1: this card lacks a feature it needs\n"); return 0; }
    if (vk_eb_active() && aa_init() &&
        aa_make(&FS.p[0], "ccob", rsx_vk_motion_comp_spv, sizeof rsx_vk_motion_comp_spv, 0) &&
        aa_make(&FS.p[1], "iiiooooou", fsr3_prepare_inputs_spv, sizeof fsr3_prepare_inputs_spv, 1) &&
        aa_make(&FS.p[2], "iiooooooooouu", fsr3_luma_pyramid_spv, sizeof fsr3_luma_pyramid_spv, 1) &&
        aa_make(&FS.p[3], "iiiiooooooouu", fsr3_shading_change_pyramid_spv, sizeof fsr3_shading_change_pyramid_spv, 1) &&
        aa_make(&FS.p[4], "iou", fsr3_shading_change_spv, sizeof fsr3_shading_change_spv, 1) &&
        aa_make(&FS.p[5], "iiiiiiiiiooou", fsr3_prepare_reactivity_spv, sizeof fsr3_prepare_reactivity_spv, 1) &&
        aa_make(&FS.p[6], "iiiiiiioou", fsr3_luma_instability_spv, sizeof fsr3_luma_instability_spv, 1) &&
        aa_make(&FS.p[7], "iiiiiiiiiooou", fsr3_accumulate_spv, sizeof fsr3_accumulate_spv, 1) &&
        aa_make(&FS.p[8], "iiouu", fsr3_rcas_spv, sizeof fsr3_rcas_spv, 1)) FS.state = 1;
    VK_LOG("FSR 3.1: %s\n", FS.state > 0 ? "on" : "not possible here");
    return FS.state > 0;
}
/* Its pictures for a scene of rw x rh shown as uw x uh. */
static int fs_size(u32 rw, u32 rh, u32 uw, u32 uh)
{
    if (FS.rw == rw && FS.rh == rh && FS.uw == uw && FS.uh == uh) return 1;
    if (FS.rw) {
        vk_eng_flush();
        for (u32 k = 0; k < 6u; k++) if (FS.mip[k]) { pvkDestroyImageView(s_vk.device, FS.mip[k], NULL); FS.mip[k] = VK_NULL_HANDLE; }
        for (u32 k = 0; k < FI_N; k++) vk_destroy_image(&FS.im[k]);
        FS.rw = 0;
    }
    static const struct { VkFormat f; u8 size; } of[FI_N] = {                    /* 0: of the scene, 1: half of it, 2: as shown, 3: one texel */
        [FI_LUMA0] = { VK_FORMAT_R16_SFLOAT, 0 }, [FI_LUMA1] = { VK_FORMAT_R16_SFLOAT, 0 }, [FI_ACC0] = { VK_FORMAT_R8_UNORM, 0 }, [FI_ACC1] = { VK_FORMAT_R8_UNORM, 0 },
        [FI_HIST0] = { VK_FORMAT_R16G16B16A16_SFLOAT, 0 }, [FI_HIST1] = { VK_FORMAT_R16G16B16A16_SFLOAT, 0 },
        [FI_UP0] = { VK_FORMAT_R16G16B16A16_SFLOAT, 2 }, [FI_UP1] = { VK_FORMAT_R16G16B16A16_SFLOAT, 2 },
        [FI_DEPTH] = { VK_FORMAT_R32_SFLOAT, 0 }, [FI_MOTION] = { VK_FORMAT_R16G16_SFLOAT, 0 }, [FI_NEAREST] = { VK_FORMAT_R32_UINT, 0 },
        [FI_FP16] = { VK_FORMAT_R16_SFLOAT, 0 }, [FI_CHANGE] = { VK_FORMAT_R8_UNORM, 1 }, [FI_LOCKS] = { VK_FORMAT_R8_UNORM, 2 },
        [FI_SPD] = { VK_FORMAT_R16G16_SFLOAT, 1 }, [FI_FAR1] = { VK_FORMAT_R16_SFLOAT, 1 }, [FI_MASKS] = { VK_FORMAT_R8G8B8A8_UNORM, 0 },
        [FI_INFO] = { VK_FORMAT_R32G32B32A32_SFLOAT, 3 }, [FI_COUNT] = { VK_FORMAT_R32_UINT, 3 }, [FI_NONE] = { VK_FORMAT_R8_UNORM, 3 },
        [FI_EXPOSURE] = { VK_FORMAT_R32G32_SFLOAT, 3 }, [FI_VEL] = { VK_FORMAT_R16G16_SFLOAT, 0 }, [FI_OUT] = { VK_FORMAT_R8G8B8A8_UNORM, 2 } };
    for (u32 k = 0; k < FI_N; k++) {
        const u32 w = of[k].size == 0 ? rw : of[k].size == 1 ? rw / 2u : of[k].size == 2 ? uw : 1u, h = of[k].size == 0 ? rh : of[k].size == 1 ? rh / 2u : of[k].size == 2 ? uh : 1u;
        u32 levels = 1;
        if (k == FI_SPD) while ((w > h ? w : h) >> levels) levels++;
        if ((k == FI_SPD && levels < 6u) || vk_create_image_levels(&FS.im[k], of[k].f, w, h, levels, AA_PICTURE, VK_IMAGE_ASPECT_COLOR_BIT)) goto no;
    }
    for (u32 k = 0; k < 6u; k++) {
        const VkImageViewCreateInfo v = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = FS.im[FI_SPD].img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                          .format = VK_FORMAT_R16G16_SFLOAT, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, k, 1, 0, 1 } };
        if (pvkCreateImageView(s_vk.device, &v, NULL, &FS.mip[k]) != VK_SUCCESS) goto no;
    }
    if (!s_eb_pending && vk_begin()) goto no;
    vk_rp_close();
    for (u32 k = 0; k < FI_N; k++) {
        const VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = FS.im[k].img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 } };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        aa_clear(&FS.im[k], 0, 0);
    }
    vk_eb_recorded();
    FS.rw = rw; FS.rh = rh; FS.uw = uw; FS.uh = uh; FS.reset = 1;
    VK_LOG("FSR 3.1: the scene's %ux%u shown as %ux%u\n", rw, rh, uw, uh);
    return 1;
no:
    for (u32 k = 0; k < 6u; k++) if (FS.mip[k]) { pvkDestroyImageView(s_vk.device, FS.mip[k], NULL); FS.mip[k] = VK_NULL_HANDLE; }
    for (u32 k = 0; k < FI_N; k++) vk_destroy_image(&FS.im[k]);
    VK_LOG("FSR 3.1: no room for its pictures\n");
    FS.state = -1;
    return 0;
}
typedef struct {                /* cbFSR3UPSCALER_t */
    s32 render[2], render_was[2], up[2], up_was[2], render_max[2], up_max[2];
    float to_view[4], jitter[2], jitter_was[2], motion_scale[2], down[2], cancel[2], tan_half, phases;
    float dt, pre_exposure, metres, frame, velocity, reactive, change, added, disoccluded, pad[3];
} fs_constants;
/* A split screen: every part has a camera of its own, and the parts come one after another. No FSR, no jitter in what is drawn next. */
static void fs_rest(void)
{
    static int said;
    if (!said) { said = 1; VK_LOG("FSR 3.1: rests, the screen is split; SMAA instead\n"); }
    FS.have = 0; FS.moving = 0; FS.jx = FS.jy = 0; FS.reset = 1;
}
/* The scene (a w x h part of `o` from its corner on) as uw x uh texels; 0: the caller goes another way. */
static VkImage vk_fsr(vk_eng_obj* o, u32 w, u32 h, u32 uw, u32 uh)
{
    const int have = FS.have;
    FS.have = 0;
    vk_eng_obj* D = have ? vk_eng_get(FS.depth, VK_ENG_DEPTH) : NULL;
    static int said;
    if (said < 6 && !(D && D->im.dview && D->im.sview && !FS.w.split)) {
        said++; VK_LOG("FSR 3.1: not this frame (camera %d, depth %d, its views %d %d, more than one camera %d)\n", have, D != NULL, D && D->im.dview, D && D->im.sview, FS.w.split);
    }
    const int good = D && D->im.dview && D->im.sview && !FS.w.split && o->fmt == VK_FORMAT_R8G8B8A8_UNORM && vk_eb_active() && fs_init();
    if (!good || w > RX(D->one, D->w) || h > D->rows || !fs_size(w, h, uw, uh) || !aa_begin()) { FS.moving = 0; FS.jx = FS.jy = 0; FS.reset = 1; return VK_NULL_HANDLE; }
    const u32 room = aa_room();
    u8* const at = (u8*)AA.room[s_lane].ptr + room;
    if (!vw_matrices(&FS.w, -1.0, (float (*)[16])(at + 1024))) { FS.reset = 1; for (u32 i = 0; i < VW_IDS; i++) { memset(at + 1024 + i * 64u, 0, 64); for (u32 k = 0; k < 4u; k++) ((float*)(at + 1024 + i * 64u))[k * 5u] = 1; } }

    const u64 now = vw_ns();
    double dt = FS.last ? (double)(now - FS.last) / 1e9 : 1.0 / 60.0;
    if (dt > 0.25 || FS.w.still) FS.reset = 1;
    if (dt < 0.002) dt = 0.002;
    if (dt > 0.1) dt = 0.1;
    FS.last = now;
    const float ratio = (float)uw / (float)w, phases = (float)(int)(8.0f * ratio * ratio);
    if (FS.reset || !FS.phases) FS.phases = phases; else if (phases > FS.phases) FS.phases++; else if (phases < FS.phases) FS.phases--;
    if (FS.reset) FS.frame = 0; else FS.frame++;

    /* What the camera's matrix says of depth and of the angle of view. */
    const float* m = FS.w.clip;
    float ww = 0, wz = 0, xx = 0, wx = 0, yy = 0, wy = 0;
    for (u32 r = 0; r < 3u; r++) { const float x = m[r * 4], y = m[r * 4 + 1], z = m[r * 4 + 2], q = m[r * 4 + 3]; ww += q * q; wz += q * z; wx += q * x; wy += q * y; xx += x * x; yy += y * y; }
    if (ww < 1e-12f) ww = 1;
    const float A = wz / ww, B = m[14] - A * m[15];
    float tx = xx / ww - (wx / ww) * (wx / ww), ty = yy / ww - (wy / ww) * (wy / ww);
    tx = tx > 1e-9f ? 1.0f / sqrtf(tx) : 1.0f; ty = ty > 1e-9f ? 1.0f / sqrtf(ty) : 1.0f;
    static float sharp = -1;
    if (sharp < 0) { const char* e = getenv("PS3RECOMP_FSR_SHARP"); sharp = e && *e ? strtof(e, NULL) : 0.5f; if (!(sharp >= 0)) sharp = 0; if (sharp > 1) sharp = 1; }

    fs_constants* const c = (fs_constants*)at;
    memset(c, 0, sizeof *c);
    c->render[0] = c->render_was[0] = c->render_max[0] = (s32)w; c->render[1] = c->render_was[1] = c->render_max[1] = (s32)h;
    c->up[0] = c->up_was[0] = c->up_max[0] = (s32)uw; c->up[1] = c->up_was[1] = c->up_max[1] = (s32)uh;
    c->to_view[0] = A; c->to_view[1] = B; c->to_view[2] = tx; c->to_view[3] = ty;
    c->jitter[0] = FS.jx; c->jitter[1] = FS.jy; c->jitter_was[0] = FS.lx; c->jitter_was[1] = FS.ly;
    c->motion_scale[0] = c->motion_scale[1] = 1.0f;
    c->down[0] = (float)w / (float)uw; c->down[1] = (float)h / (float)uh;
    c->tan_half = tx; c->phases = FS.phases; c->dt = (float)dt; c->pre_exposure = 1.0f; c->metres = 1.0f; c->frame = FS.frame;
    c->velocity = c->reactive = c->change = 1.0f; c->added = 1.0f / 3.0f; c->disoccluded = -1.0f / 3.0f;
    const u32 sx = (w - 1u) / 64u + 1u, sy = (h - 1u) / 64u + 1u; u32 mips = 0;
    while (mips < 12u && ((w > h ? w : h) >> (mips + 1u))) mips++;
    const u32 spd[8] = { mips, sx * sy, 0, 0, w, h, 0, 0 };
    memcpy(at + 512, spd, sizeof spd);
    const float lin = exp2f(-(2.0f - 2.0f * sharp));
    u32 rc[4] = { 0 }, bits; memcpy(&rc[0], &lin, 4);
    memcpy(&bits, &lin, 4);                         /* 2^-2..1 as a half */
    const u32 half_ = (((bits >> 23) & 255u) - 112u) << 10 | (bits >> 13 & 1023u);
    rc[1] = half_ | half_ << 16;
    memcpy(at + 768, rc, sizeof rc);

    if (FS.reset) { aa_clear(&FS.im[FI_ACC0], 0, 0); aa_clear(&FS.im[FI_ACC1], 0, 0); aa_clear(&FS.im[FI_LUMA0], 0, 0); aa_clear(&FS.im[FI_LUMA1], 0, 0); aa_clear(&FS.im[FI_INFO], -1.0f, 1.0f); }
    aa_clear(&FS.im[FI_NEAREST], 1.0f, 0);          /* the bits of 1.0, in a picture of whole numbers */
    aa_clear(&FS.im[FI_COUNT], 0, 0); aa_clear(&FS.im[FI_SPD], 0, 0);
    vk_cmd_after_everything(s_vk.cmd);

    const u32 odd = FS.odd;
#define V(i) { FS.im[i].view }
#define U { VK_NULL_HANDLE, room, sizeof(fs_constants) }
#define S { VK_NULL_HANDLE, room + 512u, 32 }
#define M6 { FS.mip[0] }, { FS.mip[1] }, { FS.mip[2] }, { FS.mip[3] }, { FS.mip[4] }, { FS.mip[5] }
    const u32 luma = odd ? FI_LUMA1 : FI_LUMA0, luma_was = odd ? FI_LUMA0 : FI_LUMA1, acc_was = odd ? FI_ACC1 : FI_ACC0, acc = odd ? FI_ACC0 : FI_ACC1,
              up_was = odd ? FI_UP1 : FI_UP0, up = odd ? FI_UP0 : FI_UP1, hist_was = odd ? FI_HIST1 : FI_HIST0, hist = odd ? FI_HIST0 : FI_HIST1;
    const aa_arg a0[] = { { D->im.dview }, { D->im.sview }, V(FI_VEL), { VK_NULL_HANDLE, room + 1024u, VW_IDS * 64u } };
    const aa_arg a1[] = { V(FI_VEL), { D->im.dview }, { o->im.view }, V(FI_MOTION), V(FI_DEPTH), V(FI_NEAREST), V(FI_FP16), V(luma), U };
    const aa_arg a2[] = { V(luma), V(FI_FP16), V(FI_COUNT), V(FI_INFO), M6, V(FI_FAR1), U, S };
    const aa_arg a3[] = { V(luma), V(luma_was), V(FI_MOTION), V(FI_EXPOSURE), V(FI_COUNT), M6, U, S };
    const aa_arg a4[] = { V(FI_SPD), V(FI_CHANGE), U };
    const aa_arg a5[] = { V(FI_NEAREST), V(FI_MOTION), V(FI_DEPTH), V(FI_NONE), V(FI_NONE), V(acc_was), V(FI_CHANGE), V(luma), V(FI_EXPOSURE), V(FI_MASKS), V(FI_LOCKS), V(acc), U };
    const aa_arg a6[] = { V(FI_EXPOSURE), V(FI_MASKS), V(FI_MOTION), V(FI_INFO), V(hist_was), V(FI_FAR1), V(luma), V(hist), V(FI_FP16), U };
    const aa_arg a7[] = { V(FI_EXPOSURE), V(FI_MASKS), V(FI_MOTION), V(up_was), V(FI_EXPOSURE), V(FI_FAR1), V(luma), V(FI_FP16), { o->im.view }, V(up), V(FI_OUT), V(FI_LOCKS), U };
    const aa_arg a8[] = { V(FI_EXPOSURE), V(up), V(FI_OUT), U, { VK_NULL_HANDLE, room + 768u, 16 } };
#undef V
#undef U
#undef S
#undef M6
    const float* vp = FS.w.viewport; const float kx = (float)RX(D->one, D->w) / (float)D->w, ky = (float)RY(D->one, D->h) / (float)D->h;
    struct { float ndc[4], jitter[2], scale[2]; s32 size[2]; } pc = { .jitter = { FS.jx, FS.jy }, .scale = { 1.0f / (float)w, 1.0f / (float)h }, .size = { (s32)w, (s32)h } };
    pc.ndc[0] = 2.0f / (vp[2] * kx); pc.ndc[1] = -2.0f / (vp[3] * ky); pc.ndc[2] = -1.0f - vp[0] * kx * pc.ndc[0]; pc.ndc[3] = 1.0f - vp[1] * ky * pc.ndc[1];
    const u32 gx = (w + 7u) / 8u, gy = (h + 7u) / 8u, hx = (w / 2u + 7u) / 8u, hy = (h / 2u + 7u) / 8u;
    vk_gt_mark("fsr", w, h, 0);
    const int ok = aa_run(&FS.p[0], a0, &pc, sizeof pc, gx, gy) && aa_run(&FS.p[1], a1, NULL, 0, gx, gy) && aa_run(&FS.p[2], a2, NULL, 0, sx, sy) &&
                   aa_run(&FS.p[3], a3, NULL, 0, sx, sy) && aa_run(&FS.p[4], a4, NULL, 0, hx, hy) && aa_run(&FS.p[5], a5, NULL, 0, gx, gy) &&
                   aa_run(&FS.p[6], a6, NULL, 0, gx, gy) && aa_run(&FS.p[7], a7, NULL, 0, (uw + 7u) / 8u, (uh + 7u) / 8u) &&
                   aa_run(&FS.p[8], a8, NULL, 0, (uw + 15u) / 16u, (uh + 15u) / 16u);
    s_eb_pending++;
    if (!ok) { FS.reset = 1; FS.moving = 0; FS.jx = FS.jy = 0; return VK_NULL_HANDLE; }
    FS.reset = 0; FS.odd ^= 1u; FS.moving = 1;
    FS.lx = FS.jx; FS.ly = FS.jy;
    FS.phase = (FS.phase + 1u) % (u32)phases;       /* the next frame's */
    FS.jx = fs_halton(FS.phase + 1u, 2) - 0.5f; FS.jy = fs_halton(FS.phase + 1u, 3) - 0.5f;
    return FS.im[FI_OUT].img;
}
