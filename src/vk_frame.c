/*
 * vk_frame.c - Frame recording, replay, vkx eye/HUD targets, mirror copies,
 * render thread and SDL_GL_SwapWindow presentation.
 */
#include "vk_internal.h"
#include "vk_profile.h"

uint32_t cur_frame;
uint32_t frame_slot_serial[FRAMES_IN_FLIGHT];
uint32_t frame_serial;
uint32_t completed_serial;
float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
int frame_active;
int frame_has_clear;

int render_thread_enabled;
pthread_t render_thread;
int render_thread_started;
pthread_mutex_t queue_mtx = PTHREAD_MUTEX_INITIALIZER;
fn_sdl_swap_window real_sdl_swap_window;

static pthread_mutex_t rt_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rt_job_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t rt_done_cv = PTHREAD_COND_INITIALIZER;
static int rt_job_pending, rt_busy;

static uint32_t current_image;
static int logged_first_draw;
static int logged_draw_sizes[16];
static int logged_draw_size_count;
static int logged_first_present;

/* Snapshot of a finished frame for the render side (begin_frame,
 * record_frame_vertices, end_frame_present): taken by the game thread at
 * swap time, consumed synchronously or by the render thread. */
static uint32_t rec_slot;
static frame_cmd_t *rec_cmds;
static uint32_t rec_cmd_count;
static frame_batch_t *rec_batches;
static float (*rec_mats)[MAT_FLOATS];

/* vkx eye views: the finished frame is replayed once per eye, side by side,
 * into eye_image (see vkx_eyes in vkx.h). */
static int rec_eye_count;
static VkExtent2D rec_eye_extent;
static vkx_eye_t rec_eyes[2];
static int rec_hud;               /* module wants the HUD separate */
static int rec_vm_valid;          /* vkx_viewmodel: move the viewmodel */
static float rec_vm[16];
static int rec_scope_valid;       /* vkx_scope: PiP magnified VR scope */
static vkx_scope_t rec_scope;
static float rec_persp_proj[16];  /* snapshot of last_persp_proj */
static uint32_t laser_batch = ~0u;/* game thread: batch index of VR laser */
static uint32_t rec_laser_batch = ~0u;
static int cur_eye = -1;          /* replay target: -1 swapchain, else eye */
static VkRect2D cur_rect;         /* replay target area */
static size_t rec_vertex_count;
static int rec_has_upload;
static float rec_clear_color[4];
static float rec_proj_tan[4];     /* snapshot for vkx_frame_end */

#define SCOPE_TEX_SIZE 640u

typedef struct {
    VkImage image, depth;
    VkDeviceMemory mem, depth_mem;
    VkImageView view, depth_view;
    VkFramebuffer fb;
    VkExtent2D extent;
} view_target_t;
static view_target_t eye_tg, hud_tg, scope_tg, *cur_tg;
static VkDescriptorSet scope_desc_set;
static VkRenderPass eye_pass;
static VkFormat eye_pass_format;

static void replay_cmds(VkCommandBuffer cb);

static int begin_frame(void)
{
    VkRenderPassBeginInfo rpbi = {0};
    VkClearValue clear_values[2] = {{0}, {0}};
    VkResult r;

    if (frame_active)
        return 1;
    if (!ready || swapchain_dead)
        return 0;

    {
        /* Resize detection: OUT_OF_DATE/SUBOPTIMAL set the flag; a cheap
         * periodic size check catches drivers that report neither. */
        static unsigned size_check;
        if (!swapchain_needs_rebuild && (++size_check % 30) == 0 &&
            window_size_changed())
            swapchain_needs_rebuild = 1;
    }
    if (swapchain_needs_rebuild && recreate_swapchain() <= 0)
        return 0;

    /* Reuse this slot only once the GPU has finished its previous frame. */
    p_vkWaitForFences(device, 1, &frame_fences[rec_slot], VK_TRUE, UINT64_MAX);
    if (frame_slot_serial[rec_slot] > completed_serial)
        completed_serial = frame_slot_serial[rec_slot];

    r = p_vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                acquire_sems[rec_slot], VK_NULL_HANDLE,
                                &current_image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        /* Resized between frames: rebuild now and retry once. */
        if (recreate_swapchain() <= 0)
            return 0;
        r = p_vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                    acquire_sems[rec_slot], VK_NULL_HANDLE,
                                    &current_image);
    }
    if (r == VK_SUBOPTIMAL_KHR) {
        swapchain_needs_rebuild = 1; /* image is usable; rebuild next frame */
    } else if (r != VK_SUCCESS) {
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
            swapchain_needs_rebuild = 1;
        else
            logf_msg("vkskeleton: AcquireNextImageKHR failed (%d)\n", (int)r);
        return 0;
    }

    p_vkResetFences(device, 1, &frame_fences[rec_slot]);
    p_vkBeginCommandBuffer(cmd_buffers[rec_slot],
                           &(VkCommandBufferBeginInfo){
                               .sType =
                                   VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                               .flags =
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                           });

    clear_values[0].color.float32[0] = rec_clear_color[0];
    clear_values[0].color.float32[1] = rec_clear_color[1];
    clear_values[0].color.float32[2] = rec_clear_color[2];
    clear_values[0].color.float32[3] = rec_clear_color[3];
    clear_values[1].depthStencil.depth = 1.0f;
    clear_values[1].depthStencil.stencil = 0;
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = render_pass;
    rpbi.framebuffer = framebuffers[current_image];
    rpbi.renderArea.offset.x = 0;
    rpbi.renderArea.offset.y = 0;
    rpbi.renderArea.extent = swap_extent;
    rpbi.clearValueCount = 2;
    rpbi.pClearValues = clear_values;
    p_vkCmdBeginRenderPass(cmd_buffers[rec_slot], &rpbi,
                           VK_SUBPASS_CONTENTS_INLINE);
    {
        VkViewport vp = {0};
        VkRect2D sc = {{0, 0}, {0, 0}};
        vp.width = (float)swap_extent.width;
        vp.height = (float)swap_extent.height;
        vp.maxDepth = 1.0f;
        sc.extent = swap_extent;
        p_vkCmdSetViewport(cmd_buffers[rec_slot], 0, 1, &vp);
        p_vkCmdSetScissor(cmd_buffers[rec_slot], 0, 1, &sc);
    }
    frame_active = 1;
    return 1;
}

