/* Maps the user's game binaries into guest memory exactly as recomp.py saw them. */
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void sha1_hex(const uint8_t* data, size_t len, char out[41]);

typedef struct {
    const RecompModule* rm;
    uint32_t pref_base;
    bool mapped, inited;
    char winpath[260];
} Mod;

static Mod g_mods[32];

extern const HleFn g_hle_stub[];
static HleFn g_hle_stub_get(uint32_t i) { return g_hle_stub[i]; }

static const char* const g_pseudo[] = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "msvcrt.dll", "winmm.dll", "wsock32.dll",
    "opengl32.dll", "dsound.dll", "dinput8.dll", "d3d8.dll", "advapi32.dll", "ntdll.dll",
    "glu32.dll", "ddraw.dll", "comctl32.dll", NULL,
};

static const char* base_name(const char* p) {
    const char* b = p;
    for (const char* s = p; *s; s++)
        if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

static Mod* mod_by_name(const char* name) {
    const char* b = base_name(name);
    size_t bl = strlen(b);
    for (uint32_t i = 0; i < g_recomp_nmodules; i++) {
        const char* mn = g_recomp_modules[i].name;
        if (!strcasecmp(mn, b)) return &g_mods[i];
        /* "sys/gl" style names without extension */
        size_t ml = strlen(mn);
        if (bl + 4 == ml && !strncasecmp(mn, b, bl) && !strcasecmp(mn + bl, ".dll")) return &g_mods[i];
    }
    return NULL;
}

static Mod* mod_by_handle(uint32_t h) {
    for (uint32_t i = 0; i < g_recomp_nmodules; i++)
        if (g_recomp_modules[i].base == h) return &g_mods[i];
    return NULL;
}

static uint32_t hle_import_index(const char* dll, const char* name, int ordinal) {
    for (uint32_t i = 0; i < g_hle_nimports; i++) {
        const HleImport* im = &g_hle_imports[i];
        if (strcasecmp(im->dll, dll)) continue;
        if (name && im->name && !strcmp(name, im->name)) return i;
        if (!name && im->ordinal == ordinal) return i;
    }
    return UINT32_MAX;
}

static void map_module(Mod* m) {
    const RecompModule* rm = m->rm;
    char host[1200];
    if (vfs_resolve(rm->path, host, sizeof host, false) != 0)
        rt_fatal("game file not found: %s (expected in %s)", rm->path, g_game_dir);
    FILE* f = fopen(host, "rb");
    if (!f) rt_fatal("cannot open %s", host);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* raw = malloc((size_t)len);
    if (fread(raw, 1, (size_t)len, f) != (size_t)len) rt_fatal("read error on %s", host);
    fclose(f);
    char sha[41];
    sha1_hex(raw, (size_t)len, sha);
    if (strcmp(sha, rm->sha1) != 0)
        rt_fatal("%s does not match the recompiled version (sha1 %s, expected %s). "
                 "This build only supports Hard Truck 18 Wheels of Steel v1.2.", rm->path, sha, rm->sha1);

    uint32_t pe = rd32_(raw + 0x3C);
    uint16_t nsec = rd16_(raw + pe + 6);
    uint16_t optsz = rd16_(raw + pe + 20);
    uint32_t opt = pe + 24;
    m->pref_base = rd32_(raw + opt + 28);
    uint32_t hdrsz = rd32_(raw + opt + 60);
    uint32_t base = rm->base;
    if (!mem_commit(base, rm->size)) rt_fatal("cannot map %s at %08x", rm->name, base);
    memcpy(g_mem + base, raw, hdrsz);
    uint32_t sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t va = rd32_(raw + sec + 12), rawsz = rd32_(raw + sec + 16), rawptr = rd32_(raw + sec + 20);
        uint32_t vsz = rd32_(raw + sec + 8);
        uint32_t n = rawsz < vsz || !vsz ? rawsz : vsz;
        if (va + n > rm->size) n = rm->size - va;
        if (rawptr + n > (uint32_t)len) n = (uint32_t)len - rawptr;
        memcpy(g_mem + base + va, raw + rawptr, n);
    }
    free(raw);

    /* relocations */
    uint32_t delta = base - m->pref_base;
    uint32_t ohdr = base + opt;
    uint32_t reloc_rva = gr32(ohdr + 96 + 8 * 5), reloc_sz = gr32(ohdr + 96 + 8 * 5 + 4);
    if (delta && reloc_rva) {
        uint32_t p = base + reloc_rva, end = p + reloc_sz;
        while (p < end) {
            uint32_t page = gr32(p), bsz = gr32(p + 4);
            if (!bsz) break;
            for (uint32_t o = 8; o < bsz; o += 2) {
                uint16_t e = gr16(p + o);
                if ((e >> 12) == 3) {
                    uint32_t a = base + page + (e & 0xFFF);
                    gw32(a, gr32(a) + delta);
                }
            }
            p += bsz;
        }
    }
    gw32(ohdr + 28, base);   /* ImageBase as the code now sees it */

    /* imports */
    uint32_t imp_rva = gr32(ohdr + 96 + 8 * 1);
    if (imp_rva) {
        for (uint32_t d = base + imp_rva; gr32(d + 12); d += 20) {
            const char* dll = gstr(base + gr32(d + 12));
            uint32_t ilt = gr32(d) ? base + gr32(d) : base + gr32(d + 16);
            uint32_t iat = base + gr32(d + 16);
            Mod* target = mod_by_name(dll);
            for (uint32_t k = 0;; k++) {
                uint32_t ent = gr32(ilt + 4 * k);
                if (!ent) break;
                const char* name = NULL;
                int ord = -1;
                if (ent & 0x80000000u) ord = (int)(ent & 0xFFFF);
                else name = gstr(base + ent + 2);
                uint32_t val = 0;
                if (target) {
                    if (!target->mapped) map_module(target);
                    val = loader_get_proc(target->rm->base, name, ord);
                    if (!val) rt_fatal("%s imports missing %s!%s", rm->name, dll, name ? name : "?");
                } else if ((val = hle_find_data(dll, name)) != 0) {
                } else {
                    uint32_t idx = hle_import_index(dll, name, ord);
                    if (!name && idx != UINT32_MAX && g_hle_imports[idx].name) name = g_hle_imports[idx].name;
                    HleFn fn = hle_find(dll, name, ord);
                    char* label = malloc(strlen(dll) + (name ? strlen(name) : 8) + 4);
                    if (name) sprintf(label, "%s!%s", dll, name);
                    else sprintf(label, "%s!#%d", dll, ord);
                    if (idx != UINT32_MAX) {
                        if (!g_hle_fn[idx]) g_hle_fn[idx] = fn ? fn : g_hle_stub_get(idx);
                        val = rt_thunk(g_hle_fn[idx], label);
                    } else {
                        val = rt_thunk(fn ? fn : hle_unimplemented, label);
                    }
                    if (!fn) rt_log("note: %s has no implementation yet", label);
                }
                gw32(iat + 4 * k, val);
            }
        }
    }
    m->mapped = true;
    rt_log("mapped %-15s at %08x (%u KiB)", rm->name, base, rm->size / 1024);
}

