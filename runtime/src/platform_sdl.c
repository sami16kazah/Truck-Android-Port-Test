/* SDL2 platform layer: window, GL context, events -> Win32 messages + DirectInput state. */
#include "platform.h"
#include "rt.h"
#include <SDL.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef USE_GL4ES
#include <gl4esinit.h>
#endif

static SDL_Window* g_win;
static SDL_GLContext g_glctx;
static int g_guest_w = 800, g_guest_h = 600;
static uint64_t g_t0;
static double g_freq;

/* ---------------------------------------------------------------- message queue */
#define QSIZE 1024
static PlatMsg g_q[QSIZE];
static int g_qh, g_qt;
static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;

void plat_post_msg(uint32_t msg, uint32_t w, uint32_t l) {
    pthread_mutex_lock(&g_qlock);
    int n = (g_qt + 1) % QSIZE;
    if (n != g_qh) { g_q[g_qt] = (PlatMsg){msg, w, l}; g_qt = n; }
    pthread_mutex_unlock(&g_qlock);
}
bool plat_poll_msg(PlatMsg* m, bool remove) {
    pthread_mutex_lock(&g_qlock);
    bool ok = g_qh != g_qt;
    if (ok) { *m = g_q[g_qh]; if (remove) g_qh = (g_qh + 1) % QSIZE; }
    pthread_mutex_unlock(&g_qlock);
    return ok;
}
int plat_msg_pending(void) {
    pthread_mutex_lock(&g_qlock);
    int n = (g_qt - g_qh + QSIZE) % QSIZE;
    pthread_mutex_unlock(&g_qlock);
    return n;
}

/* ---------------------------------------------------------------- input state */
volatile uint8_t g_dikeys[256];
static int g_mdx, g_mdy, g_mdz, g_mx, g_my;
static uint8_t g_mbtn;
#define EVQ 256
static DiEvent g_kev[EVQ], g_mev[EVQ];
static int g_kh, g_kt, g_mh, g_mt;
static uint32_t g_seq;
static pthread_mutex_t g_ilock = PTHREAD_MUTEX_INITIALIZER;

static void push_ev(DiEvent* q, int* t, int* h, uint32_t ofs, uint32_t data) {
    int n = (*t + 1) % EVQ;
    if (n == *h) *h = (*h + 1) % EVQ;  /* overflow: drop oldest */
    q[*t] = (DiEvent){ofs, data, plat_ticks_ms(), ++g_seq};
    *t = n;
}
static int take_ev(DiEvent* q, int* h, int t, DiEvent* out, int max, bool remove) {
    int n = 0, i = *h;
    while (i != t && n < max) { out[n++] = q[i]; i = (i + 1) % EVQ; }
    if (remove) *h = i;
    return n;
}
int plat_key_events(DiEvent* out, int max, bool remove) {
    pthread_mutex_lock(&g_ilock);
    int n = take_ev(g_kev, &g_kh, g_kt, out, max, remove);
    pthread_mutex_unlock(&g_ilock);
    return n;
}
static void ptr_step(void);
int plat_mouse_events(DiEvent* out, int max, bool remove) {
    pthread_mutex_lock(&g_ilock);
    if (remove) ptr_step();
    int n = take_ev(g_mev, &g_mh, g_mt, out, max, remove);
    pthread_mutex_unlock(&g_ilock);
    return n;
}
void plat_mouse_take_delta(int* dx, int* dy, int* dz) {
    pthread_mutex_lock(&g_ilock);
    ptr_step();
    *dx = g_mdx; *dy = g_mdy; *dz = g_mdz;
    g_mdx = g_mdy = g_mdz = 0;
    pthread_mutex_unlock(&g_ilock);
}
uint8_t plat_mouse_buttons(void) { return g_mbtn; }
void plat_mouse_pos(int* x, int* y) { *x = g_mx; *y = g_my; }
void plat_warp_mouse(int x, int y) {
    /* SetCursorPos. The game's UI cursor is integrated from DirectInput deltas;
     * in driving mode it re-centres the Windows cursor every frame for mouse
     * look without moving its own cursor. So only the first call (start-up
     * centring) seeds our model of the UI cursor. Never warp the host pointer. */
    static bool seeded;
    if (seeded) return;
    seeded = true;
    pthread_mutex_lock(&g_ilock);
    g_mx = x; g_my = y;
    pthread_mutex_unlock(&g_ilock);
}

