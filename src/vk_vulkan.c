/*
 * vk_vulkan.c - Vulkan loader, instance/device creation, swapchain and static
 * GPU resource allocation.
 */
#include "vk_internal.h"
#include "shaders_spirv.h"

static void *vulkan_lib;
static PFN_vkGetInstanceProcAddr fp_vkGetInstanceProcAddr;
static PFN_vkGetDeviceProcAddr fp_vkGetDeviceProcAddr;

VkInstance instance;
VkPhysicalDevice physdev;
VkDevice device;
VkQueue queue;
VkSurfaceKHR surface;
VkSwapchainKHR swapchain;
VkFormat swap_format;
VkExtent2D swap_extent;
VkImage swap_images[16];
uint32_t swap_image_count;
static VkImageView image_views[16];
VkImage depth_image;
static VkDeviceMemory depth_memory;
static VkImageView depth_view;
VkFramebuffer framebuffers[16];
VkRenderPass render_pass;
VkRenderPass render_pass_load;
VkShaderModule vert_module;
VkShaderModule frag_module;
VkPipelineLayout pipeline_layout;
VkPipelineLayout scope_pipeline_layout;
VkPipeline scope_pipeline;
static VkShaderModule scope_vert_module;
static VkShaderModule scope_frag_module;
static VkCommandPool cmd_pool;
VkCommandBuffer cmd_buffers[16];
VkBuffer vertex_buffer;
static VkDeviceMemory vertex_memory;
void *vertex_map;
VkBuffer index_buffer;
static VkDeviceMemory index_memory;
void *index_map;
VkDescriptorSetLayout descriptor_layout;
VkDescriptorPool descriptor_pool;

VkBuffer skin_vb, skin_ib, skin_ubo;
static VkDeviceMemory skin_vb_mem, skin_ib_mem, skin_ubo_mem;
void *skin_vb_map, *skin_ib_map, *skin_ubo_map;
VkShaderModule skin_vert_module;
static VkDescriptorSetLayout skin_set_layout;
static VkDescriptorPool skin_pool;
VkDescriptorSet skin_set;
uint32_t skin_ubo_align = 256;
int skin_ready;

VkSemaphore acquire_sems[FRAMES_IN_FLIGHT];
VkFence frame_fences[FRAMES_IN_FLIGHT];
VkSemaphore render_sems[16];

int swapchain_dead;
int swapchain_needs_rebuild;
int swap_can_copy;
static VkSurfaceFormatKHR vk_surface_format;

#define PFN(name) PFN_vk##name p_vk##name
PFN(CreateInstance);
PFN(EnumeratePhysicalDevices);
PFN(GetPhysicalDeviceQueueFamilyProperties);
PFN(GetPhysicalDeviceMemoryProperties);
PFN(GetPhysicalDeviceProperties);
PFN(GetPhysicalDeviceFeatures);
PFN(GetPhysicalDeviceSurfaceSupportKHR);
PFN(GetPhysicalDeviceSurfaceCapabilitiesKHR);
PFN(GetPhysicalDeviceSurfaceFormatsKHR);
PFN(GetPhysicalDeviceSurfacePresentModesKHR);
PFN(CreateDevice);
PFN(GetDeviceQueue);
#ifdef VKSKELETON_LINUX
PFN(CreateXlibSurfaceKHR);
#else
PFN(CreateWin32SurfaceKHR);
#endif
PFN(CreateSwapchainKHR);
PFN(GetSwapchainImagesKHR);
PFN(CreateImageView);
PFN(CreateImage);
PFN(GetImageMemoryRequirements);
PFN(BindImageMemory);
PFN(CmdCopyBufferToImage);
PFN(DestroyImage);
PFN(DestroyImageView);
PFN(FreeMemory);
PFN(CreateDescriptorSetLayout);
PFN(CreateDescriptorPool);
PFN(AllocateDescriptorSets);
PFN(UpdateDescriptorSets);
PFN(CreateSampler);
PFN(CreateRenderPass);
PFN(CreateShaderModule);
PFN(CreatePipelineLayout);
PFN(CreateGraphicsPipelines);
PFN(CreateFramebuffer);
PFN(CreateBuffer);
PFN(GetBufferMemoryRequirements);
PFN(AllocateMemory);
PFN(MapMemory);
PFN(UnmapMemory);
PFN(BindBufferMemory);
PFN(CreateCommandPool);
PFN(AllocateCommandBuffers);
PFN(BeginCommandBuffer);
PFN(CmdPipelineBarrier);
PFN(CmdClearColorImage);
PFN(CmdBeginRenderPass);
PFN(CmdEndRenderPass);
PFN(CmdBindPipeline);
PFN(CmdBindDescriptorSets);
PFN(CmdBindVertexBuffers);
PFN(CmdBindIndexBuffer);
PFN(CmdDrawIndexed);
PFN(CmdDraw);
PFN(EndCommandBuffer);
PFN(CreateSemaphore);
PFN(CreateFence);
PFN(ResetFences);
PFN(WaitForFences);
PFN(AcquireNextImageKHR);
PFN(QueueSubmit);
PFN(QueuePresentKHR);
PFN(QueueWaitIdle);
PFN(DestroyFramebuffer);
PFN(DestroySwapchainKHR);
PFN(DestroySurfaceKHR);
PFN(DeviceWaitIdle);
PFN(CmdSetViewport);
PFN(CmdSetScissor);
PFN(DestroyRenderPass);
PFN(CmdPushConstants);
PFN(CmdBlitImage);
PFN(CmdClearAttachments);
PFN(CmdSetStencilReference);
PFN(CmdSetDepthBias);
#undef PFN

#define LOAD_INSTANCE(name) \
    p_vk##name = (PFN_vk##name)fp_vkGetInstanceProcAddr(instance, "vk" #name)
#define LOAD_DEVICE(name) \
    p_vk##name = (PFN_vk##name)fp_vkGetDeviceProcAddr(device, "vk" #name)
