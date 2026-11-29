/* kernel32.dll */
#include "rt.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define INVALID_HANDLE 0xFFFFFFFFu
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_FILE_EXISTS 80
#define ERROR_ALREADY_EXISTS 183
#define ERROR_ENVVAR_NOT_FOUND 203

static void set_err(CPU* c, uint32_t e) { c->last_error = e; }
static uint32_t errno_to_win(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    default: return 31;
    }
}

/* ---------------------------------------------------------------- time helpers */
static uint64_t unix_to_filetime(time_t t, long nsec) {
    return ((uint64_t)t + 11644473600ull) * 10000000ull + (uint64_t)(nsec / 100);
}
static void write_systemtime(uint32_t p, const struct tm* tm, int ms) {
    gw16(p + 0, (uint16_t)(tm->tm_year + 1900));
    gw16(p + 2, (uint16_t)(tm->tm_mon + 1));
    gw16(p + 4, (uint16_t)tm->tm_wday);
    gw16(p + 6, (uint16_t)tm->tm_mday);
    gw16(p + 8, (uint16_t)tm->tm_hour);
    gw16(p + 10, (uint16_t)tm->tm_min);
    gw16(p + 12, (uint16_t)tm->tm_sec);
    gw16(p + 14, (uint16_t)ms);
}
static void k_GetLocalTime(CPU* c) {
    struct timeval tv; gettimeofday(&tv, NULL);
    struct tm tm; time_t t = tv.tv_sec; localtime_r(&t, &tm);
    write_systemtime(ARG(0), &tm, (int)(tv.tv_usec / 1000));
    RET_STD(1);
}
static void k_GetSystemTime(CPU* c) {
    struct timeval tv; gettimeofday(&tv, NULL);
    struct tm tm; time_t t = tv.tv_sec; gmtime_r(&t, &tm);
    write_systemtime(ARG(0), &tm, (int)(tv.tv_usec / 1000));
    RET_STD(1);
}
static void k_FileTimeToLocalFileTime(CPU* c) {
    gw32(ARG(1), gr32(ARG(0))); gw32(ARG(1) + 4, gr32(ARG(0) + 4));
    RETURN_STD(1, 2);
}
static void k_FileTimeToSystemTime(CPU* c) {
    uint64_t ft = (uint64_t)gr32(ARG(0)) | ((uint64_t)gr32(ARG(0) + 4) << 32);
    time_t t = (time_t)(ft / 10000000ull - 11644473600ull);
    struct tm tm; gmtime_r(&t, &tm);
    write_systemtime(ARG(1), &tm, (int)((ft / 10000) % 1000));
    RETURN_STD(1, 2);
}
static void k_GetTimeZoneInformation(CPU* c) {
    memset(G(ARG(0)), 0, 172);
    RETURN_STD(0, 1);
}
static void k_GetTickCount(CPU* c) { RETURN_STD(plat_ticks_ms(), 0); }
static void k_QueryPerformanceCounter(CPU* c) {
    uint64_t v = (uint64_t)(plat_time_s() * 1e6);
    gw32(ARG(0), (uint32_t)v); gw32(ARG(0) + 4, (uint32_t)(v >> 32));
    RETURN_STD(1, 1);
}
static void k_QueryPerformanceFrequency(CPU* c) {
    gw32(ARG(0), 1000000); gw32(ARG(0) + 4, 0);
    RETURN_STD(1, 1);
}
static void k_Sleep(CPU* c) { plat_sleep_ms(ARG(0)); RET_STD(1); }

/* ---------------------------------------------------------------- files */
typedef struct { int fd; char path[1024]; } FileH;

static uint32_t std_handle(int which) {
    static uint32_t h[3];
    if (!h[which]) {
        FileH* f = calloc(1, sizeof *f);
        f->fd = which;
        h[which] = handle_new(H_STD, f);
    }
    return h[which];
}

static FileH* file_of(uint32_t h) {
    HandleEnt* e = handle_get(h, 0);
    if (!e || (e->type != H_FILE && e->type != H_STD)) return NULL;
    return (FileH*)e->p;
}

