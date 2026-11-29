/* Native crash reporting: write what we know to port.log, then hand the
 * signal to the previous handler (Android's debuggerd writes a tombstone). */
#define _GNU_SOURCE
#include "rt.h"
#include <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

void rt_log_raw(const char* line);   /* core.c: no locks, for signal handlers */

static const int g_sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
static struct sigaction g_old[32];
static volatile sig_atomic_t g_in_crash;

static void crash_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void crash_log(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log_raw(buf);
}

static void describe(const char* what, uintptr_t pc) {
    Dl_info di;
    if (pc && dladdr((void*)pc, &di) && di.dli_fname) {
        const char* base = strrchr(di.dli_fname, '/');
        base = base ? base + 1 : di.dli_fname;
        crash_log("  %s %s+0x%lx%s%s", what, base, (unsigned long)(pc - (uintptr_t)di.dli_fbase),
             di.dli_sname ? " " : "", di.dli_sname ? di.dli_sname : "");
    } else {
        crash_log("  %s %p", what, (void*)pc);
    }
}

static void handler(int sig, siginfo_t* si, void* ctx) {
    if (g_in_crash++) {   /* fault while reporting: give up quietly */
        sigaction(sig, &g_old[sig], NULL);
        return;
    }
    ucontext_t* uc = ctx;
    uintptr_t pc = 0, lr = 0, fp = 0;
#if defined(__aarch64__)
    pc = uc->uc_mcontext.pc;
    lr = uc->uc_mcontext.regs[30];
    fp = uc->uc_mcontext.regs[29];
#elif defined(__x86_64__)
    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
#endif
    uintptr_t fa = (uintptr_t)si->si_addr;
    crash_log("CRASH: signal %d (%s), code %d, uptime %.1f s", sig, strsignal(sig), si->si_code, plat_time_s());
    if (g_mem && fa >= (uintptr_t)g_mem && fa < (uintptr_t)g_mem + ((uintptr_t)1 << 32) + 0x10000)
        crash_log("  fault address: guest %08x", (unsigned)(fa - (uintptr_t)g_mem));
    else
        crash_log("  fault address: %p", (void*)fa);
    describe("pc", pc);
    describe("lr", lr);
    /* frame-pointer chain of host frames */
    for (int i = 0; i < 24 && fp && !(fp & 7); i++) {
        uintptr_t* f = (uintptr_t*)fp;
        uintptr_t next = f[0], ret = f[1];
        describe("at", ret);
        if (next <= fp) break;
        fp = next;
    }
    CPU* c = cpu_current();
    if (c) {
        crash_log("  guest thread %u: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x",
             c->thread_id, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
        /* return addresses into game code on the guest stack (state of the last call) */
        int n = 0;
        uint32_t top = c->fs_base ? gr32(c->fs_base + 4) : c->esp;
        for (uint32_t i = 0; i < 1024 && n < 20 && c->esp > 0x10000 && c->esp < 0xFFFF0000u; i++) {
            if (c->esp + 4 * i + 4 > top) break;
            uint32_t v = gr32(c->esp + 4 * i);
            for (uint32_t m = 0; m < g_recomp_nmodules; m++) {
                const RecompModule* md = &g_recomp_modules[m];
                if (v > md->base && v < md->base + md->size) {
                    crash_log("  guest [esp+%03x] %s+%x", 4 * i, md->name, v - md->base);
                    n++;
                    break;
                }
            }
        }
    }
    crash_log("  (please send this log; the offsets are resolved against the build's symbols)");
    /* let the original handler (debuggerd on Android) run */
    sigaction(sig, &g_old[sig], NULL);
    if (sig == SIGABRT) raise(sig);
}

void crash_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < sizeof g_sigs / sizeof g_sigs[0]; i++)
        sigaction(g_sigs[i], &sa, &g_old[g_sigs[i]]);
}

/* per thread: report even if the native stack overflowed */
void crash_thread_init(void) {
    stack_t ss;
    ss.ss_size = 64 * 1024;
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    if (ss.ss_sp) sigaltstack(&ss, NULL);
}
