/*
 * vk_gl_state.c - Intercepted OpenGL fixed-function state, textures, depth,
 * stencil, clip planes, framebuffer copies and GL state resync.
 */
#include "vk_internal.h"

GLuint cur_texture; /* texture bound on the active unit */
int active_unit;
GLuint unit_texture[MAX_TEX_UNITS];
int unit_tex_enabled[MAX_TEX_UNITS];
GLenum unit_env_mode[MAX_TEX_UNITS] = {
    GL_MODULATE, GL_MODULATE, GL_MODULATE, GL_MODULATE,
    GL_MODULATE, GL_MODULATE, GL_MODULATE, GL_MODULATE};
float unit_rgb_scale[MAX_TEX_UNITS] = {1, 1, 1, 1, 1, 1, 1, 1};

GLint unpack_row_length;
GLint unpack_alignment = 4;
GLint unpack_skip_rows;
GLint unpack_skip_pixels;

int blend_enabled;
int depth_test_enabled;
int alpha_test_enabled;
GLenum cur_alpha_func = GL_ALWAYS;
GLfloat cur_alpha_ref;

GLuint current_framebuffer;
unsigned state_serial = 1;     /* texture/blend/depth/stencil/... */
unsigned xform_serial = 1;     /* matrices, depth range, clip plane */
unsigned frame_epoch = 1;      /* bumped whenever frame_mats[] resets */

int stencil_test_enabled;
GLenum st_func = GL_ALWAYS;
GLint st_ref;
GLuint st_mask = 0xff;
GLenum st_sfail = GL_KEEP, st_zfail = GL_KEEP, st_zpass = GL_KEEP;
int depth_write_enabled = 1;
GLenum gl_depth_func = GL_LESS;
int polygon_offset_enabled;  /* GL_POLYGON_OFFSET_FILL */
int clip0_enabled;           /* GL_CLIP_PLANE0 */
float clip0_eye[4];          /* plane in eye space (GL semantics) */
float poly_offset_factor, poly_offset_units;
float depth_range_near = 0.0f, depth_range_far = 1.0f;
GLenum cur_blend_src = GL_ONE;
GLenum cur_blend_dst = GL_ZERO;
int color_mask_off;          /* glColorMask(0,0,0,0): stencil-only */
GLboolean color_mask_rgba[4] = {1, 1, 1, 1};

/* While Vulkan presents, tracked GL state calls are not forwarded to OpenGL
 * (it renders nothing then).  gl_out_of_sync records that; gl_sync() pushes
 * all tracked state into GL before anything really draws through it. */
static int gl_out_of_sync;

/* While Vulkan presents, sending the same draws to OpenGL only makes the GPU
 * render every frame twice (the GL image is never shown).  State calls are
 * still forwarded; draws into an FBO and frames Vulkan does not present still
 * go to GL. */
int should_skip_gl_draw(void)
{
    return skip_gl_draws && ready && !swapchain_dead && current_framebuffer == 0;
}

#ifndef VKSKELETON_NO_GEOMETRY_WRAPPERS

static fn_gl_enable real_gl_enable;
static fn_gl_disable real_gl_disable;
static fn_gl_bind_texture real_gl_bind_texture;
static fn_gl_tex_image2d real_gl_tex_image2d;
static fn_gl_tex_sub_image2d real_gl_tex_sub_image2d;
static fn_gl_delete_textures real_gl_delete_textures;
static fn_gl_pixel_storei real_gl_pixel_storei;
static fn_gl_tex_parameteri real_gl_tex_parameteri;
static fn_gl_tex_parameterf real_gl_tex_parameterf;
static fn_gl_alpha_func real_gl_alpha_func;
static fn_gl_tex_envf real_gl_tex_envf;
static fn_gl_tex_envi real_gl_tex_envi;
static fn_gl_blend_func real_gl_blend_func;
static fn_gl_depth_range real_gl_depth_range;
static fn_gl_bind_framebuffer real_gl_bind_framebuffer;
static fn_gl_bind_framebuffer real_gl_bind_framebuffer_core;
static fn_gl_fb_tex2d real_gl_fb_tex2d_ext, real_gl_fb_tex2d_core;
static fn_gl_fb_rb real_gl_fb_rb_ext, real_gl_fb_rb_core;
static fn_gl_copy_tex_sub2d real_gl_copy_tex_sub2d;
static fn_gl_copy_tex2d real_gl_copy_tex2d;
static fn_gl_clip_plane real_gl_clip_plane;
static fn_gl_stencil_func real_gl_stencil_func;
static fn_gl_stencil_op real_gl_stencil_op;
static fn_gl_color_mask real_gl_color_mask;
static fn_gl_viewport real_gl_viewport;
static fn_gl_enum1 real_gl_depth_func, real_gl_cull_face;
static fn_gl_bool1 real_gl_depth_mask;
static fn_gl_poly_offset real_gl_polygon_offset;
static fn_gl_active_texture real_gl_active_texture_resync;
static fn_gl_active_texture real_gl_active_texture_arb_resync;

/* Tracked state calls are skipped while Vulkan presents; GL is resynced by
 * gl_sync() before it really draws (fallback frames, FBO draws, copies). */