static void k_CreateFileA(CPU* c) {
    const char* name = gstr(ARG(0));
    uint32_t access = ARG(1), disp = ARG(4);
    char host[1200];
    bool create = disp != 3 && disp != 5;
    if (vfs_resolve(name, host, sizeof host, create) != 0 && !create) {
        set_err(c, ERROR_FILE_NOT_FOUND);
        if (g_trace_hle) rt_log("CreateFileA(%s) -> not found", name);
        RETURN_STD(INVALID_HANDLE, 7);
    }
    int fl = 0;
    bool wr = access & 0x40000000u, rd = (access & 0x80000000u) || !wr;
    fl = rd && wr ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
    switch (disp) {
    case 1: fl |= O_CREAT | O_EXCL; break;
    case 2: fl |= O_CREAT | O_TRUNC; break;
    case 4: fl |= O_CREAT; break;
    case 5: fl |= O_TRUNC; break;
    }
    struct stat st;
    bool existed = stat(host, &st) == 0;
    if (existed && S_ISDIR(st.st_mode)) { set_err(c, ERROR_ACCESS_DENIED); RETURN_STD(INVALID_HANDLE, 7); }
    int fd = open(host, fl, 0644);
    if (fd < 0) {
        set_err(c, errno_to_win(errno));
        if (g_trace_hle) rt_log("CreateFileA(%s) -> %s", name, strerror(errno));
        RETURN_STD(INVALID_HANDLE, 7);
    }
    FileH* f = calloc(1, sizeof *f);
    f->fd = fd;
    snprintf(f->path, sizeof f->path, "%s", host);
    set_err(c, existed && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    RETURN_STD(handle_new(H_FILE, f), 7);
}

static void k_ReadFile(CPU* c) {
    FileH* f = file_of(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), pread_ = ARG(3);
    if (!f) { set_err(c, ERROR_INVALID_HANDLE); RETURN_STD(0, 5); }
    ssize_t r = n ? read(f->fd, G(buf), n) : 0;
    if (r < 0) { set_err(c, errno_to_win(errno)); if (pread_) gw32(pread_, 0); RETURN_STD(0, 5); }
    if (pread_) gw32(pread_, (uint32_t)r);
    RETURN_STD(1, 5);
}

static void k_WriteFile(CPU* c) {
    FileH* f = file_of(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), pw = ARG(3);
    if (!f) { set_err(c, ERROR_INVALID_HANDLE); RETURN_STD(0, 5); }
    ssize_t r;
    if (f->fd == 1 || f->fd == 2) {
        { int l_ = (int)n; const char* s_ = (const char*)G(buf); while (l_ && (s_[l_-1] == '\n' || s_[l_-1] == '\r')) l_--; if (l_) rt_log("[game] %.*s", l_, s_); }
        r = n;
    } else {
        r = write(f->fd, G(buf), n);
    }
    if (r < 0) { set_err(c, errno_to_win(errno)); RETURN_STD(0, 5); }
    if (pw) gw32(pw, (uint32_t)r);
    RETURN_STD(1, 5);
}

static void k_SetFilePointer(CPU* c) {
    FileH* f = file_of(ARG(0));
    int64_t d = (int32_t)ARG(1);
    uint32_t phigh = ARG(2), method = ARG(3);
    if (phigh) d = (int64_t)(((uint64_t)gr32(phigh) << 32) | ARG(1));
    if (!f) { set_err(c, ERROR_INVALID_HANDLE); RETURN_STD(0xFFFFFFFFu, 4); }
    off_t r = lseek(f->fd, (off_t)d, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { set_err(c, 131); RETURN_STD(0xFFFFFFFFu, 4); }
    if (phigh) gw32(phigh, (uint32_t)((uint64_t)r >> 32));
    set_err(c, 0);
    RETURN_STD((uint32_t)r, 4);
}

static void k_SetEndOfFile(CPU* c) {
    FileH* f = file_of(ARG(0));
    if (!f) RETURN_STD(0, 1);
    off_t p = lseek(f->fd, 0, SEEK_CUR);
    RETURN_STD(ftruncate(f->fd, p) == 0, 1);
}

static void k_FlushFileBuffers(CPU* c) { RETURN_STD(1, 1); }

static void k_GetFileType(CPU* c) {
    HandleEnt* e = handle_get(ARG(0), 0);
    if (!e) RETURN_STD(0, 1);
    RETURN_STD(e->type == H_STD ? 2 : 1, 1);
}

static void k_GetFileInformationByHandle(CPU* c) {
    FileH* f = file_of(ARG(0));
    uint32_t p = ARG(1);
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0) RETURN_STD(0, 2);
    memset(G(p), 0, 52);
    gw32(p, S_ISDIR(st.st_mode) ? 0x10 : 0x20);
    uint64_t ft = unix_to_filetime(st.st_mtime, 0);
    for (int k = 0; k < 3; k++) { gw32(p + 4 + 8 * k, (uint32_t)ft); gw32(p + 8 + 8 * k, (uint32_t)(ft >> 32)); }
    gw32(p + 28, 0x1234);
    gw32(p + 32, (uint32_t)((uint64_t)st.st_size >> 32));
    gw32(p + 36, (uint32_t)st.st_size);
    gw32(p + 40, 1);
    gw32(p + 48, (uint32_t)st.st_ino);
    RETURN_STD(1, 2);
}

static void k_GetStdHandle(CPU* c) {
    int32_t w = (int32_t)ARG(0);
    RETURN_STD(std_handle(w == -10 ? 0 : w == -11 ? 1 : 2), 1);
}
static void k_SetStdHandle(CPU* c) { RETURN_STD(1, 2); }
static void k_PeekNamedPipe(CPU* c) { RETURN_STD(0, 6); }

/* find files */
typedef struct { char dir[1024]; char pat[260]; DIR* d; } FindH;

static bool wild_match(const char* p, const char* s) {
    if (!strcmp(p, "*.*") || !strcmp(p, "*")) return true;
    while (*p) {
        if (*p == '*') {
            p++;
            if (!*p) return true;
            for (; *s; s++) if (wild_match(p, s)) return true;
            return false;
        }
        if (!*s) return false;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s)) return false;
        p++; s++;
    }
    /* "name.*" matches "name" */
    return *s == 0;
}