static int target_alloc(view_target_t *t, VkFormat fmt, VkImageUsageFlags usage,
                        VkImageAspectFlags aspect, VkImage *img,
                        VkDeviceMemory *mem, VkImageView *view)
{
    VkImageCreateInfo ci = {0};
    VkImageViewCreateInfo vi = {0};
    VkMemoryAllocateInfo ai = {0};
    VkMemoryRequirements req;

    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent.width = t->extent.width;
    ci.extent.height = t->extent.height;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (p_vkCreateImage(device, &ci, NULL, img) != VK_SUCCESS)
        return 0;
    p_vkGetImageMemoryRequirements(device, *img, &req);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memory_type(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u ||
        p_vkAllocateMemory(device, &ai, NULL, mem) != VK_SUCCESS ||
        p_vkBindImageMemory(device, *img, *mem, 0) != VK_SUCCESS)
        return 0;
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = *img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    return p_vkCreateImageView(device, &vi, NULL, view) == VK_SUCCESS;
}

static void target_destroy(view_target_t *t)
{
    if (t->fb) p_vkDestroyFramebuffer(device, t->fb, NULL);
    if (t->view) p_vkDestroyImageView(device, t->view, NULL);
    if (t->depth_view) p_vkDestroyImageView(device, t->depth_view, NULL);
    if (t->image) p_vkDestroyImage(device, t->image, NULL);
    if (t->depth) p_vkDestroyImage(device, t->depth, NULL);
    if (t->mem) p_vkFreeMemory(device, t->mem, NULL);
    if (t->depth_mem) p_vkFreeMemory(device, t->depth_mem, NULL);
    memset(t, 0, sizeof(*t));
}

/* (Re)create target `t` at `want`; called on the recording thread. */
static int target_resources(view_target_t *t, VkExtent2D want)
{
    VkAttachmentDescription att[2];
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0};
    VkRenderPassCreateInfo rpci = {0};
    VkFramebufferCreateInfo fci = {0};
    VkImageView views[2];

    if (t->fb && t->extent.width == want.width &&
        t->extent.height == want.height && eye_pass_format == swap_format)
        return 1;
    pthread_mutex_lock(&queue_mtx);
    p_vkDeviceWaitIdle(device);
    pthread_mutex_unlock(&queue_mtx);
    target_destroy(t);
    if (eye_pass && eye_pass_format != swap_format) {
        /* shortcut: the other target keeps a framebuffer of the old pass
         * until its own size check recreates it; formats rarely change */
        target_destroy(t == &eye_tg ? &hud_tg : &eye_tg);
        target_destroy(&scope_tg);
        p_vkDestroyRenderPass(device, eye_pass, NULL);
        eye_pass = VK_NULL_HANDLE;
    }
    if (!eye_pass) {
        memset(att, 0, sizeof(att));
        att[0].format = swap_format;
        att[0].samples = VK_SAMPLE_COUNT_1_BIT;
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[0].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        att[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        att[1] = att[0];
        att[1].format = VK_DEPTH_FORMAT;
        att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &cref;
        sub.pDepthStencilAttachment = &dref;
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 2;
        rpci.pAttachments = att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        if (p_vkCreateRenderPass(device, &rpci, NULL, &eye_pass) != VK_SUCCESS)
            return 0;
        eye_pass_format = swap_format;
    }
    t->extent = want;
    if (!target_alloc(t, swap_format,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, &t->image, &t->mem, &t->view) ||
        !target_alloc(t, VK_DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                      &t->depth, &t->depth_mem, &t->depth_view)) {
        logmsg("vkskeleton: view target allocation failed\n");
        target_destroy(t);
        return 0;
    }
    views[0] = t->view;
    views[1] = t->depth_view;
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = eye_pass;
    fci.attachmentCount = 2;
    fci.pAttachments = views;
    fci.width = want.width;
    fci.height = want.height;
    fci.layers = 1;
    if (p_vkCreateFramebuffer(device, &fci, NULL, &t->fb) != VK_SUCCESS) {
        target_destroy(t);
        return 0;
    }
    logf_msg("vkskeleton: %s target %ux%u\n", t == &hud_tg ? "HUD" : "eye",
             want.width, want.height);
    return 1;
}

/* Allocate/recreate the PiP scope render target (sampled in the eye pass). */
static int scope_target_resources(VkExtent2D want)
{
    VkFramebufferCreateInfo fci = {0};
    VkImageView views[2];
    VkDescriptorImageInfo dii = {0};
    VkWriteDescriptorSet wds = {0};

    if (!eye_pass || !scope_pipeline)
        return 0;
    if (scope_tg.fb && scope_tg.extent.width == want.width &&
        scope_tg.extent.height == want.height &&
        eye_pass_format == swap_format && scope_desc_set)
        return 1;
    pthread_mutex_lock(&queue_mtx);
    p_vkDeviceWaitIdle(device);
    pthread_mutex_unlock(&queue_mtx);
    target_destroy(&scope_tg);
    scope_tg.extent = want;
    if (!target_alloc(&scope_tg, swap_format,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, &scope_tg.image,
                      &scope_tg.mem, &scope_tg.view) ||
        !target_alloc(&scope_tg, VK_DEPTH_FORMAT,
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                      &scope_tg.depth, &scope_tg.depth_mem,
                      &scope_tg.depth_view)) {
        logmsg("vkskeleton: scope target allocation failed\n");
        target_destroy(&scope_tg);
        return 0;
    }
    views[0] = scope_tg.view;
    views[1] = scope_tg.depth_view;
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = eye_pass;
    fci.attachmentCount = 2;
    fci.pAttachments = views;
    fci.width = want.width;
    fci.height = want.height;
    fci.layers = 1;
    if (p_vkCreateFramebuffer(device, &fci, NULL, &scope_tg.fb) != VK_SUCCESS) {
        target_destroy(&scope_tg);
        return 0;
    }
    if (!scope_desc_set) {
        VkDescriptorSetAllocateInfo dsai = {0};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descriptor_pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &descriptor_layout;
        if (p_vkAllocateDescriptorSets(device, &dsai, &scope_desc_set) !=
            VK_SUCCESS) {
            scope_desc_set = VK_NULL_HANDLE;
            return 0;
        }
    }
    dii.sampler = sampler_linear_clamp;
    dii.imageView = scope_tg.view;
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds.dstSet = scope_desc_set;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &dii;
    p_vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);
    logf_msg("vkskeleton: scope target %ux%u\n", want.width, want.height);
    return 1;
}

