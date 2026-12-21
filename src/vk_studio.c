/*
 * vk_studio.c - Studio model interface hooks, GPU skinning cache & vertex
 * shader path, and CPU studio fast path.
 */
#include "vk_internal.h"

/* The engine hands client.so its studio function table (engine_studio_api_t,
 * common/r_studioint.h in the Sven Co-op 5.26 SDK) through
 * HUD_GetStudioModelInterface.  We wrap the model setup / draw entries so
 * studio models are preloaded into the GPU skinning buffers as soon as their
 * header is bound and always drawn directly through the studio hook. */
#define STUDIO_INTERFACE_VERSION 1
#define ESA_MOD_FOR_NAME 3
#define ESA_MOD_EXTRADATA 4
#define ESA_GET_CURRENT_ENTITY 6
#define ESA_GET_CVAR 11
#define ESA_GET_VIEW_INFO 12
#define ESA_GET_BONE_TRANSFORM 16
#define ESA_GET_LIGHT_TRANSFORM 17
#define ESA_STUDIO_SETUP_MODEL 20
#define ESA_STUDIO_SETUP_LIGHTING 24
#define ESA_STUDIO_DRAW_POINTS 25
#define ESA_STUDIO_SETUP_SKIN 29
#define ESA_GET_FORCE_FACE_FLAGS 33
#define ESA_STUDIO_SET_HEADER 35
#define ESA_SET_RENDER_MODEL 36

#define STUDIO_NF_FLATSHADE 0x0001u
#define STUDIO_NF_CHROME 0x0002u
#define STUDIO_NF_FULLBRIGHT 0x0004u
#define STUDIO_NF_ALPHA 0x0010u
#define STUDIO_NF_ADDITIVE 0x0020u
#define STUDIO_NF_MASKED 0x0040u
#define STUDIO_NF_UV_COORDS 0x80000000u
#define STUDIO_MAX_VERTS 65536
#define STUDIO_MAX_BONES 128
#define LIGHT_SLOTS 1025 /* (int)(illum * 4) in 0..1020, + fullbright */

typedef struct { unsigned char r, g, b; } sc_color24;
typedef struct { /* entity_state_t */
    int entityType, number; float msg_time; int messagenum;
    float origin[3], angles[3]; int modelindex, sequence; float frame;
    int colormap; short skin, solid; int effects; float scale;
    unsigned char eflags; int rendermode, renderamt; sc_color24 rendercolor;
    int renderfx, movetype; float animtime, framerate; int body;
    unsigned char controller[4], blending[4];
    float velocity[3], mins[3], maxs[3]; int aiment, owner;
    float friction, gravity; int team, playerclass, health, spectator;
    int weaponmodel, gaitsequence; float basevelocity[3];
    int usehull, oldbuttons, onground, iStepLeft; float flFallVelocity, fov;
    int weaponanim; float startpos[3], endpos[3], impacttime, starttime;
    int iuser1, iuser2, iuser3, iuser4; float fuser1, fuser2, fuser3, fuser4;
    float vuser1[3], vuser2[3], vuser3[3], vuser4[3];
} sc_entity_state_t;
/* cl_entity_t: int index; qboolean player; baseline; prevstate; curstate */
#define SC_ENT_CURSTATE (8 + 2 * sizeof(sc_entity_state_t))

typedef struct { int ambientlight, shadelight; float color[3]; float *plightvec; } sc_alight_t;
typedef void (*fn_studio_void)(void);
typedef void (*fn_studio_set_header)(void *);
typedef void (*fn_studio_set_render_model)(void *);
typedef void (*fn_studio_setup_model)(int, void **, void **);
typedef void *(*fn_studio_ptr)(void);
typedef void *(*fn_studio_mod_for_name)(const char *, int);
typedef void *(*fn_studio_mod_extradata)(void *);
typedef void *(*fn_studio_get_cvar)(const char *);
typedef void (*fn_studio_get_view_info)(float *, float *, float *, float *);
typedef void (*fn_studio_setup_lighting)(sc_alight_t *);
typedef void (*fn_studio_setup_skin)(void *, int);
typedef int (*fn_studio_int)(void);

fn_hud_get_studio_iface real_hud_get_studio_iface;
int studio_fast_enabled = 1;    /* VKSKELETON_STUDIO=0 disables */
int skin_lut_done;              /* this slot's light table written */
int skin_reset_pending;         /* cache full: reset at next frame start */
uint32_t skin_ubo_used;         /* bytes used in this frame slot's region */
unsigned studio_draw_calls;     /* StudioDrawPoints calls this frame */
unsigned studio_fast_calls;     /* draws taken by the fast path */
unsigned studio_gpu_calls;      /* model draws skinned on the GPU */
double studio_ns;               /* time inside StudioDrawPoints, this period */
const char *sf_names[SF_REASONS] = {
    "nosubmodel", "glpath", "blend", "input", "faceflags", "entity", "render",
    "texhdr", "sizes", "texflags", "bones", "tricmd", "unlearned"};
unsigned sf_count[SF_REASONS];

static fn_studio_void real_studio_draw_points;
static fn_studio_set_header real_studio_set_header;
static fn_studio_set_render_model real_studio_set_render_model;
static fn_studio_setup_model real_studio_setup_model;
static fn_studio_mod_for_name studio_mod_for_name;
static fn_studio_mod_extradata studio_mod_extradata;
static fn_studio_ptr studio_get_current_entity, studio_get_bone_transform,
    studio_get_light_transform;
static fn_studio_get_cvar studio_get_cvar;
static fn_studio_get_view_info studio_get_view_info;
static fn_studio_setup_lighting real_studio_setup_lighting;
static fn_studio_setup_skin studio_setup_skin;
static fn_studio_int studio_get_force_face_flags;
static const unsigned char *studio_hdr;        /* current studiohdr_t */
static void *studio_render_model;              /* current model_t */
static const unsigned char *studio_psubmodel;  /* from StudioSetupModel */
static int studio_bodypart = -1;               /* last StudioSetupModel arg */
static sc_alight_t studio_light;
static float light_table[LIGHT_SLOTS]; /* engine light gamma curve */
static unsigned char light_known[LIGHT_SLOTS];

static int rd_i(const unsigned char *p, int off)
{
    int v;
    memcpy(&v, p + off, 4);
    return v;
}