static void clamp_cursor(void) {
    if (g_mx < 0) g_mx = 0;
    if (g_my < 0) g_my = 0;
    if (g_mx >= g_guest_w) g_mx = g_guest_w - 1;
    if (g_my >= g_guest_h) g_my = g_guest_h - 1;
}

/* ---------------------------------------------------------------- key maps */
static uint8_t sdl_to_dik(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) {
        static const uint8_t az[26] = {0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
                                       0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C};
        return az[s - SDL_SCANCODE_A];
    }
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_0) return (uint8_t)(0x02 + (s - SDL_SCANCODE_1));
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F10) return (uint8_t)(0x3B + (s - SDL_SCANCODE_F1));
    switch (s) {
    case SDL_SCANCODE_ESCAPE: return 0x01; case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
    case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F; case SDL_SCANCODE_LEFTBRACKET: return 0x1A;
    case SDL_SCANCODE_RIGHTBRACKET: return 0x1B; case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
    case SDL_SCANCODE_SEMICOLON: return 0x27; case SDL_SCANCODE_APOSTROPHE: return 0x28; case SDL_SCANCODE_GRAVE: return 0x29;
    case SDL_SCANCODE_LSHIFT: return 0x2A; case SDL_SCANCODE_BACKSLASH: return 0x2B; case SDL_SCANCODE_COMMA: return 0x33;
    case SDL_SCANCODE_PERIOD: return 0x34; case SDL_SCANCODE_SLASH: return 0x35; case SDL_SCANCODE_RSHIFT: return 0x36;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x37; case SDL_SCANCODE_LALT: return 0x38; case SDL_SCANCODE_SPACE: return 0x39;
    case SDL_SCANCODE_CAPSLOCK: return 0x3A; case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45; case SDL_SCANCODE_SCROLLLOCK: return 0x46;
    case SDL_SCANCODE_KP_7: return 0x47; case SDL_SCANCODE_KP_8: return 0x48; case SDL_SCANCODE_KP_9: return 0x49;
    case SDL_SCANCODE_KP_MINUS: return 0x4A; case SDL_SCANCODE_KP_4: return 0x4B; case SDL_SCANCODE_KP_5: return 0x4C;
    case SDL_SCANCODE_KP_6: return 0x4D; case SDL_SCANCODE_KP_PLUS: return 0x4E; case SDL_SCANCODE_KP_1: return 0x4F;
    case SDL_SCANCODE_KP_2: return 0x50; case SDL_SCANCODE_KP_3: return 0x51; case SDL_SCANCODE_KP_0: return 0x52;
    case SDL_SCANCODE_KP_PERIOD: return 0x53; case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
    case SDL_SCANCODE_KP_ENTER: return 0x9C; case SDL_SCANCODE_RCTRL: return 0x9D; case SDL_SCANCODE_KP_DIVIDE: return 0xB5;
    case SDL_SCANCODE_RALT: return 0xB8; case SDL_SCANCODE_PAUSE: return 0xC5; case SDL_SCANCODE_HOME: return 0xC7;
    case SDL_SCANCODE_UP: return 0xC8; case SDL_SCANCODE_PAGEUP: return 0xC9; case SDL_SCANCODE_LEFT: return 0xCB;
    case SDL_SCANCODE_RIGHT: return 0xCD; case SDL_SCANCODE_END: return 0xCF; case SDL_SCANCODE_DOWN: return 0xD0;
    case SDL_SCANCODE_PAGEDOWN: return 0xD1; case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
    case SDL_SCANCODE_AC_BACK: return 0x01;   /* Android back button acts as Escape */
    default: return 0;
    }
}

