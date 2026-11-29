/* One-time adjustments of the user's game/usr/config.cfg for this port:
 *  - Direct3D 8 is not available: use the OpenGL renderer,
 *  - pick a resolution with the screen's aspect ratio on first start.
 * The original file is kept as config.cfg.orig. */
#include "platform.h"
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char* read_all(const char* p, long* n) {
    FILE* f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = malloc((size_t)*n + 1);
    *n = (long)fread(b, 1, (size_t)*n, f);
    b[*n] = 0;
    fclose(f);
    return b;
}

/* replace the value of `uset <key> "<value>"` */
static char* set_var(char* cfg, const char* key, const char* val) {
    char pat[64];
    snprintf(pat, sizeof pat, "uset %s \"", key);
    char* p = strstr(cfg, pat);
    if (!p) {
        size_t l = strlen(cfg);
        char* n = malloc(l + strlen(pat) + strlen(val) + 4);
        sprintf(n, "%s\n%s%s\"\n", cfg, pat, val);
        free(cfg);
        return n;
    }
    char* vs = p + strlen(pat);
    char* ve = strchr(vs, '"');
    if (!ve) return cfg;
    size_t pre = (size_t)(vs - cfg), post = strlen(ve);
    char* n = malloc(pre + strlen(val) + post + 1);
    memcpy(n, cfg, pre);
    strcpy(n + pre, val);
    strcat(n, ve);
    free(cfg);
    return n;
}

void config_fix(void) {
    char path[1200], orig[1300], marker[1200];
    if (vfs_resolve("C:\\HardTruck\\game\\usr\\config.cfg", path, sizeof path, false) != 0) {
        rt_log("config.cfg not found - the game will create defaults");
        return;
    }
    long n;
    char* cfg = read_all(path, &n);
    if (!cfg) return;
    snprintf(marker, sizeof marker, "%s/config_done", g_save_dir);
    struct stat st;
    bool first = stat(marker, &st) != 0;
    bool changed = false;
    if (strstr(cfg, "uset r_device \"dx8\"")) { cfg = set_var(cfg, "r_device", "gl"); changed = true; }
    if (first) {
        int sw, sh;
        plat_screen_size(&sw, &sh);
        if (sw < sh) { int t = sw; sw = sh; sh = t; }
        int h = sh < 720 ? sh : 720;
        int w = (int)((long)h * sw / sh) & ~7;
        char mode[32];
        const char* env = getenv("RT_MODE");
        if (env) snprintf(mode, sizeof mode, "%s", env);
        else snprintf(mode, sizeof mode, "%dx%dx32", w, h);
        cfg = set_var(cfg, "r_mode", mode);
        cfg = set_var(cfg, "gl_fullscreen", "1");
        changed = true;
        rt_log("config: first start, r_mode %s", mode);
    }
    if (changed) {
        snprintf(orig, sizeof orig, "%s.orig", path);
        if (stat(orig, &st) != 0) rename(path, orig);
        FILE* f = fopen(path, "wb");
        if (f) { fputs(cfg, f); fclose(f); }
        rt_log("config: updated %s (original kept as config.cfg.orig)", path);
    }
    FILE* m = fopen(marker, "w");
    if (m) fclose(m);
    free(cfg);
}
