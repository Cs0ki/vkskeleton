/*
 * vk_math.c - GL matrix stacks and 4x4 column-major matrix operations.
 */
#include "vk_internal.h"

mat4 mat_model;
mat4 mat_proj;
mat4 mat_texture;
mat4 mat_color;
mat4 mat_mvp;
mat4 stack_model[32];
mat4 stack_proj[32];
mat4 stack_texture[32];
mat4 stack_color[32];
int sp_model;
int sp_proj;
int sp_texture;
int sp_color;
GLenum matrix_mode = GL_MODELVIEW;

mat4 *current_matrix(void)
{
    switch (matrix_mode) {
    case GL_PROJECTION:
        return &mat_proj;
    case GL_TEXTURE:
        return &mat_texture;
    case GL_COLOR:
        return &mat_color;
    default:
        return &mat_model;
    }
}

mat4 *current_stack(void)
{
    switch (matrix_mode) {
    case GL_PROJECTION:
        return stack_proj;
    case GL_TEXTURE:
        return stack_texture;
    case GL_COLOR:
        return stack_color;
    default:
        return stack_model;
    }
}

int *current_stack_ptr(void)
{
    switch (matrix_mode) {
    case GL_PROJECTION:
        return &sp_proj;
    case GL_TEXTURE:
        return &sp_texture;
    case GL_COLOR:
        return &sp_color;
    default:
        return &sp_model;
    }
}

/* General 4x4 inverse (column-major, cofactor expansion). Returns 0 if
 * singular. */
int mat_invert(const float *m, float *out)
{
    float inv[16], det;
    int i;

    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] +
             m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] -
             m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] +
             m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] -
              m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] -
             m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] +
             m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] -
             m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] +
              m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] +
             m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] -
             m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] +
              m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] -
              m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] -
             m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] +
             m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] -
              m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] +
              m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (det == 0.0f)
        return 0;
    det = 1.0f / det;
    for (i = 0; i < 16; i++)
        out[i] = inv[i] * det;
    return 1;
}

void mat_translate(mat4 *m, float x, float y, float z)
{
    mat4 t;
    mat_identity(&t);
    t.m[12] = x;
    t.m[13] = y;
    t.m[14] = z;
    mat_mul(m, m, &t);
}

void mat_scale(mat4 *m, float x, float y, float z)
{
    mat4 t;
    mat_identity(&t);
    t.m[0] = x;
    t.m[5] = y;
    t.m[10] = z;
    mat_mul(m, m, &t);
}

void mat_rotate(mat4 *m, float angle, float x, float y, float z)
{
    float len = sqrtf(x * x + y * y + z * z);
    float c, s, t, rad;
    mat4 r;

    if (len <= 0.0f)
        return;
    x /= len;
    y /= len;
    z /= len;
    rad = angle * (float)M_PI / 180.0f;
    c = cosf(rad);
    s = sinf(rad);
    t = 1.0f - c;

    memset(&r, 0, sizeof(r));
    r.m[0] = t * x * x + c;
    r.m[1] = t * x * y + s * z;
    r.m[2] = t * x * z - s * y;
    r.m[4] = t * x * y - s * z;
    r.m[5] = t * y * y + c;
    r.m[6] = t * y * z + s * x;
    r.m[8] = t * x * z + s * y;
    r.m[9] = t * y * z - s * x;
    r.m[10] = t * z * z + c;
    r.m[15] = 1.0f;
    mat_mul(m, m, &r);
}

void mat_ortho(mat4 *m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
               GLdouble n, GLdouble f)
{
    mat4 o;

    memset(&o, 0, sizeof(o));
    o.m[0] = (float)(2.0 / (r - l));
    o.m[5] = (float)(2.0 / (t - b));
    o.m[10] = (float)(-2.0 / (f - n));
    o.m[12] = (float)(-(r + l) / (r - l));
    o.m[13] = (float)(-(t + b) / (t - b));
    o.m[14] = (float)(-(f + n) / (f - n));
    o.m[15] = 1.0f;
    mat_mul(m, m, &o);
}

void mat_frustum(mat4 *m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
                 GLdouble n, GLdouble f)
{
    mat4 o;

    memset(&o, 0, sizeof(o));
    o.m[0] = (float)(2.0 * n / (r - l));
    o.m[5] = (float)(2.0 * n / (t - b));
    o.m[8] = (float)((r + l) / (r - l));
    o.m[9] = (float)((t + b) / (t - b));
    o.m[10] = (float)(-(f + n) / (f - n));
    o.m[11] = -1.0f;
    o.m[14] = (float)(-2.0 * f * n / (f - n));
    mat_mul(m, m, &o);
}
