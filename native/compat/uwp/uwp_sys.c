/*
 * xbased — the Xbox build's (XBASED_UWP) app: its folders, its start (uwp.h),
 * and the few system functions the program's libraries import that an app
 * may not (defined here with their __imp_ pointers, as in uwp_fs.c): a
 * missing import stops the app from loading at all.
 */
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"

#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <initguid.h>
#include <windows.applicationmodel.core.h>
#include <windows.ui.core.h>
#include <windows.system.userprofile.h>

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "native/core/nc.h"

#define UWP_OVERRIDE(name)                                                                                            \
    void *__imp_##name = (void *)uwp_##name;                                                                          \
    __asm__(".text\n.globl " #name "\n.p2align 4\n" #name ":\n\tjmp *__imp_" #name "(%rip)\n");

/* ------------------------------------------- the imports an app lacks */

/* (libc++'s thread::hardware_concurrency) */
static DWORD WINAPI uwp_GetActiveProcessorCount(WORD group)
{
    (void)group;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return si.dwNumberOfProcessors;
}
UWP_OVERRIDE(GetActiveProcessorCount)

/* (the crash report's stack walk, fault_win.c) */
static BOOL WINAPI uwp_IsBadReadPtr(const void *p, UINT_PTR n)
{
    const uint8_t *a = (const uint8_t *)p, *end = a + n;
    if (!n) {
        return FALSE;
    }
    if (!p || end < a) {
        return TRUE;
    }
    while (a < end) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery(a, &m, sizeof(m)) || m.State != MEM_COMMIT ||
            (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !m.Protect) {
            return TRUE;
        }
        a = (const uint8_t *)m.BaseAddress + m.RegionSize;
    }
    return FALSE;
}
UWP_OVERRIDE(IsBadReadPtr)

/* ------------------------------------------------------------ WinRT */

/* the few interfaces used, by hand (IInspectable's six first) */
typedef struct Insp Insp;
typedef struct {
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(Insp *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *AddRef)(Insp *);
    ULONG(STDMETHODCALLTYPE *Release)(Insp *);
    void *GetIids, *GetRuntimeClassName, *GetTrustLevel;
    void *m[8];     /* the interface's own */
} InspVtbl;
struct Insp {
    const InspVtbl *v;
};

/* Windows.ApplicationModel.Core.ICoreApplicationExit */
static const GUID k_iid_exit = {0xcf86461d, 0x261e, 0x4b72, {0x9a, 0xcd, 0x44, 0xed, 0x2a, 0xce, 0x6a, 0x29}};

static Insp *core_app(const GUID *iid)
{
    static const wchar_t name[] = L"Windows.ApplicationModel.Core.CoreApplication";
    HSTRING_HEADER hh;
    HSTRING hs;
    if (FAILED(WindowsCreateStringReference(name, (UINT32)(sizeof(name) / sizeof(name[0]) - 1), &hh, &hs))) {
        return NULL;
    }
    Insp *f = NULL;
    if (FAILED(RoGetActivationFactory(hs, iid, (void **)&f))) {
        return NULL;
    }
    return f;
}

void uwp_exit(void)
{
    Insp *e = core_app(&k_iid_exit);
    if (e) {
        ((HRESULT(STDMETHODCALLTYPE *)(Insp *))e->v->m[0])(e);    /* Exit */
        e->v->Release(e);
    }
}

bool uwp_restart(void)
{
    __x_ABI_CWindows_CApplicationModel_CCore_CICoreApplication3 *a =
        (void *)core_app(&IID___x_ABI_CWindows_CApplicationModel_CCore_CICoreApplication3);
    __FIAsyncOperation_1_AppRestartFailureReason *op = NULL;
    HRESULT hr = a ? a->lpVtbl->RequestRestartAsync(a, NULL, &op) : E_NOINTERFACE;
    if (SUCCEEDED(hr) && op) {
        /* it ends this process; an answer is why it didn't */
        IAsyncInfo *i = NULL;
        AsyncStatus st = Started;
        hr = op->lpVtbl->QueryInterface(op, &IID_IAsyncInfo, (void **)&i);
        for (int n = 0; n < 500 && i && st == Started; n++) {
            SDL_PumpEvents();
            SDL_Delay(10);
            i->lpVtbl->get_Status(i, &st);
        }
        __x_ABI_CWindows_CApplicationModel_CCore_CAppRestartFailureReason why = AppRestartFailureReason_Other;
        if (st == Completed) {
            op->lpVtbl->GetResults(op, &why);
        }
        nc_log("xbased-app", "the console didn't start the app again (status %d, reason %d)", (int)st, (int)why);
        if (i) {
            i->lpVtbl->Release(i);
        }
        op->lpVtbl->Release(op);
    } else {
        nc_log("xbased-app", "the console can't start the app again: %08lx", (unsigned long)hr);
    }
    if (a) {
        a->lpVtbl->Release(a);
    }
    return false;
}

