/*
 * vk_freecam.c - Freecam (I key) implemented via CL_CreateMove and
 * V_CalcRefdef client hooks.
 */
#include "vk_internal.h"

/* ---------- freecam (I) ----------
 * The engine asks client.so for the view every frame via V_CalcRefdef
 * (looked up with dlsym, which we intercept).  While freecam is on, the
 * wrapper lets the game compute its view, then replaces the camera origin
 * and angles: the engine renders *and culls* from the freecam position.
 * Controls: I toggle, W/A/S/D fly, Space/Ctrl up/down, Shift faster.
 * Looking around uses the game's own view angles (the mouse keeps turning
 * the player normally): reading SDL relative motion ourselves picked up the
 * game's cursor re-centring warps and drove the camera to the pitch limit.
 * Keys are read with SDL_GetKeyboardState each frame (the SDL_PollEvent
 * hook alone did not see F5 in-game), and the player is frozen by clearing
 * movement in CL_CreateMove's usercmd rather than by swallowing keys.
 * ref_params_t (HL SDK): vieworg[3] @0, viewangles[3] @12, forward/right/up
 * @24/36/48, frametime @60. */

#ifdef VKSKELETON_LINUX
static fn_sdl_get_keyboard_state real_sdl_get_keyboard_state;
#endif
fn_cl_createmove real_cl_createmove;
fn_v_calcrefdef real_v_calcrefdef;

static int fc_prev_toggle;

/* freecam toggle key: I (SDL_SCANCODE_I = 12) */
enum {
    SC_A = 4,
    SC_D = 7,
    SC_I = 12,
    SC_S = 22,
    SC_W = 26,
    SC_SPACE = 44,
    SC_LCTRL = 224,
    SC_LSHIFT = 225
};

static int fc_active, fc_init;  /* freecam on / needs start position */
static float fc_org[3], fc_ang[3];
static int fc_key[256];

/* usercmd_t (HL SDK) on i386: lerp_msec@0 msec@2 viewangles@4
 * forwardmove@16 sidemove@20 upmove@24 lightlevel@28 buttons@30. */
#define UCMD_FORWARDMOVE 16
#define UCMD_SIDEMOVE 20
#define UCMD_UPMOVE 24
#define UCMD_BUTTONS 30
#define IN_MOVE_BITS ((1 << 1) | (1 << 2) | (1 << 3) | (1 << 4) | (1 << 9) | \
                      (1 << 10)) /* JUMP DUCK FORWARD BACK MOVELEFT MOVERIGHT */

void vk_CL_CreateMove(float frametime, void *cmd, int active)
{
    static int logged;

    if (real_cl_createmove)
        real_cl_createmove(frametime, cmd, active);
    if (vkx_create_move && cmd)
        vkx_create_move(frametime, cmd, active);
    if (!logged) {
        logged = 1;
        logmsg("vkskeleton: freecam: CL_CreateMove hook active\n");
    }
    if (fc_active && cmd) {
        unsigned char *c = (unsigned char *)cmd;
        float zero = 0.0f;
        uint16_t buttons;
        memcpy(c + UCMD_FORWARDMOVE, &zero, 4);
        memcpy(c + UCMD_SIDEMOVE, &zero, 4);
        memcpy(c + UCMD_UPMOVE, &zero, 4);
        memcpy(&buttons, c + UCMD_BUTTONS, 2);
        buttons &= (uint16_t)~IN_MOVE_BITS;
        memcpy(c + UCMD_BUTTONS, &buttons, 2);
    }
}

/* Key state for the freecam.  On Linux SDL_GetKeyboardState misses keys in
 * game (sdl2-compat), so the X11 keymap of the game's own display is queried
 * as well.  On Windows GetAsyncKeyState is used directly. */
#ifdef VKSKELETON_LINUX
static int x11_key_down(const char *keys, KeySym sym)
{
    static KeyCode cache[8];
    static KeySym cache_sym[8];
    static int ncache;
    KeyCode kc = 0;
    int i;

    for (i = 0; i < ncache; i++)
        if (cache_sym[i] == sym)
            kc = cache[i];
    if (!kc && vk_dpy) {
        kc = XKeysymToKeycode(vk_dpy, sym);
        if (ncache < 8) {
            cache_sym[ncache] = sym;
            cache[ncache++] = kc;
        }
    }
    return kc && (keys[kc >> 3] & (1 << (kc & 7)));
}
#endif