int gl_skip_state(void)
{
    if (geometry_enabled && skip_gl_draws && ready && !swapchain_dead) {
        gl_out_of_sync = 1;
        return 1;
    }
    return 0;
}

static int tracked_cap(GLenum cap)
{
    return cap == GL_TEXTURE_2D || cap == GL_BLEND || cap == GL_DEPTH_TEST ||
           cap == 0xbc0 /* ALPHA_TEST */ || cap == 0xb90 /* STENCIL_TEST */ ||
           cap == 0x8037 /* POLYGON_OFFSET_FILL */ ||
           cap == 0x3000 /* CLIP_PLANE0 */;
}

VKS_EXPORT void VKAPI glEnable(GLenum cap)
{
    state_serial++;
    xform_serial++; /* GL_CLIP_PLANE0 */
    if (!real_gl_enable)
        real_gl_enable = (fn_gl_enable)next_symbol("glEnable");
    if (geometry_enabled) {
        if (cap == GL_TEXTURE_2D)
            unit_tex_enabled[active_unit] = 1;
        if (cap == GL_BLEND)
            blend_enabled = 1;
        if (cap == GL_DEPTH_TEST)
            depth_test_enabled = 1;
        if (cap == 0xbc0) /* GL_ALPHA_TEST */
            alpha_test_enabled = 1;
        if (cap == 0xb90) /* GL_STENCIL_TEST */
            stencil_test_enabled = 1;
        if (cap == 0x8037) /* GL_POLYGON_OFFSET_FILL */
            polygon_offset_enabled = 1;
        if (cap == 0x3000) /* GL_CLIP_PLANE0 */
            clip0_enabled = 1;
    }
    if (real_gl_enable && !(tracked_cap(cap) && gl_skip_state()))
        real_gl_enable(cap);
}

VKS_EXPORT void VKAPI glDisable(GLenum cap)
{
    state_serial++;
    xform_serial++; /* GL_CLIP_PLANE0 */
    if (!real_gl_disable)
        real_gl_disable = (fn_gl_disable)next_symbol("glDisable");
    if (geometry_enabled) {
        if (cap == GL_TEXTURE_2D)
            unit_tex_enabled[active_unit] = 0;
        if (cap == GL_BLEND)
            blend_enabled = 0;
        if (cap == GL_DEPTH_TEST)
            depth_test_enabled = 0;
        if (cap == 0xbc0) /* GL_ALPHA_TEST */
            alpha_test_enabled = 0;
        if (cap == 0xb90) /* GL_STENCIL_TEST */
            stencil_test_enabled = 0;
        if (cap == 0x8037) /* GL_POLYGON_OFFSET_FILL */
            polygon_offset_enabled = 0;
        if (cap == 0x3000) /* GL_CLIP_PLANE0 */
            clip0_enabled = 0;
    }
    if (real_gl_disable && !(tracked_cap(cap) && gl_skip_state()))
        real_gl_disable(cap);
}

VKS_EXPORT void VKAPI glBindTexture(GLenum target, GLuint texture)
{
    state_serial++;
    if (!real_gl_bind_texture)
        real_gl_bind_texture = (fn_gl_bind_texture)next_symbol("glBindTexture");
    if (geometry_enabled && target == GL_TEXTURE_2D) {
        cur_texture = texture;
        unit_texture[active_unit] = texture;
    }
    if (real_gl_bind_texture)
        real_gl_bind_texture(target, texture);
}

VKS_EXPORT void VKAPI glPixelStorei(GLenum pname, GLint param)
{
    if (!real_gl_pixel_storei)
        real_gl_pixel_storei =
            (fn_gl_pixel_storei)next_symbol("glPixelStorei");
    if (geometry_enabled) {
        switch (pname) {
        case GL_UNPACK_ROW_LENGTH:
            unpack_row_length = param > 0 ? param : 0;
            break;
        case GL_UNPACK_ALIGNMENT:
            unpack_alignment = param > 0 ? param : 4;
            break;
        case GL_UNPACK_SKIP_ROWS:
            unpack_skip_rows = param > 0 ? param : 0;
            break;
        case GL_UNPACK_SKIP_PIXELS:
            unpack_skip_pixels = param > 0 ? param : 0;
            break;
        default:
            break;
        }
    }
    if (real_gl_pixel_storei)
        real_gl_pixel_storei(pname, param);
}

