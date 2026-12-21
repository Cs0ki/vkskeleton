/*
 * vk_batch.c - Immediate-mode vertex assembly, per-frame matrix cache,
 * opaque world brush polygon batching and vertex array emission.
 */
#include "vk_internal.h"

draw_state_t ds;
vk_vertex_t im_vertices[IMMEDIATE_MAX_VERTICES];
size_t im_vertex_count;
GLenum im_mode;
int im_active;
int im_skip_gl;

uint32_t *frame_indices;   /* this slot's region of index_buffer */
size_t frame_index_count;
vk_vertex_t *frame_vertices;
size_t frame_vertex_count;
int frame_slot_ready;

frame_cmd_t frame_cmds_store[FRAMES_IN_FLIGHT][MAX_FRAME_CMDS];
frame_cmd_t *frame_cmds = frame_cmds_store[0];
uint32_t frame_cmd_count;

frame_batch_t frame_batches_store[FRAMES_IN_FLIGHT][MAX_FRAME_BATCHES];
frame_batch_t *frame_batches = frame_batches_store[0];
uint32_t frame_batch_count;

float frame_mats_store[FRAMES_IN_FLIGHT][MAX_FRAME_MATS][MAT_FLOATS];
float (*frame_mats)[MAT_FLOATS] = frame_mats_store[0];
uint32_t frame_mat_count;
uint32_t cur_draw_mat;

/* Exact-match matrix hash: world/modelentity draws alternate modelview
 * matrices, and the old "reuse the previous matrix" rule split batches. */
static uint32_t mat_hash_head_store[FRAMES_IN_FLIGHT][MAT_HASH_SIZE];
static uint32_t mat_hash_next_store[FRAMES_IN_FLIGHT][MAX_FRAME_MATS];
static uint32_t *mat_hash_head = mat_hash_head_store[0];
static uint32_t *mat_hash_next = mat_hash_next_store[0];
/* Buckets each slot filled last time, so reusing a slot clears only those
 * (clearing the whole 512 KiB head table every frame cost more than the
 * lookups it saved). */
static uint32_t mat_bucket_store[FRAMES_IN_FLIGHT][MAX_FRAME_MATS];
static uint32_t mat_bucket_count[FRAMES_IN_FLIGHT];

/* Opaque world brushes (GL_POLYGON) are collected per texture/state bucket
 * for a run of consecutive world draws, then flushed as one indexed Vulkan
 * draw per bucket. */
static world_bucket_t world_buckets[MAX_WORLD_BUCKETS];
static uint32_t world_bucket_heads[WORLD_BUCKET_HASH_SIZE];
static uint32_t world_bucket_count;
static uint32_t world_bucket_cursor[MAX_WORLD_BUCKETS];
static world_tri_t world_tris[FRAME_MAX_INDICES / 3];
static size_t world_tri_count;
unsigned world_staged_batches;
unsigned world_staged_tris;
unsigned world_staged_draws;
int world_batch_enabled = 1;
int shader_spec_enabled = 1;

float last_proj_tan[4];   /* game side: last perspective projection */
float last_persp_proj[16]; /* ... and the matrix (0 until seen) */

float cur_u, cur_v;
float cur_u2, cur_v2;
float cur_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};

static uint32_t cur_draw_base; /* first vertex of the current draw */
static frame_batch_t *cur_batch;
static int logged_unsupported_primitive;

static void reset_world_batches(void)
{
    world_tri_count = 0;
    world_bucket_count = 0;
    memset(world_bucket_heads, 0, sizeof(world_bucket_heads));
}

/* Empty the matrix hash of the slot being (re)started.  Must accompany every
 * frame_mat_count reset, or a lookup could return an index past the count. */
static void mat_hash_clear(int slot)
{
    uint32_t k;
    for (k = 0; k < mat_bucket_count[slot]; k++)
        mat_hash_head_store[slot][mat_bucket_store[slot][k]] = 0;
    mat_bucket_count[slot] = 0;
}

void reset_frame_state(void)
{
    mat_hash_clear(cur_frame);
    frame_vertex_count = 0;
    frame_index_count = 0;
    frame_batch_count = 0;
    frame_cmd_count = 0;
    frame_mat_count = 0;
    reset_world_batches();
    frame_epoch++;
}

