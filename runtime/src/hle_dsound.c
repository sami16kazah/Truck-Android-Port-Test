/* dsound.dll: DirectSound 8 COM objects with a small software mixer. */
#include "platform.h"
#include "rt.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define DS_OK 0
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_NOINTERFACE 0x80004002u

typedef struct Buf {
    bool primary, alive, playing, looping;
    uint32_t data, size;        /* guest memory */
    uint32_t rate, ch, bits, align;
    double pos;                  /* in frames */
    uint32_t freq;               /* 0 = native */
    int32_t vol, pan;
    float gl, gr;
    uint32_t obj, obj3d, objlis, objntf;   /* COM objects, sub-interfaces cached per buffer */
    int refs;
    int nnotify;
    uint32_t notify_off[16], notify_ev[16];
} Buf;

uint32_t k32_set_event(uint32_t handle);

#define MAX_BUF 256
static Buf g_buf[MAX_BUF];
static uint32_t g_ds_vtbl, g_buf_vtbl, g_3db_vtbl, g_lis_vtbl, g_ntf_vtbl;

/* released objects resolve to a harmless dummy instead of NULL */
static Buf g_dead;
static Buf* buf_of(uint32_t obj) {
    Buf* b = com_host(obj);
    return b ? b : &g_dead;
}

static void update_gain(Buf* b) {
    float v = b->vol <= -10000 ? 0.f : powf(10.f, (float)b->vol / 2000.f);
    float l = 1.f, r = 1.f;
    if (b->pan < 0) r = powf(10.f, (float)b->pan / 2000.f);
    else if (b->pan > 0) l = powf(10.f, (float)-b->pan / 2000.f);
    b->gl = v * l;
    b->gr = v * r;
}

/* signal events whose offsets lie in (from, to] of a buffer that wraps at size */
static void fire_notify(Buf* b, uint32_t from, uint32_t to, bool wrapped) {
    for (int k = 0; k < b->nnotify; k++) {
        uint32_t o = b->notify_off[k];
        if (o == 0xFFFFFFFFu) continue;
        bool hit = wrapped ? (o > from || o <= to) : (o > from && o <= to);
        if (hit) k32_set_event(b->notify_ev[k]);
    }
}
static void notify_stop(Buf* b) {
    for (int k = 0; k < b->nnotify; k++)
        if (b->notify_off[k] == 0xFFFFFFFFu) k32_set_event(b->notify_ev[k]);
}