VKS_EXPORT void VKAPI glTexImage2D(GLenum target, GLint level,
                                   GLint internalformat, GLsizei width,
                                   GLsizei height, GLint border, GLenum format,
                                   GLenum type, const void *pixels)
{
    if (!real_gl_tex_image2d)
        real_gl_tex_image2d = (fn_gl_tex_image2d)next_symbol("glTexImage2D");
    if (real_gl_tex_image2d)
        real_gl_tex_image2d(target, level, internalformat, width, height,
                            border, format, type, pixels);

    if ((width >= 1024 && height >= 512) || !pixels ||
        type != GL_UNSIGNED_BYTE)
        dbg_event("teximage tex=%u %dx%d lvl=%d ifmt=0x%x fmt=0x%x type=0x%x "
                  "px=%d", cur_texture, width, height, level, internalformat,
                  format, type, pixels ? 1 : 0);
    /* Storage-only textures (pixels == NULL) are created whatever the
     * declared type: mirrors allocate their 1280x960 copy targets as
     * GL_RGBA / GL_BYTE with no data, then fill them with
     * glCopyTexSubImage2D.  Rejecting them left the copy with no image and
     * the mirror white. */
    if (geometry_enabled && ready && target == GL_TEXTURE_2D && level == 0 &&
        (format == GL_RGBA || format == GL_RGB) &&
        (type == GL_UNSIGNED_BYTE || !pixels) && width > 0 && height > 0) {
        vk_texture_t *tex = get_texture_slot(cur_texture, 1);
        if (tex)
            create_vk_texture_image(tex, (uint32_t)width, (uint32_t)height,
                                    pixels, format == GL_RGB ? 3 : 4);
    }
}

/* Free the Vulkan side of deleted textures so their slots can be reused
 * (map changes delete thousands of textures). */
VKS_EXPORT void VKAPI glDeleteTextures(GLsizei n, const GLuint *textures)
{
    GLsizei k;

    state_serial++;
    if (!real_gl_delete_textures)
        real_gl_delete_textures =
            (fn_gl_delete_textures)next_symbol("glDeleteTextures");
    if (geometry_enabled && textures && n > 0) {
        for (k = 0; k < n; k++) {
            GLuint id = textures[k];
            vk_texture_t *tex;
            int u;

            if (!id)
                continue;
            tex = get_texture_slot(id, 0);
            if (!tex || tex == &vk_textures[0])
                continue;
            if (device)
                destroy_texture_image(tex);
            if (id < TEXTURE_GL_ID_MAX)
                texture_slot_by_gl[id] = 0;
            tex->gl_id = 0;
            tex->valid = 0;
            if (free_texture_slot_count < MAX_VK_TEXTURES)
                free_texture_slots[free_texture_slot_count++] =
                    (int)(tex - vk_textures);
            /* a deleted texture bound on a unit reverts to 0 in GL */
            for (u = 0; u < MAX_TEX_UNITS; u++)
                if (unit_texture[u] == id)
                    unit_texture[u] = 0;
            if (cur_texture == id)
                cur_texture = 0;
        }
    }
    if (real_gl_delete_textures)
        real_gl_delete_textures(n, textures);
}

VKS_EXPORT void VKAPI glTexSubImage2D(GLenum target, GLint level, GLint xoffset,
                                      GLint yoffset, GLsizei width,
                                      GLsizei height, GLenum format,
                                      GLenum type, const void *pixels)
{
    int handled = 0;

    if (!real_gl_tex_sub_image2d)
        real_gl_tex_sub_image2d =
            (fn_gl_tex_sub_image2d)next_symbol("glTexSubImage2D");

    if (geometry_enabled && ready && target == GL_TEXTURE_2D && level == 0 &&
        (format == GL_RGBA || format == GL_RGB) && type == GL_UNSIGNED_BYTE &&
        pixels && width > 0 && height > 0 && xoffset >= 0 && yoffset >= 0) {
        vk_texture_t *tex = get_texture_slot(cur_texture, 0);
        if (tex && tex->valid &&
            xoffset + width <= (GLint)tex->width &&
            yoffset + height <= (GLint)tex->height) {
            upload_texture_pixels(tex, (uint32_t)xoffset, (uint32_t)yoffset,
                                  (uint32_t)width, (uint32_t)height, pixels,
                                  format == GL_RGB ? 3 : 4);
            handled = 1;
        }
    }

    /* While Vulkan presents, GL never samples these textures (its draws are
     * skipped), but Mesa still allocated and mapped an upload buffer per call
     * -- the per-frame lightmap updates showed up as GPU-buffer page faults,
     * ioctls and libgallium time in perf.  Forward only what Vulkan did not
     * take, or everything with VKSKELETON_GL_PASSTHROUGH=1. */
    if (real_gl_tex_sub_image2d && !(handled && should_skip_gl_draw()))
        real_gl_tex_sub_image2d(target, level, xoffset, yoffset, width, height,
                                format, type, pixels);
}

static void track_tex_parameter(GLenum target, GLenum pname, GLint param)
{
    vk_texture_t *tex;
    uint8_t new_value;
    int nearest;

    if (!geometry_enabled || target != GL_TEXTURE_2D)
        return;
    tex = get_texture_slot(cur_texture, 1);
    if (!tex)
        return;

    switch (pname) {
    case 0x2801: /* GL_TEXTURE_MIN_FILTER */
        nearest = param == 0x2600 /* GL_NEAREST */ ||
                  param == 0x2700 /* GL_NEAREST_MIPMAP_NEAREST */ ||
                  param == 0x2702 /* GL_NEAREST_MIPMAP_LINEAR */;
        new_value = nearest ? 1 : 0;
        if (tex->min_filter != new_value) {
            tex->min_filter = new_value;
            refresh_texture_descriptor(tex);
        }
        break;
    case 0x2800: /* GL_TEXTURE_MAG_FILTER */
        new_value = param == 0x2600 /* GL_NEAREST */ ? 1 : 0;
        if (tex->mag_filter != new_value) {
            tex->mag_filter = new_value;
            refresh_texture_descriptor(tex);
        }
        break;
    case 0x2802: /* GL_TEXTURE_WRAP_S */
        new_value = (param == 0x2900 /* GL_CLAMP */ ||
                     param == 0x812f /* GL_CLAMP_TO_EDGE */ ||
                     param == 0x812d /* GL_CLAMP_TO_BORDER */) ? 1 : 0;
        if (tex->wrap_s != new_value) {
            tex->wrap_s = new_value;
            refresh_texture_descriptor(tex);
        }
        break;
    case 0x2803: /* GL_TEXTURE_WRAP_T */
        new_value = (param == 0x2900 /* GL_CLAMP */ ||
                     param == 0x812f /* GL_CLAMP_TO_EDGE */ ||
                     param == 0x812d /* GL_CLAMP_TO_BORDER */) ? 1 : 0;
        if (tex->wrap_t != new_value) {
            tex->wrap_t = new_value;
            refresh_texture_descriptor(tex);
        }
        break;
    default:
        break;
    }
}