static bool find_fill(FindH* fh, uint32_t out) {
    struct dirent* e;
    while ((e = readdir(fh->d))) {
        if (!wild_match(fh->pat, e->d_name)) continue;
        char full[1400];
        snprintf(full, sizeof full, "%s/%s", fh->dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        memset(G(out), 0, 320);
        gw32(out, S_ISDIR(st.st_mode) ? 0x10 : 0x20);
        uint64_t ft = unix_to_filetime(st.st_mtime, 0);
        for (int k = 0; k < 3; k++) { gw32(out + 4 + 8 * k, (uint32_t)ft); gw32(out + 8 + 8 * k, (uint32_t)(ft >> 32)); }
        gw32(out + 28, (uint32_t)((uint64_t)st.st_size >> 32));
        gw32(out + 32, (uint32_t)st.st_size);
        snprintf((char*)G(out + 44), 260, "%s", e->d_name);
        return true;
    }
    return false;
}

static void k_FindFirstFileA(CPU* c) {
    const char* pat = gstr(ARG(0));
    uint32_t out = ARG(1);
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", pat);
    for (char* p = tmp; *p; p++) if (*p == '/') *p = '\\';
    char* slash = strrchr(tmp, '\\');
    const char* fpat = slash ? slash + 1 : tmp;
    char dirw[1024];
    if (slash) { *slash = 0; snprintf(dirw, sizeof dirw, "%s", tmp[0] ? tmp : "\\"); }
    else snprintf(dirw, sizeof dirw, ".");
    FindH* fh = calloc(1, sizeof *fh);
    snprintf(fh->pat, sizeof fh->pat, "%s", fpat);
    if (vfs_resolve(dirw, fh->dir, sizeof fh->dir, false) != 0 || !(fh->d = opendir(fh->dir))) {
        free(fh);
        set_err(c, ERROR_PATH_NOT_FOUND);
        RETURN_STD(INVALID_HANDLE, 2);
    }
    if (!find_fill(fh, out)) {
        closedir(fh->d); free(fh);
        set_err(c, ERROR_FILE_NOT_FOUND);
        RETURN_STD(INVALID_HANDLE, 2);
    }
    RETURN_STD(handle_new(H_FIND, fh), 2);
}

static void k_FindNextFileA(CPU* c) {
    HandleEnt* e = handle_get(ARG(0), H_FIND);
    if (!e) RETURN_STD(0, 2);
    if (!find_fill(e->p, ARG(1))) { set_err(c, ERROR_NO_MORE_FILES); RETURN_STD(0, 2); }
    RETURN_STD(1, 2);
}

static void k_FindClose(CPU* c) {
    HandleEnt* e = handle_get(ARG(0), H_FIND);
    if (!e) RETURN_STD(0, 1);
    FindH* fh = e->p;
    closedir(fh->d); free(fh);
    handle_free(ARG(0));
    RETURN_STD(1, 1);
}

static void k_CreateDirectoryA(CPU* c) {
    char host[1200];
    vfs_resolve(gstr(ARG(0)), host, sizeof host, true);
    if (mkdir(host, 0755) != 0) { set_err(c, errno_to_win(errno)); RETURN_STD(0, 2); }
    RETURN_STD(1, 2);
}

static void k_DeleteFileA(CPU* c) {
    char host[1200];
    if (vfs_resolve(gstr(ARG(0)), host, sizeof host, false) != 0 || unlink(host) != 0) {
        set_err(c, ERROR_FILE_NOT_FOUND);
        RETURN_STD(0, 1);
    }
    RETURN_STD(1, 1);
}

static void k_GetDriveTypeA(CPU* c) { RETURN_STD(3, 1); }

static void k_SetCurrentDirectoryA(CPU* c) {
    vfs_chdir(gstr(ARG(0)));
    RETURN_STD(1, 1);
}

static void k_GetCurrentDirectoryA(CPU* c) {
    uint32_t n = ARG(0), buf = ARG(1);
    const char* cwd = vfs_getcwd();
    uint32_t l = (uint32_t)strlen(cwd);
    if (n <= l) RETURN_STD(l + 1, 2);
    memcpy(G(buf), cwd, l + 1);
    RETURN_STD(l, 2);
}

static void k_GetFullPathNameA(CPU* c) {
    uint32_t n = ARG(1), buf = ARG(2), fpart = ARG(3);
    char full[1024];
    vfs_fullpath(gstr(ARG(0)), full, sizeof full);
    uint32_t l = (uint32_t)strlen(full);
    if (n <= l) RETURN_STD(l + 1, 4);
    memcpy(G(buf), full, l + 1);
    if (fpart) {
        char* s = strrchr(full, '\\');
        gw32(fpart, buf + (uint32_t)(s ? s + 1 - full : 0));
    }
    RETURN_STD(l, 4);
}

static void k_CloseHandle(CPU* c) {
    uint32_t h = ARG(0);
    HandleEnt* e = handle_get(h, 0);
    if (!e) RETURN_STD(0, 1);
    if (e->type == H_FILE) {
        FileH* f = e->p;
        close(f->fd);
        free(f);
        handle_free(h);
    } else if (e->type == H_STD) {
        /* keep */
    } else {
        /* events/threads: keep the object alive, threads may still reference it */
        handle_free(h);
    }
    RETURN_STD(1, 1);
}

/* ---------------------------------------------------------------- sync objects */
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    bool signaled, manual;
} Event;

typedef struct {
    pthread_t th;
    pthread_mutex_t m;
    pthread_cond_t cv;
    bool done;
    uint32_t code, start, param;
    CPU* cpu;
} Thread;

static void abs_deadline(struct timespec* ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

static void k_CreateEventA(CPU* c) {
    Event* e = calloc(1, sizeof *e);
    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->cv, NULL);
    e->manual = ARG(1) != 0;
    e->signaled = ARG(2) != 0;
    RETURN_STD(handle_new(H_EVENT, e), 4);
}

static void k_SetEvent(CPU* c) {
    HandleEnt* h = handle_get(ARG(0), H_EVENT);
    if (!h) RETURN_STD(0, 1);
    Event* e = h->p;
    pthread_mutex_lock(&e->m);
    e->signaled = true;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    RETURN_STD(1, 1);
}

/* used by the DirectSound mixer thread */
uint32_t k32_set_event(uint32_t handle) {
    HandleEnt* h = handle_get(handle, H_EVENT);
    if (!h) return 0;
    Event* e = h->p;
    pthread_mutex_lock(&e->m);
    e->signaled = true;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    return 1;
}

static void k_ResetEvent(CPU* c) {
    HandleEnt* h = handle_get(ARG(0), H_EVENT);
    if (!h) RETURN_STD(0, 1);
    Event* e = h->p;
    pthread_mutex_lock(&e->m);
    e->signaled = false;
    pthread_mutex_unlock(&e->m);
    RETURN_STD(1, 1);
}