static float studio_cvar_float(const char *name, float def)
{
    const unsigned char *cv = studio_get_cvar ? studio_get_cvar(name) : NULL;
    float v = def;
    if (cv)
        memcpy(&v, cv + 12, 4); /* cvar_t.value */
    return v;
}

/* Populate light_table[] directly using GoldSrc's BuildGammaTable math
 * (gamma, lightgamma, brightness cvars), so studio models never need
 * validation draws to learn the light curve. */
static void studio_update_light_table(void)
{
    static float last_g = -1.0f, last_lg = -1.0f, last_br = -1.0f;
    float g = studio_cvar_float("gamma", 2.5f);
    float lg = studio_cvar_float("lightgamma", 2.5f);
    float br = studio_cvar_float("brightness", 0.0f);
    float g1, g3;
    int i;

    if (g < 1.8f) g = 1.8f;
    if (g > 3.0f) g = 3.0f;
    if (lg < 1.8f) lg = 1.8f;
    if (g == last_g && lg == last_lg && br == last_br && light_known[0])
        return;
    last_g = g;
    last_lg = lg;
    last_br = br;
    g1 = 1.0f / g;
    if (br <= 0.0f)
        g3 = 0.125f;
    else if (br > 1.0f)
        g3 = 0.05f;
    else
        g3 = 0.125f - br * br * 0.075f;
    for (i = 0; i < 1024; i++) {
        float f = powf((float)i / 1023.0f, lg), inf;
        int v;
        if (br > 1.0f)
            f *= br;
        if (f <= g3)
            inf = (f / g3) * 0.125f;
        else
            inf = 0.125f + ((f - g3) / (1.0f - g3)) * 0.875f;
        v = (int)(1023.0f * powf(inf, g1));
        if (v < 0) v = 0;
        if (v > 1023) v = 1023;
        light_table[i] = (float)v * (1.0f / 1023.0f);
        light_known[i] = 1;
    }
    light_table[LIGHT_SLOTS - 1] = 1.0f;
    light_known[LIGHT_SLOTS - 1] = 1;
    skin_lut_done = 0;
}

/* Resolve the texture studiohdr_t: either h itself, or the separate <model>T.mdl
 * when h->textureindex == 0 (like R_GetStudioTextureHeader / hw.so). */
#define STUDIO_TEXHDR_CACHE 256
static struct {
    const unsigned char *hdr;
    const unsigned char *thdr;
    char name[64];
} studio_texhdr_cache[STUDIO_TEXHDR_CACHE];
static int studio_texhdr_count;

static const unsigned char *studio_texture_header(const unsigned char *h)
{
    const unsigned char *th = NULL;
    void *rmod = studio_render_model, *texmod = NULL;
    const char *src_name = NULL;
    char base[256], tname[264];
    size_t len, i;
    int k;

    if (!h)
        return NULL;
    if (rd_i(h, 180) > 0 && rd_i(h, 184) > 0)
        return h;
    for (k = 0; k < studio_texhdr_count; k++) {
        if (studio_texhdr_cache[k].hdr == h &&
            !memcmp(studio_texhdr_cache[k].name, h + 8, 64))
            return studio_texhdr_cache[k].thdr;
    }
    if (!studio_mod_extradata)
        return NULL;
    if (rmod && (const unsigned char *)studio_mod_extradata(rmod) == h) {
        memcpy(&texmod, (const unsigned char *)rmod + 0xac, sizeof(void *));
        if (texmod)
            th = (const unsigned char *)studio_mod_extradata(texmod);
        src_name = (const char *)rmod;
    }
    if ((!th || rd_i(th, 180) <= 0 || rd_i(th, 184) <= 0) &&
        studio_mod_for_name) {
        if (!src_name || !src_name[0])
            src_name = (const char *)(h + 8);
        if (src_name[0]) {
            if (strncasecmp(src_name, "models/", 7) != 0 &&
                strncasecmp(src_name, "models\\", 7) != 0)
                snprintf(base, sizeof(base), "models/%.240s", src_name);
            else
                snprintf(base, sizeof(base), "%.255s", src_name);
            for (i = 0; base[i]; i++)
                if (base[i] == '\\')
                    base[i] = '/';
            len = strlen(base);
            if (len > 4 && !strcasecmp(base + len - 4, ".mdl"))
                base[len - 4] = '\0';
            snprintf(tname, sizeof(tname), "%sT.mdl", base);
            texmod = studio_mod_for_name(tname, 0);
            if (!texmod) {
                snprintf(tname, sizeof(tname), "%st.mdl", base);
                texmod = studio_mod_for_name(tname, 0);
            }
            if (texmod) {
                if (rmod &&
                    (const unsigned char *)studio_mod_extradata(rmod) == h)
                    memcpy((unsigned char *)rmod + 0xac, &texmod,
                           sizeof(void *));
                th = (const unsigned char *)studio_mod_extradata(texmod);
            }
        }
    }
    if (th && rd_i(th, 180) > 0 && rd_i(th, 184) > 0) {
        int slot = studio_texhdr_count < STUDIO_TEXHDR_CACHE
                       ? studio_texhdr_count++
                       : (int)(((uintptr_t)h >> 4) & (STUDIO_TEXHDR_CACHE - 1));
        studio_texhdr_cache[slot].hdr = h;
        studio_texhdr_cache[slot].thdr = th;
        memcpy(studio_texhdr_cache[slot].name, h + 8, 64);
        return th;
    }
    return NULL;
}

static GLuint studio_resolve_tex_gl_id(const unsigned char *th,
                                       const unsigned char *tx, int skin_tex)
{
    const char *name = (const char *)tx;
    GLuint gl_id = (GLuint)rd_i(tx, 76);

    if (studio_setup_skin &&
        (gl_id == 0 || !strncasecmp(name, "DM_Base.bmp", 11) ||
         !strncasecmp(name, "Remap", 5))) {
        GLuint saved = unit_texture[0];
        studio_setup_skin((void *)th, skin_tex);
        if (unit_texture[0])
            gl_id = unit_texture[0];
        else
            gl_id = (GLuint)rd_i(tx, 76);
        unit_texture[0] = saved;
    }
    return gl_id;
}

/* The submodel being drawn: use the engine's psubmodel (in Sven 5.26
 * StudioSetupModel writes &psubmodel into *ppsubmodel), falling back to
 * GoldSrc's (curstate.body / base) % nummodels formula. */