VKS_EXPORT void VKAPI glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    if (!real_gl_tex_parameteri)
        real_gl_tex_parameteri =
            (fn_gl_tex_parameteri)next_symbol("glTexParameteri");
    if (real_gl_tex_parameteri)
        real_gl_tex_parameteri(target, pname, param);
    track_tex_parameter(target, pname, param);
}

VKS_EXPORT void VKAPI glTexParameterf(GLenum target, GLenum pname,
                                      GLfloat param)
{
    if (!real_gl_tex_parameterf)
        real_gl_tex_parameterf =
            (fn_gl_tex_parameterf)next_symbol("glTexParameterf");
    if (real_gl_tex_parameterf)
        real_gl_tex_parameterf(target, pname, param);
    track_tex_parameter(target, pname, (GLint)param);
}

VKS_EXPORT void VKAPI glAlphaFunc(GLenum func, GLfloat ref)
{
    state_serial++;
    if (!real_gl_alpha_func)
        real_gl_alpha_func = (fn_gl_alpha_func)next_symbol("glAlphaFunc");
    if (geometry_enabled) {
        cur_alpha_func = func;
        cur_alpha_ref = ref;
    }
    if (real_gl_alpha_func && !gl_skip_state())
        real_gl_alpha_func(func, ref);
}

static void track_tex_env(GLenum target, GLenum pname, float param)
{
    state_serial++;
    if (!geometry_enabled || target != GL_TEXTURE_ENV)
        return;
    if (pname == GL_TEXTURE_ENV_MODE) {
        unit_env_mode[active_unit] = (GLenum)param;
    } else if (pname == GL_RGB_SCALE_ENUM) {
        unit_rgb_scale[active_unit] = param > 0.0f ? param : 1.0f;
    }
}

VKS_EXPORT void VKAPI glTexEnvf(GLenum target, GLenum pname, GLfloat param)
{
    if (!real_gl_tex_envf)
        real_gl_tex_envf = (fn_gl_tex_envf)next_symbol("glTexEnvf");
    track_tex_env(target, pname, param);
    if (real_gl_tex_envf &&
        !(target == GL_TEXTURE_ENV &&
          (pname == GL_TEXTURE_ENV_MODE || pname == GL_RGB_SCALE_ENUM) &&
          gl_skip_state()))
        real_gl_tex_envf(target, pname, param);
}

VKS_EXPORT void VKAPI glTexEnvi(GLenum target, GLenum pname, GLint param)
{
    if (!real_gl_tex_envi)
        real_gl_tex_envi = (fn_gl_tex_envi)next_symbol("glTexEnvi");
    track_tex_env(target, pname, (float)param);
    if (real_gl_tex_envi &&
        !(target == GL_TEXTURE_ENV &&
          (pname == GL_TEXTURE_ENV_MODE || pname == GL_RGB_SCALE_ENUM) &&
          gl_skip_state()))
        real_gl_tex_envi(target, pname, param);
}

VKS_EXPORT void VKAPI glBlendFunc(GLenum sfactor, GLenum dfactor)
{
    state_serial++;
    if (!real_gl_blend_func)
        real_gl_blend_func = (fn_gl_blend_func)next_symbol("glBlendFunc");
    if (geometry_enabled) {
        cur_blend_src = sfactor;
        cur_blend_dst = dfactor;
    }
    if (real_gl_blend_func && !gl_skip_state())
        real_gl_blend_func(sfactor, dfactor);
}

VKS_EXPORT void VKAPI glDepthRange(GLclampd near_val, GLclampd far_val)
{
    xform_serial++;
    if (!real_gl_depth_range)
        real_gl_depth_range = (fn_gl_depth_range)next_symbol("glDepthRange");
    if (geometry_enabled) {
        depth_range_near = near_val < 0.0 ? 0.0f : near_val > 1.0 ? 1.0f
                                                                  : (float)near_val;
        depth_range_far = far_val < 0.0 ? 0.0f : far_val > 1.0 ? 1.0f
                                                               : (float)far_val;
        { /* distinct ranges, once: the viewmodel uses a compressed one */
            static float seen[8][2];
            static int nseen;
            int i;
            for (i = 0; i < nseen; i++)
                if (seen[i][0] == depth_range_near && seen[i][1] == depth_range_far)
                    break;
            if (i == nseen && nseen < 8) {
                seen[nseen][0] = depth_range_near;
                seen[nseen++][1] = depth_range_far;
                logf_msg("vkskeleton: glDepthRange %.3f..%.3f\n",
                         (double)depth_range_near, (double)depth_range_far);
            }
        }
    }
    if (real_gl_depth_range)
        real_gl_depth_range(near_val, far_val);
}

