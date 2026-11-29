/* user32.dll, gdi32.dll, winmm.dll, wsock32.dll */
#include "platform.h"
#include "rt.h"
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int gformat_public(char* out, size_t n, const char* fmt, uint32_t ap);

/* ---------------------------------------------------------------- windows */
typedef struct {
    uint32_t hwnd, proc, style, exstyle, userdata;
    int x, y, w, h;
    bool visible, alive;
} Wnd;

/* display modes: the phone's aspect ratio first, then classic 4:3 */
typedef struct { int w, h; } Mode;
static Mode g_modes[24];
static int g_nmodes;
static int g_cur_w, g_cur_h;

#define MAX_WND 32
static Wnd g_wnd[MAX_WND];
static uint32_t g_main_hwnd;
static uint32_t g_main_tid;
static int g_cursor_count;

typedef struct { char name[64]; uint32_t proc; } WClass;
static WClass g_class[32];
static int g_nclass;

static Wnd* wnd_get(uint32_t h) {
    for (int i = 0; i < MAX_WND; i++)
        if (g_wnd[i].alive && g_wnd[i].hwnd == h) return &g_wnd[i];
    return NULL;
}

static uint32_t wnd_send(CPU* c, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    Wnd* wd = wnd_get(hwnd);
    if (!wd || !wd->proc) return 0;
    return guest_call(c, wd->proc, 4, hwnd, msg, w, l);
}

static void u_RegisterClassA(CPU* c) {
    uint32_t wc = ARG(0);
    uint32_t nm = gr32(wc + 36);
    if (g_nclass < 32) {
        WClass* k = &g_class[g_nclass++];
        if (nm < 0x10000) snprintf(k->name, sizeof k->name, "#%u", nm);
        else snprintf(k->name, sizeof k->name, "%s", gstr(nm));
        k->proc = gr32(wc + 4);
        rt_log("RegisterClassA(%s) wndproc=%s", k->name, rt_func_name(k->proc));
    }
    RETURN_STD(0xC000 + (uint32_t)g_nclass, 1);
}

static void u_CreateWindowExA(CPU* c) {
    uint32_t exstyle = ARG(0), cls = ARG(1), title = ARG(2), style = ARG(3);
    int x = (int)ARG(4), y = (int)ARG(5), w = (int)ARG(6), h = (int)ARG(7);
    uint32_t parent = ARG(8), param = ARG(11);
    char cname[64];
    if (cls < 0x10000) snprintf(cname, sizeof cname, "#%u", cls);
    else snprintf(cname, sizeof cname, "%s", gstr(cls));
    uint32_t proc = 0;
    for (int i = 0; i < g_nclass; i++)
        if (!strcasecmp(g_class[i].name, cname)) proc = g_class[i].proc;
    Wnd* wd = NULL;
    for (int i = 0; i < MAX_WND; i++)
        if (!g_wnd[i].alive) { wd = &g_wnd[i]; wd->hwnd = 0x10010u + 0x10u * (uint32_t)i; break; }
    if (!wd) RETURN_STD(0, 12);
    if (w <= 0 || w == (int)0x80000000) w = 800;
    if (h <= 0 || h == (int)0x80000000) h = 600;
    if (x == (int)0x80000000) x = 0;
    if (y == (int)0x80000000) y = 0;
    *wd = (Wnd){wd->hwnd, proc, style, exstyle, 0, x, y, w, h, false, true};
    if (!g_main_hwnd && !parent) {
        g_main_hwnd = wd->hwnd;
        g_main_tid = c->thread_id;
        plat_set_guest_size(w, h);
    }
    rt_log("CreateWindowExA(%s, \"%s\", %dx%d) -> %08x", cname, title ? gstr(title) : "", w, h, wd->hwnd);
    uint32_t cs = gcalloc(1, 48);
    gw32(cs, param); gw32(cs + 4, ARG(10)); gw32(cs + 8, ARG(9)); gw32(cs + 12, parent);
    gw32(cs + 16, (uint32_t)h); gw32(cs + 20, (uint32_t)w); gw32(cs + 24, (uint32_t)y); gw32(cs + 28, (uint32_t)x);
    gw32(cs + 32, style); gw32(cs + 36, title); gw32(cs + 40, cls); gw32(cs + 44, exstyle);
    uint32_t hw = wd->hwnd;
    if (!wnd_send(c, hw, 0x0081, 0, cs)) { /* WM_NCCREATE */ }
    if ((int32_t)wnd_send(c, hw, 0x0001, 0, cs) == -1) {   /* WM_CREATE */
        wd->alive = false;
        gfree(cs);
        RETURN_STD(0, 12);
    }
    gfree(cs);
    wnd_send(c, hw, 0x0005, 0, ((uint32_t)h << 16) | ((uint32_t)w & 0xFFFF));
    wnd_send(c, hw, 0x0003, 0, ((uint32_t)y << 16) | ((uint32_t)x & 0xFFFF));
    if (style & 0x10000000u) wd->visible = true;
    RETURN_STD(hw, 12);
}