/* First geometry of a frame: wait until the GPU is done with this slot's
 * vertex region (frame submitted FRAMES_IN_FLIGHT frames ago). */
int frame_slot_begin(void)
{
    if (frame_slot_ready)
        return 1;
    if (!vertex_map || !device)
        return 0;
    p_vkWaitForFences(device, 1, &frame_fences[cur_frame], VK_TRUE, UINT64_MAX);
    if (!index_map)
        return 0;
    frame_cmds = frame_cmds_store[cur_frame];
    frame_batches = frame_batches_store[cur_frame];
    frame_mats = frame_mats_store[cur_frame];
    mat_hash_head = mat_hash_head_store[cur_frame];
    mat_hash_next = mat_hash_next_store[cur_frame];
    frame_vertices = (vk_vertex_t *)((char *)vertex_map +
                                     (size_t)cur_frame * FRAME_VERTEX_BYTES);
    frame_indices = (uint32_t *)((char *)index_map +
                                 (size_t)cur_frame * FRAME_INDEX_BYTES);
    reset_frame_state();
    skin_ubo_used = 0;
    skin_lut_done = 0;
    if (skin_reset_pending)
        skin_cache_reset();
    frame_slot_ready = 1;
    return 1;
}

/* Extend the trailing draw batch if its state matches and its indices are
 * contiguous with frame_index_count; otherwise start a new batch. */
static frame_batch_t *acquire_draw_batch(uint32_t tex, uint32_t tex2,
                                         uint32_t mat, uint32_t pkey,
                                         uint32_t sref, float bias_s,
                                         float bias_c)
{
    frame_batch_t *b = frame_batch_count ? &frame_batches[frame_batch_count - 1]
                                         : NULL;
    if (b && b->tex == tex && b->tex2 == tex2 && b->mat == mat &&
        b->pkey == pkey && b->sref == sref && b->bias_s == bias_s &&
        b->bias_c == bias_c && b->skin_ubo == 0 &&
        b->first + b->count == frame_index_count && frame_cmd_count &&
        frame_cmds[frame_cmd_count - 1].type == FCMD_DRAW &&
        frame_cmds[frame_cmd_count - 1].a == frame_batch_count - 1)
        return b;
    if (frame_batch_count >= MAX_FRAME_BATCHES ||
        frame_cmd_count >= MAX_FRAME_CMDS) {
        note_frame_overflow();
        return NULL;
    }
    frame_cmds[frame_cmd_count].type = FCMD_DRAW;
    frame_cmds[frame_cmd_count].a = frame_batch_count;
    frame_cmd_count++;
    b = &frame_batches[frame_batch_count++];
    b->first = (uint32_t)frame_index_count;
    b->count = 0;
    b->tex = tex;
    b->tex2 = tex2;
    b->mat = mat;
    b->pkey = pkey;
    b->sref = sref;
    b->bias_s = bias_s;
    b->bias_c = bias_c;
    b->skin_ubo = 0;
    return b;
}

/* Hash of a draw-matrix record: the folded MVP + clip plane (floats 0..19)
 * and the depth range (52, 53).  Projection/modelview copies are left out;
 * lookups memcmp the whole record, so a collision only costs a compare.
 * Two independent multiply lanes: the old byte-wise FNV over all 224 bytes
 * was a chain of 224 dependent multiplies on every matrix change. */
static uint32_t hash_mat_record(const float *o)
{
    uint32_t w[22], h0 = 0x9e3779b9u, h1 = 0x85ebca6bu, h;
    int i;

    memcpy(w, o, 20 * sizeof(float));
    memcpy(w + 20, o + 52, 2 * sizeof(float));
    for (i = 0; i < 22; i += 2) {
        h0 = (h0 ^ w[i]) * 0x01000193u;
        h1 = (h1 ^ w[i + 1]) * 0x5bd1e995u;
    }
    h = h0 ^ (h1 >> 13) ^ (h1 << 19);
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h;
}

/* Find or create the bucket for the current world brush's texture/state
 * chain.  Only depth-writing opaque brushes without stencil or depth bias are
 * staged, so (tex, tex2, mat, pkey) uniquely identifies the chain. */