static void mix(int16_t* out, int frames) {
    static float acc[8192];
    int orate = plat_audio_rate();
    if (frames > 4096) frames = 4096;
    memset(acc, 0, sizeof(float) * 2 * (size_t)frames);
    for (int i = 0; i < MAX_BUF; i++) {
        Buf* b = &g_buf[i];
        if (!b->alive || !b->playing || b->primary || !b->data || !b->size || !b->align) continue;
        uint32_t nfr = b->size / b->align;
        double step = (double)(b->freq ? b->freq : b->rate) / orate;
        const uint8_t* src = G(b->data);
        double pos = b->pos;
        uint32_t start_byte = (uint32_t)pos * b->align;
        bool wrapped = false, ended = false;
        for (int f = 0; f < frames; f++) {
            uint32_t ip = (uint32_t)pos;
            if (ip >= nfr) {
                if (b->looping) { pos -= nfr; ip = (uint32_t)pos; if (ip >= nfr) { pos = 0; ip = 0; } wrapped = true; }
                else { b->playing = false; pos = 0; ended = true; break; }
            }
            float l, r;
            const uint8_t* s = src + (size_t)ip * b->align;
            if (b->bits == 16) {
                int16_t a, bb;
                memcpy(&a, s, 2);
                if (b->ch == 2) memcpy(&bb, s + 2, 2); else bb = a;
                l = a; r = bb;
            } else {
                l = ((int)s[0] - 128) * 256.f;
                r = b->ch == 2 ? ((int)s[1] - 128) * 256.f : l;
            }
            acc[2 * f] += l * b->gl;
            acc[2 * f + 1] += r * b->gr;
            pos += step;
        }
        if (g_trace_hle > 2 && (i == 0 || i == 1)) {
            static int dbg[2];
            if (++dbg[i] % 100 == 0)
                rt_log("mixdbg thr=%lx buf%d step=%f before=%.0f after=%.0f nfr=%u looping=%d ended=%d", (unsigned long)pthread_self(), i, step, b->pos, pos, nfr, b->looping, ended);
        }
        b->pos = pos;
        if (b->nnotify) {
            uint32_t end_byte = ((uint32_t)pos % (nfr ? nfr : 1)) * b->align;
            fire_notify(b, start_byte, end_byte, wrapped || end_byte < start_byte);
            if (ended) notify_stop(b);
        }
    }
    for (int k = 0; k < 2 * frames; k++) {
        float v = acc[k];
        out[k] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int)v);
    }
    if (g_trace_hle > 1) {
        static int calls;
        if (++calls % 200 == 0) {
            char b[512]; int o = 0; b[0] = 0;
            for (int i = 0; i < MAX_BUF && o < 400; i++)
                if (g_buf[i].alive && g_buf[i].playing && !g_buf[i].primary)
                    o += snprintf(b + o, sizeof b - o, " [%d v=%d f=%u pos=%.0f/%u d=%08x a=%u r=%u]", i, g_buf[i].vol, g_buf[i].freq,
                                  g_buf[i].pos, g_buf[i].align ? g_buf[i].size / g_buf[i].align : 0, g_buf[i].data, g_buf[i].align, g_buf[i].rate);
            rt_log("mixer t=%.1f frames=%d thr=%lx g_buf=%p playing:%s", plat_time_s(), frames, (unsigned long)pthread_self(), (void*)g_buf, b);
        }
    }
    /* debug: RT_WAV=1 dumps the mix as raw s16 stereo to port/audio.raw */
    static FILE* dump;
    static int checked;
    if (!checked) {
        checked = 1;
        if (getenv("RT_WAV")) {
            char p[1200];
            snprintf(p, sizeof p, "%s/audio.raw", g_save_dir);
            dump = fopen(p, "wb");
        }
    }
    if (dump) fwrite(out, 4, (size_t)frames, dump);
}

/* ---------------------------------------------------------------- common */
static void any_AddRef(CPU* c) { RETURN_STD(1, 1); }
static void ok1(CPU* c) { RETURN_STD(DS_OK, 1); }
static void ok2(CPU* c) { RETURN_STD(DS_OK, 2); }
static void ok3(CPU* c) { RETURN_STD(DS_OK, 3); }
static void ok4(CPU* c) { RETURN_STD(DS_OK, 4); }
static void ok5(CPU* c) { RETURN_STD(DS_OK, 5); }

/* ---------------------------------------------------------------- 3D/listener/notify stubs */
static void s3_QueryInterface(CPU* c) { gw32(ARG(2), ARG(0)); RETURN_STD(DS_OK, 3); }
static void s3_ok_get(CPU* c) { RETURN_STD(DS_OK, 2); }
static void s3_SetPosition(CPU* c) { RETURN_STD(DS_OK, 5); }   /* this, x, y, z, apply */
static void s3_SetOrientation(CPU* c) { RETURN_STD(DS_OK, 8); }
static void s3_SetConeAngles(CPU* c) { RETURN_STD(DS_OK, 4); }
static void s3_GetConeAngles(CPU* c) { RETURN_STD(DS_OK, 3); }
static void s3_GetOrientation(CPU* c) { RETURN_STD(DS_OK, 3); }

/* ---------------------------------------------------------------- notify */
static void n_SetNotificationPositions(CPU* c) {
    Buf* b = com_host(ARG(0));
    if (b && !b->alive) b = NULL;
    uint32_t n = ARG(1), arr = ARG(2);
    if (!b) RETURN_STD(DSERR_INVALIDPARAM, 3);
    plat_audio_lock();
    b->nnotify = 0;
    for (uint32_t i = 0; i < n && i < 16; i++) {
        b->notify_off[i] = gr32(arr + 8 * i);
        b->notify_ev[i] = gr32(arr + 8 * i + 4);
        b->nnotify++;
    }
    plat_audio_unlock();
    if (g_trace_hle > 1) rt_log("SetNotificationPositions(buf=%d, %u)", (int)(b - g_buf), n);
    RETURN_STD(DS_OK, 3);
}

