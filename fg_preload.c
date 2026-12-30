#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*UnityPluginLoadFn)(void* interfaces);
typedef void* (*DlsymFn)(void* handle, const char* symbol);

static DlsymFn real_dlsym(void)
{
    static DlsymFn fn = NULL;
    if (!fn)
    {
        fn = (DlsymFn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        if (!fn)
            fn = (DlsymFn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
    }
    return fn;
}

#define MAX_SLOTS 8
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UnityPluginLoadFn g_orig[MAX_SLOTS];
static char g_names[MAX_SLOTS][256];
static int g_slot_count = 0;
static atomic_int g_bootstrapped = 0;
static void* g_fg_handle = NULL;

static void bootstrap_framegen(void* interfaces, const char* via_plugin)
{
    if (atomic_exchange(&g_bootstrapped, 1) != 0)
        return;

    const char* explicit_path = getenv("RETOOLED_FG_SO");
    char path[PATH_MAX];
    if (explicit_path && explicit_path[0] != '\0')
    {
        snprintf(path, sizeof(path), "%s", explicit_path);
    }
    else
    {
        char exe[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n <= 0)
            return;
        exe[n] = '\0';
        char* slash = strrchr(exe, '/');
        if (!slash)
            return;
        *slash = '\0';
        snprintf(path, sizeof(path), "%s/KSP_Data/Plugins/x86_64/Retooled.FrameGeneration.Native.so", exe);
    }

    dlerror();
    void* mod = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!mod)
    {
        fprintf(stderr, "[fg_preload] dlopen(%s) failed: %s\n", path, dlerror());
        return;
    }
    g_fg_handle = mod;
    DlsymFn sym = real_dlsym();
    UnityPluginLoadFn fg_load = sym ? (UnityPluginLoadFn)sym(mod, "UnityPluginLoad") : NULL;
    if (!fg_load)
    {
        fprintf(stderr, "[fg_preload] UnityPluginLoad not found in %s\n", path);
        return;
    }
    fprintf(stderr, "[fg_preload] Bootstrapping %s (via %s)\n", path, via_plugin ? via_plugin : "unknown");
    fflush(stderr);
    fg_load(interfaces);
}

static void dispatch_slot(int slot, void* interfaces)
{
    if (g_orig[slot])
        g_orig[slot](interfaces);
    bootstrap_framegen(interfaces, g_names[slot]);
}

static void tramp_0(void* p) { dispatch_slot(0, p); }
static void tramp_1(void* p) { dispatch_slot(1, p); }
static void tramp_2(void* p) { dispatch_slot(2, p); }
static void tramp_3(void* p) { dispatch_slot(3, p); }
static void tramp_4(void* p) { dispatch_slot(4, p); }
static void tramp_5(void* p) { dispatch_slot(5, p); }
static void tramp_6(void* p) { dispatch_slot(6, p); }
static void tramp_7(void* p) { dispatch_slot(7, p); }

static UnityPluginLoadFn g_tramps[MAX_SLOTS] = {
    tramp_0, tramp_1, tramp_2, tramp_3,
    tramp_4, tramp_5, tramp_6, tramp_7
};

void* dlsym(void* handle, const char* symbol)
{
    DlsymFn next = real_dlsym();
    if (!next)
        return NULL;

    void* result = next(handle, symbol);
    if (!result || !symbol || strcmp(symbol, "UnityPluginLoad") != 0)
        return result;

    if (handle == g_fg_handle || atomic_load(&g_bootstrapped) != 0)
        return result;

    Dl_info info;
    const char* fname = (dladdr(result, &info) != 0 && info.dli_fname) ? info.dli_fname : "";
    if (strstr(fname, "Retooled.FrameGeneration.Native") != NULL)
        return result;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_slot_count; ++i)
    {
        if (g_orig[i] == (UnityPluginLoadFn)result)
        {
            pthread_mutex_unlock(&g_lock);
            return (void*)g_tramps[i];
        }
    }
    if (g_slot_count < MAX_SLOTS)
    {
        int slot = g_slot_count++;
        g_orig[slot] = (UnityPluginLoadFn)result;
        snprintf(g_names[slot], sizeof(g_names[slot]), "%s", fname);
        pthread_mutex_unlock(&g_lock);
        return (void*)g_tramps[slot];
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}
