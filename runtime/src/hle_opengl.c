/* opengl32.dll: wgl* plus glue for the generated GL thunks (hle_opengl_gen.c). */
#include "gl_types.h"
#include "platform.h"
#include "rt.h"
#include <stdlib.h>
#include <string.h>

extern const HleExport hle_opengl32_gl[];

void gl_missing(const char* name) { rt_log("GL: %s not available on this device", name); }

uint32_t gl_string_to_guest(uint32_t name, const unsigned char* s) {
    static uint32_t cache[8];
    static const uint32_t names[8] = {0x1F00, 0x1F01, 0x1F02, 0x1F03};
    int slot = -1;
    for (int i = 0; i < 4; i++) if (names[i] == name) slot = i;
    if (slot < 0 || !s) return 0;
    if (!cache[slot]) {
        const char* str = (const char*)s;
        char buf[8192];
        if (name == 0x1F03) {
            /* the engine expects classic extension names */
            snprintf(buf, sizeof buf, "%s GL_ARB_multitexture GL_EXT_compiled_vertex_array GL_EXT_texture_env_combine "
                     "GL_EXT_texture_env_add GL_EXT_texture_edge_clamp GL_SGIS_texture_edge_clamp", str);
            str = buf;
        }
        if (name == 0x1F02 && getenv("RT_GL_VERSION")) str = getenv("RT_GL_VERSION");
        cache[slot] = mem_low_strdup(str);
        rt_log("glGetString(%04x) = %.200s", name, str);
    }
    return cache[slot];
}

/* the game renders for its own window size; scale to the real drawable */
static void scale_rect(int* x, int* y, int* w, int* h) {
    int gw, gh, dw, dh;
    plat_get_guest_size(&gw, &gh);
    plat_drawable_size(&dw, &dh);
    if (gw <= 0 || gh <= 0 || (gw == dw && gh == dh)) return;
    *x = (int)((long)*x * dw / gw);
    *y = (int)((long)*y * dh / gh);
    *w = (int)((long)*w * dw / gw);
    *h = (int)((long)*h * dh / gh);
}

void T_glViewport(CPU* c) {
    typedef void (GLAPIENTRY * fn_t)(GLint, GLint, GLsizei, GLsizei);
    static fn_t fn;
    if (!fn) fn = (fn_t)plat_gl_getproc("glViewport");
    int x = (int)ARG(0), y = (int)ARG(1), w = (int)ARG(2), h = (int)ARG(3);
    scale_rect(&x, &y, &w, &h);
    if (fn) fn(x, y, w, h);
    RET_STD(4);
}
void T_glScissor(CPU* c) {
    typedef void (GLAPIENTRY * fn_t)(GLint, GLint, GLsizei, GLsizei);
    static fn_t fn;
    if (!fn) fn = (fn_t)plat_gl_getproc("glScissor");
    int x = (int)ARG(0), y = (int)ARG(1), w = (int)ARG(2), h = (int)ARG(3);
    scale_rect(&x, &y, &w, &h);
    if (fn) fn(x, y, w, h);
    RET_STD(4);
}
void T_glReadPixels(CPU* c) {
    typedef void (GLAPIENTRY * fn_t)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
    static fn_t fn;
    if (!fn) fn = (fn_t)plat_gl_getproc("glReadPixels");
    if (fn) fn((GLint)ARG(0), (GLint)ARG(1), (GLsizei)ARG(2), (GLsizei)ARG(3), ARG(4), ARG(5), G(ARG(6)));
    RET_STD(7);
}

static HleFn gl_find(const char* name) {
    for (const HleExport* e = hle_opengl32_gl; e->name; e++)
        if (!strcmp(e->name, name)) return e->fn;
    return NULL;
}