static uint32_t world_bucket_lookup(void)
{
    uint32_t h, idx, i;
    world_bucket_t *b;

    if (world_bucket_count >= MAX_WORLD_BUCKETS)
        flush_world_batches();
    h = ds.tex * 2654435761u ^ ds.tex2 * 2246822519u ^
        cur_draw_mat * 3266489917u ^ ds.pkey * 668265263u;
    idx = (h ^ (h >> 16)) & (WORLD_BUCKET_HASH_SIZE - 1);
    for (i = world_bucket_heads[idx]; i; i = world_buckets[i - 1].next) {
        b = &world_buckets[i - 1];
        if (b->tex == ds.tex && b->tex2 == ds.tex2 &&
            b->mat == cur_draw_mat && b->pkey == ds.pkey)
            return i - 1;
    }
    b = &world_buckets[world_bucket_count];
    b->next = world_bucket_heads[idx];
    b->count = 0;
    b->tex = ds.tex;
    b->tex2 = ds.tex2;
    b->mat = cur_draw_mat;
    b->pkey = ds.pkey;
    world_bucket_heads[idx] = world_bucket_count + 1;
    world_staged_batches++;
    return world_bucket_count++;
}

static void world_stage_polygon(void)
{
    size_t tris = im_vertex_count - 2, i;
    uint32_t bucket;

    if (world_tri_count + tris > FRAME_MAX_INDICES / 3) {
        note_frame_overflow();
        return;
    }
    bucket = world_bucket_lookup();
    for (i = 2; i < im_vertex_count; i++) {
        world_tri_t *t = &world_tris[world_tri_count++];
        t->bucket = bucket;
        t->a = cur_draw_base;
        t->b = cur_draw_base + (uint32_t)(i - 1);
        t->c = cur_draw_base + (uint32_t)i;
    }
    world_buckets[bucket].count += (uint32_t)tris * 3;
    world_staged_tris += (unsigned)tris;
    world_staged_draws++;
}

/* Emit the staged world pass: one index range and one Vulkan draw per chain.
 * Must run before any non-world draw, clear, copy or frame submit so replay
 * order stays correct. */
void flush_world_batches(void)
{
    uint32_t i, total, next;
    size_t t;

    if (!world_tri_count)
        return;
    total = (uint32_t)world_tri_count * 3;
    if (frame_index_count + total > FRAME_MAX_INDICES ||
        frame_batch_count + world_bucket_count > MAX_FRAME_BATCHES ||
        frame_cmd_count + world_bucket_count > MAX_FRAME_CMDS) {
        note_frame_overflow();
        reset_world_batches();
        return;
    }
    next = (uint32_t)frame_index_count;
    for (i = 0; i < world_bucket_count; i++) {
        world_bucket_cursor[i] = next;
        next += world_buckets[i].count;
    }
    for (t = 0; t < world_tri_count; t++) {
        const world_tri_t *tri = &world_tris[t];
        uint32_t *dst = &frame_indices[world_bucket_cursor[tri->bucket]];
        dst[0] = tri->a;
        dst[1] = tri->b;
        dst[2] = tri->c;
        world_bucket_cursor[tri->bucket] += 3;
    }
    for (i = 0; i < world_bucket_count; i++) {
        const world_bucket_t *b = &world_buckets[i];
        frame_batch_t *fb = acquire_draw_batch(b->tex, b->tex2, b->mat,
                                               b->pkey, 0, 0.0f, 0.0f);
        if (!fb)
            break;
        fb->count += b->count;
        frame_index_count += b->count;
    }
    reset_world_batches();
}

/* GL clip space -> Vulkan clip space, folded into the draw's matrix:
 *   y' = -y                      (GL origin bottom-left, Vulkan top-left)
 *   z' = n*w + (f-n)*(z+w)/2     (GL clip z in [-w,w] -> glDepthRange [n,f],
 *                                 inside Vulkan's [0,w]) */
void fix_clip(const float *m, float a, float b, float *o)
{
    int c;
    for (c = 0; c < 4; c++) {
        o[c * 4 + 0] = m[c * 4 + 0];
        o[c * 4 + 1] = -m[c * 4 + 1];
        o[c * 4 + 2] = a * m[c * 4 + 2] + b * m[c * 4 + 3];
        o[c * 4 + 3] = m[c * 4 + 3];
    }
}

