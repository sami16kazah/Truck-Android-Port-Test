/* dinput8.dll: keyboard + mouse COM devices backed by the platform input state */
#include "platform.h"
#include "rt.h"
#include <stdlib.h>
#include <string.h>

#define DI_OK 0
#define DIERR_UNSUPPORTED 0x80004001u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_NOTFOUND 0x80070002u

enum { DEV_KBD = 1, DEV_MOUSE = 2 };
typedef struct { int kind; uint32_t datasize; } DiDev;

static const uint8_t GUID_KBD[16] = {0x61,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
static const uint8_t GUID_MOUSE[16] = {0x60,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};

static uint32_t g_dev_vtbl, g_di_vtbl;

static void fill_instance(uint32_t p, int kind) {
    memset(G(p), 0, 580);
    gw32(p, 580);
    memcpy(G(p + 4), kind == DEV_KBD ? GUID_KBD : GUID_MOUSE, 16);
    memcpy(G(p + 20), kind == DEV_KBD ? GUID_KBD : GUID_MOUSE, 16);
    gw32(p + 36, kind == DEV_KBD ? 0x413u : 0x112u);
    snprintf((char*)G(p + 40), 260, kind == DEV_KBD ? "Keyboard" : "Mouse");
    snprintf((char*)G(p + 300), 260, kind == DEV_KBD ? "Keyboard" : "Mouse");
}

/* ---------------------------------------------------------------- device */
static DiDev* dev(CPU* c) { return com_host(ARG(0)); }

static void d_QueryInterface(CPU* c) { gw32(ARG(2), ARG(0)); RETURN_STD(DI_OK, 3); }
static void d_AddRef(CPU* c) { RETURN_STD(1, 1); }
static void d_Release(CPU* c) { RETURN_STD(0, 1); }
static void d_GetCapabilities(CPU* c) {
    DiDev* d = dev(c);
    uint32_t p = ARG(1);
    memset(G(p + 4), 0, 40);
    gw32(p + 4, 1);   /* DIDC_ATTACHED */
    gw32(p + 8, d->kind == DEV_KBD ? 0x413u : 0x112u);
    gw32(p + 12, d->kind == DEV_KBD ? 0 : 3);
    gw32(p + 16, d->kind == DEV_KBD ? 128 : 3);
    RETURN_STD(DI_OK, 2);
}
static void d_EnumObjects(CPU* c) { RETURN_STD(DI_OK, 4); }
static void d_GetProperty(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 3); }
static void d_SetProperty(CPU* c) { RETURN_STD(DI_OK, 3); }
static void d_Acquire(CPU* c) { RETURN_STD(DI_OK, 1); }
static void d_Unacquire(CPU* c) { RETURN_STD(DI_OK, 1); }
static void d_GetDeviceState(CPU* c) {
    DiDev* d = dev(c);
    uint32_t n = ARG(1), p = ARG(2);
    if (g_trace_hle > 1) rt_log("GetDeviceState(%s, %u)", d->kind == DEV_KBD ? "kbd" : "mouse", n);
    plat_pump_events();
    memset(G(p), 0, n);
    if (d->kind == DEV_KBD) {
        memcpy(G(p), (const void*)g_dikeys, n < 256 ? n : 256);
    } else {
        int dx, dy, dz;
        plat_mouse_take_delta(&dx, &dy, &dz);
        uint8_t b = plat_mouse_buttons();
        if (n >= 16) {
            gw32(p, (uint32_t)dx); gw32(p + 4, (uint32_t)dy); gw32(p + 8, (uint32_t)dz);
            gw8(p + 12, b & 1 ? 0x80 : 0); gw8(p + 13, b & 2 ? 0x80 : 0); gw8(p + 14, b & 4 ? 0x80 : 0);
        }
    }
    RETURN_STD(DI_OK, 3);
}
static void d_GetDeviceData(CPU* c) {
    DiDev* d = dev(c);
    uint32_t objsz = ARG(1), out = ARG(2), pn = ARG(3), flags = ARG(4);
    if (g_trace_hle > 1) rt_log("GetDeviceData(%s, %u, n=%u, flags %x)", d->kind == DEV_KBD ? "kbd" : "mouse", objsz, gr32(pn), flags);
    uint32_t max = gr32(pn);
    DiEvent ev[256];
    if (max > 256) max = 256;
    bool remove = !(flags & 1);
    int n;
    if (!out) {
        /* NULL buffer + INFINITE count = flush */
        n = d->kind == DEV_KBD ? plat_key_events(ev, 256, remove) : plat_mouse_events(ev, 256, remove);
        gw32(pn, (uint32_t)n);
        RETURN_STD(DI_OK, 5);
    }
    n = d->kind == DEV_KBD ? plat_key_events(ev, (int)max, remove) : plat_mouse_events(ev, (int)max, remove);
    for (int i = 0; i < n; i++) {
        uint32_t e = out + (uint32_t)i * objsz;
        memset(G(e), 0, objsz);
        gw32(e, ev[i].ofs); gw32(e + 4, ev[i].data); gw32(e + 8, ev[i].time); gw32(e + 12, ev[i].seq);
    }
    gw32(pn, (uint32_t)n);
    RETURN_STD(DI_OK, 5);
}
static void d_SetDataFormat(CPU* c) {
    DiDev* d = dev(c);
    d->datasize = gr32(ARG(1) + 12);
    RETURN_STD(DI_OK, 2);
}
static void d_SetEventNotification(CPU* c) { RETURN_STD(DI_OK, 2); }
static void d_SetCooperativeLevel(CPU* c) { RETURN_STD(DI_OK, 3); }
static void d_GetObjectInfo(CPU* c) { RETURN_STD(DIERR_NOTFOUND, 4); }
static void d_GetDeviceInfo(CPU* c) { fill_instance(ARG(1), dev(c)->kind); RETURN_STD(DI_OK, 2); }
static void d_Unsupported2(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 2); }
static void d_Unsupported3(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 3); }
static void d_Unsupported4(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 4); }
static void d_Unsupported5(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 5); }
static void d_Poll(CPU* c) { plat_pump_events(); RETURN_STD(DI_OK, 1); }