uint32_t k32_wait_one(uint32_t handle, uint32_t ms) {
    HandleEnt* h = handle_get(handle, 0);
    if (!h) return 0xFFFFFFFFu;
    struct timespec ts;
    if (ms != 0xFFFFFFFFu) abs_deadline(&ts, ms);
    if (h->type == H_EVENT) {
        Event* e = h->p;
        pthread_mutex_lock(&e->m);
        int r = 0;
        while (!e->signaled && r == 0)
            r = ms == 0xFFFFFFFFu ? pthread_cond_wait(&e->cv, &e->m) : pthread_cond_timedwait(&e->cv, &e->m, &ts);
        bool ok = e->signaled;
        if (ok && !e->manual) e->signaled = false;
        pthread_mutex_unlock(&e->m);
        return ok ? 0 : 0x102;
    }
    if (h->type == H_THREAD) {
        Thread* t = h->p;
        pthread_mutex_lock(&t->m);
        int r = 0;
        while (!t->done && r == 0)
            r = ms == 0xFFFFFFFFu ? pthread_cond_wait(&t->cv, &t->m) : pthread_cond_timedwait(&t->cv, &t->m, &ts);
        bool ok = t->done;
        pthread_mutex_unlock(&t->m);
        return ok ? 0 : 0x102;
    }
    return 0;
}

static void k_WaitForSingleObject(CPU* c) {
    RETURN_STD(k32_wait_one(ARG(0), ARG(1)), 2);
}

void crash_thread_init(void);
static void* thread_main(void* p) {
    Thread* t = p;
    crash_thread_init();
    cpu_set_current(t->cpu);
    uint32_t r = guest_call(t->cpu, t->start, 1, t->param);
    pthread_mutex_lock(&t->m);
    t->done = true;
    t->code = r;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    return NULL;
}

static void k_CreateThread(CPU* c) {
    Thread* t = calloc(1, sizeof *t);
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->start = ARG(2);
    t->param = ARG(3);
    t->cpu = cpu_new_thread(ARG(1));
    uint32_t h = handle_new(H_THREAD, t);
    if (ARG(5)) gw32(ARG(5), t->cpu->thread_id);
    rt_log("CreateThread start=%s tid=%u", rt_func_name(t->start), t->cpu->thread_id);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16 << 20);   /* recompiled code is stack hungry */
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t->th, &at, thread_main, t);
    pthread_attr_destroy(&at);
    RETURN_STD(h, 6);
}

static void k_SetThreadPriority(CPU* c) { RETURN_STD(1, 2); }
static void k_GetCurrentThreadId(CPU* c) { RETURN_STD(c->thread_id, 0); }
static void k_GetCurrentThread(CPU* c) { RETURN_STD(0xFFFFFFFEu, 0); }
static void k_GetCurrentProcess(CPU* c) { RETURN_STD(0xFFFFFFFFu, 0); }
static void k_GetCurrentProcessId(CPU* c) { RETURN_STD(0x1000, 0); }

/* critical sections: the guest struct stores an index into a host mutex table */
#define MAX_CS 4096
static pthread_mutex_t g_cs[MAX_CS];
static int g_ncs = 1;
static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;
#define CS_MAGIC 0xC5000000u

static pthread_mutex_t* cs_get(uint32_t p) {
    uint32_t v = gr32(p + 16);   /* SpinCount field holds our id */
    if ((v & 0xFF000000u) != CS_MAGIC) {
        pthread_mutex_lock(&g_cs_lock);
        v = gr32(p + 16);
        if ((v & 0xFF000000u) != CS_MAGIC) {
            if (g_ncs >= MAX_CS) rt_fatal("too many critical sections");
            int id = g_ncs++;
            pthread_mutexattr_t a;
            pthread_mutexattr_init(&a);
            pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
            pthread_mutex_init(&g_cs[id], &a);
            pthread_mutexattr_destroy(&a);
            v = CS_MAGIC | (uint32_t)id;
            gw32(p + 16, v);
        }
        pthread_mutex_unlock(&g_cs_lock);
    }
    return &g_cs[v & 0xFFFFFF];
}

static void k_InitializeCriticalSection(CPU* c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 24);
    gw32(p + 4, 0xFFFFFFFFu);  /* LockCount */
    cs_get(p);
    RET_STD(1);
}
static void k_DeleteCriticalSection(CPU* c) { RET_STD(1); }
static void k_EnterCriticalSection(CPU* c) {
    uint32_t p = ARG(0);
    pthread_mutex_lock(cs_get(p));
    gw32(p + 8, gr32(p + 8) + 1);     /* RecursionCount */
    gw32(p + 12, c->thread_id);       /* OwningThread */
    RET_STD(1);
}
static void k_LeaveCriticalSection(CPU* c) {
    uint32_t p = ARG(0);
    uint32_t rc = gr32(p + 8);
    gw32(p + 8, rc ? rc - 1 : 0);
    if (rc <= 1) gw32(p + 12, 0);
    pthread_mutex_unlock(cs_get(p));
    RET_STD(1);
}

static void k_InterlockedIncrement(CPU* c) {
    RETURN_STD(__atomic_add_fetch((uint32_t*)G(ARG(0)), 1u, __ATOMIC_SEQ_CST), 1);
}
static void k_InterlockedDecrement(CPU* c) {
    RETURN_STD(__atomic_sub_fetch((uint32_t*)G(ARG(0)), 1u, __ATOMIC_SEQ_CST), 1);
}
static void k_InterlockedExchange(CPU* c) {
    RETURN_STD(__atomic_exchange_n((uint32_t*)G(ARG(0)), ARG(1), __ATOMIC_SEQ_CST), 2);
}

/* TLS: slots live in the TEB like on Windows */
static uint64_t g_tls_used;
static void k_TlsAlloc(CPU* c) {
    for (int i = 0; i < 64; i++) {
        if (!(__atomic_fetch_or(&g_tls_used, 1ull << i, __ATOMIC_SEQ_CST) & (1ull << i)))
            RETURN_STD(i, 0);
    }
    RETURN_STD(0xFFFFFFFFu, 0);
}
static void k_TlsFree(CPU* c) {
    uint32_t i = ARG(0);
    if (i < 64) __atomic_fetch_and(&g_tls_used, ~(1ull << i), __ATOMIC_SEQ_CST);
    RETURN_STD(1, 1);
}
static void k_TlsGetValue(CPU* c) {
    uint32_t i = ARG(0);
    c->last_error = 0;
    RETURN_STD(i < 64 ? gr32(c->fs_base + 0xE10 + 4 * i) : 0, 1);
}
static void k_TlsSetValue(CPU* c) {
    uint32_t i = ARG(0);
    if (i >= 64) RETURN_STD(0, 2);
    gw32(c->fs_base + 0xE10 + 4 * i, ARG(1));
    RETURN_STD(1, 2);
}

