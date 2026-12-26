/*
 * vk_internal.h - shared internal types, state and module interfaces for
 * vkskeleton.
 */
#pragma once

#include <stdarg.h>
#include <stddef.h>

#include "vk_os.h"

#ifdef VKSKELETON_LINUX
#pragma GCC visibility push(default)
#endif
#include "vkx.h"
#ifdef VKSKELETON_LINUX
#pragma GCC visibility pop
#endif

/* ---------- constants & pipeline keys ---------- */

#define VK_DEPTH_FORMAT VK_FORMAT_D24_UNORM_S8_UINT
#define BLEND_MODE_COUNT 4
#define FRAMES_IN_FLIGHT 2
#define UPLOAD_SLOT_BYTES (8u * 1024u * 1024u)

#define SKIN_MAX_VERTICES (1u << 20)              /* 48 MiB */
#define SKIN_MAX_INDICES (3u << 20)               /* 12 MiB */
#define SKIN_UBO_SLOT_BYTES (4u << 20)
#define SKIN_DRAW_BYTES ((4 + 128 * 6) * 16)      /* gen_shaders.py SKIN_DRAW_VEC4 */
#define SKIN_LUT_BYTES (((1025 + 3) / 4) * 16)    /* LIGHT_SLOTS, 4 per vec4 */

#define PKEY_DEPTH_TEST   (1u << 2)
#define PKEY_DEPTH_WRITE  (1u << 3)
#define PKEY_COLOR_WRITE  (1u << 4)
#define PKEY_STENCIL_TEST (1u << 5)
#define PKEY_DEPTH_BIAS   (1u << 21)
#define PKEY_HUD_ALPHA    (1u << 22)
#define PKEY_SKIN         (1u << 23)              /* pipeline: skinned vertex shader */
#define PKEY_TEX2         (1u << 24)              /* fragment: sample unit 1 lightmap */
#define PKEY_ALPHA_TEST   (1u << 25)              /* fragment: run GL_ALPHA_TEST */

/* GoldSrc hands out texture IDs from an increasing counter and rarely
 * deletes them.  Override with -DMAX_VK_TEXTURES=... */
#ifndef MAX_VK_TEXTURES
#define MAX_VK_TEXTURES 32768
#endif
#define TEXTURE_GL_ID_MAX 65536

#define FRAME_MAX_VERTICES 786432
#define IMMEDIATE_MAX_VERTICES 65536
#define FRAME_VERTEX_BYTES ((VkDeviceSize)FRAME_MAX_VERTICES * sizeof(vk_vertex_t))
#define FRAME_MAX_INDICES (FRAME_MAX_VERTICES * 2)
#define FRAME_INDEX_BYTES ((VkDeviceSize)FRAME_MAX_INDICES * sizeof(uint32_t))

#define MAX_WORLD_BUCKETS 4096
#define WORLD_BUCKET_HASH_SIZE 8192
#define MAX_FRAME_MATS 65536
#define MAT_FLOATS 56
#define MAT_HASH_SIZE 131072
#define MAX_FRAME_BATCHES 65536
#define MAX_FRAME_CMDS 65536

#define MAX_TEX_UNITS 8
#define GL_TEXTURE0_ENUM 0x84c0
#define GL_COMBINE_ENUM 0x8570
#define GL_RGB_SCALE_ENUM 0x8573

#define VIEW_HUD 2                /* cur_eye value of the HUD replay */
#define VIEW_SCOPE 3              /* cur_eye value of the PiP scope replay */

enum {
    BLEND_OPAQUE = 0,
    BLEND_ALPHA,
    BLEND_ADD_ALPHA,
    BLEND_ADD_ONE,
};

enum {
    FCMD_DRAW = 0,
    FCMD_CLEAR,
    FCMD_COPY,
};