VKS_EXPORT void VKAPI glBindFramebufferEXT(GLenum target, GLuint framebuffer)
{
    if (!real_gl_bind_framebuffer)
        real_gl_bind_framebuffer =
            (fn_gl_bind_framebuffer)next_symbol("glBindFramebufferEXT");
    /* GL_READ_FRAMEBUFFER (0x8CA8) does not change the draw target. */
    if (geometry_enabled && target != 0x8CA8u) {
        if (current_framebuffer == 0 && framebuffer != 0)
            flush_world_batches();
        current_framebuffer = framebuffer;
    }
    dbg_event("glBindFramebufferEXT %u", (unsigned)framebuffer);
    if (real_gl_bind_framebuffer)
        real_gl_bind_framebuffer(target, framebuffer);
}

/* ---------- debug-only wrappers: how are mirrors rendered? ---------- */

static void VKAPI vkdbg_glBindFramebuffer(GLenum target, GLuint fb)
{
    if (geometry_enabled && target != 0x8CA8u) {
        if (current_framebuffer == 0 && fb != 0)
            flush_world_batches();
        current_framebuffer = fb;
    }
    dbg_event("glBindFramebuffer %u", (unsigned)fb);
    if (real_gl_bind_framebuffer_core)
        real_gl_bind_framebuffer_core(target, fb);
}

static void vkdbg_fb_tex(const char *name, GLenum att, GLuint tex, GLint lvl)
{
    vk_texture_t *vt = get_texture_slot(tex, 0);
    dbg_event("%s att=0x%x tex=%u lvl=%d %ux%u", name, att, tex, lvl,
              vt ? vt->width : 0, vt ? vt->height : 0);
}

static void VKAPI vkdbg_glFramebufferTexture2DEXT(GLenum t, GLenum att,
                                                  GLenum tt, GLuint tex,
                                                  GLint lvl)
{
    vkdbg_fb_tex("FbTex2DEXT", att, tex, lvl);
    if (real_gl_fb_tex2d_ext)
        real_gl_fb_tex2d_ext(t, att, tt, tex, lvl);
}

static void VKAPI vkdbg_glFramebufferTexture2D(GLenum t, GLenum att, GLenum tt,
                                               GLuint tex, GLint lvl)
{
    vkdbg_fb_tex("FbTex2D", att, tex, lvl);
    if (real_gl_fb_tex2d_core)
        real_gl_fb_tex2d_core(t, att, tt, tex, lvl);
}

static void VKAPI vkdbg_glFramebufferRenderbufferEXT(GLenum t, GLenum att,
                                                     GLenum rt, GLuint rb)
{
    dbg_event("FbRenderbufferEXT att=0x%x rb=%u", att, rb);
    if (real_gl_fb_rb_ext)
        real_gl_fb_rb_ext(t, att, rt, rb);
}

static void VKAPI vkdbg_glFramebufferRenderbuffer(GLenum t, GLenum att,
                                                  GLenum rt, GLuint rb)
{
    dbg_event("FbRenderbuffer att=0x%x rb=%u", att, rb);
    if (real_gl_fb_rb_core)
        real_gl_fb_rb_core(t, att, rt, rb);
}

/* Queue a framebuffer -> texture copy at this point of the frame. */
static int queue_framebuffer_copy(GLenum target, GLint level, GLint xoff,
                                  GLint yoff, GLint x, GLint y, GLsizei w,
                                  GLsizei h)
{
    vk_texture_t *tex;
    frame_cmd_t *c;

    if (!geometry_enabled || !ready || swapchain_dead || !swap_can_copy ||
        target != GL_TEXTURE_2D || level != 0 || current_framebuffer != 0 ||
        w <= 0 || h <= 0) {
        dbg_event("copy REJECT tex=%u ready=%d dead=%d cancopy=%d tgt=0x%x "
                  "lvl=%d fb=%u", cur_texture, ready, swapchain_dead,
                  swap_can_copy, target, level, (unsigned)current_framebuffer);
        return 0;
    }
    tex = get_texture_slot(cur_texture, 0);
    if (!tex || !tex->image || !frame_slot_begin() ||
        frame_cmd_count >= MAX_FRAME_CMDS) {
        dbg_event("copy REJECT tex=%u slot=%d image=%d", cur_texture,
                  tex ? (int)(tex - vk_textures) : -1,
                  tex && tex->image ? 1 : 0);
        return 0;
    }
    tex->copy_target = 1;
    dbg_event("copy OK tex=%u slot=%d %ux%u valid=%d", cur_texture,
              (int)(tex - vk_textures), tex->width, tex->height, tex->valid);
    flush_world_batches();
    c = &frame_cmds[frame_cmd_count++];
    c->type = FCMD_COPY;
    c->a = (uint32_t)(tex - vk_textures);
    c->dx = xoff;
    c->dy = yoff;
    c->sx = x;
    c->sy = y;
    c->w = w;
    c->h = h;
    return 1;
}