#ifdef VKSKELETON_LINUX
#define LOAD_INSTANCE_SURFACE() LOAD_INSTANCE(CreateXlibSurfaceKHR)
#else
#define LOAD_INSTANCE_SURFACE() LOAD_INSTANCE(CreateWin32SurfaceKHR)
#endif

uint32_t find_memory_type(VkMemoryRequirements req, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties props;
    uint32_t i;

    memset(&props, 0, sizeof(props));
    p_vkGetPhysicalDeviceMemoryProperties(physdev, &props);
    for (i = 0; i < props.memoryTypeCount; i++) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (props.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    }
    return ~0u;
}

/* Image views, depth buffer and framebuffers: everything sized to the
 * swapchain.  Rebuilt whenever the window is resized. */
int create_swap_resources(void)
{
    VkMemoryRequirements mem_req;
    VkResult r;
    uint32_t i;

    for (i = 0; i < swap_image_count; i++) {
        VkImageViewCreateInfo ivci = {0};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = swap_images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = swap_format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.layerCount = 1;
        r = p_vkCreateImageView(device, &ivci, NULL, &image_views[i]);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: CreateImageView %u failed (%d)\n", i, (int)r);
            return 0;
        }
    }
    logmsg("vkskeleton: image views ready\n");

    {
        VkImageCreateInfo depth_ci = {0};
        VkImageViewCreateInfo depth_vi = {0};
        VkMemoryAllocateInfo depth_ai = {0};

        depth_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depth_ci.imageType = VK_IMAGE_TYPE_2D;
        depth_ci.format = VK_DEPTH_FORMAT;
        depth_ci.extent.width = swap_extent.width;
        depth_ci.extent.height = swap_extent.height;
        depth_ci.extent.depth = 1;
        depth_ci.mipLevels = 1;
        depth_ci.arrayLayers = 1;
        depth_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        depth_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        depth_ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depth_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depth_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        r = p_vkCreateImage(device, &depth_ci, NULL, &depth_image);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: depth image failed (%d)\n", (int)r);
            return 0;
        }
        p_vkGetImageMemoryRequirements(device, depth_image, &mem_req);
        depth_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depth_ai.allocationSize = mem_req.size;
        depth_ai.memoryTypeIndex =
            find_memory_type(mem_req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (depth_ai.memoryTypeIndex == ~0u ||
            p_vkAllocateMemory(device, &depth_ai, NULL, &depth_memory) !=
                VK_SUCCESS ||
            p_vkBindImageMemory(device, depth_image, depth_memory, 0) !=
                VK_SUCCESS) {
            logmsg("vkskeleton: depth memory failed\n");
            return 0;
        }
        depth_vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depth_vi.image = depth_image;
        depth_vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depth_vi.format = VK_DEPTH_FORMAT;
        depth_vi.subresourceRange.aspectMask =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        depth_vi.subresourceRange.levelCount = 1;
        depth_vi.subresourceRange.layerCount = 1;
        r = p_vkCreateImageView(device, &depth_vi, NULL, &depth_view);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: depth view failed (%d)\n", (int)r);
            return 0;
        }
        logmsg("vkskeleton: depth image ready\n");
    }

    for (i = 0; i < swap_image_count; i++) {
        VkFramebufferCreateInfo fci = {0};
        VkImageView framebuffer_attachments[2] = {image_views[i], depth_view};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = render_pass;
        fci.attachmentCount = 2;
        fci.pAttachments = framebuffer_attachments;
        fci.width = swap_extent.width;
        fci.height = swap_extent.height;
        fci.layers = 1;
        r = p_vkCreateFramebuffer(device, &fci, NULL, &framebuffers[i]);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: CreateFramebuffer %u failed (%d)\n", i,
                     (int)r);
            return 0;
        }
    }
    logmsg("vkskeleton: framebuffers ready\n");
    return 1;
}

void destroy_swap_resources(void)
{
    uint32_t i;

    for (i = 0; i < 16; i++) {
        if (framebuffers[i]) {
            p_vkDestroyFramebuffer(device, framebuffers[i], NULL);
            framebuffers[i] = VK_NULL_HANDLE;
        }
        if (image_views[i]) {
            p_vkDestroyImageView(device, image_views[i], NULL);
            image_views[i] = VK_NULL_HANDLE;
        }
    }
    if (depth_view) {
        p_vkDestroyImageView(device, depth_view, NULL);
        depth_view = VK_NULL_HANDLE;
    }
    if (depth_image) {
        p_vkDestroyImage(device, depth_image, NULL);
        depth_image = VK_NULL_HANDLE;
    }
    if (depth_memory) {
        p_vkFreeMemory(device, depth_memory, NULL);
        depth_memory = VK_NULL_HANDLE;
    }
}

/* Host-visible buffer, preferring device-local (BAR) memory for GPU reads. */
static int make_host_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                            VkBuffer *buf, VkDeviceMemory *mem, void **map)
{
    VkBufferCreateInfo bci = {0};
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = {0};
    VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (p_vkCreateBuffer(device, &bci, NULL, buf) != VK_SUCCESS)
        return 0;
    p_vkGetBufferMemoryRequirements(device, *buf, &req);
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex =
        find_memory_type(req, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == ~0u ||
        p_vkAllocateMemory(device, &mai, NULL, mem) != VK_SUCCESS) {
        mai.memoryTypeIndex = find_memory_type(req, hv);
        if (mai.memoryTypeIndex == ~0u ||
            p_vkAllocateMemory(device, &mai, NULL, mem) != VK_SUCCESS)
            return 0;
    }
    return p_vkBindBufferMemory(device, *buf, *mem, 0) == VK_SUCCESS &&
           p_vkMapMemory(device, *mem, 0, req.size, 0, map) == VK_SUCCESS;
}

