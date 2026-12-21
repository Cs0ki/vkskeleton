/*
 * vk_gl_draw.c - Intercepted OpenGL clear, immediate-mode geometry,
 * multitexture coordinates, matrix stack and vertex-array draw hooks.
 */
#include "vk_internal.h"

int vertex_array_enabled;
int texcoord_array_enabled;
int color_array_enabled;
GLint vertex_array_size = 2;
GLenum vertex_array_type = GL_FLOAT;
GLsizei vertex_array_stride;
const void *vertex_array_ptr;
GLint texcoord_array_size = 2;
GLenum texcoord_array_type = GL_FLOAT;
GLsizei texcoord_array_stride;
const void *texcoord_array_ptr;
GLint color_array_size = 4;
GLenum color_array_type = GL_FLOAT;
GLsizei color_array_stride;
const void *color_array_ptr;

static fn_gl_clear real_gl_clear;
static fn_gl_clear_color real_gl_clear_color;
static fn_gl_begin real_gl_begin;
static fn_gl_end real_gl_end;
static fn_gl_vertex2f real_gl_vertex2f;
static fn_gl_vertex3f real_gl_vertex3f;
static fn_gl_vertex3fv real_gl_vertex3fv;
static fn_gl_vertex3i real_gl_vertex3i;
static fn_gl_texcoord2f real_gl_texcoord2f;
static fn_gl_color3f real_gl_color3f;
static fn_gl_color4f real_gl_color4f;
static fn_gl_color3ubv real_gl_color3ubv;
static fn_gl_color4ub real_gl_color4ub;
static fn_gl_color4ubv real_gl_color4ubv;
static fn_gl_matrix_mode real_gl_matrix_mode;
static fn_gl_void real_gl_load_identity;
static fn_gl_void real_gl_push_matrix;
static fn_gl_void real_gl_pop_matrix;
static fn_gl_translate real_gl_translatef;
static fn_gl_rotate real_gl_rotatef;
static fn_gl_translate real_gl_scalef;
static fn_gl_ortho real_gl_ortho;
static fn_gl_ortho real_gl_frustum;
static fn_gl_load_matrix real_gl_load_matrixf;
static fn_gl_client_state real_gl_enable_client_state;
static fn_gl_client_state real_gl_disable_client_state;
static fn_gl_array_pointer real_gl_vertex_pointer;
static fn_gl_array_pointer real_gl_tex_coord_pointer;
static fn_gl_array_pointer real_gl_color_pointer;
static fn_gl_draw_arrays real_gl_draw_arrays;
static fn_gl_active_texture real_gl_active_texture;
static fn_gl_active_texture real_gl_active_texture_arb;
static fn_gl_multi_texcoord2f real_gl_multi_texcoord2f;
static fn_gl_multi_texcoord2f real_gl_multi_texcoord2f_arb;
static fn_gl_multi_texcoord2fv real_gl_multi_texcoord2fv;
static fn_gl_multi_texcoord2fv real_gl_multi_texcoord2fv_arb;

VKS_EXPORT void VKAPI glClearColor(GLclampf r, GLclampf g, GLclampf b,
                                   GLclampf a)
{
    if (!real_gl_clear_color)
        real_gl_clear_color =
            (fn_gl_clear_color)next_symbol("glClearColor");
    clear_color[0] = r;
    clear_color[1] = g;
    clear_color[2] = b;
    clear_color[3] = a;
    if (real_gl_clear_color)
        real_gl_clear_color(r, g, b, a);
}

