/* Guest address space: a 4 GiB host reservation plus allocators living in it. */
#include "rt.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

uint8_t* g_mem;

#define PAGE 4096u
#define GRAN 0x10000u   /* VirtualAlloc granularity */
#define NGRAN ((GUEST_ARENA_END - GUEST_ARENA_START) / GRAN)

static pthread_mutex_t g_vlock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_vsize[NGRAN];   /* region size in granules at region start, 0 = free */
static uint8_t g_vused[NGRAN];
static uint32_t g_low_next = GUEST_LOW_ARENA;

void mem_init(void) {
    /* 4 GiB + guard so that unaligned accesses at the top stay inside */
    size_t total = (size_t)1 << 32;
    void* p = mmap(NULL, total + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        rt_fatal("cannot reserve 4 GiB guest address space: %s", strerror(errno));
    g_mem = (uint8_t*)p;
    mem_commit(GUEST_LOW_ARENA, GUEST_LOW_END - GUEST_LOW_ARENA);
    rt_log("guest memory reserved at %p", p);
}

bool mem_commit(uint32_t addr, uint32_t size) {
    uint32_t a = addr & ~(PAGE - 1);
    uint64_t end = ((uint64_t)addr + size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    if (mprotect(g_mem + a, (size_t)(end - a), PROT_READ | PROT_WRITE) != 0) {
        rt_log("mprotect(%08x, %llx) failed: %s", a, (unsigned long long)(end - a), strerror(errno));
        return false;
    }
    return true;
}

void mem_decommit(uint32_t addr, uint32_t size) {
    madvise(g_mem + addr, size, MADV_DONTNEED);
    mprotect(g_mem + addr, size, PROT_NONE);
}

uint32_t mem_low_alloc(uint32_t size) {
    pthread_mutex_lock(&g_vlock);
    uint32_t a = (g_low_next + 15) & ~15u;
    if (a + size > GUEST_LOW_END) {
        pthread_mutex_unlock(&g_vlock);
        return gcalloc(1, size);
    }
    g_low_next = a + size;
    pthread_mutex_unlock(&g_vlock);
    memset(g_mem + a, 0, size);
    return a;
}

uint32_t mem_low_strdup(const char* s) {
    uint32_t n = (uint32_t)strlen(s) + 1;
    uint32_t a = mem_low_alloc(n);
    memcpy(g_mem + a, s, n);
    return a;
}

/* ---------------------------------------------------------------- page regions */
uint32_t gvalloc(uint32_t addr, uint32_t size) {
    if (!size) return 0;
    uint32_t n = (uint32_t)(((uint64_t)size + GRAN - 1) / GRAN);
    pthread_mutex_lock(&g_vlock);
    int64_t start = -1;
    if (addr) {
        if (addr >= GUEST_ARENA_START && addr < GUEST_ARENA_END) {
            uint32_t g = (addr - GUEST_ARENA_START) / GRAN;
            /* already inside a region: MEM_COMMIT of reserved memory */
            for (int64_t s = g; s >= 0; s--) {
                if (g_vsize[s]) {
                    if (s + g_vsize[s] > g) {
                        pthread_mutex_unlock(&g_vlock);
                        return addr;
                    }
                    break;
                }
            }
            bool ok = g + n <= NGRAN;
            for (uint32_t i = 0; ok && i < n; i++) ok = !g_vused[g + i];
            if (ok) start = g;
        }
        if (start < 0) { pthread_mutex_unlock(&g_vlock); return 0; }
    } else {
        uint32_t run = 0;
        for (uint32_t i = 0; i < NGRAN; i++) {
            run = g_vused[i] ? 0 : run + 1;
            if (run == n) { start = i - n + 1; break; }
        }
        if (start < 0) { pthread_mutex_unlock(&g_vlock); return 0; }
    }
    for (uint32_t i = 0; i < n; i++) g_vused[start + i] = 1;
    g_vsize[start] = n;
    pthread_mutex_unlock(&g_vlock);
    uint32_t a = GUEST_ARENA_START + (uint32_t)start * GRAN;
    if (!mem_commit(a, n * GRAN)) return 0;
    return a;
}

bool gvfree(uint32_t addr) {
    if (addr < GUEST_ARENA_START || addr >= GUEST_ARENA_END) return false;
    uint32_t g = (addr - GUEST_ARENA_START) / GRAN;
    pthread_mutex_lock(&g_vlock);
    uint32_t n = g_vsize[g];
    if (!n) { pthread_mutex_unlock(&g_vlock); return false; }
    g_vsize[g] = 0;
    for (uint32_t i = 0; i < n; i++) g_vused[g + i] = 0;
    pthread_mutex_unlock(&g_vlock);
    mem_decommit(addr, n * GRAN);
    return true;
}

bool gvquery(uint32_t addr, uint32_t* base, uint32_t* size, bool* committed) {
    if (addr < GUEST_ARENA_START || addr >= GUEST_ARENA_END) return false;
    uint32_t g = (addr - GUEST_ARENA_START) / GRAN;
    pthread_mutex_lock(&g_vlock);
    for (int64_t s = g; s >= 0; s--) {
        if (g_vsize[s]) {
            bool in = s + g_vsize[s] > g;
            if (in) {
                *base = GUEST_ARENA_START + (uint32_t)s * GRAN;
                *size = g_vsize[s] * GRAN;
                *committed = true;
            }
            pthread_mutex_unlock(&g_vlock);
            return in;
        }
        if (!g_vused[s]) break;
    }
    pthread_mutex_unlock(&g_vlock);
    *base = addr & ~(GRAN - 1);
    *size = GRAN;
    *committed = false;
    return true;
}

/* ---------------------------------------------------------------- heap
 * Segregated free lists.  Every block has a 16-byte header:
 *   +0 size requested, +4 class index (or 0xFFFF for direct regions), +8 magic
 * Small classes: 16..1024 step 16, then powers of two up to 512 KiB.
 * Bigger blocks get their own page region.
 */
#define HDR 16u
#define MAGIC 0x48454150u
#define NSMALL 64
#define NCLASS (NSMALL + 10)
#define DIRECT 0xFFFFu

static pthread_mutex_t g_hlock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_free[NCLASS];
static uint32_t g_chunk_cur, g_chunk_end;
static uint32_t g_heap_used;

static uint32_t class_size(int k) {
    return k < NSMALL ? (uint32_t)(k + 1) * 16u : 2048u << (k - NSMALL);
}

static int size_class(uint32_t n) {
    if (n <= 1024) return (int)((n + 15) / 16) - 1 < 0 ? 0 : (int)((n + 15) / 16) - 1;
    for (int k = NSMALL; k < NCLASS; k++)
        if (n <= class_size(k)) return k;
    return -1;
}

uint32_t gmalloc(uint32_t size) {
    int k = size_class(size ? size : 1);
    uint32_t blk;
    if (k < 0) {
        blk = gvalloc(0, size + HDR);
        if (!blk) return 0;
        gw32(blk, size); gw32(blk + 4, DIRECT); gw32(blk + 8, MAGIC);
        pthread_mutex_lock(&g_hlock);
        g_heap_used += size;
        pthread_mutex_unlock(&g_hlock);
        return blk + HDR;
    }
    uint32_t bs = class_size(k) + HDR;
    pthread_mutex_lock(&g_hlock);
    blk = g_free[k];
    if (blk) {
        g_free[k] = gr32(blk + HDR);
    } else {
        if (g_chunk_cur + bs > g_chunk_end) {
            uint32_t csz = bs > 0x100000 ? bs : 0x100000;
            uint32_t ch = gvalloc(0, csz);
            if (!ch) { pthread_mutex_unlock(&g_hlock); return 0; }
            g_chunk_cur = ch;
            g_chunk_end = ch + ((csz + GRAN - 1) & ~(GRAN - 1));
        }
        blk = g_chunk_cur;
        g_chunk_cur += bs;
    }
    g_heap_used += size;
    pthread_mutex_unlock(&g_hlock);
    gw32(blk, size); gw32(blk + 4, (uint32_t)k); gw32(blk + 8, MAGIC);
    return blk + HDR;
}

uint32_t gcalloc(uint32_t n, uint32_t size) {
    uint64_t t = (uint64_t)n * size;
    if (t > 0xFFFFFFF0u) return 0;
    uint32_t p = gmalloc((uint32_t)t);
    if (p) memset(g_mem + p, 0, (size_t)t);
    return p;
}

void gfree(uint32_t p) {
    if (!p) return;
    uint32_t blk = p - HDR;
    if (gr32(blk + 8) != MAGIC) {
        rt_log("gfree: bad pointer %08x (ignored)", p);
        return;
    }
    uint32_t k = gr32(blk + 4), size = gr32(blk);
    gw32(blk + 8, 0);
    pthread_mutex_lock(&g_hlock);
    g_heap_used -= size;
    if (k == DIRECT) {
        pthread_mutex_unlock(&g_hlock);
        gvfree(blk);
        return;
    }
    gw32(p, g_free[k]);
    g_free[k] = blk;
    pthread_mutex_unlock(&g_hlock);
}

uint32_t gmsize(uint32_t p) {
    if (!p || gr32(p - HDR + 8) != MAGIC) return 0;
    return gr32(p - HDR);
}

uint32_t grealloc(uint32_t p, uint32_t size) {
    if (!p) return gmalloc(size);
    if (!size) { gfree(p); return 0; }
    uint32_t blk = p - HDR;
    if (gr32(blk + 8) != MAGIC) {
        rt_log("grealloc: bad pointer %08x", p);
        return 0;
    }
    uint32_t k = gr32(blk + 4), old = gr32(blk);
    if (k != DIRECT && size <= class_size((int)k)) {
        pthread_mutex_lock(&g_hlock);
        g_heap_used += size - old;
        pthread_mutex_unlock(&g_hlock);
        gw32(blk, size);
        return p;
    }
    uint32_t q = gmalloc(size);
    if (!q) return 0;
    memcpy(g_mem + q, g_mem + p, old < size ? old : size);
    gfree(p);
    return q;
}

uint32_t gheap_used(void) { return g_heap_used; }