static void init_module(CPU* c, Mod* m) {
    if (m->inited) return;
    m->inited = true;
    const RecompModule* rm = m->rm;
    uint32_t base = rm->base;
    uint32_t ohdr = base + gr32(base + 0x3C) + 24;
    uint32_t imp_rva = gr32(ohdr + 96 + 8);
    if (imp_rva) {
        for (uint32_t d = base + imp_rva; gr32(d + 12); d += 20) {
            Mod* t = mod_by_name(gstr(base + gr32(d + 12)));
            if (t) init_module(c, t);
        }
    }
    uint16_t ch = gr16(base + gr32(base + 0x3C) + 22);
    if ((ch & 0x2000) && rm->entry != base) {
        rt_log("DllMain %s", rm->name);
        uint32_t ok = guest_call(c, rm->entry, 3, base, 1u, 0u);
        if (!ok) rt_log("warning: DllMain of %s returned FALSE", rm->name);
    }
}

void loader_init(void) {
    for (uint32_t i = 0; i < g_recomp_nmodules; i++) {
        g_mods[i].rm = &g_recomp_modules[i];
        snprintf(g_mods[i].winpath, sizeof g_mods[i].winpath, "C:\\HardTruck\\%s", g_recomp_modules[i].path);
        for (char* p = g_mods[i].winpath; *p; p++)
            if (*p == '/') *p = '\\';
    }
    for (uint32_t i = 0; i < g_hle_nimports; i++)
        if (!g_hle_fn[i]) {
            HleFn fn = hle_find(g_hle_imports[i].dll, g_hle_imports[i].name, g_hle_imports[i].ordinal);
            g_hle_fn[i] = fn ? fn : g_hle_stub_get(i);
        }
    for (uint32_t i = 0; i < g_recomp_nmodules; i++)
        if (!g_mods[i].mapped) map_module(&g_mods[i]);
}