VKS_EXPORT void VKAPI glClear(GLbitfield mask)
{
    if (!real_gl_clear)
        real_gl_clear = (fn_gl_clear)next_symbol("glClear");
    dbg_event("Clear mask=0x%x", (unsigned)mask);
    if (enabled && (mask & GL_COLOR_BUFFER_BIT)) {
        init_vulkan_captured();
        frame_has_clear = 1;
    }
    /* The render pass already clears at frame start; later clears (mirror
     * views clear depth between passes) are replayed in order.  Staged world
     * polys must be emitted before such a clear even if no earlier command
     * exists. */
    if (geometry_enabled && ready && !swapchain_dead &&
        current_framebuffer == 0 && frame_slot_ready) {
        flush_world_batches();
        if (frame_cmd_count && frame_cmd_count < MAX_FRAME_CMDS &&
            (mask & (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
                     GL_STENCIL_BUFFER_BIT))) {
            frame_cmd_t *c = &frame_cmds[frame_cmd_count++];
            c->type = FCMD_CLEAR;
            c->mask = mask;
            memcpy(c->color, clear_color, sizeof(c->color));
        }
    }
    /* GL's framebuffer is not shown while Vulkan presents */
#ifndef VKSKELETON_NO_GEOMETRY_WRAPPERS
    if (real_gl_clear && !(geometry_enabled && should_skip_gl_draw())) {
        gl_sync();
        real_gl_clear(mask);
    }
#else
    if (real_gl_clear)
        real_gl_clear(mask);
#endif
}

#ifndef VKSKELETON_NO_GEOMETRY_WRAPPERS

VKS_EXPORT void VKAPI glBegin(GLenum mode)
{
    if (!real_gl_begin)
        real_gl_begin = (fn_gl_begin)next_symbol("glBegin");
    if (geometry_enabled) {
        im_mode = mode;
        im_vertex_count = 0;
        im_active = 1;
        compute_draw_state();
    }
    im_skip_gl = geometry_enabled && should_skip_gl_draw();
    if (real_gl_begin && !im_skip_gl) {
        gl_sync();
        real_gl_begin(mode);
    }
}

VKS_EXPORT void VKAPI glEnd(void)
{
    if (!real_gl_end)
        real_gl_end = (fn_gl_end)next_symbol("glEnd");
    if (real_gl_end && !im_skip_gl)
        real_gl_end();
    im_skip_gl = 0;
    if (geometry_enabled) {
        append_geometry();
        im_active = 0;
        im_vertex_count = 0;
    }
}

VKS_EXPORT void VKAPI glVertex2f(GLfloat x, GLfloat y)
{
    if (!real_gl_vertex2f)
        real_gl_vertex2f = (fn_gl_vertex2f)next_symbol("glVertex2f");
    push_im_vertex(x, y, 0.0f);
    if (real_gl_vertex2f && !im_skip_gl)
        real_gl_vertex2f(x, y);
}

VKS_EXPORT void VKAPI glVertex3f(GLfloat x, GLfloat y, GLfloat z)
{
    if (!real_gl_vertex3f)
        real_gl_vertex3f = (fn_gl_vertex3f)next_symbol("glVertex3f");
    push_im_vertex(x, y, z);
    if (real_gl_vertex3f && !im_skip_gl)
        real_gl_vertex3f(x, y, z);
}

VKS_EXPORT void VKAPI glVertex3fv(const GLfloat *v)
{
    if (!real_gl_vertex3fv)
        real_gl_vertex3fv = (fn_gl_vertex3fv)next_symbol("glVertex3fv");
    if (v)
        push_im_vertex(v[0], v[1], v[2]);
    if (real_gl_vertex3fv && !im_skip_gl)
        real_gl_vertex3fv(v);
}

VKS_EXPORT void VKAPI glVertex3i(GLint x, GLint y, GLint z)
{
    if (!real_gl_vertex3i)
        real_gl_vertex3i = (fn_gl_vertex3i)next_symbol("glVertex3i");
    push_im_vertex((float)x, (float)y, (float)z);
    if (real_gl_vertex3i && !im_skip_gl)
        real_gl_vertex3i(x, y, z);
}

VKS_EXPORT void VKAPI glTexCoord2f(GLfloat s, GLfloat t)
{
    if (!real_gl_texcoord2f)
        real_gl_texcoord2f = (fn_gl_texcoord2f)next_symbol("glTexCoord2f");
    if (geometry_enabled) {
        cur_u = s;
        cur_v = t;
    }
    if (real_gl_texcoord2f && !im_skip_gl && !gl_skip_state())
        real_gl_texcoord2f(s, t);
}