static uint32_t sdl_to_vk(SDL_Keycode k, SDL_Scancode s) {
    if (k >= 'a' && k <= 'z') return (uint32_t)(k - 'a' + 'A');
    if (k >= '0' && k <= '9') return (uint32_t)k;
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return 0x70u + (uint32_t)(s - SDL_SCANCODE_F1);
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return 0x61u + (uint32_t)(s - SDL_SCANCODE_KP_1);
    switch (s) {
    case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_BACKSPACE: return 0x08; case SDL_SCANCODE_TAB: return 0x09; case SDL_SCANCODE_RETURN: return 0x0D;
    case SDL_SCANCODE_KP_ENTER: return 0x0D; case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11; case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_PAUSE: return 0x13; case SDL_SCANCODE_CAPSLOCK: return 0x14;
    case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_AC_BACK: return 0x1B; case SDL_SCANCODE_SPACE: return 0x20;
    case SDL_SCANCODE_PAGEUP: return 0x21; case SDL_SCANCODE_PAGEDOWN: return 0x22; case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_HOME: return 0x24; case SDL_SCANCODE_LEFT: return 0x25; case SDL_SCANCODE_UP: return 0x26;
    case SDL_SCANCODE_RIGHT: return 0x27; case SDL_SCANCODE_DOWN: return 0x28; case SDL_SCANCODE_INSERT: return 0x2D;
    case SDL_SCANCODE_DELETE: return 0x2E; case SDL_SCANCODE_KP_MULTIPLY: return 0x6A; case SDL_SCANCODE_KP_PLUS: return 0x6B;
    case SDL_SCANCODE_KP_MINUS: return 0x6D; case SDL_SCANCODE_KP_PERIOD: return 0x6E; case SDL_SCANCODE_KP_DIVIDE: return 0x6F;
    case SDL_SCANCODE_SEMICOLON: return 0xBA; case SDL_SCANCODE_EQUALS: return 0xBB; case SDL_SCANCODE_COMMA: return 0xBC;
    case SDL_SCANCODE_MINUS: return 0xBD; case SDL_SCANCODE_PERIOD: return 0xBE; case SDL_SCANCODE_SLASH: return 0xBF;
    case SDL_SCANCODE_GRAVE: return 0xC0; case SDL_SCANCODE_LEFTBRACKET: return 0xDB; case SDL_SCANCODE_BACKSLASH: return 0xDC;
    case SDL_SCANCODE_RIGHTBRACKET: return 0xDD; case SDL_SCANCODE_APOSTROPHE: return 0xDE;
    default: return 0;
    }
}

/* key press from hardware keyboard or touch overlay */
void plat_key(uint8_t dik, uint32_t vk, bool down) {
    if (!dik) return;
    bool was = g_dikeys[dik] & 0x80;
    pthread_mutex_lock(&g_ilock);
    g_dikeys[dik] = down ? 0x80 : 0;
    if (was != down) push_ev(g_kev, &g_kt, &g_kh, dik, down ? 0x80 : 0);
    pthread_mutex_unlock(&g_ilock);
    if (vk) {
        uint32_t lp = 1u | ((uint32_t)(dik & 0x7F) << 16) | ((dik & 0x80) ? (1u << 24) : 0);
        if (!down) lp |= 0xC0000000u;
        else if (was) lp |= 0x40000000u;
        plat_post_msg(down ? 0x100 : 0x101, vk, lp);  /* WM_KEYDOWN / WM_KEYUP */
    }
}

/* Text from the IME / scripts: the game reads typing from DirectInput key
 * events, so every character becomes a (shift +) key press and release. */