int uwp_user_languages(char tags[][16], int max)
{
    static const wchar_t name[] = L"Windows.System.UserProfile.GlobalizationPreferences";
    HSTRING_HEADER hh;
    HSTRING hs;
    __x_ABI_CWindows_CSystem_CUserProfile_CIGlobalizationPreferencesStatics *g = NULL;
    if (FAILED(WindowsCreateStringReference(name, (UINT32)(sizeof(name) / sizeof(name[0]) - 1), &hh, &hs)) ||
        FAILED(RoGetActivationFactory(hs, &IID___x_ABI_CWindows_CSystem_CUserProfile_CIGlobalizationPreferencesStatics,
                                      (void **)&g)) ||
        !g) {
        return 0;
    }
    int n = 0;
    __FIVectorView_1_HSTRING *v = NULL;
    if (SUCCEEDED(g->lpVtbl->get_Languages(g, &v)) && v) {
        unsigned size = 0;
        v->lpVtbl->get_Size(v, &size);
        for (unsigned i = 0; i < size && n < max; i++) {
            HSTRING s = NULL;
            if (SUCCEEDED(v->lpVtbl->GetAt(v, i, &s)) && s) {
                UINT32 len = 0;
                const wchar_t *w = WindowsGetStringRawBuffer(s, &len);
                const int b = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, tags[n], 15, NULL, NULL);
                if (b > 0) {
                    tags[n++][b] = 0;
                }
                WindowsDeleteString(s);
            }
        }
        v->lpVtbl->Release(v);
    }
    g->lpVtbl->Release(g);
    return n;
}

void *uwp_core_window(void *sdl_window)
{
    return SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window *)sdl_window), "SDL.window.winrt.window", NULL);
}

void uwp_pointer_hide(void *sdl_window)
{
    IInspectable *w = sdl_window ? (IInspectable *)uwp_core_window(sdl_window) : NULL;
    __x_ABI_CWindows_CUI_CCore_CICoreWindow *cw = NULL;
    if (w && SUCCEEDED(w->lpVtbl->QueryInterface(w, &IID___x_ABI_CWindows_CUI_CCore_CICoreWindow, (void **)&cw)) &&
        cw) {
        cw->lpVtbl->put_PointerCursor(cw, NULL);
        cw->lpVtbl->Release(cw);
    }
}

/* ---------------------------------------------------------- folders */

/* SDL3-uwp's (SDL_system.h, SDL_PLATFORM_WINRT): ApplicationData's folders */
extern SDL_DECLSPEC const char *SDLCALL SDL_GetWinRTFSPath(int path_type);
#define WINRT_PATH_LOCAL_FOLDER 1

static char g_local[1024];
static bool g_started;

void uwp_app_started(void)
{
    g_started = true;
}

/* Windows.System.IMemoryManagerStatics */
static const GUID k_iid_memstat = {0x5c6c279c, 0xd7ca, 0x4779, {0x91, 0x88, 0x40, 0x57, 0x21, 0x9c, 0xe6, 0x4c}};

static Insp *mem_manager(void)
{
    static const wchar_t name[] = L"Windows.System.MemoryManager";
    HSTRING_HEADER hh;
    HSTRING hs;
    Insp *f = NULL;
    if (!g_started || FAILED(WindowsCreateStringReference(name, (UINT32)(sizeof(name) / sizeof(name[0]) - 1), &hh, &hs)) ||
        FAILED(RoGetActivationFactory(hs, &k_iid_memstat, (void **)&f))) {
        return NULL;
    }
    return f;
}

unsigned long long uwp_mem_limit(void)
{
    static UINT64 s_lim;
    if (!s_lim) {
        Insp *m = mem_manager();
        if (m) {
            /* get_AppMemoryUsage, get_AppMemoryUsageLimit, ... */
            ((HRESULT(STDMETHODCALLTYPE *)(Insp *, UINT64 *))m->v->m[1])(m, &s_lim);
            m->v->Release(m);
        }
        if (s_lim) {
            nc_log("xbased-app", "memory: the app may use %llu MiB%s", (unsigned long long)(s_lim >> 20),
                   s_lim < (2048ull << 20) ? " (Dev Home's App type: App, not Game)" : "");
        }
    }
    return s_lim;
}