VKS_EXPORT void VKAPI glColor3f(GLfloat r, GLfloat g, GLfloat b)
{
    if (!real_gl_color3f)
        real_gl_color3f = (fn_gl_color3f)next_symbol("glColor3f");
    if (geometry_enabled) {
        cur_color[0] = r;
        cur_color[1] = g;
        cur_color[2] = b;
        cur_color[3] = 1.0f;
    }
    if (real_gl_color3f && !im_skip_gl && !gl_skip_state())
        real_gl_color3f(r, g, b);
}

VKS_EXPORT void VKAPI glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    if (!real_gl_color4f)
        real_gl_color4f = (fn_gl_color4f)next_symbol("glColor4f");
    if (geometry_enabled) {
        cur_color[0] = r;
        cur_color[1] = g;
        cur_color[2] = b;
        cur_color[3] = a;
    }
    if (real_gl_color4f && !im_skip_gl && !gl_skip_state())
        real_gl_color4f(r, g, b, a);
}

VKS_EXPORT void VKAPI glColor3ubv(const GLubyte *v)
{
    if (!real_gl_color3ubv)
        real_gl_color3ubv = (fn_gl_color3ubv)next_symbol("glColor3ubv");
    if (geometry_enabled && v) {
        cur_color[0] = v[0] / 255.0f;
        cur_color[1] = v[1] / 255.0f;
        cur_color[2] = v[2] / 255.0f;
        cur_color[3] = 1.0f;
    }
    if (real_gl_color3ubv && !im_skip_gl && !gl_skip_state())
        real_gl_color3ubv(v);
}

VKS_EXPORT void VKAPI glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a)
{
    if (!real_gl_color4ub)
        real_gl_color4ub = (fn_gl_color4ub)next_symbol("glColor4ub");
    if (geometry_enabled) {
        cur_color[0] = r / 255.0f;
        cur_color[1] = g / 255.0f;
        cur_color[2] = b / 255.0f;
        cur_color[3] = a / 255.0f;
    }
    if (real_gl_color4ub && !im_skip_gl && !gl_skip_state())
        real_gl_color4ub(r, g, b, a);
}

VKS_EXPORT void VKAPI glColor4ubv(const GLubyte *v)
{
    if (!real_gl_color4ubv)
        real_gl_color4ubv = (fn_gl_color4ubv)next_symbol("glColor4ubv");
    if (geometry_enabled && v) {
        cur_color[0] = v[0] / 255.0f;
        cur_color[1] = v[1] / 255.0f;
        cur_color[2] = v[2] / 255.0f;
        cur_color[3] = v[3] / 255.0f;
    }
    if (real_gl_color4ubv && !im_skip_gl && !gl_skip_state())
        real_gl_color4ubv(v);
}

VKS_EXPORT void VKAPI glMatrixMode(GLenum mode)
{
    if (!real_gl_matrix_mode)
        real_gl_matrix_mode = (fn_gl_matrix_mode)next_symbol("glMatrixMode");
    if (geometry_enabled)
        matrix_mode = mode;
    if (real_gl_matrix_mode && !gl_skip_state())
        real_gl_matrix_mode(mode);
}

VKS_EXPORT void VKAPI glLoadIdentity(void)
{
    xform_serial++;
    if (!real_gl_load_identity)
        real_gl_load_identity = (fn_gl_void)next_symbol("glLoadIdentity");
    if (geometry_enabled)
        mat_identity(current_matrix());
    if (real_gl_load_identity && !gl_skip_state())
        real_gl_load_identity();
}

VKS_EXPORT void VKAPI glPushMatrix(void)
{
    if (!real_gl_push_matrix)
        real_gl_push_matrix = (fn_gl_void)next_symbol("glPushMatrix");
    if (geometry_enabled) {
        mat4 *stack = current_stack();
        int *sp = current_stack_ptr();
        if (*sp < 32)
            stack[(*sp)++] = *current_matrix();
    }
    if (real_gl_push_matrix && !gl_skip_state())
        real_gl_push_matrix();
}