/* Why studio draws were not eligible for the fast path (counts per period). */
enum {
    SF_NOSUB,
    SF_GLPATH,
    SF_BLEND,
    SF_INPUT,
    SF_FACEFLAGS,
    SF_ENTITY,
    SF_RENDER,
    SF_TEXHDR,
    SF_SIZES,
    SF_TEXFLAGS,
    SF_BONES,
    SF_TRICMD,
    SF_LIGHT,
    SF_REASONS
};

#define SF_FAIL(r) do { sf_count[r]++; return -1; } while (0)

#define LAZY(ptr, type, name) \
    do { if (!(ptr)) (ptr) = (type)next_symbol(name); } while (0)

/* ---------- shared types ---------- */

typedef struct {
    float m[16];
} mat4;

typedef struct {
    float x, y, z;    /* untransformed GL vertex; the vertex shader applies
                       * the per-batch push-constant matrix */
    float u, v;
    float r, g, b, a;
    float alpha_ref;
    float alpha_func;
    float u2, v2;     /* texture unit 1 (lightmap) coordinates */
} vk_vertex_t;

typedef struct {
    float x, y, z, u, v, nx, ny, nz;  /* model space */
    float bone, nbone, flags, pad;    /* flags: 0 smooth 1 flatshade 2 fullbright */
} skin_vertex_t;

typedef struct {
    GLuint gl_id;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkDescriptorSet desc_set;
    VkSampler sampler;
    uint32_t width, height;
    uint8_t min_filter; /* 0 = linear, 1 = nearest */
    uint8_t mag_filter; /* 0 = linear, 1 = nearest */
    uint8_t wrap_s;     /* 0 = repeat, 1 = clamp */
    uint8_t wrap_t;     /* 0 = repeat, 1 = clamp */
    int valid;
    uint32_t last_used_serial; /* frame serial that last sampled it */
    uint8_t copy_target;       /* debug: receives glCopyTexSubImage2D */
} vk_texture_t;

typedef struct {
    uint32_t first, count;
    uint32_t tex, tex2;
    uint32_t mat;           /* index into frame_mats[] */
    uint32_t pkey;          /* pipeline state key, see pipeline_key() */
    uint32_t sref;          /* stencil reference (dynamic state) */
    float bias_s, bias_c;   /* depth bias slope/constant (dynamic state) */
    uint32_t skin_ubo;      /* PKEY_SKIN: this draw's offset in skin_ubo */
} frame_batch_t;

typedef struct {
    uint8_t type;
    uint32_t a;             /* DRAW: batch index; COPY: texture slot */
    uint32_t mask;          /* CLEAR: GL clear mask */
    float color[4];         /* CLEAR: clear colour */
    int32_t dx, dy, sx, sy, w, h; /* COPY: GL-space rectangle */
} frame_cmd_t;

typedef struct {
    uint32_t next;          /* hash chain, stored as index + 1 */
    uint32_t count;         /* number of indices staged in this bucket */
    uint32_t tex, tex2;     /* resolved texture slots */
    uint32_t mat, pkey;
} world_bucket_t;

typedef struct {
    uint32_t bucket;
    uint32_t a, b, c;       /* absolute frame vertex indices */
} world_tri_t;

typedef struct {
    uint32_t tex, tex2;
    uint32_t pkey, sref;
    float bias_s, bias_c;
    float scale;
    int replace;
    int world_stageable;
    float alpha_ref, alpha_func;
} draw_state_t;

/* ---------- shared GL function pointer typedefs ---------- */

typedef void *(*dlsym_t)(void *, const char *);
#ifdef VKSKELETON_LINUX
typedef __GLXextFuncPtr (*getproc_t)(const GLubyte *);
#else
typedef vk_glproc_t(WINAPI *getproc_t)(const char *);
#endif
typedef void (*fn_sdl_swap_window)(void *);
typedef void (*fn_v_calcrefdef)(void *);
typedef const uint8_t *(*fn_sdl_get_keyboard_state)(int *);
typedef void (*fn_cl_createmove)(float, void *, int);
typedef int (*fn_hud_get_studio_iface)(int, void **, void **);

