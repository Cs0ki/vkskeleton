/*
 * vk_texture.c - Vulkan texture slots, samplers, descriptors and batched
 * staging uploads.
 */
#include "vk_internal.h"

vk_texture_t vk_textures[MAX_VK_TEXTURES];
int texture_slot_by_gl[TEXTURE_GL_ID_MAX]; /* stored as slot + 1 */
int free_texture_slots[MAX_VK_TEXTURES];
int free_texture_slot_count;
int vk_texture_count = 1; /* slot 0 is the default white texture */

VkSampler texture_sampler;
VkSampler sampler_linear_repeat;
VkSampler sampler_linear_clamp;
VkSampler sampler_nearest_repeat;
VkSampler sampler_nearest_clamp;
VkBuffer upload_buffer;
VkDeviceMemory upload_memory;
void *upload_map;
VkFence upload_fence;
/* Texture uploads are recorded into a per-frame-slot command buffer and
 * submitted together with that frame (no per-upload submit + wait, which
 * also waited for every frame in flight -- the big stall when dynamic lights
 * re-upload lightmaps every frame).  Each slot owns UPLOAD_SLOT_BYTES of the
 * staging buffer. */
VkCommandBuffer upload_cmds[2];
int upload_recording;
size_t upload_cursor;

/* Wait until no submitted frame can still be reading this texture. Needed
 * before destroying it or rewriting its descriptor set (both are illegal
 * while a pending command buffer uses them). */
static void wait_texture_idle(const vk_texture_t *tex)
{
    if (render_thread_enabled)
        render_thread_wait_idle();
    if (!device || !tex || tex->last_used_serial <= completed_serial)
        return;
    p_vkWaitForFences(device, FRAMES_IN_FLIGHT, frame_fences, VK_TRUE,
                      UINT64_MAX);
    completed_serial = frame_serial;
}

void destroy_texture_image(vk_texture_t *tex)
{
    flush_world_batches();
    if (render_thread_enabled)
        render_thread_wait_idle();
    state_serial++;
    if (tex->image && upload_recording)
        flush_uploads_sync();
    wait_texture_idle(tex);
    if (tex->view) {
        p_vkDestroyImageView(device, tex->view, NULL);
        tex->view = VK_NULL_HANDLE;
    }
    if (tex->image) {
        p_vkDestroyImage(device, tex->image, NULL);
        tex->image = VK_NULL_HANDLE;
    }
    if (tex->memory) {
        p_vkFreeMemory(device, tex->memory, NULL);
        tex->memory = VK_NULL_HANDLE;
    }
    tex->valid = 0;
}

vk_texture_t *get_texture_slot(GLuint gl_id, int create)
{
    int i;

    if (gl_id == 0)
        return &vk_textures[0];
    if (gl_id < TEXTURE_GL_ID_MAX) {
        /* the index is authoritative below TEXTURE_GL_ID_MAX: no scan (a
         * missing texture used to cost a full table walk per lookup) */
        if (texture_slot_by_gl[gl_id])
            return &vk_textures[texture_slot_by_gl[gl_id] - 1];
    } else {
        for (i = 1; i < vk_texture_count; i++)
            if (vk_textures[i].gl_id == gl_id)
                return &vk_textures[i];
    }
    if (create && free_texture_slot_count > 0) {
        VkDescriptorSet keep;
        i = free_texture_slots[--free_texture_slot_count];
        keep = vk_textures[i].desc_set; /* pool sets are never freed */
        memset(&vk_textures[i], 0, sizeof(vk_textures[i]));
        vk_textures[i].desc_set = keep;
        vk_textures[i].gl_id = gl_id;
        if (gl_id < TEXTURE_GL_ID_MAX)
            texture_slot_by_gl[gl_id] = i + 1;
        return &vk_textures[i];
    }
    if (!create || vk_texture_count >= MAX_VK_TEXTURES) {
        if (create) {
            static int logged_miss;
            if (logged_miss < 8) {
                logged_miss++;
                logf_msg("vkskeleton: texture slot exhausted GL=%u "
                         "(%d slots; raise MAX_VK_TEXTURES)\n",
                         (unsigned)gl_id, MAX_VK_TEXTURES);
            }
        }
        return NULL;
    }

    i = vk_texture_count++;
    memset(&vk_textures[i], 0, sizeof(vk_textures[i]));
    vk_textures[i].gl_id = gl_id;
    if (gl_id < TEXTURE_GL_ID_MAX)
        texture_slot_by_gl[gl_id] = i + 1;
    return &vk_textures[i];
}

static VkSampler sampler_for_texture(const vk_texture_t *tex)
{
    int nearest, clamp;

    if (!tex)
        return texture_sampler;
    nearest = tex->min_filter || tex->mag_filter;
    clamp = tex->wrap_s || tex->wrap_t;
    if (nearest)
        return clamp ? sampler_nearest_clamp : sampler_nearest_repeat;
    return clamp ? sampler_linear_clamp : texture_sampler;
}