/* ---------------------------------------------------------------- memory */
static void k_HeapCreate(CPU* c) { RETURN_STD(handle_new(H_HEAP, NULL), 3); }
static void k_GetProcessHeap(CPU* c) {
    static uint32_t h;
    if (!h) h = handle_new(H_HEAP, NULL);
    RETURN_STD(h, 0);
}
static void k_HeapDestroy(CPU* c) { RETURN_STD(1, 1); }
static void k_HeapAlloc(CPU* c) {
    uint32_t flags = ARG(1), n = ARG(2);
    uint32_t p = (flags & 8) ? gcalloc(1, n) : gmalloc(n);
    RETURN_STD(p, 3);
}
static void k_HeapFree(CPU* c) { gfree(ARG(2)); RETURN_STD(1, 3); }
static void k_HeapSize(CPU* c) { RETURN_STD(ARG(2) ? gmsize(ARG(2)) : 0xFFFFFFFFu, 3); }
static void k_HeapReAlloc(CPU* c) {
    uint32_t flags = ARG(1), p = ARG(2), n = ARG(3);
    uint32_t old = gmsize(p);
    if (flags & 0x10) { /* HEAP_REALLOC_IN_PLACE_ONLY */
        RETURN_STD(0, 4);
    }
    uint32_t q = grealloc(p, n);
    if (q && (flags & 8) && n > old) memset(G(q + old), 0, n - old);
    RETURN_STD(q, 4);
}

static void k_VirtualAlloc(CPU* c) {
    uint32_t addr = ARG(0), size = ARG(1), type = ARG(2);
    uint32_t r = gvalloc(addr, size);
    if (!r && addr && !(type & 0x2000)) r = addr;  /* commit inside foreign region */
    if (g_trace_hle) rt_log("VirtualAlloc(%08x, %u, %x) -> %08x", addr, size, type, r);
    if (!r) set_err(c, 8);
    RETURN_STD(r, 4);
}
static void k_VirtualFree(CPU* c) {
    uint32_t addr = ARG(0), type = ARG(2);
    if (type & 0x8000) RETURN_STD(gvfree(addr), 3);
    RETURN_STD(1, 3);
}
static void k_VirtualQuery(CPU* c) {
    uint32_t addr = ARG(0), p = ARG(1);
    uint32_t base, size;
    bool committed;
    memset(G(p), 0, 28);
    for (uint32_t m = 0; m < g_recomp_nmodules; m++) {
        const RecompModule* md = &g_recomp_modules[m];
        if (addr >= md->base && addr < md->base + md->size) {
            gw32(p, addr & ~0xFFFu); gw32(p + 4, md->base); gw32(p + 8, 0x80);
            gw32(p + 12, md->base + md->size - (addr & ~0xFFFu)); gw32(p + 16, 0x1000);
            gw32(p + 20, 0x80); gw32(p + 24, 0x1000000);
            RETURN_STD(28, 3);
        }
    }
    if (gvquery(addr, &base, &size, &committed)) {
        gw32(p, addr & ~0xFFFu); gw32(p + 4, base); gw32(p + 8, 4);
        gw32(p + 12, base + size - (addr & ~0xFFFu));
        gw32(p + 16, committed ? 0x1000 : 0x10000); gw32(p + 20, committed ? 4 : 1); gw32(p + 24, 0x20000);
    } else {
        /* low memory / stacks: committed read-write */
        gw32(p, addr & ~0xFFFu); gw32(p + 4, addr & ~0xFFFFu); gw32(p + 8, 4);
        gw32(p + 12, 0x1000); gw32(p + 16, 0x1000); gw32(p + 20, 4); gw32(p + 24, 0x20000);
    }
    RETURN_STD(28, 3);
}
static void k_IsBadWritePtr(CPU* c) { RETURN_STD(0, 2); }
static void k_IsBadReadPtr(CPU* c) { RETURN_STD(0, 2); }

static void k_GlobalMemoryStatus(CPU* c) {
    uint32_t p = ARG(0);
    gw32(p, 32);
    gw32(p + 4, 25);
    gw32(p + 8, 1024u << 20);      /* total phys */
    gw32(p + 12, 900u << 20);      /* avail phys */
    gw32(p + 16, 2048u << 20);     /* page file */
    gw32(p + 20, 1800u << 20);
    gw32(p + 24, 2047u << 20);     /* virtual */
    gw32(p + 28, 1900u << 20);
    RET_STD(1);
}

/* ---------------------------------------------------------------- modules */
static void k_GetModuleHandleA(CPU* c) {
    uint32_t n = ARG(0);
    RETURN_STD(n ? loader_module_handle(gstr(n)) : g_recomp_modules[0].base, 1);
}
static void k_LoadLibraryA(CPU* c) {
    const char* n = gstr(ARG(0));
    uint32_t h = loader_module_handle(n);
    rt_log("LoadLibraryA(%s) -> %08x", n, h);
    if (!h) set_err(c, 126);
    RETURN_STD(h, 1);
}
static void k_FreeLibrary(CPU* c) { RETURN_STD(1, 1); }
static void k_GetProcAddress(CPU* c) {
    uint32_t h = ARG(0), n = ARG(1);
    uint32_t r = n < 0x10000 ? loader_get_proc(h, NULL, (int)n) : loader_get_proc(h, gstr(n), -1);
    if (g_trace_hle || !r) rt_log("GetProcAddress(%08x, %s) -> %08x", h, n < 0x10000 ? "#ord" : gstr(n), r);
    RETURN_STD(r, 2);
}
static void k_GetModuleFileNameA(CPU* c) {
    uint32_t h = ARG(0), buf = ARG(1), n = ARG(2);
    const char* p = loader_module_path(h);
    if (!p || !n) RETURN_STD(0, 3);
    uint32_t l = (uint32_t)strlen(p);
    if (l >= n) l = n - 1;
    memcpy(G(buf), p, l);
    gw8(buf + l, 0);
    RETURN_STD(l, 3);
}
static void k_DisableThreadLibraryCalls(CPU* c) { RETURN_STD(1, 1); }