static void u_DefWindowProcA(CPU* c) {
    uint32_t hwnd = ARG(0), msg = ARG(1);
    switch (msg) {
    case 0x0010: {  /* WM_CLOSE -> DestroyWindow */
        Wnd* wd = wnd_get(hwnd);
        if (wd) { wnd_send(c, hwnd, 0x0002, 0, 0); wd->alive = false; }
        RETURN_STD(0, 4);
    }
    case 0x0081: RETURN_STD(1, 4);   /* WM_NCCREATE */
    case 0x0014: RETURN_STD(1, 4);   /* WM_ERASEBKGND */
    default: RETURN_STD(0, 4);
    }
}

static void u_ShowWindow(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    if (!wd) RETURN_STD(0, 2);
    bool was = wd->visible;
    wd->visible = ARG(1) != 0;
    if (wd->visible && !was) {
        wnd_send(c, wd->hwnd, 0x0018, 1, 0);   /* WM_SHOWWINDOW */
        wnd_send(c, wd->hwnd, 0x001C, 1, 0);   /* WM_ACTIVATEAPP */
        wnd_send(c, wd->hwnd, 0x0006, 1, 0);   /* WM_ACTIVATE */
        wnd_send(c, wd->hwnd, 0x0007, 0, 0);   /* WM_SETFOCUS */
    }
    RETURN_STD(was, 2);
}
static void u_UpdateWindow(CPU* c) { RETURN_STD(1, 1); }
static void u_DestroyWindow(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    if (!wd) RETURN_STD(0, 1);
    wnd_send(c, wd->hwnd, 0x0002, 0, 0);   /* WM_DESTROY */
    wd->alive = false;
    if (wd->hwnd == g_main_hwnd) g_main_hwnd = 0;
    RETURN_STD(1, 1);
}
static void u_CloseWindow(CPU* c) { RETURN_STD(1, 1); }

static void u_SetWindowPos(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    uint32_t flags = ARG(6);
    if (!wd) RETURN_STD(0, 7);
    rt_log("SetWindowPos(%08x, %d,%d %dx%d, flags %x)", ARG(0), (int)ARG(2), (int)ARG(3), (int)ARG(4), (int)ARG(5), flags);
    if (!(flags & 2)) { wd->x = (int)ARG(2); wd->y = (int)ARG(3); }
    if (!(flags & 1)) {
        wd->w = (int)ARG(4); wd->h = (int)ARG(5);
        if (wd->hwnd == g_main_hwnd) plat_set_guest_size(wd->w, wd->h);
        wnd_send(c, wd->hwnd, 0x0005, 0, ((uint32_t)wd->h << 16) | ((uint32_t)wd->w & 0xFFFF));
    }
    if (flags & 0x40) wd->visible = true;
    if (flags & 0x80) wd->visible = false;
    RETURN_STD(1, 7);
}
static void u_AdjustWindowRectEx(CPU* c) { RETURN_STD(1, 4); }
static void u_GetClientRect(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    uint32_t r = ARG(1);
    int w = wd ? wd->w : 800, h = wd ? wd->h : 600;
    gw32(r, 0); gw32(r + 4, 0); gw32(r + 8, (uint32_t)w); gw32(r + 12, (uint32_t)h);
    RETURN_STD(1, 2);
}
static void u_GetWindowRect(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    uint32_t r = ARG(1);
    if (!wd) {
        int w, h;
        plat_get_guest_size(&w, &h);
        gw32(r, 0); gw32(r + 4, 0); gw32(r + 8, (uint32_t)w); gw32(r + 12, (uint32_t)h);
        RETURN_STD(1, 2);
    }
    gw32(r, (uint32_t)wd->x); gw32(r + 4, (uint32_t)wd->y);
    gw32(r + 8, (uint32_t)(wd->x + wd->w)); gw32(r + 12, (uint32_t)(wd->y + wd->h));
    RETURN_STD(1, 2);
}
static void u_ClientToScreen(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    if (wd) { gw32(ARG(1), gr32(ARG(1)) + (uint32_t)wd->x); gw32(ARG(1) + 4, gr32(ARG(1) + 4) + (uint32_t)wd->y); }
    RETURN_STD(1, 2);
}
static void u_ScreenToClient(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    if (wd) { gw32(ARG(1), gr32(ARG(1)) - (uint32_t)wd->x); gw32(ARG(1) + 4, gr32(ARG(1) + 4) - (uint32_t)wd->y); }
    RETURN_STD(1, 2);
}
static void u_InvalidateRect(CPU* c) { RETURN_STD(1, 3); }
static void u_RedrawWindow(CPU* c) { RETURN_STD(1, 4); }