/* Returns a per-frame matrix index, reusing any identical matrix already
 * recorded this frame. */
static uint32_t frame_matrix_for_draw(void)
{
    float o[MAT_FLOATS];
    float a = (depth_range_far - depth_range_near) * 0.5f;
    float b = (depth_range_far + depth_range_near) * 0.5f;
    int c;

    fix_clip(mat_mvp.m, a, b, o);
    memcpy(o + 20, mat_proj.m, 16 * sizeof(float));
    memcpy(o + 36, mat_model.m, 16 * sizeof(float));
    o[52] = a;
    o[53] = b;
    o[54] = o[55] = 0.0f;
    /* glClipPlane: the eye-space plane, expressed in this draw's object
     * space (plane_obj = plane_eye * ModelView), so the vertex shader can
     * use the untransformed position: gl_ClipDistance = dot(plane, pos). */
    if (clip0_enabled) {
        const float *mv = mat_model.m;
        for (c = 0; c < 4; c++)
            o[16 + c] = clip0_eye[0] * mv[c * 4 + 0] +
                        clip0_eye[1] * mv[c * 4 + 1] +
                        clip0_eye[2] * mv[c * 4 + 2] +
                        clip0_eye[3] * mv[c * 4 + 3];
    } else {
        o[16] = o[17] = o[18] = 0.0f;
        o[19] = 1.0f; /* distance 1 for every vertex: nothing clipped */
    }
    {
        uint32_t idx = hash_mat_record(o) & (MAT_HASH_SIZE - 1);
        uint32_t i;
        for (i = mat_hash_head[idx]; i; i = mat_hash_next[i - 1]) {
            if (!memcmp(frame_mats[i - 1], o, sizeof(o)))
                return i - 1;
        }
        if (frame_mat_count >= MAX_FRAME_MATS)
            return ~0u;
        memcpy(frame_mats[frame_mat_count], o, sizeof(o));
        if (!mat_hash_head[idx])
            mat_bucket_store[cur_frame][mat_bucket_count[cur_frame]++] = idx;
        mat_hash_next[frame_mat_count] = mat_hash_head[idx];
        mat_hash_head[idx] = frame_mat_count + 1;
        return frame_mat_count++;
    }
}

/* ia, ib, ic index im_vertices[].  No CPU transform or clipping: the vertex
 * shader applies the draw's matrix and the GPU clips and divides. */
static void emit_tri(size_t ia, size_t ib, size_t ic)
{
    uint32_t *dst;

    if (frame_index_count + 3 > FRAME_MAX_INDICES) {
        note_frame_overflow();
        return;
    }
    if (!cur_batch) {
        cur_batch = acquire_draw_batch(ds.tex, ds.tex2, cur_draw_mat, ds.pkey,
                                       ds.sref, ds.bias_s, ds.bias_c);
        if (!cur_batch)
            return;
    }
    dst = &frame_indices[frame_index_count];
    dst[0] = cur_draw_base + (uint32_t)ia;
    dst[1] = cur_draw_base + (uint32_t)ib;
    dst[2] = cur_draw_base + (uint32_t)ic;
    frame_index_count += 3;
    cur_batch->count += 3;
}

/* Only depth-writing opaque brushes are reordered.  Blended, stencil,
 * clipped, offset and depth-disabled polygons keep their exact GL order. */
static int world_polygon_stageable(void)
{
    return ds.world_stageable && im_mode == GL_POLYGON;
}