static int create_skin_resources(void)
{
    VkShaderModuleCreateInfo smci = {0};
    VkDescriptorSetLayoutBinding b[2];
    VkDescriptorSetLayoutCreateInfo dslci = {0};
    VkDescriptorPoolSize ps = {0};
    VkDescriptorPoolCreateInfo dpci = {0};
    VkDescriptorSetAllocateInfo dsai = {0};
    VkDescriptorBufferInfo bi[2];
    VkWriteDescriptorSet w[2];
    VkPhysicalDeviceProperties props;
    const char *e = getenv("VKSKELETON_GPU_SKIN");
    int k;

    if (e && !strcmp(e, "0"))
        return 0;
    memset(&props, 0, sizeof(props));
    p_vkGetPhysicalDeviceProperties(physdev, &props);
    if (props.limits.maxUniformBufferRange < SKIN_DRAW_BYTES)
        return 0;
    if (props.limits.minUniformBufferOffsetAlignment)
        skin_ubo_align = (uint32_t)props.limits.minUniformBufferOffsetAlignment;

    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = VK_SKIN_VERTEX_SPIRV_BYTES;
    smci.pCode = vk_skin_vertex_spirv;
    if (p_vkCreateShaderModule(device, &smci, NULL, &skin_vert_module) !=
        VK_SUCCESS)
        return 0;
    memset(b, 0, sizeof(b));
    for (k = 0; k < 2; k++) {
        b[k].binding = (uint32_t)k;
        b[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b[k].descriptorCount = 1;
        b[k].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    }
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 2;
    dslci.pBindings = b;
    if (p_vkCreateDescriptorSetLayout(device, &dslci, NULL, &skin_set_layout) !=
        VK_SUCCESS)
        return 0;
    ps.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    ps.descriptorCount = 2;
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    if (p_vkCreateDescriptorPool(device, &dpci, NULL, &skin_pool) != VK_SUCCESS)
        return 0;
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = skin_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &skin_set_layout;
    if (p_vkAllocateDescriptorSets(device, &dsai, &skin_set) != VK_SUCCESS)
        return 0;
    if (!make_host_buffer((VkDeviceSize)SKIN_MAX_VERTICES * sizeof(skin_vertex_t),
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &skin_vb,
                          &skin_vb_mem, &skin_vb_map) ||
        !make_host_buffer((VkDeviceSize)SKIN_MAX_INDICES * sizeof(uint32_t),
                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &skin_ib,
                          &skin_ib_mem, &skin_ib_map) ||
        !make_host_buffer((VkDeviceSize)SKIN_UBO_SLOT_BYTES * FRAMES_IN_FLIGHT +
                              SKIN_DRAW_BYTES,
                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &skin_ubo,
                          &skin_ubo_mem, &skin_ubo_map))
        return 0;
    memset(bi, 0, sizeof(bi));
    memset(w, 0, sizeof(w));
    bi[0].buffer = bi[1].buffer = skin_ubo;
    bi[0].range = SKIN_DRAW_BYTES;
    bi[1].range = SKIN_LUT_BYTES;
    for (k = 0; k < 2; k++) {
        w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[k].dstSet = skin_set;
        w[k].dstBinding = (uint32_t)k;
        w[k].descriptorCount = 1;
        w[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[k].pBufferInfo = &bi[k];
    }
    p_vkUpdateDescriptorSets(device, 2, w, 0, NULL);
    logf_msg("vkskeleton: GPU skinning ready (ubo align %u)\n", skin_ubo_align);
    return 1;
}

static int create_scope_resources(void)
{
    VkShaderModuleCreateInfo smci = {0};
    VkPipelineLayoutCreateInfo plci = {0};
    VkPushConstantRange pcr = {0};
    VkPipelineShaderStageCreateInfo stages[2];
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
    static const VkDynamicState dyn_states[2] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = VK_SCOPE_VERTEX_SPIRV_BYTES;
    smci.pCode = vk_scope_vertex_spirv;
    if (p_vkCreateShaderModule(device, &smci, NULL, &scope_vert_module) !=
        VK_SUCCESS)
        return 0;
    smci.codeSize = VK_SCOPE_FRAGMENT_SPIRV_BYTES;
    smci.pCode = vk_scope_fragment_spirv;
    if (p_vkCreateShaderModule(device, &smci, NULL, &scope_frag_module) !=
        VK_SUCCESS)
        return 0;

    pcr.stageFlags =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = 96; /* mat4 mvp + vec4 params0 + vec4 params1 */
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &descriptor_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (p_vkCreatePipelineLayout(device, &plci, NULL, &scope_pipeline_layout) !=
        VK_SUCCESS)
        return 0;

    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = scope_vert_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = scope_frag_module;
    stages[1].pName = "main";

    visa.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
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
    pms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    pms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = 1;
    cbs.pAttachments = &cba;

    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = VK_TRUE;
    dss.depthWriteEnable = VK_TRUE;
    dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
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
    gpci.layout = scope_pipeline_layout;
    gpci.renderPass = render_pass;
    gpci.subpass = 0;
    if (p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, NULL,
                                    &scope_pipeline) != VK_SUCCESS)
        return 0;
    logmsg("vkskeleton: VR scope zoom pipeline ready\n");
    return 1;
}

static int create_graphics_resources(void)
{
    VkAttachmentDescription color_att = {0};
    VkAttachmentDescription depth_att = {0};
    VkAttachmentDescription attachments[2];
    VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depth_ref = {
        1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {0};
    VkRenderPassCreateInfo rpci = {0};
    VkShaderModuleCreateInfo smci = {0};
    VkPipelineLayoutCreateInfo plci = {0};
    VkResult r;
    uint32_t i;

    color_att.format = swap_format;
    color_att.samples = VK_SAMPLE_COUNT_1_BIT;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color_att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    depth_att.format = VK_DEPTH_FORMAT;
    depth_att.samples = VK_SAMPLE_COUNT_1_BIT;
    depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    /* stored: a mid-frame screen copy splits the frame into two passes */
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth_att.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachments[0] = color_att;
    attachments[1] = depth_att;

    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;
    subpass.pDepthStencilAttachment = &depth_ref;

    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 2;
    rpci.pAttachments = attachments;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    r = p_vkCreateRenderPass(device, &rpci, NULL, &render_pass);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateRenderPass failed (%d)\n", (int)r);
        return 0;
    }
    {
        /* Same attachments (so the framebuffers stay compatible) but LOAD
         * everything: resumes drawing after a framebuffer->texture copy. */
        VkAttachmentDescription load_atts[2];
        load_atts[0] = color_att;
        load_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        load_atts[0].initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        load_atts[1] = depth_att;
        load_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        load_atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        load_atts[1].initialLayout =
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        rpci.pAttachments = load_atts;
        r = p_vkCreateRenderPass(device, &rpci, NULL, &render_pass_load);
        rpci.pAttachments = attachments;
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: CreateRenderPass(load) failed (%d)\n", (int)r);
            return 0;
        }
    }
    logmsg("vkskeleton: render pass ready\n");

    if (!create_swap_resources())
        return 0;

    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = VK_VERTEX_SPIRV_BYTES;
    smci.pCode = vk_vertex_spirv;
    r = p_vkCreateShaderModule(device, &smci, NULL, &vert_module);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: vertex shader module failed (%d)\n", (int)r);
        return 0;
    }
    logmsg("vkskeleton: vertex shader ready\n");
    smci.codeSize = VK_FRAGMENT_SPIRV_BYTES;
    smci.pCode = vk_fragment_spirv;
    r = p_vkCreateShaderModule(device, &smci, NULL, &frag_module);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: fragment shader module failed (%d)\n", (int)r);
        return 0;
    }
    logmsg("vkskeleton: fragment shader ready\n");

    {
        VkDescriptorSetLayoutBinding ds_binding = {0};
        VkDescriptorSetLayoutCreateInfo dslci = {0};
        VkDescriptorPoolSize pool_size = {0};
        VkDescriptorPoolCreateInfo dpci = {0};
        VkSamplerCreateInfo sampler_ci = {0};
        VkBufferCreateInfo upload_bci = {0};
        VkMemoryRequirements mem_req;
        VkMemoryAllocateInfo upload_mai = {0};
        VkCommandBufferAllocateInfo upload_cbai = {0};
        VkFenceCreateInfo upload_fi = {0};
        static const unsigned char white_pixel[4] = {255, 255, 255, 255};

        ds_binding.binding = 0;
        ds_binding.descriptorType =
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ds_binding.descriptorCount = 1;
        ds_binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = 1;
        dslci.pBindings = &ds_binding;
        r = p_vkCreateDescriptorSetLayout(device, &dslci, NULL,
                                          &descriptor_layout);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: descriptor layout failed (%d)\n", (int)r);
            return 0;
        }

        pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        pool_size.descriptorCount = MAX_VK_TEXTURES;
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = MAX_VK_TEXTURES;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &pool_size;
        r = p_vkCreateDescriptorPool(device, &dpci, NULL, &descriptor_pool);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: descriptor pool failed (%d)\n", (int)r);
            return 0;
        }

        {
            VkSampler *samplers[4] = {
                &sampler_linear_repeat, &sampler_linear_clamp,
                &sampler_nearest_repeat, &sampler_nearest_clamp,
            };
            VkFilter sampler_filters[4] = {
                VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                VK_FILTER_NEAREST, VK_FILTER_NEAREST,
            };
            VkSamplerAddressMode sampler_modes[4] = {
                VK_SAMPLER_ADDRESS_MODE_REPEAT,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                VK_SAMPLER_ADDRESS_MODE_REPEAT,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            };

            for (i = 0; i < 4; i++) {
                sampler_ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                sampler_ci.magFilter = sampler_filters[i];
                sampler_ci.minFilter = sampler_filters[i];
                sampler_ci.addressModeU = sampler_modes[i];
                sampler_ci.addressModeV = sampler_modes[i];
                sampler_ci.addressModeW = sampler_modes[i];
                sampler_ci.unnormalizedCoordinates = VK_FALSE;
                sampler_ci.compareEnable = VK_FALSE;
                r = p_vkCreateSampler(device, &sampler_ci, NULL, samplers[i]);
                if (r != VK_SUCCESS) {
                    logf_msg("vkskeleton: sampler %u failed (%d)\n", i, (int)r);
                    return 0;
                }
            }
            texture_sampler = sampler_linear_repeat;
        }

        upload_bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        upload_bci.size = (VkDeviceSize)UPLOAD_SLOT_BYTES * FRAMES_IN_FLIGHT;
        upload_bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        upload_bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        r = p_vkCreateBuffer(device, &upload_bci, NULL, &upload_buffer);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: upload buffer failed (%d)\n", (int)r);
            return 0;
        }
        p_vkGetBufferMemoryRequirements(device, upload_buffer, &mem_req);
        upload_mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        upload_mai.allocationSize = mem_req.size;
        upload_mai.memoryTypeIndex =
            find_memory_type(mem_req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (upload_mai.memoryTypeIndex == ~0u ||
            p_vkAllocateMemory(device, &upload_mai, NULL, &upload_memory) !=
                VK_SUCCESS ||
            p_vkBindBufferMemory(device, upload_buffer, upload_memory, 0) !=
                VK_SUCCESS ||
            p_vkMapMemory(device, upload_memory, 0, mem_req.size, 0,
                          &upload_map) != VK_SUCCESS) {
            logmsg("vkskeleton: upload memory failed\n");
            return 0;
        }

        upload_cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        upload_cbai.commandPool = cmd_pool;
        upload_cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        upload_cbai.commandBufferCount = FRAMES_IN_FLIGHT;
        r = p_vkAllocateCommandBuffers(device, &upload_cbai, upload_cmds);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: upload command buffer failed (%d)\n", (int)r);
            return 0;
        }
        upload_fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        upload_fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        r = p_vkCreateFence(device, &upload_fi, NULL, &upload_fence);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: upload fence failed (%d)\n", (int)r);
            return 0;
        }
        logmsg("vkskeleton: texture resources ready\n");

        if (!create_vk_texture_image(&vk_textures[0], 1, 1, white_pixel, 4)) {
            logmsg("vkskeleton: default white texture failed\n");
            return 0;
        }
        logmsg("vkskeleton: default texture ready\n");
    }

    skin_ready = create_skin_resources();
    if (!skin_ready)
        logmsg("vkskeleton: GPU skinning off\n");
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    {
        static VkDescriptorSetLayout set_layouts[3];
        set_layouts[0] = descriptor_layout;
        set_layouts[1] = descriptor_layout;
        set_layouts[2] = skin_set_layout;
        plci.setLayoutCount = skin_ready ? 3 : 2;
        plci.pSetLayouts = set_layouts;
        {
            /* mat4 mvp for the vertex shader (one per batch). */
            static VkPushConstantRange pcr;
            pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
            pcr.offset = 0;
            pcr.size = 80; /* mat4 mvp + vec4 clip plane */
            plci.pushConstantRangeCount = 1;
            plci.pPushConstantRanges = &pcr;
        }
    }
    r = p_vkCreatePipelineLayout(device, &plci, NULL, &pipeline_layout);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreatePipelineLayout failed (%d)\n", (int)r);
        return 0;
    }
    logmsg("vkskeleton: pipeline layout ready\n");
    create_scope_resources();

    /* graphics pipelines are created on first use: get_pipeline() */

    if (!make_host_buffer(FRAME_VERTEX_BYTES * FRAMES_IN_FLIGHT,
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vertex_buffer,
                          &vertex_memory, &vertex_map)) {
        logmsg("vkskeleton: vertex buffer failed\n");
        return 0;
    }
    logmsg("vkskeleton: vertex buffer ready\n");

    if (!make_host_buffer(FRAME_INDEX_BYTES * FRAMES_IN_FLIGHT,
                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &index_buffer,
                          &index_memory, &index_map)) {
        logmsg("vkskeleton: index buffer memory failed\n");
        return 0;
    }
    logmsg("vkskeleton: index buffer ready\n");

    logmsg("vkskeleton: graphics resources ready\n");
    return 1;
}