static void u_SetWindowLongA(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    int32_t idx = (int32_t)ARG(1);
    uint32_t v = ARG(2), old = 0;
    if (!wd) RETURN_STD(0, 3);
    switch (idx) {
    case -4: old = wd->proc; wd->proc = v; break;
    case -16: old = wd->style; wd->style = v; break;
    case -20: old = wd->exstyle; wd->exstyle = v; break;
    case -21: old = wd->userdata; wd->userdata = v; break;
    }
    RETURN_STD(old, 3);
}
static void u_GetWindowLongA(CPU* c) {
    Wnd* wd = wnd_get(ARG(0));
    int32_t idx = (int32_t)ARG(1);
    if (!wd) RETURN_STD(0, 2);
    switch (idx) {
    case -4: RETURN_STD(wd->proc, 2);
    case -16: RETURN_STD(wd->style, 2);
    case -20: RETURN_STD(wd->exstyle, 2);
    case -21: RETURN_STD(wd->userdata, 2);
    }
    RETURN_STD(0, 2);
}

/* ---------------------------------------------------------------- messages */
/* window messages belong to the thread that owns the main window */
static bool is_ui_thread(CPU* c) {
    return g_main_tid ? c->thread_id == g_main_tid : c->thread_id == 0x100;
}


typedef struct { uint32_t hwnd, msg, w, l; } QMsg;
#define TQ 64
static QMsg g_tq[TQ];
static int g_tqh, g_tqt;

static bool next_msg(QMsg* out, bool remove) {
    if (g_tqh != g_tqt) {
        *out = g_tq[g_tqh];
        if (remove) g_tqh = (g_tqh + 1) % TQ;
        return true;
    }
    PlatMsg pm;
    if (plat_poll_msg(&pm, remove)) {
        *out = (QMsg){g_main_hwnd, pm.msg, pm.wparam, pm.lparam};
        return true;
    }
    return false;
}

static void write_msg(uint32_t p, const QMsg* m) {
    int x, y;
    plat_mouse_pos(&x, &y);
    gw32(p, m->hwnd); gw32(p + 4, m->msg); gw32(p + 8, m->w); gw32(p + 12, m->l);
    gw32(p + 16, plat_ticks_ms()); gw32(p + 20, (uint32_t)x); gw32(p + 24, (uint32_t)y);
}