static void freecam_poll_keys(void)
{
    static const int scs[8] = {SC_I, SC_W, SC_A, SC_S, SC_D, SC_SPACE,
                               SC_LCTRL, SC_LSHIFT};
#ifdef VKSKELETON_LINUX
    static const KeySym syms[8] = {XK_i, XK_w, XK_a, XK_s, XK_d, XK_space,
                                   XK_Control_L, XK_Shift_L};
    static int logged_sdl, logged_x11;
    const uint8_t *ks = NULL;
    char xkeys[32];
    int have_x11 = 0, k, toggle;

    if (!real_sdl_get_keyboard_state)
        real_sdl_get_keyboard_state = (fn_sdl_get_keyboard_state)next_symbol(
            "SDL_GetKeyboardState");
    if (real_sdl_get_keyboard_state)
        ks = real_sdl_get_keyboard_state(NULL);
    if (vk_dpy) {
        memset(xkeys, 0, sizeof(xkeys));
        XQueryKeymap(vk_dpy, xkeys);
        have_x11 = 1;
    }
    for (k = 0; k < 8; k++) {
        int sdl_down = ks && ks[scs[k]];
        int x11_down = have_x11 && x11_key_down(xkeys, syms[k]);
        if (sdl_down && !logged_sdl) {
            logged_sdl = 1;
            logmsg("vkskeleton: freecam: key press seen via SDL\n");
        }
        if (x11_down && !logged_x11) {
            logged_x11 = 1;
            logmsg("vkskeleton: freecam: key press seen via X11\n");
        }
        fc_key[scs[k]] = sdl_down || x11_down;
    }
#else /* Windows */
    static const int vks[8] = {'I', 'W', 'A', 'S', 'D', VK_SPACE,
                               VK_LCONTROL, VK_LSHIFT};
    int k, toggle;

    for (k = 0; k < 8; k++)
        fc_key[scs[k]] = (GetAsyncKeyState(vks[k]) & 0x8000) != 0;
#endif
    toggle = fc_key[SC_I];
    if (toggle && !fc_prev_toggle) {
        fc_active = !fc_active;
        fc_init = fc_active;
        logf_msg("vkskeleton: freecam %s\n", fc_active ? "on" : "off");
    }
    fc_prev_toggle = toggle;
}

void vk_V_CalcRefdef(void *pparams)
{
    float *p = (float *)pparams;
    float dt, sp, cp, sy, cy, f[3], r[3], u[3], speed, mv[3];
    int i;

    if (real_v_calcrefdef)
        real_v_calcrefdef(pparams);
    {
        static int logged;
        if (!logged) {
            logged = 1;
            logmsg("vkskeleton: freecam: V_CalcRefdef hook active\n");
        }
    }
    if (vkx_view && p)
        vkx_view(p);
    freecam_poll_keys();
    if (!fc_active || !p)
        return;
    if (fc_init) { /* start where the player's view is */
        memcpy(fc_org, p, sizeof(fc_org));
        fc_init = 0;
    }
    /* look direction = the game's current view angles (mouse turns the
     * player as usual); no roll */
    fc_ang[0] = p[3];
    fc_ang[1] = p[4];
    fc_ang[2] = 0.0f;

    sp = sinf(fc_ang[0] * (float)M_PI / 180.0f);
    cp = cosf(fc_ang[0] * (float)M_PI / 180.0f);
    sy = sinf(fc_ang[1] * (float)M_PI / 180.0f);
    cy = cosf(fc_ang[1] * (float)M_PI / 180.0f);
    f[0] = cp * cy; f[1] = cp * sy; f[2] = -sp;  /* AngleVectors, roll 0 */
    r[0] = sy;      r[1] = -cy;     r[2] = 0.0f;
    u[0] = sp * cy; u[1] = sp * sy; u[2] = cp;

    dt = p[15];
    if (!(dt > 0.0f) || dt > 0.1f)
        dt = 0.016f;
    speed = (fc_key[SC_LSHIFT] ? 1200.0f : 400.0f) * dt;
    for (i = 0; i < 3; i++) {
        mv[i] = 0.0f;
        if (fc_key[SC_W]) mv[i] += f[i];
        if (fc_key[SC_S]) mv[i] -= f[i];
        if (fc_key[SC_D]) mv[i] += r[i];
        if (fc_key[SC_A]) mv[i] -= r[i];
    }
    if (fc_key[SC_SPACE]) mv[2] += 1.0f;
    if (fc_key[SC_LCTRL]) mv[2] -= 1.0f;
    for (i = 0; i < 3; i++)
        fc_org[i] += mv[i] * speed;

    memcpy(p, fc_org, sizeof(fc_org));       /* vieworg */
    memcpy(p + 3, fc_ang, sizeof(fc_ang));   /* viewangles */
    memcpy(p + 6, f, sizeof(f));             /* forward */
    memcpy(p + 9, r, sizeof(r));             /* right */
    memcpy(p + 12, u, sizeof(u));            /* up */
}