/* Present mode.  Under Xwayland (and X11 generally) Mesa presents
 * IMMEDIATE swapchains on the calling thread and blocks in poll() waiting for
 * the X server to release an image -- measured at ~28% of the game thread on
 * crimecity2.  MAILBOX/FIFO use Mesa's own present thread instead.  Prefer
 * MAILBOX (no blocking, no tearing, no vsync cap), then IMMEDIATE, then FIFO
 * (always available).  VKSKELETON_PRESENT_MODE=mailbox|immediate|fifo forces
 * one if the driver supports it. */
static VkPresentModeKHR choose_present_mode(void)
{
    VkPresentModeKHR modes[16];
    uint32_t count = 16, i;
    const char *want = getenv("VKSKELETON_PRESENT_MODE");
    VkPresentModeKHR forced = (VkPresentModeKHR)-1;
    int has_mailbox = 0, has_immediate = 0;
    static int logged;
    VkPresentModeKHR chosen;

    if (!p_vkGetPhysicalDeviceSurfacePresentModesKHR ||
        p_vkGetPhysicalDeviceSurfacePresentModesKHR(physdev, surface, &count,
                                                    modes) < 0)
        count = 0;
    if (want && !strcmp(want, "mailbox"))
        forced = VK_PRESENT_MODE_MAILBOX_KHR;
    else if (want && !strcmp(want, "immediate"))
        forced = VK_PRESENT_MODE_IMMEDIATE_KHR;
    else if (want && !strcmp(want, "fifo"))
        forced = VK_PRESENT_MODE_FIFO_KHR;
    for (i = 0; i < count; i++) {
        if (modes[i] == forced) {
            if (!logged) {
                logged = 1;
                logf_msg("vkskeleton: present mode %s (forced by "
                         "VKSKELETON_PRESENT_MODE)\n", want);
            }
            return forced;
        }
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
            has_mailbox = 1;
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
            has_immediate = 1;
    }
    chosen = has_mailbox ? VK_PRESENT_MODE_MAILBOX_KHR
             : has_immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR
                             : VK_PRESENT_MODE_FIFO_KHR;
    if (!logged) {
        logged = 1;
        logf_msg("vkskeleton: present mode %s (mailbox=%d immediate=%d)\n",
                 chosen == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox"
                 : chosen == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
                                                           : "fifo",
                 has_mailbox, has_immediate);
    }
    return chosen;
}