static const unsigned char *studio_current_submodel(void)
{
    const unsigned char *h = studio_hdr, *bp, *ent;
    int len, nm, base, mi;

    if (!h)
        return NULL;
    len = rd_i(h, 72);
    if (studio_psubmodel && len > 0 && studio_psubmodel >= h &&
        studio_psubmodel + 112 <= h + len)
        return studio_psubmodel;
    if (studio_bodypart < 0 || studio_bodypart >= rd_i(h, 204) ||
        rd_i(h, 208) <= 0 || !studio_get_current_entity)
        return NULL;
    bp = h + rd_i(h, 208) + studio_bodypart * 76;
    nm = rd_i(bp, 64);
    base = rd_i(bp, 68);
    mi = rd_i(bp, 72);
    ent = (const unsigned char *)studio_get_current_entity();
    if (nm <= 0 || base <= 0 || mi <= 0 || !ent)
        return NULL;
    return h + mi + ((((const sc_entity_state_t *)(ent + SC_ENT_CURSTATE))->body
                      / base) % nm) * 112;
}

static void vk_StudioSetupModel(int bodypart, void **ppbodypart,
                                void **ppsubmodel)
{
    studio_psubmodel = NULL;
    if (real_studio_setup_model)
        real_studio_setup_model(bodypart, ppbodypart, ppsubmodel);
    studio_bodypart = bodypart;
    if (ppsubmodel && *ppsubmodel && studio_hdr) {
        const unsigned char *cand = *(const unsigned char **)*ppsubmodel;
        int len = rd_i(studio_hdr, 72);
        if (len > 0 && cand >= studio_hdr && cand + 112 <= studio_hdr + len)
            studio_psubmodel = cand;
    }
}

static void vk_StudioSetupLighting(sc_alight_t *plighting)
{
    if (plighting)
        studio_light = *plighting;
    if (real_studio_setup_lighting)
        real_studio_setup_lighting(plighting);
}

/* ---------- GPU skinning: static submodel geometry ----------
 * Each (submodel, skin) is expanded into skin_vb/skin_ib in model space
 * with bone indices; all bodyparts/submodels of a model are preloaded when
 * its header is bound via StudioSetHeader / SetRenderModel. */
typedef struct { uint32_t first, count; } skin_mesh_t;
typedef struct {
    const void *sm, *hdr, *thdr;
    int skin, numverts;
    char name[16];          /* submodel name: detects reused addresses */
    uint32_t mesh0;         /* first entry in skin_meshes[] */
    int used;
} skin_model_t;
#define SKIN_MODELS 4096    /* hash table, power of two */
#define SKIN_MESHES 65536
#define PRELOADED_HDRS_MAX 512
static skin_model_t skin_models[SKIN_MODELS];
static skin_mesh_t skin_meshes[SKIN_MESHES];
static uint32_t skin_model_count, skin_mesh_used, skin_vtx_used, skin_idx_used;
static const unsigned char *preloaded_hdrs[PRELOADED_HDRS_MAX];
static int preloaded_hdr_count;

/* Buffers full (or many maps' models cached): start over.  Only at the
 * start of a frame, once nothing in flight can read the old contents. */
void skin_cache_reset(void)
{
    if (render_thread_enabled)
        render_thread_wait_idle();
    if (device)
        p_vkWaitForFences(device, FRAMES_IN_FLIGHT, frame_fences, VK_TRUE,
                          UINT64_MAX);
    completed_serial = frame_serial;
    memset(skin_models, 0, sizeof(skin_models));
    skin_model_count = skin_mesh_used = skin_vtx_used = skin_idx_used = 0;
    preloaded_hdr_count = 0;
    studio_texhdr_count = 0;
    skin_reset_pending = 0;
    logmsg("vkskeleton: GPU skinning cache reset\n");
}

