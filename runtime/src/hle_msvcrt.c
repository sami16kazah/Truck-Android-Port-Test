/* msvcrt.dll (cdecl: caller pops arguments) */
#include "rt.h"
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void fpush(CPU* c, double v) { c->fpu_top = (c->fpu_top - 1) & 7; c->st[c->fpu_top] = v; }
static double fpop(CPU* c) { double v = c->st[c->fpu_top]; c->fpu_top = (c->fpu_top + 1) & 7; return v; }
#define RETURN_D(v) do { fpush(c, (v)); RET_C(); return; } while (0)

/* ---------------------------------------------------------------- FILE */
#define MAX_FILES 256
#define GFILE_SIZE 32
static FILE* g_files[MAX_FILES];
static uint32_t g_iob;
static pthread_mutex_t g_flock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t make_iob(void) {
    if (!g_iob) {
        g_iob = mem_low_alloc(20 * GFILE_SIZE);
        for (int i = 0; i < 3; i++) gw32(g_iob + GFILE_SIZE * (uint32_t)i + 16, (uint32_t)i);
        g_files[0] = stdin; g_files[1] = stdout; g_files[2] = stderr;
    }
    return g_iob;
}

static FILE* host_file(uint32_t gf, int* idx) {
    if (!gf) return NULL;
    uint32_t i = gr32(gf + 16);
    if (i >= MAX_FILES) return NULL;
    if (idx) *idx = (int)i;
    return g_files[i];
}

static void m_fopen(CPU* c) {
    const char* name = gstr(ARG(0));
    const char* mode = gstr(ARG(1));
    char hm[8]; int k = 0;
    for (const char* p = mode; *p && k < 6; p++) if (*p != 't' && *p != 'c' && *p != 'n') hm[k++] = *p;
    hm[k] = 0;
    bool create = strchr(mode, 'w') || strchr(mode, 'a');
    char host[1200];
    if (vfs_resolve(name, host, sizeof host, create) != 0 && !create) {
        if (g_trace_hle) rt_log("fopen(%s, %s) -> not found", name, mode);
        RETURN_C(0);
    }
    FILE* f = fopen(host, hm);
    if (g_trace_hle) rt_log("fopen(%s, %s) -> %s", name, mode, f ? "ok" : "fail");
    if (!f) RETURN_C(0);
    make_iob();
    pthread_mutex_lock(&g_flock);
    int i;
    for (i = 3; i < MAX_FILES && g_files[i]; i++) {}
    if (i == MAX_FILES) { pthread_mutex_unlock(&g_flock); fclose(f); RETURN_C(0); }
    g_files[i] = f;
    pthread_mutex_unlock(&g_flock);
    uint32_t gf = gcalloc(1, GFILE_SIZE);
    gw32(gf + 16, (uint32_t)i);
    gw32(gf + 12, strchr(hm, 'r') ? 1 : 2);
    RETURN_C(gf);
}

static void m_fclose(CPU* c) {
    int i;
    FILE* f = host_file(ARG(0), &i);
    if (!f) RETURN_C(-1);
    int r = 0;
    if (i >= 3) {
        r = fclose(f);
        pthread_mutex_lock(&g_flock);
        g_files[i] = NULL;
        pthread_mutex_unlock(&g_flock);
        gfree(ARG(0));
    }
    RETURN_C(r);
}
static void m_fread(CPU* c) {
    FILE* f = host_file(ARG(3), NULL);
    if (!f) RETURN_C(0);
    RETURN_C(fread(G(ARG(0)), ARG(1), ARG(2), f));
}
static void m_fwrite(CPU* c) {
    FILE* f = host_file(ARG(3), NULL);
    if (!f) RETURN_C(0);
    if (f == stdout || f == stderr) RETURN_C(ARG(2));
    RETURN_C(fwrite(G(ARG(0)), ARG(1), ARG(2), f));
}
static void m_fseek(CPU* c) {
    FILE* f = host_file(ARG(0), NULL);
    if (!f) RETURN_C(-1);
    RETURN_C(fseek(f, (long)(int32_t)ARG(1), (int)ARG(2)));
}
static void m_ftell(CPU* c) {
    FILE* f = host_file(ARG(0), NULL);
    if (!f) RETURN_C(-1);
    RETURN_C((uint32_t)ftell(f));
}
static void m_getc(CPU* c) {
    FILE* f = host_file(ARG(0), NULL);
    if (!f) RETURN_C(-1);
    RETURN_C((uint32_t)fgetc(f));
}
static void m_fputs(CPU* c) {
    FILE* f = host_file(ARG(1), NULL);
    if (!f) RETURN_C(-1);
    if (f == stdout || f == stderr) { const char* s_ = gstr(ARG(0)); if (s_[0] && s_[0] != '\n' && s_[0] != '\r') rt_log("[game] %s", s_); RETURN_C(0); }
    RETURN_C(fputs(gstr(ARG(0)), f));
}
static void m__fileno(CPU* c) {
    int i;
    if (!host_file(ARG(0), &i)) RETURN_C(-1);
    RETURN_C(i);
}
static void m__filelength(CPU* c) {
    uint32_t i = ARG(0);
    if (i >= MAX_FILES || !g_files[i]) RETURN_C(-1);
    struct stat st;
    fflush(g_files[i]);
    if (fstat(fileno(g_files[i]), &st) != 0) RETURN_C(-1);
    RETURN_C((uint32_t)st.st_size);
}

