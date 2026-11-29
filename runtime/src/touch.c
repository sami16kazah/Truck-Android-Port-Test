/* Touch controls: on-screen buttons send the game's default key bindings,
 * any other touch drives the mouse (menus). Drawn with GL 1.x after each frame. */
#include "gl_types.h"
#include "platform.h"
#include "rt.h"
#include <stdlib.h>
#include <string.h>

void plat_key(uint8_t dik, uint32_t vk, bool down);
void plat_mouse_button(int b, bool down);
void plat_mouse_move_abs(int gx, int gy);

typedef struct {
    float x0, y0, x1, y1;      /* normalised screen rect */
    const char* label;
    uint8_t dik;
    uint32_t vk;
    int kind;                  /* 0 key, 1 toggle overlay, 2 camera cycle */
    bool driving;              /* hidden when the overlay is collapsed */
    int arrow;                 /* 0 none, 1 left, 2 right, 3 up, 4 down */
} Btn;

static const Btn g_btns[] = {
    {0.00f, 0.52f, 0.13f, 1.00f, "", 0xCB, 0x25, 0, true, 1},
    {0.13f, 0.52f, 0.26f, 1.00f, "", 0xCD, 0x27, 0, true, 2},
    {0.87f, 0.45f, 1.00f, 1.00f, "", 0xC8, 0x26, 0, true, 3},
    {0.74f, 0.62f, 0.87f, 1.00f, "", 0xD0, 0x28, 0, true, 4},
    {0.74f, 0.45f, 0.87f, 0.62f, "HB", 0x39, 0x20, 0, true, 0},
    {0.87f, 0.30f, 1.00f, 0.45f, "GEAR+", 0x1E, 'A', 0, true, 0},
    {0.74f, 0.30f, 0.87f, 0.45f, "GEAR-", 0x2C, 'Z', 0, true, 0},
    {0.00f, 0.11f, 0.08f, 0.20f, "ESC", 0x01, 0x1B, 0, false, 0},
    {0.08f, 0.11f, 0.16f, 0.20f, "HIDE", 0, 0, 1, false, 0},
    {0.16f, 0.11f, 0.24f, 0.20f, "KEYS", 0, 0, 3, false, 0},
    {0.30f, 0.11f, 0.38f, 0.20f, "ENG", 0x12, 'E', 0, true, 0},
    {0.38f, 0.11f, 0.46f, 0.20f, "LIGHT", 0x26, 'L', 0, true, 0},
    {0.46f, 0.11f, 0.54f, 0.20f, "HORN", 0x23, 'H', 0, true, 0},
    {0.54f, 0.11f, 0.62f, 0.20f, "CAM", 0, 0, 2, true, 0},
    {0.62f, 0.11f, 0.70f, 0.20f, "MAP", 0x32, 'M', 0, true, 0},
    {0.70f, 0.11f, 0.78f, 0.20f, "ATT", 0x14, 'T', 0, true, 0},
    {0.78f, 0.11f, 0.86f, 0.20f, "DET", 0x20, 'D', 0, true, 0},
    {0.86f, 0.11f, 0.93f, 0.20f, "NOTE", 0x31, 'N', 0, true, 0},
    {0.93f, 0.11f, 1.00f, 0.20f, "ENTER", 0x1C, 0x0D, 0, false, 0},
};
#define NBTN (int)(sizeof g_btns / sizeof g_btns[0])

static bool g_enabled =
#ifdef __ANDROID__
    true;
#else
    false;
#endif
static bool g_driving = true;
static int g_cam = 0;
static bool g_pressed[NBTN];
static float g_sw = 1, g_sh = 1;

#define MAXF 10
static struct { long id; int btn; bool mouse; bool used; } g_f[MAXF];

static int hit(float x, float y) {
    float nx = x / g_sw, ny = y / g_sh;
    for (int i = 0; i < NBTN; i++) {
        const Btn* b = &g_btns[i];
        if (b->driving && !g_driving) continue;
        if (nx >= b->x0 && nx < b->x1 && ny >= b->y0 && ny < b->y1) return i;
    }
    return -1;
}

void plat_toggle_text_input(void);