static uint8_t ascii_to_dik(char ch, bool* shift) {
    static const char* row_num = "1234567890-=";
    static const char* row_num_s = "!@#$%^&*()_+";
    static const char* qwerty = "qwertyuiop[]";
    static const char* qwerty_s = "QWERTYUIOP{}";
    static const char* asdf = "asdfghjkl;'`";
    static const char* asdf_s = "ASDFGHJKL:\"~";
    static const char* zxcv = "zxcvbnm,./";
    static const char* zxcv_s = "ZXCVBNM<>?";
    *shift = false;
    const char* p;
    if (ch == ' ') return 0x39;
    if ((p = strchr(row_num, ch))) return (uint8_t)(0x02 + (p - row_num));
    if ((p = strchr(row_num_s, ch))) { *shift = true; return (uint8_t)(0x02 + (p - row_num_s)); }
    if ((p = strchr(qwerty, ch))) return (uint8_t)(0x10 + (p - qwerty));
    if ((p = strchr(qwerty_s, ch))) { *shift = true; return (uint8_t)(0x10 + (p - qwerty_s)); }
    if ((p = strchr(asdf, ch))) return (uint8_t)(0x1E + (p - asdf));
    if ((p = strchr(asdf_s, ch))) { *shift = true; return (uint8_t)(0x1E + (p - asdf_s)); }
    if (ch == '\\') return 0x2B;
    if (ch == '|') { *shift = true; return 0x2B; }
    if ((p = strchr(zxcv, ch))) return (uint8_t)(0x2C + (p - zxcv));
    if ((p = strchr(zxcv_s, ch))) { *shift = true; return (uint8_t)(0x2C + (p - zxcv_s)); }
    return 0;
}

void plat_type_text(const char* text) {
    for (const unsigned char* t = (const unsigned char*)text; *t; t++) {
        bool shift;
        uint8_t dik = ascii_to_dik((char)*t, &shift);
        if (*t < 0x80) plat_post_msg(0x102, *t, 1);   /* WM_CHAR for window-message based text */
        if (!dik) continue;
        pthread_mutex_lock(&g_ilock);
        if (shift) push_ev(g_kev, &g_kt, &g_kh, 0x2A, 0x80);
        push_ev(g_kev, &g_kt, &g_kh, dik, 0x80);
        push_ev(g_kev, &g_kt, &g_kh, dik, 0);
        if (shift) push_ev(g_kev, &g_kt, &g_kh, 0x2A, 0);
        pthread_mutex_unlock(&g_ilock);
    }
}

static void to_guest_xy(float wx, float wy, int* gx, int* gy) {
    int w, h;
    SDL_GetWindowSize(g_win, &w, &h);
    *gx = (int)(wx * (float)g_guest_w / (float)(w ? w : 1));
    *gy = (int)(wy * (float)g_guest_h / (float)(h ? h : 1));
}

static void mouse_button_now(int b, bool down) {
    static const uint32_t dn[3] = {0x201, 0x204, 0x207}, up[3] = {0x202, 0x205, 0x208};
    if (down) g_mbtn |= (uint8_t)(1u << b); else g_mbtn &= (uint8_t)~(1u << b);
    push_ev(g_mev, &g_mt, &g_mh, 12 + (uint32_t)b, down ? 0x80 : 0);   /* DIMOFS_BUTTON0.. */
    uint32_t mk = (g_mbtn & 1 ? 1u : 0) | (g_mbtn & 2 ? 2u : 0) | (g_mbtn & 4 ? 0x10u : 0);
    plat_post_msg(down ? dn[b] : up[b], mk, ((uint32_t)g_my << 16) | ((uint32_t)g_mx & 0xFFFF));
}

static void mouse_delta_now(int dx, int dy) {
    static int no_di = -1, no_wm = -1;
    if (no_di < 0) { no_di = getenv("RT_NO_DIMOUSE") != NULL; no_wm = getenv("RT_NO_WMMOUSE") != NULL; }
    if (!no_di) {
        g_mdx += dx; g_mdy += dy;
        if (dx) push_ev(g_mev, &g_mt, &g_mh, 0, (uint32_t)dx);
        if (dy) push_ev(g_mev, &g_mt, &g_mh, 4, (uint32_t)dy);
    }
    g_mx += dx; g_my += dy;
    clamp_cursor();
    uint32_t mk = (g_mbtn & 1 ? 1u : 0) | (g_mbtn & 2 ? 2u : 0) | (g_mbtn & 4 ? 0x10u : 0);
    if (!no_wm) plat_post_msg(0x200, mk, ((uint32_t)g_my << 16) | ((uint32_t)g_mx & 0xFFFF));
}