/* ---------------------------------------------------------------- buffer */
static void b_QueryInterface(CPU* c) {
    uint32_t iid = gr32(ARG(1));
    Buf* b = buf_of(ARG(0));
    if (g_trace_hle > 1) rt_log("Buffer::QueryInterface(%08x-...) primary=%d", iid, b->primary);
    if (b == &g_dead) { gw32(ARG(2), 0); RETURN_STD(DSERR_NOINTERFACE, 3); }
    uint32_t obj;
    if (iid == 0x279AFA86u) {
        if (!g_3db_vtbl) {
            HleFn m[21] = {s3_QueryInterface, any_AddRef, any_AddRef, s3_ok_get, s3_GetConeAngles, s3_ok_get,
                           s3_ok_get, s3_ok_get, s3_ok_get, s3_ok_get, s3_ok_get, s3_ok_get, ok3,
                           s3_SetConeAngles, s3_SetPosition, ok3, ok3, ok3, ok3, s3_SetPosition, s3_SetPosition};
            g_3db_vtbl = com_make_vtbl(m, 21, "IDirectSound3DBuffer");
        }
        if (!b->obj3d) b->obj3d = com_new(g_3db_vtbl, 0, b);
        obj = b->obj3d;
    } else if (iid == 0x279AFA84u) {
        if (!g_lis_vtbl) {
            HleFn m[18] = {s3_QueryInterface, any_AddRef, any_AddRef, s3_ok_get, s3_ok_get, s3_ok_get,
                           s3_GetOrientation, s3_ok_get, s3_ok_get, s3_ok_get, ok3, ok3, ok3,
                           s3_SetOrientation, s3_SetPosition, ok3, s3_SetPosition, ok1};
            g_lis_vtbl = com_make_vtbl(m, 18, "IDirectSound3DListener");
        }
        if (!b->objlis) b->objlis = com_new(g_lis_vtbl, 0, b);
        obj = b->objlis;
    } else if (iid == 0xB0210783u) {
        if (!g_ntf_vtbl) {
            HleFn m[4] = {s3_QueryInterface, any_AddRef, any_AddRef, n_SetNotificationPositions};
            g_ntf_vtbl = com_make_vtbl(m, 4, "IDirectSoundNotify");
        }
        if (!b->objntf) b->objntf = com_new(g_ntf_vtbl, 0, b);
        obj = b->objntf;
    } else {
        obj = ARG(0);
        b->refs++;
    }
    gw32(ARG(2), obj);
    RETURN_STD(DS_OK, 3);
}
static void b_AddRef(CPU* c) {
    Buf* b = buf_of(ARG(0));
    RETURN_STD(b ? ++b->refs : 1, 1);
}
static void b_Release(CPU* c) {
    Buf* b = buf_of(ARG(0));
    if (b == &g_dead) RETURN_STD(0, 1);
    if (--b->refs > 0) RETURN_STD(b->refs, 1);
    plat_audio_lock();
    b->alive = false;
    b->playing = false;
    plat_audio_unlock();
    if (b->data && !b->primary) gfree(b->data);
    b->data = 0;
    com_free(b->obj);
    com_free(b->obj3d);
    com_free(b->objlis);
    com_free(b->objntf);
    b->obj = b->obj3d = b->objlis = b->objntf = 0;
    RETURN_STD(0, 1);
}
static void b_GetCaps(CPU* c) {
    Buf* b = buf_of(ARG(0));
    uint32_t p = ARG(1);
    gw32(p + 4, b->primary ? 1u : 0xE0u | 8u);
    gw32(p + 8, b->size);
    gw32(p + 12, 0); gw32(p + 16, 0);
    RETURN_STD(DS_OK, 2);
}
static void b_GetCurrentPosition(CPU* c) {
    Buf* b = buf_of(ARG(0));
    uint32_t play = b->align ? ((uint32_t)b->pos * b->align) % (b->size ? b->size : 1) : 0;
    uint32_t write = b->size ? (play + (b->rate * b->align) / 50) % b->size : 0;  /* 20 ms ahead */
    if (ARG(1)) gw32(ARG(1), play);
    if (ARG(2)) gw32(ARG(2), write);
    RETURN_STD(DS_OK, 3);
}
static void b_GetFormat(CPU* c) {
    Buf* b = buf_of(ARG(0));
    uint32_t p = ARG(1);
    if (p) {
        gw16(p, 1); gw16(p + 2, (uint16_t)b->ch); gw32(p + 4, b->rate);
        gw32(p + 8, b->rate * b->align); gw16(p + 12, (uint16_t)b->align); gw16(p + 14, (uint16_t)b->bits);
        if (ARG(2) >= 18) gw16(p + 16, 0);
    }
    if (ARG(3)) gw32(ARG(3), 18);
    RETURN_STD(DS_OK, 4);
}
static void b_GetVolume(CPU* c) { gw32(ARG(1), (uint32_t)buf_of(ARG(0))->vol); RETURN_STD(DS_OK, 2); }
static void b_GetPan(CPU* c) { gw32(ARG(1), (uint32_t)buf_of(ARG(0))->pan); RETURN_STD(DS_OK, 2); }
static void b_GetFrequency(CPU* c) {
    Buf* b = buf_of(ARG(0));
    gw32(ARG(1), b->freq ? b->freq : b->rate);
    RETURN_STD(DS_OK, 2);
}
static void b_GetStatus(CPU* c) {
    Buf* b = buf_of(ARG(0));
    if (g_trace_hle > 1) rt_log("t=%.2f GetStatus(buf=%d) -> %d", plat_time_s(), (int)(b - g_buf), b->playing);
    gw32(ARG(1), b->playing ? (1u | (b->looping ? 4u : 0)) : 0);
    RETURN_STD(DS_OK, 2);
}
static void b_Lock(CPU* c) {
    Buf* b = buf_of(ARG(0));
    uint32_t off = ARG(1), n = ARG(2), flags = ARG(7);
    if (b->primary || !b->size) RETURN_STD(DSERR_INVALIDPARAM, 8);
    if (flags & 2) { off = 0; n = b->size; }               /* DSBLOCK_ENTIREBUFFER */
    if (flags & 1) {                                        /* DSBLOCK_FROMWRITECURSOR */
        uint32_t play = b->align ? ((uint32_t)b->pos * b->align) % b->size : 0;
        off = (play + (b->rate * b->align) / 50) % b->size;
    }
    off %= b->size;
    if (n > b->size) n = b->size;
    uint32_t n1 = n, n2 = 0;
    if (off + n > b->size) { n1 = b->size - off; n2 = n - n1; }
    gw32(ARG(3), b->data + off);
    gw32(ARG(4), n1);
    if (ARG(5)) gw32(ARG(5), n2 ? b->data : 0);
    if (ARG(6)) gw32(ARG(6), n2);
    RETURN_STD(DS_OK, 8);
}
static void b_Unlock(CPU* c) { RETURN_STD(DS_OK, 5); }
static void b_Play(CPU* c) {
    if (g_trace_hle > 1) rt_log("t=%.2f Play(buf=%d flags=%x)", plat_time_s(), (int)(buf_of(ARG(0)) - g_buf), ARG(3));
    Buf* b = buf_of(ARG(0));
    plat_audio_lock();
    b->playing = true;
    b->looping = (ARG(3) & 1) != 0;
    plat_audio_unlock();
    RETURN_STD(DS_OK, 4);
}
static void b_Stop_notify(Buf* b) { if (b->nnotify) notify_stop(b); }
static void b_Stop(CPU* c) {
    if (g_trace_hle > 1) rt_log("t=%.2f Stop(buf=%d)", plat_time_s(), (int)(buf_of(ARG(0)) - g_buf));
    Buf* b = buf_of(ARG(0));
    plat_audio_lock();
    bool was = b->playing;
    b->playing = false;
    if (was) b_Stop_notify(b);
    plat_audio_unlock();
    RETURN_STD(DS_OK, 1);
}
static void b_SetCurrentPosition(CPU* c) {
    Buf* b = buf_of(ARG(0));
    plat_audio_lock();
    if (b->align) b->pos = (double)(ARG(1) / b->align);
    plat_audio_unlock();
    RETURN_STD(DS_OK, 2);
}
static void read_format(Buf* b, uint32_t wfx) {
    if (!wfx) { b->rate = 22050; b->ch = 2; b->bits = 16; b->align = 4; return; }
    b->ch = gr16(wfx + 2);
    b->rate = gr32(wfx + 4);
    b->align = gr16(wfx + 12);
    b->bits = gr16(wfx + 14);
    if (!b->align) b->align = b->ch * b->bits / 8;
}
static void b_SetFormat(CPU* c) {
    Buf* b = buf_of(ARG(0));
    read_format(b, ARG(1));
    RETURN_STD(DS_OK, 2);
}
static void b_SetVolume(CPU* c) {
    if (g_trace_hle > 1) rt_log("t=%.2f SetVolume(buf=%d %d)", plat_time_s(), (int)(buf_of(ARG(0)) - g_buf), (int)ARG(1));
    Buf* b = buf_of(ARG(0));
    b->vol = (int32_t)ARG(1);
    update_gain(b);
    RETURN_STD(DS_OK, 2);
}
static void b_SetPan(CPU* c) {
    if (g_trace_hle > 1) rt_log("SetPan(buf=%d %d)", (int)(buf_of(ARG(0)) - g_buf), (int)ARG(1));
    Buf* b = buf_of(ARG(0));
    b->pan = (int32_t)ARG(1);
    update_gain(b);
    RETURN_STD(DS_OK, 2);
}
static void b_SetFrequency(CPU* c) {
    if (g_trace_hle > 1) rt_log("t=%.2f SetFrequency(buf=%d %u)", plat_time_s(), (int)(buf_of(ARG(0)) - g_buf), ARG(1));
    buf_of(ARG(0))->freq = ARG(1);
    RETURN_STD(DS_OK, 2);
}
static void b_Restore(CPU* c) { RETURN_STD(DS_OK, 1); }
static void b_Initialize(CPU* c) { RETURN_STD(DS_OK, 3); }
static void b_SetFX(CPU* c) { RETURN_STD(DS_OK, 4); }
static void b_AcquireResources(CPU* c) { RETURN_STD(DS_OK, 4); }
static void b_GetObjectInPath(CPU* c) { RETURN_STD(DSERR_NOINTERFACE, 5); }