/* (Re)create the swapchain at the window's current size.  Returns 1 on
 * success, 0 on failure, -1 if the window has no area (minimized). */
int create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSwapchainCreateInfoKHR swci = {0};
    VkSwapchainKHR old = swapchain;
    VkExtent2D extent;
    VkResult r;
    uint32_t i;

    r = p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physdev, surface, &caps);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: GetSurfaceCapabilities failed (%d)\n", (int)r);
        return 0;
    }
    if (caps.currentExtent.width != 0xffffffffu) {
        extent = caps.currentExtent;
    } else {
        uint32_t w, h;
        if (!vk_window_size(&w, &h))
            return 0;
        extent.width = w;
        extent.height = h;
        if (extent.width < caps.minImageExtent.width)
            extent.width = caps.minImageExtent.width;
        if (extent.height < caps.minImageExtent.height)
            extent.height = caps.minImageExtent.height;
        if (caps.maxImageExtent.width && extent.width > caps.maxImageExtent.width)
            extent.width = caps.maxImageExtent.width;
        if (caps.maxImageExtent.height && extent.height > caps.maxImageExtent.height)
            extent.height = caps.maxImageExtent.height;
    }
    if (!extent.width || !extent.height)
        return -1;

    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = surface;
    /* +2: one image being shown, one queued, one being drawn, with
     * FRAMES_IN_FLIGHT = 2 recording ahead -- so acquire rarely waits. */
    swci.minImageCount = caps.minImageCount + 2;
    if (caps.maxImageCount && swci.minImageCount > caps.maxImageCount)
        swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = vk_surface_format.format;
    swci.imageColorSpace = vk_surface_format.colorSpace;
    swci.imageExtent = extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swap_can_copy = (caps.supportedUsageFlags &
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (swap_can_copy) /* glCopyTexSubImage2D emulation (mirrors) */
        swci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swci.presentMode = choose_present_mode();
    swci.clipped = VK_TRUE;
    swci.oldSwapchain = old;
    r = p_vkCreateSwapchainKHR(device, &swci, NULL, &swapchain);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateSwapchainKHR failed (%d)\n", (int)r);
        swapchain = old;
        return 0;
    }
    if (old)
        p_vkDestroySwapchainKHR(device, old, NULL);
    swap_extent = extent;
    swap_format = vk_surface_format.format;
    swap_image_count = 0;
    p_vkGetSwapchainImagesKHR(device, swapchain, &swap_image_count, NULL);
    if (swap_image_count > 16)
        swap_image_count = 16;
    p_vkGetSwapchainImagesKHR(device, swapchain, &swap_image_count, swap_images);
    if (p_vkCreateSemaphore) {
        VkSemaphoreCreateInfo semi = {0};
        semi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (i = 0; i < swap_image_count; i++) {
            if (!render_sems[i] &&
                p_vkCreateSemaphore(device, &semi, NULL, &render_sems[i]) !=
                    VK_SUCCESS)
                return 0;
        }
    }
    logf_msg("vkskeleton: swap extent %ux%u format=%d images=%u\n",
             swap_extent.width, swap_extent.height, (int)swap_format,
             swap_image_count);
    return 1;
}