VKS_EXPORT void VKAPI glCopyTexSubImage2D(GLenum target, GLint level,
                                         GLint xoff, GLint yoff, GLint x,
                                         GLint y, GLsizei w, GLsizei h)
{
    int handled;

    LAZY(real_gl_copy_tex_sub2d, fn_gl_copy_tex_sub2d, "glCopyTexSubImage2D");
    dbg_event("CopyTexSubImage2D tex=%u dst=%d,%d src=%d,%d %dx%d",
              cur_texture, xoff, yoff, x, y, w, h);
    handled = queue_framebuffer_copy(target, level, xoff, yoff, x, y, w, h);
    if (real_gl_copy_tex_sub2d && !(handled && should_skip_gl_draw())) {
        gl_sync();
        real_gl_copy_tex_sub2d(target, level, xoff, yoff, x, y, w, h);
    }
}

VKS_EXPORT void VKAPI glCopyTexImage2D(GLenum target, GLint level, GLenum ifmt,
                                      GLint x, GLint y, GLsizei w, GLsizei h,
                                      GLint border)
{
    int handled = 0;

    LAZY(real_gl_copy_tex2d, fn_gl_copy_tex2d, "glCopyTexImage2D");
    dbg_event("CopyTexImage2D tex=%u src=%d,%d %dx%d", cur_texture, x, y, w, h);
    if (geometry_enabled && ready && target == GL_TEXTURE_2D && level == 0 &&
        w > 0 && h > 0) {
        /* (re)define the texture at the copied size, then copy into it */
        vk_texture_t *tex = get_texture_slot(cur_texture, 1);
        if (tex && (tex->width != (uint32_t)w || tex->height != (uint32_t)h ||
                    !tex->image))
            create_vk_texture_image(tex, (uint32_t)w, (uint32_t)h, NULL, 4);
        handled = queue_framebuffer_copy(target, level, 0, 0, x, y, w, h);
    }
    (void)ifmt;
    if (real_gl_copy_tex2d && !(handled && should_skip_gl_draw())) {
        gl_sync();
        real_gl_copy_tex2d(target, level, ifmt, x, y, w, h, border);
    }
}

VKS_EXPORT void VKAPI glClipPlane(GLenum plane, const GLdouble *eq)
{
    xform_serial++;
    LAZY(real_gl_clip_plane, fn_gl_clip_plane, "glClipPlane");
    dbg_event("ClipPlane 0x%x", plane);
    if (geometry_enabled && plane == 0x3000 && eq) {
        /* GL stores the plane in eye space: eq * inverse(current modelview) */
        float inv[16];
        int c;
        if (mat_invert(mat_model.m, inv)) {
            for (c = 0; c < 4; c++)
                clip0_eye[c] = (float)(eq[0] * inv[c * 4 + 0] +
                                       eq[1] * inv[c * 4 + 1] +
                                       eq[2] * inv[c * 4 + 2] +
                                       eq[3] * inv[c * 4 + 3]);
        }
    }
    if (real_gl_clip_plane && !gl_skip_state())
        real_gl_clip_plane(plane, eq);
}

VKS_EXPORT void VKAPI glStencilFunc(GLenum func, GLint ref, GLuint mask)
{
    state_serial++;
    LAZY(real_gl_stencil_func, fn_gl_stencil_func, "glStencilFunc");
    dbg_event("StencilFunc 0x%x ref=%d mask=0x%x", func, ref, mask);
    st_func = func;
    st_ref = ref;
    st_mask = mask;
    if (real_gl_stencil_func && !gl_skip_state())
        real_gl_stencil_func(func, ref, mask);
}

VKS_EXPORT void VKAPI glStencilOp(GLenum sf, GLenum zf, GLenum zp)
{
    state_serial++;
    LAZY(real_gl_stencil_op, fn_gl_stencil_op, "glStencilOp");
    dbg_event("StencilOp 0x%x 0x%x 0x%x", sf, zf, zp);
    st_sfail = sf;
    st_zfail = zf;
    st_zpass = zp;
    if (real_gl_stencil_op && !gl_skip_state())
        real_gl_stencil_op(sf, zf, zp);
}

VKS_EXPORT void VKAPI glColorMask(GLboolean r, GLboolean g, GLboolean b,
                                  GLboolean a)
{
    state_serial++;
    LAZY(real_gl_color_mask, fn_gl_color_mask, "glColorMask");
    dbg_event("ColorMask %d%d%d%d", r, g, b, a);
    color_mask_off = !(r || g || b || a);
    color_mask_rgba[0] = r;
    color_mask_rgba[1] = g;
    color_mask_rgba[2] = b;
    color_mask_rgba[3] = a;
    if (real_gl_color_mask && !gl_skip_state())
        real_gl_color_mask(r, g, b, a);
}