void append_geometry(void)
{
    int stage_world;
    size_t i;

    if (!geometry_enabled || current_framebuffer != 0 ||
        !im_active || im_vertex_count < 3)
        return;

    if (color_mask_off && debug_enabled)
        dbg_event("draw colormask off (stencil-only) prim=0x%x n=%u st=%d "
                  "func=0x%x ref=%d", im_mode, (unsigned)im_vertex_count,
                  stencil_test_enabled, st_func, st_ref);
    /* Staged world polygons must flush before another primitive type or a
     * non-opaque brush changes draw order. */
    stage_world = world_polygon_stageable();
    if (!stage_world)
        flush_world_batches();
    if (!frame_slot_begin() || !draw_matrix_ready())
        return;
    if (frame_vertex_count + im_vertex_count > FRAME_MAX_VERTICES) {
        note_frame_overflow();
        return;
    }

    cur_draw_base = (uint32_t)frame_vertex_count;
    memcpy(&frame_vertices[frame_vertex_count], im_vertices,
           im_vertex_count * sizeof(vk_vertex_t));
    frame_vertex_count += im_vertex_count;

    if (stage_world) {
        world_stage_polygon();
        return;
    }

    cur_batch = NULL;
    switch (im_mode) {
    case GL_TRIANGLES:
        for (i = 0; i + 2 < im_vertex_count; i += 3)
            emit_tri(i, i + 1, i + 2);
        break;
    case GL_TRIANGLE_STRIP:
        for (i = 2; i < im_vertex_count; i++) {
            if ((i & 1) == 0)
                emit_tri(i - 2, i - 1, i);
            else
                emit_tri(i - 1, i - 2, i);
        }
        break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        for (i = 2; i < im_vertex_count; i++)
            emit_tri(0, i - 1, i);
        break;
    case GL_QUADS:
        for (i = 0; i + 3 < im_vertex_count; i += 4) {
            emit_tri(i, i + 1, i + 2);
            emit_tri(i, i + 2, i + 3);
        }
        break;
    case GL_QUAD_STRIP:
        for (i = 2; i + 1 < im_vertex_count; i += 2) {
            emit_tri(i - 2, i - 1, i);
            emit_tri(i - 1, i + 1, i);
        }
        break;
    default:
        if (!logged_unsupported_primitive) {
            logged_unsupported_primitive = 1;
            logf_msg("vkskeleton: unsupported primitive 0x%x (skipped)\n",
                     (unsigned)im_mode);
        }
        break;
    }
}

/* The current GL matrices as this frame's draw matrix (cur_draw_mat).
 * Returns 0 (overflow logged) when the matrix table is full. */
int draw_matrix_ready(void)
{
    static unsigned done_xform, done_epoch;

    if (done_xform != xform_serial || done_epoch != frame_epoch ||
        cur_draw_mat == ~0u) {
        mat_mul(&mat_mvp, &mat_proj, &mat_model);
        cur_draw_mat = frame_matrix_for_draw();
        if (mat_proj.m[11] < -0.5f && mat_proj.m[0] != 0.0f &&
            mat_proj.m[5] != 0.0f) {
            /* glFrustum: tangents of the left/right/down/up planes */
            const float *m = mat_proj.m;
            last_proj_tan[0] = (m[8] - 1.0f) / m[0];
            last_proj_tan[1] = (m[8] + 1.0f) / m[0];
            last_proj_tan[2] = (m[9] - 1.0f) / m[5];
            last_proj_tan[3] = (m[9] + 1.0f) / m[5];
            memcpy(last_persp_proj, m, sizeof(last_persp_proj));
        }
        done_xform = xform_serial;
        done_epoch = frame_epoch;
    }
    if (cur_draw_mat == ~0u) {
        note_frame_overflow();
        return 0;
    }
    return 1;
}

static uint32_t resolve_unit_texture(int unit)
{
    vk_texture_t *tex;

    if (!unit_tex_enabled[unit] || !unit_texture[unit])
        return 0;
    tex = get_texture_slot(unit_texture[unit], 0);
    return (tex && tex->desc_set && tex->valid)
               ? (uint32_t)(tex - vk_textures)
               : 0;
}