VKS_EXPORT void VKAPI glPopMatrix(void)
{
    xform_serial++;
    if (!real_gl_pop_matrix)
        real_gl_pop_matrix = (fn_gl_void)next_symbol("glPopMatrix");
    if (geometry_enabled) {
        mat4 *stack = current_stack();
        int *sp = current_stack_ptr();
        if (*sp > 0)
            *current_matrix() = stack[--(*sp)];
    }
    if (real_gl_pop_matrix && !gl_skip_state())
        real_gl_pop_matrix();
}

VKS_EXPORT void VKAPI glTranslatef(GLfloat x, GLfloat y, GLfloat z)
{
    xform_serial++;
    if (!real_gl_translatef)
        real_gl_translatef =
            (fn_gl_translate)next_symbol("glTranslatef");
    if (geometry_enabled)
        mat_translate(current_matrix(), x, y, z);
    if (real_gl_translatef && !gl_skip_state())
        real_gl_translatef(x, y, z);
}

VKS_EXPORT void VKAPI glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
    xform_serial++;
    if (!real_gl_rotatef)
        real_gl_rotatef = (fn_gl_rotate)next_symbol("glRotatef");
    if (geometry_enabled)
        mat_rotate(current_matrix(), angle, x, y, z);
    if (real_gl_rotatef && !gl_skip_state())
        real_gl_rotatef(angle, x, y, z);
}

VKS_EXPORT void VKAPI glScalef(GLfloat x, GLfloat y, GLfloat z)
{
    xform_serial++;
    if (!real_gl_scalef)
        real_gl_scalef = (fn_gl_translate)next_symbol("glScalef");
    if (geometry_enabled)
        mat_scale(current_matrix(), x, y, z);
    if (real_gl_scalef && !gl_skip_state())
        real_gl_scalef(x, y, z);
}

VKS_EXPORT void VKAPI glOrtho(GLdouble left, GLdouble right, GLdouble bottom,
                              GLdouble top, GLdouble zNear, GLdouble zFar)
{
    xform_serial++;
    if (!real_gl_ortho)
        real_gl_ortho = (fn_gl_ortho)next_symbol("glOrtho");
    if (geometry_enabled)
        mat_ortho(current_matrix(), left, right, bottom, top, zNear, zFar);
    if (real_gl_ortho && !gl_skip_state())
        real_gl_ortho(left, right, bottom, top, zNear, zFar);
}

VKS_EXPORT void VKAPI glFrustum(GLdouble left, GLdouble right, GLdouble bottom,
                                GLdouble top, GLdouble zNear, GLdouble zFar)
{
    xform_serial++;
    if (!real_gl_frustum)
        real_gl_frustum = (fn_gl_frustum)next_symbol("glFrustum");
    if (geometry_enabled)
        mat_frustum(current_matrix(), left, right, bottom, top, zNear, zFar);
    if (real_gl_frustum && !gl_skip_state())
        real_gl_frustum(left, right, bottom, top, zNear, zFar);
}

VKS_EXPORT void VKAPI glLoadMatrixf(const GLfloat *m)
{
    xform_serial++;
    if (!real_gl_load_matrixf)
        real_gl_load_matrixf =
            (fn_gl_load_matrix)next_symbol("glLoadMatrixf");
    if (geometry_enabled && m)
        memcpy(current_matrix()->m, m, 16 * sizeof(float));
    if (real_gl_load_matrixf && !gl_skip_state())
        real_gl_load_matrixf(m);
}

/* ---------- multitexture (world surfaces: unit 0 = texture, 1 = lightmap) */

static void set_active_unit(GLenum texture)
{
    int unit = (int)texture - GL_TEXTURE0_ENUM;

    if (!geometry_enabled)
        return;
    if (unit < 0 || unit >= MAX_TEX_UNITS)
        unit = 0;
    active_unit = unit;
    cur_texture = unit_texture[unit];
}