typedef void(VKAPI *fn_gl_clear)(GLbitfield);
typedef void(VKAPI *fn_gl_clear_color)(GLclampf, GLclampf, GLclampf, GLclampf);
typedef void(VKAPI *fn_gl_begin)(GLenum);
typedef void(VKAPI *fn_gl_end)(void);
typedef void(VKAPI *fn_gl_vertex2f)(GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_vertex3f)(GLfloat, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_vertex3fv)(const GLfloat *);
typedef void(VKAPI *fn_gl_vertex3i)(GLint, GLint, GLint);
typedef void(VKAPI *fn_gl_texcoord2f)(GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_color3f)(GLfloat, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_color4f)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_color3ubv)(const GLubyte *);
typedef void(VKAPI *fn_gl_color4ub)(GLubyte, GLubyte, GLubyte, GLubyte);
typedef void(VKAPI *fn_gl_color4ubv)(const GLubyte *);
typedef void(VKAPI *fn_gl_matrix_mode)(GLenum);
typedef void(VKAPI *fn_gl_void)(void);
typedef void(VKAPI *fn_gl_translate)(GLfloat, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_rotate)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_ortho)(GLdouble, GLdouble, GLdouble, GLdouble,
                                 GLdouble, GLdouble);
typedef fn_gl_ortho fn_gl_frustum;
typedef void(VKAPI *fn_gl_load_matrix)(const GLfloat *);
typedef void(VKAPI *fn_gl_enable)(GLenum);
typedef void(VKAPI *fn_gl_disable)(GLenum);
typedef void(VKAPI *fn_gl_bind_texture)(GLenum, GLuint);
typedef void(VKAPI *fn_gl_tex_image2d)(GLenum, GLint, GLint, GLsizei, GLsizei,
                                      GLint, GLenum, GLenum, const void *);
typedef void(VKAPI *fn_gl_tex_sub_image2d)(GLenum, GLint, GLint, GLint, GLsizei,
                                          GLsizei, GLenum, GLenum, const void *);
typedef void(VKAPI *fn_gl_delete_textures)(GLsizei, const GLuint *);
typedef void(VKAPI *fn_gl_pixel_storei)(GLenum, GLint);
typedef void(VKAPI *fn_gl_tex_parameteri)(GLenum, GLenum, GLint);
typedef void(VKAPI *fn_gl_tex_parameterf)(GLenum, GLenum, GLfloat);
typedef void(VKAPI *fn_gl_alpha_func)(GLenum, GLfloat);
typedef void(VKAPI *fn_gl_tex_envf)(GLenum, GLenum, GLfloat);
typedef void(VKAPI *fn_gl_tex_envi)(GLenum, GLenum, GLint);
typedef void(VKAPI *fn_gl_blend_func)(GLenum, GLenum);
typedef void(VKAPI *fn_gl_client_state)(GLenum);
typedef void(VKAPI *fn_gl_array_pointer)(GLint, GLenum, GLsizei, const void *);
typedef void(VKAPI *fn_gl_draw_arrays)(GLenum, GLint, GLsizei);
typedef void(VKAPI *fn_gl_depth_range)(GLclampd, GLclampd);
typedef void(VKAPI *fn_gl_bind_framebuffer)(GLenum, GLuint);
typedef void(VKAPI *fn_gl_active_texture)(GLenum);
typedef void(VKAPI *fn_gl_multi_texcoord2f)(GLenum, GLfloat, GLfloat);
typedef void(VKAPI *fn_gl_multi_texcoord2fv)(GLenum, const GLfloat *);
typedef void(VKAPI *fn_gl_fb_tex2d)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void(VKAPI *fn_gl_fb_rb)(GLenum, GLenum, GLenum, GLuint);
typedef void(VKAPI *fn_gl_copy_tex_sub2d)(GLenum, GLint, GLint, GLint, GLint,
                                          GLint, GLsizei, GLsizei);