/* Window resized (or minimized/restored): rebuild everything sized to the
 * swapchain.  Pipelines use dynamic viewport/scissor and survive. */
int recreate_swapchain(void)
{
    int rc;

    logf_msg("vkskeleton: swapchain rebuild (was %ux%u)\n", swap_extent.width,
             swap_extent.height);
    pthread_mutex_lock(&queue_mtx);
    p_vkDeviceWaitIdle(device);
    pthread_mutex_unlock(&queue_mtx);
    completed_serial = frame_serial;
    destroy_swap_resources();
    rc = create_swapchain();
    if (rc <= 0) {
        logf_msg("vkskeleton: swapchain rebuild deferred/failed (%d)\n", rc);
        swapchain_needs_rebuild = 1; /* retry next frame */
        return rc;
    }
    if (!create_swap_resources()) {
        logmsg("vkskeleton: swapchain resources failed after resize\n");
        swapchain_dead = 1;
        return 0;
    }
    swapchain_needs_rebuild = 0;
    return 1;
}

int window_size_changed(void)
{
    VkSurfaceCapabilitiesKHR caps;

    if (p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physdev, surface, &caps) !=
        VK_SUCCESS)
        return 0;
    if (caps.currentExtent.width == 0xffffffffu)
        return 0;
    return caps.currentExtent.width != swap_extent.width ||
           caps.currentExtent.height != swap_extent.height;
}

static int init_vulkan(vk_display_t dpy, vk_window_t win)
{
    VkApplicationInfo app = {0};
    VkInstanceCreateInfo ici = {0};
#ifdef VKSKELETON_LINUX
    const char *inst_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_XLIB_SURFACE_EXTENSION_NAME,
    };
#else
    const char *inst_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
    };
#endif
    uint32_t dev_count = 0;
    VkPhysicalDevice *devices;
    uint32_t qfam_count = 0;
    VkQueueFamilyProperties *qfams;
    uint32_t chosen = ~0u;
    VkSurfaceCapabilitiesKHR caps;
    uint32_t fmt_count = 0;
    VkSurfaceFormatKHR *formats;
    VkSurfaceFormatKHR chosen_format;
    VkDeviceQueueCreateInfo qci = {0};
    const char *dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {0};
    float priority = 1.0f;
    VkCommandPoolCreateInfo cpci = {0};
    VkCommandBufferAllocateInfo cbai = {0};
    VkSemaphoreCreateInfo semi = {0};
    VkFenceCreateInfo fi = {0};
    VkResult r;
    uint32_t i;

    logmsg("vkskeleton: init\n");
#ifdef VKSKELETON_LINUX
    vulkan_lib = dlopen("libvulkan.so.1", RTLD_LAZY);
#else
    vulkan_lib = (void *)LoadLibraryA("vulkan-1.dll");
#endif
    if (!vulkan_lib) {
        logmsg("vkskeleton: Vulkan loader library not found\n");
        return 0;
    }
    fp_vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)vk_lib_symbol(vulkan_lib,
                                                 "vkGetInstanceProcAddr");
    fp_vkGetDeviceProcAddr =
        (PFN_vkGetDeviceProcAddr)vk_lib_symbol(vulkan_lib, "vkGetDeviceProcAddr");
    if (!fp_vkGetInstanceProcAddr || !fp_vkGetDeviceProcAddr) {
        logmsg("vkskeleton: missing Vulkan loader entry points\n");
        return 0;
    }

