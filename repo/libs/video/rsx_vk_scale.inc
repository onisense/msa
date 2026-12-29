/* The finished picture at the window's size, sharper than a blit makes it (vulkan/rsx_vk_scale.comp). Part of rsx_vulkan_backend.c.
 * PS3RECOMP_VK_SCALE=0 goes back to the blit. */
static struct {
    int state;                                      /* 0 not tried, 1 ready, -1 not here */
    VkSampler smp; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkDescriptorPool pool;
    struct { VkDescriptorSet set; vk_image out; u32 w, h; } r[VK_PRES_RING];
} SC;

static int sc_open(void)
{
    if (SC.state) return SC.state > 0;
    SC.state = -1;
    const char* e = getenv("PS3RECOMP_VK_SCALE");
    if (e && *e == '0') return 0;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    VkDescriptorSetLayoutBinding lb[2] = { { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
                                           { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = lb };
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &SC.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof rsx_vk_scale_comp_spv, .pCode = rsx_vk_scale_comp_spv };
    VkShaderModule sm = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &SC.smp) != VK_SUCCESS || pvkCreateDescriptorSetLayout(s_vk.device, &dci, NULL, &SC.dsl) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &lci, NULL, &SC.pl) != VK_SUCCESS || pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" }, .layout = SC.pl };
    const VkResult made = pvkCreateComputePipelines(s_vk.device, VK_NULL_HANDLE, 1, &cpi, NULL, &SC.pipe);
    pvkDestroyShaderModule(s_vk.device, sm, NULL);
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_PRES_RING }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_PRES_RING } };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = VK_PRES_RING, .poolSizeCount = 2, .pPoolSizes = ps };
    if (made != VK_SUCCESS || pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &SC.pool) != VK_SUCCESS) return 0;
    for (u32 k = 0; k < VK_PRES_RING; k++) {
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = SC.pool, .descriptorSetCount = 1, .pSetLayouts = &SC.dsl };
        if (pvkAllocateDescriptorSets(s_vk.device, &ai, &SC.r[k].set) != VK_SUCCESS) return 0;
    }
    SC.state = 1;
    return 1;
}
/* Records s_vk.color at w x h into ring slot k's own image and gives that; NULL: blit as before. The slot's last use is over. */
static VkImage sc_record(VkCommandBuffer cb, u32 k, u32 w, u32 h)
{
    if (!w || !h || (w == s_vk.width && h == s_vk.height) || !sc_open()) return VK_NULL_HANDLE;
    int fresh = 0;
    if (!SC.r[k].out.img || SC.r[k].w != w || SC.r[k].h != h) {
        if (SC.r[k].out.img) vk_destroy_image_idle(&SC.r[k].out);
        memset(&SC.r[k].out, 0, sizeof SC.r[k].out);
        if (vk_create_image(&SC.r[k].out, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image_idle(&SC.r[k].out); memset(&SC.r[k].out, 0, sizeof SC.r[k].out); SC.state = -1; return VK_NULL_HANDLE; }
        SC.r[k].w = w; SC.r[k].h = h; fresh = 1;
        VkDescriptorImageInfo ii[2] = { { SC.smp, s_vk.color.view, VK_IMAGE_LAYOUT_GENERAL }, { VK_NULL_HANDLE, SC.r[k].out.view, VK_IMAGE_LAYOUT_GENERAL } };
        VkWriteDescriptorSet wr[2];
        for (u32 i = 0; i < 2u; i++) wr[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = SC.r[k].set, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i] };
        pvkUpdateDescriptorSets(s_vk.device, 2, wr, 0, NULL);
    }
    vk_barrier_image_on(cb, SC.r[k].out.img, VK_IMAGE_ASPECT_COLOR_BIT, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    const int32_t pc[4] = { (int32_t)s_vk.width, (int32_t)s_vk.height, (int32_t)w, (int32_t)h };
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, SC.pipe);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, SC.pl, 0, 1, &SC.r[k].set, 0, NULL);
    pvkCmdPushConstants(cb, SC.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    pvkCmdDispatch(cb, (w + 7u) / 8u, (h + 7u) / 8u, 1);
    vk_cmd_after_everything(cb);
    return SC.r[k].out.img;
}
static void sc_shutdown(void)
{
    for (u32 k = 0; k < VK_PRES_RING; k++) if (SC.r[k].out.img) vk_destroy_image_idle(&SC.r[k].out);
    if (SC.pool) pvkDestroyDescriptorPool(s_vk.device, SC.pool, NULL);
    if (SC.pipe) pvkDestroyPipeline(s_vk.device, SC.pipe, NULL);
    if (SC.pl) pvkDestroyPipelineLayout(s_vk.device, SC.pl, NULL);
    if (SC.dsl) pvkDestroyDescriptorSetLayout(s_vk.device, SC.dsl, NULL);
    if (SC.smp) pvkDestroySampler(s_vk.device, SC.smp, NULL);
    memset(&SC, 0, sizeof SC);
}