typedef void(VKAPI *fn_gl_copy_tex2d)(GLenum, GLint, GLenum, GLint, GLint,
                                      GLsizei, GLsizei, GLint);
typedef void(VKAPI *fn_gl_clip_plane)(GLenum, const GLdouble *);
typedef void(VKAPI *fn_gl_stencil_func)(GLenum, GLint, GLuint);
typedef void(VKAPI *fn_gl_stencil_op)(GLenum, GLenum, GLenum);
typedef void(VKAPI *fn_gl_color_mask)(GLboolean, GLboolean, GLboolean, GLboolean);
typedef void(VKAPI *fn_gl_viewport)(GLint, GLint, GLsizei, GLsizei);
typedef void(VKAPI *fn_gl_enum1)(GLenum);
typedef void(VKAPI *fn_gl_bool1)(GLboolean);
typedef void(VKAPI *fn_gl_poly_offset)(GLfloat, GLfloat);

/* ---------- core state (vkskeleton.c) ---------- */

extern int enabled;
extern int geometry_enabled;
extern int init_attempted;
extern int ready;
extern int skip_gl_draws;
extern int debug_enabled;
extern char log_path_buf[512];
extern unsigned dbg_frames;

void logmsg(const char *s);
void logf_msg(const char *fmt, ...);
void dbg_event(const char *fmt, ...);
double now_ns(void);
void note_frame_overflow(void);
void vkskeleton_init_common(void);
void *substitute(const char *symbol, void *result);

/* ---------- platform layer (vk_linux.c / vk_win.c) ---------- */

extern vk_display_t vk_dpy;
extern vk_window_t vk_win;
#ifdef VKSKELETON_LINUX
extern int vk_surface_lost;
int choose_window(Display **dpy_out, Window *win_out);
#endif
void *next_symbol(const char *name);
void *vk_lib_symbol(void *lib, const char *name);
int vk_surface_create(void);
int vk_window_size(uint32_t *w, uint32_t *h);

/* ---------- Vulkan dispatch & device/swapchain (vk_vulkan.c) ---------- */

#define PFN(name) extern PFN_vk##name p_vk##name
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

extern VkInstance instance;
extern VkPhysicalDevice physdev;
extern VkDevice device;
extern VkQueue queue;
extern VkSurfaceKHR surface;
extern VkSwapchainKHR swapchain;
extern VkFormat swap_format;
extern VkExtent2D swap_extent;
extern VkImage swap_images[16];
extern uint32_t swap_image_count;
extern VkImage depth_image;
extern VkFramebuffer framebuffers[16];
extern VkRenderPass render_pass;
extern VkRenderPass render_pass_load;
extern VkShaderModule vert_module;
extern VkShaderModule frag_module;
extern VkPipelineLayout pipeline_layout;
extern VkPipelineLayout scope_pipeline_layout;
extern VkPipeline scope_pipeline;
extern VkCommandBuffer cmd_buffers[16];
extern VkBuffer vertex_buffer;
extern void *vertex_map;
extern VkBuffer index_buffer;
extern void *index_map;
extern VkDescriptorSetLayout descriptor_layout;
extern VkDescriptorPool descriptor_pool;

extern VkBuffer skin_vb, skin_ib, skin_ubo;
extern void *skin_vb_map, *skin_ib_map, *skin_ubo_map;
extern VkShaderModule skin_vert_module;
extern VkDescriptorSet skin_set;
extern uint32_t skin_ubo_align;
extern int skin_ready;

extern VkSemaphore acquire_sems[FRAMES_IN_FLIGHT];
extern VkFence frame_fences[FRAMES_IN_FLIGHT];
extern VkSemaphore render_sems[16];

extern int swapchain_dead;
extern int swapchain_needs_rebuild;
extern int swap_can_copy;