static const skin_model_t *skin_model_get(const unsigned char *h,
                                          const unsigned char *th,
                                          const unsigned char *sm, int skin,
                                          const short *skinref, int nskinref,
                                          int ntex, int texidx)
{
    uint32_t slot = (uint32_t)(((uintptr_t)sm >> 4) * 2654435761u ^
                               (uint32_t)skin * 40503u) & (SKIN_MODELS - 1);
    int numverts = rd_i(sm, 80), numnorms = rd_i(sm, 92), nummesh = rd_i(sm, 72);
    int numbones = rd_i(h, 140);
    const unsigned char *mesh0 = h + rd_i(sm, 76);
    const unsigned char *vbone = h + rd_i(sm, 84), *nbone = h + rd_i(sm, 96);
    const float *verts = (const float *)(h + rd_i(sm, 88));
    const float *norms = (const float *)(h + rd_i(sm, 100));
    skin_vertex_t *vb = (skin_vertex_t *)skin_vb_map;
    uint32_t *ib = (uint32_t *)skin_ib_map;
    uint32_t vc = skin_vtx_used, ic = skin_idx_used;
    skin_model_t *e;
    int m;

    if (!vb || !ib || numbones <= 0 || numbones > STUDIO_MAX_BONES ||
        numverts <= 0 || numnorms <= 0 || nummesh <= 0)
        return NULL;
    for (;; slot = (slot + 1) & (SKIN_MODELS - 1)) {
        e = &skin_models[slot];
        if (!e->used)
            break;
        if (e->sm == sm && e->hdr == h && e->thdr == th && e->skin == skin &&
            e->numverts == numverts && !memcmp(e->name, sm, sizeof(e->name)))
            return e;
    }
    if (skin_model_count >= SKIN_MODELS * 3 / 4 ||
        skin_mesh_used + (uint32_t)nummesh > SKIN_MESHES) {
        skin_reset_pending = 1;
        return NULL;
    }
    for (m = 0; m < nummesh; m++) {
        const unsigned char *me = mesh0 + m * 20;
        int ref = rd_i(me, 8), w, ht;
        const unsigned char *tx;
        const short *cmd = (const short *)(h + rd_i(me, 4));
        float s_scale, t_scale, flags, pad;
        uint32_t fl, first = ic;
        int n;

        if (ref < 0 || ref >= nskinref || skinref[ref] < 0 ||
            skinref[ref] >= ntex)
            return NULL;
        tx = th + texidx + skinref[ref] * 80;
        w = rd_i(tx, 68);
        ht = rd_i(tx, 72);
        if (w <= 0 || ht <= 0)
            return NULL;
        s_scale = 1.0f / (float)w;
        t_scale = 1.0f / (float)ht;
        memcpy(&fl, tx + 64, 4);
        flags = (fl & STUDIO_NF_FULLBRIGHT) ? 2.0f
              : (fl & STUDIO_NF_FLATSHADE) ? 1.0f : 0.0f;
        pad = ((fl & STUDIO_NF_MASKED) ? 1.0f : 0.0f) +
              ((fl & STUDIO_NF_CHROME) ? 2.0f : 0.0f);
        while ((n = *cmd++) != 0) {
            int fan = n < 0, j;
            uint32_t base = vc;
            if (fan)
                n = -n;
            if (vc + (uint32_t)n > SKIN_MAX_VERTICES ||
                ic + 3u * (uint32_t)n > SKIN_MAX_INDICES) {
                skin_reset_pending = 1;
                return NULL;
            }
            for (j = 0; j < n; j++, cmd += 4) {
                int vi = cmd[0], ni = cmd[1];
                skin_vertex_t *o = &vb[vc++];
                if (vi < 0 || vi >= numverts || ni < 0 || ni >= numnorms)
                    return NULL;
                o->x = verts[vi * 3]; o->y = verts[vi * 3 + 1];
                o->z = verts[vi * 3 + 2];
                o->u = cmd[2] * s_scale; o->v = cmd[3] * t_scale;
                o->nx = norms[ni * 3]; o->ny = norms[ni * 3 + 1];
                o->nz = norms[ni * 3 + 2];
                o->bone = (float)(vbone[vi] < STUDIO_MAX_BONES ? vbone[vi] : 0);
                o->nbone = (float)(nbone[ni] < numbones ? nbone[ni] : 0);
                o->flags = flags;
                o->pad = pad;
                if (j < 2)
                    continue;
                /* append_geometry's strip / fan winding */
                if (fan) {
                    ib[ic++] = base; ib[ic++] = base + j - 1; ib[ic++] = base + j;
                } else if ((j & 1) == 0) {
                    ib[ic++] = base + j - 2; ib[ic++] = base + j - 1;
                    ib[ic++] = base + j;
                } else {
                    ib[ic++] = base + j - 1; ib[ic++] = base + j - 2;
                    ib[ic++] = base + j;
                }
            }
        }
        skin_meshes[skin_mesh_used + m].first = first;
        skin_meshes[skin_mesh_used + m].count = ic - first;
    }
    e->sm = sm;
    e->hdr = h;
    e->thdr = th;
    e->skin = skin;
    e->numverts = numverts;
    memcpy(e->name, sm, sizeof(e->name));
    e->mesh0 = skin_mesh_used;
    e->used = 1;
    skin_mesh_used += (uint32_t)nummesh;
    skin_vtx_used = vc;
    skin_idx_used = ic;
    skin_model_count++;
    return e;
}

/* Preload all bodyparts and submodels of a studiohdr_t into the GPU skinning
 * cache as soon as the model header is bound. */
static void studio_preload_header(const unsigned char *h)
{
    const unsigned char *th;
    const short *skinref;
    int nbody, bpidx, ntex, texidx, nskinref, skinidx, b, j;

    if (!h || !skin_ready || !studio_fast_enabled)
        return;
    for (b = 0; b < preloaded_hdr_count; b++)
        if (preloaded_hdrs[b] == h)
            return;
    th = studio_texture_header(h);
    if (!th)
        return;
    ntex = rd_i(th, 180);
    texidx = rd_i(th, 184);
    nskinref = rd_i(th, 192);
    skinidx = rd_i(th, 200);
    nbody = rd_i(h, 204);
    bpidx = rd_i(h, 208);
    if (ntex <= 0 || texidx <= 0 || nskinref <= 0 || skinidx <= 0 ||
        nbody <= 0 || bpidx <= 0)
        return;
    skinref = (const short *)(th + skinidx);
    for (b = 0; b < nbody; b++) {
        const unsigned char *bp = h + bpidx + b * 76;
        int nm = rd_i(bp, 64), mi = rd_i(bp, 72);
        if (nm <= 0 || mi <= 0)
            continue;
        for (j = 0; j < nm; j++) {
            const unsigned char *sm = h + mi + j * 112;
            skin_model_get(h, th, sm, 0, skinref, nskinref, ntex, texidx);
        }
    }
    if (preloaded_hdr_count < PRELOADED_HDRS_MAX)
        preloaded_hdrs[preloaded_hdr_count++] = h;
}

static void vk_StudioSetHeader(void *header)
{
    static const void *seen[24];
    static int nseen;
    int i;

    studio_hdr = (const unsigned char *)header;
    studio_psubmodel = NULL;
    if (header && nseen < 24) {
        for (i = 0; i < nseen && seen[i] != header; i++)
            ;
        if (i == nseen) {
            const unsigned char *h = studio_hdr;
            int numbones, ntex, texidx, nbody, uv = 0, k;
            memcpy(&numbones, h + 140, 4);
            memcpy(&ntex, h + 180, 4);
            memcpy(&texidx, h + 184, 4);
            memcpy(&nbody, h + 204, 4);
            for (k = 0; texidx > 0 && k < ntex && k < 64; k++) {
                uint32_t fl;
                memcpy(&fl, h + texidx + k * 80 + 64, 4);
                if (fl & STUDIO_NF_UV_COORDS)
                    uv++;
            }
            seen[nseen++] = header;
            logf_msg("vkskeleton: studio model %.64s bones=%d bodyparts=%d "
                     "textures=%d uvcoords=%d\n", (const char *)(h + 8),
                     numbones, nbody, ntex, uv);
        }
    }
    if (real_studio_set_header)
        real_studio_set_header(header);
    studio_preload_header(studio_hdr);
}

static void vk_StudioSetRenderModel(void *model)
{
    studio_render_model = model;
    if (real_studio_set_render_model)
        real_studio_set_render_model(model);
    studio_preload_header(studio_hdr);
}

/* The engine's light value per slot; slots not seen yet are interpolated
 * between learned neighbours (the table is a smooth gamma curve). */
static void skin_write_lut(float *dst)
{
    int i, j, prev = -1;

    studio_update_light_table();
    for (i = 0; i < LIGHT_SLOTS; i++) {
        if (!light_known[i])
            continue;
        for (j = prev + 1; j < i; j++)
            dst[j] = prev < 0 ? light_table[i]
                   : light_table[prev] + (light_table[i] - light_table[prev]) *
                                             (float)(j - prev) / (float)(i - prev);
        dst[i] = light_table[i];
        prev = i;
    }
    for (j = prev + 1; j < (int)(SKIN_LUT_BYTES / 4); j++)
        dst[j] = prev < 0 ? 0.0f : light_table[prev];
}