static void set_multi_texcoord(GLenum target, float s, float t)
{
    int unit = (int)target - GL_TEXTURE0_ENUM;

    if (!geometry_enabled)
        return;
    if (unit == 0) {
        cur_u = s;
        cur_v = t;
    } else if (unit == 1) {
        cur_u2 = s;
        cur_v2 = t;
    }
}

VKS_EXPORT void VKAPI glActiveTexture(GLenum texture)
{
    if (!real_gl_active_texture)
        real_gl_active_texture =
            (fn_gl_active_texture)next_symbol("glActiveTexture");
    set_active_unit(texture);
    if (real_gl_active_texture)
        real_gl_active_texture(texture);
}

VKS_EXPORT void VKAPI glActiveTextureARB(GLenum texture)
{
    if (!real_gl_active_texture_arb)
        real_gl_active_texture_arb =
            (fn_gl_active_texture)next_symbol("glActiveTextureARB");
    set_active_unit(texture);
    if (real_gl_active_texture_arb)
        real_gl_active_texture_arb(texture);
}

VKS_EXPORT void VKAPI glMultiTexCoord2f(GLenum target, GLfloat s, GLfloat t)
{
    if (!real_gl_multi_texcoord2f)
        real_gl_multi_texcoord2f =
            (fn_gl_multi_texcoord2f)next_symbol("glMultiTexCoord2f");
    set_multi_texcoord(target, s, t);
    if (real_gl_multi_texcoord2f && !im_skip_gl && !gl_skip_state())
        real_gl_multi_texcoord2f(target, s, t);
}

VKS_EXPORT void VKAPI glMultiTexCoord2fARB(GLenum target, GLfloat s, GLfloat t)
{
    if (!real_gl_multi_texcoord2f_arb)
        real_gl_multi_texcoord2f_arb =
            (fn_gl_multi_texcoord2f)next_symbol("glMultiTexCoord2fARB");
    set_multi_texcoord(target, s, t);
    if (real_gl_multi_texcoord2f_arb && !im_skip_gl && !gl_skip_state())
        real_gl_multi_texcoord2f_arb(target, s, t);
}

VKS_EXPORT void VKAPI glMultiTexCoord2fv(GLenum target, const GLfloat *v)
{
    if (!real_gl_multi_texcoord2fv)
        real_gl_multi_texcoord2fv =
            (fn_gl_multi_texcoord2fv)next_symbol("glMultiTexCoord2fv");
    if (v)
        set_multi_texcoord(target, v[0], v[1]);
    if (real_gl_multi_texcoord2fv && !im_skip_gl && !gl_skip_state())
        real_gl_multi_texcoord2fv(target, v);
}

VKS_EXPORT void VKAPI glMultiTexCoord2fvARB(GLenum target, const GLfloat *v)
{
    if (!real_gl_multi_texcoord2fv_arb)
        real_gl_multi_texcoord2fv_arb =
            (fn_gl_multi_texcoord2fv)next_symbol("glMultiTexCoord2fvARB");
    if (v)
        set_multi_texcoord(target, v[0], v[1]);
    if (real_gl_multi_texcoord2fv_arb && !im_skip_gl && !gl_skip_state())
        real_gl_multi_texcoord2fv_arb(target, v);
}

VKS_EXPORT void VKAPI glEnableClientState(GLenum cap)
{
    if (!real_gl_enable_client_state)
        real_gl_enable_client_state =
            (fn_gl_client_state)next_symbol("glEnableClientState");
    if (geometry_enabled) {
        if (cap == GL_VERTEX_ARRAY)
            vertex_array_enabled = 1;
        else if (cap == GL_TEXTURE_COORD_ARRAY)
            texcoord_array_enabled = 1;
        else if (cap == GL_COLOR_ARRAY)
            color_array_enabled = 1;
    }
    if (real_gl_enable_client_state)
        real_gl_enable_client_state(cap);
}