/* Begin (or resume after a mirror copy) the pass on cur_tg / cur_rect. */
static void eye_begin(VkCommandBuffer cb, int clear)
{
    VkRenderPassBeginInfo rpbi = {0};
    VkViewport vp = {0};
    VkDeviceSize offset = (VkDeviceSize)rec_slot * FRAME_VERTEX_BYTES;

    image_barrier(cb, cur_tg->image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    image_barrier(cb, cur_tg->depth,
                  VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = eye_pass;
    rpbi.framebuffer = cur_tg->fb;
    rpbi.renderArea = cur_rect;
    p_vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vp.x = (float)cur_rect.offset.x;
    vp.y = (float)cur_rect.offset.y;
    vp.width = (float)cur_rect.extent.width;
    vp.height = (float)cur_rect.extent.height;
    vp.maxDepth = 1.0f;
    p_vkCmdSetViewport(cb, 0, 1, &vp);
    p_vkCmdSetScissor(cb, 0, 1, &cur_rect);
    p_vkCmdBindVertexBuffers(cb, 0, 1, &vertex_buffer, &offset);
    p_vkCmdBindIndexBuffer(cb, index_buffer,
                           (VkDeviceSize)rec_slot * FRAME_INDEX_BYTES,
                           VK_INDEX_TYPE_UINT32);
    if (clear) { /* what render_pass's CLEAR load does for the swapchain */
        VkClearAttachment ca[2];
        VkClearRect rect = {{{0, 0}, {0, 0}}, 0, 1};
        memset(ca, 0, sizeof(ca));
        ca[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        if (cur_eye != VIEW_HUD) /* HUD: transparent */
            memcpy(ca[0].clearValue.color.float32, rec_clear_color,
                   sizeof(rec_clear_color));
        ca[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        ca[1].clearValue.depthStencil.depth = 1.0f;
        rect.rect = cur_rect;
        p_vkCmdClearAttachments(cb, 2, ca, 1, &rect);
    }
}

/* Is draw matrix `mi` a perspective (3D) one? */
static int mat_is_3d(uint32_t mi) { return rec_mats[mi][20 + 11] < -0.5f; }

/* Push constants of draw matrix `mi` for the current replay target. */
static const float *replay_mat(uint32_t mi, float *out)
{
    const float *s = rec_mats[mi];
    const vkx_eye_t *e;
    mat4 p, t, mv, ev;
    float l, r, d, u;

    if (cur_eye < 0 || cur_eye == VIEW_HUD || !mat_is_3d(mi))
        return s;
    if (cur_eye == VIEW_SCOPE) {
        float th = rec_scope.tan_half;
        if (th < 0.03f) th = 0.03f;
        if (th > 0.80f) th = 0.80f;
        memset(&p, 0, sizeof(p));
        p.m[0] = 1.0f / th;
        p.m[5] = 1.0f / th;
        p.m[10] = s[20 + 10]; /* the game's near/far mapping */
        p.m[11] = -1.0f;
        p.m[14] = s[20 + 14];
        memcpy(mv.m, s + 36, sizeof(mv.m));
        memcpy(ev.m, rec_scope.view, sizeof(ev.m));
        mat_mul(&t, &ev, &mv);
        mat_mul(&t, &p, &t);
        fix_clip(t.m, s[52], s[53], out);
        memcpy(out + 16, s + 16, 4 * sizeof(float));
        return out;
    }
    e = &rec_eyes[cur_eye];
    l = e->tan[0]; r = e->tan[1]; d = e->tan[2]; u = e->tan[3];
    memset(&p, 0, sizeof(p));
    p.m[0] = 2.0f / (r - l);
    p.m[5] = 2.0f / (u - d);
    p.m[8] = (r + l) / (r - l);
    p.m[9] = (u + d) / (u - d);
    p.m[10] = s[20 + 10]; /* the game's near/far mapping */
    p.m[11] = -1.0f;
    p.m[14] = s[20 + 14];
    memcpy(mv.m, s + 36, sizeof(mv.m));
    memcpy(ev.m, e->eye, sizeof(ev.m));
    /* viewmodel: drawn with a compressed glDepthRange (GoldSrc: 0..0.3) */
    if (rec_vm_valid && s[52] < 0.45f) {
        static int logged;
        mat4 vm;
        memcpy(vm.m, rec_vm, sizeof(vm.m));
        mat_mul(&mv, &vm, &mv);
        if (!logged) {
            logged = 1;
            logmsg("vkskeleton: vkx viewmodel draws found\n");
        }
    }
    mat_mul(&t, &ev, &mv);
    mat_mul(&t, &p, &t);
    fix_clip(t.m, s[52], s[53], out);
    memcpy(out + 16, s + 16, 4 * sizeof(float));
    return out;
}

/* Start replaying into target t (previous contents discarded). */
static void target_start(VkCommandBuffer cb, view_target_t *t)
{
    image_barrier(cb, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  0, 0, VK_PIPELINE_STAGE_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    image_barrier(cb, t->depth,
                  VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0,
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    cur_tg = t;
}

/* Composite the magnified PiP scope lens disc into eye `eye_idx`. */
static void draw_scope_lens(VkCommandBuffer cb, int eye_idx)
{
    const vkx_eye_t *e = &rec_eyes[eye_idx];
    float l = e->tan[0], r = e->tan[1], d = e->tan[2], u = e->tan[3];
    mat4 p, ev, md, t;
    struct {
        float mvp[16];
        float params0[4];
        float params1[4];
    } pc;
    float back[3], eye_head[3], v[3], d_back, off_x, off_y, px, py;
    int k;

    if (!scope_pipeline || !scope_desc_set || rec_persp_proj[11] > -0.5f)
        return;

    /* Scope ocular back axis (+Z_hand pointing from lens toward shooter's eye) */
    back[0] = rec_scope.right[1] * rec_scope.up[2] -
              rec_scope.right[2] * rec_scope.up[1];
    back[1] = rec_scope.right[2] * rec_scope.up[0] -
              rec_scope.right[0] * rec_scope.up[2];
    back[2] = rec_scope.right[0] * rec_scope.up[1] -
              rec_scope.right[1] * rec_scope.up[0];

    /* Local disc [-1,1]^2 -> head eye space */
    memset(&md, 0, sizeof(md));
    for (k = 0; k < 3; k++) {
        md.m[0 + k] = rec_scope.right[k] * rec_scope.radius;
        md.m[4 + k] = rec_scope.up[k] * rec_scope.radius;
        md.m[8 + k] = back[k];
        md.m[12 + k] = rec_scope.center[k];
    }
    md.m[15] = 1.0f;

    /* Eye projection using the game's near/far + viewmodel depth range [0, 0.3] */
    memset(&p, 0, sizeof(p));
    p.m[0] = 2.0f / (r - l);
    p.m[5] = 2.0f / (u - d);
    p.m[8] = (r + l) / (r - l);
    p.m[9] = (u + d) / (u - d);
    p.m[10] = rec_persp_proj[10];
    p.m[11] = -1.0f;
    p.m[14] = rec_persp_proj[14];
    memcpy(ev.m, e->eye, sizeof(ev.m));
    mat_mul(&t, &ev, &md);
    mat_mul(&t, &p, &t);
    fix_clip(t.m, 0.15f, 0.15f, pc.mvp);

    /* Per-eye parallax: eye pupil position in head eye space = -R * t_eye */
    for (k = 0; k < 3; k++) {
        eye_head[k] = -(e->eye[k * 4 + 0] * e->eye[12] +
                        e->eye[k * 4 + 1] * e->eye[13] +
                        e->eye[k * 4 + 2] * e->eye[14]);
        v[k] = eye_head[k] - rec_scope.center[k];
    }
    d_back = v[0] * back[0] + v[1] * back[1] + v[2] * back[2];
    off_x = v[0] * rec_scope.right[0] + v[1] * rec_scope.right[1] +
            v[2] * rec_scope.right[2];
    off_y = v[0] * rec_scope.up[0] + v[1] * rec_scope.up[1] +
            v[2] * rec_scope.up[2];
    if (d_back <= 0.1f) {
        px = 3.0f;
        py = 3.0f;
    } else {
        float sc = rec_scope.radius * 2.5f + d_back * 0.28f;
        px = off_x / sc;
        py = off_y / sc;
    }

    pc.params0[0] = px;
    pc.params0[1] = py;
    pc.params0[2] = rec_scope.reticle;
    pc.params0[3] = rec_scope.zoomed;
    pc.params1[0] = 0.10f;  /* convex lens barrel distortion */
    pc.params1[1] = 0.008f; /* subtle chromatic aberration at rim */
    pc.params1[2] = 0.96f;  /* off-axis scope shadow strength */
    pc.params1[3] = 0.95f;  /* illuminated reticle glow */

    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, scope_pipeline);
    p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              scope_pipeline_layout, 0, 1, &scope_desc_set, 0,
                              NULL);
    p_vkCmdPushConstants(cb, scope_pipeline_layout,
                         VK_SHADER_STAGE_VERTEX_BIT |
                             VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof(pc), &pc);
    p_vkCmdDraw(cb, 6, 1, 0, 0);
}

/* Replay the frame per eye (and the HUD); returns 1 if the eye target
 * holds the eyes, *hud set if the HUD target holds the HUD. */
static int record_eyes(VkCommandBuffer cb, int *hud)
{
    VkExtent2D want;
    int e, scope_ready = 0;

    *hud = 0;
    if (!rec_eye_count || !rec_cmd_count || !vertex_map)
        return 0;
    want.width = rec_eye_extent.width * (uint32_t)rec_eye_count;
    want.height = rec_eye_extent.height;
    if (!target_resources(&eye_tg, want))
        return 0;
    if (rec_scope_valid) {
        VkExtent2D sw = {SCOPE_TEX_SIZE, SCOPE_TEX_SIZE};
        if (scope_target_resources(sw)) {
            target_start(cb, &scope_tg);
            cur_eye = VIEW_SCOPE;
            cur_rect.offset.x = cur_rect.offset.y = 0;
            cur_rect.extent = sw;
            eye_begin(cb, 1);
            replay_cmds(cb);
            p_vkCmdEndRenderPass(cb);
            image_barrier(cb, scope_tg.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            scope_ready = 1;
        }
    }
    target_start(cb, &eye_tg);
    for (e = 0; e < rec_eye_count; e++) {
        cur_eye = e;
        cur_rect.offset.x = (int32_t)(rec_eye_extent.width * (uint32_t)e);
        cur_rect.offset.y = 0;
        cur_rect.extent = rec_eye_extent;
        eye_begin(cb, 1);
        replay_cmds(cb);
        if (scope_ready)
            draw_scope_lens(cb, e);
        p_vkCmdEndRenderPass(cb);
    }
    if (rec_hud && target_resources(&hud_tg, swap_extent)) {
        target_start(cb, &hud_tg);
        cur_eye = VIEW_HUD;
        cur_rect.offset.x = cur_rect.offset.y = 0;
        cur_rect.extent = swap_extent;
        eye_begin(cb, 1);
        replay_cmds(cb);
        p_vkCmdEndRenderPass(cb);
        *hud = 1;
    }
    cur_eye = -1;
    return 1;
}

/* glCopyTexSubImage2D: end the render pass, blit the swapchain image into
 * the texture, resume in a LOAD render pass.  GL framebuffer rows run
 * bottom-up while the Vulkan image is top-down; textures keep GL row order,
 * so the source rectangle is flipped vertically in the blit. */
static void record_framebuffer_copy(VkCommandBuffer cb, const frame_cmd_t *c)
{
    vk_texture_t *tex = &vk_textures[c->a];
    int32_t W = (int32_t)swap_extent.width, H = (int32_t)swap_extent.height;
    int32_t w = c->w, h = c->h;
    VkImageBlit blit = {0};
    VkRenderPassBeginInfo rpbi = {0};
    VkViewport vp = {0};
    VkRect2D sc = {{0, 0}, {0, 0}};
    /* source: the swapchain, or the current eye area (scaled from GL
     * window coordinates); an eye image is already TRANSFER_SRC */
    int eye = cur_eye >= 0;
    VkImage src = eye ? cur_tg->image : swap_images[current_image];
    VkImageLayout sl = eye ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                           : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    float fx = (float)cur_rect.extent.width / (float)W;
    float fy = (float)cur_rect.extent.height / (float)H;
    int32_t ox = cur_rect.offset.x, oy = cur_rect.offset.y;

    p_vkCmdEndRenderPass(cb);

    if (c->sx < 0 || c->sy < 0 || c->dx < 0 || c->dy < 0)
        w = h = 0;
    if (c->sx + w > W) w = W - c->sx;
    if (c->sy + h > H) h = H - c->sy;
    if (tex->image && c->dx + w > (int32_t)tex->width) w = (int32_t)tex->width - c->dx;
    if (tex->image && c->dy + h > (int32_t)tex->height) h = (int32_t)tex->height - c->dy;

    if (tex->image && w > 0 && h > 0) {
        image_barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, sl,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT);
        image_barrier(cb, tex->image, VK_IMAGE_ASPECT_COLOR_BIT,
                      tex->valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT);
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[0].x = ox + (int32_t)((float)c->sx * fx);
        blit.srcOffsets[0].y = oy + (int32_t)((float)(H - c->sy) * fy); /* GL bottom row */
        blit.srcOffsets[0].z = 0;
        blit.srcOffsets[1].x = ox + (int32_t)((float)(c->sx + w) * fx);
        blit.srcOffsets[1].y = oy + (int32_t)((float)(H - c->sy - h) * fy); /* GL top row */
        blit.srcOffsets[1].z = 1;
        blit.dstSubresource = blit.srcSubresource;
        blit.dstOffsets[0].x = c->dx;
        blit.dstOffsets[0].y = c->dy;
        blit.dstOffsets[1].x = c->dx + w;
        blit.dstOffsets[1].y = c->dy + h;
        blit.dstOffsets[1].z = 1;
        p_vkCmdBlitImage(cb, src,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tex->image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                         VK_FILTER_NEAREST);
        image_barrier(cb, tex->image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        image_barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl,
                      VK_ACCESS_TRANSFER_READ_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        tex->valid = 1;
        tex->last_used_serial = frame_serial + 1;
    }
    if (eye) {
        eye_begin(cb, 0);
        return;
    }
    if (!(tex->image && w > 0 && h > 0)) {
        /* nothing copied: still make the colour writes visible to the
         * next (LOAD) pass, layout unchanged */
        image_barrier(cb, swap_images[current_image], VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    /* depth/stencil written by the first pass is read by the next one */
    image_barrier(cb, depth_image,
                  VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);

    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = render_pass_load;
    rpbi.framebuffer = framebuffers[current_image];
    rpbi.renderArea.extent = swap_extent;
    p_vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vp.width = (float)swap_extent.width;
    vp.height = (float)swap_extent.height;
    vp.maxDepth = 1.0f;
    sc.extent = swap_extent;
    p_vkCmdSetViewport(cb, 0, 1, &vp);
    p_vkCmdSetScissor(cb, 0, 1, &sc);
}

static void record_frame_vertices(void)
{
    VkDeviceSize offset = 0;
    int k;

    if (!frame_active || !rec_cmd_count || !vertex_map)
        return;
    offset = (VkDeviceSize)rec_slot * FRAME_VERTEX_BYTES;

    if (!logged_first_draw) {
        logged_first_draw = 1;
        logf_msg("vkskeleton: first Vulkan draw (%u vertices)\n",
                 (unsigned)rec_vertex_count);
    }
    for (k = 0; k < logged_draw_size_count; k++) {
        if (logged_draw_sizes[k] == (int)rec_vertex_count)
            break;
    }
    if (k == logged_draw_size_count && logged_draw_size_count < 16) {
        logged_draw_sizes[logged_draw_size_count++] = (int)rec_vertex_count;
        logf_msg("vkskeleton: Vulkan draw size %u vertices\n",
                 (unsigned)rec_vertex_count);
    }

    p_vkCmdBindVertexBuffers(cmd_buffers[rec_slot], 0, 1, &vertex_buffer,
                             &offset);
    p_vkCmdBindIndexBuffer(cmd_buffers[rec_slot], index_buffer,
                           (VkDeviceSize)rec_slot * FRAME_INDEX_BYTES,
                           VK_INDEX_TYPE_UINT32);
    cur_eye = -1;
    cur_rect.offset.x = cur_rect.offset.y = 0;
    cur_rect.extent = swap_extent;
    replay_cmds(cmd_buffers[rec_slot]);
}

/* Record the frame's command list into the current target (cur_eye). */
static void replay_cmds(VkCommandBuffer cb)
{
    VkDeviceSize offset = (VkDeviceSize)rec_slot * FRAME_VERTEX_BYTES;
    VkPipeline pipe;
    uint32_t slot;
    float eye_pc[20];
    uint32_t last_mat = ~0u;
    uint32_t ci;
    int skin_bound = 0; /* skin_vb/ib bound instead of the frame's */
    VkPipeline last_pipe = VK_NULL_HANDLE;
    VkDescriptorSet last_set0 = VK_NULL_HANDLE, last_set1 = VK_NULL_HANDLE;

    for (ci = 0; ci < rec_cmd_count; ci++) {
        const frame_cmd_t *c = &rec_cmds[ci];

        if (c->type == FCMD_CLEAR) {
            VkClearAttachment ca[2];
            VkClearRect rect = {{{0, 0}, {0, 0}}, 0, 1};
            uint32_t n = 0;
            memset(ca, 0, sizeof(ca));
            rect.rect = cur_rect;
            if ((c->mask & GL_COLOR_BUFFER_BIT) && cur_eye != VIEW_HUD) {
                ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca[n].colorAttachment = 0;
                memcpy(ca[n].clearValue.color.float32, c->color,
                       sizeof(c->color));
                n++;
            }
            if (c->mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
                if (c->mask & GL_DEPTH_BUFFER_BIT)
                    ca[n].aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (c->mask & GL_STENCIL_BUFFER_BIT)
                    ca[n].aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                ca[n].clearValue.depthStencil.depth = 1.0f;
                ca[n].clearValue.depthStencil.stencil = 0;
                n++;
            }
            if (n)
                p_vkCmdClearAttachments(cb, n, ca, 1, &rect);
            continue;
        }
        if (c->type == FCMD_COPY) {
            if (cur_eye == VIEW_HUD || cur_eye == VIEW_SCOPE)
                continue; /* mirrors are 3D eye views only */
            record_framebuffer_copy(cb, c);
            /* new render pass: rebind everything */
            p_vkCmdBindVertexBuffers(cb, 0, 1, &vertex_buffer, &offset);
            p_vkCmdBindIndexBuffer(cb, index_buffer,
                                   (VkDeviceSize)rec_slot * FRAME_INDEX_BYTES,
                                   VK_INDEX_TYPE_UINT32);
            last_mat = ~0u;
            skin_bound = 0;
            last_pipe = VK_NULL_HANDLE;
            last_set0 = last_set1 = VK_NULL_HANDLE;
            continue;
        }
        {
            const frame_batch_t *b = &rec_batches[c->a];
            VkDescriptorSet sets[2];
            uint32_t slot2 = b->tex2;
            uint32_t pkey = b->pkey;

            /* PiP scope pass: 3D world only (skip HUD, viewmodel, VR laser) */
            if (cur_eye == VIEW_SCOPE) {
                if (!mat_is_3d(b->mat) || rec_mats[b->mat][52] < 0.45f ||
                    c->a == rec_laser_batch)
                    continue;
            } else if (rec_hud && cur_eye >= 0 &&
                       mat_is_3d(b->mat) != (cur_eye != VIEW_HUD)) {
                /* separate HUD: 2D only in the HUD target, 3D only in eyes */
                continue;
            }
            if (cur_eye == VIEW_HUD)
                pkey |= PKEY_HUD_ALPHA;

            if (b->mat != last_mat) {
                p_vkCmdPushConstants(cb, pipeline_layout,
                                     VK_SHADER_STAGE_VERTEX_BIT, 0, 80,
                                     replay_mat(b->mat, eye_pc));
                last_mat = b->mat;
            }
            slot = b->tex;
            /* A texture deleted earlier this frame keeps its descriptor
             * set but its image view is gone: never bind it. */
            if (slot >= (uint32_t)vk_texture_count ||
                !vk_textures[slot].desc_set || !vk_textures[slot].view)
                slot = 0;
            if (slot2 >= (uint32_t)vk_texture_count ||
                !vk_textures[slot2].desc_set || !vk_textures[slot2].view)
                slot2 = 0;
            sets[0] = vk_textures[slot].desc_set;
            sets[1] = vk_textures[slot2].desc_set;
            vk_textures[slot].last_used_serial = frame_serial + 1;
            vk_textures[slot2].last_used_serial = frame_serial + 1;
            pipe = get_pipeline(pkey);
            if (!pipe)
                continue;
            if (pipe != last_pipe) {
                p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                last_pipe = pipe;
            }
            if (b->pkey & PKEY_STENCIL_TEST)
                p_vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
                                           b->sref & 0xffu);
            if (b->pkey & PKEY_DEPTH_BIAS)
                p_vkCmdSetDepthBias(cb, b->bias_c, 0.0f, b->bias_s);
            if (sets[0] != last_set0 || sets[1] != last_set1) {
                p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          pipeline_layout, 0, 2, sets, 0, NULL);
                last_set0 = sets[0];
                last_set1 = sets[1];
            }
            if (b->pkey & PKEY_SKIN) {
                uint32_t dyn[2];
                if (!skin_bound) {
                    VkDeviceSize z = 0;
                    p_vkCmdBindVertexBuffers(cb, 0, 1, &skin_vb, &z);
                    p_vkCmdBindIndexBuffer(cb, skin_ib, 0,
                                           VK_INDEX_TYPE_UINT32);
                    skin_bound = 1;
                }
                dyn[0] = b->skin_ubo;
                dyn[1] = rec_slot * SKIN_UBO_SLOT_BYTES; /* light table */
                p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          pipeline_layout, 2, 1, &skin_set,
                                          2, dyn);
            } else if (skin_bound) {
                p_vkCmdBindVertexBuffers(cb, 0, 1, &vertex_buffer, &offset);
                p_vkCmdBindIndexBuffer(cb, index_buffer,
                                       (VkDeviceSize)rec_slot *
                                           FRAME_INDEX_BYTES,
                                       VK_INDEX_TYPE_UINT32);
                skin_bound = 0;
            }
            p_vkCmdDrawIndexed(cb, b->count, 1, b->first, 0, 0);
        }
    }
    if (skin_bound) {
        p_vkCmdBindVertexBuffers(cb, 0, 1, &vertex_buffer, &offset);
        p_vkCmdBindIndexBuffer(cb, index_buffer,
                               (VkDeviceSize)rec_slot * FRAME_INDEX_BYTES,
                               VK_INDEX_TYPE_UINT32);
    }
}

static int end_frame_present(void)
{
    VkSubmitInfo si = {0};
    VkPresentInfoKHR pi = {0};
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkResult r;

    if (!frame_active)
        return 0;

    p_vkCmdEndRenderPass(cmd_buffers[rec_slot]);
    {
        int hud, eyes = record_eyes(cmd_buffers[rec_slot], &hud);
        if (vkx_frame_end && swap_can_copy)
            vkx_frame_end(cmd_buffers[rec_slot], swap_images[current_image],
                          swap_format, swap_extent, frame_fences[rec_slot],
                          rec_proj_tan, eyes ? eye_tg.image : VK_NULL_HANDLE,
                          eye_tg.extent, hud ? hud_tg.image : VK_NULL_HANDLE);
    }
    p_vkEndCommandBuffer(cmd_buffers[rec_slot]);

    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquire_sems[rec_slot];
    si.pWaitDstStageMask = &wait_stage;
    {
        static VkCommandBuffer cbs[2];
        uint32_t n = 0;
        if (rec_has_upload) /* ended by the game thread at snapshot time */
            cbs[n++] = upload_cmds[rec_slot];
        cbs[n++] = cmd_buffers[rec_slot];
        si.commandBufferCount = n;
        si.pCommandBuffers = cbs;
    }
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &render_sems[current_image];
    pthread_mutex_lock(&queue_mtx);
    r = p_vkQueueSubmit(queue, 1, &si, frame_fences[rec_slot]);
    pthread_mutex_unlock(&queue_mtx);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: QueueSubmit failed (%d)\n", (int)r);
        frame_active = 0;
        return 0;
    }
    frame_slot_serial[rec_slot] = ++frame_serial;
    /* No wait here: the next begin_frame waits only for the slot it reuses. */

    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &render_sems[current_image];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &current_image;
    pthread_mutex_lock(&queue_mtx);
    r = p_vkQueuePresentKHR(queue, &pi);
    pthread_mutex_unlock(&queue_mtx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
        swapchain_needs_rebuild = 1;
    else if (r != VK_SUCCESS)
        logf_msg("vkskeleton: QueuePresentKHR failed (%d)\n", (int)r);
    else if (!logged_first_present) {
        logged_first_present = 1;
        logmsg("vkskeleton: first Vulkan present\n");
    }

    frame_active = 0;
    return 1;
}

/* Render side of one frame: everything comes from the rec_* snapshot. */
static int run_render_job(void)
{
    if (begin_frame()) {
        record_frame_vertices();
        if (end_frame_present())
            return 1;
    }
    /* not presented: still execute the slot's texture uploads */
    if (rec_has_upload) {
        VkSubmitInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &upload_cmds[rec_slot];
        pthread_mutex_lock(&queue_mtx);
        p_vkResetFences(device, 1, &upload_fence);
        if (p_vkQueueSubmit(queue, 1, &si, upload_fence) == VK_SUCCESS)
            p_vkWaitForFences(device, 1, &upload_fence, VK_TRUE, UINT64_MAX);
        pthread_mutex_unlock(&queue_mtx);
    }
    return 0;
}

static void *render_thread_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&rt_mtx);
    for (;;) {
        while (!rt_job_pending)
            pthread_cond_wait(&rt_job_cv, &rt_mtx);
        rt_job_pending = 0;
        rt_busy = 1;
        pthread_mutex_unlock(&rt_mtx);
        run_render_job();
        pthread_mutex_lock(&rt_mtx);
        rt_busy = 0;
        pthread_cond_broadcast(&rt_done_cv);
    }
    return NULL;
}

void render_thread_wait_idle(void)
{
    if (!render_thread_started)
        return;
    pthread_mutex_lock(&rt_mtx);
    while (rt_job_pending || rt_busy)
        pthread_cond_wait(&rt_done_cv, &rt_mtx);
    pthread_mutex_unlock(&rt_mtx);
}

/* vkx_laser: a thin additive beam (two crossed quads, fading out) from the
 * module's ray in the game's eye space, depth-tested so walls hide it. */
static void append_laser(void)
{
    const float len = 800.0f, w = 0.35f; /* game units */
    float from[3], dir[3], n1[3], n2[3], o[MAT_FLOATS], l;
    frame_batch_t *b;
    vk_vertex_t *v;
    uint32_t *ix, base, i;
    int q, k;

    if (!vkx_laser || !frame_slot_ready || last_persp_proj[11] > -0.5f ||
        frame_vertex_count + 8 > FRAME_MAX_VERTICES ||
        frame_index_count + 12 > FRAME_MAX_INDICES ||
        frame_batch_count >= MAX_FRAME_BATCHES ||
        frame_cmd_count >= MAX_FRAME_CMDS || frame_mat_count >= MAX_FRAME_MATS ||
        !vkx_laser(from, dir))
        return;
    l = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (l < 1e-6f)
        return;
    for (k = 0; k < 3; k++)
        dir[k] /= l;
    /* two axes perpendicular to the beam */
    if (fabsf(dir[1]) < 0.9f) { /* n1 = dir x up */
        n1[0] = -dir[2]; n1[1] = 0; n1[2] = dir[0];
    } else {                    /* n1 = dir x right */
        n1[0] = 0; n1[1] = dir[2]; n1[2] = -dir[1];
    }
    l = sqrtf(n1[0] * n1[0] + n1[1] * n1[1] + n1[2] * n1[2]);
    for (k = 0; k < 3; k++)
        n1[k] /= l;
    n2[0] = dir[1] * n1[2] - dir[2] * n1[1];
    n2[1] = dir[2] * n1[0] - dir[0] * n1[2];
    n2[2] = dir[0] * n1[1] - dir[1] * n1[0];

    /* matrix: the game's projection, identity modelview (eye space) */
    memset(o, 0, sizeof(o));
    fix_clip(last_persp_proj, 0.5f, 0.5f, o);
    o[19] = 1.0f; /* no clip plane */
    memcpy(o + 20, last_persp_proj, sizeof(last_persp_proj));
    o[36] = o[41] = o[46] = o[51] = 1.0f;
    o[52] = o[53] = 0.5f;
    memcpy(frame_mats[frame_mat_count], o, sizeof(o));

    base = (uint32_t)frame_vertex_count;
    v = &frame_vertices[frame_vertex_count];
    for (q = 0; q < 2; q++) {
        const float *n = q ? n2 : n1;
        for (i = 0; i < 4; i++) {
            float side = (i & 1) ? w : -w, t = (i & 2) ? len : 0.0f;
            vk_vertex_t *p = &v[q * 4 + i];
            memset(p, 0, sizeof(*p));
            p->x = from[0] + dir[0] * t + n[0] * side;
            p->y = from[1] + dir[1] * t + n[1] * side;
            p->z = from[2] + dir[2] * t + n[2] * side;
            p->r = 1.0f; p->g = 0.12f; p->b = 0.08f;
            p->a = (i & 2) ? 0.0f : 0.9f; /* fades along the beam */
            p->alpha_ref = -1.0f;
        }
    }
    ix = &frame_indices[frame_index_count];
    for (q = 0; q < 2; q++) {
        uint32_t s0 = base + (uint32_t)q * 4;
        ix[q * 6 + 0] = s0; ix[q * 6 + 1] = s0 + 1; ix[q * 6 + 2] = s0 + 3;
        ix[q * 6 + 3] = s0; ix[q * 6 + 4] = s0 + 3; ix[q * 6 + 5] = s0 + 2;
    }
    frame_cmds[frame_cmd_count].type = FCMD_DRAW;
    frame_cmds[frame_cmd_count].a = frame_batch_count;
    frame_cmd_count++;
    laser_batch = frame_batch_count;
    b = &frame_batches[frame_batch_count++];
    memset(b, 0, sizeof(*b));
    b->first = (uint32_t)frame_index_count;
    b->count = 12;
    b->mat = frame_mat_count++;
    /* additive (src alpha, one), depth test LEQUAL, no depth write */
    b->pkey = BLEND_ADD_ALPHA | PKEY_DEPTH_TEST |
              ((0x203u - 0x200u) << 18) | PKEY_COLOR_WRITE;
    frame_vertex_count += 8;
    frame_index_count += 12;
}

/* Game side: snapshot the finished frame, hand it to the render side (in
 * place, or to the render thread) and move on to the next slot.  Returns 1
 * if the frame was taken over by Vulkan. */
int submit_frame(void)
{
    int presented = 1;

    if (render_thread_enabled && !render_thread_started) {
        if (pthread_create(&render_thread, NULL, render_thread_main, NULL) == 0) {
            render_thread_started = 1;
            logmsg("vkskeleton: render thread started\n");
        } else {
            render_thread_enabled = 0;
            logmsg("vkskeleton: render thread failed to start; synchronous\n");
        }
    }
    if (render_thread_started)
        render_thread_wait_idle(); /* one job in flight at a time */

    if (upload_recording) {
        p_vkEndCommandBuffer(upload_cmds[cur_frame]);
        upload_recording = 0;
        rec_has_upload = 1;
    } else {
        rec_has_upload = 0;
    }
    flush_world_batches();
    laser_batch = ~0u;
    append_laser();
    rec_laser_batch = laser_batch;
    rec_slot = cur_frame;
    rec_cmds = frame_cmds;
    rec_cmd_count = frame_slot_ready ? frame_cmd_count : 0;
    rec_batches = frame_batches;
    rec_mats = frame_mats;
    rec_vertex_count = frame_vertex_count;
    memcpy(rec_clear_color, clear_color, sizeof(rec_clear_color));
    memcpy(rec_proj_tan, last_proj_tan, sizeof(rec_proj_tan));
    memcpy(rec_persp_proj, last_persp_proj, sizeof(rec_persp_proj));
    rec_eye_count = vkx_eyes ? vkx_eyes(&rec_eye_extent, rec_eyes) : 0;
    rec_hud = rec_eye_count && vkx_hud && vkx_hud();
    rec_vm_valid = rec_eye_count && vkx_viewmodel && vkx_viewmodel(rec_vm);
    rec_scope_valid = rec_eye_count && last_persp_proj[11] < -0.5f &&
                      vkx_scope && vkx_scope(&rec_scope);
    if (rec_eye_count < 0 || rec_eye_count > 2 || !rec_eye_extent.width ||
        !rec_eye_extent.height || rec_eye_extent.width > 8192 ||
        rec_eye_extent.height > 8192)
        rec_eye_count = 0;

    if (render_thread_started) {
        pthread_mutex_lock(&rt_mtx);
        rt_job_pending = 1;
        pthread_cond_signal(&rt_job_cv);
        pthread_mutex_unlock(&rt_mtx);
    } else {
        presented = run_render_job();
    }

    cur_frame = (cur_frame + 1) % FRAMES_IN_FLIGHT;
    frame_slot_ready = 0;
    reset_frame_state();
    frame_has_clear = 0;
    return presented;
}

VKS_EXPORT void SDL_GL_SwapWindow(void *window)
{
    prof_frame(render_thread_started, render_thread);
    if (debug_enabled)
        dbg_frames++;
    {
        /* every 900 frames: share of frame time spent drawing models */
        static unsigned frames, calls;
        static double t_start;
        double t = now_ns();
        if (!t_start)
            t_start = t;
        frames++;
        calls += studio_draw_calls;
        studio_draw_calls = 0;
        if (frames == 900) {
            double frame_ms = (t - t_start) / 1e6 / frames;
            double model_ms = studio_ns / 1e6 / frames;
            logf_msg("vkskeleton: studio: %.2f ms/frame in StudioDrawPoints "
                     "(%u calls/frame, %u fast, %u on GPU) of %.2f ms/frame = %.0f%%\n",
                     model_ms, calls / frames, studio_fast_calls / frames,
                     studio_gpu_calls / frames,
                     frame_ms, frame_ms > 0 ? 100.0 * model_ms / frame_ms : 0.0);
            {
                char buf[256];
                size_t n = 0;
                int r;
                for (r = 0; r < SF_REASONS; r++)
                    if (sf_count[r])
                        n += (size_t)snprintf(buf + n, sizeof(buf) - n,
                                              " %s=%u", sf_names[r], sf_count[r]);
                if (n)
                    logf_msg("vkskeleton: studio not eligible:%s\n", buf);
                memset(sf_count, 0, sizeof(sf_count));
            }
            logf_msg("vkskeleton: textures: %d of %d slots in use\n",
                     vk_texture_count - 1 - free_texture_slot_count,
                     MAX_VK_TEXTURES);
            if (world_staged_draws) {
                logf_msg("vkskeleton: world: %u GL_POLYGON draws -> %u Vulkan "
                         "draws (%u triangles, %.1f triangles/draw)\n",
                         world_staged_draws, world_staged_batches,
                         world_staged_tris,
                         world_staged_batches
                             ? (double)world_staged_tris / world_staged_batches
                             : 0.0);
            }
            frames = calls = 0;
            studio_fast_calls = 0;
            studio_gpu_calls = 0;
            studio_ns = 0;
            world_staged_draws = 0;
            world_staged_batches = 0;
            world_staged_tris = 0;
            t_start = t;
        }
    }
    if (!enabled) {
        if (!real_sdl_swap_window)
            real_sdl_swap_window =
                (fn_sdl_swap_window)next_symbol("SDL_GL_SwapWindow");
        if (real_sdl_swap_window)
            real_sdl_swap_window(window);
        return;
    }

    if (ready && (frame_has_clear || frame_vertex_count) && submit_frame())
        return;
    /* Frame not presented by Vulkan (e.g. minimized/resizing): drop it, but
     * still execute its texture uploads. */
    if (upload_recording)
        flush_uploads_sync();
    reset_frame_state();
    frame_has_clear = 0;

    if (!real_sdl_swap_window)
        real_sdl_swap_window =
            (fn_sdl_swap_window)next_symbol("SDL_GL_SwapWindow");
    if (real_sdl_swap_window)
        real_sdl_swap_window(window);
}