void refresh_texture_descriptor(vk_texture_t *tex)
{
    VkDescriptorImageInfo image_info = {0};
    VkWriteDescriptorSet write = {0};

    if (render_thread_enabled && tex && tex->desc_set)
        render_thread_wait_idle();
    if (!tex || !tex->desc_set || !tex->view)
        return;
    wait_texture_idle(tex);
    tex->sampler = sampler_for_texture(tex);
    image_info.sampler = tex->sampler ? tex->sampler : texture_sampler;
    image_info.imageView = tex->view;
    image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = tex->desc_set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image_info;
    p_vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
}

static void transition_upload_image(VkImage image, VkImageLayout old_layout,
                                    VkImageLayout new_layout,
                                    VkAccessFlags src_access,
                                    VkAccessFlags dst_access,
                                    VkPipelineStageFlags src_stage,
                                    VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier barrier = {0};

    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = dst_access;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    p_vkCmdPipelineBarrier(upload_cmds[cur_frame], src_stage, dst_stage, 0, 0,
                           NULL, 0, NULL, 1, &barrier);
}

/* Start (or continue) recording this slot's upload batch. */
static int upload_batch_begin(void)
{
    VkCommandBufferBeginInfo begin = {0};

    if (upload_recording)
        return 1;
    /* The slot's command buffer and staging region were last used by the
     * frame submitted FRAMES_IN_FLIGHT frames ago. */
    p_vkWaitForFences(device, 1, &frame_fences[cur_frame], VK_TRUE, UINT64_MAX);
    p_vkWaitForFences(device, 1, &upload_fence, VK_TRUE, UINT64_MAX);
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (p_vkBeginCommandBuffer(upload_cmds[cur_frame], &begin) != VK_SUCCESS)
        return 0;
    upload_recording = 1;
    upload_cursor = 0;
    return 1;
}

/* Submit the pending batch on its own and wait (staging region full,
 * a texture with pending copies is destroyed, or the frame is not
 * presented by Vulkan).  Rare during play. */
void flush_uploads_sync(void)
{
    VkSubmitInfo si = {0};
    VkResult r;

    if (!upload_recording)
        return;
    upload_recording = 0;
    p_vkEndCommandBuffer(upload_cmds[cur_frame]);
    p_vkResetFences(device, 1, &upload_fence);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &upload_cmds[cur_frame];
    pthread_mutex_lock(&queue_mtx);
    r = p_vkQueueSubmit(queue, 1, &si, upload_fence);
    pthread_mutex_unlock(&queue_mtx);
    if (r != VK_SUCCESS) {
        logmsg("vkskeleton: upload flush submit failed\n");
        return;
    }
    p_vkWaitForFences(device, 1, &upload_fence, VK_TRUE, UINT64_MAX);
    upload_cursor = 0;
}