/* ---------------------------------------------------------------- printf / scanf */
/* format with arguments read from guest memory starting at ap */
static int gformat(char* out, size_t n, const char* fmt, uint32_t ap) {
    size_t o = 0;
#define PUT(s, l) do { size_t l_ = (l); if (o < n) memcpy(out + o, s, o + l_ < n ? l_ : n - o); o += l_; } while (0)
    for (const char* p = fmt; *p;) {
        if (*p != '%') { PUT(p, 1); p++; continue; }
        const char* start = p++;
        if (*p == '%') { PUT("%", 1); p++; continue; }
        char spec[32];
        size_t sl = 0;
        spec[sl++] = '%';
        while (strchr("-+ #0", *p) && sl < 20) spec[sl++] = *p++;
        if (*p == '*') { sl += (size_t)snprintf(spec + sl, sizeof spec - sl, "%d", (int32_t)gr32(ap)); ap += 4; p++; }
        else while (isdigit((unsigned char)*p) && sl < 24) spec[sl++] = *p++;
        if (*p == '.') {
            spec[sl++] = *p++;
            if (*p == '*') { sl += (size_t)snprintf(spec + sl, sizeof spec - sl, "%d", (int32_t)gr32(ap)); ap += 4; p++; }
            else while (isdigit((unsigned char)*p) && sl < 28) spec[sl++] = *p++;
        }
        int is64 = 0, isshort = 0, iswide = 0;
        for (;;) {
            if (*p == 'h') { isshort = 1; p++; }
            else if (*p == 'l') { if (p[1] == 'l') { is64 = 1; p += 2; } else { iswide = 1; p++; } }
            else if (*p == 'L') { p++; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { is64 = 1; p += 3; }
            else if (*p == 'I') { p++; }
            else break;
        }
        char conv = *p ? *p++ : 0;
        char tmp[512];
        int len = 0;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
            if (is64) {
                uint64_t v = (uint64_t)gr32(ap) | ((uint64_t)gr32(ap + 4) << 32); ap += 8;
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = conv; spec[sl] = 0;
                len = conv == 'd' || conv == 'i' ? snprintf(tmp, sizeof tmp, spec, (long long)v)
                                                 : snprintf(tmp, sizeof tmp, spec, (unsigned long long)v);
            } else {
                uint32_t v = gr32(ap); ap += 4;
                if (isshort) v = conv == 'd' || conv == 'i' ? (uint32_t)(int32_t)(int16_t)v : (v & 0xFFFF);
                spec[sl++] = conv; spec[sl] = 0;
                len = conv == 'd' || conv == 'i' ? snprintf(tmp, sizeof tmp, spec, (int)(int32_t)v)
                                                 : snprintf(tmp, sizeof tmp, spec, (unsigned)v);
            }
            break;
        }
        case 'c': case 'C': {
            uint32_t v = gr32(ap); ap += 4;
            spec[sl++] = 'c'; spec[sl] = 0;
            len = snprintf(tmp, sizeof tmp, spec, (int)(v & 0xFF));
            break;
        }
        case 'e': case 'E': case 'f': case 'g': case 'G': case 'a': case 'A': {
            double v = rdf64_(g_mem + ap); ap += 8;
            spec[sl++] = conv; spec[sl] = 0;
            len = snprintf(tmp, sizeof tmp, spec, v);
            break;
        }
        case 's': case 'S': {
            uint32_t s = gr32(ap); ap += 4;
            spec[sl++] = 's'; spec[sl] = 0;
            if ((conv == 'S') != iswide ? 0 : 0) {}
            if (conv == 'S' || iswide) {
                char w[1024]; int k = 0;
                if (s) for (; k < 1023 && gr16(s + 2 * (uint32_t)k); k++) w[k] = (char)gr16(s + 2 * (uint32_t)k);
                w[k] = 0;
                len = snprintf(tmp, sizeof tmp, spec, s ? w : "(null)");
            } else {
                const char* hs = s ? gstr(s) : "(null)";
                /* long strings: format directly without truncation */
                int need = snprintf(NULL, 0, spec, hs);
                if (need >= (int)sizeof tmp) {
                    char* big = malloc((size_t)need + 1);
                    snprintf(big, (size_t)need + 1, spec, hs);
                    PUT(big, (size_t)need);
                    free(big);
                    continue;
                }
                len = snprintf(tmp, sizeof tmp, spec, hs);
            }
            break;
        }
        case 'p': {
            uint32_t v = gr32(ap); ap += 4;
            len = snprintf(tmp, sizeof tmp, "%08X", v);
            break;
        }
        case 'n': {
            uint32_t ptr = gr32(ap); ap += 4;
            if (ptr) gw32(ptr, (uint32_t)o);
            break;
        }
        default:
            PUT(start, (size_t)(p - start));
            break;
        }
        if (len > 0) PUT(tmp, (size_t)(len < (int)sizeof tmp ? len : (int)sizeof tmp - 1));
    }
    if (n) out[o < n ? o : n - 1] = 0;
    return (int)o;