VKS_EXPORT void VKAPI glDisableClientState(GLenum cap)
{
    if (!real_gl_disable_client_state)
        real_gl_disable_client_state =
            (fn_gl_client_state)next_symbol("glDisableClientState");
    if (geometry_enabled) {
        if (cap == GL_VERTEX_ARRAY)
            vertex_array_enabled = 0;
        else if (cap == GL_TEXTURE_COORD_ARRAY)
            texcoord_array_enabled = 0;
        else if (cap == GL_COLOR_ARRAY)
            color_array_enabled = 0;
    }
    if (real_gl_disable_client_state)
        real_gl_disable_client_state(cap);
}

VKS_EXPORT void VKAPI glVertexPointer(GLint size, GLenum type, GLsizei stride,
                                      const void *pointer)
{
    if (!real_gl_vertex_pointer)
        real_gl_vertex_pointer =
            (fn_gl_array_pointer)next_symbol("glVertexPointer");
    if (geometry_enabled) {
        vertex_array_size = size;
        vertex_array_type = type;
        vertex_array_stride = stride;
        vertex_array_ptr = pointer;
    }
    if (real_gl_vertex_pointer)
        real_gl_vertex_pointer(size, type, stride, pointer);
}

VKS_EXPORT void VKAPI glTexCoordPointer(GLint size, GLenum type, GLsizei stride,
                                        const void *pointer)
{
    if (!real_gl_tex_coord_pointer)
        real_gl_tex_coord_pointer =
            (fn_gl_array_pointer)next_symbol("glTexCoordPointer");
    if (geometry_enabled) {
        texcoord_array_size = size;
        texcoord_array_type = type;
        texcoord_array_stride = stride;
        texcoord_array_ptr = pointer;
    }
    if (real_gl_tex_coord_pointer)
        real_gl_tex_coord_pointer(size, type, stride, pointer);
}

VKS_EXPORT void VKAPI glColorPointer(GLint size, GLenum type, GLsizei stride,
                                     const GLvoid *pointer)
{
    if (!real_gl_color_pointer)
        real_gl_color_pointer =
            (fn_gl_array_pointer)next_symbol("glColorPointer");
    if (geometry_enabled) {
        color_array_size = size;
        color_array_type = type;
        color_array_stride = stride;
        color_array_ptr = pointer;
    }
    if (real_gl_color_pointer)
        real_gl_color_pointer(size, type, stride, pointer);
}

VKS_EXPORT void VKAPI glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (!real_gl_draw_arrays)
        real_gl_draw_arrays = (fn_gl_draw_arrays)next_symbol("glDrawArrays");
    if (geometry_enabled)
        emit_array_geometry(mode, first, count);
    if (real_gl_draw_arrays && !(geometry_enabled && should_skip_gl_draw())) {
        gl_sync();
        real_gl_draw_arrays(mode, first, count);
    }
}

void vk_gl_resync_draw_state(fn_gl_clip_plane real_clip_plane)
{
    LAZY(real_gl_matrix_mode, fn_gl_matrix_mode, "glMatrixMode");
    LAZY(real_gl_load_matrixf, fn_gl_load_matrix, "glLoadMatrixf");
    LAZY(real_gl_load_identity, fn_gl_void, "glLoadIdentity");
    LAZY(real_gl_color4f, fn_gl_color4f, "glColor4f");
    LAZY(real_gl_texcoord2f, fn_gl_texcoord2f, "glTexCoord2f");
    if (!real_gl_active_texture_arb && !real_gl_active_texture)
        real_gl_active_texture_arb =
            (fn_gl_active_texture)next_symbol("glActiveTextureARB");

    if (real_gl_matrix_mode && real_gl_load_matrixf) {
        real_gl_matrix_mode(GL_PROJECTION);
        real_gl_load_matrixf(mat_proj.m);
        real_gl_matrix_mode(GL_MODELVIEW);
        /* clip plane is given in eye space: load it under identity */
        if (real_gl_load_identity && real_clip_plane) {
            GLdouble eq[4];
            int i;
            real_gl_load_identity();
            for (i = 0; i < 4; i++)
                eq[i] = clip0_eye[i];
            real_clip_plane(0x3000, eq);
        }
        real_gl_load_matrixf(mat_model.m);
        real_gl_matrix_mode(matrix_mode);
    }
    if (real_gl_color4f)
        real_gl_color4f(cur_color[0], cur_color[1], cur_color[2], cur_color[3]);
    if (real_gl_texcoord2f)
        real_gl_texcoord2f(cur_u, cur_v);
}