static const HleFn dev_methods[32] = {
    d_QueryInterface, d_AddRef, d_Release, d_GetCapabilities, d_EnumObjects, d_GetProperty,
    d_SetProperty, d_Acquire, d_Unacquire, d_GetDeviceState, d_GetDeviceData, d_SetDataFormat,
    d_SetEventNotification, d_SetCooperativeLevel, d_GetObjectInfo, d_GetDeviceInfo,
    d_Unsupported3 /*RunControlPanel*/, d_Unsupported4 /*Initialize*/, d_Unsupported5 /*CreateEffect*/,
    d_Unsupported5 /*EnumEffects*/, d_Unsupported3 /*GetEffectInfo*/, d_Unsupported2 /*GetFFState*/,
    d_Unsupported2 /*SendFFCommand*/, d_Unsupported4 /*EnumCreatedEffects*/, d_Unsupported2 /*Escape*/,
    d_Poll, d_Unsupported5 /*SendDeviceData*/, d_Unsupported5 /*EnumEffectsInFile*/,
    d_Unsupported5 /*WriteEffectToFile*/, d_Unsupported4 /*BuildActionMap*/,
    d_Unsupported4 /*SetActionMap*/, d_Unsupported2 /*GetImageInfo*/,
};

/* ---------------------------------------------------------------- IDirectInput8 */
static void i_QueryInterface(CPU* c) { gw32(ARG(2), ARG(0)); RETURN_STD(DI_OK, 3); }
static void i_CreateDevice(CPU* c) {
    const uint8_t* g = G(ARG(1));
    int kind = !memcmp(g, GUID_KBD, 16) ? DEV_KBD : !memcmp(g, GUID_MOUSE, 16) ? DEV_MOUSE : 0;
    if (!kind) { gw32(ARG(2), 0); RETURN_STD(DIERR_DEVICENOTREG, 4); }
    DiDev* d = calloc(1, sizeof *d);
    d->kind = kind;
    if (!g_dev_vtbl) g_dev_vtbl = com_make_vtbl(dev_methods, 32, "IDirectInputDevice8");
    gw32(ARG(2), com_new(g_dev_vtbl, 0, d));
    rt_log("DirectInput: created %s", kind == DEV_KBD ? "keyboard" : "mouse");
    RETURN_STD(DI_OK, 4);
}
static void i_EnumDevices(CPU* c) {
    uint32_t type = ARG(1), cb = ARG(2), ref = ARG(3);
    uint32_t inst = gcalloc(1, 580);
    bool kbd = type == 0 || type == 1 || type == 3 || type == 0x13;
    bool mouse = type == 0 || type == 1 || type == 2 || type == 0x12;
    if (kbd) {
        fill_instance(inst, DEV_KBD);
        if (!guest_call(c, cb, 2, inst, ref)) mouse = false;
    }
    if (mouse) {
        fill_instance(inst, DEV_MOUSE);
        guest_call(c, cb, 2, inst, ref);
    }
    gfree(inst);
    RETURN_STD(DI_OK, 5);
}
static void i_GetDeviceStatus(CPU* c) { RETURN_STD(DI_OK, 2); }
static void i_Unsupported3(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 3); }
static void i_Unsupported4(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 4); }
static void i_Unsupported6(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 6); }
static void i_Unsupported5(CPU* c) { RETURN_STD(DIERR_UNSUPPORTED, 5); }

static const HleFn di_methods[11] = {
    i_QueryInterface, d_AddRef, d_Release, i_CreateDevice, i_EnumDevices, i_GetDeviceStatus,
    i_Unsupported3 /*RunControlPanel*/, i_Unsupported3 /*Initialize*/, i_Unsupported4 /*FindDevice*/,
    i_Unsupported6 /*EnumDevicesBySemantics*/, i_Unsupported5 /*ConfigureDevices*/,
};

static void DirectInput8Create(CPU* c) {
    if (!g_di_vtbl) g_di_vtbl = com_make_vtbl(di_methods, 11, "IDirectInput8");
    gw32(ARG(3), com_new(g_di_vtbl, 0, NULL));
    RETURN_STD(DI_OK, 5);
}

const HleExport hle_dinput8[] = {
    {"dinput8.dll", "DirectInput8Create", DirectInput8Create},
    {0},
};