#undef PUT
}

int gformat_public(char* out, size_t n, const char* fmt, uint32_t ap) { return gformat(out, n, fmt, ap); }

static void m_sprintf(CPU* c) {
    char* buf = (char*)G(ARG(0));
    int r = gformat(buf, 0x7FFFFFFF, gstr(ARG(1)), c->esp + 12);
    RETURN_C(r);
}
static void m__vsnprintf(CPU* c) {
    uint32_t n = ARG(1);
    char* tmp = malloc((size_t)n + 1);
    int r = gformat(tmp, (size_t)n + 1, gstr(ARG(2)), ARG(3));
    memcpy(G(ARG(0)), tmp, (size_t)(r < (int)n ? r + 1 : (int)n));
    free(tmp);
    RETURN_C(r <= (int)n ? r : -1);
}
static void m_fprintf(CPU* c) {
    FILE* f = host_file(ARG(0), NULL);
    char buf[8192];
    int r = gformat(buf, sizeof buf, gstr(ARG(1)), c->esp + 12);
    if (f == stdout || f == stderr) rt_log("[stdout] %s", buf);
    else if (f) fputs(buf, f);
    RETURN_C(r);
}
static void m_printf(CPU* c) {
    char buf[8192];
    int r = gformat(buf, sizeof buf, gstr(ARG(0)), c->esp + 8);
    rt_log("[stdout] %s", buf);
    RETURN_C(r);
}