uint32_t loader_module_handle(const char* name) {
    if (!name) return g_recomp_modules[0].base;
    Mod* m = mod_by_name(name);
    if (m) {
        CPU* c = cpu_current();
        if (!m->mapped) map_module(m);
        if (!m->inited && c) init_module(c, m);
        return m->rm->base;
    }
    const char* b = base_name(name);
    for (int i = 0; g_pseudo[i]; i++) {
        size_t l = strlen(g_pseudo[i]);
        if (!strcasecmp(b, g_pseudo[i]) || (strlen(b) == l - 4 && !strncasecmp(b, g_pseudo[i], l - 4)))
            return GUEST_PSEUDO_MOD + 0x10000u * (uint32_t)i;
    }
    return 0;
}

const char* loader_module_path(uint32_t h) {
    if (!h) h = g_recomp_modules[0].base;
    Mod* m = mod_by_handle(h);
    if (m) return m->winpath;
    if (h >= GUEST_PSEUDO_MOD && h < GUEST_THUNK_BASE) {
        static char buf[300];
        snprintf(buf, sizeof buf, "C:\\WINDOWS\\SYSTEM32\\%s", g_pseudo[(h - GUEST_PSEUDO_MOD) >> 16]);
        return buf;
    }
    return NULL;
}

uint32_t loader_get_proc(uint32_t hmod, const char* name, int ordinal) {
    Mod* m = mod_by_handle(hmod);
    if (m) {
        uint32_t base = hmod;
        uint32_t ohdr = base + gr32(base + 0x3C) + 24;
        uint32_t exp = gr32(ohdr + 96);
        if (!exp) return 0;
        uint32_t ed = base + exp;
        uint32_t ord_base = gr32(ed + 16), nfun = gr32(ed + 20), nnames = gr32(ed + 24);
        uint32_t funs = base + gr32(ed + 28), names = base + gr32(ed + 32), ords = base + gr32(ed + 36);
        if (!name) {
            uint32_t i = (uint32_t)ordinal - ord_base;
            return i < nfun ? base + gr32(funs + 4 * i) : 0;
        }
        for (uint32_t i = 0; i < nnames; i++) {
            if (!strcmp(gstr(base + gr32(names + 4 * i)), name)) {
                uint32_t fi = gr16(ords + 2 * i);
                return base + gr32(funs + 4 * fi);
            }
        }
        return 0;
    }
    if (hmod >= GUEST_PSEUDO_MOD && hmod < GUEST_THUNK_BASE) {
        const char* dll = g_pseudo[(hmod - GUEST_PSEUDO_MOD) >> 16];
        uint32_t d = hle_find_data(dll, name);
        if (d) return d;
        HleFn fn = hle_find(dll, name, ordinal);
        char* label = malloc(strlen(dll) + (name ? strlen(name) : 8) + 4);
        if (name) sprintf(label, "%s!%s", dll, name);
        else sprintf(label, "%s!#%d", dll, ordinal);
        if (!fn) {
            rt_log("GetProcAddress(%s): not implemented", label);
            return 0;
        }
        return rt_thunk(fn, label);
    }
    return 0;
}

void loader_call_dll_mains(CPU* c, uint32_t reason) {
    for (int i = (int)g_recomp_nmodules - 1; i >= 0; i--) {
        Mod* m = &g_mods[i];
        uint16_t ch = gr16(m->rm->base + gr32(m->rm->base + 0x3C) + 22);
        if (m->inited && (ch & 0x2000))
            guest_call(c, m->rm->entry, 3, m->rm->base, reason, 0u);
    }
}

void loader_run_exe(CPU* c) {
    Mod* exe = &g_mods[0];
    init_module(c, exe);   /* static DLL dependencies */
    rt_log("starting %s at %08x", exe->rm->name, exe->rm->entry);
    guest_call(c, exe->rm->entry, 0);
    rt_log("entry point returned (eax=%08x)", c->eax);
}
