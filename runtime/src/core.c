/* Dispatcher, host->guest calls, traps, threads, handles. */
#include "rt.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

int g_trace_hle;
static FILE* g_logf;
static pthread_mutex_t g_loglock = PTHREAD_MUTEX_INITIALIZER;

static void vlog(const char* pfx, const char* fmt, va_list ap) {
    char buf[2048];
    vsnprintf(buf, sizeof buf, fmt, ap);
    pthread_mutex_lock(&g_loglock);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "truckport", "%s%s", pfx, buf);
#else
    fprintf(stderr, "%s%s\n", pfx, buf);
#endif
    if (!g_logf && g_save_dir[0]) {
        char p[1200], prev[1300];
        snprintf(p, sizeof p, "%s/port.log", g_save_dir);
        snprintf(prev, sizeof prev, "%s/port.prev.log", g_save_dir);
        rename(p, prev);   /* keep the log of the previous run (e.g. one that crashed) */
        g_logf = fopen(p, "w");
    }
    if (g_logf) { fprintf(g_logf, "%s%s\n", pfx, buf); fflush(g_logf); }
    pthread_mutex_unlock(&g_loglock);
}

void rt_log_raw(const char* line) {
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_ERROR, "truckport", line);
#else
    fprintf(stderr, "%s\n", line);
#endif
    if (g_logf) {
        int fd = fileno(g_logf);
        if (write(fd, line, strlen(line)) < 0 || write(fd, "\n", 1) < 0) {}
    }
}

void rt_log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog("", fmt, ap); va_end(ap);
}