void *vk_gl_draw_substitute(const char *symbol, void *result)
{
    if (!strcmp(symbol, "glBegin")) return (void *)glBegin;
    if (!strcmp(symbol, "glEnd")) return (void *)glEnd;
    if (!strcmp(symbol, "glVertex2f")) return (void *)glVertex2f;
    if (!strcmp(symbol, "glVertex3f")) return (void *)glVertex3f;
    if (!strcmp(symbol, "glVertex3fv")) return (void *)glVertex3fv;
    if (!strcmp(symbol, "glVertex3i")) return (void *)glVertex3i;
    if (!strcmp(symbol, "glTexCoord2f")) return (void *)glTexCoord2f;
    if (!strcmp(symbol, "glColor3f")) return (void *)glColor3f;
    if (!strcmp(symbol, "glColor4f")) return (void *)glColor4f;
    if (!strcmp(symbol, "glColor3ubv")) return (void *)glColor3ubv;
    if (!strcmp(symbol, "glColor4ub")) return (void *)glColor4ub;
    if (!strcmp(symbol, "glColor4ubv")) return (void *)glColor4ubv;
    if (!strcmp(symbol, "glMatrixMode")) return (void *)glMatrixMode;
    if (!strcmp(symbol, "glLoadIdentity")) return (void *)glLoadIdentity;
    if (!strcmp(symbol, "glPushMatrix")) return (void *)glPushMatrix;
    if (!strcmp(symbol, "glPopMatrix")) return (void *)glPopMatrix;
    if (!strcmp(symbol, "glTranslatef")) return (void *)glTranslatef;
    if (!strcmp(symbol, "glRotatef")) return (void *)glRotatef;
    if (!strcmp(symbol, "glScalef")) return (void *)glScalef;
    if (!strcmp(symbol, "glOrtho")) return (void *)glOrtho;
    if (!strcmp(symbol, "glFrustum")) return (void *)glFrustum;
    if (!strcmp(symbol, "glLoadMatrixf")) return (void *)glLoadMatrixf;
    if (!strcmp(symbol, "glEnableClientState")) return (void *)glEnableClientState;
    if (!strcmp(symbol, "glDisableClientState")) return (void *)glDisableClientState;
    if (!strcmp(symbol, "glVertexPointer")) return (void *)glVertexPointer;
    if (!strcmp(symbol, "glTexCoordPointer")) return (void *)glTexCoordPointer;
    if (!strcmp(symbol, "glColorPointer")) return (void *)glColorPointer;
    if (!strcmp(symbol, "glDrawArrays")) return (void *)glDrawArrays;

#define SUBST_REAL(name, real, type)                       \
    if (!strcmp(symbol, #name)) {                          \
        if (!(real))                                       \
            (real) = (type)result;                         \
        return (void *)name;                               \
    }
    SUBST_REAL(glActiveTexture, real_gl_active_texture, fn_gl_active_texture)
    SUBST_REAL(glActiveTextureARB, real_gl_active_texture_arb, fn_gl_active_texture)
    SUBST_REAL(glMultiTexCoord2f, real_gl_multi_texcoord2f, fn_gl_multi_texcoord2f)
    SUBST_REAL(glMultiTexCoord2fARB, real_gl_multi_texcoord2f_arb, fn_gl_multi_texcoord2f)
    SUBST_REAL(glMultiTexCoord2fv, real_gl_multi_texcoord2fv, fn_gl_multi_texcoord2fv)
    SUBST_REAL(glMultiTexCoord2fvARB, real_gl_multi_texcoord2fv_arb, fn_gl_multi_texcoord2fv)
#undef SUBST_REAL
    return NULL;
}

#endif /* VKSKELETON_NO_GEOMETRY_WRAPPERS */