uint32_t find_memory_type(VkMemoryRequirements req, VkMemoryPropertyFlags wanted);
int create_swapchain(void);
int create_swap_resources(void);
void destroy_swap_resources(void);
int recreate_swapchain(void);
int window_size_changed(void);
int init_vulkan_captured(void);

/* ---------- textures & upload batching (vk_texture.c) ---------- */

extern vk_texture_t vk_textures[MAX_VK_TEXTURES];
extern int texture_slot_by_gl[TEXTURE_GL_ID_MAX];
extern int free_texture_slots[MAX_VK_TEXTURES];
extern int free_texture_slot_count;
extern int vk_texture_count;

extern VkSampler texture_sampler;
extern VkSampler sampler_linear_repeat;
extern VkSampler sampler_linear_clamp;
extern VkSampler sampler_nearest_repeat;
extern VkSampler sampler_nearest_clamp;
extern VkBuffer upload_buffer;
extern VkDeviceMemory upload_memory;
extern void *upload_map;
extern VkFence upload_fence;
extern VkCommandBuffer upload_cmds[2];
extern int upload_recording;
extern size_t upload_cursor;

void destroy_texture_image(vk_texture_t *tex);
vk_texture_t *get_texture_slot(GLuint gl_id, int create);
void refresh_texture_descriptor(vk_texture_t *tex);
void flush_uploads_sync(void);
void upload_texture_pixels(vk_texture_t *tex, uint32_t xoff, uint32_t yoff,
                           uint32_t w, uint32_t h, const unsigned char *pixels,
                           int src_bpp);
int create_vk_texture_image(vk_texture_t *tex, uint32_t width, uint32_t height,
                            const void *pixels, int src_bpp);

/* ---------- pipelines & barriers (vk_pipeline.c) ---------- */

int blend_mode_from_state(void);
void alpha_params_for_state(float *ref, float *func);
uint32_t pipeline_key(int blend);
VkPipeline get_pipeline(uint32_t k);
void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout from, VkImageLayout to,
                   VkAccessFlags src_access, VkAccessFlags dst_access,
                   VkPipelineStageFlags src_stage,
                   VkPipelineStageFlags dst_stage);

/* ---------- matrix math & stacks (vk_math.c) ---------- */

extern mat4 mat_model;
extern mat4 mat_proj;
extern mat4 mat_texture;
extern mat4 mat_color;
extern mat4 mat_mvp;
extern mat4 stack_model[32];
extern mat4 stack_proj[32];
extern mat4 stack_texture[32];
extern mat4 stack_color[32];
extern int sp_model;
extern int sp_proj;
extern int sp_texture;
extern int sp_color;
extern GLenum matrix_mode;

static inline void mat_identity(mat4 *o)
{
    memset(o, 0, sizeof(*o));
    o->m[0] = o->m[5] = o->m[10] = o->m[15] = 1.0f;
}

static inline void mat_mul(mat4 *o, const mat4 *a, const mat4 *b)
{
    float r[16];
    int c, row, k;

    for (c = 0; c < 4; c++) {
        for (row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (k = 0; k < 4; k++)
                sum += a->m[k * 4 + row] * b->m[c * 4 + k];
            r[c * 4 + row] = sum;
        }
    }
    memcpy(o->m, r, sizeof(r));
}

mat4 *current_matrix(void);
mat4 *current_stack(void);
int *current_stack_ptr(void);
int mat_invert(const float *m, float *out);
void mat_translate(mat4 *m, float x, float y, float z);
void mat_scale(mat4 *m, float x, float y, float z);
void mat_rotate(mat4 *m, float angle, float x, float y, float z);
void mat_ortho(mat4 *m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
               GLdouble n, GLdouble f);
void mat_frustum(mat4 *m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
                 GLdouble n, GLdouble f);

/* ---------- frame recording, replay & presentation (vk_frame.c) ---------- */