static void dump_cpu(CPU* c) {
    if (!c) return;
    rt_log("  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x",
           c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    /* crude backtrace: return addresses into known code on the stack */
    uint32_t sp = c->esp;
    /* never read past the top of the guest stack (TEB StackBase) */
    uint32_t top = c->fs_base ? gr32(c->fs_base + 4) : sp;
    int n = 0;
    for (int i = 0; i < 512 && n < 16; i++) {
        uint32_t a = sp + 4 * i;
        if (a < 0x10000 || a > 0xFFFFFF00u || a + 4 > top) break;
        uint32_t v = gr32(a);
        for (uint32_t m = 0; m < g_recomp_nmodules; m++) {
            const RecompModule* md = &g_recomp_modules[m];
            if (v > md->base && v < md->base + md->size) {
                rt_log("  [esp+%03x] %08x  %s", 4 * i, v, md->name);
                n++;
                break;
            }
        }
    }
}

void rt_fatal(const char* fmt, ...) {
    char msg[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    rt_log("FATAL: %s", msg);
    dump_cpu(cpu_current());
    plat_fatal_message(msg);
    plat_quit(1);
}

/* ---------------------------------------------------------------- dispatch table */
#define HBITS 16
#define HSIZE (1u << HBITS)
static uint32_t g_hkeys[HSIZE];
static RecompFn g_hvals[HSIZE];

#define MAX_THUNKS 8192
static HleFn g_thunks[MAX_THUNKS];
static const char* g_thunk_names[MAX_THUNKS];
static int g_nthunks;
static pthread_mutex_t g_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t hslot(uint32_t a) { return (a * 2654435761u) >> (32 - HBITS); }

void dispatch_init(void) {
    if (g_recomp_nfuncs > HSIZE / 2) rt_fatal("dispatch table too small");
    for (uint32_t i = 0; i < g_recomp_nfuncs; i++) {
        uint32_t a = g_recomp_funcs[i].addr, s = hslot(a);
        while (g_hkeys[s]) s = (s + 1) & (HSIZE - 1);
        g_hkeys[s] = a;
        g_hvals[s] = g_recomp_funcs[i].fn;
    }
}

RecompFn dispatch_lookup(uint32_t a) {
    if (a >= GUEST_THUNK_BASE && a < GUEST_THUNK_BASE + 16u * MAX_THUNKS) {
        uint32_t i = (a - GUEST_THUNK_BASE) >> 4;
        return (int)i < g_nthunks ? g_thunks[i] : NULL;
    }
    uint32_t s = hslot(a);
    while (g_hkeys[s]) {
        if (g_hkeys[s] == a) return g_hvals[s];
        s = (s + 1) & (HSIZE - 1);
    }
    return NULL;
}

uint32_t rt_thunk(HleFn fn, const char* name) {
    pthread_mutex_lock(&g_thunk_lock);
    for (int i = 0; i < g_nthunks; i++) {
        if (g_thunks[i] == fn && (fn != hle_unimplemented || (name && g_thunk_names[i] && !strcmp(name, g_thunk_names[i])))) {
            pthread_mutex_unlock(&g_thunk_lock);
            return GUEST_THUNK_BASE + 16u * (uint32_t)i;
        }
    }
    if (g_nthunks >= MAX_THUNKS) rt_fatal("out of thunks");
    int i = g_nthunks++;
    g_thunks[i] = fn;
    g_thunk_names[i] = name;
    pthread_mutex_unlock(&g_thunk_lock);
    return GUEST_THUNK_BASE + 16u * (uint32_t)i;
}

const char* rt_thunk_name(uint32_t a) {
    if (a >= GUEST_THUNK_BASE && a < GUEST_THUNK_BASE + 16u * MAX_THUNKS) {
        uint32_t i = (a - GUEST_THUNK_BASE) >> 4;
        if ((int)i < g_nthunks) return g_thunk_names[i] ? g_thunk_names[i] : "?";
    }
    return NULL;
}

const char* rt_func_name(uint32_t a) {
    static __thread char buf[96];
    const char* t = rt_thunk_name(a);
    if (t) return t;
    for (uint32_t m = 0; m < g_recomp_nmodules; m++) {
        const RecompModule* md = &g_recomp_modules[m];
        if (a >= md->base && a < md->base + md->size) {
            snprintf(buf, sizeof buf, "%s+%x", md->name, a - md->base);
            return buf;
        }
    }
    snprintf(buf, sizeof buf, "%08x", a);
    return buf;
}

void rt_icall(CPU* c, uint32_t target) {
    RecompFn f = dispatch_lookup(target);
    if (!f) {
        rt_fatal("call to unknown guest address %08x (%s) from return address %08x",
                 target, rt_func_name(target), gr32(c->esp));
    }
    if (f == hle_unimplemented)
        rt_fatal("unimplemented system function %s called (return address %08x)",
                 rt_thunk_name(target), gr32(c->esp));
    if (g_trace_hle && target >= GUEST_THUNK_BASE)
        rt_log("[hle] %s ret=%08x", rt_thunk_name(target), gr32(c->esp));
    f(c);
}

void rt_ijmp(CPU* c, uint32_t target) {
    RecompFn f = dispatch_lookup(target);
    if (!f) rt_fatal("jump to unknown guest address %08x (%s)", target, rt_func_name(target));
    if (f == hle_unimplemented)
        rt_fatal("unimplemented system function %s jumped to", rt_thunk_name(target));
    f(c);
}

void rt_ijmp_from(CPU* c, uint32_t target, uint32_t from) {
    RecompFn f = dispatch_lookup(target);
    if (!f) rt_fatal("indirect jump at %08x (%s) to unknown guest address %08x", from, rt_func_name(from), target);
    if (f == hle_unimplemented)
        rt_fatal("unimplemented system function %s jumped to", rt_thunk_name(target));
    f(c);
}

extern const HleFn g_hle_stub[];
void hle_missing(CPU* c, uint32_t idx) {
    const HleImport* im = &g_hle_imports[idx];
    if (im->name)
        rt_fatal("unimplemented import %s!%s (return address %08x)", im->dll, im->name, gr32(c->esp));
    rt_fatal("unimplemented import %s!#%d (return address %08x)", im->dll, im->ordinal, gr32(c->esp));
}

uint32_t guest_callv(CPU* c, uint32_t fn, int nargs, const uint32_t* args) {
    uint32_t sp = c->esp;
    for (int i = nargs - 1; i >= 0; i--) { c->esp -= 4; gw32(c->esp, args[i]); }
    c->esp -= 4;
    gw32(c->esp, GUEST_RET_MAGIC);
    rt_icall(c, fn);
    c->esp = sp;
    return c->eax;
}

uint32_t guest_call(CPU* c, uint32_t fn, int nargs, ...) {
    uint32_t a[16];
    va_list ap;
    va_start(ap, nargs);
    for (int i = 0; i < nargs && i < 16; i++) a[i] = va_arg(ap, uint32_t);
    va_end(ap);
    return guest_callv(c, fn, nargs, a);
}

/* ---------------------------------------------------------------- traps */
void rt_bad_code(CPU* c, uint32_t addr) {
    c->eax = c->eax;
    rt_fatal("execution reached untranslated/undecodable code at %08x (%s)", addr, rt_func_name(addr));
}
void rt_unimpl(CPU* c, uint32_t addr, const char* what) {
    (void)c;
    rt_fatal("untranslated instruction at %08x (%s): %s", addr, rt_func_name(addr), what);
}
void rt_noreturn(CPU* c, uint32_t addr) {
    (void)c;
    rt_fatal("noreturn call at %08x returned", addr);
}
void rt_trap(CPU* c, uint32_t addr) {
    (void)c;
    rt_fatal("trap instruction (int3/hlt) at %08x (%s)", addr, rt_func_name(addr));
}
void rt_div_error(CPU* c) {
    (void)c;
    rt_fatal("integer divide error");
}

/* Pentium III without MMX/SSE: the engine then picks its plain C++ paths. */
void rt_cpuid(uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx) {
    uint32_t leaf = *eax;
    if (leaf == 0) {
        *eax = 1;
        memcpy(ebx, "Genu", 4); memcpy(edx, "ineI", 4); memcpy(ecx, "ntel", 4);
    } else if (leaf == 1) {
        *eax = 0x683;                   /* family 6 model 8 */
        *ebx = 0; *ecx = 0;
        *edx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15);  /* FPU TSC CX8 CMOV */
    } else if (leaf == 0x80000000u) {
        *eax = 0x80000000u; *ebx = *ecx = *edx = 0;
    } else {
        *eax = *ebx = *ecx = *edx = 0;
    }
}

void rt_rdtsc(uint32_t* eax, uint32_t* edx) {
    /* pretend to be an 800 MHz CPU */
    uint64_t t = (uint64_t)(plat_time_s() * 800e6);
    *eax = (uint32_t)t; *edx = (uint32_t)(t >> 32);
}

double rt_f80_load(const uint8_t* p) {
    uint64_t mant; uint16_t se;
    memcpy(&mant, p, 8); memcpy(&se, p + 8, 2);
    int sign = se >> 15, exp = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) return (mant << 1) ? NAN : (sign ? -INFINITY : INFINITY);
    double v = ldexp((double)mant, exp - 16383 - 63);
    return sign ? -v : v;
}

