/*
 * vk_pipeline.c - Graphics pipeline state keys, pipeline cache and image
 * layout barriers.
 */
#include "vk_internal.h"

#define MAX_PIPELINE_CACHE 1024

static struct {
    uint32_t key;
    VkPipeline pipe;
} pipeline_cache[MAX_PIPELINE_CACHE];
static int pipeline_cache_count;

int blend_mode_from_state(void)
{
    if (!blend_enabled)
        return BLEND_OPAQUE;
    if (cur_blend_src == GL_SRC_ALPHA && cur_blend_dst == GL_ONE_MINUS_SRC_ALPHA)
        return BLEND_ALPHA;
    if (cur_blend_src == GL_SRC_ALPHA && cur_blend_dst == GL_ONE)
        return BLEND_ADD_ALPHA;
    if (cur_blend_src == GL_ONE && cur_blend_dst == GL_ONE)
        return BLEND_ADD_ONE;
    return BLEND_OPAQUE;
}

void alpha_params_for_state(float *ref, float *func)
{
    if (!alpha_test_enabled || cur_alpha_func == GL_ALWAYS) {
        *ref = -1.0f;
        *func = 0.0f;
        return;
    }
    *ref = cur_alpha_ref;
    *func = (float)cur_alpha_func;
}

/* ---------- pipelines keyed by full fixed-function state ----------
 * bits 0-1 blend mode | 2 depth test | 3 depth write | 4 colour write |
 * 5 stencil test | 6-8 stencil compare | 9-11 sfail | 12-14 zfail |
 * 15-17 zpass | 18-20 depth compare | 21 depth bias (glPolygonOffset) |
 * 22 HUD alpha target | 23 skinned | 24 lightmap sample | 25 alpha test.
 * GL compare enums 0x200..0x207 map 1:1 onto VkCompareOp 0..7.
 * Created on first use and cached. */