/* Absolute pointer input (touch, scripts) is replayed as small relative steps,
 * one per input poll: the game accelerates large mouse deltas, so a single
 * jump would overshoot. Button presses wait until the cursor has arrived. */
typedef struct { int kind, a, b; } PtrAct;   /* kind 0 = move to (a,b), 1 = button a down b */
#define PQ 64
static PtrAct g_pq[PQ];
static int g_pqh, g_pqt;
#define MAX_STEP 40

static void ptr_push(int kind, int a, int b) {
    int n = (g_pqt + 1) % PQ;
    if (n == g_pqh) return;
    /* consecutive moves: only the last target matters */
    if (kind == 0 && g_pqh != g_pqt) {
        int last = (g_pqt + PQ - 1) % PQ;
        if (g_pq[last].kind == 0) { g_pq[last].a = a; g_pq[last].b = b; return; }
    }
    g_pq[g_pqt] = (PtrAct){kind, a, b};
    g_pqt = n;
}

/* Relative deltas from the real mouse that are not yet handed to the game. */
static int g_rel_x, g_rel_y;

/* called with g_ilock held whenever the game polls the mouse.
 * At most ONE axis moves per poll: input.dll reports the accumulated position
 * after every X and every Y event and the engine adds the difference each
 * time, so an X and a Y event in the same batch would count X twice. */
static void ptr_step(void) {
    static int axis;
    if (g_rel_x || g_rel_y) {
        if (g_rel_x && (axis || !g_rel_y)) { mouse_delta_now(g_rel_x, 0); g_rel_x = 0; }
        else { mouse_delta_now(0, g_rel_y); g_rel_y = 0; }
        axis ^= 1;
        return;
    }
    while (g_pqh != g_pqt) {
        PtrAct* p = &g_pq[g_pqh];
        if (p->kind == 1) {
            mouse_button_now(p->a, p->b != 0);
            g_pqh = (g_pqh + 1) % PQ;
            continue;
        }
        int dx = p->a - g_mx, dy = p->b - g_my;
        if (!dx && !dy) { g_pqh = (g_pqh + 1) % PQ; continue; }
        if (dx > MAX_STEP) dx = MAX_STEP;
        if (dx < -MAX_STEP) dx = -MAX_STEP;
        if (dy > MAX_STEP) dy = MAX_STEP;
        if (dy < -MAX_STEP) dy = -MAX_STEP;
        if (dx && (axis || !dy)) mouse_delta_now(dx, 0);
        else mouse_delta_now(0, dy);
        axis ^= 1;
        break;   /* one step per poll */
    }
}

void plat_mouse_button(int b, bool down) {
    pthread_mutex_lock(&g_ilock);
    if (g_pqh == g_pqt) mouse_button_now(b, down);
    else ptr_push(1, b, down);
    pthread_mutex_unlock(&g_ilock);
}

void plat_mouse_move_abs(int gx, int gy) {
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= g_guest_w) gx = g_guest_w - 1;
    if (gy >= g_guest_h) gy = g_guest_h - 1;
    pthread_mutex_lock(&g_ilock);
    ptr_push(0, gx, gy);
    pthread_mutex_unlock(&g_ilock);
}

