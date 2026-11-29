/* Entry point: set up the guest machine and run prism3d.exe's recompiled code. */
#include "platform.h"
#include "rt.h"
#include <SDL.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void config_fix(void);
void crash_install(void);
void crash_thread_init(void);

static bool file_exists(const char* dir, const char* name) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    struct stat st;
    return stat(p, &st) == 0;
}

static int game_main(int argc, char** argv);

typedef struct { int argc; char** argv; } MainArgs;
static int game_thread(void* p) {
    MainArgs* a = p;
    return game_main(a->argc, a->argv);
}

int main(int argc, char** argv) {
    /* Each guest call is a native C call, so deep game recursion needs more
     * native stack than Android gives the SDL thread (about 1 MB). */
    MainArgs a = {argc, argv};
    SDL_Thread* t = SDL_CreateThreadWithStackSize(game_thread, "game", (size_t)64 << 20, &a);
    if (!t) return game_main(argc, argv);
    int rc = 0;
    SDL_WaitThread(t, &rc);
    return rc;
}

static int game_main(int argc, char** argv) {
    crash_install();
    crash_thread_init();
    const char* dir = NULL;
#ifdef __ANDROID__
    dir = SDL_AndroidGetExternalStoragePath();
    (void)argc; (void)argv;
#else
    dir = argc > 1 ? argv[1] : getenv("TRUCK_GAME_DIR");
    if (!dir) dir = ".";
#endif
    snprintf(g_game_dir, sizeof g_game_dir, "%s", dir);
    snprintf(g_save_dir, sizeof g_save_dir, "%s/port", dir);
    mkdir(g_save_dir, 0755);
    g_trace_hle = getenv("RT_TRACE") ? atoi(getenv("RT_TRACE")) : 0;
    rt_log("Hard Truck port runtime (built " __DATE__ " " __TIME__ ") - game dir: %s", g_game_dir);

    plat_init();
    if (!file_exists(g_game_dir, "prism3d.exe") || !file_exists(g_game_dir, "game")) {
        char msg[1600];
        snprintf(msg, sizeof msg,
                 "Game files not found.\n\nCopy the contents of your \"18 Wheels of Steel Hard Truck\" "
                 "install folder (prism3d.exe, data.zipfs, game/, sys/ ...) to:\n\n%s", g_game_dir);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Hard Truck", msg, NULL);
        rt_log("%s", msg);
        return 1;
    }
    if (g_recomp_nmodules == 0) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Hard Truck",
            "This build contains no recompiled game code.\nBuild it with your own game files (see README).", NULL);
        return 1;
    }
    config_fix();
    mem_init();
    dispatch_init();
    CPU* c = cpu_new_thread(4u << 20);
    c->thread_id = 0x100;
    cpu_set_current(c);
    vfs_chdir("C:\\HardTruck");
    loader_init();
    if (getenv("RT_CRASHTEST")) *(volatile uint32_t*)(g_mem + 4) = 1;   /* debug: test the crash report */
    loader_run_exe(c);
    plat_quit((int)c->eax);
    return 0;
}