extern uint32_t cur_frame;
extern uint32_t frame_slot_serial[FRAMES_IN_FLIGHT];
extern uint32_t frame_serial;
extern uint32_t completed_serial;
extern float clear_color[4];
extern int frame_active;
extern int frame_has_clear;

extern int render_thread_enabled;
extern pthread_t render_thread;
extern int render_thread_started;
extern pthread_mutex_t queue_mtx;
extern fn_sdl_swap_window real_sdl_swap_window;

void render_thread_wait_idle(void);
int submit_frame(void);
VKS_EXPORT void SDL_GL_SwapWindow(void *window);

/* ---------- immediate-mode & brush batching (vk_batch.c) ---------- */

extern draw_state_t ds;
extern vk_vertex_t im_vertices[IMMEDIATE_MAX_VERTICES];
extern size_t im_vertex_count;
extern GLenum im_mode;
extern int im_active;
extern int im_skip_gl;

extern uint32_t *frame_indices;
extern size_t frame_index_count;
extern vk_vertex_t *frame_vertices;
extern size_t frame_vertex_count;
extern int frame_slot_ready;

extern frame_cmd_t frame_cmds_store[FRAMES_IN_FLIGHT][MAX_FRAME_CMDS];
extern frame_cmd_t *frame_cmds;
extern uint32_t frame_cmd_count;

extern frame_batch_t frame_batches_store[FRAMES_IN_FLIGHT][MAX_FRAME_BATCHES];
extern frame_batch_t *frame_batches;
extern uint32_t frame_batch_count;

extern float frame_mats_store[FRAMES_IN_FLIGHT][MAX_FRAME_MATS][MAT_FLOATS];
extern float (*frame_mats)[MAT_FLOATS];
extern uint32_t frame_mat_count;
extern uint32_t cur_draw_mat;

extern float last_proj_tan[4];
extern float last_persp_proj[16];

extern unsigned world_staged_batches;
extern unsigned world_staged_tris;
extern unsigned world_staged_draws;
extern int world_batch_enabled;
extern int shader_spec_enabled;

extern float cur_u, cur_v;
extern float cur_u2, cur_v2;
extern float cur_color[4];

static inline void push_im_vertex(float x, float y, float z)
{
    vk_vertex_t *v;
    float scale = ds.scale;
    int replace = ds.replace;

    if (!geometry_enabled || !im_active ||
        im_vertex_count >= IMMEDIATE_MAX_VERTICES)
        return;
    v = &im_vertices[im_vertex_count++];
    v->x = x;
    v->y = y;
    v->z = z;
    v->u = cur_u;
    v->v = cur_v;
    /* GL_REPLACE on unit 0 ignores the primary color.  RGB_SCALE of a
     * GL_COMBINE unit scales the modulated RGB; folding it into the vertex
     * color is equivalent because the shader output is a pure product. */
    v->r = (replace ? 1.0f : cur_color[0]) * scale;
    v->g = (replace ? 1.0f : cur_color[1]) * scale;
    v->b = (replace ? 1.0f : cur_color[2]) * scale;
    v->a = replace ? 1.0f : cur_color[3];
    v->alpha_ref = ds.alpha_ref;
    v->alpha_func = ds.alpha_func;
    v->u2 = cur_u2;
    v->v2 = cur_v2;
}

void reset_frame_state(void);
int frame_slot_begin(void);
void flush_world_batches(void);
void fix_clip(const float *m, float a, float b, float *o);
int draw_matrix_ready(void);
void compute_draw_state(void);
void append_geometry(void);
void emit_array_geometry(GLenum mode, GLint first, GLsizei count);

/* ---------- GL state & hooks (vk_gl_draw.c / vk_gl_state.c) ---------- */

extern GLuint cur_texture;
extern int active_unit;
extern GLuint unit_texture[MAX_TEX_UNITS];
extern int unit_tex_enabled[MAX_TEX_UNITS];
extern GLenum unit_env_mode[MAX_TEX_UNITS];
extern float unit_rgb_scale[MAX_TEX_UNITS];