static void handle_event(SDL_Event* e) {
    switch (e->type) {
    case SDL_QUIT:
        plat_post_msg(0x0010, 0, 0);   /* WM_CLOSE */
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP:
        if (e->key.repeat && e->type == SDL_KEYDOWN) {
            uint32_t vk = sdl_to_vk(e->key.keysym.sym, e->key.keysym.scancode);
            if (vk) plat_post_msg(0x100, vk, 0x40000001u);
            break;
        }
        plat_key(sdl_to_dik(e->key.keysym.scancode), sdl_to_vk(e->key.keysym.sym, e->key.keysym.scancode),
                 e->type == SDL_KEYDOWN);
        break;
    case SDL_TEXTINPUT:
#ifdef __ANDROID__
        /* soft keyboard: no key events, only text */
        plat_type_text(e->text.text);
#else
        /* hardware keyboard: DirectInput already saw the keys */
        for (const unsigned char* p = (const unsigned char*)e->text.text; *p; p++)
            if (*p < 0x80) plat_post_msg(0x102, *p, 1);  /* WM_CHAR */
#endif
        break;
    case SDL_MOUSEMOTION: {
        if (e->motion.which == SDL_TOUCH_MOUSEID || getenv("RT_INPUT")) break;
        /* relative mouse: the game moves its own cursor from DirectInput deltas */
        pthread_mutex_lock(&g_ilock);
        g_rel_x += e->motion.xrel;
        g_rel_y += e->motion.yrel;
        pthread_mutex_unlock(&g_ilock);
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        if (e->button.which == SDL_TOUCH_MOUSEID || getenv("RT_INPUT")) break;
        int b = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
        plat_mouse_button(b, e->type == SDL_MOUSEBUTTONDOWN);
        break;
    }
    case SDL_MOUSEWHEEL:
        pthread_mutex_lock(&g_ilock);
        g_mdz += e->wheel.y * 120;
        push_ev(g_mev, &g_mt, &g_mh, 8, (uint32_t)(e->wheel.y * 120));
        pthread_mutex_unlock(&g_ilock);
        plat_post_msg(0x20A, (uint32_t)(e->wheel.y * 120) << 16, ((uint32_t)g_my << 16) | (uint32_t)g_mx);
        break;
    case SDL_FINGERDOWN:
    case SDL_FINGERUP:
    case SDL_FINGERMOTION: {
        int w, h;
        SDL_GetWindowSize(g_win, &w, &h);
        touch_event(e->type == SDL_FINGERDOWN ? 0 : e->type == SDL_FINGERUP ? 1 : 2,
                    e->tfinger.x * (float)w, e->tfinger.y * (float)h, (long)e->tfinger.fingerId);
        break;
    }
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
#ifndef __ANDROID__
            if (!getenv("RT_NOGRAB")) SDL_SetRelativeMouseMode(SDL_TRUE);
#endif
            plat_post_msg(0x0006, 1, 0);   /* WM_ACTIVATE */
            plat_post_msg(0x001C, 1, 0);   /* WM_ACTIVATEAPP */
        } else if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
#ifndef __ANDROID__
            SDL_SetRelativeMouseMode(SDL_FALSE);
#endif
            /* releasing all keys avoids stuck input after switching apps */
            for (int i = 0; i < 256; i++) if (g_dikeys[i]) plat_key((uint8_t)i, 0, false);
        }
        break;
    default:
        break;
    }
}

/* debug: RT_INPUT="t:click:x,y;t:key:DIK_hex,seconds;t:move:x,y" scripted input (guest coords) */
typedef struct { double t; int kind, a, b; double dur; int state; char* text; } ScriptEv;
static ScriptEv g_script[64];
static int g_nscript = -1;

static void script_parse(void) {
    g_nscript = 0;
    const char* s = getenv("RT_INPUT");
    if (!s) return;
    char buf[2048];
    snprintf(buf, sizeof buf, "%s", s);
    char* sv = NULL;
    for (char* tok = strtok_r(buf, ";", &sv); tok && g_nscript < 64; tok = strtok_r(NULL, ";", &sv)) {
        ScriptEv* e = &g_script[g_nscript];
        char kind[16] = {0};
        double t = 0, dur = 0.15;
        int a = 0, b = 0;
        char text[64] = {0};
        if (sscanf(tok, "%lf:text:%63[^;]", &t, text) == 2) {
            *e = (ScriptEv){t, 4, 0, 0, 0, 0};
            e->text = strdup(text);
        } else if (sscanf(tok, "%lf:%15[a-z]:%x,%lf", &t, kind, &a, &dur) >= 3 && !strcmp(kind, "key")) {
            *e = (ScriptEv){t, 2, a, 0, dur, 0};
        } else if (sscanf(tok, "%lf:%15[a-z]:%d,%d", &t, kind, &a, &b) == 4) {
            *e = (ScriptEv){t, !strcmp(kind, "click") ? 1 : 3, a, b, 0.15, 0};
        } else continue;
        g_nscript++;
    }
    rt_log("scripted input: %d events", g_nscript);
}