static Buf* new_buf(void) {
    for (int i = 0; i < MAX_BUF; i++)
        if (!g_buf[i].alive) {
            memset(&g_buf[i], 0, sizeof g_buf[i]);
            g_buf[i].alive = true;
            g_buf[i].refs = 1;
            g_buf[i].gl = g_buf[i].gr = 1.f;
            return &g_buf[i];
        }
    static int warned;
    if (!warned++) rt_log("DirectSound: all %d buffers in use", MAX_BUF);
    return NULL;
}
static uint32_t buf_object(Buf* b) {
    if (!g_buf_vtbl) {
        HleFn m[24] = {b_QueryInterface, b_AddRef, b_Release, b_GetCaps, b_GetCurrentPosition, b_GetFormat,
                       b_GetVolume, b_GetPan, b_GetFrequency, b_GetStatus, b_Initialize, b_Lock, b_Play,
                       b_SetCurrentPosition, b_SetFormat, b_SetVolume, b_SetPan, b_SetFrequency, b_Stop,
                       b_Unlock, b_Restore, b_SetFX, b_AcquireResources, b_GetObjectInPath};
        g_buf_vtbl = com_make_vtbl(m, 24, "IDirectSoundBuffer8");
    }
    b->obj = com_new(g_buf_vtbl, 0, b);
    return b->obj;
}

