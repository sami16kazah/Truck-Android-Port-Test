/* Internal runtime interfaces (not used by generated code). */
#pragma once
#include "recomp.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* ---------------------------------------------------------------- logging */
void rt_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern int g_trace_hle;   /* log every HLE call (env RT_TRACE=1) */

/* ---------------------------------------------------------------- guest memory */
#define GUEST_NULL_GUARD   0x00010000u
#define GUEST_LOW_ARENA    0x00010000u   /* TEB/PEB/strings: 0x10000..0x3FFFFF */
#define GUEST_LOW_END      0x00400000u
#define GUEST_ARENA_START  0x20000000u   /* VirtualAlloc + heaps */
#define GUEST_ARENA_END    0xE0000000u
#define GUEST_PSEUDO_MOD   0xE0000000u   /* HMODULEs of emulated system DLLs */
#define GUEST_THUNK_BASE   0xF0000000u   /* HLE entry points (not backed) */
#define GUEST_RET_MAGIC    0xFFFFFFF0u   /* return address of host->guest calls */

static inline void* G(uint32_t a) { return g_mem + a; }
static inline uint32_t H2G(const void* p) { return (uint32_t)((const uint8_t*)p - g_mem); }
static inline uint32_t gr32(uint32_t a) { return rd32_(g_mem + a); }
static inline uint16_t gr16(uint32_t a) { return rd16_(g_mem + a); }
static inline uint8_t gr8(uint32_t a) { return g_mem[a]; }
static inline void gw32(uint32_t a, uint32_t v) { wr32_(g_mem + a, v); }
static inline void gw16(uint32_t a, uint16_t v) { wr16_(g_mem + a, v); }
static inline void gw8(uint32_t a, uint8_t v) { g_mem[a] = v; }
static inline const char* gstr(uint32_t a) { return a ? (const char*)(g_mem + a) : NULL; }

void mem_init(void);
bool mem_commit(uint32_t addr, uint32_t size);     /* make range RW */
void mem_decommit(uint32_t addr, uint32_t size);
uint32_t mem_low_alloc(uint32_t size);             /* permanent small allocations */
uint32_t mem_low_strdup(const char* s);

/* VirtualAlloc-style page regions inside the arena */
uint32_t gvalloc(uint32_t addr, uint32_t size);      /* returns 0 on failure */
bool gvfree(uint32_t addr);
bool gvquery(uint32_t addr, uint32_t* base, uint32_t* size, bool* committed);

/* general purpose guest heap (malloc/HeapAlloc/new) */
uint32_t gmalloc(uint32_t size);
uint32_t gcalloc(uint32_t n, uint32_t size);
void gfree(uint32_t p);
uint32_t grealloc(uint32_t p, uint32_t size);
uint32_t gmsize(uint32_t p);
uint32_t gheap_used(void);

/* ---------------------------------------------------------------- dispatch */
void dispatch_init(void);
RecompFn dispatch_lookup(uint32_t addr);
uint32_t rt_thunk(HleFn fn, const char* name);      /* guest address for a host function */
const char* rt_thunk_name(uint32_t addr);
const char* rt_func_name(uint32_t addr);            /* best-effort symbol for logs */

/* call a guest function from host code (stdcall or cdecl, both handled) */
uint32_t guest_call(CPU* c, uint32_t fn, int nargs, ...);
uint32_t guest_callv(CPU* c, uint32_t fn, int nargs, const uint32_t* args);

/* ---------------------------------------------------------------- HLE helpers */
#define ARG(n) gr32(c->esp + 4 + 4 * (n))
#define ARGF(n) ({ float f__; uint32_t u__ = ARG(n); memcpy(&f__, &u__, 4); f__; })
#define ARGD(n) ({ double d__; memcpy(&d__, g_mem + c->esp + 4 + 4 * (n), 8); d__; })
#define RET_STD(nargs) (c->esp += 4 + 4 * (nargs))
#define RET_C() (c->esp += 4)
#define RETURN_STD(v, nargs) do { c->eax = (uint32_t)(v); RET_STD(nargs); return; } while (0)
#define RETURN_C(v) do { c->eax = (uint32_t)(v); RET_C(); return; } while (0)

typedef struct { const char* dll; const char* name; HleFn fn; } HleExport;
typedef struct { const char* dll; const char* name; uint32_t (*make)(void); } HleData;

/* every hle_*.c provides one of these lists, terminated by {0} */
extern const HleExport hle_kernel32[], hle_msvcrt[], hle_user32[], hle_gdi32[], hle_winmm[],
    hle_wsock32[], hle_opengl32[], hle_opengl32_gl[], hle_dsound[], hle_dinput8[], hle_d3d8[], hle_misc[];
extern const HleData hle_msvcrt_data[];
HleFn hle_find(const char* dll, const char* name, int ordinal);
uint32_t hle_find_data(const char* dll, const char* name);
void hle_unimplemented(CPU* c);

/* COM-style objects: a guest vtable whose entries are host thunks */
uint32_t com_make_vtbl(const HleFn* methods, int n, const char* iface);
uint32_t com_new(uint32_t vtbl, uint32_t extra_bytes, void* host);
void* com_host(uint32_t obj);
void com_free(uint32_t obj);

/* ---------------------------------------------------------------- threads */
CPU* cpu_current(void);
CPU* cpu_new_thread(uint32_t stack_size);
void cpu_set_current(CPU* c);
uint32_t teb_create(uint32_t stack_top, uint32_t stack_size, uint32_t tid);

/* ---------------------------------------------------------------- handles */
enum { H_FREE = 0, H_FILE, H_FIND, H_EVENT, H_THREAD, H_HEAP, H_MUTEX, H_STD };
typedef struct { int type; void* p; int ival; } HandleEnt;
uint32_t handle_new(int type, void* p);
HandleEnt* handle_get(uint32_t h, int type);
void handle_free(uint32_t h);

/* ---------------------------------------------------------------- misc */
extern char g_game_dir[1024];      /* host directory of the user's game copy */
extern char g_save_dir[1024];
#define MAX_PATH_W 1024
int vfs_resolve(const char* winpath, char* out, size_t outsz, bool for_create);
int vfs_chdir(const char* winpath);
const char* vfs_getcwd(void);
void vfs_fullpath(const char* winpath, char* out, size_t n);
void loader_init(void);
uint32_t loader_module_handle(const char* name);    /* LoadLibrary / GetModuleHandle */
uint32_t loader_get_proc(uint32_t hmod, const char* name, int ordinal);
const char* loader_module_path(uint32_t hmod);
void loader_run_exe(CPU* c);
void loader_call_dll_mains(CPU* c, uint32_t reason);

/* platform layer (SDL) */
void plat_init(void);
void plat_pump_events(void);
uint32_t plat_ticks_ms(void);
double plat_time_s(void);
void plat_sleep_ms(uint32_t ms);
void plat_quit(int code) __attribute__((noreturn));
void plat_fatal_message(const char* msg);