static uint32_t gl_stencil_op_to_vk(GLenum op)
{
    switch (op) {
    case 0:      return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

uint32_t pipeline_key(int blend)
{
    uint32_t k = (uint32_t)blend & 3u;

    if (depth_test_enabled) {
        k |= PKEY_DEPTH_TEST;
        if (depth_write_enabled)
            k |= PKEY_DEPTH_WRITE;
        k |= ((uint32_t)(gl_depth_func - 0x200) & 7u) << 18;
    }
    if (!color_mask_off)
        k |= PKEY_COLOR_WRITE;
    if (depth_test_enabled && polygon_offset_enabled)
        k |= PKEY_DEPTH_BIAS;
    if (stencil_test_enabled) {
        k |= PKEY_STENCIL_TEST;
        k |= ((uint32_t)(st_func - 0x200) & 7u) << 6;
        k |= gl_stencil_op_to_vk(st_sfail) << 9;
        k |= gl_stencil_op_to_vk(st_zfail) << 12;
        k |= gl_stencil_op_to_vk(st_zpass) << 15;
    }
    return k;
}

static VkPipeline create_pipeline_for_key(uint32_t k)
{
    static const VkBlendFactor bsrc[4] = {
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE};
    static const VkBlendFactor bdst[4] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE};
    static const VkDynamicState dyn_states[4] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS};
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputBindingDescription binding = {0};
    VkVertexInputAttributeDescription attrs[5];
    VkPipelineVertexInputStateCreateInfo visa = {0};
    VkPipelineInputAssemblyStateCreateInfo pia = {0};
    VkPipelineViewportStateCreateInfo pvs = {0};
    VkPipelineRasterizationStateCreateInfo prs = {0};
    VkPipelineMultisampleStateCreateInfo pms = {0};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cbs = {0};
    VkPipelineDepthStencilStateCreateInfo dss = {0};
    VkPipelineDynamicStateCreateInfo dyn = {0};
    VkGraphicsPipelineCreateInfo gpci = {0};
    VkStencilOpState so = {0};
    VkPipeline pipe = VK_NULL_HANDLE;
    uint32_t blend = k & 3u;
    VkSpecializationMapEntry spec_entries[2] = {
        {0, 0, sizeof(uint32_t)}, {1, sizeof(uint32_t), sizeof(uint32_t)}};
    uint32_t spec_data[2];
    VkSpecializationInfo spec_info = {0};
    VkResult r;

    /* Fragment shader specialization: skip the lightmap sample and/or the
     * alpha test.  Skinned meshes always keep alpha testing (texture flags
     * can enable masking independently of the engine's GL state).
     * VKSKELETON_SHADER_SPEC=0 keeps the unconditional two-sample/alpha
     * shader. */
    spec_data[0] = !shader_spec_enabled || (k & PKEY_TEX2) ? 1u : 0u;
    spec_data[1] = !shader_spec_enabled || (k & PKEY_SKIN) ||
                   (k & PKEY_ALPHA_TEST)
                       ? 1u
                       : 0u;
    spec_info.mapEntryCount = 2;
    spec_info.pMapEntries = spec_entries;
    spec_info.dataSize = sizeof(spec_data);
    spec_info.pData = spec_data;

    memset(stages, 0, sizeof(stages));
    memset(attrs, 0, sizeof(attrs));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag_module;
    stages[1].pName = "main";
    stages[1].pSpecializationInfo = &spec_info;

    binding.stride = sizeof(vk_vertex_t);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    attrs[0].location = 0;
    attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrs[0].offset = offsetof(vk_vertex_t, x);
    attrs[1].location = 1;
    attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[1].offset = offsetof(vk_vertex_t, u);
    attrs[2].location = 2;
    attrs[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrs[2].offset = offsetof(vk_vertex_t, r);
    attrs[3].location = 3;
    attrs[3].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[3].offset = offsetof(vk_vertex_t, alpha_ref);
    attrs[4].location = 4;
    attrs[4].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[4].offset = offsetof(vk_vertex_t, u2);
    visa.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    visa.vertexBindingDescriptionCount = 1;
    visa.pVertexBindingDescriptions = &binding;
    visa.vertexAttributeDescriptionCount = 5;
    visa.pVertexAttributeDescriptions = attrs;
    if (k & PKEY_SKIN) {
        stages[0].module = skin_vert_module;
        binding.stride = sizeof(skin_vertex_t);
        attrs[0].offset = offsetof(skin_vertex_t, x);
        attrs[1].offset = offsetof(skin_vertex_t, u);
        attrs[2].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrs[2].offset = offsetof(skin_vertex_t, nx);
        attrs[3].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        attrs[3].offset = offsetof(skin_vertex_t, bone);
        visa.vertexAttributeDescriptionCount = 4;
    }

    pia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    pia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    pvs.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    pvs.viewportCount = 1;
    pvs.scissorCount = 1;
    prs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    prs.polygonMode = VK_POLYGON_MODE_FILL;
    prs.cullMode = VK_CULL_MODE_NONE;
    prs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    prs.lineWidth = 1.0f;
    /* glPolygonOffset: GL "units" and "factor" correspond to Vulkan's
     * constant and slope factors (both scaled by the minimum resolvable
     * depth difference); values are dynamic state per batch. */
    prs.depthBiasEnable = (k & PKEY_DEPTH_BIAS) ? VK_TRUE : VK_FALSE;
    pms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    pms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    if (k & PKEY_COLOR_WRITE)
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (blend != BLEND_OPAQUE) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = bsrc[blend];
        cba.dstColorBlendFactor = bdst[blend];
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = bsrc[blend];
        cba.dstAlphaBlendFactor = bdst[blend];
        if (k & PKEY_HUD_ALPHA) {
            /* HUD target: alpha = coverage for premultiplied composition;
             * additive draws add light without covering what is behind */
            int additive = bdst[blend] == VK_BLEND_FACTOR_ONE;
            cba.srcAlphaBlendFactor = additive ? VK_BLEND_FACTOR_ZERO
                                               : VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = additive ? VK_BLEND_FACTOR_ONE
                                               : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = 1;
    cbs.pAttachments = &cba;

    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = (k & PKEY_DEPTH_TEST) ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = (k & PKEY_DEPTH_WRITE) ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = (VkCompareOp)((k >> 18) & 7u);
    if (k & PKEY_STENCIL_TEST) {
        dss.stencilTestEnable = VK_TRUE;
        so.compareOp = (VkCompareOp)((k >> 6) & 7u);
        so.failOp = (VkStencilOp)((k >> 9) & 7u);
        so.depthFailOp = (VkStencilOp)((k >> 12) & 7u);
        so.passOp = (VkStencilOp)((k >> 15) & 7u);
        so.compareMask = 0xff;
        so.writeMask = 0xff;
        dss.front = so;
        dss.back = so;
    }

    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 4;
    dyn.pDynamicStates = dyn_states;

    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &visa;
    gpci.pInputAssemblyState = &pia;
    gpci.pViewportState = &pvs;
    gpci.pRasterizationState = &prs;
    gpci.pMultisampleState = &pms;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cbs;
    gpci.pDynamicState = &dyn;
    gpci.layout = pipeline_layout;
    gpci.renderPass = render_pass; /* compatible with render_pass_load */
    gpci.subpass = 0;
    r = p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, NULL,
                                    &pipe);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: pipeline key 0x%x failed (%d)\n", k, (int)r);
        return VK_NULL_HANDLE;
    }
    if (debug_enabled)
        logf_msg("vkskeleton: dbg pipeline key 0x%05x created\n", k);
    return pipe;
}

VkPipeline get_pipeline(uint32_t k)
{
    static uint32_t last_key = ~0u;
    static VkPipeline last_pipe;
    int i;

    if (k == last_key && last_pipe)
        return last_pipe;
    for (i = 0; i < pipeline_cache_count; i++) {
        if (pipeline_cache[i].key == k) {
            last_key = k;
            last_pipe = pipeline_cache[i].pipe;
            return last_pipe;
        }
    }
    if (pipeline_cache_count >= MAX_PIPELINE_CACHE)
        return VK_NULL_HANDLE;
    pipeline_cache[pipeline_cache_count].key = k;
    pipeline_cache[pipeline_cache_count].pipe = create_pipeline_for_key(k);
    last_key = k;
    last_pipe = pipeline_cache[pipeline_cache_count++].pipe;
    return last_pipe;
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout from, VkImageLayout to,
                   VkAccessFlags src_access, VkAccessFlags dst_access,
                   VkPipelineStageFlags src_stage,
                   VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier b = {0};

    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    p_vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}