static void u_PeekMessageA(CPU* c) {
    uint32_t pmsg = ARG(0), remove = ARG(4) & 1;
    if (!is_ui_thread(c)) RETURN_STD(0, 5);
    plat_pump_events();
    QMsg m;
    if (!next_msg(&m, remove)) RETURN_STD(0, 5);
    write_msg(pmsg, &m);
    RETURN_STD(1, 5);
}
static void u_GetMessageA(CPU* c) {
    uint32_t pmsg = ARG(0);
    QMsg m;
    for (;;) {
        plat_pump_events();
        if (next_msg(&m, true)) break;
        plat_wait_event(10);
    }
    write_msg(pmsg, &m);
    RETURN_STD(m.msg != 0x0012, 4);   /* WM_QUIT -> FALSE */
}
static void u_TranslateMessage(CPU* c) { RETURN_STD(0, 1); }
static void u_DispatchMessageA(CPU* c) {
    uint32_t p = ARG(0);
    uint32_t hwnd = gr32(p), msg = gr32(p + 4), w = gr32(p + 8), l = gr32(p + 12);
    uint32_t r = hwnd ? wnd_send(c, hwnd, msg, w, l) : 0;
    RETURN_STD(r, 1);
}
static void u_SendMessageA(CPU* c) {
    RETURN_STD(wnd_send(c, ARG(0), ARG(1), ARG(2), ARG(3)), 4);
}
static void u_PostMessageA(CPU* c) {
    int n = (g_tqt + 1) % TQ;
    if (n != g_tqh) { g_tq[g_tqt] = (QMsg){ARG(0), ARG(1), ARG(2), ARG(3)}; g_tqt = n; }
    RETURN_STD(1, 4);
}
static void u_PostThreadMessageA(CPU* c) {
    int n = (g_tqt + 1) % TQ;
    if (n != g_tqh) { g_tq[g_tqt] = (QMsg){0, ARG(1), ARG(2), ARG(3)}; g_tqt = n; }
    RETURN_STD(1, 4);
}
static void u_PostQuitMessage(CPU* c) {
    int n = (g_tqt + 1) % TQ;
    if (n != g_tqh) { g_tq[g_tqt] = (QMsg){0, 0x0012, ARG(0), 0}; g_tqt = n; }
    RET_STD(1);
}

uint32_t k32_wait_one(uint32_t handle, uint32_t ms);
static void u_MsgWaitForMultipleObjects(CPU* c) {
    uint32_t n = ARG(0), hs = ARG(1), ms = ARG(3);
    uint32_t start = plat_ticks_ms();
    bool ui = is_ui_thread(c);
    for (;;) {
        if (ui) {
            plat_pump_events();
            if (g_tqh != g_tqt || plat_msg_pending()) RETURN_STD(n, 5);
        }
        for (uint32_t i = 0; i < n; i++)
            if (k32_wait_one(gr32(hs + 4 * i), 0) == 0) RETURN_STD(i, 5);
        uint32_t el = plat_ticks_ms() - start;
        if (ms != 0xFFFFFFFFu && el >= ms) RETURN_STD(0x102, 5);
        uint32_t left = ms == 0xFFFFFFFFu ? 5 : ms - el;
        if (ui) plat_wait_event(left < 5 ? left : 5);
        else plat_sleep_ms(left < 2 ? left : 2);
    }
}