/* ---------------------------------------------------------------- IDirectSound8 */
static void ds_QueryInterface(CPU* c) {
    if (g_trace_hle > 1) rt_log("IDirectSound8::QueryInterface(%08x-...)", gr32(ARG(1)));
    gw32(ARG(2), ARG(0));
    RETURN_STD(DS_OK, 3);
}
static void ds_CreateSoundBuffer(CPU* c) {
    uint32_t desc = ARG(1), out = ARG(2);
    uint32_t flags = gr32(desc + 4), bytes = gr32(desc + 8), wfx = gr32(desc + 16);
    plat_audio_lock();
    Buf* b = new_buf();
    plat_audio_unlock();
    if (!b) RETURN_STD(DSERR_INVALIDPARAM, 4);
    b->primary = flags & 1;
    read_format(b, b->primary ? 0 : wfx);
    if (!b->primary) {
        b->size = bytes;
        b->data = gcalloc(1, bytes ? bytes : 4);
    }
    update_gain(b);
    gw32(out, buf_object(b));
    if (g_trace_hle) rt_log("CreateSoundBuffer %s %u bytes %u Hz %u ch %u bit", b->primary ? "primary" : "secondary", bytes, b->rate, b->ch, b->bits);
    RETURN_STD(DS_OK, 4);
}
static void ds_GetCaps(CPU* c) {
    uint32_t p = ARG(1);
    uint32_t sz = gr32(p);
    memset(G(p + 4), 0, sz > 4 ? sz - 4 : 0);
    gw32(p + 4, 0x0F00 | 0x400);   /* secondary 8/16 bit mono/stereo, emulated */
    gw32(p + 8, 8000); gw32(p + 12, 48000);
    RETURN_STD(DS_OK, 2);
}
static void ds_DuplicateSoundBuffer(CPU* c) {
    Buf* o = buf_of(ARG(1));
    if (o == &g_dead) RETURN_STD(DSERR_INVALIDPARAM, 3);
    plat_audio_lock();
    Buf* b = new_buf();
    plat_audio_unlock();
    if (!b || !o) RETURN_STD(DSERR_INVALIDPARAM, 3);
    uint32_t keep = 0;
    (void)keep;
    *b = *o;
    b->obj3d = b->objlis = b->objntf = 0;
    b->alive = true;
    b->playing = false;
    b->pos = 0;
    b->refs = 1;
    b->nnotify = 0;
    /* the duplicate shares the sample memory: give it its own copy so Release is simple */
    b->data = gmalloc(o->size ? o->size : 4);
    memcpy(G(b->data), G(o->data), o->size);
    gw32(ARG(2), buf_object(b));
    RETURN_STD(DS_OK, 3);
}
static void ds_GetSpeakerConfig(CPU* c) { gw32(ARG(1), 2); RETURN_STD(DS_OK, 2); }
static void ds_VerifyCertification(CPU* c) { gw32(ARG(1), 0); RETURN_STD(DS_OK, 2); }