#define LOAD_INSTANCE_CORE()                                                   \
    do {                                                                       \
        LOAD_INSTANCE(CreateInstance);                                         \
        LOAD_INSTANCE(EnumeratePhysicalDevices);                               \
        LOAD_INSTANCE(GetPhysicalDeviceQueueFamilyProperties);                 \
        LOAD_INSTANCE(GetPhysicalDeviceMemoryProperties);                      \
        LOAD_INSTANCE(GetPhysicalDeviceProperties);                            \
        LOAD_INSTANCE(GetPhysicalDeviceFeatures);                              \
        LOAD_INSTANCE(GetPhysicalDeviceSurfaceSupportKHR);                     \
        LOAD_INSTANCE(GetPhysicalDeviceSurfaceCapabilitiesKHR);                \
        LOAD_INSTANCE(GetPhysicalDeviceSurfaceFormatsKHR);                     \
        LOAD_INSTANCE(GetPhysicalDeviceSurfacePresentModesKHR);                \
        LOAD_INSTANCE_SURFACE();                                               \
        LOAD_INSTANCE(DestroySurfaceKHR);                                      \
        LOAD_INSTANCE(CreateDevice);                                           \
        LOAD_INSTANCE(GetDeviceQueue);                                         \
    } while (0)

    LOAD_INSTANCE_CORE();

    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "svencoop-vkskeleton";
    app.applicationVersion = 1;
    app.pEngineName = "vkskeleton";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_1; /* external memory core (vkx modules) */
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;
    r = p_vkCreateInstance(&ici, NULL, &instance);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateInstance failed (%d)\n", (int)r);
        return 0;
    }
    LOAD_INSTANCE_CORE();
    logmsg("vkskeleton: instance ready\n");

    vk_dpy = dpy;
    vk_win = win;
    if (!vk_surface_create())
        return 0;
    logmsg("vkskeleton: surface ready\n");

    p_vkEnumeratePhysicalDevices(instance, &dev_count, NULL);
    if (!dev_count) {
        logmsg("vkskeleton: no physical devices\n");
        return 0;
    }
    devices = calloc(dev_count, sizeof(*devices));
    p_vkEnumeratePhysicalDevices(instance, &dev_count, devices);

    for (i = 0; i < dev_count; i++) {
        p_vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qfam_count,
                                                   NULL);
        qfams = calloc(qfam_count ? qfam_count : 1, sizeof(*qfams));
        p_vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qfam_count,
                                                   qfams);
        for (uint32_t j = 0; j < qfam_count; j++) {
            VkBool32 supported = VK_FALSE;
            if (!(qfams[j].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                continue;
            p_vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, surface,
                                                    &supported);
            if (supported) {
                physdev = devices[i];
                chosen = j;
                free(qfams);
                break;
            }
        }
        if (chosen != ~0u)
            break;
        free(qfams);
    }
    free(devices);
    if (chosen == ~0u) {
        logmsg("vkskeleton: no suitable queue family\n");
        return 0;
    }
    logmsg("vkskeleton: physical device selected\n");

    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = chosen;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    {
        /* swapchain + whatever a linked vkx module asks for */
        static const char *all_exts[16];
        uint32_t n = 0;
        const char *const *extra = vkx_device_extensions ? vkx_device_extensions()
                                                         : NULL;
        PFN_vkEnumerateDeviceExtensionProperties enum_exts =
            (PFN_vkEnumerateDeviceExtensionProperties)fp_vkGetInstanceProcAddr(
                instance, "vkEnumerateDeviceExtensionProperties");
        static VkExtensionProperties avail[512];
        uint32_t navail = 512, k;

        if (!enum_exts ||
            enum_exts(physdev, NULL, &navail, avail) < VK_SUCCESS)
            navail = 0;
        all_exts[n++] = dev_exts[0];
        /* A module's extension the device lacks is skipped (and logged)
         * rather than failing vkCreateDevice and with it the renderer. */
        for (; extra && *extra && n < 16; extra++) {
            for (k = 0; k < navail; k++)
                if (!strcmp(avail[k].extensionName, *extra))
                    break;
            if (k < navail || !enum_exts) {
                all_exts[n++] = *extra;
            } else {
                logf_msg("vkskeleton: device extension %s unsupported; "
                         "not enabled for the vkx module\n", *extra);
            }
        }
        dci.enabledExtensionCount = n;
        dci.ppEnabledExtensionNames = all_exts;
    }
    {
        /* gl_ClipDistance emulates glClipPlane (mirrors cut away what is
         * behind the mirror plane). */
        static VkPhysicalDeviceFeatures want;
        VkPhysicalDeviceFeatures have;
        memset(&have, 0, sizeof(have));
        p_vkGetPhysicalDeviceFeatures(physdev, &have);
        memset(&want, 0, sizeof(want));
        want.shaderClipDistance = have.shaderClipDistance;
        if (!have.shaderClipDistance)
            logmsg("vkskeleton: WARNING: shaderClipDistance unsupported\n");
        dci.pEnabledFeatures = &want;
    }
    r = p_vkCreateDevice(physdev, &dci, NULL, &device);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateDevice failed (%d)\n", (int)r);
        return 0;
    }
    p_vkGetDeviceQueue(device, chosen, 0, &queue);
    logmsg("vkskeleton: device ready\n");

    LOAD_DEVICE(CreateSwapchainKHR);
    LOAD_DEVICE(GetSwapchainImagesKHR);
    LOAD_DEVICE(CreateImageView);
    LOAD_DEVICE(CreateImage);
    LOAD_DEVICE(GetImageMemoryRequirements);
    LOAD_DEVICE(BindImageMemory);
    LOAD_DEVICE(CmdCopyBufferToImage);
    LOAD_DEVICE(DestroyImage);
    LOAD_DEVICE(DestroyImageView);
    LOAD_DEVICE(FreeMemory);
    LOAD_DEVICE(CreateDescriptorSetLayout);
    LOAD_DEVICE(CreateDescriptorPool);
    LOAD_DEVICE(AllocateDescriptorSets);
    LOAD_DEVICE(UpdateDescriptorSets);
    LOAD_DEVICE(CreateSampler);
    LOAD_DEVICE(CreateRenderPass);
    LOAD_DEVICE(CreateShaderModule);
    LOAD_DEVICE(CreatePipelineLayout);
    LOAD_DEVICE(CreateGraphicsPipelines);
    LOAD_DEVICE(CreateFramebuffer);
    LOAD_DEVICE(CreateBuffer);
    LOAD_DEVICE(GetBufferMemoryRequirements);
    LOAD_DEVICE(AllocateMemory);
    LOAD_DEVICE(MapMemory);
    LOAD_DEVICE(UnmapMemory);
    LOAD_DEVICE(BindBufferMemory);
    LOAD_DEVICE(CreateCommandPool);
    LOAD_DEVICE(AllocateCommandBuffers);
    LOAD_DEVICE(BeginCommandBuffer);
    LOAD_DEVICE(CmdPipelineBarrier);
    LOAD_DEVICE(CmdClearColorImage);
    LOAD_DEVICE(CmdBeginRenderPass);
    LOAD_DEVICE(CmdEndRenderPass);
    LOAD_DEVICE(CmdBindPipeline);
    LOAD_DEVICE(CmdBindDescriptorSets);
    LOAD_DEVICE(CmdBindVertexBuffers);
    LOAD_DEVICE(CmdBindIndexBuffer);
    LOAD_DEVICE(CmdDrawIndexed);
    LOAD_DEVICE(CmdDraw);
    LOAD_DEVICE(EndCommandBuffer);
    LOAD_DEVICE(CreateSemaphore);
    LOAD_DEVICE(CreateFence);
    LOAD_DEVICE(ResetFences);
    LOAD_DEVICE(WaitForFences);
    LOAD_DEVICE(AcquireNextImageKHR);
    LOAD_DEVICE(QueueSubmit);
    LOAD_DEVICE(QueuePresentKHR);
    LOAD_DEVICE(QueueWaitIdle);
    LOAD_DEVICE(DestroyFramebuffer);
    LOAD_DEVICE(DestroySwapchainKHR);
    LOAD_DEVICE(DeviceWaitIdle);
    LOAD_DEVICE(CmdSetViewport);
    LOAD_DEVICE(CmdSetScissor);
    LOAD_DEVICE(DestroyRenderPass);
    LOAD_DEVICE(CmdPushConstants);
    LOAD_DEVICE(CmdBlitImage);
    LOAD_DEVICE(CmdClearAttachments);
    LOAD_DEVICE(CmdSetStencilReference);
    LOAD_DEVICE(CmdSetDepthBias);
    logmsg("vkskeleton: device procs ready\n");
    if (vkx_on_device)
        vkx_on_device(instance, physdev, device, queue, chosen,
                      fp_vkGetDeviceProcAddr);

    r = p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physdev, surface, &caps);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: GetSurfaceCapabilities failed (%d)\n", (int)r);
        return 0;
    }
    r = p_vkGetPhysicalDeviceSurfaceFormatsKHR(physdev, surface, &fmt_count,
                                               NULL);
    if (r != VK_SUCCESS || !fmt_count) {
        logf_msg("vkskeleton: GetSurfaceFormats failed (%d/%u)\n", (int)r,
                 fmt_count);
        return 0;
    }
    formats = calloc(fmt_count, sizeof(*formats));
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(physdev, surface, &fmt_count,
                                           formats);
    chosen_format = formats[0];
    for (i = 0; i < fmt_count; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosen_format = formats[i];
            break;
        }
    }
    free(formats);
    logmsg("vkskeleton: surface info ready\n");

    vk_surface_format = chosen_format;
    if (create_swapchain() <= 0)
        return 0;
    logmsg("vkskeleton: swapchain ready\n");

    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    /* Command buffers are re-recorded every frame. */
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = chosen;
    r = p_vkCreateCommandPool(device, &cpci, NULL, &cmd_pool);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateCommandPool failed (%d)\n", (int)r);
        return 0;
    }
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = FRAMES_IN_FLIGHT;
    r = p_vkAllocateCommandBuffers(device, &cbai, cmd_buffers);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: AllocateCommandBuffers failed (%d)\n", (int)r);
        return 0;
    }

    semi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    {
        uint32_t k;
        for (k = 0; k < FRAMES_IN_FLIGHT; k++) {
            if (p_vkCreateSemaphore(device, &semi, NULL, &acquire_sems[k]) !=
                    VK_SUCCESS ||
                p_vkCreateFence(device, &fi, NULL, &frame_fences[k]) !=
                    VK_SUCCESS) {
                logmsg("vkskeleton: semaphore/fence failed\n");
                return 0;
            }
        }
        for (k = 0; k < swap_image_count; k++) {
            if (!render_sems[k] &&
                p_vkCreateSemaphore(device, &semi, NULL, &render_sems[k]) !=
                    VK_SUCCESS) {
                logmsg("vkskeleton: render semaphore failed\n");
                return 0;
            }
        }
    }
    logmsg("vkskeleton: sync ready\n");

    if (!create_graphics_resources())
        return 0;

    ready = 1;
    logmsg("vkskeleton: ready\n");
    return 1;
}

int init_vulkan_captured(void)
{
#ifdef VKSKELETON_LINUX
    vk_display_t dpy = NULL;
    vk_window_t win = None;
#endif

    if (ready || init_attempted)
        return ready;

#ifdef VKSKELETON_WINDOWS
    /* The engine's window is the one its current GL context draws to.  The
     * first glClear can come before the context is current: retry later
     * instead of latching init_attempted. */
    if (!vk_win) {
        HDC dc = wglGetCurrentDC();
        vk_win = dc ? WindowFromDC(dc) : NULL;
        if (!vk_win)
            return 0;
    }
    init_attempted = 1;
    return init_vulkan(NULL, vk_win);
#else
    init_attempted = 1;
    if (!choose_window(&dpy, &win))
        return 0;
    return init_vulkan(dpy, win);
#endif
}