static int gscan(const char* str, const char* fmt, uint32_t ap) {
    const char* s = str;
    int assigned = 0;
    for (const char* p = fmt; *p;) {
        if (isspace((unsigned char)*p)) {
            while (isspace((unsigned char)*s)) s++;
            p++;
            continue;
        }
        if (*p != '%') {
            if (*s != *p) break;
            s++; p++;
            continue;
        }
        p++;
        if (*p == '%') { if (*s != '%') break; s++; p++; continue; }
        int suppress = 0, width = 0, lng = 0, shrt = 0;
        if (*p == '*') { suppress = 1; p++; }
        while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0');
        for (;;) {
            if (*p == 'l') { lng++; p++; } else if (*p == 'h') { shrt = 1; p++; } else if (*p == 'L') { lng = 2; p++; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { lng = 3; p += 3; }
            else break;
        }
        char conv = *p++;
        char hspec[64];
        int consumed = 0;
        if (conv != 'c' && conv != '[' && conv != 'n') while (isspace((unsigned char)*s)) s++;
        if (conv == 'n') {
            if (!suppress) { gw32(gr32(ap), (uint32_t)(s - str)); ap += 4; }
            continue;
        }
        if (!*s) return assigned ? assigned : -1;
        if (conv == '[') {
            const char* q = p;
            if (*q == '^') q++;
            if (*q == ']') q++;
            while (*q && *q != ']') q++;
            int sl = snprintf(hspec, sizeof hspec, "%%%d[%.*s%%n", width ? width : 4095, (int)(q - p + 1), p);
            (void)sl;
            p = *q ? q + 1 : q;
            char* buf = malloc(4096);
            if (sscanf(s, hspec, buf, &consumed) < 1) { free(buf); break; }
            if (!suppress) { strcpy((char*)G(gr32(ap)), buf); ap += 4; assigned++; }
            free(buf);
            s += consumed;
            continue;
        }
        if (conv == 's' || conv == 'c') {
            int w = width ? width : (conv == 'c' ? 1 : 4095);
            char* buf = malloc(4096);
            snprintf(hspec, sizeof hspec, "%%%d%c%%n", w, conv);
            if (sscanf(s, hspec, buf, &consumed) < 1) { free(buf); break; }
            if (!suppress) {
                uint32_t dst = gr32(ap); ap += 4;
                if (conv == 's') strcpy((char*)G(dst), buf);
                else memcpy(G(dst), buf, (size_t)consumed);
                assigned++;
            }
            free(buf);
            s += consumed;
            continue;
        }
        if (strchr("eEfgGaA", conv)) {
            double d;
            if (width) snprintf(hspec, sizeof hspec, "%%%dlf%%n", width);
            else snprintf(hspec, sizeof hspec, "%%lf%%n");
            if (sscanf(s, hspec, &d, &consumed) < 1) break;
            if (!suppress) {
                uint32_t dst = gr32(ap); ap += 4;
                if (lng) wrf64_(g_mem + dst, d); else wrf32_(g_mem + dst, (float)d);
                assigned++;
            }
            s += consumed;
            continue;
        }
        if (strchr("diuxXo", conv)) {
            long long v;
            char hc = conv == 'X' ? 'x' : conv;
            if (width) snprintf(hspec, sizeof hspec, "%%%dll%c%%n", width, hc);
            else snprintf(hspec, sizeof hspec, "%%ll%c%%n", hc);
            if (sscanf(s, hspec, &v, &consumed) < 1) break;
            if (!suppress) {
                uint32_t dst = gr32(ap); ap += 4;
                if (lng == 3) wr64_(g_mem + dst, (uint64_t)v);
                else if (shrt) gw16(dst, (uint16_t)v);
                else gw32(dst, (uint32_t)v);
                assigned++;
            }
            s += consumed;
            continue;
        }
        break;
    }
    return assigned;
}

static void m_sscanf(CPU* c) {
    RETURN_C(gscan(gstr(ARG(0)), gstr(ARG(1)), c->esp + 12));
}

/* ---------------------------------------------------------------- memory */
static void m_malloc(CPU* c) { RETURN_C(gmalloc(ARG(0))); }
static void m_calloc(CPU* c) { RETURN_C(gcalloc(ARG(0), ARG(1))); }
static void m_realloc(CPU* c) { RETURN_C(grealloc(ARG(0), ARG(1))); }
static void m_free(CPU* c) { gfree(ARG(0)); RET_C(); }
static void m_new(CPU* c) { RETURN_C(gmalloc(ARG(0))); }
static void m_memcpy(CPU* c) { memmove(G(ARG(0)), G(ARG(1)), ARG(2)); RETURN_C(ARG(0)); }
static void m_memset(CPU* c) { memset(G(ARG(0)), (int)ARG(1), ARG(2)); RETURN_C(ARG(0)); }
static void m_memcmp(CPU* c) { RETURN_C(memcmp(G(ARG(0)), G(ARG(1)), ARG(2))); }

/* ---------------------------------------------------------------- strings */
static void m_strcmp(CPU* c) { RETURN_C(strcmp(gstr(ARG(0)), gstr(ARG(1)))); }
static void m_strncmp(CPU* c) { RETURN_C(strncmp(gstr(ARG(0)), gstr(ARG(1)), ARG(2))); }
static void m__stricmp(CPU* c) { RETURN_C(strcasecmp(gstr(ARG(0)), gstr(ARG(1)))); }
static void m__strnicmp(CPU* c) { RETURN_C(strncasecmp(gstr(ARG(0)), gstr(ARG(1)), ARG(2))); }
static void m_strlen(CPU* c) { RETURN_C(strlen(gstr(ARG(0)))); }
static void m_strcpy(CPU* c) { strcpy((char*)G(ARG(0)), gstr(ARG(1))); RETURN_C(ARG(0)); }
static void m_strcat(CPU* c) { strcat((char*)G(ARG(0)), gstr(ARG(1))); RETURN_C(ARG(0)); }
static void m_strncpy(CPU* c) { strncpy((char*)G(ARG(0)), gstr(ARG(1)), ARG(2)); RETURN_C(ARG(0)); }
static void m_strchr(CPU* c) {
    const char* s = gstr(ARG(0));
    const char* r = strchr(s, (int)(ARG(1) & 0xFF));
    RETURN_C(r ? H2G(r) : 0);
}
static void m_strrchr(CPU* c) {
    const char* r = strrchr(gstr(ARG(0)), (int)(ARG(1) & 0xFF));
    RETURN_C(r ? H2G(r) : 0);
}
static void m_strstr(CPU* c) {
    const char* r = strstr(gstr(ARG(0)), gstr(ARG(1)));
    RETURN_C(r ? H2G(r) : 0);
}
static void m__strlwr(CPU* c) {
    for (char* p = (char*)G(ARG(0)); *p; p++) *p = (char)tolower((unsigned char)*p);
    RETURN_C(ARG(0));
}
static void m__strupr(CPU* c) {
    for (char* p = (char*)G(ARG(0)); *p; p++) *p = (char)toupper((unsigned char)*p);
    RETURN_C(ARG(0));
}
static __thread uint32_t t_strtok;
static void m_strtok(CPU* c) {
    uint32_t s = ARG(0);
    const char* delim = gstr(ARG(1));
    if (!s) s = t_strtok;
    if (!s) RETURN_C(0);
    while (gr8(s) && strchr(delim, gr8(s))) s++;
    if (!gr8(s)) { t_strtok = 0; RETURN_C(0); }
    uint32_t tok = s;
    while (gr8(s) && !strchr(delim, gr8(s))) s++;
    if (gr8(s)) { gw8(s, 0); t_strtok = s + 1; } else t_strtok = 0;
    RETURN_C(tok);
}
static void m_strtol(CPU* c) {
    const char* s = gstr(ARG(0));
    char* end;
    long v = strtol(s, &end, (int)ARG(2));
    if (ARG(1)) gw32(ARG(1), H2G(end));
    if (v > INT32_MAX) v = INT32_MAX;
    if (v < INT32_MIN) v = INT32_MIN;
    RETURN_C((uint32_t)(int32_t)v);
}
static void m_strtoul(CPU* c) {
    char* end;
    unsigned long v = strtoul(gstr(ARG(0)), &end, (int)ARG(2));
    if (ARG(1)) gw32(ARG(1), H2G(end));
    RETURN_C((uint32_t)v);
}
static void m_strtod(CPU* c) {
    char* end;
    double v = strtod(gstr(ARG(0)), &end);
    if (ARG(1)) gw32(ARG(1), H2G(end));
    RETURN_D(v);
}
static void m_atof(CPU* c) { RETURN_D(atof(gstr(ARG(0)))); }
static void m_atoi(CPU* c) { RETURN_C((uint32_t)atoi(gstr(ARG(0)))); }
static void m_atol(CPU* c) { RETURN_C((uint32_t)atoi(gstr(ARG(0)))); }
static void m_toupper(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 ? toupper(v) : v); }
static void m_tolower(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 ? tolower(v) : v); }
static void m_isalnum(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 && isalnum(v) ? 0x107 : 0); }
static void m_isspace(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 && isspace(v) ? 8 : 0); }
static void m_isalpha(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 && isalpha(v) ? 0x103 : 0); }
static void m_isdigit(CPU* c) { int v = (int)ARG(0); RETURN_C(v >= 0 && v < 128 && isdigit(v) ? 4 : 0); }
static uint32_t g_strerror_buf;
static void m_strerror(CPU* c) {
    if (!g_strerror_buf) g_strerror_buf = mem_low_alloc(128);
    snprintf((char*)G(g_strerror_buf), 128, "%s", strerror((int)ARG(0)));
    RETURN_C(g_strerror_buf);
}