static void DirectSoundCreate8(CPU* c) {
    if (!g_ds_vtbl) {
        HleFn m[12] = {ds_QueryInterface, any_AddRef, any_AddRef, ds_CreateSoundBuffer, ds_GetCaps,
                       ds_DuplicateSoundBuffer, ok3 /*SetCooperativeLevel*/, ok1 /*Compact*/,
                       ds_GetSpeakerConfig, ok2 /*SetSpeakerConfig*/, ok2 /*Initialize*/, ds_VerifyCertification};
        g_ds_vtbl = com_make_vtbl(m, 12, "IDirectSound8");
    }
    if (!plat_audio_open(44100, mix)) RETURN_STD(0x88780078u, 3);   /* DSERR_NODRIVER */
    gw32(ARG(1), com_new(g_ds_vtbl, 0, NULL));
    RETURN_STD(DS_OK, 3);
}
static void DirectSoundEnumerateA(CPU* c) {
    uint32_t cb = ARG(0), ctx = ARG(1);
    static uint32_t desc, mod;
    if (!desc) { desc = mem_low_strdup("Primary Sound Driver"); mod = mem_low_strdup(""); }
    guest_call(c, cb, 4, 0u, desc, mod, ctx);
    RETURN_STD(DS_OK, 2);
}

const HleExport hle_dsound[] = {
    {"dsound.dll", "DirectSoundCreate8", DirectSoundCreate8},
    {"dsound.dll", "DirectSoundCreate", DirectSoundCreate8},
    {"dsound.dll", "DirectSoundEnumerateA", DirectSoundEnumerateA},
    {0},
};
