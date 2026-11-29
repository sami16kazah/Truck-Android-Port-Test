/* Placeholder used when the build has no recompiled game code (e.g. public CI
 * without access to the game binaries). The app then explains what is missing. */
#include "recomp.h"
const RecompFunc g_recomp_funcs[] = {{0, 0}};
const uint32_t g_recomp_nfuncs = 0;
const HleImport g_hle_imports[] = {{0, 0, 0}};
const uint32_t g_hle_nimports = 0;
HleFn g_hle_fn[1];
const HleFn g_hle_stub[] = {0};
const RecompModule g_recomp_modules[] = {{0, 0, 0, 0, 0, 0}};
const uint32_t g_recomp_nmodules = 0;