static void studio_compute_chrome_bones(int numbones,
                                        float (*lbones)[STUDIO_MAX_BONES][3][4],
                                        float scale,
                                        float (*cright)[3], float (*cup)[3])
{
    float vorg[3] = {0.0f, 0.0f, 0.0f}, vup[3] = {0.0f, 0.0f, 1.0f};
    float vright[3] = {0.0f, -1.0f, 0.0f}, vvpn[3] = {1.0f, 0.0f, 0.0f};
    float inv_scale = (scale > 0.0f) ? (scale < 0.1f ? 10.0f : 1.0f / scale) : 1.0f;
    int i;

    if (studio_get_view_info)
        studio_get_view_info(vorg, vup, vright, vvpn);
    for (i = 0; i < numbones; i++) {
        const float (*b)[4] = (*lbones)[i];
        float dx = b[0][3] - vorg[0], dy = b[1][3] - vorg[1], dz = b[2][3] - vorg[2];
        float dl = sqrtf(dx * dx + dy * dy + dz * dz);
        float ux, uy, uz, ul, rx, ry, rz, rl;
        if (dl > 1e-6f) {
            dx /= dl; dy /= dl; dz /= dl;
        }
        ux = dy * vright[2] - dz * vright[1];
        uy = dz * vright[0] - dx * vright[2];
        uz = dx * vright[1] - dy * vright[0];
        ul = sqrtf(ux * ux + uy * uy + uz * uz);
        if (ul > 1e-6f) {
            ux /= ul; uy /= ul; uz /= ul;
        }
        rx = dy * uz - dz * uy;
        ry = dz * ux - dx * uz;
        rz = dx * uy - dy * ux;
        rl = sqrtf(rx * rx + ry * ry + rz * rz);
        if (rl > 1e-6f) {
            rx /= rl; ry /= rl; rz /= rl;
        }
        cright[i][0] = (rx * b[0][0] + ry * b[1][0] + rz * b[2][0]) * inv_scale;
        cright[i][1] = (rx * b[0][1] + ry * b[1][1] + rz * b[2][1]) * inv_scale;
        cright[i][2] = (rx * b[0][2] + ry * b[1][2] + rz * b[2][2]) * inv_scale;
        cup[i][0] = (ux * b[0][0] + uy * b[1][0] + uz * b[2][0]) * inv_scale;
        cup[i][1] = (ux * b[0][1] + uy * b[1][1] + uz * b[2][1]) * inv_scale;
        cup[i][2] = (ux * b[0][2] + uy * b[1][2] + uz * b[2][2]) * inv_scale;
    }
}

/* Draw the current submodel with the skinned shader.  Same inputs as the
 * CPU fast path after its eligibility checks.  Returns -1 to fall back. */
static int studio_draw_gpu(const unsigned char *h, const unsigned char *th,
                           const unsigned char *sm, int skin,
                           const short *skinref, int nskinref, int ntex,
                           int texidx, int numbones,
                           float (*bones)[STUDIO_MAX_BONES][3][4],
                           float (*blight)[3], float (*cright)[3],
                           float (*cup)[3], float lambert, int rendermode,
                           uint32_t force_flags, float shell_scale)
{
    const skin_model_t *e;
    uint32_t need = ((uint32_t)(4 + numbones * 6) * 16 + skin_ubo_align - 1) &
                    ~(skin_ubo_align - 1);
    uint32_t slot_base = cur_frame * SKIN_UBO_SLOT_BYTES, off;
    const unsigned char *mesh0 = h + rd_i(sm, 76);
    int nummesh = rd_i(sm, 72), m, i, k, emitted = 0;
    int force_chrome = (force_flags & STUDIO_NF_CHROME) != 0;
    float *u, alpha;

    if (!skin_ready || !geometry_enabled || current_framebuffer != 0 ||
        !frame_slot_begin())
        return -1;
    flush_world_batches(); /* model draws come after the world pass */
    compute_draw_state();
    if (ds.replace || ds.tex2)
        return -1;
    if (frame_batch_count + (uint32_t)nummesh > MAX_FRAME_BATCHES ||
        frame_cmd_count + (uint32_t)nummesh > MAX_FRAME_CMDS)
        return -1;
    e = skin_model_get(h, th, sm, skin, skinref, nskinref, ntex, texidx);
    if (!e || !draw_matrix_ready())
        return -1;
    if (!skin_lut_done) {
        skin_write_lut((float *)((unsigned char *)skin_ubo_map + slot_base));
        skin_ubo_used = (SKIN_LUT_BYTES + skin_ubo_align - 1) & ~(skin_ubo_align - 1);
        skin_lut_done = 1;
    }
    if (skin_ubo_used + need > SKIN_UBO_SLOT_BYTES)
        return -1;
    off = slot_base + skin_ubo_used;
    skin_ubo_used += need;
    u = (float *)((unsigned char *)skin_ubo_map + off);
    alpha = (rendermode == 0) ? 1.0f
          : (rendermode == 5) ? cur_color[0] : cur_color[3];
    u[0] = (float)studio_light.ambientlight;
    u[1] = (float)studio_light.shadelight;
    u[2] = lambert;
    u[3] = (rendermode == 5 || shell_scale > 0.0f) ? 1.0f : 0.0f;
    for (k = 0; k < 3; k++)
        u[4 + k] = ((rendermode == 5 && shell_scale <= 0.0f)
                        ? alpha
                        : studio_light.color[k]) * ds.scale;
    u[7] = alpha;
    u[8] = ds.alpha_ref;
    u[9] = ds.alpha_func;
    u[10] = shell_scale;
    u[11] = force_chrome ? 1.0f : 0.0f;
    for (i = 0; i < numbones; i++) {
        float *r = u + 16 + i * 24;
        memcpy(r, (*bones)[i], 12 * sizeof(float));
        r[12] = blight[i][0];
        r[13] = blight[i][1];
        r[14] = blight[i][2];
        r[15] = 0.0f;
        r[16] = cright[i][0];
        r[17] = cright[i][1];
        r[18] = cright[i][2];
        r[19] = 0.0f;
        r[20] = cup[i][0];
        r[21] = cup[i][1];
        r[22] = cup[i][2];
        r[23] = 0.0f;
    }
    for (m = 0; m < nummesh; m++) {
        const skin_mesh_t *ms = &skin_meshes[e->mesh0 + (uint32_t)m];
        int skin_tex = skinref[rd_i(mesh0 + m * 20, 8)];
        const unsigned char *tx = th + texidx + skin_tex * 80;
        GLuint gl_id = force_chrome ? unit_texture[0]
                                    : studio_resolve_tex_gl_id(th, tx, skin_tex);
        vk_texture_t *vt = get_texture_slot(gl_id, 0);
        uint32_t fl, pkey = ds.pkey | PKEY_SKIN;
        frame_batch_t *b;

        if (!ms->count)
            continue;
        memcpy(&fl, tx + 64, 4);
        fl |= force_flags;
        if (shell_scale > 0.0f) {
            pkey = (pkey & ~3u & ~PKEY_DEPTH_WRITE) | BLEND_ADD_ONE;
        } else if ((fl & STUDIO_NF_MASKED) && rendermode != 5) {
            if (depth_test_enabled)
                pkey |= PKEY_DEPTH_WRITE;
        } else if ((fl & STUDIO_NF_ADDITIVE) && rendermode == 0) {
            pkey = (pkey & ~3u & ~PKEY_DEPTH_WRITE) | BLEND_ADD_ONE;
        }
        frame_cmds[frame_cmd_count].type = FCMD_DRAW;
        frame_cmds[frame_cmd_count].a = frame_batch_count;
        frame_cmd_count++;
        b = &frame_batches[frame_batch_count++];
        b->first = ms->first;
        b->count = ms->count;
        b->tex = (vt && vt->desc_set && vt->valid) ? (uint32_t)(vt - vk_textures) : 0;
        b->tex2 = 0;
        b->mat = cur_draw_mat;
        b->pkey = pkey;
        b->sref = ds.sref;
        b->bias_s = ds.bias_s;
        b->bias_c = ds.bias_c;
        b->skin_ubo = off;
        emitted += (int)ms->count;
    }
    return emitted;
}