/* ---------------------------------------------------------------- math */
static void m_sqrt(CPU* c) { RETURN_D(sqrt(ARGD(0))); }
static void m_sin(CPU* c) { RETURN_D(sin(ARGD(0))); }
static void m_cos(CPU* c) { RETURN_D(cos(ARGD(0))); }
static void m_tan(CPU* c) { RETURN_D(tan(ARGD(0))); }
static void m_atan(CPU* c) { RETURN_D(atan(ARGD(0))); }
static void m_atan2(CPU* c) { RETURN_D(atan2(ARGD(0), ARGD(2))); }
static void m_acos(CPU* c) { RETURN_D(acos(ARGD(0))); }
static void m_asin(CPU* c) { RETURN_D(asin(ARGD(0))); }
static void m_exp(CPU* c) { RETURN_D(exp(ARGD(0))); }
static void m_log(CPU* c) { RETURN_D(log(ARGD(0))); }
static void m_log10(CPU* c) { RETURN_D(log10(ARGD(0))); }
static void m_pow(CPU* c) { RETURN_D(pow(ARGD(0), ARGD(2))); }
static void m_fmod(CPU* c) { RETURN_D(fmod(ARGD(0), ARGD(2))); }
static void m_floor(CPU* c) { RETURN_D(floor(ARGD(0))); }
static void m_ceil(CPU* c) { RETURN_D(ceil(ARGD(0))); }
static void m_fabs(CPU* c) { RETURN_D(fabs(ARGD(0))); }
static void m__copysign(CPU* c) { RETURN_D(copysign(ARGD(0), ARGD(2))); }
static void m_ldexp(CPU* c) { RETURN_D(ldexp(ARGD(0), (int)ARG(2))); }
static void m_frexp(CPU* c) {
    int e;
    double m = frexp(ARGD(0), &e);
    gw32(ARG(2), (uint32_t)e);
    RETURN_D(m);
}
/* _CIxxx: operands on the x87 stack */
static void m__CIpow(CPU* c) { double y = fpop(c), x = fpop(c); fpush(c, pow(x, y)); RET_C(); }
static void m__CIfmod(CPU* c) { double y = fpop(c), x = fpop(c); fpush(c, fmod(x, y)); RET_C(); }
static void m__CIacos(CPU* c) { c->st[c->fpu_top] = acos(c->st[c->fpu_top]); RET_C(); }
static void m__CIasin(CPU* c) { c->st[c->fpu_top] = asin(c->st[c->fpu_top]); RET_C(); }
static void m__CIsqrt(CPU* c) { c->st[c->fpu_top] = sqrt(c->st[c->fpu_top]); RET_C(); }
static void m__CIatan2(CPU* c) { double y = fpop(c), x = fpop(c); fpush(c, atan2(x, y)); RET_C(); }
static void m__ftol(CPU* c) {
    double v = fpop(c);
    int64_t r = (v >= -9223372036854775808.0 && v < 9223372036854775808.0) ? (int64_t)v : INT64_MIN;
    c->eax = (uint32_t)r;
    c->edx = (uint32_t)((uint64_t)r >> 32);
    RET_C();
}