static void script_run(void) {
    if (g_nscript < 0) script_parse();
    double now = plat_time_s();
    for (int i = 0; i < g_nscript; i++) {
        ScriptEv* e = &g_script[i];
        if (e->state == 0 && now >= e->t) {
            e->state = 1;
            if (e->kind == 1 || e->kind == 3) plat_mouse_move_abs(e->a, e->b);
            if (e->kind == 1) plat_mouse_button(0, true);
            if (e->kind == 2) plat_key((uint8_t)e->a, 0, true);
            if (e->kind == 3) e->state = 2;
            if (e->kind == 4) {
                plat_type_text(e->text);
                e->state = 2;
            }
            rt_log("script: event %d at %.1fs", i, now);
        } else if (e->state == 1 && now >= e->t + e->dur) {
            e->state = 2;
            if (e->kind == 1) plat_mouse_button(0, false);
            if (e->kind == 2) plat_key((uint8_t)e->a, 0, false);
        }
    }
}

void debug_scan_tick(void);
void plat_pump_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) handle_event(&e);
    script_run();
    debug_scan_tick();
}

bool plat_wait_event(uint32_t ms) {
    SDL_Event e;
    if (SDL_WaitEventTimeout(&e, (int)ms)) {
        handle_event(&e);
        plat_pump_events();
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------- window / GL */
void plat_init(void) {
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#ifndef __ANDROID__
    /* libdecor's GTK plugin aborts on some compositors; plain decorations are enough */
    SDL_SetHint("SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR", "0");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0)
        rt_fatal("SDL_Init: %s", SDL_GetError());
    g_t0 = SDL_GetPerformanceCounter();
    g_freq = (double)SDL_GetPerformanceFrequency();
#if defined(__ANDROID__) || defined(USE_GL4ES)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
#endif
#ifdef __ANDROID__
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI;
    int ww = 0, wh = 0;
#else
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
    int ww = 1280, wh = 720;
    const char* ws = getenv("RT_WINDOW");
    if (ws) sscanf(ws, "%dx%d", &ww, &wh);
#endif
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    g_win = SDL_CreateWindow("Hard Truck 18 Wheels of Steel", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             ww, wh, flags);
    if (!g_win) {
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 16);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
        g_win = SDL_CreateWindow("Hard Truck 18 Wheels of Steel", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 ww, wh, flags);
    }
    if (!g_win) rt_fatal("SDL_CreateWindow: %s", SDL_GetError());
    int dw, dh;
    SDL_GetWindowSize(g_win, &dw, &dh);
    rt_log("window %dx%d", dw, dh);
}

#ifdef USE_GL4ES
static void main_fb_size(int* w, int* h) { SDL_GL_GetDrawableSize(g_win, w, h); }
#endif