/* ---------------------------------------------------------------- input */
static void u_GetCursorPos(CPU* c) {
    int x, y;
    plat_mouse_pos(&x, &y);
    if (g_trace_hle > 1) rt_log("GetCursorPos -> %d,%d", x, y);
    gw32(ARG(0), (uint32_t)x); gw32(ARG(0) + 4, (uint32_t)y);
    RETURN_STD(1, 1);
}
static void u_SetCursorPos(CPU* c) {
    if (g_trace_hle > 1) rt_log("SetCursorPos(%d,%d)", (int)ARG(0), (int)ARG(1));
    plat_warp_mouse((int)ARG(0), (int)ARG(1));
    RETURN_STD(1, 2);
}
static void u_ShowCursor(CPU* c) {
    g_cursor_count += ARG(0) ? 1 : -1;
    RETURN_STD((uint32_t)g_cursor_count, 1);
}
static void u_SetCursor(CPU* c) { RETURN_STD(0x5001, 1); }
static void u_LoadCursorA(CPU* c) { RETURN_STD(0x5001, 2); }
static void u_LoadIconA(CPU* c) { RETURN_STD(0x5002, 2); }
static void u_LoadImageA(CPU* c) { RETURN_STD(0x5003, 6); }
static void u_SetCapture(CPU* c) { RETURN_STD(0, 1); }
static void u_ReleaseCapture(CPU* c) { RETURN_STD(1, 0); }
static void u_GetKeyboardState(CPU* c) {
    uint8_t* out = G(ARG(0));
    memset(out, 0, 256);
    static const struct { uint8_t vk, dik; } m[] = {
        {0x10, 0x2A}, {0x10, 0x36}, {0x11, 0x1D}, {0x11, 0x9D}, {0x12, 0x38}, {0x12, 0xB8},
        {0x25, 0xCB}, {0x26, 0xC8}, {0x27, 0xCD}, {0x28, 0xD0}, {0x0D, 0x1C}, {0x20, 0x39}, {0x1B, 0x01},
    };
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
        if (g_dikeys[m[i].dik]) out[m[i].vk] = 0x80;
    RETURN_STD(1, 1);
}
static void u_GetAsyncKeyState(CPU* c) { RETURN_STD(0, 1); }
static void u_GetSystemMetrics(CPU* c) {
    int w, h;
    plat_get_guest_size(&w, &h);
    switch (ARG(0)) {
    case 0: case 16: case 78: RETURN_STD(w, 1);
    case 1: case 17: case 79: RETURN_STD(h, 1);
    default: RETURN_STD(0, 1);
    }
}
static void u_GetDesktopWindow(CPU* c) { RETURN_STD(0x10001, 0); }
static void u_GetForegroundWindow(CPU* c) { RETURN_STD(g_main_hwnd, 0); }
static void u_SetForegroundWindow(CPU* c) { RETURN_STD(1, 1); }
static void u_SetActiveWindow(CPU* c) { RETURN_STD(g_main_hwnd, 1); }
static void u_SetFocus(CPU* c) { RETURN_STD(g_main_hwnd, 1); }
static void u_GetFocus(CPU* c) { RETURN_STD(g_main_hwnd, 0); }
static void u_GetActiveWindow(CPU* c) { RETURN_STD(g_main_hwnd, 0); }
static void u_GetWindowThreadProcessId(CPU* c) {
    if (ARG(1)) gw32(ARG(1), 0x1000);
    RETURN_STD(g_main_tid ? g_main_tid : c->thread_id, 2);
}
static void u_AttachThreadInput(CPU* c) { RETURN_STD(1, 3); }
static void u_GetDC(CPU* c) { RETURN_STD(0x20010, 1); }
static void u_ReleaseDC(CPU* c) { RETURN_STD(1, 2); }
static void u_MessageBoxA(CPU* c) {
    rt_log("MessageBoxA: [%s] %s", ARG(2) ? gstr(ARG(2)) : "", ARG(1) ? gstr(ARG(1)) : "");
    RETURN_STD(1, 4);
}
static void u_wvsprintfA(CPU* c) {
    RETURN_STD(gformat_public((char*)G(ARG(0)), 1024, gstr(ARG(1)), ARG(2)), 3);
}
static void u_wsprintfA(CPU* c) {   /* cdecl */
    RETURN_C(gformat_public((char*)G(ARG(0)), 1024, gstr(ARG(1)), c->esp + 12));
}


static void build_modes(void) {
    if (g_nmodes) return;
    int sw, sh;
    plat_screen_size(&sw, &sh);
    if (sw < sh) { int t = sw; sw = sh; sh = t; }
    static const int heights[] = {480, 540, 600, 720, 768, 900, 1080};
    for (size_t i = 0; i < sizeof heights / sizeof heights[0]; i++) {
        int h = heights[i];
        if (h > sh) break;
        int w = (int)((long)h * sw / sh) & ~7;
        g_modes[g_nmodes++] = (Mode){w, h};
    }
    if (g_nmodes == 0 || g_modes[g_nmodes - 1].h != sh) g_modes[g_nmodes++] = (Mode){sw & ~7, sh};
    static const Mode classic[] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 960}};
    for (size_t i = 0; i < 4; i++)
        if (classic[i].h <= sh) g_modes[g_nmodes++] = classic[i];
    if (!g_cur_w) { g_cur_w = sw; g_cur_h = sh; }
}