static uint32_t g_holdrand = 1;
static void m_rand(CPU* c) {
    g_holdrand = g_holdrand * 214013u + 2531011u;
    RETURN_C((g_holdrand >> 16) & 0x7FFF);
}
static void m_srand(CPU* c) { g_holdrand = ARG(0); RET_C(); }

/* qsort with a guest comparator */
static void gswap(uint32_t a, uint32_t b, uint32_t sz) {
    uint8_t tmp[256];
    while (sz) {
        uint32_t k = sz < sizeof tmp ? sz : (uint32_t)sizeof tmp;
        memcpy(tmp, G(a), k); memcpy(G(a), G(b), k); memcpy(G(b), tmp, k);
        a += k; b += k; sz -= k;
    }
}
static void gqsort(CPU* c, uint32_t base, int32_t lo, int32_t hi, uint32_t sz, uint32_t cmp) {
    while (lo < hi) {
        if (hi - lo < 8) {
            for (int32_t i = lo + 1; i <= hi; i++)
                for (int32_t j = i; j > lo && (int32_t)guest_call(c, cmp, 2, base + (uint32_t)(j - 1) * sz, base + (uint32_t)j * sz) > 0; j--)
                    gswap(base + (uint32_t)(j - 1) * sz, base + (uint32_t)j * sz, sz);
            return;
        }
        int32_t mid = lo + (hi - lo) / 2;
        gswap(base + (uint32_t)mid * sz, base + (uint32_t)hi * sz, sz);
        int32_t st = lo;
        for (int32_t i = lo; i < hi; i++) {
            if ((int32_t)guest_call(c, cmp, 2, base + (uint32_t)i * sz, base + (uint32_t)hi * sz) < 0) {
                gswap(base + (uint32_t)i * sz, base + (uint32_t)st * sz, sz);
                st++;
            }
        }
        gswap(base + (uint32_t)st * sz, base + (uint32_t)hi * sz, sz);
        if (st - lo < hi - st) { gqsort(c, base, lo, st - 1, sz, cmp); lo = st + 1; }
        else { gqsort(c, base, st + 1, hi, sz, cmp); hi = st - 1; }
    }
}
static void m_qsort(CPU* c) {
    uint32_t base = ARG(0), n = ARG(1), sz = ARG(2), cmp = ARG(3);
    if (n > 1) gqsort(c, base, 0, (int32_t)n - 1, sz, cmp);
    RET_C();
}