/* ---------------------------------------------------------------- process / env */
static uint32_t g_cmdline;
static void k_GetCommandLineA(CPU* c) {
    if (!g_cmdline) g_cmdline = mem_low_strdup("\"C:\\HardTruck\\prism3d.exe\"");
    RETURN_STD(g_cmdline, 0);
}
static void k_GetStartupInfoA(CPU* c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 68);
    gw32(p, 68);
    RET_STD(1);
}

static char* g_env[64];
static int g_nenv;
static pthread_mutex_t g_env_lock = PTHREAD_MUTEX_INITIALIZER;

static const char* env_get(const char* name) {
    size_t l = strlen(name);
    for (int i = 0; i < g_nenv; i++)
        if (!strncasecmp(g_env[i], name, l) && g_env[i][l] == '=') return g_env[i] + l + 1;
    return NULL;
}
static void env_set(const char* name, const char* val) {
    pthread_mutex_lock(&g_env_lock);
    size_t l = strlen(name);
    for (int i = 0; i < g_nenv; i++) {
        if (!strncasecmp(g_env[i], name, l) && g_env[i][l] == '=') {
            free(g_env[i]);
            if (val) { g_env[i] = malloc(l + strlen(val) + 2); sprintf(g_env[i], "%s=%s", name, val); }
            else g_env[i] = g_env[--g_nenv];
            pthread_mutex_unlock(&g_env_lock);
            return;
        }
    }
    if (val && g_nenv < 64) {
        g_env[g_nenv] = malloc(l + strlen(val) + 2);
        sprintf(g_env[g_nenv++], "%s=%s", name, val);
    }
    pthread_mutex_unlock(&g_env_lock);
}

static void k_GetEnvironmentStrings(CPU* c) {
    static uint32_t blk;
    if (!blk) {
        blk = mem_low_alloc(64);
        const char* s = "WINDIR=C:\\WINDOWS";
        memcpy(G(blk), s, strlen(s) + 1);
    }
    RETURN_STD(blk, 0);
}
static void k_GetEnvironmentStringsW(CPU* c) {
    static uint32_t blk;
    if (!blk) {
        blk = mem_low_alloc(128);
        const char* s = "WINDIR=C:\\WINDOWS";
        for (size_t i = 0; i <= strlen(s); i++) gw16(blk + 2 * (uint32_t)i, (uint8_t)s[i]);
    }
    RETURN_STD(blk, 0);
}
static void k_FreeEnvironmentStrings(CPU* c) { RETURN_STD(1, 1); }
static void k_GetEnvironmentVariableA(CPU* c) {
    const char* v = env_get(gstr(ARG(0)));
    uint32_t buf = ARG(1), n = ARG(2);
    if (!v) { set_err(c, ERROR_ENVVAR_NOT_FOUND); RETURN_STD(0, 3); }
    uint32_t l = (uint32_t)strlen(v);
    if (l >= n) RETURN_STD(l + 1, 3);
    memcpy(G(buf), v, l + 1);
    RETURN_STD(l, 3);
}
static void k_SetEnvironmentVariableA(CPU* c) {
    env_set(gstr(ARG(0)), gstr(ARG(1)));
    RETURN_STD(1, 2);
}
static void k_SetEnvironmentVariableW(CPU* c) {
    char n[256], v[1024];
    uint32_t pn = ARG(0), pv = ARG(1);
    int i = 0;
    for (; i < 255 && gr16(pn + 2 * (uint32_t)i); i++) n[i] = (char)gr16(pn + 2 * (uint32_t)i);
    n[i] = 0;
    if (pv) {
        for (i = 0; i < 1023 && gr16(pv + 2 * (uint32_t)i); i++) v[i] = (char)gr16(pv + 2 * (uint32_t)i);
        v[i] = 0;
    }
    env_set(n, pv ? v : NULL);
    RETURN_STD(1, 2);
}

