/* Windows path -> host path.
 *   C:\HardTruck\...  -> g_game_dir/...   (case-insensitive lookup)
 *   any other path    -> g_save_dir/drive_c/...
 * Relative paths are resolved against the emulated current directory.
 */
#include "rt.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

char g_game_dir[1024];
char g_save_dir[1024];
static char g_cwd[MAX_PATH_W] = "C:\\HardTruck";
static pthread_mutex_t g_cwd_lock = PTHREAD_MUTEX_INITIALIZER;
#define GAME_ROOT "C:\\HARDTRUCK"

const char* vfs_getcwd(void) { return g_cwd; }

/* normalise to an absolute upper-drive Windows path with single backslashes */
static void normalise(const char* in, char* out, size_t n) {
    char tmp[MAX_PATH_W * 2];
    if (in[0] && in[1] == ':') {
        snprintf(tmp, sizeof tmp, "%s", in);
    } else if (in[0] == '\\' || in[0] == '/') {
        snprintf(tmp, sizeof tmp, "C:%s", in);
    } else {
        pthread_mutex_lock(&g_cwd_lock);
        snprintf(tmp, sizeof tmp, "%s\\%s", g_cwd, in);
        pthread_mutex_unlock(&g_cwd_lock);
    }
    /* split components, handle . and .. */
    char* comps[128];
    int nc = 0;
    char drive = (char)(tmp[0] & ~0x20);
    char* s = tmp + 2;
    for (char* p = s; *p; p++)
        if (*p == '/') *p = '\\';
    char* sv = NULL;
    char* tok = strtok_r(s, "\\", &sv);
    while (tok && nc < 128) {
        if (!strcmp(tok, ".")) {
        } else if (!strcmp(tok, "..")) {
            if (nc) nc--;
        } else {
            comps[nc++] = tok;
        }
        tok = strtok_r(NULL, "\\", &sv);
    }
    size_t o = (size_t)snprintf(out, n, "%c:", drive);
    for (int i = 0; i < nc && o < n; i++) o += (size_t)snprintf(out + o, n - o, "\\%s", comps[i]);
    if (nc == 0 && o < n) snprintf(out + o, n - o, "\\");
}

/* find a directory entry ignoring case; returns 0 if found */
static int ci_lookup(const char* dir, const char* name, char* found, size_t n) {
    DIR* d = opendir(dir[0] ? dir : ".");
    if (!d) return -1;
    struct dirent* e;
    int r = -1;
    while ((e = readdir(d))) {
        if (!strcasecmp(e->d_name, name)) {
            snprintf(found, n, "%s", e->d_name);
            r = 0;
            break;
        }
    }
    closedir(d);
    return r;
}

/* map a host-relative path component list case-insensitively below root */
static int resolve_below(const char* root, const char* rel, char* out, size_t n, bool for_create) {
    char cur[2048];
    snprintf(cur, sizeof cur, "%s", root);
    char buf[MAX_PATH_W];
    snprintf(buf, sizeof buf, "%s", rel);
    char* save = NULL;
    char* tok = strtok_r(buf, "\\", &save);
    int missing = 0;
    while (tok) {
        char* next = strtok_r(NULL, "\\", &save);
        char cand[2048];
        snprintf(cand, sizeof cand, "%s/%s", cur, tok);
        struct stat st;
        if (missing || stat(cand, &st) == 0) {
            snprintf(cur, sizeof cur, "%s", cand);
        } else {
            char real[512];
            if (ci_lookup(cur, tok, real, sizeof real) == 0) {
                size_t cl = strlen(cur);
                snprintf(cur + cl, sizeof cur - cl, "/%s", real);
            } else {
                if (!for_create || next) {
                    if (!for_create) {
                        snprintf(out, n, "%s", cand);
                        return -1;
                    }
                }
                missing = 1;
                snprintf(cur, sizeof cur, "%s", cand);
            }
        }
        tok = next;
    }
    snprintf(out, n, "%s", cur);
    return missing && !for_create ? -1 : 0;
}

int vfs_resolve(const char* winpath, char* out, size_t outsz, bool for_create) {
    if (!winpath || !winpath[0]) return -1;
    char norm[MAX_PATH_W];
    normalise(winpath, norm, sizeof norm);
    size_t gl = strlen(GAME_ROOT);
    if (!strncasecmp(norm, GAME_ROOT, gl) && (norm[gl] == '\\' || norm[gl] == 0)) {
        const char* rel = norm[gl] ? norm + gl + 1 : "";
        return resolve_below(g_game_dir, rel, out, outsz, for_create);
    }
    char root[1100];
    snprintf(root, sizeof root, "%s/drive_%c", g_save_dir, (char)(norm[0] | 0x20));
    mkdir(root, 0755);
    return resolve_below(root, norm + 3, out, outsz, for_create);
}

int vfs_chdir(const char* winpath) {
    char norm[MAX_PATH_W];
    normalise(winpath, norm, sizeof norm);
    pthread_mutex_lock(&g_cwd_lock);
    snprintf(g_cwd, sizeof g_cwd, "%s", norm);
    size_t l = strlen(g_cwd);
    if (l > 3 && g_cwd[l - 1] == '\\') g_cwd[l - 1] = 0;
    pthread_mutex_unlock(&g_cwd_lock);
    return 0;
}

void vfs_fullpath(const char* winpath, char* out, size_t n) {
    normalise(winpath, out, n);
}