static void u_EnumDisplaySettingsA(CPU* c) {
    build_modes();
    int32_t idx = (int32_t)ARG(1);
    uint32_t dm = ARG(2);
    int w, h, bpp = 32;
    if (idx < 0) { w = g_cur_w; h = g_cur_h; }
    else {
        if (idx >= 2 * g_nmodes) RETURN_STD(0, 3);
        w = g_modes[idx / 2].w; h = g_modes[idx / 2].h;
        bpp = (idx & 1) ? 32 : 16;
    }
    memset(G(dm), 0, 156);
    snprintf((char*)G(dm), 32, "Display");
    gw16(dm + 36, 156);
    gw32(dm + 40, 0x5C0000);
    gw32(dm + 104, (uint32_t)bpp); gw32(dm + 108, (uint32_t)w); gw32(dm + 112, (uint32_t)h);
    gw32(dm + 120, 60);
    RETURN_STD(1, 3);
}
static void u_ChangeDisplaySettingsA(CPU* c) {
    uint32_t dm = ARG(0);
    if (dm) {
        int w = (int)gr32(dm + 108), h = (int)gr32(dm + 112);
        rt_log("ChangeDisplaySettings %dx%d", w, h);
        /* fullscreen: the game's window covers the new "screen" */
        if (w > 0 && h > 0) {
            g_cur_w = w; g_cur_h = h;
            plat_set_guest_size(w, h);
            Wnd* wd = wnd_get(g_main_hwnd);
            if (wd) { wd->x = wd->y = 0; wd->w = w; wd->h = h; }
        }
    }
    RETURN_STD(0, 2);
}

#define U(n) {"user32.dll", #n, u_##n}
const HleExport hle_user32[] = {
    U(AdjustWindowRectEx), U(AttachThreadInput), U(ChangeDisplaySettingsA), U(ClientToScreen), U(CloseWindow),
    U(CreateWindowExA), U(DefWindowProcA), U(DestroyWindow), U(DispatchMessageA), U(EnumDisplaySettingsA),
    U(GetActiveWindow), U(GetAsyncKeyState), U(GetClientRect), U(GetCursorPos), U(GetDC), U(GetDesktopWindow),
    U(GetFocus), U(GetForegroundWindow), U(GetKeyboardState), U(GetMessageA), U(GetSystemMetrics),
    U(GetWindowLongA), U(GetWindowRect), U(GetWindowThreadProcessId), U(InvalidateRect), U(LoadCursorA),
    U(LoadIconA), U(LoadImageA), U(MessageBoxA), U(MsgWaitForMultipleObjects), U(PeekMessageA), U(PostMessageA),
    U(PostQuitMessage), U(PostThreadMessageA), U(RedrawWindow), U(RegisterClassA), U(ReleaseCapture),
    U(ReleaseDC), U(ScreenToClient), U(SendMessageA), U(SetActiveWindow), U(SetCapture), U(SetCursor),
    U(SetCursorPos), U(SetFocus), U(SetForegroundWindow), U(SetWindowLongA), U(SetWindowPos), U(ShowCursor),
    U(ShowWindow), U(TranslateMessage), U(UpdateWindow), U(wsprintfA), U(wvsprintfA),
    {0},
};

/* ---------------------------------------------------------------- gdi32 */
static void g_ChoosePixelFormat(CPU* c) { RETURN_STD(1, 2); }
static void g_SetPixelFormat(CPU* c) { RETURN_STD(1, 3); }
static void g_DescribePixelFormat(CPU* c) {
    uint32_t p = ARG(3);
    if (p && ARG(2) >= 40) {
        memset(G(p), 0, 40);
        gw16(p, 40); gw16(p + 2, 1);
        gw32(p + 4, 0x25);              /* DRAW_TO_WINDOW | SUPPORT_OPENGL | DOUBLEBUFFER */
        gw8(p + 8, 0); gw8(p + 9, 32);
        gw8(p + 10, 8); gw8(p + 11, 16); gw8(p + 12, 8); gw8(p + 13, 8); gw8(p + 14, 8); gw8(p + 15, 0);
        gw8(p + 16, 8); gw8(p + 17, 24);
        gw8(p + 23, 24); gw8(p + 24, 8);
    }
    RETURN_STD(1, 4);
}
static void g_GetPixelFormat(CPU* c) { RETURN_STD(1, 1); }
static void g_SwapBuffers(CPU* c) { plat_gl_swap(); RETURN_STD(1, 1); }
static uint16_t g_gamma[768];
static void g_GetDeviceGammaRamp(CPU* c) {
    if (!g_gamma[767]) for (int i = 0; i < 768; i++) g_gamma[i] = (uint16_t)((i % 256) * 257);
    memcpy(G(ARG(1)), g_gamma, sizeof g_gamma);
    RETURN_STD(1, 2);
}
static void g_SetDeviceGammaRamp(CPU* c) {
    memcpy(g_gamma, G(ARG(1)), sizeof g_gamma);
    RETURN_STD(1, 2);
}
static void g_GetDeviceCaps(CPU* c) {
    int w, h;
    plat_get_guest_size(&w, &h);
    switch (ARG(1)) {
    case 8: RETURN_STD(w, 2);
    case 10: RETURN_STD(h, 2);
    case 12: RETURN_STD(32, 2);
    case 116: RETURN_STD(60, 2);
    default: RETURN_STD(0, 2);
    }
}
static void g_GetStockObject(CPU* c) { RETURN_STD(0x6000 + ARG(0), 1); }