static void k_GetVersion(CPU* c) { RETURN_STD(0x0A280105u, 0); }
static void k_GetVersionExA(CPU* c) {
    uint32_t p = ARG(0);
    gw32(p + 4, 5); gw32(p + 8, 1); gw32(p + 12, 2600); gw32(p + 16, 2);
    snprintf((char*)G(p + 20), 128, "Service Pack 3");
    RETURN_STD(1, 1);
}
static void k_SetHandleCount(CPU* c) { RETURN_STD(ARG(0), 1); }
static void k_GetLastError(CPU* c) { RETURN_STD(c->last_error, 0); }
static void k_SetLastError(CPU* c) { c->last_error = ARG(0); RET_STD(1); }
static void k_SetUnhandledExceptionFilter(CPU* c) { RETURN_STD(0, 1); }
static void k_UnhandledExceptionFilter(CPU* c) { RETURN_STD(1, 1); }
static void k_OutputDebugStringA(CPU* c) { rt_log("[debug] %s", gstr(ARG(0))); RET_STD(1); }
static void k_ExitProcess(CPU* c) {
    rt_log("ExitProcess(%d)", (int)ARG(0));
    plat_quit((int)ARG(0));
}
static void k_TerminateProcess(CPU* c) {
    rt_log("TerminateProcess(%d)", (int)ARG(1));
    plat_quit((int)ARG(1));
}
static void k_RaiseException(CPU* c) {
    uint32_t code = ARG(0);
    if (code == 0x406D1388u) RET_STD(4);  /* thread naming */
    if (code == 0xE06D7363u) {
        uint32_t args = ARG(3);
        rt_fatal("C++ exception thrown (object %08x, type info %08x) - exceptions are not supported yet",
                 args ? gr32(args + 4) : 0, args ? gr32(args + 8) : 0);
    }
    rt_fatal("RaiseException(%08x)", code);
}
static void k_RtlUnwind(CPU* c) { RET_STD(4); }
static void k_FormatMessageA(CPU* c) {
    uint32_t flags = ARG(0), buf = ARG(4), n = ARG(5);
    char msg[64];
    snprintf(msg, sizeof msg, "error %u\r\n", ARG(2));
    uint32_t l = (uint32_t)strlen(msg);
    if (flags & 0x100) {  /* ALLOCATE_BUFFER */
        uint32_t p = gmalloc(l + 1);
        memcpy(G(p), msg, l + 1);
        gw32(buf, p);
    } else {
        if (n <= l) l = n ? n - 1 : 0;
        memcpy(G(buf), msg, l);
        gw8(buf + l, 0);
    }
    RETURN_STD(l, 7);
}
static void k_GetSystemInfo(CPU* c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 36);
    gw32(p + 4, 4096); gw32(p + 8, 0x10000); gw32(p + 12, 0x7FFEFFFF); gw32(p + 16, 1);
    gw32(p + 20, 1); gw32(p + 24, 586); gw32(p + 28, 0x10000); gw16(p + 32, 6); gw16(p + 34, 0x0803);
    RET_STD(1);
}
static void k_IsProcessorFeaturePresent(CPU* c) { RETURN_STD(0, 1); }
static void k_IsDebuggerPresent(CPU* c) { RETURN_STD(0, 0); }

/* ---------------------------------------------------------------- strings / locale */
static void k_GetACP(CPU* c) { RETURN_STD(1252, 0); }
static void k_GetOEMCP(CPU* c) { RETURN_STD(437, 0); }
static void k_GetCPInfo(CPU* c) {
    uint32_t p = ARG(1);
    memset(G(p), 0, 20);
    gw32(p, 1); gw8(p + 4, '?');
    RETURN_STD(1, 2);
}
static void k_MultiByteToWideChar(CPU* c) {
    uint32_t src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t sn = (int32_t)ARG(3);
    uint32_t len = sn < 0 ? (uint32_t)strlen(gstr(src)) + 1 : (uint32_t)sn;
    if (!dn) RETURN_STD(len, 6);
    uint32_t n = len < dn ? len : dn;
    for (uint32_t i = 0; i < n; i++) gw16(dst + 2 * i, gr8(src + i));
    RETURN_STD(n, 6);
}
static void k_WideCharToMultiByte(CPU* c) {
    uint32_t src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t sn = (int32_t)ARG(3);
    uint32_t len = 0;
    if (sn < 0) { while (gr16(src + 2 * len)) len++; len++; }
    else len = (uint32_t)sn;
    if (!dn) RETURN_STD(len, 8);
    uint32_t n = len < dn ? len : dn;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t w = gr16(src + 2 * i);
        gw8(dst + i, w < 256 ? (uint8_t)w : '?');
    }
    RETURN_STD(n, 8);
}
static uint16_t ctype1(unsigned ch) {
    uint16_t t = 0;
    if (ch < 128) {
        if (isupper((int)ch)) t |= 0x1;
        if (islower((int)ch)) t |= 0x2;
        if (isdigit((int)ch)) t |= 0x4;
        if (isspace((int)ch)) t |= 0x8;
        if (ispunct((int)ch)) t |= 0x10;
        if (iscntrl((int)ch)) t |= 0x20;
        if (ch == ' ' || ch == '\t') t |= 0x40;
        if (isxdigit((int)ch)) t |= 0x80;
        if (isalpha((int)ch)) t |= 0x100;
    } else if (ch >= 0xC0 && ch != 0xD7 && ch != 0xF7) {
        t |= 0x100 | (ch < 0xE0 ? 0x1 : 0x2);
    } else {
        t |= 0x10;
    }
    return t;
}
static void k_GetStringTypeA(CPU* c) {
    uint32_t src = ARG(2), out = ARG(4);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen(gstr(src)) + 1;
    for (int32_t i = 0; i < n; i++) gw16(out + 2 * (uint32_t)i, ctype1(gr8(src + (uint32_t)i)));
    RETURN_STD(1, 5);
}
static void k_GetStringTypeW(CPU* c) {
    uint32_t src = ARG(1), out = ARG(3);
    int32_t n = (int32_t)ARG(2);
    if (n < 0) { n = 0; while (gr16(src + 2 * (uint32_t)n)) n++; n++; }
    for (int32_t i = 0; i < n; i++) gw16(out + 2 * (uint32_t)i, ctype1(gr16(src + 2 * (uint32_t)i)));
    RETURN_STD(1, 4);
}
static unsigned map_case(unsigned ch, uint32_t flags) {
    if (flags & 0x100) return ch < 128 ? (unsigned)tolower((int)ch) : (ch >= 0xC0 && ch < 0xDF && ch != 0xD7 ? ch + 32 : ch);
    if (flags & 0x200) return ch < 128 ? (unsigned)toupper((int)ch) : (ch >= 0xE0 && ch < 0xFF && ch != 0xF7 ? ch - 32 : ch);
    return ch;
}
static void k_LCMapStringA(CPU* c) {
    uint32_t flags = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen(gstr(src)) + 1;
    if (!dn) RETURN_STD(n, 6);
    uint32_t k = (uint32_t)n < dn ? (uint32_t)n : dn;
    for (uint32_t i = 0; i < k; i++) gw8(dst + i, (uint8_t)map_case(gr8(src + i), flags));
    RETURN_STD(k, 6);
}
static void k_LCMapStringW(CPU* c) {
    uint32_t flags = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) { n = 0; while (gr16(src + 2 * (uint32_t)n)) n++; n++; }
    if (!dn) RETURN_STD(n, 6);
    uint32_t k = (uint32_t)n < dn ? (uint32_t)n : dn;
    for (uint32_t i = 0; i < k; i++) gw16(dst + 2 * i, (uint16_t)map_case(gr16(src + 2 * i), flags));
    RETURN_STD(k, 6);
}
static void k_CompareStringA(CPU* c) {
    uint32_t flags = ARG(1), a = ARG(2), b = ARG(4);
    int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    if (na < 0) na = (int32_t)strlen(gstr(a));
    if (nb < 0) nb = (int32_t)strlen(gstr(b));
    int32_t n = na < nb ? na : nb;
    for (int32_t i = 0; i < n; i++) {
        unsigned x = gr8(a + (uint32_t)i), y = gr8(b + (uint32_t)i);
        if (flags & 1) { x = map_case(x, 0x100); y = map_case(y, 0x100); }
        if (x != y) RETURN_STD(x < y ? 1 : 3, 6);
    }
    RETURN_STD(na == nb ? 2 : na < nb ? 1 : 3, 6);
}
static void k_CompareStringW(CPU* c) {
    uint32_t flags = ARG(1), a = ARG(2), b = ARG(4);
    int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    if (na < 0) { na = 0; while (gr16(a + 2 * (uint32_t)na)) na++; }
    if (nb < 0) { nb = 0; while (gr16(b + 2 * (uint32_t)nb)) nb++; }
    int32_t n = na < nb ? na : nb;
    for (int32_t i = 0; i < n; i++) {
        unsigned x = gr16(a + 2 * (uint32_t)i), y = gr16(b + 2 * (uint32_t)i);
        if (flags & 1) { x = map_case(x, 0x100); y = map_case(y, 0x100); }
        if (x != y) RETURN_STD(x < y ? 1 : 3, 6);
    }
    RETURN_STD(na == nb ? 2 : na < nb ? 1 : 3, 6);
}
static void k_lstrlenA(CPU* c) { RETURN_STD(ARG(0) ? strlen(gstr(ARG(0))) : 0, 1); }