static int studio_draw_fast(float (*out)[10], unsigned out_max, int gpu)
{
    static float xv[STUDIO_MAX_VERTS][3];
    static int lv_slot[STUDIO_MAX_VERTS];
    float blight[STUDIO_MAX_BONES][3];
    float cright[STUDIO_MAX_BONES][3];
    float cup[STUDIO_MAX_BONES][3];
    const unsigned char *h = studio_hdr, *th, *sm = studio_current_submodel(), *ent;
    const sc_entity_state_t *cs;
    float (*bones)[STUDIO_MAX_BONES][3][4];
    float (*lbones)[STUDIO_MAX_BONES][3][4];
    const float *lvec;
    int numverts, numnorms, nummesh, numbones, ntex, texidx, skinidx, nskinref,
        nfam, skin, m, i, k, emitted = 0, norm_base = 0, has_chrome = 0;
    uint32_t force_flags = 0;
    float lambert = 1.5f, alpha, shell_scale = 0.0f;
    const unsigned char *vbone, *nbone, *mesh0;
    const float *verts, *norms;
    const short *skinref;

    if (!h || !sm || !studio_get_bone_transform || !studio_get_light_transform ||
        !studio_get_current_entity || !studio_light.plightvec)
        SF_FAIL(SF_INPUT);
    if (studio_get_force_face_flags)
        force_flags = (uint32_t)studio_get_force_face_flags();
    ent = (const unsigned char *)studio_get_current_entity();
    if (!ent)
        SF_FAIL(SF_ENTITY);
    cs = (const sc_entity_state_t *)(ent + SC_ENT_CURSTATE);
    if (cs->renderfx == 19) { /* kRenderFxGlowShell */
        shell_scale = (float)cs->renderamt * 0.05f;
        if (shell_scale < 0.05f)
            shell_scale = 0.05f;
        force_flags |= STUDIO_NF_CHROME;
    }
    if (force_flags & STUDIO_NF_CHROME)
        has_chrome = 1;
    th = studio_texture_header(h);
    if (!th)
        SF_FAIL(SF_TEXHDR);
    ntex = rd_i(th, 180); texidx = rd_i(th, 184);
    if (ntex <= 0 || texidx <= 0)
        SF_FAIL(SF_TEXHDR);
    numbones = rd_i(h, 140);
    numverts = rd_i(sm, 80); numnorms = rd_i(sm, 92); nummesh = rd_i(sm, 72);
    if (numbones <= 0 || numbones > STUDIO_MAX_BONES || numverts <= 0 ||
        (!gpu && numverts > STUDIO_MAX_VERTS) || numnorms <= 0 ||
        (!gpu && numnorms > STUDIO_MAX_VERTS) || nummesh <= 0) {
        static int logged;
        if (logged++ < 8)
            logf_msg("vkskeleton: studio sizes: hdr=%.64s bones=%d "
                     "sub@hdr%+ld name=%.32s mesh=%d verts=%d norms=%d "
                     "bodypart=%d\n", (const char *)(h + 8), numbones,
                     (long)(sm - h), (const char *)sm, nummesh, numverts,
                     numnorms, studio_bodypart);
        SF_FAIL(SF_SIZES);
    }
    skinidx = rd_i(th, 200); nskinref = rd_i(th, 192); nfam = rd_i(th, 196);
    if (skinidx <= 0 || nskinref <= 0)
        SF_FAIL(SF_TEXHDR);
    skinref = (const short *)(th + skinidx);
    skin = cs->skin;
    if (skin > 0 && skin < nfam)
        skinref += skin * nskinref;
    else
        skin = 0;
    mesh0 = h + rd_i(sm, 76);
    for (m = 0; m < nummesh; m++) {
        int ref = rd_i(mesh0 + m * 20, 8);
        uint32_t fl;
        if (ref < 0 || ref >= nskinref || skinref[ref] < 0 || skinref[ref] >= ntex)
            SF_FAIL(SF_TEXFLAGS);
        memcpy(&fl, th + texidx + skinref[ref] * 80 + 64, 4);
        if ((fl | force_flags) & STUDIO_NF_CHROME)
            has_chrome = 1;
    }

    bones = (float (*)[STUDIO_MAX_BONES][3][4])studio_get_bone_transform();
    lbones = (float (*)[STUDIO_MAX_BONES][3][4])studio_get_light_transform();
    if (!bones || !lbones)
        SF_FAIL(SF_BONES);
    lambert = studio_cvar_float("lambert", 1.5f);
    if (lambert <= 1.0f)
        lambert = 1.0f;

    /* skin vertices */
    vbone = h + rd_i(sm, 84);
    verts = (const float *)(h + rd_i(sm, 88));
    for (i = 0; !gpu && i < numverts; i++) {
        const float (*b)[4] = (*bones)[vbone[i] < STUDIO_MAX_BONES ? vbone[i] : 0];
        const float *v = verts + i * 3;
        for (k = 0; k < 3; k++)
            xv[i][k] = b[k][0] * v[0] + b[k][1] * v[1] + b[k][2] * v[2] + b[k][3];
    }
    /* light vector in each bone's space (VectorIRotate) */
    lvec = studio_light.plightvec;
    for (i = 0; i < numbones; i++) {
        const float (*b)[4] = (*lbones)[i];
        for (k = 0; k < 3; k++)
            blight[i][k] = lvec[0] * b[0][k] + lvec[1] * b[1][k] + lvec[2] * b[2][k];
    }
    if (has_chrome) {
        studio_compute_chrome_bones(numbones, lbones, cs->scale, cright, cup);
    } else {
        memset(cright, 0, (size_t)numbones * sizeof(cright[0]));
        memset(cup, 0, (size_t)numbones * sizeof(cup[0]));
    }
    if (gpu)
        return studio_draw_gpu(h, th, sm, skin, skinref, nskinref, ntex, texidx,
                               numbones, bones, blight, cright, cup, lambert,
                               cs->rendermode, force_flags, shell_scale);
    studio_update_light_table();
    /* light every normal with its mesh's texture flags */
    nbone = h + rd_i(sm, 96);
    norms = (const float *)(h + rd_i(sm, 100));
    for (m = 0; m < nummesh; m++) {
        const unsigned char *me = mesh0 + m * 20;
        int nn = rd_i(me, 12), ref = rd_i(me, 8);
        uint32_t fl;
        memcpy(&fl, th + texidx + skinref[ref] * 80 + 64, 4);
        for (i = 0; i < nn && norm_base + i < numnorms; i++) {
            int j = norm_base + i;
            if ((fl & STUDIO_NF_FULLBRIGHT) || cs->rendermode == 5) {
                lv_slot[j] = LIGHT_SLOTS - 1;
                continue;
            }
            {
                float illum = (float)studio_light.ambientlight, lc;
                if (fl & STUDIO_NF_FLATSHADE) {
                    illum += studio_light.shadelight * 0.8f;
                } else {
                    const float *n = norms + j * 3;
                    int bi = nbone[j] < numbones ? nbone[j] : 0;
                    lc = n[0] * blight[bi][0] + n[1] * blight[bi][1] +
                         n[2] * blight[bi][2];
                    if (lc > 1.0f)
                        lc = 1.0f;
                    illum += studio_light.shadelight;
                    lc = (lc + (lambert - 1.0f)) / lambert;
                    if (lc > 0.0f)
                        illum -= studio_light.shadelight * lc;
                    if (illum <= 0.0f)
                        illum = 0.0f;
                }
                if (illum > 255.0f)
                    illum = 255.0f;
                lv_slot[j] = (int)(illum * 4.0f);
            }
        }
        norm_base += nn;
    }

    /* emit strips / fans mesh by mesh, in the engine's order */
    alpha = (cs->rendermode == 0) ? 1.0f
          : (cs->rendermode == 5) ? cur_color[0] : cur_color[3];
    {
        GLuint saved_tex = unit_texture[0];
        int saved_en = unit_tex_enabled[0];
        int saved_at = alpha_test_enabled;
        GLenum saved_af = cur_alpha_func;
        GLfloat saved_ar = cur_alpha_ref;
        int saved_bl = blend_enabled;
        GLenum saved_bs = cur_blend_src, saved_bd = cur_blend_dst;
        int saved_dw = depth_write_enabled;
        float saved_color[4], su = cur_u, svv = cur_v;
        memcpy(saved_color, cur_color, sizeof(saved_color));
        for (m = 0; m < nummesh; m++) {
            const unsigned char *me = mesh0 + m * 20;
            int skin_tex = skinref[rd_i(me, 8)];
            const unsigned char *tx = th + texidx + skin_tex * 80;
            const short *cmd = (const short *)(h + rd_i(me, 4));
            float s_scale = 1.0f / (float)rd_i(tx, 68);
            float t_scale = 1.0f / (float)rd_i(tx, 72);
            GLuint gl_id = studio_resolve_tex_gl_id(th, tx, skin_tex);
            vk_texture_t *vt = get_texture_slot(gl_id, 0);
            float slot = vt ? (float)(vt - vk_textures) : 0.0f;
            uint32_t fl;
            int n;

            memcpy(&fl, tx + 64, 4);
            if (!out) {
                unit_texture[0] = gl_id;
                unit_tex_enabled[0] = 1;
                alpha_test_enabled = saved_at;
                cur_alpha_func = saved_af;
                cur_alpha_ref = saved_ar;
                blend_enabled = saved_bl;
                cur_blend_src = saved_bs;
                cur_blend_dst = saved_bd;
                depth_write_enabled = saved_dw;
                if ((fl & STUDIO_NF_MASKED) && cs->rendermode != 5) {
                    alpha_test_enabled = 1;
                    cur_alpha_func = GL_GREATER;
                    cur_alpha_ref = 0.5f;
                    depth_write_enabled = 1;
                } else if ((fl & STUDIO_NF_ADDITIVE) && cs->rendermode == 0) {
                    blend_enabled = 1;
                    cur_blend_src = GL_ONE;
                    cur_blend_dst = GL_ONE;
                    depth_write_enabled = 0;
                }
                state_serial++;
            }
            while ((n = *cmd++) != 0) {
                GLenum mode = n < 0 ? GL_TRIANGLE_FAN : GL_TRIANGLE_STRIP;
                if (n < 0)
                    n = -n;
                if (!out) {
                    im_mode = mode;
                    im_vertex_count = 0;
                    im_active = 1;
                    compute_draw_state();
                }
                for (; n > 0; n--, cmd += 4) {
                    int vi = cmd[0], ni = cmd[1], ls;
                    float lv, c[4], u_coord, v_coord;
                    if (vi < 0 || vi >= numverts || ni < 0 || ni >= numnorms) {
                        sf_count[SF_TRICMD]++;
                        goto bad;
                    }
                    ls = lv_slot[ni];
                    lv = light_table[ls];
                    for (k = 0; k < 3; k++)
                        c[k] = (cs->rendermode == 5) ? alpha : lv * studio_light.color[k];
                    c[3] = alpha;
                    if (fl & STUDIO_NF_CHROME) {
                        const float *nm_v = norms + ni * 3;
                        int bi = nbone[ni] < numbones ? nbone[ni] : 0;
                        u_coord = (nm_v[0] * cright[bi][0] + nm_v[1] * cright[bi][1] +
                                   nm_v[2] * cright[bi][2] + 1.0f) * 0.5f;
                        v_coord = (nm_v[0] * cup[bi][0] + nm_v[1] * cup[bi][1] +
                                   nm_v[2] * cup[bi][2] + 1.0f) * 0.5f;
                    } else {
                        u_coord = cmd[2] * s_scale;
                        v_coord = cmd[3] * t_scale;
                    }
                    if (out) {
                        float *o;
                        if ((unsigned)emitted >= out_max)
                            goto bad;
                        o = out[emitted];
                        o[0] = xv[vi][0]; o[1] = xv[vi][1]; o[2] = xv[vi][2];
                        o[3] = u_coord; o[4] = v_coord;
                        o[5] = c[0]; o[6] = c[1]; o[7] = c[2]; o[8] = c[3];
                        o[9] = slot;
                    } else {
                        cur_u = u_coord;
                        cur_v = v_coord;
                        memcpy(cur_color, c, sizeof(c));
                        push_im_vertex(xv[vi][0], xv[vi][1], xv[vi][2]);
                    }
                    emitted++;
                }
                if (!out) {
                    append_geometry();
                    im_active = 0;
                    im_vertex_count = 0;
                }
            }
        }
        if (0) {
bad:
            emitted = -1;
            if (!out) {
                im_active = 0;
                im_vertex_count = 0;
            }
        }
        if (!out) {
            unit_texture[0] = saved_tex;
            unit_tex_enabled[0] = saved_en;
            alpha_test_enabled = saved_at;
            cur_alpha_func = saved_af;
            cur_alpha_ref = saved_ar;
            blend_enabled = saved_bl;
            cur_blend_src = saved_bs;
            cur_blend_dst = saved_bd;
            depth_write_enabled = saved_dw;
            state_serial++;
            memcpy(cur_color, saved_color, sizeof(saved_color));
            cur_u = su;
            cur_v = svv;
        }
    }
    return emitted;
}