bool plat_gl_create(void) {
    if (g_glctx) return true;
    g_glctx = SDL_GL_CreateContext(g_win);
    if (!g_glctx) {
        rt_log("SDL_GL_CreateContext: %s", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(g_win, g_glctx);
#ifdef USE_GL4ES
    set_getprocaddress(SDL_GL_GetProcAddress);
    set_getmainfbsize(main_fb_size);
    initialize_gl4es();
#endif
    SDL_GL_SetSwapInterval(getenv("RT_NOVSYNC") ? 0 : 1);
    rt_log("GL context created");
    return true;
}

void* plat_gl_getproc(const char* name) {
#ifdef USE_GL4ES
    return gl4es_GetProcAddress(name);
#else
    return SDL_GL_GetProcAddress(name);
#endif
}

/* debug: RT_SHOT=<n> saves every n-th frame as port/frame_XXXX.ppm */
static void debug_capture(int w, int h) {
    static int frame, every = -1;
    if (every < 0) every = getenv("RT_SHOT") ? atoi(getenv("RT_SHOT")) : 0;
    frame++;
    if (every <= 0 || frame % every) return;
    typedef void (*rp_t)(int, int, int, int, unsigned, unsigned, void*);
    rp_t rp = (rp_t)plat_gl_getproc("glReadPixels");
    if (!rp) return;
    unsigned char* px = malloc((size_t)w * h * 3);
    rp(0, 0, w, h, 0x1907 /*RGB*/, 0x1401, px);
    char path[1200];
    snprintf(path, sizeof path, "%s/frame_%05d.ppm", g_save_dir, frame);
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6 %d %d 255\n", w, h);
        for (int y = h - 1; y >= 0; y--) fwrite(px + (size_t)y * w * 3, 1, (size_t)w * 3, f);
        fclose(f);
    }
    free(px);
}

void plat_gl_swap(void) {
    static double t_last;
    static int frames;
    frames++;
    double now = plat_time_s();
    if (now - t_last >= 10.0) {
        if (t_last > 0) rt_log("fps: %.1f", frames / (now - t_last));
        t_last = now;
        frames = 0;
    }
    int w, h;
    SDL_GL_GetDrawableSize(g_win, &w, &h);
    touch_draw(w, h);
    debug_capture(w, h);
    SDL_GL_SwapWindow(g_win);
}
void plat_gl_swap_interval(int n) { SDL_GL_SetSwapInterval(n); }

/* on-screen keyboard for names in the game's dialogs */
void plat_toggle_text_input(void) {
    if (SDL_IsTextInputActive()) SDL_StopTextInput();
    else SDL_StartTextInput();
}

void plat_set_guest_size(int w, int h) { if (w > 0 && h > 0) { g_guest_w = w; g_guest_h = h; } }
void plat_get_guest_size(int* w, int* h) { *w = g_guest_w; *h = g_guest_h; }
void plat_drawable_size(int* w, int* h) { SDL_GL_GetDrawableSize(g_win, w, h); }
void plat_screen_size(int* w, int* h) {
#ifdef __ANDROID__
    SDL_GL_GetDrawableSize(g_win, w, h);
#else
    SDL_DisplayMode m;
    if (SDL_GetDesktopDisplayMode(0, &m) == 0) { *w = m.w; *h = m.h; }
    else { *w = 1920; *h = 1080; }
#endif
}

uint32_t plat_ticks_ms(void) { return (uint32_t)(plat_time_s() * 1000.0); }
double plat_time_s(void) { return (double)(SDL_GetPerformanceCounter() - g_t0) / g_freq; }
void plat_sleep_ms(uint32_t ms) { SDL_Delay(ms); }

/* tell the player why the game stopped instead of just disappearing */
void plat_fatal_message(const char* msg) {
    if (getenv("RT_NOBOX") || getenv("RT_INPUT")) return;
    char text[1400];
    snprintf(text, sizeof text,
             "The game stopped because the port hit an unsupported situation:\n\n%s\n\n"
             "Details are in port/port.log (it is kept as port.prev.log after the next start).", msg);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Hard Truck Port", text, g_win);
}

void plat_quit(int code) {
    rt_log("quit(%d)", code);
    SDL_Quit();
    exit(code);
}

/* ---------------------------------------------------------------- audio */
static SDL_AudioDeviceID g_adev;
static PlatAudioCb g_acb;
static int g_arate;
static void audio_cb(void* ud, Uint8* stream, int len) {
    (void)ud;
    if (g_acb) g_acb((int16_t*)stream, len / 4);
    else memset(stream, 0, (size_t)len);
}
bool plat_audio_open(int rate, PlatAudioCb cb) {
    if (g_adev) return true;
    SDL_AudioSpec want = {0}, have;
    want.freq = rate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_cb;
    g_acb = cb;
    g_adev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!g_adev) { rt_log("SDL_OpenAudioDevice: %s", SDL_GetError()); return false; }
    g_arate = have.freq;
    SDL_PauseAudioDevice(g_adev, 0);
    rt_log("audio %d Hz", g_arate);
    return true;
}
void plat_audio_lock(void) { if (g_adev) SDL_LockAudioDevice(g_adev); }
void plat_audio_unlock(void) { if (g_adev) SDL_UnlockAudioDevice(g_adev); }
int plat_audio_rate(void) { return g_arate ? g_arate : 44100; }