static void press(int i, bool down) {
    const Btn* b = &g_btns[i];
    g_pressed[i] = down;
    if (b->kind == 0) plat_key(b->dik, b->vk, down);
    else if (b->kind == 1 && down) g_driving = !g_driving;
    else if (b->kind == 3 && down) plat_toggle_text_input();
    else if (b->kind == 2) {
        static const uint8_t cams[7] = {0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
        if (down) g_cam = (g_cam + 1) % 7;
        plat_key(cams[g_cam], (uint32_t)('1' + g_cam), down);
    }
}

static void to_guest(float x, float y, int* gx, int* gy) {
    int gw, gh;
    plat_get_guest_size(&gw, &gh);
    *gx = (int)(x * (float)gw / g_sw);
    *gy = (int)(y * (float)gh / g_sh);
}

static void check_env(void) {
    static int done;
    if (!done) { done = 1; if (getenv("RT_TOUCH")) g_enabled = atoi(getenv("RT_TOUCH")) != 0; }
}

bool touch_event(int type, float x, float y, long finger) {
    check_env();
    int slot = -1;
    for (int i = 0; i < MAXF; i++) if (g_f[i].used && g_f[i].id == finger) slot = i;
    if (type == 0) {
        for (int i = 0; i < MAXF && slot < 0; i++) if (!g_f[i].used) slot = i;
        if (slot < 0) return false;
        g_f[slot].used = true;
        g_f[slot].id = finger;
        int b = g_enabled ? hit(x, y) : -1;
        g_f[slot].btn = b;
        g_f[slot].mouse = false;
        if (b >= 0) {
            press(b, true);
        } else {
            bool mouse_taken = false;
            for (int i = 0; i < MAXF; i++) if (i != slot && g_f[i].used && g_f[i].mouse) mouse_taken = true;
            if (!mouse_taken) {
                int gx, gy;
                to_guest(x, y, &gx, &gy);
                g_f[slot].mouse = true;
                plat_mouse_move_abs(gx, gy);
                plat_mouse_button(0, true);
            }
        }
        return true;
    }
    if (slot < 0) return false;
    if (type == 2) {
        if (g_f[slot].mouse) {
            int gx, gy;
            to_guest(x, y, &gx, &gy);
            plat_mouse_move_abs(gx, gy);
        } else if (g_f[slot].btn >= 0 && g_btns[g_f[slot].btn].kind == 0) {
            /* sliding between buttons, e.g. from left to right steering */
            int b = hit(x, y);
            if (b != g_f[slot].btn && (b < 0 || g_btns[b].kind == 0)) {
                press(g_f[slot].btn, false);
                g_f[slot].btn = b;
                if (b >= 0) press(b, true);
            }
        }
        return true;
    }
    /* up */
    if (g_f[slot].mouse) {
        int gx, gy;
        to_guest(x, y, &gx, &gy);
        plat_mouse_move_abs(gx, gy);
        plat_mouse_button(0, false);
    } else if (g_f[slot].btn >= 0) {
        press(g_f[slot].btn, false);
    }
    g_f[slot].used = false;
    return true;
}

/* ---------------------------------------------------------------- drawing */
static const uint8_t FONT[][7] = {
    /* A */ {14, 17, 17, 31, 17, 17, 17}, {30, 17, 17, 30, 17, 17, 30}, {14, 17, 16, 16, 16, 17, 14},
    {30, 17, 17, 17, 17, 17, 30}, {31, 16, 16, 30, 16, 16, 31}, {31, 16, 16, 30, 16, 16, 16},
    {14, 17, 16, 23, 17, 17, 15}, {17, 17, 17, 31, 17, 17, 17}, {14, 4, 4, 4, 4, 4, 14},
    {7, 2, 2, 2, 2, 18, 12}, {17, 18, 20, 24, 20, 18, 17}, {16, 16, 16, 16, 16, 16, 31},
    {17, 27, 21, 21, 17, 17, 17}, {17, 17, 25, 21, 19, 17, 17}, {14, 17, 17, 17, 17, 17, 14},
    {30, 17, 17, 30, 16, 16, 16}, {14, 17, 17, 17, 21, 18, 13}, {30, 17, 17, 30, 20, 18, 17},
    {15, 16, 16, 14, 1, 1, 30}, {31, 4, 4, 4, 4, 4, 4}, {17, 17, 17, 17, 17, 17, 14},
    {17, 17, 17, 17, 17, 10, 4}, {17, 17, 17, 21, 21, 21, 10}, {17, 17, 10, 4, 10, 17, 17},
    {17, 17, 10, 4, 4, 4, 4}, {31, 1, 2, 4, 8, 16, 31},
    /* + - */ {0, 4, 4, 31, 4, 4, 0}, {0, 0, 0, 31, 0, 0, 0},
};

typedef void (GLAPIENTRY* f_v)(void);
typedef void (GLAPIENTRY* f_e)(GLenum);
typedef void (GLAPIENTRY* f_ee)(GLenum, GLenum);
typedef void (GLAPIENTRY* f_u)(GLbitfield);
typedef void (GLAPIENTRY* f_ff)(GLfloat, GLfloat);
typedef void (GLAPIENTRY* f_ffff)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (GLAPIENTRY* f_iiii)(GLint, GLint, GLsizei, GLsizei);
typedef void (GLAPIENTRY* f_dddddd)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);

static struct {
    f_u PushAttrib; f_v PopAttrib; f_e MatrixMode; f_v PushMatrix, PopMatrix, LoadIdentity, End;
    f_dddddd Ortho; f_e Disable, Enable, Begin, ActiveTexture; f_ee BlendFunc; f_ffff Color4f; f_ff Vertex2f;
    f_iiii Viewport;
    bool ok;
} gl;