/* LocalState without the Windows Runtime: an app container's LOCALAPPDATA
 * is its package's data folder's AC. Before SDL runs the app nothing may
 * touch the runtime: an apartment made and torn down there left
 * CoreApplication's Run failing on the console (E_ILLEGAL_METHOD_CALL). */
static bool local_from_env(void)
{
    wchar_t e[1024];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", e, (DWORD)(sizeof(e) / sizeof(e[0])));
    if (!n || n >= sizeof(e) / sizeof(e[0])) {
        return false;
    }
    wchar_t *s = wcsrchr(e, L'\\');
    if (!s || _wcsicmp(s + 1, L"AC")) {
        return false;
    }
    wcscpy(s + 1, L"LocalState\\");
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(e, GetFileExInfoStandard, &a) || !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    return WideCharToMultiByte(CP_UTF8, 0, e, -1, g_local, (int)sizeof(g_local), NULL, NULL) > 0;
}

/* (once the app runs: on a thread of its own, which joins the apartment
 * SDL made) */
static DWORD WINAPI local_thread(void *arg)
{
    (void)arg;
    const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    const char *p = SDL_GetWinRTFSPath(WINRT_PATH_LOCAL_FOLDER);
    if (p && *p) {
        const size_t n = strlen(p);
        snprintf(g_local, sizeof(g_local), "%s%s", p, p[n - 1] == '\\' || p[n - 1] == '/' ? "" : "\\");
    }
    if (SUCCEEDED(hr)) {
        RoUninitialize();
    }
    return 0;
}

const char *uwp_local_dir(void)
{
    if (!g_local[0] && !local_from_env()) {
        g_local[0] = 0;
        if (!g_started) {
            return g_local;     /* (none yet: asked again once the app runs) */
        }
        HANDLE t = CreateThread(NULL, 0, local_thread, NULL, 0, NULL);
        if (t) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
        if (!g_local[0]) {
            char *p = SDL_GetPrefPath("", "xbased");
            snprintf(g_local, sizeof(g_local), "%s", p ? p : ".\\");
            SDL_free(p);
        }
    }
    return g_local;
}

/* ------------------------------------------------------------- the start's arguments */

static void note_path(char *out, size_t n)
{
    snprintf(out, n, "%snext-run.txt", uwp_local_dir());
}

static int64_t now_ms(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (int64_t)((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000ull);
}

/* one value a line: "arg <value>", "env <NAME>=<value>", newlines in a value
 * as \n and backslashes doubled */
static void get_value(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            *o++ = *s == 'n' ? '\n' : *s;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

int uwp_next_run(const char *argv0, char ***argv)
{
    char p[1200];
    note_path(p, sizeof(p));
    *argv = NULL;
    FILE *f = uwp_local_dir()[0] ? fopen(p, "rb") : NULL;
    if (!f) {
        return 0;
    }
    static char line[16384];
    int64_t until = 0;
    int n = 0, cap = 8;
    char **v = (char **)malloc(sizeof(char *) * (size_t)cap);
    bool ok = fgets(line, sizeof(line), f) && !strncmp(line, "xbased-next-run 1", 17);
    if (v) {
        v[n++] = strdup(argv0 ? argv0 : "xbased");
    }
    while (ok && v && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (!strncmp(line, "until ", 6)) {
            until = strtoll(line + 6, NULL, 10);
        } else if (!strncmp(line, "arg ", 4)) {
            get_value(line + 4);
            if (n + 2 > cap) {
                cap *= 2;
                char **nv = (char **)realloc(v, sizeof(char *) * (size_t)cap);
                if (!nv) {
                    break;
                }
                v = nv;
            }
            v[n++] = strdup(line + 4);
        } else if (!strncmp(line, "env ", 4)) {
            get_value(line + 4);
            char *eq = strchr(line + 4, '=');
            if (eq && !strncmp(line + 4, "XBASED_", 7)) {
                *eq = 0;
                SetEnvironmentVariableA(line + 4, eq[1] ? eq + 1 : NULL);
                SDL_SetEnvironmentVariable(SDL_GetEnvironment(), line + 4, eq + 1, true);
                char put[16400];
                snprintf(put, sizeof(put), "%s=%s", line + 4, eq + 1);
                _putenv(put);
            }
        }
    }
    fclose(f);
    remove(p);
    if (!ok || !v || until < now_ms()) {
        /* none, or one left long ago (a run that never restarted) */
        if (v) {
            for (int i = 0; i < n; i++) {
                free(v[i]);
            }
            free(v);
        }
        return 0;
    }
    v[n] = NULL;
    *argv = v;
    return n;
}

#endif /* XBASED_UWP */