VKS_EXPORT void VKAPI glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    LAZY(real_gl_viewport, fn_gl_viewport, "glViewport");
    dbg_event("Viewport %d,%d %dx%d", x, y, w, h);
    if (real_gl_viewport)
        real_gl_viewport(x, y, w, h);
}

VKS_EXPORT void VKAPI glDepthFunc(GLenum func)
{
    state_serial++;
    LAZY(real_gl_depth_func, fn_gl_enum1, "glDepthFunc");
    dbg_event("DepthFunc 0x%x", func);
    if (func >= 0x200 && func <= 0x207)
        gl_depth_func = func;
    if (real_gl_depth_func && !gl_skip_state())
        real_gl_depth_func(func);
}

VKS_EXPORT void VKAPI glDepthMask(GLboolean flag)
{
    state_serial++;
    LAZY(real_gl_depth_mask, fn_gl_bool1, "glDepthMask");
    dbg_event("DepthMask %d", flag);
    depth_write_enabled = flag ? 1 : 0;
    if (real_gl_depth_mask && !gl_skip_state())
        real_gl_depth_mask(flag);
}

VKS_EXPORT void VKAPI glPolygonOffset(GLfloat factor, GLfloat units)
{
    state_serial++;
    LAZY(real_gl_polygon_offset, fn_gl_poly_offset, "glPolygonOffset");
    dbg_event("PolygonOffset factor=%.2f units=%.2f", factor, units);
    poly_offset_factor = factor;
    poly_offset_units = units;
    if (real_gl_polygon_offset && !gl_skip_state())
        real_gl_polygon_offset(factor, units);
}

VKS_EXPORT void VKAPI glCullFace(GLenum mode)
{
    LAZY(real_gl_cull_face, fn_gl_enum1, "glCullFace");
    dbg_event("CullFace 0x%x", mode);
    if (real_gl_cull_face)
        real_gl_cull_face(mode);
}

/* Push every tracked piece of state into OpenGL (see gl_skip_state). */
static void gl_resync_state(void)
{
    static const GLenum caps[6] = {GL_BLEND, GL_DEPTH_TEST, 0xbc0, 0xb90,
                                   0x8037, 0x3000};
    int on[6];
    int u, i;

    LAZY(real_gl_enable, fn_gl_enable, "glEnable");
    LAZY(real_gl_disable, fn_gl_disable, "glDisable");
    LAZY(real_gl_tex_envf, fn_gl_tex_envf, "glTexEnvf");
    LAZY(real_gl_blend_func, fn_gl_blend_func, "glBlendFunc");
    LAZY(real_gl_alpha_func, fn_gl_alpha_func, "glAlphaFunc");
    LAZY(real_gl_depth_func, fn_gl_enum1, "glDepthFunc");
    LAZY(real_gl_depth_mask, fn_gl_bool1, "glDepthMask");
    LAZY(real_gl_color_mask, fn_gl_color_mask, "glColorMask");
    LAZY(real_gl_stencil_func, fn_gl_stencil_func, "glStencilFunc");
    LAZY(real_gl_stencil_op, fn_gl_stencil_op, "glStencilOp");
    LAZY(real_gl_polygon_offset, fn_gl_poly_offset, "glPolygonOffset");
    LAZY(real_gl_clip_plane, fn_gl_clip_plane, "glClipPlane");
    if (!real_gl_active_texture_arb_resync)
        real_gl_active_texture_arb_resync =
            (fn_gl_active_texture)next_symbol("glActiveTextureARB");
    if (!real_gl_active_texture_resync)
        real_gl_active_texture_resync =
            (fn_gl_active_texture)next_symbol("glActiveTexture");
    if (!real_gl_enable || !real_gl_disable)
        return;

    /* per texture unit: enable + env mode / RGB scale */
    for (u = 1; u >= 0; u--) {
        fn_gl_active_texture at = real_gl_active_texture_arb_resync
                                      ? real_gl_active_texture_arb_resync
                                      : real_gl_active_texture_resync;
        if (at)
            at(GL_TEXTURE0_ENUM + u);
        else if (u)
            continue;
        (unit_tex_enabled[u] ? real_gl_enable : real_gl_disable)(GL_TEXTURE_2D);
        if (real_gl_tex_envf) {
            real_gl_tex_envf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
                             (float)unit_env_mode[u]);
            if (unit_env_mode[u] == GL_COMBINE_ENUM)
                real_gl_tex_envf(GL_TEXTURE_ENV, GL_RGB_SCALE_ENUM,
                                 unit_rgb_scale[u]);
        }
    }
    {
        fn_gl_active_texture at = real_gl_active_texture_arb_resync
                                      ? real_gl_active_texture_arb_resync
                                      : real_gl_active_texture_resync;
        if (at)
            at(GL_TEXTURE0_ENUM + active_unit);
    }

    on[0] = blend_enabled;
    on[1] = depth_test_enabled;
    on[2] = alpha_test_enabled;
    on[3] = stencil_test_enabled;
    on[4] = polygon_offset_enabled;
    on[5] = clip0_enabled;
    for (i = 0; i < 6; i++)
        (on[i] ? real_gl_enable : real_gl_disable)(caps[i]);

    if (real_gl_blend_func)
        real_gl_blend_func(cur_blend_src, cur_blend_dst);
    if (real_gl_alpha_func)
        real_gl_alpha_func(cur_alpha_func, cur_alpha_ref);
    if (real_gl_depth_func)
        real_gl_depth_func(gl_depth_func);
    if (real_gl_depth_mask)
        real_gl_depth_mask((GLboolean)depth_write_enabled);
    if (real_gl_color_mask)
        real_gl_color_mask(color_mask_rgba[0], color_mask_rgba[1],
                           color_mask_rgba[2], color_mask_rgba[3]);
    if (real_gl_stencil_func)
        real_gl_stencil_func(st_func, st_ref, st_mask);
    if (real_gl_stencil_op)
        real_gl_stencil_op(st_sfail, st_zfail, st_zpass);
    if (real_gl_polygon_offset)
        real_gl_polygon_offset(poly_offset_factor, poly_offset_units);

    vk_gl_resync_draw_state(real_gl_clip_plane);
}