#define K(n) {"kernel32.dll", #n, k_##n}
const HleExport hle_kernel32[] = {
    K(CloseHandle), K(CompareStringA), K(CompareStringW), K(CreateDirectoryA), K(CreateEventA),
    K(CreateFileA), K(CreateThread), K(DeleteCriticalSection), K(DeleteFileA), K(DisableThreadLibraryCalls),
    K(EnterCriticalSection), K(ExitProcess), K(FileTimeToLocalFileTime), K(FileTimeToSystemTime),
    K(FindClose), K(FindFirstFileA), K(FindNextFileA), K(FlushFileBuffers), K(FormatMessageA),
    {"kernel32.dll", "FreeEnvironmentStringsA", k_FreeEnvironmentStrings},
    {"kernel32.dll", "FreeEnvironmentStringsW", k_FreeEnvironmentStrings},
    K(FreeLibrary), K(GetACP), K(GetCPInfo), K(GetCommandLineA), K(GetCurrentDirectoryA),
    K(GetCurrentProcess), K(GetCurrentProcessId), K(GetCurrentThread), K(GetCurrentThreadId), K(GetDriveTypeA),
    K(GetEnvironmentStrings), {"kernel32.dll", "GetEnvironmentStringsA", k_GetEnvironmentStrings},
    K(GetEnvironmentStringsW), K(GetEnvironmentVariableA), K(GetFileInformationByHandle),
    K(GetFileType), K(GetFullPathNameA), K(GetLastError), K(GetLocalTime), K(GetModuleFileNameA),
    K(GetModuleHandleA), K(GetOEMCP), K(GetProcAddress), K(GetProcessHeap), K(GetStartupInfoA), K(GetStdHandle),
    K(GetStringTypeA), K(GetStringTypeW), K(GetSystemInfo), K(GetSystemTime), K(GetTickCount),
    K(GetTimeZoneInformation), K(GetVersion), K(GetVersionExA), K(GlobalMemoryStatus), K(HeapAlloc),
    K(HeapCreate), K(HeapDestroy), K(HeapFree), K(HeapReAlloc), K(HeapSize),
    K(InitializeCriticalSection), K(InterlockedDecrement), K(InterlockedExchange), K(InterlockedIncrement),
    K(IsBadReadPtr), K(IsBadWritePtr), K(IsDebuggerPresent), K(IsProcessorFeaturePresent),
    K(LCMapStringA), K(LCMapStringW), K(LeaveCriticalSection), K(LoadLibraryA),
    K(MultiByteToWideChar), K(OutputDebugStringA), K(PeekNamedPipe), K(QueryPerformanceCounter),
    K(QueryPerformanceFrequency), K(RaiseException), K(ReadFile), K(ResetEvent), K(RtlUnwind),
    K(SetCurrentDirectoryA), K(SetEndOfFile), K(SetEnvironmentVariableA), K(SetEnvironmentVariableW),
    K(SetEvent), K(SetFilePointer), K(SetHandleCount), K(SetLastError), K(SetStdHandle),
    K(SetThreadPriority), K(SetUnhandledExceptionFilter), K(Sleep), K(TerminateProcess), K(TlsAlloc),
    K(TlsFree), K(TlsGetValue), K(TlsSetValue), K(UnhandledExceptionFilter), K(VirtualAlloc),
    K(VirtualFree), K(VirtualQuery), K(WaitForSingleObject), K(WideCharToMultiByte), K(WriteFile),
    K(lstrlenA),
    {0},
};