/* ---------------------------------------------------------------- time */
static void tm_from_guest(uint32_t p, struct tm* t) {
    memset(t, 0, sizeof *t);
    t->tm_sec = (int)gr32(p); t->tm_min = (int)gr32(p + 4); t->tm_hour = (int)gr32(p + 8);
    t->tm_mday = (int)gr32(p + 12); t->tm_mon = (int)gr32(p + 16); t->tm_year = (int)gr32(p + 20);
    t->tm_wday = (int)gr32(p + 24); t->tm_yday = (int)gr32(p + 28); t->tm_isdst = (int)gr32(p + 32);
}
static void m_localtime(CPU* c) {
    static uint32_t buf;
    if (!buf) buf = mem_low_alloc(36);
    time_t t = (time_t)(int32_t)gr32(ARG(0));
    struct tm tm;
    localtime_r(&t, &tm);
    int v[9] = {tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon, tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst};
    for (int i = 0; i < 9; i++) gw32(buf + 4 * (uint32_t)i, (uint32_t)v[i]);
    RETURN_C(buf);
}
static void m_time(CPU* c) {
    uint32_t t = (uint32_t)time(NULL);
    if (ARG(0)) gw32(ARG(0), t);
    RETURN_C(t);
}
static void m_strftime(CPU* c) {
    struct tm tm;
    tm_from_guest(ARG(3), &tm);
    RETURN_C(strftime((char*)G(ARG(0)), ARG(1), gstr(ARG(2)), &tm));
}

/* ---------------------------------------------------------------- files / dirs */
static void m__stat(CPU* c) {
    char host[1200];
    struct stat st;
    if (vfs_resolve(gstr(ARG(0)), host, sizeof host, false) != 0 || stat(host, &st) != 0) RETURN_C(-1);
    uint32_t p = ARG(1);
    memset(G(p), 0, 36);
    gw16(p + 6, (uint16_t)((S_ISDIR(st.st_mode) ? 0x4000 : 0x8000) | 0x180));
    gw16(p + 8, 1);
    gw32(p + 20, (uint32_t)st.st_size);
    gw32(p + 24, (uint32_t)st.st_atime); gw32(p + 28, (uint32_t)st.st_mtime); gw32(p + 32, (uint32_t)st.st_ctime);
    RETURN_C(0);
}
static void m__mkdir(CPU* c) {
    char host[1200];
    vfs_resolve(gstr(ARG(0)), host, sizeof host, true);
    RETURN_C(mkdir(host, 0755) == 0 ? 0 : -1);
}
static void m__rmdir(CPU* c) {
    char host[1200];
    if (vfs_resolve(gstr(ARG(0)), host, sizeof host, false) != 0) RETURN_C(-1);
    RETURN_C(rmdir(host) == 0 ? 0 : -1);
}
static void m_remove(CPU* c) {
    char host[1200];
    if (vfs_resolve(gstr(ARG(0)), host, sizeof host, false) != 0) RETURN_C(-1);
    RETURN_C(unlink(host) == 0 ? 0 : -1);
}
static void m__errno(CPU* c) {
    /* per thread: a slot in the TEB */
    RETURN_C(c->fs_base + 0xF00);
}