void gl_sync(void)
{
    if (!gl_out_of_sync)
        return;
    gl_out_of_sync = 0;
    gl_resync_state();
}

void *vk_gl_state_substitute(const char *symbol, void *result)
{
    if (!strcmp(symbol, "glEnable")) return (void *)glEnable;
    if (!strcmp(symbol, "glDisable")) return (void *)glDisable;
    if (!strcmp(symbol, "glBindTexture")) return (void *)glBindTexture;
    if (!strcmp(symbol, "glPixelStorei")) return (void *)glPixelStorei;
    if (!strcmp(symbol, "glTexImage2D")) return (void *)glTexImage2D;
    if (!strcmp(symbol, "glTexSubImage2D")) return (void *)glTexSubImage2D;
    if (!strcmp(symbol, "glDeleteTextures")) return (void *)glDeleteTextures;
    if (!strcmp(symbol, "glCopyTexSubImage2D")) return (void *)glCopyTexSubImage2D;
    if (!strcmp(symbol, "glCopyTexImage2D")) return (void *)glCopyTexImage2D;
    if (!strcmp(symbol, "glClipPlane")) return (void *)glClipPlane;
    if (!strcmp(symbol, "glStencilFunc")) return (void *)glStencilFunc;
    if (!strcmp(symbol, "glStencilOp")) return (void *)glStencilOp;
    if (!strcmp(symbol, "glColorMask")) return (void *)glColorMask;
    if (!strcmp(symbol, "glViewport")) return (void *)glViewport;
    if (!strcmp(symbol, "glDepthFunc")) return (void *)glDepthFunc;
    if (!strcmp(symbol, "glDepthMask")) return (void *)glDepthMask;
    if (!strcmp(symbol, "glCullFace")) return (void *)glCullFace;
    if (!strcmp(symbol, "glPolygonOffset")) return (void *)glPolygonOffset;
    if (!strcmp(symbol, "glTexParameteri")) return (void *)glTexParameteri;
    if (!strcmp(symbol, "glTexParameterf")) return (void *)glTexParameterf;
    if (!strcmp(symbol, "glAlphaFunc")) return (void *)glAlphaFunc;
    if (!strcmp(symbol, "glTexEnvf")) return (void *)glTexEnvf;
    if (!strcmp(symbol, "glTexEnvi")) return (void *)glTexEnvi;
    if (!strcmp(symbol, "glBlendFunc")) return (void *)glBlendFunc;
    if (!strcmp(symbol, "glDepthRange")) return (void *)glDepthRange;
    if (!strcmp(symbol, "glBindFramebufferEXT")) return (void *)glBindFramebufferEXT;

    if (!strcmp(symbol, "glActiveTexture") && !real_gl_active_texture_resync)
        real_gl_active_texture_resync = (fn_gl_active_texture)result;
    if (!strcmp(symbol, "glActiveTextureARB") && !real_gl_active_texture_arb_resync)
        real_gl_active_texture_arb_resync = (fn_gl_active_texture)result;

#define SUBST_AS(sym, fn, real, type)                      \
    if (!strcmp(symbol, sym)) {                            \
        if (!(real))                                       \
            (real) = (type)result;                         \
        return (void *)fn;                                 \
    }
    SUBST_AS("glBindFramebuffer", vkdbg_glBindFramebuffer,
             real_gl_bind_framebuffer_core, fn_gl_bind_framebuffer)
    SUBST_AS("glFramebufferTexture2DEXT", vkdbg_glFramebufferTexture2DEXT,
             real_gl_fb_tex2d_ext, fn_gl_fb_tex2d)
    SUBST_AS("glFramebufferTexture2D", vkdbg_glFramebufferTexture2D,
             real_gl_fb_tex2d_core, fn_gl_fb_tex2d)
    SUBST_AS("glFramebufferRenderbufferEXT", vkdbg_glFramebufferRenderbufferEXT,
             real_gl_fb_rb_ext, fn_gl_fb_rb)
    SUBST_AS("glFramebufferRenderbuffer", vkdbg_glFramebufferRenderbuffer,
             real_gl_fb_rb_core, fn_gl_fb_rb)
#undef SUBST_AS
    return NULL;
}

#endif /* VKSKELETON_NO_GEOMETRY_WRAPPERS */