static void load_gl(void) {
    if (gl.ok) return;
#define L(n, s) gl.n = (void*)plat_gl_getproc(s)
    L(PushAttrib, "glPushAttrib"); L(PopAttrib, "glPopAttrib"); L(MatrixMode, "glMatrixMode");
    L(PushMatrix, "glPushMatrix"); L(PopMatrix, "glPopMatrix"); L(LoadIdentity, "glLoadIdentity");
    L(End, "glEnd"); L(Ortho, "glOrtho"); L(Disable, "glDisable"); L(Enable, "glEnable"); L(Begin, "glBegin");
    L(ActiveTexture, "glActiveTextureARB"); L(BlendFunc, "glBlendFunc"); L(Color4f, "glColor4f");
    L(Vertex2f, "glVertex2f"); L(Viewport, "glViewport");
#undef L
    gl.ok = gl.PushAttrib && gl.Begin && gl.Vertex2f && gl.Ortho;
}

static void quad(float x0, float y0, float x1, float y1) {
    gl.Vertex2f(x0, y0); gl.Vertex2f(x1, y0); gl.Vertex2f(x1, y1); gl.Vertex2f(x0, y1);
}

static void text(const char* s, float cx, float cy, float px) {
    int n = (int)strlen(s);
    float w = (float)n * 6 * px - px, x = cx - w / 2, y = cy - 3.5f * px;
    gl.Begin(0x0007);   /* GL_QUADS */
    for (int i = 0; i < n; i++) {
        int g = s[i] >= 'A' && s[i] <= 'Z' ? s[i] - 'A' : s[i] == '+' ? 26 : s[i] == '-' ? 27 : -1;
        if (g >= 0)
            for (int r = 0; r < 7; r++)
                for (int col = 0; col < 5; col++)
                    if (FONT[g][r] & (16 >> col))
                        quad(x + (float)col * px, y + (float)r * px, x + (float)(col + 1) * px, y + (float)(r + 1) * px);
        x += 6 * px;
    }
    gl.End();
}

static void arrow(int dir, float cx, float cy, float s) {
    gl.Begin(0x0004);   /* GL_TRIANGLES */
    switch (dir) {
    case 1: gl.Vertex2f(cx - s, cy); gl.Vertex2f(cx + s, cy - s); gl.Vertex2f(cx + s, cy + s); break;
    case 2: gl.Vertex2f(cx + s, cy); gl.Vertex2f(cx - s, cy - s); gl.Vertex2f(cx - s, cy + s); break;
    case 3: gl.Vertex2f(cx, cy - s); gl.Vertex2f(cx - s, cy + s); gl.Vertex2f(cx + s, cy + s); break;
    case 4: gl.Vertex2f(cx, cy + s); gl.Vertex2f(cx - s, cy - s); gl.Vertex2f(cx + s, cy - s); break;
    }
    gl.End();
}

void touch_draw(int w, int h) {
    g_sw = (float)w;
    g_sh = (float)h;
    check_env();
    if (!g_enabled) return;
    load_gl();
    if (!gl.ok) return;
    gl.PushAttrib(0x000FFFFF);  /* GL_ALL_ATTRIB_BITS */
    if (gl.ActiveTexture) { gl.ActiveTexture(0x84C1); gl.Disable(0x0DE1); gl.ActiveTexture(0x84C0); }
    gl.Disable(0x0DE1);  /* TEXTURE_2D */
    gl.Disable(0x0B71);  /* DEPTH_TEST */
    gl.Disable(0x0B50);  /* LIGHTING */
    gl.Disable(0x0B60);  /* FOG */
    gl.Disable(0x0B44);  /* CULL_FACE */
    gl.Disable(0x0BC0);  /* ALPHA_TEST */
    gl.Disable(0x0C11);  /* SCISSOR_TEST */
    gl.Enable(0x0BE2);   /* BLEND */
    gl.BlendFunc(0x0302, 0x0303);
    gl.Viewport(0, 0, w, h);
    gl.MatrixMode(0x1701); gl.PushMatrix(); gl.LoadIdentity();
    gl.Ortho(0, w, h, 0, -1, 1);
    gl.MatrixMode(0x1700); gl.PushMatrix(); gl.LoadIdentity();
    float px = (float)h / 300.f;
    for (int i = 0; i < NBTN; i++) {
        const Btn* b = &g_btns[i];
        if (b->driving && !g_driving) continue;
        float x0 = b->x0 * w + 3, y0 = b->y0 * h + 3, x1 = b->x1 * w - 3, y1 = b->y1 * h - 3;
        gl.Color4f(0.1f, 0.1f, 0.1f, g_pressed[i] ? 0.55f : 0.28f);
        gl.Begin(0x0007); quad(x0, y0, x1, y1); gl.End();
        gl.Color4f(1, 1, 1, g_pressed[i] ? 0.9f : 0.6f);
        float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        if (b->arrow) arrow(b->arrow, cx, cy, (x1 - x0) * 0.25f);
        const char* lbl = b->kind == 1 ? (g_driving ? "HIDE" : "PAD") : b->label;
        if (lbl[0]) text(lbl, cx, cy, px);
    }
    gl.MatrixMode(0x1701); gl.PopMatrix();
    gl.MatrixMode(0x1700); gl.PopMatrix();
    gl.PopAttrib();
}

void plat_joystick(float* steer, float* accel, float* brake) {
    *steer = 0; *accel = 0; *brake = 0;
}