/* ---------------------------------------------------------------- CRT plumbing */
static void m__initterm(CPU* c) {
    for (uint32_t p = ARG(0); p < ARG(1); p += 4) {
        uint32_t fn = gr32(p);
        if (fn) guest_call(c, fn, 0);
    }
    RET_C();
}
#define MAX_ONEXIT 256
static uint32_t g_onexit[MAX_ONEXIT];
static int g_nonexit;
static void m__onexit(CPU* c) {
    if (g_nonexit < MAX_ONEXIT) g_onexit[g_nonexit++] = ARG(0);
    RETURN_C(ARG(0));
}
static void m___dllonexit(CPU* c) {
    if (g_nonexit < MAX_ONEXIT) g_onexit[g_nonexit++] = ARG(0);
    RETURN_C(ARG(0));
}
static void m_atexit(CPU* c) {
    if (g_nonexit < MAX_ONEXIT) g_onexit[g_nonexit++] = ARG(0);
    RETURN_C(0);
}
static void m_exit(CPU* c) {
    rt_log("exit(%d)", (int)ARG(0));
    plat_quit((int)ARG(0));
}
static void m__purecall(CPU* c) { (void)c; rt_fatal("pure virtual function call"); }
static void m_terminate(CPU* c) { (void)c; rt_fatal("terminate() called"); }
static void m__except_handler3(CPU* c) { (void)c; rt_fatal("SEH exception dispatch is not supported"); }
static void m___CxxFrameHandler(CPU* c) { (void)c; rt_fatal("C++ exception unwinding is not supported"); }
static void m__CxxThrowException(CPU* c) {
    rt_fatal("C++ exception thrown (object %08x, info %08x)", ARG(0), ARG(1));
}

static uint32_t make_adjust_fdiv(void) {
    static uint32_t p;
    if (!p) p = mem_low_alloc(4);
    return p;
}

#define m_memmove m_memcpy
#define MC(n) {"msvcrt.dll", #n, m_##n}
const HleExport hle_msvcrt[] = {
    {"msvcrt.dll", "??2@YAPAXI@Z", m_new}, {"msvcrt.dll", "??3@YAXPAX@Z", m_free},
    {"msvcrt.dll", "?terminate@@YAXXZ", m_terminate},
    MC(_CIacos), MC(_CIasin), MC(_CIfmod), MC(_CIpow), MC(_CIsqrt), MC(_CIatan2), MC(__CxxFrameHandler),
    MC(_CxxThrowException), MC(__dllonexit), MC(_copysign), MC(_errno), MC(_except_handler3), MC(_filelength),
    MC(_fileno), MC(_ftol), MC(_initterm), MC(_mkdir), MC(_onexit), MC(_purecall), MC(_rmdir), MC(_stat),
    MC(_stricmp), MC(_strlwr), MC(_strupr), MC(_strnicmp), MC(_vsnprintf), MC(acos), MC(asin), MC(atan),
    MC(atan2), MC(atexit), MC(atof), MC(atoi), MC(atol), MC(calloc), MC(ceil), MC(cos), MC(exit), MC(exp),
    MC(fabs), MC(fclose), MC(floor), MC(fmod), MC(fopen), MC(fprintf), MC(fputs), MC(fread), MC(free),
    MC(frexp), MC(fseek), MC(ftell), MC(fwrite), MC(getc), MC(isalnum), MC(isalpha), MC(isdigit), MC(isspace),
    MC(ldexp), MC(localtime), MC(log), MC(log10), MC(malloc), MC(memcmp), MC(memcpy), MC(memmove), MC(memset),
    MC(pow), MC(printf), MC(qsort), MC(rand), MC(realloc), MC(remove), MC(sin), MC(sprintf), MC(sqrt),
    MC(srand), MC(sscanf), MC(strcat), MC(strchr), MC(strcmp), MC(strcpy), MC(strerror), MC(strftime),
    MC(strlen), MC(strncmp), MC(strncpy), MC(strrchr), MC(strstr), MC(strtod), MC(strtok), MC(strtol),
    MC(strtoul), MC(tan), MC(time), MC(tolower), MC(toupper),
    {0},
};
const HleData hle_msvcrt_data[] = {
    {"msvcrt.dll", "_iob", make_iob},
    {"msvcrt.dll", "_adjust_fdiv", make_adjust_fdiv},
    {0},
};