#define GD(n) {"gdi32.dll", #n, g_##n}
const HleExport hle_gdi32[] = {
    GD(ChoosePixelFormat), GD(DescribePixelFormat), GD(GetDeviceCaps), GD(GetDeviceGammaRamp),
    GD(GetPixelFormat), GD(GetStockObject), GD(SetDeviceGammaRamp), GD(SetPixelFormat), GD(SwapBuffers),
    {0},
};

/* ---------------------------------------------------------------- winmm */
static void w_timeGetTime(CPU* c) { RETURN_STD(plat_ticks_ms(), 0); }
static void w_timeBeginPeriod(CPU* c) { RETURN_STD(0, 1); }
static void w_timeEndPeriod(CPU* c) { RETURN_STD(0, 1); }
const HleExport hle_winmm[] = {
    {"winmm.dll", "timeGetTime", w_timeGetTime},
    {"winmm.dll", "timeBeginPeriod", w_timeBeginPeriod},
    {"winmm.dll", "timeEndPeriod", w_timeEndPeriod},
    {0},
};

/* ---------------------------------------------------------------- wsock32: no network */
static void s_WSAStartup(CPU* c) {
    uint32_t d = ARG(1);
    if (d) { memset(G(d), 0, 400); gw16(d, 0x0101); gw16(d + 2, 0x0202); }
    RETURN_STD(0, 2);
}
static void s_WSACleanup(CPU* c) { RETURN_STD(0, 0); }
static void s_WSAGetLastError(CPU* c) { RETURN_STD(10050, 0); }
static void s_socket(CPU* c) { RETURN_STD(0xFFFFFFFFu, 3); }
static void s_fail3(CPU* c) { RETURN_STD(0xFFFFFFFFu, 3); }
static void s_fail1(CPU* c) { RETURN_STD(0xFFFFFFFFu, 1); }
static void s_fail5(CPU* c) { RETURN_STD(0xFFFFFFFFu, 5); }
static void s_fail6(CPU* c) { RETURN_STD(0xFFFFFFFFu, 6); }
static void s_htons(CPU* c) { RETURN_STD(((ARG(0) & 0xFF) << 8) | ((ARG(0) >> 8) & 0xFF), 1); }
static void s_inet_addr(CPU* c) {
    struct in_addr a;
    RETURN_STD(inet_aton(gstr(ARG(0)), &a) ? a.s_addr : 0xFFFFFFFFu, 1);
}
static void s_inet_ntoa(CPU* c) {
    static uint32_t buf;
    if (!buf) buf = mem_low_alloc(20);
    uint32_t a = ARG(0);
    snprintf((char*)G(buf), 20, "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, a >> 24);
    RETURN_STD(buf, 1);
}
const HleExport hle_wsock32[] = {
    {"wsock32.dll", "WSAStartup", s_WSAStartup}, {"wsock32.dll", "WSACleanup", s_WSACleanup},
    {"wsock32.dll", "WSAGetLastError", s_WSAGetLastError}, {"wsock32.dll", "socket", s_socket},
    {"wsock32.dll", "bind", s_fail3}, {"wsock32.dll", "closesocket", s_fail1},
    {"wsock32.dll", "getsockopt", s_fail5}, {"wsock32.dll", "ioctlsocket", s_fail3},
    {"wsock32.dll", "recvfrom", s_fail6}, {"wsock32.dll", "sendto", s_fail6},
    {"wsock32.dll", "htons", s_htons}, {"wsock32.dll", "ntohs", s_htons},
    {"wsock32.dll", "inet_addr", s_inet_addr}, {"wsock32.dll", "inet_ntoa", s_inet_ntoa},
    {0},
};