static void vk_StudioDrawPoints(void)
{
    double t0 = now_ns();
    const unsigned char *sub = studio_fast_enabled ? studio_current_submodel()
                                                   : NULL;

    studio_draw_calls++;
    if (sub && should_skip_gl_draw()) {
        if (studio_draw_fast(NULL, 0, 1) >= 0) {
            studio_gpu_calls++;
            studio_fast_calls++;
            studio_ns += now_ns() - t0;
            return;
        }
        if (studio_draw_fast(NULL, 0, 0) >= 0) {
            studio_fast_calls++;
            studio_ns += now_ns() - t0;
            return;
        }
    } else if (studio_fast_enabled) {
        sf_count[!sub ? SF_NOSUB : SF_GLPATH]++;
    }
    if (real_studio_draw_points)
        real_studio_draw_points();
    studio_ns += now_ns() - t0;
}

int vk_HUD_GetStudioModelInterface(int version, void **ppinterface,
                                   void **pstudio)
{
    if (pstudio && version == STUDIO_INTERFACE_VERSION) {
        studio_mod_for_name = (fn_studio_mod_for_name)pstudio[ESA_MOD_FOR_NAME];
        studio_mod_extradata =
            (fn_studio_mod_extradata)pstudio[ESA_MOD_EXTRADATA];
        real_studio_setup_model =
            (fn_studio_setup_model)pstudio[ESA_STUDIO_SETUP_MODEL];
        real_studio_draw_points = (fn_studio_void)pstudio[ESA_STUDIO_DRAW_POINTS];
        real_studio_set_header =
            (fn_studio_set_header)pstudio[ESA_STUDIO_SET_HEADER];
        real_studio_set_render_model =
            (fn_studio_set_render_model)pstudio[ESA_SET_RENDER_MODEL];
        studio_get_current_entity = (fn_studio_ptr)pstudio[ESA_GET_CURRENT_ENTITY];
        studio_get_cvar = (fn_studio_get_cvar)pstudio[ESA_GET_CVAR];
        studio_get_view_info =
            (fn_studio_get_view_info)pstudio[ESA_GET_VIEW_INFO];
        studio_get_bone_transform = (fn_studio_ptr)pstudio[ESA_GET_BONE_TRANSFORM];
        studio_get_light_transform = (fn_studio_ptr)pstudio[ESA_GET_LIGHT_TRANSFORM];
        studio_setup_skin =
            (fn_studio_setup_skin)pstudio[ESA_STUDIO_SETUP_SKIN];
        studio_get_force_face_flags =
            (fn_studio_int)pstudio[ESA_GET_FORCE_FACE_FLAGS];
        real_studio_setup_lighting =
            (fn_studio_setup_lighting)pstudio[ESA_STUDIO_SETUP_LIGHTING];
        pstudio[ESA_STUDIO_SETUP_LIGHTING] = (void *)vk_StudioSetupLighting;
        pstudio[ESA_STUDIO_SETUP_MODEL] = (void *)vk_StudioSetupModel;
        pstudio[ESA_STUDIO_DRAW_POINTS] = (void *)vk_StudioDrawPoints;
        pstudio[ESA_STUDIO_SET_HEADER] = (void *)vk_StudioSetHeader;
        pstudio[ESA_SET_RENDER_MODEL] = (void *)vk_StudioSetRenderModel;
        studio_update_light_table();
        logf_msg("vkskeleton: studio interface hooked (version %d)\n", version);
    } else {
        logf_msg("vkskeleton: studio interface NOT hooked (version %d)\n",
                 version);
    }
    return real_hud_get_studio_iface
               ? real_hud_get_studio_iface(version, ppinterface, pstudio)
               : 0;
}