void compute_draw_state(void)
{
    static unsigned done_serial;
    int blend;

    if (done_serial == state_serial)
        return; /* nothing changed since the previous draw */
    done_serial = state_serial;

    ds.tex = resolve_unit_texture(0);
    ds.tex2 = resolve_unit_texture(1);
    ds.replace = unit_tex_enabled[0] && unit_texture[0] &&
                 unit_env_mode[0] == GL_REPLACE;
    ds.scale = 1.0f;
    if (unit_tex_enabled[0] && unit_texture[0] &&
        unit_env_mode[0] == GL_COMBINE_ENUM)
        ds.scale *= unit_rgb_scale[0];
    if (unit_tex_enabled[1] && unit_texture[1] &&
        unit_env_mode[1] == GL_COMBINE_ENUM)
        ds.scale *= unit_rgb_scale[1];

    blend = blend_mode_from_state();
    alpha_params_for_state(&ds.alpha_ref, &ds.alpha_func);
    ds.pkey = pipeline_key(blend);
    if (shader_spec_enabled) {
        if (ds.tex2)
            ds.pkey |= PKEY_TEX2;
        if (ds.alpha_ref >= 0.0f)
            ds.pkey |= PKEY_ALPHA_TEST;
    }
    if (ds.pkey & PKEY_DEPTH_BIAS) {
        ds.bias_s = poly_offset_factor;
        ds.bias_c = poly_offset_units;
    } else {
        ds.bias_s = ds.bias_c = 0.0f;
    }
    ds.sref = stencil_test_enabled ? (uint32_t)st_ref : 0u;
    ds.world_stageable = world_batch_enabled && blend == BLEND_OPAQUE &&
                         depth_test_enabled && depth_write_enabled &&
                         !stencil_test_enabled && !color_mask_off &&
                         !clip0_enabled && !polygon_offset_enabled;
}

/* GoldSrc's HUD, console and text rendering use interleaved client arrays:
 * 2 floats UV at offset 0, 2 floats XY at offset 8, stride 16, GL_QUADS. */
void emit_array_geometry(GLenum mode, GLint first, GLsizei count)
{
    const unsigned char *vbase;
    const unsigned char *tbase;
    size_t vstride, tstride;
    GLint i;
    float saved_color[4];
    const unsigned char *cbase = (const unsigned char *)color_array_ptr;
    size_t csize = color_array_type == GL_UNSIGNED_BYTE ? 1 : sizeof(float);
    size_t cstride = color_array_stride
                         ? (size_t)color_array_stride
                         : csize * (size_t)color_array_size;
    int use_color = color_array_enabled && cbase &&
                    (color_array_size == 3 || color_array_size == 4) &&
                    (color_array_type == GL_FLOAT ||
                     color_array_type == GL_UNSIGNED_BYTE);

    if (!geometry_enabled || current_framebuffer != 0)
        return;
    if (!vertex_array_enabled || !vertex_array_ptr ||
        vertex_array_type != GL_FLOAT || vertex_array_size < 2)
        return;
    if (first < 0 || count <= 0 ||
        (size_t)count > IMMEDIATE_MAX_VERTICES - im_vertex_count)
        return;

    vbase = (const unsigned char *)vertex_array_ptr;
    tbase = (const unsigned char *)texcoord_array_ptr;
    vstride = vertex_array_stride
                  ? (size_t)vertex_array_stride
                  : sizeof(float) * (size_t)vertex_array_size;
    tstride = texcoord_array_stride
                  ? (size_t)texcoord_array_stride
                  : sizeof(float) * (size_t)texcoord_array_size;

    im_mode = mode;
    im_vertex_count = 0;
    im_active = 1;
    compute_draw_state();

    memcpy(saved_color, cur_color, sizeof(saved_color));
    for (i = 0; i < count; i++) {
        const float *vp;
        const float *tp = NULL;

        if (use_color) {
            const unsigned char *cp = cbase + (size_t)(first + i) * cstride;
            int c;
            for (c = 0; c < color_array_size; c++)
                cur_color[c] = color_array_type == GL_FLOAT
                                   ? ((const float *)cp)[c]
                                   : cp[c] / 255.0f;
            if (color_array_size == 3)
                cur_color[3] = 1.0f;
        }
        vp = (const float *)(vbase + (size_t)(first + i) * vstride);
        if (texcoord_array_enabled && tbase &&
            texcoord_array_type == GL_FLOAT && texcoord_array_size >= 2) {
            tp = (const float *)(tbase + (size_t)(first + i) * tstride);
        }
        cur_u = tp ? tp[0] : 0.0f;
        cur_v = tp ? tp[1] : 0.0f;
        push_im_vertex(vp[0], vp[1],
                       vertex_array_size >= 3 ? vp[2] : 0.0f);
    }
    if (use_color)
        memcpy(cur_color, saved_color, sizeof(saved_color));

    append_geometry();
    im_active = 0;
    im_vertex_count = 0;
}