void rt_f80_store(uint8_t* p, double v) {
    uint64_t mant = 0; uint16_t se = 0;
    if (signbit(v)) { se = 0x8000; v = -v; }
    if (v == 0) {
    } else if (isinf(v)) { se |= 0x7FFF; mant = 0x8000000000000000ull; }
    else if (isnan(v)) { se |= 0x7FFF; mant = 0xC000000000000000ull; }
    else {
        int e; double m = frexp(v, &e);      /* v = m * 2^e, m in [0.5,1) */
        mant = (uint64_t)ldexp(m, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    memcpy(p, &mant, 8); memcpy(p + 8, &se, 2);
}

void rt_fnstenv(CPU* c, uint32_t ea, int top, uint32_t sw) {
    memset(g_mem + ea, 0, 28);
    gw16(ea, c->fpu_cw); gw16(ea + 4, (uint16_t)sw); gw16(ea + 8, 0); (void)top;
}
void rt_fldenv(CPU* c, uint32_t ea) { c->fpu_cw = gr16(ea); }
void rt_fnsave(CPU* c, uint32_t ea, int top, uint32_t sw) {
    rt_fnstenv(c, ea, top, sw);
    for (int i = 0; i < 8; i++) rt_f80_store(g_mem + ea + 28 + 10 * i, c->st[(top + i) & 7]);
    c->fpu_cw = 0x37F;
}
void rt_frstor(CPU* c, uint32_t ea) {
    c->fpu_cw = gr16(ea);
    int top = (gr16(ea + 4) >> 11) & 7;
    c->fpu_top = top;
    for (int i = 0; i < 8; i++) c->st[(top + i) & 7] = rt_f80_load(g_mem + ea + 28 + 10 * i);
}

/* ---------------------------------------------------------------- threads / TEB */
static __thread CPU* t_cpu;
static uint32_t g_peb;
static uint32_t g_next_tid = 0x100;
static pthread_mutex_t g_tid_lock = PTHREAD_MUTEX_INITIALIZER;

CPU* cpu_current(void) { return t_cpu; }
void cpu_set_current(CPU* c) { t_cpu = c; }

uint32_t teb_create(uint32_t stack_top, uint32_t stack_size, uint32_t tid) {
    if (!g_peb) g_peb = mem_low_alloc(0x1000);
    uint32_t teb = mem_low_alloc(0x1000);
    gw32(teb + 0x00, 0xFFFFFFFFu);          /* SEH chain end */
    gw32(teb + 0x04, stack_top);
    gw32(teb + 0x08, stack_top - stack_size);
    gw32(teb + 0x18, teb);                  /* self */
    gw32(teb + 0x20, 0x1000);               /* pid */
    gw32(teb + 0x24, tid);
    gw32(teb + 0x2C, teb + 0x800);          /* TLS array (unused) */
    gw32(teb + 0x30, g_peb);
    return teb;
}

CPU* cpu_new_thread(uint32_t stack_size) {
    if (stack_size < 0x10000) stack_size = 0x100000;
    CPU* c = calloc(1, sizeof(CPU));
    uint32_t stk = gvalloc(0, stack_size);
    if (!stk) rt_fatal("cannot allocate guest stack");
    pthread_mutex_lock(&g_tid_lock);
    c->thread_id = g_next_tid++;
    pthread_mutex_unlock(&g_tid_lock);
    uint32_t top = stk + stack_size - 64;
    c->esp = top;
    c->fpu_cw = 0x27F;   /* 53-bit precision, round to nearest, like MSVC */
    c->fs_base = teb_create(top, stack_size - 64, c->thread_id);
    return c;
}

/* ---------------------------------------------------------------- handles */
#define MAX_HANDLES 4096
static HandleEnt g_handles[MAX_HANDLES];
static pthread_mutex_t g_hnd_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t handle_new(int type, void* p) {
    pthread_mutex_lock(&g_hnd_lock);
    for (int i = 16; i < MAX_HANDLES; i++) {
        if (g_handles[i].type == H_FREE) {
            g_handles[i].type = type;
            g_handles[i].p = p;
            g_handles[i].ival = 0;
            pthread_mutex_unlock(&g_hnd_lock);
            return (uint32_t)i * 4;
        }
    }
    pthread_mutex_unlock(&g_hnd_lock);
    rt_fatal("out of handles");
}

HandleEnt* handle_get(uint32_t h, int type) {
    uint32_t i = h / 4;
    if ((h & 3) || i >= MAX_HANDLES) return NULL;
    HandleEnt* e = &g_handles[i];
    if (e->type == H_FREE || (type && e->type != type)) return NULL;
    return e;
}

void handle_free(uint32_t h) {
    uint32_t i = h / 4;
    if (i < MAX_HANDLES) {
        pthread_mutex_lock(&g_hnd_lock);
        g_handles[i].type = H_FREE;
        g_handles[i].p = NULL;
        pthread_mutex_unlock(&g_hnd_lock);
    }
}

/* ---------------------------------------------------------------- HLE registry */
static const HleExport* const g_hle_lists[] = {
    hle_kernel32, hle_msvcrt, hle_user32, hle_gdi32, hle_winmm, hle_wsock32,
    hle_opengl32, hle_opengl32_gl, hle_dsound, hle_dinput8, hle_d3d8, hle_misc,
};

void hle_unimplemented(CPU* c) {
    /* find which import this thunk is: the caller's call target is not known
       here, so report the last return address */
    rt_fatal("unimplemented system function called (return address %08x)", gr32(c->esp));
}

static int dll_eq(const char* a, const char* b) {
    return strcasecmp(a, b) == 0;
}

HleFn hle_find(const char* dll, const char* name, int ordinal) {
    if (!name) {
        /* ordinal imports: only DSOUND uses them */
        if (dll_eq(dll, "dsound.dll")) {
            if (ordinal == 1) name = "DirectSoundCreate";
            else if (ordinal == 2) name = "DirectSoundEnumerateA";
            else if (ordinal == 11) name = "DirectSoundCreate8";
        }
        if (!name) return NULL;
    }
    for (size_t l = 0; l < sizeof g_hle_lists / sizeof g_hle_lists[0]; l++) {
        for (const HleExport* e = g_hle_lists[l]; e->name; e++) {
            if (dll_eq(e->dll, dll) && !strcmp(e->name, name)) return e->fn;
        }
    }
    return NULL;
}

uint32_t hle_find_data(const char* dll, const char* name) {
    if (!name) return 0;
    for (const HleData* d = hle_msvcrt_data; d->name; d++)
        if (dll_eq(d->dll, dll) && !strcmp(d->name, name)) return d->make();
    return 0;
}

/* ---------------------------------------------------------------- COM objects */
uint32_t com_make_vtbl(const HleFn* methods, int n, const char* iface) {
    uint32_t v = mem_low_alloc(4u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        char* nm = NULL;
        if (iface) {
            nm = malloc(strlen(iface) + 8);
            sprintf(nm, "%s::%d", iface, i);
        }
        gw32(v + 4u * (uint32_t)i, rt_thunk(methods[i] ? methods[i] : hle_unimplemented, nm));
    }
    return v;
}

/* object layout: +0 vtbl, +4 host-object index, +8.. extra guest bytes
 * Ids of released objects are recycled; a released object keeps its guest
 * memory but its id field is cleared, so stale calls see com_host() == NULL. */
#define MAX_COM 8192
static void* g_com_host[MAX_COM];
static int g_ncom = 1;
static int g_com_free[MAX_COM];
static int g_ncom_free;

uint32_t com_new(uint32_t vtbl, uint32_t extra, void* host) {
    uint32_t o = gcalloc(1, 8 + extra);
    pthread_mutex_lock(&g_hnd_lock);
    int id;
    if (g_ncom_free) id = g_com_free[--g_ncom_free];
    else {
        id = g_ncom++;
        if (id >= MAX_COM) { pthread_mutex_unlock(&g_hnd_lock); rt_fatal("too many live COM objects"); }
    }
    g_com_host[id] = host;
    pthread_mutex_unlock(&g_hnd_lock);
    gw32(o, vtbl);
    gw32(o + 4, (uint32_t)id);
    return o;
}

void com_free(uint32_t obj) {
    if (!obj) return;
    uint32_t id = gr32(obj + 4);
    if (!id || id >= MAX_COM) return;
    gw32(obj + 4, 0);
    pthread_mutex_lock(&g_hnd_lock);
    g_com_host[id] = NULL;
    g_com_free[g_ncom_free++] = (int)id;
    pthread_mutex_unlock(&g_hnd_lock);
}

void* com_host(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t id = gr32(obj + 4);
    return id < MAX_COM ? g_com_host[id] : NULL;
}

/* ---------------------------------------------------------------- debug: memory scan
 * RT_SCAN=<seconds>:<x>,<y> finds int/float pairs (x,y) in guest data and heap,
 * then RT_SCAN keeps printing them once per second. */
static uint32_t g_scan_hits[64];
static int g_scan_n = -1;
static void scan_range(uint32_t a, uint32_t end, float fx, float fy) {
    for (; a + 8 <= end && g_scan_n < 64; a += 4) {
        float f0, f1;
        memcpy(&f0, g_mem + a, 4);
        int32_t i0 = (int32_t)gr32(a);
        for (uint32_t d = 4; d <= 8; d += 4) {
            memcpy(&f1, g_mem + a + d, 4);
            int32_t i1 = (int32_t)gr32(a + d);
            if ((f0 == fx && f1 == fy) || (i0 == (int32_t)fx && i1 == (int32_t)fy)) {
                g_scan_hits[g_scan_n++] = a;
                rt_log("scan: %08x (%s) d=%u", a, rt_func_name(a), d);
            }
        }
    }
}
void debug_scan_tick(void) {
    static double t_scan = -1, last;
    static float fx, fy;
    if (t_scan < 0) {
        const char* s = getenv("RT_SCAN");
        if (!s || sscanf(s, "%lf:%f,%f", &t_scan, &fx, &fy) != 3) { t_scan = 1e9; return; }
    }
    double now = plat_time_s();
    if (g_scan_n < 0 && now >= t_scan) {
        g_scan_n = 0;
        for (uint32_t m = 0; m < g_recomp_nmodules; m++)
            scan_range(g_recomp_modules[m].base, g_recomp_modules[m].base + g_recomp_modules[m].size, fx, fy);
        uint32_t base, size; bool com;
        for (uint32_t a = GUEST_ARENA_START; a < 0x40000000u; ) {
            if (gvquery(a, &base, &size, &com) && com) { scan_range(base, base + size, fx, fy); a = base + size; }
            else a += 0x10000;
        }
        rt_log("scan: %d hits", g_scan_n);
        last = now;
    }
    if (g_scan_n > 0 && now - last >= 0.5) {
        last = now;
        char buf[1024]; int o = 0;
        for (int i = 0; i < g_scan_n && o < 900; i++) {
            float f0, f1; memcpy(&f0, g_mem + g_scan_hits[i], 4); memcpy(&f1, g_mem + g_scan_hits[i] + 4, 4);
            o += snprintf(buf + o, sizeof buf - o, " [%08x] i=%d,%d f=%.0f,%.0f", g_scan_hits[i],
                          (int)gr32(g_scan_hits[i]), (int)gr32(g_scan_hits[i] + 4), f0, f1);
        }
        rt_log("watch t=%.1f%s", now, buf);
    }
}