void upload_texture_pixels(vk_texture_t *tex, uint32_t xoff, uint32_t yoff,
                           uint32_t w, uint32_t h, const unsigned char *pixels,
                           int src_bpp)
{
    VkBufferImageCopy copy = {0};
    VkImageLayout old_layout;
    const unsigned char *src;
    unsigned char *staging;
    size_t need;
    size_t row_bytes;
    size_t src_row_pixels;
    size_t src_stride;
    size_t align;
    uint32_t row;

    state_serial++;
    if (!device || !upload_map || !upload_cmds[0] || !upload_fence || !tex->image)
        return;
    if (!w || !h || xoff + w > tex->width || yoff + h > tex->height)
        return;
    row_bytes = (size_t)w * 4;
    src_row_pixels = unpack_row_length > (GLint)w
                         ? (size_t)unpack_row_length
                         : (size_t)w;
    src_stride = src_row_pixels * (size_t)src_bpp;
    align = unpack_alignment > 0 ? (size_t)unpack_alignment : 4;
    src_stride = (src_stride + align - 1) / align * align;
    if ((size_t)tex->width * tex->height * 4 > UPLOAD_SLOT_BYTES)
        return;

    need = pixels ? ((row_bytes * h + 15) & ~(size_t)15) : 0;
    if (upload_recording && upload_cursor + need > UPLOAD_SLOT_BYTES)
        flush_uploads_sync();
    if (!upload_batch_begin())
        return;
    staging = (unsigned char *)upload_map +
              (size_t)cur_frame * UPLOAD_SLOT_BYTES + upload_cursor;

    if (pixels) {
        src = pixels + (size_t)unpack_skip_rows * src_stride +
              (size_t)unpack_skip_pixels * (size_t)src_bpp;
        /* GL's first row is the bottom row (v=0), and Vulkan image row 0 is
         * also sampled at v=0.  Keep the row order unchanged; the matching
         * Y flip is applied to vertex positions in fix_clip().
         *
         * Pack the sub-image tightly at column 0 of the staging buffer:
         * VkBufferImageCopy always reads source rows starting at the first
         * texel, and imageOffset only shifts the destination.  Copying at
         * xoff here would make every sub-image read stale pixels from the
         * start of the staging buffer (this corrupted the font atlas, whose
         * glyphs are uploaded as individual sub-rectangles). */
        for (row = 0; row < h; row++) {
            unsigned char *dst = staging + (size_t)row * row_bytes;
            const unsigned char *s = src + (size_t)row * src_stride;
            if (src_bpp == 4) {
                memcpy(dst, s, row_bytes);
            } else { /* GL_RGB: expand to RGBA with opaque alpha */
                uint32_t x;
                for (x = 0; x < w; x++) {
                    dst[x * 4 + 0] = s[x * 3 + 0];
                    dst[x * 4 + 1] = s[x * 3 + 1];
                    dst[x * 4 + 2] = s[x * 3 + 2];
                    dst[x * 4 + 3] = 255;
                }
            }
        }
    }

    old_layout = tex->valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                            : VK_IMAGE_LAYOUT_UNDEFINED;
    if (pixels) {
        transition_upload_image(tex->image, old_layout,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                tex->valid ? VK_ACCESS_SHADER_READ_BIT : 0,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                tex->valid ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT);
    }

    copy.bufferOffset = (VkDeviceSize)cur_frame * UPLOAD_SLOT_BYTES + upload_cursor;
    copy.bufferRowLength = (uint32_t)w;
    copy.imageOffset.x = (int32_t)xoff;
    copy.imageOffset.y = (int32_t)yoff;
    copy.imageExtent.width = w;
    copy.imageExtent.height = h;
    copy.imageExtent.depth = 1;
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    if (pixels) {
        p_vkCmdCopyBufferToImage(upload_cmds[cur_frame], upload_buffer,
                                 tex->image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                 &copy);
        transition_upload_image(tex->image,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_ACCESS_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    } else if (!tex->valid) {
        transition_upload_image(tex->image, VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                                VK_ACCESS_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }

    upload_cursor += need;
    tex->valid = 1;
}

int create_vk_texture_image(vk_texture_t *tex, uint32_t width, uint32_t height,
                            const void *pixels, int src_bpp)
{
    VkImageCreateInfo image_ci = {0};
    VkMemoryRequirements mem_req;
    VkMemoryAllocateInfo alloc = {0};
    VkImageViewCreateInfo view_ci = {0};
    VkDescriptorSetAllocateInfo dsai = {0};
    VkResult r;

    state_serial++;
    if (!width || !height || width > 2048 || height > 2048)
        return 0;

    destroy_texture_image(tex);

    image_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_ci.imageType = VK_IMAGE_TYPE_2D;
    image_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_ci.extent.width = width;
    image_ci.extent.height = height;
    image_ci.extent.depth = 1;
    image_ci.mipLevels = 1;
    image_ci.arrayLayers = 1;
    image_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    image_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    r = p_vkCreateImage(device, &image_ci, NULL, &tex->image);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: CreateImage failed (%d)\n", (int)r);
        return 0;
    }

    p_vkGetImageMemoryRequirements(device, tex->image, &mem_req);
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = mem_req.size;
    alloc.memoryTypeIndex =
        find_memory_type(mem_req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == ~0u) {
        logmsg("vkskeleton: no device-local image memory\n");
        destroy_texture_image(tex);
        return 0;
    }
    r = p_vkAllocateMemory(device, &alloc, NULL, &tex->memory);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: image AllocateMemory failed (%d)\n", (int)r);
        destroy_texture_image(tex);
        return 0;
    }
    r = p_vkBindImageMemory(device, tex->image, tex->memory, 0);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: BindImageMemory failed (%d)\n", (int)r);
        destroy_texture_image(tex);
        return 0;
    }

    view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_ci.image = tex->image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_ci.subresourceRange.levelCount = 1;
    view_ci.subresourceRange.layerCount = 1;
    r = p_vkCreateImageView(device, &view_ci, NULL, &tex->view);
    if (r != VK_SUCCESS) {
        logf_msg("vkskeleton: texture CreateImageView failed (%d)\n", (int)r);
        destroy_texture_image(tex);
        return 0;
    }

    if (!tex->desc_set) {
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descriptor_pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &descriptor_layout;
        r = p_vkAllocateDescriptorSets(device, &dsai, &tex->desc_set);
        if (r != VK_SUCCESS) {
            logf_msg("vkskeleton: AllocateDescriptorSets failed (%d)\n", (int)r);
            destroy_texture_image(tex);
            return 0;
        }
    }

    refresh_texture_descriptor(tex);

    tex->width = width;
    tex->height = height;
    upload_texture_pixels(tex, 0, 0, width, height, pixels, src_bpp);
    return 1;
}