extern GLint unpack_row_length;
extern GLint unpack_alignment;
extern GLint unpack_skip_rows;
extern GLint unpack_skip_pixels;

extern int blend_enabled;
extern int depth_test_enabled;
extern int alpha_test_enabled;
extern GLenum cur_alpha_func;
extern GLfloat cur_alpha_ref;

extern int vertex_array_enabled;
extern int texcoord_array_enabled;
extern int color_array_enabled;
extern GLint vertex_array_size;
extern GLenum vertex_array_type;
extern GLsizei vertex_array_stride;
extern const void *vertex_array_ptr;
extern GLint texcoord_array_size;
extern GLenum texcoord_array_type;
extern GLsizei texcoord_array_stride;
extern const void *texcoord_array_ptr;
extern GLint color_array_size;
extern GLenum color_array_type;
extern GLsizei color_array_stride;
extern const void *color_array_ptr;

extern GLuint current_framebuffer;
extern unsigned state_serial;
extern unsigned xform_serial;
extern unsigned frame_epoch;

extern int stencil_test_enabled;
extern GLenum st_func;
extern GLint st_ref;
extern GLuint st_mask;
extern GLenum st_sfail, st_zfail, st_zpass;
extern int depth_write_enabled;
extern GLenum gl_depth_func;
extern int polygon_offset_enabled;
extern int clip0_enabled;
extern float clip0_eye[4];
extern float poly_offset_factor, poly_offset_units;
extern float depth_range_near, depth_range_far;
extern GLenum cur_blend_src, cur_blend_dst;
extern int color_mask_off;
extern GLboolean color_mask_rgba[4];

int should_skip_gl_draw(void);
int gl_skip_state(void);
void gl_sync(void);
void vk_gl_resync_draw_state(fn_gl_clip_plane real_clip_plane);
void *vk_gl_draw_substitute(const char *symbol, void *result);
void *vk_gl_state_substitute(const char *symbol, void *result);

/* Exported GL hooks referenced by substitute() / Win32 IAT table. */
VKS_EXPORT void VKAPI glActiveTexture(GLenum texture);
VKS_EXPORT void VKAPI glActiveTextureARB(GLenum texture);
VKS_EXPORT void VKAPI glMultiTexCoord2f(GLenum target, GLfloat s, GLfloat t);
VKS_EXPORT void VKAPI glMultiTexCoord2fARB(GLenum target, GLfloat s, GLfloat t);
VKS_EXPORT void VKAPI glMultiTexCoord2fv(GLenum target, const GLfloat *v);
VKS_EXPORT void VKAPI glMultiTexCoord2fvARB(GLenum target, const GLfloat *v);
VKS_EXPORT void VKAPI glBindFramebufferEXT(GLenum target, GLuint framebuffer);

/* ---------- freecam (vk_freecam.c) ---------- */

void vk_CL_CreateMove(float frametime, void *cmd, int active);
void vk_V_CalcRefdef(void *pparams);
extern fn_cl_createmove real_cl_createmove;
extern fn_v_calcrefdef real_v_calcrefdef;

/* ---------- studio models & GPU skinning (vk_studio.c) ---------- */

extern fn_hud_get_studio_iface real_hud_get_studio_iface;
extern int studio_fast_enabled;
extern int skin_lut_done;
extern int skin_reset_pending;
extern uint32_t skin_ubo_used;
extern unsigned studio_draw_calls;
extern unsigned studio_fast_calls;
extern unsigned studio_gpu_calls;
extern double studio_ns;
extern const char *sf_names[SF_REASONS];
extern unsigned sf_count[SF_REASONS];

void skin_cache_reset(void);
int vk_HUD_GetStudioModelInterface(int version, void **ppinterface,
                                   void **pstudio);