/* ---------------------------------------------------------------- wgl */
static uint32_t g_ctx, g_cur_ctx, g_cur_dc;
static void wglCreateContext(CPU* c) {
    if (!plat_gl_create()) RETURN_STD(0, 1);
    g_ctx = 0x30001;
    RETURN_STD(g_ctx, 1);
}
static void wglDeleteContext(CPU* c) { RETURN_STD(1, 1); }
static void wglMakeCurrent(CPU* c) {
    g_cur_dc = ARG(0);
    g_cur_ctx = ARG(1);
    RETURN_STD(1, 2);
}
static void wglGetCurrentContext(CPU* c) { RETURN_STD(g_cur_ctx, 0); }
static void wglGetCurrentDC(CPU* c) { RETURN_STD(g_cur_dc, 0); }
static void wglShareLists(CPU* c) { RETURN_STD(1, 2); }
static void wglSwapBuffers(CPU* c) { plat_gl_swap(); RETURN_STD(1, 1); }
static void wglSwapLayerBuffers(CPU* c) { plat_gl_swap(); RETURN_STD(1, 2); }
static void wglSwapIntervalEXT(CPU* c) { plat_gl_swap_interval((int)ARG(0)); RETURN_STD(1, 1); }
static void wglGetSwapIntervalEXT(CPU* c) { RETURN_STD(1, 0); }
static void wglChoosePixelFormat(CPU* c) { RETURN_STD(1, 2); }
static void wglSetPixelFormat(CPU* c) { RETURN_STD(1, 3); }
static void wglGetPixelFormat(CPU* c) { RETURN_STD(1, 1); }
static void wglDescribePixelFormat(CPU* c) {
    uint32_t p = ARG(3);
    if (p && ARG(2) >= 40) {
        memset(G(p), 0, 40);
        gw16(p, 40); gw16(p + 2, 1); gw32(p + 4, 0x25);
        gw8(p + 9, 32); gw8(p + 10, 8); gw8(p + 11, 16); gw8(p + 12, 8); gw8(p + 13, 8); gw8(p + 14, 8);
        gw8(p + 16, 8); gw8(p + 17, 24); gw8(p + 23, 24); gw8(p + 24, 8);
    }
    RETURN_STD(1, 4);
}
static void wglGetProcAddress(CPU* c) {
    const char* n = gstr(ARG(0));
    static const struct { const char* name; HleFn fn; } wext[] = {
        {"wglSwapIntervalEXT", wglSwapIntervalEXT}, {"wglGetSwapIntervalEXT", wglGetSwapIntervalEXT},
    };
    for (size_t i = 0; i < sizeof wext / sizeof wext[0]; i++)
        if (!strcmp(n, wext[i].name)) RETURN_STD(rt_thunk(wext[i].fn, wext[i].name), 1);
    HleFn fn = gl_find(n);
    uint32_t r = 0;
    if (fn) {
        char* label = malloc(strlen(n) + 14);
        sprintf(label, "opengl32.dll!%s", n);
        r = rt_thunk(fn, label);
    }
    rt_log("wglGetProcAddress(%s) -> %08x", n, r);
    RETURN_STD(r, 1);
}
static void wgl_fail1(CPU* c) { RETURN_STD(0, 1); }
static void wgl_fail2(CPU* c) { RETURN_STD(0, 2); }
static void wgl_fail3(CPU* c) { RETURN_STD(0, 3); }
static void wgl_fail4(CPU* c) { RETURN_STD(0, 4); }
static void wgl_fail5(CPU* c) { RETURN_STD(0, 5); }
static void wgl_fail6(CPU* c) { RETURN_STD(0, 6); }
static void wgl_fail8(CPU* c) { RETURN_STD(0, 8); }

#define W(n) {"opengl32.dll", #n, n}
const HleExport hle_opengl32[] = {
    W(wglCreateContext), W(wglDeleteContext), W(wglMakeCurrent), W(wglGetCurrentContext),
    W(wglGetCurrentDC), W(wglShareLists), W(wglSwapBuffers), W(wglSwapLayerBuffers),
    W(wglChoosePixelFormat), W(wglSetPixelFormat), W(wglGetPixelFormat), W(wglDescribePixelFormat),
    W(wglGetProcAddress), W(wglSwapIntervalEXT),
    {"opengl32.dll", "wglCopyContext", wgl_fail3},
    {"opengl32.dll", "wglCreateLayerContext", wgl_fail2},
    {"opengl32.dll", "wglDescribeLayerPlane", wgl_fail5},
    {"opengl32.dll", "wglGetLayerPaletteEntries", wgl_fail5},
    {"opengl32.dll", "wglRealizeLayerPalette", wgl_fail3},
    {"opengl32.dll", "wglSetLayerPaletteEntries", wgl_fail5},
    {"opengl32.dll", "wglUseFontBitmapsA", wgl_fail4},
    {"opengl32.dll", "wglUseFontBitmapsW", wgl_fail4},
    {"opengl32.dll", "wglUseFontOutlinesA", wgl_fail8},
    {"opengl32.dll", "wglGetDefaultProcAddress", wgl_fail1},
    {"opengl32.dll", "wglGetExtensionsStringARB", wgl_fail1},
    {"opengl32.dll", "wglUseFontOutlinesW", wgl_fail8},
    {"opengl32.dll", "wglSwapMultipleBuffers", wgl_fail2},
    {"opengl32.dll", "glDebugEntry", wgl_fail6},
    {0},
};

/* ---------------------------------------------------------------- d3d8: not provided */
static void Direct3DCreate8(CPU* c) {
    rt_log("Direct3DCreate8: Direct3D is not available, use the OpenGL renderer");
    RETURN_STD(0, 1);
}
const HleExport hle_d3d8[] = {
    {"d3d8.dll", "Direct3DCreate8", Direct3DCreate8},
    {0},
};
const HleExport hle_misc[] = {{0}};
