/*
 * xbased (xbased for PC) — the front end: an SDL3 window, the controllers and
 * the keyboard, the core on its own thread, the HLE GPU's frames presented
 * into the window once per display refresh (present.c).
 *
 *   xbased [disc image] [option...]
 *
 * With no disc image, a file dialog asks for one. Options: the core's (native/core/options.h: scale=, loadstate=,
 * video=, lang=, net=, mods=, uncap, ...), the window's (aspect=auto|4:3|
 * 16:9|stretch, fxaa=0|1, upscale=bilinear|fsr), and
 *   hdd=DIR      the hard disk folder (default: hdd beside the executable)
 *   mod=ID       a mod of the game's on (its folder in mods\<TITLE ID>.<version>
 *                beside the executable; mod=* all of them), cheat=NAME a cheat
 *   fullscreen=0 start in a window (full screen, borderless, otherwise)
 *   console      a console window for the log (it always goes to xbased.log)
 * xbased.ini beside the executable holds options too, one a line ('#'
 * comments): the command line's come after, and win.
 *
 * Keys: F11 or Alt+Enter full screen, F2 pause, F5 save the state, F8 load
 * it (slot 1; Shift: slot 2), Esc leaves full screen. Player 1 plays on the
 * keyboard while no controller is plugged in.
 *
 * Loading a state, a title's relaunch (XLaunchNewImage) and its reboot
 * start the core again: the process runs itself again with the option for
 * it (loadstate=, relaunch).
 */
#include "native/app/app.h"
#include "native/app/ui/config.h"
#include "native/app/ui/console_cfg.h"
#include "native/app/ui/dash.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/rawpad.h"
#include "native/app/ui/library.h"
#include "native/app/ui/pointer.h"
#include "native/app/ui/ui.h"
#include "hw/xbox/hle/calib.h"
#include "hw/xbox/hle/vk/back.h"
#include "hw/xbox/hle/vk/swapchain.h"
#include "hw/xbox/hle/vk/display.h"
#include "native/app/ui/xbox_data.h"
#include "native/app/ui/xemu_import.h"
#include "native/app/win_aslr.h"
#include "native/core/nbd_image.h"
#include "native/core/gdox_image.h"
#include "native/core/memfs.h"
#include "native/core/ram_image.h"
#include "native/net/net.h"
#include "native/core/fold_image.h"
#ifdef __ANDROID__
#include "native/app/gpu_driver.h"
#include "native/app/touch.h"
#include "native/app/touch_kbd.h"
#include "native/compat/android/android_app.h"
#endif
#include "native/app/win_session.h"
#include "native/app/win_game.h"
#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#endif
#include "native/app/win_auto.h"
#include "native/app/win_devctl.h"
#include "native/app/leakcheck.h"
#include "native/app/win_mods.h"
#include "native/app/presets.h"
#include "native/app/screen.h"
#include "native/app/shader_opts.h"
#include "native/dev/dev.h"
#include "native/core/cheats.h"
#include "native/core/debugopts.h"
#include "native/core/devenv.h"
#include "native/core/core.h"
#include "native/core/mods.h"
#include "native/core/vm.h"   /* nc_vm_reserve_early */
#include "native/core/options.h"
#include "native/dev/sounddev.h"
#include "native/dev/usb.h"
#include "native/arcade/card.h"
#include "native/arcade/jvs.h"
#include "native/kernel/kernel.h"
#include "native/net/net.h"
#include "native/state/save.h"

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#include "native/hle/hle_native.h"
#include "hw/xbox/hle/vk/window.h"

#include <SDL3/SDL.h>
#ifdef XBASED_UWP
#define SDL_MAIN_HANDLED 1  /* the entry's ours (main, below): the next run's note before SDL */
#endif
#if defined(XBASED_UWP) || defined(__ANDROID__)
#include "native/compat/uwp/uwp.h"     /* (XBASED_SOLE_APP: the Xbox's and Android's app) */
#endif
#include <SDL3/SDL_main.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <errno.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <sys/stat.h>
#include "native/core/props.h"
#include <unistd.h>

#ifdef __APPLE__
#include "native/app/mac/mac_box.h"
#include "native/app/mac/og_pad.h"
#endif
#include "native/app/desk.h"   /* windows.h, or its few calls over POSIX */
#ifdef _WIN32
#include <shellapi.h>
#endif
#include "native/net/share.h"

/* native/dev/apu/out.c */
#ifdef __ANDROID__
/* the touch controller's settings (touch.h), xbased.ini's */
static void touch_reload(const Config *global)
{
    touch_config(cfg_get(global, "touch"), cfg_int(global, "touch.opacity", 60), cfg_get(global, "touch.layout"),
                 cfg_get(global, "touch.vibrate"), cfg_get(global, "touch.sticks"));
}
#endif
void nc_audio_set_paused(bool on);
static bool g_disc_out;     /* the drive's disc taken out (#606): the game held */
/* the sound paused or let go (still paused while the drive's disc is out) */
static void audio_pause(bool on)
{
    nc_audio_set_paused(on || g_disc_out);
}
void nc_audio_set_volume(float v);
/* native/dev/ohci.c */
void nc_dev_ohci_set_pads(unsigned mask);
/* native/dev/xid.c (usb.h) */
bool nc_xid_set_kind(unsigned player, int kind);
/* hw/xbox/hle/pb/pbmode.h */
bool hle_pb_active(void);

#define MAX_ARGS 512

static NcCore g_core;

static void pause_core(bool on);
static int g_disc_fd = -1;
/* the disc in a drive (#606): held open for the run */
static bool g_real_drive;
static int g_drive_fd = -1;
#ifndef XBASED_UWP
static bool g_loadram;          /* the game's image read into memory before it boots (#696) */
#endif
static char g_game_name[128];       /* the game's name, as the library shows it */
static char g_disc_name[128];       /* ... and as its disc gives it */
static SDL_AtomicInt g_core_state; /* 0 booting, 1 running, -1 failed or stopped */
static HleWindow g_nw;
static char g_exe_dir[MAX_PATH];
static char g_data_dir[MAX_PATH]; /* settings, saves, states, the log (cfg_data_dir) */
static char g_disc[1024];
static char *g_args[MAX_ARGS];     /* the options: xbased.ini's, the game's, the command line's */
static int g_nargs;
/* The command line's own options, which a run started again gets: the
 * settings' and the game's are read again by the new run. Passing all of
 * them on, each run added the settings again: a few relaunches or loaded
 * states filled the list, and what came last (the state to load, the
 * relaunch flag) was dropped, so a state loaded restarted the game, and a
 * title that relaunches (Chicago Enforcer) did so over and over. */
static char *g_cmdline[MAX_ARGS];
static int g_ncmdline;
static int g_ncfg_args;            /* how many of them xbased.ini gave */
static ImMap g_map;     /* the controls: the game's file over xbased.ini (input_map.h) */
static char g_key[24];  /* the game's "<TITLE ID>.<version>" */
static uint32_t g_title_id;  /* ... its title id */

/* ------------------------------------------------------------ helpers */

static void exe_dir(void)
{
#if defined(__ANDROID__) || defined(__APPLE__)
    /* (Android: the process is the system's app_process, the APK's files,
     * copied out, are the folder beside "the executable"; macOS: the app's
     * Resources, config.c) */
    snprintf(g_exe_dir, sizeof(g_exe_dir), "%s", cfg_exe_dir());
#else
    DWORD n = GetModuleFileNameA(NULL, g_exe_dir, sizeof(g_exe_dir));
    while (n && g_exe_dir[n - 1] != '\\' && g_exe_dir[n - 1] != '/') {
        n--;
    }
    g_exe_dir[n] = 0;
#endif
    snprintf(g_data_dir, sizeof(g_data_dir), "%s", cfg_data_dir());
}

/* the network folders' logins (net/share.h): beside the settings; on
 * Android, where any app with the access to all files reads those, in the
 * app's own storage */
static void net_logins(void)
{
#ifdef NC_HAVE_SMB
    char p[MAX_PATH + 32];
#ifdef __ANDROID__
    const char *own = SDL_GetAndroidInternalStoragePath();
    snprintf(p, sizeof(p), "%s/network_logins", own ? own : g_data_dir);
#else
    snprintf(p, sizeof(p), "%snetwork_logins", g_data_dir);
#endif
    nc_share_logins(p);
#endif
}

static void add_arg(const char *a)
{
    static bool told;
    if (g_nargs < MAX_ARGS && a && a[0]) {
        g_args[g_nargs++] = strdup(a);
    } else if (a && a[0] && !told) {
        told = true;
        nc_log("xbased-app", "more than %d options: %s and those after it left out", MAX_ARGS, a);
    }
}

/* xbased.ini: one option a line */
static void read_ini(void)
{
    char path[MAX_PATH + 16];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    {   /* the old shader settings gone first (cfg_shaders_migrate) */
        Config c;
        cfg_load(&c, path);
        if (cfg_shaders_migrate(&c)) {
            cfg_save(&c);
        }
    }
    FILE *f = cfg_open(path);
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        size_t n = strlen(p);
        while (n && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' || p[n - 1] == '\t')) {
            p[--n] = 0;
        }
        if (n && p[0] != '#' && p[0] != ';') {
            add_arg(p);
        }
    }
    fclose(f);
}

static const char *opt_value(const char *name)
{
    const size_t n = strlen(name);
    const char *v = NULL;
    for (int i = 0; i < g_nargs; i++) {
        if (!strncmp(g_args[i], name, n) && g_args[i][n] == '=') {
            v = g_args[i] + n + 1; /* the last one wins */
        }
    }
    return v;
}

/* An option is name=value, its name of letters, digits, dots and
 * underscores. A path with an = in it (a folder named -=xbased=-) is the
 * disc: taken for an option, the game started went back to the dashboard
 * with nothing in the log (#769). */
static bool is_option_arg(const char *a)
{
    const char *eq = strchr(a, '=');
    if (!eq || eq == a) {
        return false;
    }
    for (const char *p = a; p < eq; p++) {
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '_') {
            return false;
        }
    }
    return true;
}

static bool opt_flag(const char *name)
{
    for (int i = 0; i < g_nargs; i++) {
        if (!strcmp(g_args[i], name)) {
            return true;
        }
    }
    return false;
}

/* Full screen (borderless, the desktop's mode) unless told otherwise
 * ("fullscreen=0"): a console's picture, not a window's. */
static bool want_fullscreen(void)
{
    const char *v = opt_value("fullscreen");
    return v ? strcmp(v, "0") != 0 : true;
}

/* The game's own options (settings/<TITLE ID>.<version>.ini) after the global
 * ones and before the command line's (which come last and win); the
 * console's language and video flags as console_cfg.c keeps them; the dashboard's
 * "uncap=1" as the flag the core takes, "fullscreen" (on unless "=0") once. */
static void game_options(const char *disc)
{
    XdGame g;
    xd_read_game(disc, &g);
    xd_free_game(&g);
    char path[MAX_PATH + 64];
    Config c;
    if (g.key[0]) {
        cfg_game_path(g.key, path, sizeof(path));
        cfg_load(&c, path);
        if (cfg_shaders_migrate(&c)) {
            cfg_save(&c);
        }
    } else {
        memset(&c, 0, sizeof(c));   /* a disc that can't be read: no options of its own (no settings/.ini) */
        path[0] = 0;
    }
    /* the command line's options after the game's: move them to the end */
    char *cmdline[MAX_ARGS];
    int ncmd = 0;
    for (int i = g_ncfg_args; i < g_nargs; i++) {
        cmdline[ncmd++] = g_args[i];
    }
    g_nargs = g_ncfg_args;
    for (int i = 0; i < c.n; i++) {
        char a[600];
        if (c.flag[i]) {
            snprintf(a, sizeof(a), "%s", c.key[i]);
        } else {
            snprintf(a, sizeof(a), "%s=%s", c.key[i], c.val[i]);
        }
        add_arg(a);
    }
    if (g_real_drive) {
        /* the drive's own time is the disc's: none emulated on top (#606) */
        add_arg("devtime=0");
    } else if (!cfg_get(&c, "devtime") && nc_io_title_disc_fast(g.title_id)) {
        /* its disc fast unless its own settings say (native/kernel/io.c) */
        add_arg("devtime=0");
        nc_log("xbased-app", "disc speed: fast, the game's default");
    }
    for (int i = 0; i < ncmd; i++) {
        if (g_nargs < MAX_ARGS) {
            g_args[g_nargs++] = cmdline[i];
        }
    }
    if (c.n) {
        nc_log("xbased-app", "%d options of the game's (%s)", c.n, path);
    }
    snprintf(g_key, sizeof(g_key), "%s", g.key);
    g_title_id = g.title_id;
    snprintf(g_disc_name, sizeof(g_disc_name), "%s", g.title);
    lib_name_for(&g, g_game_name, sizeof(g_game_name));
    Config global;
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    cfg_load(&global, path);
    if (cfg_int(&c, "shaders.reset", 0) < 7) {
        im_keys_migrate(&c, &global);   /* (not opened in the dashboard since) */
    }
    im_resolve(&g_map, &global, &c);
#ifdef __ANDROID__
    touch_reload(&global);
#endif
    /* flags written as values */
    static const char *const k_flags[] = {"uncap", "fullscreen"};
    for (int f = 0; f < 2; f++) {
        const char *v = opt_value(k_flags[f]);
        bool on = opt_flag(k_flags[f]) || f == 1;  /* full screen by default */
        if (v) {
            on = strcmp(v, "0") != 0;
        }
        for (int i = 0; i < g_nargs; i++) {
            const size_t n = strlen(k_flags[f]);
            if (!strncmp(g_args[i], k_flags[f], n) && (g_args[i][n] == '=' || g_args[i][n] == 0)) {
                g_args[i][0] = 0;  /* gone; added back once below */
            }
        }
        if (on) {
            add_arg(k_flags[f]);
        } else if (f == 1) {
            add_arg("fullscreen=0");
        }
    }
    i18n_set(opt_value("ui.lang"));     /* the app's messages */
    /* The console's language and video flags: what changed in the EEPROM
     * taken into the global settings first (console_cfg.c), then the
     * command line's, else the game's own, else the global ones (for "auto"
     * or none, the interface's language). */
    cc_sync(&global);
    const char *cl_lang = NULL, *cl_video = NULL;
    for (int i = 0; i < ncmd; i++) {
        if (!strncmp(cmdline[i], "lang=", 5)) {
            cl_lang = cmdline[i] + 5;
        } else if (!strncmp(cmdline[i], "video=", 6)) {
            cl_video = cmdline[i] + 6;
        }
    }
    const int asked = cl_lang ? atoi(cl_lang) : cfg_get(&c, "lang") ? atoi(cfg_get(&c, "lang")) : 0;
    const bool fixed = asked >= 1 && asked <= 9;
    char a[32];
    snprintf(a, sizeof(a), "lang=%d", fixed ? asked : cc_lang(&global));
    add_arg(a);
    if (fixed) {
        add_arg("langfixed=1");
    }
    if (!cl_video && !cfg_get(&c, "video")) {
        /* the game's own flags over the global ones (#593: widescreen,
         * 480p, 720p and 1080i each its own setting, the rest the global
         * ones) */
        snprintf(a, sizeof(a), "video=0x%x", cc_game_video(&global, &c));
        add_arg(a);
    }
}

/* The folders versions before 1.4.10 had the cache drives in (hundreds of
 * megabytes), gone: they're in memory now, and what's kept in one file. */
static int SDLCALL old_cache(void *hdd)
{
    const int n = cfg_old_game_cache(hdd);
    if (n > 0) {
        nc_log("xbased-app", "the cache drives' old files on the disk removed: %d", n);
    }
    SDL_free(hdd);
    return 0;
}

static void make_hdd(const char *root)
{
    char p[1024];
    mkdir(root, 0775);
    for (int i = 0; i <= 2; i++) {
        snprintf(p, sizeof(p), "%s/Partition%d", root, i);
        mkdir(p, 0775);
    }
    static bool s_old;
    if (!s_old && nc_mem_path(nc_io_part_root(3))) {
        s_old = true;
        char *hdd = SDL_strdup(root);
        SDL_Thread *t = hdd ? SDL_CreateThread(old_cache, "old cache", hdd) : NULL;
        if (t) {
            SDL_DetachThread(t);
        } else {
            SDL_free(hdd);
        }
    }
}

/* The run's time paused (the pause hotkey, the in-game menu, the window
 * minimized), in SDL_GetTicks milliseconds: the game's time played leaves
 * it out (#379, dash_game_over). */
static struct {
    bool on;
    uint64_t since, total;
} g_paused_ms;

static uint64_t paused_total(void)
{
    return g_paused_ms.total + (g_paused_ms.on ? SDL_GetTicks() - g_paused_ms.since : 0);
}

/* The emulation paused or let go, its time paused counted (g_paused_ms) */
static void pause_core(bool on)
{
    on = on || g_disc_out;  /* (the drive's disc out: held whatever else lets go) */
    nc_kernel_set_paused(&g_core.kernel, on);
    const uint64_t now = SDL_GetTicks();
    if (on && !g_paused_ms.on) {
        g_paused_ms.since = now;
    } else if (!on && g_paused_ms.on) {
        g_paused_ms.total += now - g_paused_ms.since;
    }
    g_paused_ms.on = on;
}

/* Whether the game is held: paused, or its window minimized, but not then
 * over a network game, whose far end doesn't wait (#642) */
static bool held(bool paused, bool minimized)
{
#ifdef __ANDROID__
    if (touch_editing()) {
        return true;    /* the touch controller's editor up: the game waits */
    }
#endif
    return paused || (minimized && !nc_net_in_play());
}

static void saves_finish(void);

static bool g_mgrab;            /* the mouse held for a game's stick (mouse_hold) */
static uint32_t g_mbuttons;     /* ... its buttons down (SDL_BUTTON_MASK) */
static SDL_Window *g_mgrab_win;
static bool g_from_dash;        /* the game's session started from the dashboard, which it goes back to */

#ifndef _WIN32
static void on_hangup(int sig)
{
    (void)sig;
    raise(SIGTERM);     /* (SDL's: a quit event at its next look) */
}
#endif

#if defined(_WIN32) && !defined(XBASED_UWP)
/* The GPU's device made on a thread of its own while SDL starts, and the
 * window's swapchain while the dashboard makes its first frame: Vulkan's
 * instance took 160 ms here, the device 50 and the back end 70, after SDL's
 * 140, and the driver's swapchain 190 more, all before the dashboard's
 * first picture (#831). Windows only: elsewhere the instance and the
 * surface take part of SDL's window system. */
static struct {
    pthread_t t;
    bool on, ok;
    char why[512];
} g_gpu_early;

static void *gpu_early_thread(void *arg)
{
    (void)arg;
    g_gpu_early.ok = nc_hle_gpu_init(g_gpu_early.why, sizeof(g_gpu_early.why));
    return NULL;
}

/* both done (before their answers are used, or the process ends) */
static void gpu_early_wait(void)
{
    if (g_gpu_early.on) {
        pthread_join(g_gpu_early.t, NULL);
        g_gpu_early.on = false;
    }
    nc_present_prepare_wait();
}
#endif

static bool g_again;    /* xbased starts again as it closes (gpu_lost_exit) */

/* What the last game left on its cache drives, on the disk before the
 * process ends: once for a title that comes back to it (Halo's 700 MB, a
 * second or two; ten times that on a slow drive), next to nothing after. The
 * window goes first, and the wait has a limit: without the rest of it the
 * game copies its files again next time. Another xbased started meanwhile
 * isn't kept waiting. */
static void drives_wait(void)
{
#ifdef XBASED_SOLE_APP
    const uint64_t most = 5000;
#else
    const uint64_t most = 30000;
#endif
    const uint64_t t0 = SDL_GetTicks();
    bool shown = SDL_IsMainThread();
    while (!nc_io_cache_drives_wait(100) && SDL_GetTicks() - t0 < most && !xs_raise_asked()) {
        int n = 0;
        SDL_Window **w = shown ? SDL_GetWindows(&n) : NULL;
        for (int i = 0; w && i < n; i++) {
            SDL_HideWindow(w[i]);
        }
        SDL_free(w);
        shown = false;
    }
}

/* xbased closes: the shaders built since their last write written, then
 * the process ends at once. On Windows ExitProcess would first run every
 * DLL's detach (the GPU driver's, the gamepads', the audio's) with the
 * renderer's threads cut off wherever they were, and one waiting on
 * another there could hang the process behind a black window:
 * TerminateProcess skips that. */
static _Noreturn void app_exit(int code)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    gpu_early_wait();
#endif
    nc_hle_save_caches();
    nc_io_closes_wait(3000);    /* the last game's files, on the disk */
    if (!code && !g_again) {
        drives_wait();
    }
#ifdef XBASED_UWP
    dash_save_wait();       /* the settings the in-game menu saved: written */
#endif
#ifdef __APPLE__
    og_pad_stop();
#endif
    xs_wl_settle();
    nc_log_flush(1000);
    fflush(NULL);
#ifdef XBASED_SOLE_APP
    if (!g_again || !uwp_restart()) {
#ifdef XBASED_UWP
        uwp_return();
#endif
        uwp_exit();
    }
#else
    if (g_again) {
        /* (it waits for this one's lock on the data folder: win_session.h) */
        const char *image = SDL_getenv("APPIMAGE");
        char exe[MAX_PATH] = "";
        GetModuleFileNameA(NULL, exe, sizeof(exe));
        const char *args[] = {image && *image ? image : exe, NULL};
        SDL_DestroyProcess(SDL_CreateProcess(args, false));     /* (it runs on) */
    }
#endif
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#endif
    _exit(code);
}

/* The GPU's device lost (its driver updated or started again by the system,
 * the console's screen changing its mode): for good in this process, and
 * nothing more is drawn (host_native.c). xbased closes and starts again, at
 * its library. Lost within a minute of the start it only closes: a driver
 * that fails at once would start it for ever. */
static bool gpu_lost_again(void)
{
    static int again = -1;
    if (again < 0) {
        again = SDL_GetTicks() >= 60000;
    }
    return again;
}

static _Noreturn void gpu_lost_exit(void)
{
    g_again = gpu_lost_again();
    nc_log("xbased-app", "the GPU's device was lost: xbased closes%s", g_again ? " and starts again" : "");
    app_exit(0);
}

static void fatal_box(const char *title, const char *msg)
{
#ifndef _WIN32
    /* SDL's SIGTERM and SIGINT handlers only queue a quit, and nothing takes
     * events while the box waits: a stop (a frontend's) would leave xbased
     * up behind it. It ends at a stop as any program. */
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
#endif
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, msg, NULL);
}

/* What the window's loop does once this run is over. Every run is in
 * this process, on the same window and presenter: the game's session
 * goes on with another run (a title's relaunch into another of its
 * programs, a savestate loaded, Restart: NEXT_AGAIN, with the option
 * that run adds), back to the dashboard, or xbased closes. The run's core
 * stops and is reset first (run_end), the last picture on the screen
 * meanwhile. The first one asked wins. */
enum { NEXT_NONE, NEXT_AGAIN, NEXT_DASH, NEXT_CLOSE };
static struct {
    int kind;
    char extra[MAX_PATH * 2 + 16];
} g_next;

static void run_next(int kind, const char *extra)
{
    if (g_next.kind == NEXT_NONE) {
        g_next.kind = kind;
        snprintf(g_next.extra, sizeof(g_next.extra), "%s", extra ? extra : "");
    }
}

/* ------------------------------------------------------------- the core */

static pthread_t g_core_thread;

static void *core_thread(void *arg)
{
    (void)arg;
    nc_win_thread_name("vcpu");
    nc_win_thread_priority(1);
    nc_disc_run_thread();
#if defined(__aarch64__) && !defined(_WIN32)
    nc_win_thread_fastest();    /* (big.LITTLE: off the slowest cores, with every thread it starts) */
#endif
    if (!nc_core_boot(&g_core, g_disc_fd)) {
        nc_log("xbased-app", "core: boot failed");
        if (!nc_hle_fatal()) {
            nc_hle_set_fatal(NC_FATAL_BOOT, "The game stopped while starting.");
        }
        SDL_SetAtomicInt(&g_core_state, -1);
        return NULL;
    }
    SDL_SetAtomicInt(&g_core_state, 1);
#ifdef XBASED_DEVCTL
    nc_devctl_run(true);
#endif
    nc_core_run(&g_core);
    nc_log("xbased-app", "core: stopped");
    SDL_SetAtomicInt(&g_core_state, -1);
    return NULL;
}

/* ------------------------------------------------------------ the input */

/* Controllers by player: each one plugged in takes the first free port. */
static SDL_Gamepad *g_pads[4];
static uint16_t g_rumble[4][2];


/* Player p's gamepad: its device's (auto: the p-th plugged in, padK: the
 * K-th), NULL for the keyboard, none, or nothing plugged. */
static SDL_Gamepad *player_pad(int p)
{
    const int d = g_map.device[p];
    if (d < 0) {
        return NULL;
    }
    int k = d == 0 ? p : d - 1;
#ifdef __ANDROID__
    /* auto: the players set to the touch screen before this one take no
     * controller (the touch screen on 1, a controller connected is 2's) */
    for (int q = 0; d == 0 && q < p; q++) {
        k -= g_map.device[q] == IM_DEV_TOUCH;
    }
#endif
    return k < 4 ? g_pads[k] : NULL;
}

/* Player p's wheel (#556): the k-th open one, -1 none. Its device's, or on
 * auto the wheels in turn for the players whose own slot has no gamepad
 * (one wheel alone: player 1's). */
static int player_wheel(int p)
{
    const int d = g_map.device[p];
    if (d > IM_DEV_WHEEL) {
        const int k = d - IM_DEV_WHEEL - 1;
        return k < wh_count() ? k : -1;
    }
    if (d != 0 || g_pads[p]) {
        return -1;
    }
    int k = 0;
    for (int q = 0; q < p; q++) {
        k += g_map.device[q] == 0 && !g_pads[q];
    }
    return k < wh_count() ? k : -1;
}

static unsigned g_pad_mask;         /* the players plugged in (pads_changed) */
static uint64_t g_replug_at[4];     /* a port pulled out till then: its kind changed */

/* The kind of controller each port shows the game, as its setting and its
 * device say. A port plugged in whose kind changes while the game runs is
 * pulled out a moment and plugged in again, as on the console, so the game
 * finds the new one (a title reads the kind as it finds a controller). */
static void kinds_update(void)
{
    for (int p = 0; p < 4; p++) {
        const int kind = im_kind_of(g_map.kind[p], g_map.kind_global[p], p, player_wheel(p) >= 0, g_title_id);
        if (nc_xid_set_kind((unsigned)p, kind) && (g_pad_mask >> p & 1) && SDL_GetAtomicInt(&g_core_state) == 1) {
            g_replug_at[p] = SDL_GetTicks() + 500;
        }
    }
}

static void pads_changed(void)
{
    kinds_update();
    const uint64_t now = SDL_GetTicks();
    unsigned mask = 0;
    bool out = false;
    for (int p = 0; p < 4; p++) {
        const int d = g_map.device[p];
        if (now < g_replug_at[p]) {
            out = true;     /* (pulled out a moment: its kind changed) */
            continue;
        }
        /* player 1 always (the keyboard, unless set to none); the others with a pad or a wheel */
        if (d != IM_DEV_NONE && (player_pad(p) || player_wheel(p) >= 0 || (p == 0 && d <= 0) || d == IM_DEV_KEYBOARD ||
                                 d == IM_DEV_TOUCH)) {
            mask |= 1u << p;
        }
    }
    g_pad_mask = mask;
    nc_dev_ohci_set_pads(mask || out ? mask : 1);
}

/* The ports pulled out for a kind's change plugged in again once their moment is over */
static void replug_tick(void)
{
    bool due = false;
    const uint64_t now = SDL_GetTicks();
    for (int p = 0; p < 4; p++) {
        if (g_replug_at[p] && now >= g_replug_at[p]) {
            g_replug_at[p] = 0;
            due = true;
        }
    }
    if (due) {
        pads_changed();
    }
}

/* A player's controller gone while the game runs (1-4, 0 none): the menu
 * opens with a notice and the game waits (pad.dcpause, #400) */
static int g_dc_player;

/* A wheel plugged in or out (#556): the list's, and a player's gone opens
 * the menu as a gamepad's does */
static void wheels_changed(void)
{
    int had[4];
    for (int p = 0; p < 4; p++) {
        had[p] = player_wheel(p) >= 0 ? (int)SDL_GetJoystickID(wh_joystick(player_wheel(p))) : 0;
    }
    if (!wh_sync()) {
        return;
    }
    for (int p = 0; p < 4 && !g_dc_player; p++) {
        bool still = false;
        for (int k = 0; had[p] && k < wh_count(); k++) {
            still |= (int)SDL_GetJoystickID(wh_joystick(k)) == had[p];
        }
        if (had[p] && !still) {
            g_dc_player = p + 1;
        }
    }
    pads_changed();
}

static void pad_added(SDL_JoystickID id)
{
    if (wh_is_wheel(id) || rp_waits(id)) {
        return;     /* a wheel SDL has a gamepad mapping for: read as a wheel (wheels_changed) */
    }
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) {
            return;
        }
    }
    for (unsigned i = 0; i < 4; i++) {
        if (!g_pads[i]) {
            im_digital_triggers(id);
            g_pads[i] = SDL_OpenGamepad(id);
            nc_log("xbased-app", "controller for player %u: %s", i + 1,
                   g_pads[i] ? SDL_GetGamepadName(g_pads[i]) : SDL_GetError());
            pads_changed();
            return;
        }
    }
}

static void joystick_added(SDL_JoystickID id)
{
    if (wh_is_wheel(id)) {
        wheels_changed();   /* a wheel: read raw, never the generic gamepad layout (#556) */
        return;
    }
    rp_look();              /* one without a gamepad mapping: a gamepad once it's used (rawpad.h) */
}

static void pad_removed(SDL_JoystickID id)
{
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) {
            for (int p = 0; p < 4 && !g_dc_player; p++) {
                if (player_pad(p) == g_pads[i]) {
                    g_dc_player = p + 1;
                }
            }
            SDL_CloseGamepad(g_pads[i]);
            g_pads[i] = NULL;
            nc_log("xbased-app", "player %u's controller unplugged", i + 1);
            pads_changed();
        }
    }
}

/* The controllers as they are now: the in-game menu's own loop takes the
 * events of the ones plugged in or out while it is up, which the game never
 * saw (one connected again there stayed out of the game). */
static void pads_resync(void)
{
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && !SDL_GamepadConnected(g_pads[i])) {
            SDL_CloseGamepad(g_pads[i]);
            g_pads[i] = NULL;
            nc_log("xbased-app", "player %u's controller unplugged", i + 1);
        }
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int k = 0; ids && k < n; k++) {
        pad_added(ids[k]);      /* (ones already in keep their place) */
    }
    SDL_free(ids);
    wh_sync();
    rp_look();
    pads_changed();
}

/* Keys a shortcut with Ctrl or Alt took: the game doesn't see them until
 * they're let go (Ctrl+1 a shortcut, 1 the left trigger) */
static bool g_hk_eaten[SDL_SCANCODE_COUNT];
static bool g_hk_any_eaten;
/* Gamepads whose Guide button is held: the shortcuts' layer, the game
 * seeing that pad let go meanwhile (Guide + A no A in the game) */
static bool pad_guide_held(SDL_Gamepad *pad)
{
    return pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_GUIDE);
}

/* The pad whose Back + button shortcut went, or L3's or R3's: let go for the
 * game until the two are up (Back + X no X in the game, even with Back let
 * go first) */
static SDL_Gamepad *g_two_pad;
static int g_two[2];

static bool pad_in_shortcut(SDL_Gamepad *pad)
{
    if (!pad) {
        return false;
    }
    if (pad == g_two_pad) {
        if (im_pad_held(pad, g_two[0]) || im_pad_held(pad, g_two[1])) {
            return true;
        }
        g_two_pad = NULL;
    }
    return pad_guide_held(pad);
}

/* The window in front (SDL's focus events): the game's input and sound
 * go with it (#592) */
static bool g_front = true;

/* ---- the Steel Battalion controller's panel on the screen (#373) ---- */

/* Its button (Back on a gamepad) opens it over the game, which goes on: a
 * frame moves over its controls with the d-pad or the stick (the arrows),
 * A presses the one framed (Enter), B, Back or its button again closes it
 * (Backspace). Lit as the game lights the controller's. The gamepad and
 * the keys work the panel alone while it's open, and after it closes till
 * what closed it is let go (B is a weapon in the game). */
static struct {
    bool open, settle;
    int player;
    int sel;                /* the box framed (sbc_box) */
    int rdx, rdy;           /* the direction held, repeating at rep_at */
    uint64_t rep_at;
    bool a_was, b_was, p_was;
} g_sbp = {.sel = -1};

static void sbp_close(void)
{
    g_sbp.open = false;
    g_sbp.settle = true;
}

/* the panel's own controls held */
typedef struct {
    int dx, dy;
    bool a, b, panel;
} SbpKeys;

static SbpKeys sbp_keys(int p, SDL_Gamepad *pad, const bool *keys, bool mouse)
{
    const Sint16 lx = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) : 0;
    const Sint16 ly = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) : 0;
    const bool up = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP) || ly < -20000)) ||
                    (keys && keys[SDL_SCANCODE_UP]);
    const bool down = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || ly > 20000)) ||
                      (keys && keys[SDL_SCANCODE_DOWN]);
    const bool left = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || lx < -20000)) ||
                      (keys && keys[SDL_SCANCODE_LEFT]);
    const bool right = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || lx > 20000)) ||
                       (keys && keys[SDL_SCANCODE_RIGHT]);
    const bool a = (pad && SDL_GetGamepadButton(pad, (SDL_GamepadButton)im_face(SDL_GAMEPAD_BUTTON_SOUTH))) ||
                   (keys && keys[SDL_SCANCODE_RETURN]);
    const bool b = (pad && (SDL_GetGamepadButton(pad, (SDL_GamepadButton)im_face(SDL_GAMEPAD_BUTTON_EAST)) ||
                            SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))) ||
                   (keys && keys[SDL_SCANCODE_BACKSPACE]);
    return (SbpKeys){right - left, down - up, a, b, im_sbc_held(&g_map, p, keys, pad, mouse, ISB_PANEL)};
}

/* the panel's inputs this frame: the input pressed (bit ISB_*), 0 none */
static uint64_t sbp_input(int p, SDL_Gamepad *pad, const bool *keys, bool mouse)
{
    const SbpKeys k = sbp_keys(p, pad, keys, mouse);
    const int dx = k.dx, dy = k.dy;
    const uint64_t now = SDL_GetTicks();
    if ((dx || dy) && ((dx != g_sbp.rdx || dy != g_sbp.rdy) || now >= g_sbp.rep_at)) {
        const bool first = dx != g_sbp.rdx || dy != g_sbp.rdy;
        g_sbp.sel = dx ? sbc_box_move(g_sbp.sel, dx, 0) : sbc_box_move(g_sbp.sel, 0, dy);
        g_sbp.rep_at = now + (first ? 450 : 110);
    }
    g_sbp.rdx = dx;
    g_sbp.rdy = dy;
    if ((k.b && !g_sbp.b_was) || (k.panel && !g_sbp.p_was)) {
        sbp_close();
    }
    g_sbp.b_was = k.b;
    g_sbp.p_was = k.panel;
    const bool a = k.a;
    const SbcBox *box = sbc_box(g_sbp.sel);
    uint64_t press = 0;
    if (a && box) {
        if (box->input == ISB_PANEL) {
            if (!g_sbp.a_was) {
                sbp_close();
            }
        } else if (g_sbp.open) {
            press = 1ull << box->input;
        }
    }
    g_sbp.a_was = a;
    return press;
}

/* Player p's Steel Battalion controller: its state from their devices, and
 * the panel on the screen */
static void sbc_update(int p, const bool *keys, SDL_Gamepad *pad, bool mouse)
{
    uint8_t sw, tuner;
    int8_t gear;
    if (nc_sbc_restored((unsigned)p, &sw, &gear, &tuner)) {
        im_sbc_seed(p, sw, gear, tuner);    /* (a state loaded: where it had them) */
    }
    bool quiet = false;     /* the gamepad and keys the panel's */
    uint64_t extra = 0;
    if (g_sbp.player == p && g_sbp.open) {
        extra = sbp_input(p, pad, keys, mouse);
        quiet = true;
    } else if (g_sbp.player == p && g_sbp.settle) {
        const SbpKeys k = sbp_keys(p, pad, keys, mouse);
        quiet = k.dx || k.dy || k.a || k.b || k.panel;
        g_sbp.settle = quiet;
    }
    NcSbcState st;
    uint64_t down;
    im_read_sbc(&g_map, p, quiet ? NULL : keys, quiet ? NULL : pad, mouse, extra, &st, &down);
    static uint64_t was[4];
    if (!quiet && !g_sbp.open && ((down & ~was[p]) >> ISB_PANEL & 1)) {
        g_sbp.open = true;
        g_sbp.settle = false;
        g_sbp.player = p;
        g_sbp.a_was = g_sbp.b_was = g_sbp.p_was = true;   /* (the press that opened it) */
        g_sbp.rdx = g_sbp.rdy = 0;
        if (g_sbp.sel < 0) {
            g_sbp.sel = sbc_box_of(ISB_HATCH);
        }
    }
    was[p] = down;
    nc_sbc_set((unsigned)p, &st);
}

/* ------------------------------------------------------------ the light gun */

/* A port showing a light gun: where it points, and its inputs as bound
 * (gun.pN, im_gun_inputs). The keyboard and mouse's player aims with the
 * mouse, at the very spot of the frame under the pointer (its sight there
 * instead of the pointer); the sight's inputs (a gamepad's right stick, I J
 * K L) move it instead. Whichever of the two moved last aims. By default
 * the mouse's left button or RT is the trigger, its right one or LT a shot
 * off the screen (a reload). The sights are drawn over the game
 * (gun_sights), a ring in the player's colour. */
static SDL_Window *g_play_win;   /* the game's (ptr_hide) */
static struct {
    float mx, my;           /* the pointer over the game's window (its own coordinates); mx < 0 none */
    bool moved;             /* it moved since the last update */
    uint32_t buttons;       /* the mouse's buttons down there (SDL_BUTTON_MASK) */
    uint64_t shot[6];       /* a click's press held for the game till then (ns), by button: a quick
                             * click's down and up in one loop would be no shot at all */
    SDL_FingerID finger;    /* the finger on the game beside the touch screen's controls (gun_finger), 0 none */
    uint64_t gap;           /* the trigger let go till then (ns): another finger's shot with the first still down */
    bool mouse;             /* a gun follows the mouse now (gun_pointer) */
    int mp;                 /* its port (gun_sights) */
    bool stick[4];          /* each port's gun aimed with a gamepad's sight now */
    bool off[4];            /* pointed off the screen */
    float sx[4], sy[4];     /* that sight, -1..1 across the frame (y down) */
    float push[4];          /* the sight's push at the last update (a push past a third takes the aim) */
    bool reload[4];         /* the reload held at the last update */
    uint64_t off_from[4], off_until[4];     /* its last press (ns), and its shot off the screen held till then */
    uint64_t at[4];         /* its last update (ns): none 0 (gun_sights) */
} g_gun = {.mx = -1.0f, .my = -1.0f};
#ifdef XBASED_DEVCTL
static struct {
    bool on;
    float x, y;             /* (dev control) player 1's gun's aim, -1..1 on the frame */
    uint32_t buttons;
} g_dev_gun;
#endif

/* the pointer's spot on the whole frame, -1..1 each way (y down); *seen: over
 * the part of it in sight, not the bars beside it nor what a crop or overscan
 * hides. False none (not over the window) */
static bool gun_mouse_xy(float *x, float *y, bool *seen)
{
    float w = 0, h = 0, top = 0;
    if (g_play_win) {
        int iw = 0, ih = 0;
        SDL_GetWindowSize(g_play_win, &iw, &ih);
        top = (float)nc_win_top() / fmaxf(SDL_GetWindowPixelDensity(g_play_win), 0.1f);
        w = (float)iw;
        h = (float)ih - top;
    }
    if (g_gun.mx < 0 || w <= 0 || h <= 0) {
        return false;
    }
    float r[4], s[4];
    hle_present_frame_rect(r);
    hle_present_frame_sight(s);
    if (r[2] <= r[0] || r[3] <= r[1]) {
        return false;
    }
    const float wx = (g_gun.mx + 0.5f) / w * 2.0f - 1.0f, wy = (g_gun.my - top + 0.5f) / h * 2.0f - 1.0f;
    *x = (wx - r[0]) / (r[2] - r[0]) * 2.0f - 1.0f;
    *y = (wy - r[1]) / (r[3] - r[1]) * 2.0f - 1.0f;
    *seen = wx >= s[0] && wx <= s[2] && wy >= s[1] && wy <= s[3] && fabsf(*x) <= 1.0f && fabsf(*y) <= 1.0f;
    return true;
}

/* ... on what is seen of the frame: false off it */
static bool gun_mouse_at(float *x, float *y)
{
    bool seen;
    return gun_mouse_xy(x, y, &seen) && seen;
}

/* No pointer while the mouse aims, its sight instead (the run's own
 * window); xbased's arrow
 * again after, hidden till the mouse moves */
static void gun_pointer(bool on)
{
    if (on == g_gun.mouse) {
        return;
    }
    g_gun.mouse = on;
#ifndef XBASED_UWP
    if (!on) {
        ptr_install(g_play_win);
    }
    SDL_HideCursor();
#endif
}

#ifdef __ANDROID__
/* A finger on the game while the touch screen's controls play, beside them:
 * the gun pointed there and fired while it stays down, as the fingers' own
 * mouse does without the controls (that one is the first finger's alone: a
 * thumb on a control left the others none). taken: the controls' */
static void gun_finger(const SDL_TouchFingerEvent *f, bool taken)
{
    if (f->type == SDL_EVENT_FINGER_DOWN && !taken && touch_shown()) {
        const uint64_t now = SDL_GetTicksNS();
        g_gun.gap = g_gun.finger ? now + 40000000u : now;
        g_gun.finger = f->fingerID;     /* (the last one down) */
        g_gun.buttons |= SDL_BUTTON_LMASK;
        g_gun.shot[SDL_BUTTON_LEFT] = g_gun.gap + 80000000u;
    }
    if (!g_gun.finger || f->fingerID != g_gun.finger) {
        return;
    }
    int w = 0, h = 0;
    SDL_GetWindowSize(g_play_win, &w, &h);
    g_gun.mx = f->x * (float)w;
    g_gun.my = f->y * (float)h;
    g_gun.moved = true;
    if (f->type == SDL_EVENT_FINGER_UP || f->type == SDL_EVENT_FINGER_CANCELED) {
        g_gun.finger = 0;
        g_gun.buttons &= ~SDL_BUTTON_LMASK;
    }
}
#endif

/* s: the port's report, made from the gun's inputs as bound. keys and
 * mouse: the keyboard and mouse's player's (mouse: the touch screen's too);
 * pad: its gamepad; touch: the touch screen's controller plays it (a port
 * with none of them has no sight of its own to move: the mouse's, while the
 * window is in front, or none) */
static void gun_update(int p, NcPadState *s, const bool *keys, SDL_Gamepad *pad, bool mouse, bool touch)
{
    const uint64_t now = SDL_GetTicksNS();
    const float dt = g_gun.at[p] ? fminf((float)(now - g_gun.at[p]) / 1e9f, 0.1f) : 0.0f;
    /* the mouse's buttons down for it (a quick click's press kept a few frames) */
    uint32_t mb = 0;
    if (mouse) {
        mb = g_gun.buttons;
        for (int b = 1; b <= 5; b++) {
            if (now < g_gun.shot[b]) {
                mb |= SDL_BUTTON_MASK(b);
            }
        }
        if (now < g_gun.gap) {
            mb &= ~SDL_BUTTON_LMASK;
        }
    }
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        mb = g_dev_gun.buttons;         /* (dev control) the mouse's, without the real one */
    }
#endif
    float v[IG_INPUTS];
    im_gun_inputs(&g_map, p, keys, pad, mb, v);
#ifdef __ANDROID__
    if (touch) {
        touch_gun(v);
    }
#endif
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        /* (dev control) 0x100 its Start, 0x200 its Back, 0x400 white, 0x800 black */
        v[IG_START] = g_dev_gun.buttons & 0x100 ? 1.0f : v[IG_START];
        v[IG_BACK] = g_dev_gun.buttons & 0x200 ? 1.0f : v[IG_BACK];
        v[IG_WHITE] = g_dev_gun.buttons & 0x400 ? 1.0f : v[IG_WHITE];
        v[IG_BLACK] = g_dev_gun.buttons & 0x800 ? 1.0f : v[IG_BLACK];
    }
#endif
    /* the sight's inputs move it: slow near the middle for aiming, across
     * the screen in about half a second pushed all the way */
    const float vx = v[IG_AIM_RIGHT] - v[IG_AIM_LEFT], vy = v[IG_AIM_DOWN] - v[IG_AIM_UP];
    const float m = fminf(1.0f, sqrtf(vx * vx + vy * vy));
    const bool aims = pad != NULL || keys != NULL || touch;
    /* pushed past a third just now, not resting there (a stick or an axis
     * held off its middle takes the aim from the mouse once, not each time) */
    const bool pushed = m > 0.3f && g_gun.at[p] && g_gun.push[p] <= 0.3f;
    g_gun.push[p] = m;
    g_gun.at[p] = now;
    float x = 0.0f, y = 0.0f;
    bool at_mouse = mouse && gun_mouse_at(&x, &y);
    if (!aims) {
        g_gun.stick[p] = false;
    } else if (!mouse) {
        g_gun.stick[p] = true;
    } else if (g_gun.moved && g_gun.mx >= 0) {
        g_gun.stick[p] = false;
    } else if (pushed && !g_gun.stick[p]) {
        g_gun.stick[p] = true;
        if (at_mouse) {
            g_gun.sx[p] = x;        /* from where the mouse was */
            g_gun.sy[p] = y;
        }
    }
    /* the reload: a shot off the screen, as a hand makes it, the gun pointed
     * away first and the trigger pulled a moment after (a game reads where
     * it points before the pull: both at once would be a shot at the
     * screen), long enough for a quick tap's to reach the game */
    const bool rl = v[IG_RELOAD] > 0.5f;
    if (rl && !g_gun.reload[p]) {
        g_gun.off_from[p] = now;
        g_gun.off_until[p] = now + 150000000u;
    }
    g_gun.reload[p] = rl;
    const bool off = rl || now < g_gun.off_until[p];
    const bool fire = v[IG_TRIGGER] > 0.5f || (off && now - g_gun.off_from[p] >= 30000000u);
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        g_gun.stick[p] = false;         /* (dev control) aimed as the mouse over the frame */
        x = g_dev_gun.x;
        y = g_dev_gun.y;
        at_mouse = fabsf(x) <= 1.0f && fabsf(y) <= 1.0f;
    }
#endif
    bool on;
    if (g_gun.stick[p] && g_map.gun_point) {
        /* gun.aim=point (#771): the push is the spot, the frame's middle at
         * rest and its corners pushed all the way, as a gun in the hand is
         * wherever it's pointed (a short dead zone at the middle, past it
         * the whole frame across the rest of the push) */
        const float a = fmaxf(fabsf(vx), fabsf(vy));
        const float r = m > 0.12f ? (m - 0.12f) / 0.88f : 0.0f;
        g_gun.sx[p] = a > 0.0f ? fmaxf(-1.0f, fminf(1.0f, vx / a * r)) : 0.0f;
        g_gun.sy[p] = a > 0.0f ? fmaxf(-1.0f, fminf(1.0f, vy / a * r)) : 0.0f;
        x = g_gun.sx[p];
        y = g_gun.sy[p];
        on = true;
    } else if (g_gun.stick[p]) {
        if (m > 0.1f) {
            const float k = 4.0f * m;
            g_gun.sx[p] = fmaxf(-1.0f, fminf(1.0f, g_gun.sx[p] + vx * k * dt));
            g_gun.sy[p] = fmaxf(-1.0f, fminf(1.0f, g_gun.sy[p] + vy * k * dt));
        }
        x = g_gun.sx[p];
        y = g_gun.sy[p];
        on = true;
    } else {
        on = at_mouse;
    }
    on = on && !off;
    g_gun.off[p] = off;
    memset(s, 0, sizeof(*s));
    s->analog[0] = fire ? 0xFF : 0;     /* a gun's trigger is its A (the XDK's XINPUT_GAMEPAD) */
    static const int k_an[5] = {IG_B, IG_X, IG_Y, IG_BLACK, IG_WHITE};
    for (int i = 0; i < 5; i++) {
        s->analog[1 + i] = (uint8_t)lrintf(fminf(1.0f, v[k_an[i]]) * 255.0f);
    }
    static const struct {
        int in;
        uint16_t bit;
    } k_bit[6] = {{IG_UP, NC_PAD_DPAD_UP},   {IG_DOWN, NC_PAD_DPAD_DOWN}, {IG_LEFT, NC_PAD_DPAD_LEFT},
                  {IG_RIGHT, NC_PAD_DPAD_RIGHT}, {IG_START, NC_PAD_START},     {IG_BACK, NC_PAD_BACK}};
    for (int i = 0; i < 6; i++) {
        if (v[k_bit[i].in] > 0.5f) {
            s->buttons |= k_bit[i].bit;
        }
    }
    /* its thumbstick (sThumbRX, RY), as the left stick's settings have a stick */
    float tx, ty;
    im_stick(v[IG_TRIGHT] - v[IG_TLEFT], v[IG_TUP] - v[IG_TDOWN], g_map.deadzone[0], g_map.stick_antidz[0],
             g_map.stick_range[0], g_map.stick_round[0], &tx, &ty);
    s->rx = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, tx)) * 32767.0f);
    s->ry = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, ty)) * 32767.0f);
    if (on) {
        s->buttons |= NC_PAD_GUN_ONSCREEN;
        s->lx = (int16_t)lrintf(x * 32767.0f);
        s->ly = (int16_t)lrintf(-y * 32767.0f);
        if (!s->lx && !s->ly) {
            s->lx = 1;          /* 0,0 is also a gun's "off the screen" */
        }
    }
}

/* The guns' sights over the game (overlay_tick): a ring in the player's
 * colour, fainter off the screen; the mouse's where it is as this is drawn */
static bool gun_sights(bool draw)
{
    /* green, red, yellow and blue, players 1 to 4 */
    static const UiColor k_col[4] = {
        {0x50, 0xE0, 0x50, 0xFF}, {0xF0, 0x40, 0x30, 0xFF}, {0xF8, 0xD0, 0x30, 0xFF}, {0x40, 0x90, 0xFF, 0xFF}};
    const uint64_t now = SDL_GetTicksNS();
    float r[4];
    hle_present_frame_rect(r);
    bool any = false;
    for (int p = 0; p < 4; p++) {
        /* (a port the game has: plugged in) */
        if (!(g_pad_mask >> p & 1) || !g_gun.at[p] || now - g_gun.at[p] > 200000000u || r[2] <= r[0]) {
            continue;
        }
        if (g_map.gun_sight < (g_gun.stick[p] ? 1 : 2)) {
            continue;   /* (none, or the mouse's hidden: a real gun working as one) */
        }
        float x = g_gun.sx[p], y = g_gun.sy[p];
        bool off = g_gun.off[p];
        if (!g_gun.stick[p]) {
            bool seen;
            if (!g_gun.mouse || g_gun.mp != p || !gun_mouse_xy(&x, &y, &seen)) {
                continue;
            }
            off |= !seen;   /* (over the bars beside the frame) */
        }
        any = true;
        if (!draw) {
            continue;
        }
        const float cx = ((r[0] + (x + 1.0f) * 0.5f * (r[2] - r[0])) + 1.0f) * 0.5f * ui_w();
        const float cy = ((r[1] + (y + 1.0f) * 0.5f * (r[3] - r[1])) + 1.0f) * 0.5f * ui_h();
        const float rad = fmaxf(9.0f, ui_h() * 0.018f), t = fmaxf(1.5f, rad * 0.16f);
        const UiColor c = ui_alpha(k_col[p], off ? 0.35f : 0.95f);
        const UiColor dark = {0, 0, 0, (uint8_t)(off ? 50 : 140)};
        ui_ring(cx, cy, rad, rad, 0, t + 2.0f, dark);
        ui_ring(cx, cy, rad, rad, 0, t, c);
        ui_rect(cx - rad * 1.6f, cy - t / 2, rad * 0.9f, t, c);
        ui_rect(cx + rad * 0.7f, cy - t / 2, rad * 0.9f, t, c);
        ui_rect(cx - t / 2, cy - rad * 1.6f, t, rad * 0.9f, c);
        ui_rect(cx - t / 2, cy + rad * 0.7f, t, rad * 0.9f, c);
        ui_circle(cx, cy, t * 0.8f, c);
    }
    return any;
}

/* ------------------------------------------------------------ an arcade's cabinet */

/* The cabinet's Test or Service button the in-game menu pressed, or the
 * two: held a third of a second once the game runs again, long enough for
 * the game's reads of its I/O board to see it */
static struct {
    bool on;
    uint64_t until;     /* ns */
} g_cab;

static void cabinet_press(int act)
{
    g_cab.on = true;
    g_cab.until = SDL_GetTicksNS() + 330000000ull;
    if (act != DASH_INGAME_SERVICE) {
        nc_jvs_set_test(true);
    }
    if (act != DASH_INGAME_TEST) {
        nc_jvs_set_service(true);
    }
}

void nc_win_cabinet_press(bool test)
{
    cabinet_press(test ? DASH_INGAME_TEST : DASH_INGAME_SERVICE);
}

/* The cabinet's buttons on shortcuts of their own (IM_HK_TEST,
 * IM_HK_SERVICE): down while the key or the controller's button is, a
 * tenth of a second at least (a tap the game's reads of its I/O board still
 * see), so a test menu's thirty presses are thirty */
static struct {
    bool held, down;
    uint64_t until;     /* ns: the shortest press's end */
} g_cab_key[2];         /* Test, Service */

static void cabinet_line(int which, bool down)
{
    if (which) {
        nc_jvs_set_service(down);
    } else {
        nc_jvs_set_test(down);
    }
}

static void cabinet_key(int which, bool down)
{
    if (down) {
        g_cab_key[which].held = g_cab_key[which].down = true;
        g_cab_key[which].until = SDL_GetTicksNS() + 100000000ull;
        cabinet_line(which, true);
    } else {
        g_cab_key[which].down = false;
    }
}

/* Player 1's card, as the in-game menu's row says: put in the reader's slot
 * (the game takes it when it wants one), or out of it and the machine */
static void card_toggle(void)
{
    if (nc_card_inside()) {
        nc_card_remove();
    } else {
        nc_card_insert();
    }
}

void nc_win_card_toggle(void)
{
    card_toggle();
}

static void cabinet_tick(void)
{
    const uint64_t now = SDL_GetTicksNS();
    if (g_cab.on && now >= g_cab.until) {
        for (int i = 0; i < 2; i++) {
            if (!g_cab_key[i].held) {
                cabinet_line(i, false);
            }
        }
        g_cab.on = false;
    }
    for (int i = 0; i < 2; i++) {
        if (g_cab_key[i].held && !g_cab_key[i].down && now >= g_cab_key[i].until) {
            g_cab_key[i].held = false;
            if (!g_cab.on) {
                cabinet_line(i, false);
            }
        }
    }
}

static void update_pads(bool focused)
{
    replug_tick();
    cabinet_tick();
    const bool *keys = SDL_GetKeyboardState(NULL);
    static bool kept[SDL_SCANCODE_COUNT];
    if (g_hk_any_eaten) {
        memcpy(kept, keys, sizeof(kept));
        bool any = false;
        for (int i = 0; i < SDL_SCANCODE_COUNT; i++) {
            if (g_hk_eaten[i] && !keys[i]) {
                g_hk_eaten[i] = false;      /* let go */
            }
            if (g_hk_eaten[i]) {
                kept[i] = false;
                any = true;
            }
        }
        g_hk_any_eaten = any;
        keys = kept;
    }
    /* the controllers another program's while the window is behind it,
     * when asked (pad.bgignore, #592): the game's at rest, no rumble */
    const bool pads = g_front || !g_map.bg_ignore;
#ifdef __ANDROID__
    /* the player the touch screen's controller plays (touch.h), -1 none */
    const int touch_p = im_touch_player_of(g_map.device);
    touch_set_player(touch_p);
#endif
    bool sbc_seen = false, mouse_gun = false;
    int forced_wk = -1;     /* the wheel a Chihiro game's motor drives */
    const bool usb_kb = nc_kbd_on();    /* the title has the keyboard as one (#939) */
    if (usb_kb) {
#ifdef __ANDROID__
        bool down[SDL_SCANCODE_COUNT];      /* and the touch screen's */
        touch_kbd_keys(focused ? keys : NULL, down);
        nc_kbd_set(down);
#else
        nc_kbd_set(focused ? keys : NULL);
#endif
    }
    for (unsigned i = 0; i < 4; i++) {
        NcPadState s;
        memset(&s, 0, sizeof(s));
        SDL_Gamepad *pad = pads ? player_pad((int)i) : NULL;
        /* a wheel, or the port showing one: the wheel's inputs (#556) */
        const int wk = pads ? player_wheel((int)i) : -1;
        /* the keyboard: player 1 on auto, any player set to it; while the
         * title has it as a USB one, player 1 on auto with another controller
         * leaves it to the writing */
        bool other = pad || wk >= 0;
#ifdef __ANDROID__
        other |= (int)i == touch_p;
#endif
        const bool kb = focused && (g_map.device[i] == -1 || (i == 0 && g_map.device[i] == 0 && !(usb_kb && other)));
        ImPad m;
        im_mouse_buttons(g_mbuttons, g_mgrab);
        const int kind = im_kind_of(g_map.kind[i], g_map.kind_global[i], (int)i, wk >= 0, g_title_id);
        if (kind == IM_KIND_SBC) {
            /* the Steel Battalion controller (#373) */
            sbc_seen |= g_sbp.player == (int)i;
            sbc_update((int)i, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad, kb && i == 0 && g_mgrab);
            continue;
        }
        if (kind == IM_KIND_GUN) {
            /* a light gun: its own inputs */
            bool touch = false;
#ifdef __ANDROID__
            touch = (int)i == touch_p && touch_shown();
#endif
            gun_update((int)i, &s, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad, kb || touch, touch);
            if (i == 0) {
                nc_auto_pad(&s);
            }
            if ((kb || touch) && g_gun.mx >= 0 && !g_gun.stick[i] && !mouse_gun) {
                mouse_gun = true;
                g_gun.mp = (int)i;
            }
        } else {
            if (wk >= 0 || kind == IM_KIND_WHEEL) {
                im_read_wheel(&g_map, (int)i, wk, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad,
                              kb && i == 0 && g_mgrab, &m);
            } else {
                im_read_mouse(&g_map, (int)i, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad,
                              kb && i == 0 && g_mgrab, &m);
            }
            s.buttons = m.buttons;
            memcpy(s.analog, m.analog, sizeof(s.analog));
            s.lx = m.lx;
            s.ly = m.ly;
            s.rx = m.rx;
            s.ry = m.ry;
            if (i == 0) {
                nc_auto_pad(&s);
            }
            /* toggled and held buttons (#543), on what the game would get */
            m.buttons = s.buttons;
            memcpy(m.analog, s.analog, sizeof(m.analog));
            im_apply_modes(&g_map, (int)i, &m, SDL_GetTicks());
            s.buttons = m.buttons;
            memcpy(s.analog, m.analog, sizeof(s.analog));
        }
#ifdef __ANDROID__
        if ((int)i == touch_p && kind != IM_KIND_GUN) {
            touch_pad(&s);      /* the touch screen's controller over the rest (a gun's: gun_update) */
        }
#endif
        nc_pad_set(i, &s);
        uint16_t l = 0, r = 0;
        nc_pad_rumble(i, &l, &r);
        SDL_Gamepad *rp = pad ? pad : player_pad((int)i);
        const int what = kind == IM_KIND_GUN ? IM_SHAKE_GUN : wk >= 0 && !rp ? IM_SHAKE_WHEEL : IM_SHAKE_PAD;
        l = pads ? im_rumble(&g_map, what, l) : 0;   /* at the strength set (#543) */
        r = pads ? im_rumble(&g_map, what, r) : 0;
        /* player 1's wheel with force feedback: a Chihiro game's motor
         * turns it, at its own strength (its shakes come with it) */
        bool forced = false;
        if (i == 0 && wk >= 0) {
            NcWheelForce f;
            nc_wheel_force(&f);
            const float gain = (float)im_rumble(&g_map, IM_SHAKE_WHEEL, 16384) / 16384.0f;
            forced = wh_force(wk, f.on && gain > 0 ? &f : NULL, gain);
            forced_wk = forced ? wk : -1;
        }
#ifdef __ANDROID__
        if ((int)i == (touch_vibrate_always() ? 0 : touch_p)) {
            touch_rumble(l, r);     /* (the device's own: while its touch controller plays, or always, #836) */
        }
#endif
        if ((rp || (wk >= 0 && !forced)) && (l != g_rumble[i][0] || r != g_rumble[i][1])) {
            if (rp) {
                SDL_RumbleGamepad(rp, l, r, l || r ? 1000 : 0);
            } else {
                SDL_RumbleJoystick(wh_joystick(wk), l, r, l || r ? 1000 : 0);    /* (a wheel that has it) */
            }
            g_rumble[i][0] = l;
            g_rumble[i][1] = r;
        }
    }
    for (int k = 0; k < wh_count(); k++) {
        if (k != forced_wk) {
            wh_force(k, NULL, 0);   /* (at rest: not player 1's, the game's motor stopped) */
        }
    }
    if (!sbc_seen) {
        g_sbp.open = g_sbp.settle = false;  /* (its port isn't one any more) */
    }
    gun_pointer(mouse_gun);
    g_gun.moved = false;
}

/* ------------------------------------------------------------ states */

/* states\<TITLE ID>.<version>\slot<N>.hxs, its picture slot<N>.jpg beside (.bmp from
 * before 1.0.105) */
static void state_path(int slot, char *out, size_t n)
{
    char dir[MAX_PATH + 64];
    snprintf(dir, sizeof(dir), "%sstates", g_data_dir);
    mkdir(dir, 0775);
    snprintf(dir, sizeof(dir), "%sstates/%s", g_data_dir, g_key);
    mkdir(dir, 0775);
    snprintf(out, n, "%s/slot%d.hxs", dir, slot);
}

/* The save runs on a thread of its own: it
 * waits for the GPU to park at a frame, which the window's thread presents
 * meanwhile (from that thread, it waited on itself). */
static SDL_AtomicInt g_saving;
static SDL_AtomicInt g_saved_slot;  /* for the notice: slot + 1, or -1 not now (overlay_tick) */
static void notice(const char *text, const char *after_file);

static void *save_thread(void *arg)
{
    const int slot = (int)(intptr_t)arg;
    char path[MAX_PATH * 2];
    state_path(slot, path, sizeof(path));
    /* the state taken with the game held, then (the game going on) its
     * picture asked for at once, the frame it was taken at still on the
     * screen, and the file written (#401: the write held the game too) */
    const char *err = nc_state_save_begin(path);
    char pic[MAX_PATH * 2];
    if (!err) {
        /* its picture: the frame shown, the dashboard's thumbnail */
        snprintf(pic, sizeof(pic), "%.*s.bmp", (int)(strlen(path) - 4), path);
        remove(pic);                        /* (an older one's picture) */
        snprintf(pic, sizeof(pic), "%.*s.jpg", (int)(strlen(path) - 4), path);
        remove(pic);
        hle_present_shot(pic);
        err = nc_state_save_finish();
    }
    nc_log("xbased-app", "savestate %d: %s", slot, err ? err : "saved");
    if (!err) {
        /* the notice after the picture: not in it */
        for (int i = 0; i < 100 && GetFileAttributesA(pic) == INVALID_FILE_ATTRIBUTES; i++) {
            SDL_Delay(10);
        }
    }
    SDL_SetAtomicInt(&g_saved_slot, err ? -1 : slot + 1);
    SDL_SetAtomicInt(&g_saving, 0);
    return NULL;
}

static char g_bootanim[512];    /* (below: the boot animation's run) */

static void save_state(int slot)
{
    if (g_bootanim[0] || SDL_GetAtomicInt(&g_core_state) != 1 || !hle_pb_active()) {
        nc_log("xbased-app", "savestate: not available now");
        SDL_SetAtomicInt(&g_saved_slot, -1);
        return;
    }
    if (!SDL_CompareAndSwapAtomicInt(&g_saving, 0, 1)) {
        return; /* one at a time */
    }
    pthread_t t;
    if (pthread_create(&t, NULL, save_thread, (void *)(intptr_t)slot) == 0) {
        pthread_detach(t);
    } else {
        SDL_SetAtomicInt(&g_saving, 0);
    }
}

/* A savestate still being written: its file, before it's read or the run
 * ends (run_end) */
static void saves_finish(void)
{
    for (int i = 0; i < 500 && SDL_GetAtomicInt(&g_saving); i++) {
        SDL_Delay(10);
    }
}

static void load_state(int slot)
{
    if (g_bootanim[0]) {
        nc_log("xbased-app", "savestate %d: not during the boot animation", slot);
        return;
    }
    saves_finish();
    char path[MAX_PATH * 2], opt[MAX_PATH * 2 + 16];
    state_path(slot, path, sizeof(path));
    const char *err = nc_state_compat(path);
    if (err) {
        nc_log("xbased-app", "savestate %d: %s", slot, err);
        return;
    }
    snprintf(opt, sizeof(opt), "loadstate=%s", path);
    run_next(NEXT_AGAIN, opt);
}

/* A render scale or shaders' mode changed in the in-game menu (#567): the
 * renderer's images and pipelines are made for the run's, so the game goes
 * on in a run with the new one, from a state taken as the menu closes, the
 * way a state loads (the frame holds the picture meanwhile). The window's
 * loop starts the run once the state is written (reload_poll); that run
 * deletes it once it plays (g_reload_tmp). */
static bool g_online;               /* (below) */
static SDL_AtomicInt g_reload;     /* 1: the state written, run again; -1 it couldn't be */
static char g_reload_path[MAX_PATH * 2];
static char g_reload_tmp[MAX_PATH * 2];    /* this run's own, loaded: deleted once it plays */

static void *reload_thread(void *arg)
{
    (void)arg;
    const char *err = nc_state_save_begin(g_reload_path);
    if (!err) {
        err = nc_state_save_finish();
    }
    if (err) {
        nc_log("xbased-app", "the state to go on from: %s (the setting applies at the next start)", err);
    }
    SDL_SetAtomicInt(&g_reload, err ? -1 : 1);
    SDL_SetAtomicInt(&g_saving, 0);
    return NULL;
}

static void reload_start(const char *why)
{
    if (g_online || g_bootanim[0] || SDL_GetAtomicInt(&g_core_state) != 1 || !hle_pb_active()) {
        nc_log("xbased-app", "%s: at the next start (no state can be taken now)", why);
        return;
    }
    saves_finish();
    if (!SDL_CompareAndSwapAtomicInt(&g_saving, 0, 1)) {
        return;
    }
    char p[MAX_PATH * 2];
    state_path(0, p, sizeof(p));            /* (its folder made) */
    char *s = strrchr(p, '/');
    snprintf(g_reload_path, sizeof(g_reload_path), "%.*s/reload.hxs", s ? (int)(s - p) : 0, p);
    nc_log("xbased-app", "%s: the game goes on in a run with it, from a state taken now", why);
    pthread_t t;
    if (pthread_create(&t, NULL, reload_thread, NULL) == 0) {
        pthread_detach(t);
    } else {
        SDL_SetAtomicInt(&g_saving, 0);
    }
}

/* the window's loop: the reload's run once its state is written, and this
 * run's own reload state gone once the game plays */
static void reload_poll(void)
{
    if (SDL_SetAtomicInt(&g_reload, 0) > 0) {
        char opt[MAX_PATH * 2 + 16];
        snprintf(opt, sizeof(opt), "loadstate=%s", g_reload_path);
        run_next(NEXT_AGAIN, opt);
    }
    if (g_reload_tmp[0] && SDL_GetAtomicInt(&g_core_state) == 1) {
        remove(g_reload_tmp);
        if (!SDL_GetAtomicInt(&g_saving)) {
            nc_cache_gc(g_reload_tmp);      /* the cache copies only it used */
        }
        g_reload_tmp[0] = 0;
    }
}

static bool g_uncap;    /* the run's frame rate setting (fast forward goes back to it) */
/* online mode (a game's "online", #278): the game as the console runs it for
 * playing with others (Insignia bans players whose emulators run faster or
 * patched): its original frame rate, no patches, mods or cheats, and no fast
 * forward. The disc's speed stays the game's (#663): loading faster gives no
 * advantage, as a console playing the game from its hard disk loads faster,
 * and Halo 2's map copies at the drive's speed made its online loads long. */
static bool g_online;
static int g_crop[4];   /* cropl=, cropr=, cropt=, cropb= of the run's options (croph=, cropv= two at once) */
static int g_maxfps = -1;   /* maxfps=: an uncapped game's limit (-1 the display's refresh, 0 none) */

#ifdef __linux__
/* Linux: the window's display mode, the vblank's check on the period the
 * presents' completions give (vk/swapchain.c, nv2a.c), looked at again now
 * and then (another mode, another display). */
static void display_nominal(SDL_Window *w)
{
    static uint64_t s_last, s_told;
    const uint64_t now = SDL_GetTicksNS();
    if (s_last && now - s_last < 2000000000ull) {
        return;
    }
    s_last = now;
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
    uint64_t ns = 0;
    if (m && m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0) {
        ns = 1000000000ull * (uint64_t)m->refresh_rate_denominator / (uint64_t)m->refresh_rate_numerator;
    } else if (m && m->refresh_rate >= 20.0f) {
        ns = (uint64_t)(1e9 / m->refresh_rate);
    }
    ns = ns >= 2000000ull && ns <= 50000000ull ? ns : 0;
    nc_dev_nv2a_display_nominal(ns);
    if (ns != s_told) {
        s_told = ns;
        nc_log("xbased-app", "vsync: the display runs at %.3f Hz", ns ? 1e9 / ns : 0.0);
    }
}
#endif

static int g_fps_cap;   /* ... its limit, uncapped (0: none) */
static float g_volume = 1.0f;
#ifdef XBASED_UWP
static bool g_mute_bg = false;  /* (the Xbox: the console sets the sound of an app behind) */
#else
static bool g_mute_bg = true;   /* silent while the window isn't the active one */
#endif

static char g_shot_asked[MAX_PATH + 128];  /* the shortcut's picture, its end not seen yet */
static double g_shot_asked_t;

/* screenshots\<title>-<date>.jpg in the data folder: said in the log, and a
 * notice once it is written or why it wasn't (screenshot_end) */
static void screenshot(void)
{
    char dir[MAX_PATH + 32], p[MAX_PATH + 128];
    snprintf(dir, sizeof(dir), "%sscreenshots", g_data_dir);
    mkdir(dir, 0775);
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(p, sizeof(p), "%s/%s-%04d%02d%02d-%02d%02d%02d.jpg", dir, g_key, t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
    hle_present_shot_game(p);       /* the game's picture, the black bars around it left out (#468) */
    nc_log("xbased-app", "screenshot: %s", p);
    snprintf(g_shot_asked, sizeof(g_shot_asked), "%s", p);
    g_shot_asked_t = ui_time();
    notice(T(S_SHOT_SAVED), p);
}

/* (each refresh) the shortcut's picture not had: said, instead of the
 * notice that waits for its file (nothing seen, nothing in the log, #383) */
static void screenshot_end(void)
{
    if (!g_shot_asked[0]) {
        return;
    }
    char why[160] = "";
    const int end = hle_present_shot_end(g_shot_asked, why, sizeof(why));
    if (end < 0 || (!end && ui_time() - g_shot_asked_t > 5)) {
        nc_log("xbased-app", "screenshot: not saved (%s)", end < 0 ? why : "no picture shown in 5 s");
        notice(T(S_SHOT_FAILED), NULL);
        g_shot_asked[0] = 0;
    } else if (end > 0) {
        g_shot_asked[0] = 0;
    }
}

/* ------------------------------------------------------------ the overlay */

/* The interface is the game's overlay (ui_init_overlay): its presenter
 * composites it over the picture in its own window pass, so the window is
 * never handed to anything else. Up only while something is drawn (the
 * in-game menu, a transition, a notice); otherwise the presenter draws as
 * if there were none. */
static bool g_fx = true;        /* ui.fx: the transitions */
static UiTex *g_hold;           /* the picture the run before this one left (run_end) */
/* where the window had it, and the part of it in sight (hle_present_frame_rect,
 * _sight): over the whole window a 4:3 game's came out stretched for a moment (#860) */
static float g_hold_at[4], g_hold_in[4], g_hold_next_at[4], g_hold_next_in[4];
static int g_boot;              /* 0 before the first frame, 1 coming in, 2 done */
static double g_boot_t0;
static bool g_ov_up;            /* an overlay of the window loop's is set */
static char g_notice[200];
static double g_notice_t0;
static double g_notice_len = 2.4;   /* how long it shows, its last 0.4 s fading */
static bool g_notice_held;      /* the notice stays up (the drive's disc out) */
static char g_notice_file[MAX_PATH + 160];  /* shown once this is written (a picture) */
#ifdef _WIN32
#else
#endif

static void ov_present(void)
{
    if (g_nw.width <= 0 || !nc_present_frame(&g_nw)) {
        SDL_Delay(8);
    }
}

/* The window's size now, in pixels: what is drawn in it goes under the rows
 * a Mac's camera takes at the top of its screen, which full screen covers
 * too (#887) */
static void win_size(void)
{
    int pw = 0, ph = 0, top = 0;
    if (!g_nw.sdl_window || !SDL_GetWindowSizeInPixels(g_nw.sdl_window, &pw, &ph) || pw <= 0 || ph <= 0) {
        return;
    }
#ifdef __APPLE__
    SDL_Rect r;
    if ((SDL_GetWindowFlags(g_nw.sdl_window) & SDL_WINDOW_FULLSCREEN) && SDL_GetWindowSafeArea(g_nw.sdl_window, &r)) {
        top = (int)ceilf((float)r.y * SDL_GetWindowPixelDensity(g_nw.sdl_window));
    }
#endif
    const char *e = nc_devenv("XBASED_WINTOP");     /* debug: that many rows, on any system */
    top = e ? atoi(e) : top;
    top = top > 0 && top < ph / 2 ? top : 0;
    g_nw.width = pw;
    g_nw.height = ph - top;
    g_nw.top = top;
}

int nc_win_top(void)
{
    return g_nw.top;
}

static void ov_size(int *w, int *h)
{
    win_size();     /* (the dashboard's own loop never sees the game loop's resize events, and a
                     * stale size stretched its picture) */
    *w = g_nw.width;
    *h = g_nw.height;
}

/* The mouse held for a game's stick (#255, mouse.stick): a click in the
 * window takes it (the click isn't the game's), Esc, the in-game menu or
 * another window in front let it go. Held, the pointer is hidden and kept
 * in the window and its moves are raw (SDL's relative mode).
 * The moves and buttons go to player 1's pad (im_read_mouse). */
static void mouse_hold(bool on)
{
    if (on == g_mgrab) {
        return;
    }
    g_mgrab = on;
    g_mbuttons = 0;
    im_mouse_buttons(0, on);
    if (g_mgrab_win) {
        SDL_SetWindowRelativeMouseMode(g_mgrab_win, on);
    }
    nc_log("xbased-app", "mouse %s", on ? "held for the game's stick (Esc lets it go)" : "let go");
}

#ifdef XBASED_DEVCTL
/* (dev control) player 1's light gun aimed and fired as the mouse would (win_devctl.h) */
void nc_win_dev_gun(int on, float x, float y, uint32_t buttons)
{
    g_dev_gun.on = on != 0;
    g_dev_gun.x = x;
    g_dev_gun.y = y;
    g_dev_gun.buttons = buttons;
}

/* (dev control) the mouse as held, without the real one taken (win_devctl.h) */
void nc_win_dev_mouse(float dx, float dy, uint32_t buttons, int held)
{
    if (held >= 0) {
        g_mgrab = held != 0;
        im_mouse_buttons(0, g_mgrab);
    }
    g_mbuttons = g_mgrab ? buttons : 0;
    im_mouse_move(dx, dy);
}

/* (dev control) a finger on the screen, or Android's back (win_devctl.h) */
void nc_win_dev_touch(const char *what, int finger, float x, float y)
{
    SDL_Event e = {0};
    if (!strcmp(what, "back")) {
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.key = SDLK_AC_BACK;
        e.key.down = true;
        SDL_PushEvent(&e);
        return;
    }
    int n = 0;
    SDL_Window **win = SDL_GetWindows(&n);
    e.type = !strcmp(what, "down") ? SDL_EVENT_FINGER_DOWN
             : !strcmp(what, "up") ? SDL_EVENT_FINGER_UP
                                   : SDL_EVENT_FINGER_MOTION;
    e.tfinger.windowID = n ? SDL_GetWindowID(win[0]) : 0;
    e.tfinger.touchID = 1;
    e.tfinger.fingerID = (SDL_FingerID)finger + 1;
    e.tfinger.x = x;
    e.tfinger.y = y;
    SDL_free(win);
    SDL_PushEvent(&e);
}
#endif

/* The pointer over the game: hidden, shown as the mouse moves (2 pixels in
 * all) or clicks, hidden again after 3 still seconds, as the dashboard's */
static double g_play_ptr_at;    /* when it showed; 0 hidden */
static float g_play_moved;

static void play_pointer(float moved)
{
    if (g_mgrab || g_gun.mouse) {
        return;         /* the mouse held for the game, or aiming a light gun (its sight): no pointer */
    }
    g_play_moved += moved;
    if (g_play_moved < 2) {
        return;
    }
    g_play_moved = 0;
    if (g_play_ptr_at <= 0) {
        SDL_ShowCursor();
    }
    g_play_ptr_at = SDL_GetTicks() / 1000.0;
}

static void play_pointer_tick(void)
{
    if (g_gun.mouse) {
        return;
    }
    if (g_play_ptr_at > 0 && SDL_GetTicks() / 1000.0 - g_play_ptr_at > 3) {
#ifdef XBASED_UWP
        ptr_hide(g_play_win);
#else
        SDL_HideCursor();
#endif
        g_play_ptr_at = 0;
        g_play_moved = 0;
    }
}

static void play_pointer_off(void)
{
#ifdef XBASED_UWP
    ptr_hide(g_play_win);
#else
    SDL_HideCursor();
#endif
    g_play_ptr_at = 0;
    g_play_moved = 0;
}

static bool ov_ok(void)
{
    return ui_is_overlay() && hle_ov_ready();
}

/* Out of the game: its picture breaks into shards, black behind (what the
 * dashboard comes up on). Not on the way back to the dashboard that started
 * it: that one's own (the launch's break in reverse, with its sound, dash.c)
 * is the transition there, and both, one after the other, broke the picture
 * twice (fx_to_dash). */
static void fx_out(void)
{
    if (!ov_ok()) {
        return;
    }
    const double t0 = ui_time();
    for (;;) {
        const float k = g_fx ? (float)((ui_time() - t0) / 0.25) : 1.0f;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
        }
        nc_auto_tick();     /* scripted pictures of it too */
        ui_begin();
        ui_cover(true);
        ui_fx_shatter(ui_scene(false), k);
        ui_end();
        if (k >= 1) {
            break;
        }
    }
    g_ov_up = true;     /* black stays up */
}

/* the run goes back to the dashboard that started it, which plays its way back */
static bool fx_to_dash(int next)
{
    return next == NEXT_DASH && g_from_dash;
}

static void notice(const char *text, const char *after_file)
{
    snprintf(g_notice, sizeof(g_notice), "%s", text);
    snprintf(g_notice_file, sizeof(g_notice_file), "%s", after_file ? after_file : "");
    g_notice_t0 = after_file ? 0 : ui_time();
    g_notice_len = SDL_clamp(strlen(text) / 20.0, 2.4, 8.0);   /* time to read it */
}

static void presets_tick(void);

/* Each refresh of the window's loop, before it: the overlay it needs, if
 * any. Before the game's first frame, the picture the run before left (or
 * black); then that picture fading into the game's, or the game's rushing
 * in out of white; a notice over the game a moment. */
static void overlay_tick(void)
{
    screenshot_end();
    presets_tick();
    if (!ui_is_overlay()) {
        return;
    }
    const int saved = SDL_SetAtomicInt(&g_saved_slot, 0);
    if (saved) {
        char t[200];
        if (saved > 0) {
            snprintf(t, sizeof(t), T(S_STATE_SAVED), saved - 1);
        } else {
            snprintf(t, sizeof(t), "%s", T(S_STATE_NOT_NOW));
        }
        notice(t, NULL);
    }
    if (g_notice_file[0] && GetFileAttributesA(g_notice_file) != INVALID_FILE_ATTRIBUTES) {
        g_notice_file[0] = 0;   /* written: the notice now, not in the picture */
        g_notice_t0 = ui_time();
    }
    const double now = ui_time();
    static bool ram_told, debug_told, twin_told;
    if (!ram_told && nc_ram_image_result() == NC_RAM_NO_ROOM && nc_present_shown()) {
        ram_told = true;
        notice(T(S_RAM_NO_ROOM), NULL);     /* (#696: read from the disc as always) */
    } else if (!twin_told && nc_net_twin()) {
        twin_told = true;                   /* (#738: a copied folder's) */
        notice(T(S_NET_TWIN), NULL);
    } else if (!debug_told && nc_present_shown() && !g_notice[0]) {
        /* the ini files' debug options on, as the game starts (#794): none forgotten */
        debug_told = true;
        char list[120], t[200];
        if (nc_debug_list(list, sizeof(list))) {
            snprintf(t, sizeof(t), T(S_DEBUG_ON_GAME), list);
            notice(t, NULL);
            g_notice_len = 6.0;
        }
    }
    const int ram = nc_ram_image_progress();
    if (ram >= 0 && g_boot < 2 && !nc_present_shown()) {
        /* the game's image read into memory before it boots (#696): how far */
        ui_begin();
        if (g_hold) {
            ui_fill_at(g_hold, g_hold_at, g_hold_in, UI_WHITE);
            ui_rect(0, 0, ui_w(), ui_h(), (UiColor){0, 0, 0, 150});
        }
        const float w = 420, x = (ui_w() - w) / 2, y = ui_h() - 120;
        char t[160];
        snprintf(t, sizeof(t), "%s  %d%%", T(S_RAM_LOADING), ram / 10);
        ui_text_fit(ui_w() / 2, y, t, 20, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER, ui_w() - 80);
        ui_round(x, y + 36, w, 8, 4, (UiColor){0x20, 0x30, 0x18, 0xFF});
        ui_round(x, y + 36, w * (float)ram / 1000.0f, 8, 4, UI_GREEN);
        ui_overlay_submit(true);
        g_ov_up = true;
        return;
    }
    if (g_boot < 2) {
        const bool shown = nc_present_shown();
        if (!shown && (g_hold || g_fx)) {
            ui_begin();
            if (g_hold) {
                ui_fill_at(g_hold, g_hold_at, g_hold_in, UI_WHITE);
                /* a while on: darker, and the console's ring turning */
                const float d = (float)(now - 0.8);
                if (d > 0) {
                    ui_rect(0, 0, ui_w(), ui_h(), (UiColor){0, 0, 0, (uint8_t)(d > 1 ? 110 : 110 * d)});
                    const float a = d > 0.5f ? 1.0f : d * 2;
                    ui_ring(ui_w() - 64, ui_h() - 64, 22, 22, 0, 3, ui_alpha(UI_GREEN_DIM, 0.6f * a));
                    const float r = (float)(now * 5.0);
                    for (int i = 0; i < 3; i++) {
                        ui_circle(ui_w() - 64 + 22 * cosf(r + i * 0.35f), ui_h() - 64 + 22 * sinf(r + i * 0.35f),
                                  3.2f - i * 0.6f, ui_alpha(UI_GREEN_HI, a * (1 - i * 0.25f)));
                    }
                }
            }
            ui_overlay_submit(true);
            g_ov_up = true;
            return;
        }
        if (shown && g_boot == 0) {
            g_boot = 1;
            g_boot_t0 = now;
        }
        const double len = g_hold ? 0.3 : 0.21;
        if (g_boot == 1 && now - g_boot_t0 < len && (g_hold || g_fx)) {
            const float k = (float)((now - g_boot_t0) / len);
            ui_begin();
            if (g_hold) {
                ui_fill(ui_scene(false), UI_WHITE);
                ui_fill_at(g_hold, g_hold_at, g_hold_in, ui_alpha(UI_WHITE, 1 - k));
            } else {
                ui_fx_flash_in(ui_scene(false), k, (UiColor){255, 255, 255, 230});
            }
            ui_overlay_submit(true);
            g_ov_up = true;
            return;
        }
        if (shown || !(g_hold || g_fx)) {
            g_boot = 2;
            if (g_hold) {
                ui_texture_free(g_hold);
                g_hold = NULL;
            }
        }
    }
    if (g_sbp.open) {
        /* the Steel Battalion controller's panel (#373), the game going on under it */
        uint8_t lights[NC_SBC_LIGHTS], sw;
        int gear, tuner;
        nc_sbc_lights((unsigned)g_sbp.player, lights);
        im_sbc_status(g_sbp.player, &sw, &gear, &tuner);
        ui_begin();
        const float w = fminf(ui_w() * 0.94f, ui_h() * 0.78f / 0.6f), h = w * 0.6f;
        const float x = (ui_w() - w) / 2, y = (ui_h() - h) / 2 - 18;
        sbc_draw(x, y, w, g_sbp.sel, lights, NULL, sw, gear, tuner);
        ui_text_fit(ui_w() / 2, y + h + 18, T(S_SB_HINT), 18, UI_FONT_REGULAR, UI_GREEN_HI, UI_ALIGN_CENTER, w);
        nc_osd_draw();
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_notice_held && g_notice[0] && g_notice_t0 > 0 && now - g_notice_t0 > 1.0) {
        g_notice_t0 = now - 1.0;
    }
    if (g_notice[0] && g_notice_t0 > 0 && now - g_notice_t0 < g_notice_len) {
        const float t = (float)(now - g_notice_t0), len = (float)g_notice_len;
        const float a = t < 0.15f ? t / 0.15f : t > len - 0.4f ? (len - t) / 0.4f : 1.0f;
        ui_begin();
        ui_set_alpha(a);
        /* a long one (the debug options', #794) smaller to fit the window, cut only past that */
        float sz = 22, tw = ui_text_width(g_notice, sz, UI_FONT_REGULAR);
        const float room = ui_w() - 120;
        if (tw > room) {
            const float fit = sz * room / tw * 0.96f;    /* (the glyphs' widths don't scale exactly) */
            sz = fit < 13 ? 13 : fit;
            tw = ui_text_width(g_notice, sz, UI_FONT_REGULAR);
        }
        const float w = (tw < room ? tw : room) + 56;
        const float x = (ui_w() - w) / 2, y = ui_h() - 96 + (1 - a) * 12;
        ui_round(x, y, w, 46, 23, (UiColor){0x08, 0x16, 0x05, 0xE0});
        ui_round_outline(x, y, w, 46, 23, 1.5f, ui_alpha(UI_GREEN, 0.7f));
        ui_glow(x + 24, y + 23, 14, ui_alpha(UI_GREEN, 0.8f));
        ui_text_fit(x + 40, y + 23 - sz * 0.59f, g_notice, sz, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT, room);
        ui_set_alpha(1.0f);
        gun_sights(true);
#ifdef __ANDROID__
        touch_draw();
#endif
        nc_osd_draw();
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_notice[0] && g_notice_t0 > 0) {
        g_notice[0] = 0;
    }
    /* the light guns' sights, the frame rate's panel (#699) */
#ifdef __ANDROID__
    if (gun_sights(false) || nc_osd_panel() || touch_shown() || touch_kbd_shown()) {
        ui_begin();
        gun_sights(true);
        touch_draw();
        nc_osd_draw();
#else
    if (gun_sights(false) || nc_osd_panel()) {
        ui_begin();
        gun_sights(true);
        nc_osd_draw();
#endif
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_ov_up) {
        ui_overlay_off();
        g_ov_up = false;
    }
}

/* ------------------------------------------------------------ shader presets */

/* The CRT filter ("crt": a built-in one, 1-3, or a preset) and the video
 * signal ("signal") as set (#463); the beam simulator only while the
 * emulated vblank keeps to 2-8 of the display's refreshes (presets_tick). */
static struct {
    char crt[160], sig[64];
    bool beam;              /* the beam simulator asked for */
    unsigned k;             /* ... running at k refreshes a frame (0: not) */
    double bad_t0;          /* the refreshes not fitting it since (0: they do) */
    bool told;              /* this run's notice of it given */
    uint32_t seq;           /* the presets' outcome last looked at */
    /* black frame insertion (#697): the black refreshes a frame asked for,
     * the refreshes a frame it runs at (0: not), as the beam's */
    int bfi;
    unsigned bfi_k;
    double bfi_bad_t0;
    bool bfi_told;
} g_pre;

static void presets_apply(void)
{
    char tube[1200], sig[1200];
    const int builtin = nc_presets_crt_builtin(g_pre.crt);
    hle_present_set_crt(builtin);
    /* their options (#805): the built-in filter's look, the presets' parameters */
    char id[128], tube_par[4096] = "", sig_par[4096] = "";
    if (builtin) {
        float look[4];
        nc_sopt_builtin_look(builtin, look);
        hle_present_set_crt_look(look);
    } else if (nc_sopt_id(g_pre.crt, false, id, sizeof(id))) {
        nc_sopt_line(id, tube_par, sizeof(tube_par));
    }
    if (nc_sopt_id(g_pre.sig, true, id, sizeof(id))) {
        nc_sopt_line(id, sig_par, sizeof(sig_par));
    }
    hle_present_set_preset_params(sig_par, tube_par);
    const bool beam = nc_presets_is_beam(g_pre.crt);
    if (!nc_presets_crt_path(g_pre.crt, tube, sizeof(tube)) && g_pre.crt[0] &&
        !nc_presets_crt_builtin(g_pre.crt) && strcmp(g_pre.crt, "0") != 0) {
        nc_log("xbased-app", "CRT filter: %s isn't in the shaders folder: none", g_pre.crt);
    }
    nc_presets_signal_path(g_pre.sig, sig, sizeof(sig));
    if (beam != g_pre.beam) {
        g_pre.beam = beam;
        g_pre.k = 0;
        g_pre.bad_t0 = 0;
    }
    if (beam && !g_pre.k) {
        tube[0] = 0;        /* not before the display's refreshes are seen to fit it */
    }
    /* black frames: not with the beam simulator. The vblank let lock to up
     * to 8 refreshes for either (480 Hz; a 360 Hz panel's 6 kept the beam
     * simulator off, #729) */
    const bool bfi = !beam && g_pre.bfi > 0;
    if (!bfi) {
        g_pre.bfi_k = 0;
        g_pre.bfi_bad_t0 = 0;
    }
    nc_dev_nv2a_set_lock_max(bfi || beam ? 8 : 4);
    const unsigned k = beam ? g_pre.k : g_pre.bfi_k;
    hle_present_set_subframes(k ? k : 1);
    hle_present_set_bfi(bfi && g_pre.bfi_k ? ((unsigned)g_pre.bfi < g_pre.bfi_k ? (unsigned)g_pre.bfi : g_pre.bfi_k - 1) : 0);
    hle_present_set_presets(sig, tube);
}

/* crt, sig: the settings' values (NULL: as they were); bfi the black
 * frames' (-1: as it was) */
static void presets_set(const char *crt, const char *sig, int bfi)
{
    if (bfi >= 0 && bfi != g_pre.bfi) {
        g_pre.bfi = bfi;
        g_pre.bfi_k = 0;
        g_pre.bfi_bad_t0 = 0;
    }
    if (crt) {
        snprintf(g_pre.crt, sizeof(g_pre.crt), "%s", crt);
    }
    if (sig) {
        snprintf(g_pre.sig, sizeof(g_pre.sig), "%s", sig);
    }
    presets_apply();
}

/* Each refresh, black frame insertion asked for (#697): on while the vblank
 * keeps to 2-8 of the display's refreshes (as many black as asked, up to
 * all but the first), off once it doesn't for a while (a notice, once a
 * run), as the beam simulator below. */
static void bfi_tick(void)
{
    if (g_pre.bfi <= 0) {
        return;
    }
    const unsigned k = nc_dev_nv2a_vblank_refreshes();
    const double now = ui_time();
    if (k >= 2 && k <= 8) {
        g_pre.bfi_bad_t0 = 0;
        if (k != g_pre.bfi_k) {
            g_pre.bfi_k = k;
            nc_log("xbased-app", "black frame insertion: %u refreshes a frame, %u of them black", k,
                   (unsigned)g_pre.bfi < k ? (unsigned)g_pre.bfi : k - 1);
            presets_apply();
        }
        return;
    }
    if (g_pre.bfi_bad_t0 <= 0) {
        g_pre.bfi_bad_t0 = now;
    }
    if (now - g_pre.bfi_bad_t0 < (g_pre.bfi_k ? 1.5 : 4.0)) {
        return;
    }
    if (g_pre.bfi_k) {
        g_pre.bfi_k = 0;
        presets_apply();
    }
    if (!g_pre.bfi_told) {
        g_pre.bfi_told = true;
        nc_log("xbased-app", "black frame insertion: off, the vblank keeps to %u of the display's refreshes "
               "(needs 2-8: a multiple of 60 Hz up to 480 for 60 Hz games, no G-Sync or FreeSync)", k);
        notice(T(S_BFI_OFF), NULL);
    }
}

/* Each refresh: a preset that couldn't be made told; the beam simulator on
 * while the vblank keeps to 2-4 of the display's refreshes (its subframes
 * that many), off once it doesn't for a while (a notice, once a run). */
static void presets_tick(void)
{
    char why[300];
    uint32_t seq = 0;
    const int st = hle_present_presets_state(why, sizeof(why), &seq);
    if (seq != g_pre.seq) {
        g_pre.seq = seq;
        if (st < 0) {
            char *c = strchr(why, ':');
            if (c) {
                *c = 0;
            }
            char t[400];
            snprintf(t, sizeof(t), T(S_PRESET_FAILED), why);
            notice(t, NULL);
        }
    }
    if (!g_pre.beam) {
        bfi_tick();
        return;
    }
    const unsigned k = nc_dev_nv2a_vblank_refreshes();
    const double now = ui_time();
    if (k >= 2 && k <= 8) {
        g_pre.bad_t0 = 0;
        if (k != g_pre.k) {
            g_pre.k = k;
            nc_log("xbased-app", "CRT beam simulator: %u refreshes a frame", k);
            presets_apply();
        }
        return;
    }
    if (g_pre.bad_t0 <= 0) {
        g_pre.bad_t0 = now;
    }
    /* a moment for the display's refreshes to be measured (a run's start, a
     * window going full screen), a lock lost for a moment kept */
    if (now - g_pre.bad_t0 < (g_pre.k ? 1.5 : 4.0)) {
        return;
    }
    if (g_pre.k) {
        g_pre.k = 0;
        presets_apply();
    }
    if (!g_pre.told) {
        g_pre.told = true;
        nc_log("xbased-app", "CRT beam simulator: off, the vblank keeps to %u of the display's refreshes "
               "(needs 2-8: a multiple of 60 Hz from 120 to 480 Hz for 60 Hz games, no G-Sync or FreeSync)", k);
        notice(T(S_BEAM_OFF), NULL);
    }
}

/* A setting as it applies: the game's, else the global one, else def */
static const char *cfg_eff(const Config *global, const Config *game, const char *key, const char *def)
{
    const char *v = game ? cfg_get(game, key) : NULL;
    if (!v || !v[0]) {
        v = cfg_get(global, key);
    }
    return v && v[0] ? v : def;
}

/* The picture's calibration (#692) as it applies: each value the game's,
 * else the global one; 1.3.4's brightness of a game (the same curve) its
 * gamma when it has none of its own. */
static void cfg_calib(const Config *global, const Config *game, HleCalib *c)
{
    c->limited = !strcmp(cfg_eff(global, game, "cal.range", "full"), "limited");
    c->bright = atoi(cfg_eff(global, game, "cal.bright", "0"));
    c->contrast = atoi(cfg_eff(global, game, "cal.contrast", "0"));
    c->sat = atoi(cfg_eff(global, game, "cal.sat", "0"));
    const char *g = game ? cfg_get(game, "cal.gamma") : NULL, *old = game ? cfg_get(game, "brightness") : NULL;
    c->gamma = atoi(g && g[0] ? g : old && old[0] ? old : cfg_eff(global, NULL, "cal.gamma", "0"));
}

/* The settings the in-game menu changes with the game going on (#567), as
 * the files said when the run started or they last applied: each applies as
 * it changes (the full screen shortcut's window stays as it is otherwise). */
typedef struct {
    char sound[NC_SOUND_KINDS][NC_SOUND_NAME], screen[SCREEN_NAME];
    int voice;
} LiveDevices;

static struct {
    bool seen;
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
    LiveDevices dev;
} g_live;
static int g_cap_own;   /* the game's own frame limit (fpscap=), over maxfps */

static void live_read(const Config *global, const Config *game, int *aniso, int *devtime, int *maxfps, int *scale,
                      bool *fs, bool *fs60, char *shaders, size_t sn)
{
    *aniso = atoi(cfg_eff(global, game, "aniso", "0"));
    /* (a game whose disc is fast unless its own settings say: game_options) */
    const char *dt = game ? cfg_get(game, "devtime") : NULL;
    *devtime = atoi(dt && dt[0] ? dt : nc_io_title_disc_fast(g_title_id) ? "0" : cfg_eff(global, NULL, "devtime", "2"))
                   ? 2
                   : 0;
    if (g_real_drive) {
        *devtime = 0;   /* the drive's own time (#606) */
    }
    const char *mf = cfg_eff(global, game, "maxfps", "refresh");
    *maxfps = !strcmp(mf, "refresh") ? -1 : atoi(mf);
    *scale = atoi(cfg_eff(global, game, "scale", "1"));
    *fs = strcmp(cfg_eff(global, game, "fullscreen", "1"), "0") != 0;
    *fs60 = !strcmp(cfg_eff(global, game, "fsrate", "desktop"), "60");
    snprintf(shaders, sn, "%s", cfg_eff(global, game, "shaders", "hybrid"));
}

/* a device chosen by its name: the game's over the global one, "" the
 * system's own */
static void live_name(const Config *global, const Config *game, const char *key, char *out, size_t n)
{
    const char *v = cfg_get(game, key);
    v = v ? v : cfg_get(global, key);
    snprintf(out, n, "%s", v ? v : "");
}

/* the devices it's heard on and its screen */
static void live_devices(const Config *global, const Config *game, LiveDevices *d)
{
    static const char *const keys[NC_SOUND_KINDS] = {"audio.device", "voice.mic", "voice.device"};
    memset(d, 0, sizeof(*d));
    for (int i = 0; i < NC_SOUND_KINDS; i++) {
        live_name(global, game, keys[i], d->sound[i], sizeof(d->sound[i]));
    }
    live_name(global, game, "monitor", d->screen, sizeof(d->screen));
    d->voice = atoi(cfg_eff(global, game, "voice.volume", "100"));
}

/* the run's start: what its settings' files say */
static void live_baseline(void)
{
    Config global, game;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    cfg_load(&global, path);
    cfg_game_path(g_key, path, sizeof(path));
    cfg_load(&game, path);
    live_read(&global, &game, &g_live.aniso, &g_live.devtime, &g_live.maxfps, &g_live.scale, &g_live.fs, &g_live.fs60,
              g_live.shaders, sizeof(g_live.shaders));
    live_devices(&global, &game, &g_live.dev);
    g_live.seen = true;
}

static void ff_apply(void);

static void live_apply(const Config *global, const Config *game)
{
    if (!g_live.seen) {
        return;
    }
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
    live_read(global, game, &aniso, &devtime, &maxfps, &scale, &fs, &fs60, shaders, sizeof(shaders));
    if (aniso != g_live.aniso) {
        g_live.aniso = aniso;
        nc_hle_set_anisotropy(aniso);
        nc_log("xbased-app", "anisotropic filtering %dx (the in-game menu)", aniso);
    }
    if (devtime != g_live.devtime) {
        g_live.devtime = devtime;
        nc_io_set_device_time(devtime);
    }
    LiveDevices dev;
    live_devices(global, game, &dev);
    if (memcmp(&dev, &g_live.dev, sizeof(dev))) {
        g_live.dev = dev;
        for (int i = 0; i < NC_SOUND_KINDS; i++) {
            nc_sound_choose(i, dev.sound[i]);
        }
        nc_comm_set_volume(dev.voice);
        screen_choose(dev.screen);
    }
    if (maxfps != g_live.maxfps) {
        g_live.maxfps = maxfps;
        g_maxfps = maxfps;
        if (g_uncap && g_cap_own <= 0) {
            /* an unlocked game's limit (main's), never under 60 */
            g_fps_cap = maxfps == 0 ? 0 : maxfps < 0 ? screen_hz(g_nw.sdl_window) : maxfps < 60 ? 60 : maxfps;
            ff_apply();
            nc_log("xbased-app", "frame rate uncapped, at most %d fps (the in-game menu)", g_fps_cap);
        }
    }
#ifndef XBASED_UWP
    if (fs != g_live.fs || fs60 != g_live.fs60) {
        g_live.fs = fs;
        g_live.fs60 = fs60;
        if (g_nw.sdl_window) {
            screen_full(g_nw.sdl_window, fs, fs60);
        }
        nc_log("xbased-app", "%s (the in-game menu)", fs ? fs60 ? "full screen, a multiple of 60 Hz" : "full screen"
                                                       : "windowed");
    }
#endif
}

static void reload_start(const char *why);

/* As the in-game menu closes: a render scale or shaders' mode other than
 * the run's goes on in a run with it (reload_start) */
static void live_reload(const Config *global, const Config *game)
{
    if (!g_live.seen) {
        return;
    }
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
    live_read(global, game, &aniso, &devtime, &maxfps, &scale, &fs, &fs60, shaders, sizeof(shaders));
    const bool rs = scale != g_live.scale, sh = strcmp(shaders, g_live.shaders) != 0;
    if (rs || sh) {
        g_live.scale = scale;
        snprintf(g_live.shaders, sizeof(g_live.shaders), "%s", shaders);
        reload_start(rs ? "render scale" : "shaders' mode");
    }
}

/* the command line's value of an option, the last one given (NULL: none) */
static const char *cmdline_value(const char *name)
{
    const size_t n = strlen(name);
    const char *v = NULL;
    for (int i = 0; i < g_ncmdline; i++) {
        if (!strncmp(g_cmdline[i], name, n) && g_cmdline[i][n] == '=') {
            v = g_cmdline[i] + n + 1;
        }
    }
    return v;
}

/* Under the two files: each option's default, or the command line's value
 * where it gives one. A game's option put back to "global" while the global
 * one has no line (left at its default) took the default again only at the
 * next run: the filter, the downsampling or overscan the game's had kept on,
 * its picture a third of the screen with integer scaling and 2x
 * downsampling left over, the settings saying bilinear. */
static const Config *cfg_base(void)
{
    static Config base;
    static const char *const defs[][2] = {
        {"aspect", "auto"},  {"overscan", "0"}, {"fxaa", "0"},   {"upscale", "bilinear"}, {"downsample", "0"},
        {"vsync", "1"},      {"showfps", "0"},  {"volume", "100"},
#ifdef XBASED_UWP
        {"mutebg", "0"},
#else
        {"mutebg", "1"},
#endif
    };
    memset(&base, 0, sizeof(base));
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        const char *v = cmdline_value(defs[i][0]);
        cfg_set(&base, defs[i][0], v ? v : defs[i][1]);
    }
    return &base;
}

static void devices_chosen(void);

/* What applies at once of the settings (the picture's shape and filters,
 * the volume): the game's over the global ones, those over the defaults
 * (cfg_base). */
static void apply_cfg(const Config *global, const Config *game, bool sound)
{
    live_apply(global, game);
    const Config *pick[3] = {game, global, cfg_base()};
    int crop[4] = {0, 0, 0, 0};     /* left, right, top, bottom: none unless set (a game's back to "global" leaves none) */
    const char *crt = "0", *sig = "off";
    int fps_level = -1;             /* (the counter's level once, the game's over the global one) */
    int bfi = 0;
    int vsync = 1;
    for (int k = 2; k >= 0; k--) {
        const Config *c = pick[k];
        const char *v;
        if ((v = cfg_get(c, "aspect"))) {
            nc_present_set_aspect(!strcmp(v, "4:3") ? NC_ASPECT_4_3 : !strcmp(v, "16:9") ? NC_ASPECT_16_9
                                  : !strcmp(v, "stretch") ? NC_ASPECT_STRETCH : NC_ASPECT_AUTO);
        }
        if ((v = cfg_get(c, "overscan"))) {
            nc_present_set_overscan(atoi(v));
        }
        /* each side on its own (#756); before 1.3.8 both sides at once,
         * croph and cropv (cfg_shaders_migrate makes them the four) */
        if ((v = cfg_get(c, "croph"))) {
            crop[0] = crop[1] = atoi(v);
        }
        if ((v = cfg_get(c, "cropv"))) {
            crop[2] = crop[3] = atoi(v);
        }
        static const char *const crop_keys[4] = {"cropl", "cropr", "cropt", "cropb"};
        for (int i = 0; i < 4; i++) {
            if ((v = cfg_get(c, crop_keys[i]))) {
                crop[i] = atoi(v);
            }
        }
        if ((v = cfg_get(c, "fxaa"))) {
            nc_present_set_fxaa(atoi(v) != 0);
        }
        if ((v = cfg_get(c, "upscale"))) {
            nc_present_set_upscale(nc_upscale_from_name(v));
        }
        if ((v = cfg_get(c, "downsample"))) {
            nc_present_set_down(atoi(v));
        }
        if ((v = cfg_get(c, "crt"))) {
            crt = v;
        }
        if ((v = cfg_get(c, "signal"))) {
            sig = v;
        }
        if ((v = cfg_get(c, "vsync"))) {
            vsync = atoi(v);    /* 0 off, 1 on, 2 adaptive (#554) */
        }
        if ((v = cfg_get(c, "showfps"))) {
            fps_level = atoi(v);
        }
#ifndef XBASED_UWP
        if ((v = cfg_get(c, "bfi"))) {
            bfi = atoi(v);      /* black frames (#697; the Xbox: its compositor's vsyncs are 60 Hz) */
        }
#endif
        if (!sound) {
            continue;
        }
        if ((v = cfg_get(c, "volume"))) {
            g_volume = atoi(v) / 100.0f;
            nc_audio_set_volume(g_volume);
        }
#ifndef XBASED_UWP
        if ((v = cfg_get(c, "mutebg"))) {
            g_mute_bg = atoi(v) != 0;
        }
#endif
    }
    nc_present_set_crop(crop[0], crop[1], crop[2], crop[3]);
    /* once, the one that wins: the in-game menu applies these each frame,
     * and the default's on and then the ini's off made the swapchain again
     * every frame, the menu seconds behind on the Steam Deck (#818) */
    hle_present_set_vsync(vsync);
    presets_set(crt, sig, bfi);
    if (fps_level >= 0) {
        nc_osd_set_level(fps_level);
    }
    /* the picture's calibration (#692): the game's own values, else the
     * global ones, Original unless set */
    HleCalib cal = {0};
    cfg_calib(global, game, &cal);
    hle_present_set_calib(&cal);
    g_fx = cfg_bool(global, "ui.fx", true);
}

/* the menu's settings as they are being changed: the picture under it */
static void live_cfg(const struct Config *global, const struct Config *game)
{
    apply_cfg(global, game, false);
}

/* Back to the dashboard: the game's session over (the menu's Quit to
 * dashboard, the title's own way back to its dashboard, its window closed
 * when the dashboard started it). A game started on its own (a desktop
 * shortcut, a front end like Playnite) goes to the dashboard too (#404). */
static void quit_to_dash(void)
{
    nc_log("xbased-app", "quit to the dashboard");
    run_next(NEXT_DASH, NULL);
}

/* the menu's Quit xbased (Interface > Quit from a game: Close xbased): no
 * dashboard after, a launcher like LaunchBox gets its screen back (#502) */
static void close_xbased(void)
{
    nc_log("xbased-app", "quit: xbased closes");
    run_next(NEXT_CLOSE, NULL);
}

/* The in-game menu: the emulation paused, the menu drawn by the game's own
 * presenter over its picture, blurred (the overlay). Without the overlay:
 * the presenter off the window (its Vulkan surface dropped) while the
 * dashboard's renderer draws the menu over the last frame; then the
 * presenter takes the window back.
 * Over a network game the game goes on under it, its controllers let go: a
 * console held still there was dropped from the match by the others, who
 * played on (#642). */
/* the last input a controller's (the in-game menu's hints, #772): a
 * controller there as the game started counts until a key or a click */
static int g_pad_last = -1;

static void ingame_menu(SDL_Window *win, bool *paused, bool minimized)
{
    if (SDL_GetAtomicInt(&g_core_state) != 1) {
        return;
    }
    if (nc_net_in_play()) {
        NcPadState none;
        memset(&none, 0, sizeof(none));
        for (unsigned i = 0; i < 4; i++) {
            nc_pad_set(i, &none);
        }
        nc_kbd_set(NULL);
        nc_log("xbased-app", "in-game menu over a network game: the game goes on, its controllers let go");
    } else {
        pause_core(true);
        audio_pause(true);
    }
    mouse_hold(false);      /* the menu's pointer */
    gun_pointer(false);
    g_gun.buttons = 0;
    g_gun.finger = 0;
#ifdef __ANDROID__
    touch_edit(false);
    touch_release_all();    /* (the fingers on it lift in the menu) */
    touch_kbd_show(false);
#endif
    memset(g_gun.shot, 0, sizeof(g_gun.shot));
    int slot = 0;
    dash_pad_hint(g_pad_last < 0 ? SDL_HasGamepad() : g_pad_last == 1);
    ui_overlay_off();
    g_ov_up = false;
    g_notice[0] = 0;
    const int act = dash_ingame(win, g_key, g_game_name, g_disc_name, &slot, live_cfg);
#ifdef __ANDROID__
    touch_in_menus(false, true);    /* the touch controller the game's again */
#endif
    pads_resync();
    play_pointer_off();
    nc_auto_resync();
    if (act == DASH_INGAME_QUIT || act == DASH_INGAME_EXIT || act == DASH_INGAME_CLOSE ||
        act == DASH_INGAME_RESTART) {
        if (act == DASH_INGAME_EXIT) {
            /* the window closed while it was up: as closing it over the
             * game; SDL's quit (the system's stop): xbased closes */
            run_next(dash_app_quit() || !g_from_dash ? NEXT_CLOSE : NEXT_DASH, NULL);
            return;
        }
        if (act != DASH_INGAME_QUIT || !fx_to_dash(NEXT_DASH)) {
            fx_out();
        }
        if (act == DASH_INGAME_CLOSE) {
            close_xbased();
        } else if (act == DASH_INGAME_RESTART) {
            run_next(NEXT_AGAIN, NULL);
        } else {
            quit_to_dash();
        }
        return;
    }
    ui_overlay_off();
    g_ov_up = false;
    pause_core(held(*paused, minimized));
    audio_pause(held(*paused, minimized));
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    Config global, game;
    cfg_load(&global, path);
    cfg_game_path(g_key, path, sizeof(path));
    cfg_load(&game, path);
    if (cfg_int(&game, "shaders.reset", 0) < 7) {
        im_keys_migrate(&game, &global);
    }
    im_resolve(&g_map, &global, &game);
#ifdef __ANDROID__
    touch_reload(&global);
#endif
    pads_changed();
    apply_cfg(&global, &game, true);
    if (act == DASH_INGAME_SAVE) {
        save_state(slot);
    } else if (act == DASH_INGAME_LOAD) {
        load_state(slot);
    } else if (act == DASH_INGAME_TEST || act == DASH_INGAME_SERVICE || act == DASH_INGAME_TEST_SERVICE) {
        cabinet_press(act);
    } else if (act == DASH_INGAME_CARD) {
        card_toggle();
    }
#ifdef __ANDROID__
    else if (act == DASH_INGAME_TOUCH) {
        touch_edit(true);
    }
#endif
    live_reload(&global, &game);
}

#if NC_DEV_BUILD
/* debug.xbased.state ("save:<slot>", "load:<slot>"), as the app's menu would */
static void state_request_poll(void)
{
    static char last[NC_PROP_VALUE_MAX];
    static bool primed;
    static unsigned n;
    if (n++ % 30) {
        return;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    nc_prop_get("debug.xbased.state", v);
    if (!primed || !strcmp(v, last)) {
        primed = true;
        snprintf(last, sizeof(last), "%s", v);
        return;
    }
    snprintf(last, sizeof(last), "%s", v);
    if (!strncmp(v, "save:", 5)) {
        save_state(atoi(v + 5));
    } else if (!strncmp(v, "load:", 5)) {
        load_state(atoi(v + 5));
    }
}
#endif

/* ------------------------------------------------------------- main */

/* xbased.log in the data folder: a new one as xbased starts, every game's
 * run after in it (each run's start a ---- line). The one before is kept
 * beside it (xbased.old.log): a game that fell took xbased with it, and
 * opened again to look for the log, xbased had emptied it. An xbased that
 * starts another as it closes (gpu_lost_exit) may hold it a few ms more, and
 * Windows gives an open file no other name: again till it lets go. */
static void log_new(const char *path)
{
    char old[MAX_PATH + 16];
    snprintf(old, sizeof(old), "%sxbased.old.log", g_data_dir);
    remove(old);
    for (int i = 0; i < 100 && rename(path, old) && errno != ENOENT; i++) {
        SDL_Delay(10);
    }
    FILE *t = fopen(path, "w");
    if (t) {
        fclose(t);
    }
}

static void log_setup(bool console)
{
    char path[MAX_PATH + 16];
    snprintf(path, sizeof(path), "%sxbased.log", g_data_dir);
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (console && AllocConsole()) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    } else {
        log_new(path);
        freopen(path, "aN", stderr);    /* (N: another xbased started from here doesn't hold it too) */
    }
#elif defined(XBASED_UWP)
    (void)console;
    log_new(path);
    FILE *f = fopen(path, "a");
    if (f) {
        setvbuf(f, NULL, _IONBF, 0);
        nc_log_set_file(f);
    }
#else
    (void)console;
    log_new(path);
    freopen(path, "a", stderr);
#endif
    setvbuf(stderr, NULL, _IONBF, 0);
    nc_log_start();
#ifndef _WIN32
    nc_crash_install();
#endif
}

/* The file dialog's answer (SDL calls back on a thread of its own). */
static SDL_AtomicInt g_dialog_done;
static char g_dialog_path[1024];

static void SDLCALL dialog_cb(void *ud, const char *const *list, int filter)
{
    if (list && list[0]) {
        snprintf(g_dialog_path, sizeof(g_dialog_path), "%s", list[0]);
    }
    SDL_SetAtomicInt(&g_dialog_done, 1);
}

static const char *pick_disc(void)
{
    static const SDL_DialogFileFilter filters[] = {
        {"Xbox disc images (*.iso, *.xiso)", "iso;xiso"},
        {"All files", "*"},
    };
    SDL_ShowOpenFileDialog(dialog_cb, NULL, NULL, filters, 2, NULL, false);
    while (!SDL_GetAtomicInt(&g_dialog_done)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
        }
        SDL_Delay(20);
    }
    return g_dialog_path[0] ? g_dialog_path : NULL;
}

#include "xbased_version.h"         /* XBASED_VERSION (cmake/app_win.cmake) */

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        remove(path);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        struct stat st;
        if (!stat(p, &st) && S_ISDIR(st.st_mode)) {
            rm_tree(p);
        } else {
            remove(p);
        }
    }
    closedir(d);
    rmdir(path);
}

/* "a.b.c" at least 1.2.36 */
static bool version_from_1236(const char *v)
{
    int a = 0, b = 0, c = 0;
    if (sscanf(v, "%d.%d.%d", &a, &b, &c) < 2) {
        return false;
    }
    return a > 1 || (a == 1 && (b > 2 || (b == 2 && c >= 36)));
}

/* The shader caches (hle_spirv*, hle_pipeline_cache) from another version
 * go: each update starts them again, so nothing a build before kept is used
 * (they are keyed by their content, and old entries only took space). The
 * version they were made with: hle/version.txt. The pipeline records
 * (hle_pipelines, the list of a game's pipelines its prebuild makes before
 * it starts) stay: gone with the rest, each game's first run after an
 * update built them all again as it drew, and those that took long held
 * its frames (House of the Dead III at 53 to 57 fps through a level with
 * new shaders waited for, 280 of its 1590 over 20 ms, #648). A record of a
 * key that changed doesn't load (pipeasync.c's REC_VERSION); those from
 * before 1.2.36, whose pixel keys were another layout's under the same
 * number, go with the rest. */
static void shader_cache_by_version(const char *base)
{
    if (!base) {
        return;
    }
    char vf[1200], seen[64] = "";
    snprintf(vf, sizeof(vf), "%s/version.txt", base);
    FILE *f = fopen(vf, "r");
    if (f) {
        if (fgets(seen, sizeof(seen), f)) {
            seen[strcspn(seen, "\r\n")] = 0;
        }
        fclose(f);
    }
    if (!strcmp(seen, XBASED_VERSION)) {
        return;
    }
    DIR *d = opendir(base);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strncmp(e->d_name, "hle_spirv", 9) || !strcmp(e->d_name, "hle_pipeline_cache") ||
                (!strcmp(e->d_name, "hle_pipelines") && !version_from_1236(seen))) {
                char p[1300];
                snprintf(p, sizeof(p), "%s/%s", base, e->d_name);
                rm_tree(p);
            }
        }
        closedir(d);
    }
    f = fopen(vf, "w");
    if (f) {
        fprintf(f, "%s\n", XBASED_VERSION);
        fclose(f);
    }
    nc_log("xbased-app", "shader caches of %s cleared (%s)%s", seen[0] ? seen : "an earlier version", XBASED_VERSION,
           version_from_1236(seen) ? ", the games' pipeline records kept" : "");
}
#ifdef _WIN32
#define NC_PLATFORM_NAME "Windows"
#elif defined(__ANDROID__)
#define NC_PLATFORM_NAME "Android"
#elif defined(__APPLE__)
#define NC_PLATFORM_NAME "macOS"
#else
#define NC_PLATFORM_NAME "Linux"
#endif

/* A shortcut pressed (down) or let go: only fast forward lasts while held;
 * slot: quick save and load's (Shift with the key: 2) */
static int g_pad_held_hk = -1, g_pad_held_code;
static bool g_guide_alone;      /* Guide pressed, nothing with it yet: a tap opens the menu */

/* Ctrl, Alt, Shift and the Windows key let go, as the window gains or loses
 * the keyboard: Alt+Tab away leaves Alt's release with the other window, and
 * SDL went on taking Alt as held (#276), the F keys' shortcuts never matching
 * and Enter alone switching to full screen. A key held as the window comes
 * back sets them again as it repeats. */
static void mods_released(void)
{
    SDL_SetModState(SDL_GetModState() & ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_GUI));
}

/* A key's Ctrl, Alt and Shift as the keyboard holds them now (Windows: the
 * run's window sits inside the frame's, and its focus events may not come
 * when Alt+Tab takes the frame away), else as SDL tracked them. */
static SDL_Keymod mods_held(SDL_Keymod m)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    m &= ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT);
    m |= (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? SDL_KMOD_LCTRL : 0;
    m |= (GetAsyncKeyState(VK_MENU) & 0x8000) ? SDL_KMOD_LALT : 0;
    m |= (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? SDL_KMOD_LSHIFT : 0;
#endif
    return m;
}

/* Fast forward: its shortcut held, or the toggle's on (#404), never in
 * online mode or a network game (the others' consoles go at theirs): the
 * console as fast as the device can (ff_pace), whatever it is at
 * (nc_speed_set, #871: the frame rate lifted alone, before, sped up only the
 * games that go by their frames), its sign in the picture's corner. The
 * frame rate's limit goes meanwhile. */
static bool g_ff_hold, g_ff_on;

/* How many times as fast: the most the device gets anything out of. Asked
 * for more than it can do, the console's vblanks, timers and sound, as many
 * times more, take the time its game needs (Area 51's intro held to two
 * hardware threads: 120 frames a second at 4 times, 155 at 8, 140 at 16, 83
 * at 32). The game's frames alone tell, whatever its own frame rate is: a
 * step down that keeps them is taken, one up that brings more too, any other
 * goes back, each tried after a longer while. No frame at all (a load) tells
 * nothing. The speed found stays for the next time. */
enum { FF_LOOK_MS = 750, FF_WAIT = 8, FF_WAIT_MOST = 64 };
static const uint8_t k_ff_step[] = {2, 3, 5, 7, 11, 16, 24, 32};

static struct {
    int step;               /* in k_ff_step */
    int trial;              /* the step on trial: -1 down, 1 up, 0 none */
    int next;               /* the one to try next */
    int wait, waits;        /* looks left before it, and how many it takes after one that fails */
    float ref;              /* the frames a second before the trial */
    uint64_t at, frames;    /* the look's start */
} g_ffp = {.step = 5, .next = -1, .waits = FF_WAIT};

static void ff_look(void)
{
    g_ffp.at = SDL_GetTicks();
    g_ffp.frames = hle_back_swap_count();
}

/* The next step on trial, or none if it is past an end */
static void ff_try(float fps)
{
    const int to = g_ffp.step + g_ffp.next;
    g_ffp.trial = 0;
    if (to < 0 || to >= (int)SDL_arraysize(k_ff_step)) {
        g_ffp.next = -g_ffp.next;
        g_ffp.wait = g_ffp.waits;
        return;
    }
    g_ffp.trial = g_ffp.next;
    g_ffp.ref = fps;
    g_ffp.step = to;
}

static void ff_pace(void)
{
    const uint64_t ms = SDL_GetTicks() - g_ffp.at;
    if (nc_speed() <= 1 || ms < FF_LOOK_MS) {
        return;
    }
    const uint64_t n = hle_back_swap_count() - g_ffp.frames;
    ff_look();
    if (!n || ms > 2 * FF_LOOK_MS) {
        return;     /* a load, or a menu over the game meanwhile */
    }
    const float fps = (float)n * 1000 / (float)ms;
    if (!g_ffp.trial) {
        if (g_ffp.wait > 0) {
            g_ffp.wait--;
        } else {
            ff_try(fps);
        }
    } else if (fps >= g_ffp.ref * (g_ffp.trial < 0 ? 0.97f : 1.04f)) {
        g_ffp.waits = FF_WAIT;
        ff_try(fps);    /* on the same way */
    } else {
        g_ffp.step -= g_ffp.trial;
        g_ffp.next = -g_ffp.trial;
        g_ffp.trial = 0;
        g_ffp.wait = g_ffp.waits;
        g_ffp.waits = SDL_min(g_ffp.waits * 2, FF_WAIT_MOST);
    }
    nc_speed_set(k_ff_step[g_ffp.step]);
}

static void ff_apply(void)
{
    const bool on = (g_ff_hold || g_ff_on) && !g_online && !nc_net_in_play();
    if (!g_online) {
        char cap[16];
        snprintf(cap, sizeof(cap), "%d", on ? 0 : g_fps_cap);
        nc_prop_set("debug.xbased.fpscap", cap);
    }
    if (on && nc_speed() == 1) {
        g_ffp.step -= g_ffp.trial;      /* (one cut short) */
        g_ffp.trial = g_ffp.wait = 0;
        ff_look();
    }
    nc_speed_set(on ? k_ff_step[g_ffp.step] : 1);
    hle_present_set_ff(on);
}

/* the window on a screen of another refresh rate: an unlocked game's limit
 * where that's the one (maxfps=refresh) */
static void cap_to_screen(SDL_Window *win)
{
    if (g_uncap && g_cap_own <= 0 && g_maxfps < 0 && g_fps_cap != screen_hz(win)) {
        g_fps_cap = screen_hz(win);
        ff_apply();
        nc_log("xbased-app", "frame rate uncapped, at most %d fps (the screen's)", g_fps_cap);
    }
}

/* Each pass of the window's loop: off once a network game begins, its
 * speed as the device keeps up */
static void ff_tick(void)
{
    if (nc_speed() > 1 && nc_net_in_play()) {
        nc_log("xbased-app", "fast forward off: a network game");
        g_ff_hold = g_ff_on = false;
        ff_apply();
    }
    ff_pace();
}

void nc_win_ff_toggle(void)
{
    g_ff_on = !g_ff_on && !g_online;
    nc_log("xbased-app", "fast forward %s", g_ff_on ? "on" : "off");
    ff_apply();
}

/* The frame rate's counter by its shortcut (#468): each press its next
 * level, the number alone to the whole of it, then off (#787: it was on or
 * off, the level only from the menu): its setting changed where it is
 * set, the game's file if the game has it, else xbased.ini, so the menu
 * shows it as it is and the next run starts so. */
static void fps_next(void)
{
    const int level = (nc_osd_level() + 1) % 5;
    Config global, game;
    cfg_load(&global, cfg_global_path());
    Config *c = &global;
    if (g_key[0]) {
        char path[MAX_PATH + 64];
        cfg_game_path(g_key, path, sizeof(path));
        cfg_load(&game, path);
        if (cfg_get(&game, "showfps")) {
            c = &game;
        }
    }
    char v[8];
    snprintf(v, sizeof(v), "%d", level);
    cfg_set(c, "showfps", v);
    cfg_save(c);
    nc_osd_set_level(level);
    nc_log("xbased-app", "frame rate counter: level %d", level);
}

static void hotkey_do(SDL_Window *win, int h, bool down, int slot, bool *paused, bool minimized)
{
    if (!down) {
        if (h == IM_HK_TURBO) {
            g_ff_hold = false;
            ff_apply();
        } else if (h == IM_HK_TEST || h == IM_HK_SERVICE) {
            cabinet_key(h == IM_HK_SERVICE, false);
        }
        return;
    }
    switch (h) {
    case IM_HK_TEST:
    case IM_HK_SERVICE:
        cabinet_key(h == IM_HK_SERVICE, true);
        break;
    case IM_HK_FULL:
        screen_toggle(win);
        break;
    case IM_HK_PAUSE:
        if (!*paused && nc_net_in_play()) {
            notice(T(S_NO_PAUSE_NET), NULL);    /* the others play on (#642) */
            nc_log("xbased-app", "not paused: a network game");
            break;
        }
        *paused = !*paused;
        pause_core(held(*paused, minimized));
        audio_pause(held(*paused, minimized));
        nc_log("xbased-app", "%s", *paused ? "paused" : "resumed");
        break;
    case IM_HK_SAVE:
        save_state(slot);
        break;
    case IM_HK_LOAD:
        load_state(slot);
        break;
    case IM_HK_TURBO:
        g_ff_hold = true;       /* while held */
        ff_apply();
        break;
    case IM_HK_TURBO_TOGGLE:
        nc_win_ff_toggle();
        break;
    case IM_HK_SHOT:
#ifndef XBASED_UWP
        screenshot();   /* (the Xbox: its own captures, a shortcut set before left unused) */
#endif
        break;
    case IM_HK_MENU:
        ingame_menu(win, paused, minimized);
        break;
    case IM_HK_FPS:
        fps_next();
        break;
    default:
        break;
    }
}

/* A trigger pulled, as a button (L3 + LT, #1000): each player's controller's; NULL another's */
static bool *pad_pulled(SDL_Gamepad *gp, int b)
{
    static bool pulled[4][2];
    for (int i = 0; gp && i < 4; i++) {
        if (g_pads[i] == gp) {
            return &pulled[i][b == IM_PB_RT];
        }
    }
    return NULL;
}

/* The controller's shortcut that a button pressed now makes (b, as its label says) */
static void pad_shortcut(SDL_Window *win, SDL_Gamepad *gp, int b, bool *paused, bool minimized)
{
    for (int h = 0; h < IM_HOTKEYS; h++) {
        const int code = g_map.hk_pad[h];
        if (!im_hkp_made(code, gp, b)) {
            continue;
        }
        g_pad_held_hk = h;
        g_pad_held_code = code;
        if (im_hkp_two(code, g_two)) {
            g_two_pad = gp;
            /* (the other's press, if it came with this one, would make it
             * again, or press something in the menu: #980) */
            SDL_FlushEvent(SDL_EVENT_GAMEPAD_BUTTON_DOWN);
            bool *const pulled = g_two[1] >= IM_PB_LT ? pad_pulled(gp, g_two[1]) : NULL;
            if (pulled) {
                *pulled = true;
            }
        }
        hotkey_do(win, h, true, 1, paused, minimized);
        return;
    }
}

/* A held shortcut (fast forward) ends with any of its buttons let go */
static void pad_shortcut_up(SDL_Window *win, int b, bool *paused, bool minimized)
{
    int two[2];
    if (g_pad_held_hk >= 0 && (im_hkp_two(g_pad_held_code, two) ? b == two[0] || b == two[1]
                                                                : g_pad_held_code == im_hkp_alone(b))) {
        hotkey_do(win, g_pad_held_hk, false, 1, paused, minimized);
        g_pad_held_hk = -1;
    }
}

/* -h, --help: what the command line takes (#226). Windows: into the console
 * it was started from, if any, else a message box. */
static const char k_usage[] =
    "xbased " XBASED_VERSION ", an original Xbox emulator\n"
    "\n"
    "Usage: xbased [options] [disc image]\n"
    "\n"
    "  -i, --input FILE     the disc image to play (.iso, .xiso, .chd, .cci), or nbd://host:port/export\n"
    "  -c, --config FILE    the settings file to use instead of xbased.ini\n"
    "  -h, --help           this help\n"
    "\n"
    "With no disc image the dashboard opens. Options of the form name=value\n"
    "(or a lone name for a switch), the same as xbased.ini's lines:\n"
    "  fullscreen=0|1       start in a window or full screen\n"
    "  scale=N              internal resolution (1 to 8)\n"
    "  aspect=auto|4:3|16:9|stretch\n"
    "  audio=stereo|mono|surround|5.1\n"
    "  upscale=bilinear|fsr|nearest|integer, fxaa=0|1, crt=N\n"
    "  downsample=0|1|2|4   the picture averaged to the console's resolution (times N) first\n"
    "  shaders=hybrid|async|sync\n"
    "  uncap, fpscap=N      the frame rate lifted, up to N a second\n"
    "  online               online mode: the console's frame rate and speed, no mods or cheats\n"
    "  lang=N               the console's language (1 English ... 9 Portuguese)\n"
    "  loadstate=FILE       start from a save state\n"
    "  hdd=DIR              the hard disk folder\n"
    "  mod=ID, cheat=NAME   a mod or cheat of the game's on\n"
    "  net=off|nat|lan|kai  the network\n"
    "  dash                 the Xbox dashboard from the hard disk (no disc)\n"
    "  pick                 choose a disc image in a file dialog\n"
    "  console              the log in a console window instead of xbased.log\n"
    "\n"
    "xbased.ini and each game's settings file have a note above every line on\n"
    "what it does and the values it takes.\n";

static void show_usage(void)
{
#ifdef _WIN32
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN &&
        GetFileType(out) != FILE_TYPE_CHAR) {
        DWORD put = 0;
        WriteFile(out, k_usage, (DWORD)strlen(k_usage), &put, NULL);    /* a pipe or a file the shell redirected to */
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE *f = freopen("CONOUT$", "w", stdout);
        if (f) {
            fputs("\n", stdout);
            fputs(k_usage, stdout);
            fflush(stdout);
            return;
        }
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "xbased", k_usage, NULL);
#else
    fputs(k_usage, stdout);
#endif
}

/* The command line's -h, -c and -i forms (#226) taken out of argv: -c sets
 * the settings file (XBASED_CONFIG, as the variable set before xbased), -i's
 * image stays as the disc argument. False: only the help was asked for. */
static bool short_options(int *argc, char **argv)
{
    int n = 1;
    for (int i = 1; i < *argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "/?") || !strcmp(a, "-?")) {
            show_usage();
            return false;
        }
        const char *cfg = NULL;
        if ((!strcmp(a, "-c") || !strcmp(a, "--config")) && i + 1 < *argc) {
            cfg = argv[++i];
        } else if (!strncmp(a, "--config=", 9)) {
            cfg = a + 9;
        }
        if (cfg) {
            char full[4096];
#ifdef _WIN32
            if (!_fullpath(full, cfg, sizeof(full))) {
                snprintf(full, sizeof(full), "%s", cfg);
            }
            char env[4200];
            snprintf(env, sizeof(env), "XBASED_CONFIG=%s", full);
            _putenv(env);
#else
            if (!realpath(cfg, full)) {
                snprintf(full, sizeof(full), "%s", cfg);   /* a file not made yet */
            }
            setenv("XBASED_CONFIG", full, 1);
#endif
            continue;
        }
        if ((!strcmp(a, "-i") || !strcmp(a, "--input")) && i + 1 < *argc) {
            argv[n++] = argv[++i];
            continue;
        }
        if (!strncmp(a, "--input=", 8)) {
            argv[n++] = (char *)a + 8;
            continue;
        }
        argv[n++] = argv[i];
    }
    *argc = n;
    return true;
}

/* ------------------------------------------------------------ a game's runs */

/* The options of the next run: xbased.ini's, then the command line's
 * (g_cmdline: xbased's start's, the dashboard's choice, the run before's) */
static void run_args(void)
{
    for (int i = 0; i < g_nargs; i++) {
        free(g_args[i]);
    }
    g_nargs = 0;
    read_ini();
    g_ncfg_args = g_nargs;
    for (int i = 0; i < g_ncmdline; i++) {
        add_arg(g_cmdline[i]);
    }
}

/* One more option for the next run, an earlier one of its name dropped */
static void cmdline_add(const char *opt)
{
    const char *eq = strchr(opt, '=');
    const size_t name_len = eq ? (size_t)(eq - opt) : strlen(opt);
    int k = 0;
    for (int i = 0; i < g_ncmdline; i++) {
        char *a = g_cmdline[i];
        if (!strncmp(a, opt, name_len) && (a[name_len] == '=' || !a[name_len])) {
            free(a);
            continue;
        }
        g_cmdline[k++] = a;
    }
    g_ncmdline = k;
    if (name_len && g_ncmdline < MAX_ARGS) {
        g_cmdline[g_ncmdline++] = strdup(opt);
    }
}

/* The command line's options for the run after this one: one run's own
 * dropped (relaunch, loadstate=), extra added */
static void cmdline_next(const char *extra)
{
    int k = 0;
    for (int i = 0; i < g_ncmdline; i++) {
        char *a = g_cmdline[i];
        if (!a[0] || !strcmp(a, "relaunch") || !strncmp(a, "loadstate=", 10)) {
            free(a);
            continue;
        }
        g_cmdline[k++] = a;
    }
    g_ncmdline = k;
    if (extra) {
        cmdline_add(extra);
    }
}

static void cmdline_clear(void)
{
    for (int i = 0; i < g_ncmdline; i++) {
        free(g_cmdline[i]);
    }
    g_ncmdline = 0;
}

/* the game's session's time paused, its runs' together (dash_game_over) */
static uint64_t g_session_paused_ms;

/* A game's session over by itself (it couldn't start, it fell, the title
 * quit to a dashboard it hasn't): back to the dashboard that started it.
 * One started on its own (a launcher's): xbased closes, the launcher's
 * screen back; the Xbox's and Android's app go to their dashboard. */
static int run_over(void)
{
#ifdef XBASED_SOLE_APP
    return NEXT_DASH;
#else
    return g_from_dash ? NEXT_DASH : NEXT_CLOSE;
#endif
}

/* the last picture of a run that goes on into another (run_end): the
 * next one's start shows it until its own first frame (overlay_tick) */
static UiTex *g_hold_next;

/* What a run of the app's sets up for itself, back as xbased started:
 * the next run (another game, or the same one going on) begins from it */
static void run_reset(void)
{
    g_disc_out = false;
    g_disc_fd = -1;
    g_real_drive = false;
    g_drive_fd = -1;
#ifndef XBASED_UWP
    g_loadram = false;
#endif
    g_game_name[0] = g_disc_name[0] = 0;
    SDL_SetAtomicInt(&g_core_state, 0);
    g_disc[0] = 0;
    g_key[0] = 0;
    g_title_id = 0;
    memset(&g_paused_ms, 0, sizeof(g_paused_ms));
    g_mgrab = false;
    g_mbuttons = 0;
    g_mgrab_win = NULL;
    SDL_SetAtomicInt(&g_saving, 0);
    SDL_SetAtomicInt(&g_saved_slot, 0);
    SDL_SetAtomicInt(&g_reload, 0);
    g_reload_path[0] = g_reload_tmp[0] = 0;
    g_uncap = g_online = false;
    memset(g_crop, 0, sizeof(g_crop));
    g_maxfps = -1;
    g_fps_cap = g_cap_own = 0;
    g_volume = 1.0f;
#ifdef XBASED_UWP
    g_mute_bg = false;
#else
    g_mute_bg = true;
#endif
    g_boot = 0;
    g_ov_up = true;     /* what's up before it (the dashboard's last picture, transitions off: #814) goes at its first frame */
    g_notice[0] = g_notice_file[0] = 0;
    g_notice_held = false;
    g_ff_hold = g_ff_on = false;
    nc_speed_set(1);
    g_dc_player = 0;
    g_front = true;
    g_pad_held_hk = -1;
    g_guide_alone = false;
    g_two_pad = NULL;
    memset(g_hk_eaten, 0, sizeof(g_hk_eaten));
    g_hk_any_eaten = false;
    memset(&g_next, 0, sizeof(g_next));
    memset(&g_pre, 0, sizeof(g_pre));
    memset(&g_live, 0, sizeof(g_live));
    g_gun.buttons = 0;
    g_gun.finger = 0;
    g_gun.mouse = false;
    memset(g_gun.shot, 0, sizeof(g_gun.shot));
    memset(g_gun.at, 0, sizeof(g_gun.at));
    ui_texture_free(g_hold);    /* (a run that ended before its core started kept it) */
    g_hold = g_hold_next;   /* the run before's last picture (run_end), under this one's start */
    memcpy(g_hold_at, g_hold_next_at, sizeof(g_hold_at));
    memcpy(g_hold_in, g_hold_next_in, sizeof(g_hold_in));
    g_hold_next = NULL;
    nc_present_run_reset();     /* the picture's settings: each game's own */
    hle_present_set_vsync(1);
    nc_osd_set_level(0);
    nc_audio_set_volume(1.0f);
    dash_set_real_drive(false);
}

/* A run's end that doesn't finish (a thread of the run's that doesn't
 * stop): END_WAIT_MS later the log says where it is, and xbased says so
 * and closes rather than stay behind a window that doesn't answer. */
#define END_WAIT_MS 20000
static SDL_AtomicInt g_end_armed;
static uint64_t g_end_by;

/* fatal_box off the window's thread, which is the one that doesn't answer */
static void watch_box(const char *title, const char *msg)
{
#ifdef XBASED_UWP
    uwp_message(title, msg, 60);
#elif defined(__APPLE__)
    mac_box(title, msg, 60);
#else
    fatal_box(title, msg);
#endif
}

static int SDLCALL end_watch(void *arg)
{
    (void)arg;
    for (;;) {
        SDL_Delay(250);
        if (SDL_GetAtomicInt(&g_end_armed) && SDL_GetTicks() > g_end_by) {
            const char *at = nc_core_end_step;
            nc_log("xbased-app", "the run's end didn't finish in %d s, stuck at %s", END_WAIT_MS / 1000,
                   at ? at : "the game's CPU stopping");
            watch_box("xbased", "The game didn't stop in time, so xbased has to close. The log says where it stopped.");
            app_exit(1);
        }
    }
    return 0;
}

static void end_watch_arm(bool on)
{
    static bool started;
    if (on && !started) {
        SDL_Thread *t = SDL_CreateThread(end_watch, "end watch", NULL);
        started = t != NULL;
        if (t) {
            SDL_DetachThread(t);
        }
    }
    g_end_by = SDL_GetTicks() + END_WAIT_MS;
    SDL_SetAtomicInt(&g_end_armed, on);
}

/* The run over: its core stopped where the guest is and reset for the
 * next one (nc_core_stop, nc_core_end); the window and the presenter,
 * its last picture on the screen, stay. */
static void run_end(void)
{
    mouse_hold(false);
    gun_pointer(false);
    saves_finish();         /* a savestate being written: whole first */
    audio_pause(true);
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i]) {
            SDL_RumbleGamepad(g_pads[i], 0, 0, 0);
        }
    }
    memset(g_rumble, 0, sizeof(g_rumble));
    const bool relaunch = g_next.kind == NEXT_AGAIN && !strcmp(g_next.extra, "relaunch");
    if (g_next.kind == NEXT_AGAIN && ui_is_overlay()) {
        g_hold_next = ui_texture_screen();  /* (NULL: none) */
        hle_present_frame_rect(g_hold_next_at);
        hle_present_frame_sight(g_hold_next_in);
    }
    if (g_hold) {
        ui_texture_free(g_hold);
        g_hold = NULL;
    }
#ifdef XBASED_DEVCTL
    nc_devctl_run(false);
#endif
    end_watch_arm(true);
    nc_core_stop(&g_core, g_next.kind == NEXT_AGAIN ? relaunch ? "the title's relaunch" : g_next.extra[0] ? "a state to load" : "a restart"
                          : g_next.kind == NEXT_DASH ? "back to the dashboard" : "xbased closes");
    pthread_join(g_core_thread, NULL);
    nc_core_end(&g_core, relaunch);
    if (g_next.kind != NEXT_AGAIN) {
        nc_io_cache_drives_end();
    }
    nc_present_run_end();   /* no frame of its to wait for: the overlay's changes shown as they come */
    end_watch_arm(false);
    g_session_paused_ms += paused_total();
    if (g_real_drive) {
        nc_gdox_shutdown();     /* the drive's disc given back (its state restored) */
    }
    if (g_drive_fd >= 0) {
        close(g_drive_fd);
        g_drive_fd = -1;
    }
    audio_pause(false);
    if (g_reload_tmp[0]) {
        remove(g_reload_tmp);   /* (a reload's state its run never played) */
    }
}

/* A run over before its core started: the drive it opened let go */
static int run_abort(void)
{
    if (g_real_drive) {
        nc_gdox_shutdown();
    }
    if (g_drive_fd >= 0) {
        close(g_drive_fd);
        g_drive_fd = -1;
    }
    return run_over();
}

/* The window full screen or not, and in which mode, as the options say
 * (fullscreen=, fsrate=) */
static void window_fullscreen(SDL_Window *win)
{
#ifndef XBASED_UWP
    const char *rate = opt_value("fsrate");
    screen_full(win, want_fullscreen(), rate && !strcmp(rate, "60"));
#else
    (void)win;
#endif
}

/* a word option on the command line (g_cmdline) */
static bool opt_cmdline(const char *word)
{
    for (int i = 0; i < g_ncmdline; i++) {
        if (!strcmp(g_cmdline[i], word)) {
            return true;
        }
    }
    return false;
}

/* The boot animation (#819, bootanim=1): a modded console's, the program
 * Cerbios plays as the console starts (C:\BootAnims\Xbox\BootAnim.xbe on
 * the hard disk, or the one C:\Cerbios.ini names: dash_bootanim_find), run
 * as a game's session starts, with the tray empty, as the BIOS runs it
 * before the disc. Its run over (its own end, a relaunch it asks for, a boot
 * that fails, or a minute gone) the game boots from a black screen, as a
 * restart boots it. Off, nothing of it runs but the option's look in the
 * run's options; on with no animation there, a look for its file. Not
 * before a savestate, a title's relaunch, the Xbox dashboard or a Chihiro
 * game. */
/* g_bootanim (above, by the savestates): this run is the animation's, its XBE's Xbox path */
static bool g_after_anim;       /* this run the game's after it (the log's line) */

static void hdd_dir(char *out, size_t n)
{
    const char *hv = opt_value("hdd");
    if (hv) {
        snprintf(out, n, "%s", hv);
    } else {
        snprintf(out, n, "%shdd", g_data_dir);
    }
}

static void bootanim_take(const char *disc)
{
    g_bootanim[0] = 0;
    const char *v = opt_value("bootanim");
    if (!v || !strcmp(v, "0") || !disc || !strcmp(disc, "none") || opt_flag("relaunch") || opt_value("loadstate")) {
        return;
    }
    char hdd[1024], x[sizeof(g_bootanim)];
    hdd_dir(hdd, sizeof(hdd));
    if (!dash_bootanim_find(hdd, x, sizeof(x))) {
        nc_log("xbased-app", "boot animation: none on the hard disk (Cerbios 3's E:\\Cerbios\\BootAnims, "
               "Cerbios 2's C:\\BootAnims)");
        return;
    }
    if (!nc_nbd_is_uri(disc)) {
        /* (a drive's or a network drive's disc is an Xbox one) */
        char drive[1024];
        if (!nc_gdox_marker_id(disc, drive, sizeof(drive))) {
            XdGame g;
            const bool arcade = xd_read_game(disc, &g) && xd_is_arcade(&g);
            xd_free_game(&g);
            if (arcade) {
                nc_log("xbased-app", "boot animation: not before a Chihiro game");
                return;
            }
        }
    }
    snprintf(g_bootanim, sizeof(g_bootanim), "%s", x);
    nc_log("xbased-app", "---- the boot animation %s, then the game", g_bootanim);
}

/* One run of the game: its options, its disc, the core booted on its own
 * thread, the window's loop until the run ends (g_next), then the run's
 * end (run_end). again: the session's run before went on into this one
 * (a relaunch, a state loaded, Restart). Returns g_next's kind. */
static int game_run(SDL_Window *win, bool xbox_dash, const char *disc, bool again)
{
#ifdef XBASED_DEVCTL
    nc_leak_run_start();    /* (before the first run's options: as xbased started) */
#endif
    nc_io_closes_wait(-1);  /* (the last run's files, closed) */
    nc_core_left_wait();    /* (and its memory, let go) */
    run_reset();
    run_args();
    if (again) {
        nc_log("xbased-app", "---- started again (%s)",
               g_after_anim ? "the game, after its boot animation" : opt_flag("relaunch") ? "the title's relaunch"
               : opt_value("loadstate") ? "a state loaded" : "a restart");
    }
    g_after_anim = false;
    g_bootanim[0] = 0;
    if (!again && !xbox_dash) {
        bootanim_take(disc);
    }
    const bool anim = g_bootanim[0] != 0;   /* this run the boot animation's: no disc, as the dashboard's */
    static char nbd_marker[MAX_PATH + 32];
    if (!xbox_dash && !anim && nc_nbd_is_uri(disc)) {
        /* an NBD server's image (nbd://host:port/export: GDOX's drive, #236):
         * the disc is a marker file naming it, which every opening of the
         * disc reads to share the one connection (core/nbd_image.h) */
        snprintf(nbd_marker, sizeof(nbd_marker), "%snbd_disc.txt", g_data_dir);
        if (!nc_nbd_marker_write(nbd_marker, disc)) {
            fatal_box("xbased", "Can't write the NBD disc's marker file in the data folder.");
            return run_abort();
        }
        nc_log("xbased-app", "disc from %s", disc);
        disc = nbd_marker;
    }
    if (!xbox_dash && !anim) {
        /* (a network folder's, typed: as the library has it) */
        if (!nc_share_path(disc) || !nc_share_tidy(disc, g_disc, sizeof(g_disc))) {
            snprintf(g_disc, sizeof(g_disc), "%s", disc);
        }
        {
            /* a folder with an ISO attacher's default.xbe beside the game's
             * image, as a modded Xbox keeps them: the image (#367) */
            char img[MAX_PATH * 2];
            if (nc_fold_attached_image(g_disc, img, sizeof(img))) {
                nc_log("xbased-app", "%s: an attacher's folder, its image %s", g_disc, img);
                snprintf(g_disc, sizeof(g_disc), "%s", img);
            }
        }
        char drive[1024];
        bool drive_ok = true;
        if (nc_gdox_marker_id(g_disc, drive, sizeof(drive))) {
            /* the disc in a drive (#606): opened once for the whole run,
             * every opening of the disc after sharing it (core/gdox_image.h) */
            g_real_drive = true;
            g_drive_fd = open(g_disc, O_RDONLY | O_BINARY);
            drive_ok = g_drive_fd >= 0 && nc_gdox_attach(g_drive_fd);
        }
        game_options(g_disc);
        if (g_real_drive) {
            if (!drive_ok) {
                char why[400], msg[600];
                nc_gdox_last_error(why, sizeof(why));
                nc_log("xbased-app", "the drive's disc can't be opened: %s", why[0] ? why : "-");
                snprintf(msg, sizeof(msg), "%s%s%s", T(S_DRIVE_FAILED), why[0] ? "\n\n" : "", why);
                fatal_box("xbased", msg);
                return run_abort();
            }
            dash_set_real_drive(true);
            nc_log("xbased-app", "disc: the one in the drive %s", drive);
        }
        /* an extracted game: its folder (or default.xbe) read as the disc it makes */
        char xbe[MAX_PATH * 2];
        g_disc_fd = open(nc_fold_xbe_path(g_disc, xbe, sizeof(xbe)) ? xbe : g_disc, O_RDONLY | O_BINARY);
        if (g_disc_fd < 0) {
            nc_log("xbased-app", "can't open the disc %s (%s)", g_disc, strerror(errno));
        }
    } else {
        /* the controls as a game's (game_options), xbased.ini's alone: left
         * unresolved, the Xbox dashboard got no controller until the in-game
         * menu resolved them on Resume (#124) */
        xd_clean_name(xbox_dash ? "Xbox Dashboard" : disc, g_game_name, sizeof(g_game_name));
        snprintf(g_disc_name, sizeof(g_disc_name), "%s", g_game_name);
        char path[MAX_PATH + 16];
        snprintf(path, sizeof(path), "%s", cfg_global_path());
        Config global, none;
        cfg_load(&global, path);
        memset(&none, 0, sizeof(none));
        im_resolve(&g_map, &global, &none);
#ifdef __ANDROID__
        touch_reload(&global);
#endif
    }
    devices_chosen();   /* the game's own over the dashboard's */
    char hdd[1024];
    hdd_dir(hdd, sizeof(hdd));
    make_hdd(hdd);
    {
        /* The cache partitions as the last session left them, or empty with
         * cache.clear=1, and at a restart too then (the game's files from
         * the disc again, not an older copy; #308). Not on the title's own
         * relaunch: the game is the same one, and what it copied to its
         * cache before it is what it reads after (Splinter Cell Chaos
         * Theory's 33 mission files copied after the briefing, its mission
         * hung without them, #675) */
        const char *cc = opt_value("cache.clear");
        const bool clear = cc && strcmp(cc, "0");
        if (!again || (clear && !opt_flag("relaunch") && !anim)) {
            nc_io_cache_drives_begin(hdd, clear);
        }
    }
    if (!anim) {
        /* downloaded content and title updates copied in by hand: signed for
         * this console. With no title of its own (the console's dashboard),
         * every title's: it lists them, and starts any game (ToeJam & Earl III
         * leaves a mark in the ones it once refused and never looks at them
         * again, #633) */
        const int resigned = xi_resign_downloads(hdd, g_title_id);
        if (resigned) {
            nc_log("xbased-app", "%d downloaded content file(s) (title %08x, 0: all) re-signed for this console", resigned,
                   g_title_id);
        }
    }
    nc_io_set_hdd_root(hdd);

    NcOptions opt;
    nc_options_init(&opt);
    for (int i = 0; i < g_nargs; i++) {
        const char *a = g_args[i];
        if (!strcmp(a, "online") || (!strncmp(a, "online=", 7) && strcmp(a + 7, "0"))) {
            g_online = true;
        }
    }
    if (g_online || anim) {
        /* (the boot animation: as it is, the game's frame rate and patches for the game) */
        int dropped = 0;
        for (int i = 0; i < g_nargs; i++) {
            char *a = g_args[i];
            if (!strcmp(a, "uncap") || !strncmp(a, "uncap=", 6) || !strncmp(a, "fpscap=", 7) ||
                !strncmp(a, "xcheat=", 7) || !strncmp(a, "mod=", 4) || !strncmp(a, "cheat=", 6)) {
                a[0] = 0;
                dropped++;
            }
        }
        if (g_online) {
            nc_log("xbased-app", "online mode: original frame rate and speed, no patches, mods or cheats (%d settings "
                   "left out)", dropped);
        }
    }
    HleCalib cal = {0};     /* the picture's calibration (#692): the global values, then the game's */
    for (int i = 0; i < g_nargs; i++) {
        const char *a = g_args[i];
        char resolved[2400];
        if (!strncmp(a, "xcheat=", 7) && a[7] && a[7] != '/' && a[7] != '\\' && a[8] != ':') {
            /* a cheat file under cheats/ (the shipped ones beside the
             * executable, the user's in the data folder) */
            char p[1300];
            snprintf(p, sizeof(p), "%s", a + 7);
            char *bar = strrchr(p, '|');
            const char *states = bar ? bar + 1 : "";
            if (bar) {
                *bar = 0;
            }
            char full[1400];
            snprintf(full, sizeof(full), "%s%s", g_data_dir, p);
            if (access(full, 0) != 0) {
                snprintf(full, sizeof(full), "%s%s", g_exe_dir, p);
            }
            snprintf(resolved, sizeof(resolved), "xcheat=%s|%s", full, states);
            a = resolved;
        }
        if (nc_option(&opt, a)) {
            continue; /* the core's */
        }
        if (nc_debug_set(a)) {
            /* a debug option of the ini files (#794): in the log for any report made with it */
            nc_log("xbased-app", "debug option %s%s", a, !strncmp(a, "debug.caps=", 11) || !strncmp(a, "debug.gpu=", 10) ?
                   " (only as xbased.ini had it when xbased started)" : "");
            continue;
        }
        if (!strncmp(a, "aspect=", 7)) {
            const char *v = a + 7;
            nc_present_set_aspect(!strcmp(v, "4:3")       ? NC_ASPECT_4_3
                                  : !strcmp(v, "16:9")    ? NC_ASPECT_16_9
                                  : !strcmp(v, "stretch") ? NC_ASPECT_STRETCH
                                                          : NC_ASPECT_AUTO);
        } else if (!strncmp(a, "overscan=", 9)) {
            nc_present_set_overscan(atoi(a + 9));
        } else if (!strncmp(a, "maxfps=", 7)) {
            g_maxfps = !strcmp(a + 7, "refresh") ? -1 : atoi(a + 7);
        } else if (!strncmp(a, "crop", 4) && a[4] && a[5] == '=' && strchr("hvlrtb", a[4])) {
            static const char sides[] = "lrtb";
            const int v = atoi(a + 6);
            if (a[4] == 'h' || a[4] == 'v') {
                g_crop[a[4] == 'h' ? 0 : 2] = g_crop[a[4] == 'h' ? 1 : 3] = v;
            } else {
                g_crop[strchr(sides, a[4]) - sides] = v;
            }
            nc_present_set_crop(g_crop[0], g_crop[1], g_crop[2], g_crop[3]);
        } else if (!strncmp(a, "fxaa=", 5)) {
            nc_present_set_fxaa(atoi(a + 5) != 0);
        } else if (!strncmp(a, "upscale=", 8)) {
            nc_present_set_upscale(nc_upscale_from_name(a + 8));
        } else if (!strncmp(a, "downsample=", 11)) {
            nc_present_set_down(atoi(a + 11));
        } else if (!strncmp(a, "crt=", 4)) {
            presets_set(a + 4, NULL, -1);
        } else if (!strncmp(a, "signal=", 7)) {
            presets_set(NULL, a + 7, -1);
#ifndef XBASED_UWP
        } else if (!strncmp(a, "bfi=", 4)) {
            presets_set(NULL, NULL, atoi(a + 4));
#endif
        } else if (!strncmp(a, "vsync=", 6)) {
            hle_present_set_vsync(atoi(a + 6));
        } else if (!strncmp(a, "cal.range=", 10)) {
            cal.limited = !strcmp(a + 10, "limited");
        } else if (!strncmp(a, "cal.bright=", 11)) {
            cal.bright = atoi(a + 11);
        } else if (!strncmp(a, "cal.contrast=", 13)) {
            cal.contrast = atoi(a + 13);
        } else if (!strncmp(a, "cal.sat=", 8)) {
            cal.sat = atoi(a + 8);
        } else if (!strncmp(a, "cal.gamma=", 10) || !strncmp(a, "brightness=", 11)) {
            cal.gamma = atoi(strchr(a, '=') + 1);   /* (brightness: 1.3.4's of a game, the same curve) */
        } else if (!strncmp(a, "volume=", 7)) {
            g_volume = atoi(a + 7) / 100.0f;
        } else if (!strncmp(a, "showfps=", 8)) {
            nc_osd_set_level(atoi(a + 8));
        } else if (!strncmp(a, "loadram=", 8)) {
#ifndef XBASED_UWP
            g_loadram = atoi(a + 8) != 0;   /* (the Xbox: its app's 5 GB don't hold a game's image) */
#endif
        } else if (!strncmp(a, "mutebg=", 7)) {
#ifndef XBASED_UWP
            g_mute_bg = atoi(a + 7) != 0;
#endif
        }
    }
    hle_present_set_calib(&cal);
    nc_audio_set_volume(g_volume);
    if (g_online) {
        nc_win_mods_cleanup(g_exe_dir);     /* none of the mods, the widescreen database's included */
    } else {
        nc_win_mods_prepare(g_exe_dir, g_disc_fd, g_args, g_nargs);
    }
    g_cap_own = opt.fps_cap;
    if (opt.uncap && opt.fps_cap <= 0 && g_maxfps != 0) {
        /* uncapped with no limit of the game's own: the global one, never
         * under 60 (games without a frame cap of their own ran at hundreds) */
        opt.fps_cap = g_maxfps < 0 ? screen_hz(win) : g_maxfps < 60 ? 60 : g_maxfps;
    }
    nc_options_apply(&opt);
    g_uncap = opt.uncap;
    g_fps_cap = opt.fps_cap;
    live_baseline();
    {
        /* a reload's state (reload_start): gone once this run plays */
        const char *ls = opt_value("loadstate");
        const size_t ln = ls ? strlen(ls) : 0;
        if (ln > 11 && !strcmp(ls + ln - 11, "/reload.hxs")) {
            snprintf(g_reload_tmp, sizeof(g_reload_tmp), "%s", ls);
        }
    }
    nc_present_set_widescreen(opt.video >= 0 && (opt.video & NC_VIDEO_WIDESCREEN));
    nc_present_set_widescreen_patch(!g_online && nc_win_mods_widescreen());
    nc_log("xbased-app", "native core: disc %s, hdd %s%s", g_disc, hdd, opt.uncap ? ", frame rate uncapped" : "");

    const char *shown = anim ? disc : g_disc;  /* (the animation's run: the game's name already) */
    const char *title = strrchr(shown, '\\');
    const char *title2 = strrchr(shown, '/');
    title = title2 > title ? title2 : title;
    char wtitle[512];
    snprintf(wtitle, sizeof(wtitle), "xbased - %s",
             xbox_dash ? "Xbox Dashboard" : g_real_drive ? g_game_name : title ? title + 1 : shown);
    SDL_SetWindowTitle(win, wtitle);
    window_fullscreen(win);
#ifdef __ANDROID__
    touch_in_menus(false, true);    /* the touch controller the game's now */
    touch_kbd_show(false);
#endif
    {
        char path[MAX_PATH + 16];
        snprintf(path, sizeof(path), "%s", cfg_global_path());
        Config global;
        cfg_load(&global, path);
        g_fx = cfg_bool(&global, "ui.fx", true);
    }
    pads_resync();      /* the controllers the dashboard had: their events taken there */
    wh_sync();          /* the wheels there already: each port's kind from the start (#556) */
    pads_changed();

#ifndef XBASED_UWP
    nc_ram_image_want(g_loadram && !g_real_drive);
#endif
    if (anim) {
        nc_core_set_hdd_xbe(g_bootanim);
    }
    nc_core_fault_install(&g_core);     /* (the handlers once a process; the run's core each run) */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_create(&g_core_thread, &attr, core_thread, NULL);
    pthread_attr_destroy(&attr);
    nc_osd_set_vcpu(g_core_thread);

    bool paused = false, minimized = false, focused = true;
    uint64_t raise_at = 0;
    (void)raise_at;
    const uint64_t run_t0 = SDL_GetTicks();
    while (!g_next.kind) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
#ifdef __ANDROID__
            if (ev.type == SDL_EVENT_FINGER_DOWN || ev.type == SDL_EVENT_FINGER_MOTION ||
                ev.type == SDL_EVENT_FINGER_UP || ev.type == SDL_EVENT_FINGER_CANCELED) {
                gun_finger(&ev.tfinger, touch_kbd_event(&ev));  /* (the controller's too) */
                continue;
            }
            /* the fingers' own mouse (SDL's, a pen's too: its fingers come
             * as well) while the touch controller or the keyboard has them */
            if ((touch_shown() || touch_kbd_shown()) &&
                ((ev.type == SDL_EVENT_MOUSE_MOTION &&
                  (ev.motion.which == SDL_TOUCH_MOUSEID || ev.motion.which == SDL_PEN_MOUSEID)) ||
                 ((ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                  (ev.button.which == SDL_TOUCH_MOUSEID || ev.button.which == SDL_PEN_MOUSEID)))) {
                continue;
            }
#endif
            switch (ev.type) {
            case SDL_EVENT_QUIT:
                close_xbased();     /* (a stop asked of the app: the system's, the console closing it) */
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                /* the window closed: back to the dashboard that started
                 * the game, else (a launcher's) xbased closes */
                nc_log("xbased-app", "the window closed");
                run_next(g_from_dash ? NEXT_DASH : NEXT_CLOSE, NULL);
                break;
            case SDL_EVENT_KEY_DOWN: {
                if (ev.key.repeat) {
                    break;
                }
#ifdef __ANDROID__
                if (ev.key.key == SDLK_AC_BACK) {
                    /* Android's back, the gesture's or a handheld's key (#813):
                     * the menu (and no keyboard for it); out of the touch
                     * controller's editor, the touch screen's keyboard */
                    if (touch_kbd_shown()) {
                        touch_kbd_show(false);
                    } else if (touch_editing()) {
                        touch_edit(false);
                    } else {
                        ingame_menu(win, &paused, minimized);
                    }
                    break;
                }
#endif
                g_pad_last = false;
                if (ev.key.key == SDLK_ESCAPE && g_mgrab) {
                    mouse_hold(false);
                    break;
                }
                /* the shortcuts (Settings > Shortcuts): the key with the
                 * Ctrl and Alt it was set with (exactly), Shift too if it
                 * was; Shift with quick save/load otherwise: slot 2 */
                const SDL_Keymod mod = mods_held(ev.key.mod);
                const uint8_t held = ((mod & SDL_KMOD_CTRL) ? 1 : 0) | ((mod & SDL_KMOD_ALT) ? 2 : 0) |
                                     ((mod & SDL_KMOD_SHIFT) ? 4 : 0);
                if (ev.key.key == SDLK_RETURN && (held & 2) && !(held & 1)) {
                    hotkey_do(win, IM_HK_FULL, true, 1, &paused, minimized);
                    break;
                }
                for (int h = 0; h < IM_HOTKEYS; h++) {
                    const uint8_t need = g_map.hk_mod[h];
                    if (ev.key.key == g_map.hotkey[h] && g_map.hotkey[h] != SDLK_UNKNOWN && (held & 3) == (need & 3) &&
                        (!(need & 4) || (held & 4))) {
                        if (need & 3) {
                            g_hk_eaten[ev.key.scancode] = true;   /* the game doesn't get the key */
                            g_hk_any_eaten = true;
                        }
                        hotkey_do(win, h, true, (held & 4) && !(need & 4) ? 2 : 1, &paused, minimized);
                        break;
                    }
                }
                break;
            }
            case SDL_EVENT_KEY_UP:
                /* the held shortcuts: fast forward, the cabinet's buttons */
                for (int h = 0; h < IM_HOTKEYS; h++) {
                    if ((h == IM_HK_TURBO || h == IM_HK_TEST || h == IM_HK_SERVICE) && ev.key.key == g_map.hotkey[h] &&
                        ev.key.key != SDLK_UNKNOWN) {
                        hotkey_do(win, h, false, 1, &paused, minimized);
                    }
                }
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
                g_pad_last = true;
                /* the controller's shortcuts: Guide with a button (Guide
                 * alone, a tap: on its release, nothing else pressed), the
                 * touchpad, Share, Back, L3 or R3 with a button; and the
                 * menu with Back and Start */
                if (!g_front && g_map.bg_ignore) {
                    break;      /* another program's (#592) */
                }
                SDL_Gamepad *gp = SDL_GetGamepadFromID(ev.gbutton.which);
                const int b = im_face(ev.gbutton.button);   /* as its label says (pad.face) */
                if (b == SDL_GAMEPAD_BUTTON_GUIDE) {
                    g_guide_alone = true;
                } else if (pad_guide_held(gp)) {
                    g_guide_alone = false;
                } else if (im_pad_held(gp, SDL_GAMEPAD_BUTTON_BACK) && im_pad_held(gp, SDL_GAMEPAD_BUTTON_START)) {
                    /* (the other's press, if it came with this one, would
                     * close it: Start is Resume there, #980) */
                    SDL_FlushEvent(SDL_EVENT_GAMEPAD_BUTTON_DOWN);
                    ingame_menu(win, &paused, minimized);
                    break;
                }
                pad_shortcut(win, gp, b, &paused, minimized);
                break;
            }
            case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                const int b = im_face(ev.gbutton.button);
                if (b == SDL_GAMEPAD_BUTTON_GUIDE && g_guide_alone) {
                    g_guide_alone = false;
                    for (int h = 0; h < IM_HOTKEYS; h++) {
                        if (g_map.hk_pad[h] == IM_HKP_GUIDE) {
                            hotkey_do(win, h, true, 1, &paused, minimized);
                            hotkey_do(win, h, false, 1, &paused, minimized);
                            break;
                        }
                    }
                }
                pad_shortcut_up(win, b, &paused, minimized);
                break;
            }
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                /* a trigger, as a button (L3 + LT, #1000) */
                const int b = ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER    ? IM_PB_LT
                              : ev.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ? IM_PB_RT
                                                                                : 0;
                if (!b || (!g_front && g_map.bg_ignore)) {
                    break;
                }
                SDL_Gamepad *gp = SDL_GetGamepadFromID(ev.gaxis.which);
                bool *const pulled = pad_pulled(gp, b);
                if (pulled && !*pulled && ev.gaxis.value > 16384) {
                    *pulled = true;
                    pad_shortcut(win, gp, b, &paused, minimized);
                } else if (pulled && *pulled && ev.gaxis.value < 8192) {
                    *pulled = false;
                    pad_shortcut_up(win, b, &paused, minimized);
                }
                break;
            }
            case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
            case SDL_EVENT_JOYSTICK_BUTTON_UP: {
                /* a button of a controller's that SDL's mapping hasn't (a
                 * handheld's M1 and M2 on Android): a shortcut's alone (#813) */
                const int raw = im_pad_extra_button(ev.jbutton.which, ev.jbutton.button);
                if (raw < 0 || (!g_front && g_map.bg_ignore)) {
                    break;
                }
                const int code = IM_HKP_RAW + raw;
                if (ev.type == SDL_EVENT_JOYSTICK_BUTTON_UP) {
                    if (g_pad_held_hk >= 0 && g_pad_held_code == code) {
                        hotkey_do(win, g_pad_held_hk, false, 1, &paused, minimized);
                        g_pad_held_hk = -1;
                    }
                    break;
                }
                g_pad_last = true;
                for (int h = 0; h < IM_HOTKEYS; h++) {
                    if (g_map.hk_pad[h] == code) {
                        g_pad_held_hk = h;
                        g_pad_held_code = code;
                        hotkey_do(win, h, true, 1, &paused, minimized);
                        break;
                    }
                }
                break;
            }
            case SDL_EVENT_JOYSTICK_ADDED:
                joystick_added(ev.jdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                pad_added(ev.gdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                pad_removed(ev.gdevice.which);
                break;
            case SDL_EVENT_JOYSTICK_REMOVED:
                wheels_changed();
                rp_look();
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                g_nw.width = ev.window.data1;
                g_nw.height = ev.window.data2;
                win_size();
                break;
            case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
                win_size();
                break;
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                cap_to_screen(win);
#if defined(_WIN32) && !defined(XBASED_UWP)
                nc_vsync_look();
#endif
                break;
#if defined(_WIN32) && !defined(XBASED_UWP)
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
                nc_vsync_look();
                break;
#endif
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
                minimized = ev.type == SDL_EVENT_WINDOW_MINIMIZED;
                pause_core(held(paused, minimized));
                audio_pause(held(paused, minimized));
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                focused = ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
                mods_released();
                g_gun.buttons = 0;
                memset(g_gun.shot, 0, sizeof(g_gun.shot));
                break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                g_gun.mx = g_gun.my = -1.0f;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                g_gun.mx = ev.motion.x;     /* (a light gun's aim) */
                g_gun.my = ev.motion.y;
                g_gun.moved |= ev.motion.xrel != 0 || ev.motion.yrel != 0;
                if (g_mgrab && SDL_GetWindowRelativeMouseMode(win)) {
                    im_mouse_move(ev.motion.xrel, ev.motion.yrel);  /* its own window's relative mode */
                }
                play_pointer(fabsf(ev.motion.xrel) + fabsf(ev.motion.yrel));
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                g_pad_last = false;
                if (g_gun.mouse && !paused) {
                    g_gun.buttons |= SDL_BUTTON_MASK(ev.button.button);     /* a light gun's trigger */
                    if (ev.button.button >= 1 && ev.button.button <= 5) {
                        /* a few of the game's frames at least */
                        g_gun.shot[ev.button.button] = SDL_GetTicksNS() + 80000000u;
                    }
                    break;
                }
                if (g_mgrab) {
                    g_mbuttons |= SDL_BUTTON_MASK(ev.button.button);
                } else if (g_map.mouse_stick && g_front && !paused) {
                    g_mgrab_win = win;
                    mouse_hold(true);       /* the click that takes it isn't the game's */
                    break;
                }
                play_pointer(2);
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                g_mbuttons &= ~SDL_BUTTON_MASK(ev.button.button);
                g_gun.buttons &= ~SDL_BUTTON_MASK(ev.button.button);
                break;
            default:
                break;
            }
        }
        rp_tick();
        play_pointer_tick();
        nc_auto_tick();
        ff_tick();
#ifdef XBASED_DEVCTL
        nc_devctl_tick(&paused, minimized);
#endif
        if (nc_auto_take_menu()) {
            ingame_menu(win, &paused, minimized);
        }
#ifdef __ANDROID__
        if (touch_take_menu()) {
            ingame_menu(win, &paused, minimized);   /* the touch controller's menu button */
        }
        {
            /* the editor opened or done: the game held meanwhile (held()) */
            static bool editing;
            if (touch_editing() != editing) {
                editing = touch_editing();
                pause_core(held(paused, minimized));
                audio_pause(held(paused, minimized));
            }
        }
#endif
        if (g_dc_player) {
            /* a player's controller gone: the menu, which pauses, and why */
            const int p = g_dc_player;
            g_dc_player = 0;
            if (g_map.dc_pause && SDL_GetAtomicInt(&g_core_state) == 1) {
                char msg[256];
                snprintf(msg, sizeof(msg), T(S_PAD_DC), p);
                nc_log("xbased-app", "player %d's controller disconnected: the menu opens", p);
                dash_ingame_notice(msg);
                ingame_menu(win, &paused, minimized);
            }
        }
        {
            /* the window in front or behind another (run_front): the mouse
             * let go, the sound off if asked, a Guide tap forgotten */
            const bool front = focused;
            if (front != g_front) {
                g_front = front;
                mods_released();
                if (front) {
                    nc_audio_set_volume(g_volume);
                } else {
                    mouse_hold(false);
                    g_guide_alone = false;
                    if (g_mute_bg) {
                        nc_audio_set_volume(0);
                    }
                }
            }
        }
        update_pads(focused);
        screen_follow(win);
#if NC_DEV_BUILD
        state_request_poll();
#endif
#ifdef __ANDROID__
        {
            /* a front end's game with this one still here (#843): the same
             * one goes on; another, this one's session is over and the
             * dashboard plays it (it takes it, dash_run) */
            char g[1024];
            if (nc_android_game_asked(g, sizeof(g), false)) {
                if (!strcmp(g, g_disc) || (disc && !strcmp(g, disc))) {
                    nc_android_game_asked(g, sizeof(g), true);
                } else {
                    nc_log("xbased-app", "another game asked for: this one over");
                    quit_to_dash();
                }
            }
        }
#endif
#ifdef XBASED_UWP
        {
            char g[1024];
            if (uwp_game_asked(g, sizeof(g), false)) {
                if (!strcmp(g, g_disc) || (disc && !strcmp(g, disc))) {
                    uwp_game_asked(g, sizeof(g), true);
                } else {
                    nc_log("xbased-app", "another game asked for: this one over");
                    quit_to_dash();
                }
            }
        }
#endif
#ifndef XBASED_SOLE_APP
        if (SDL_GetTicks() >= raise_at) {
            /* another xbased of this data folder started (win_session.h):
             * this one to the front; its game not while this one plays */
            raise_at = SDL_GetTicks() + 250;
            char d[1024], o[1300];
            if (xs_raise_taken(d, sizeof(d), o, sizeof(o))) {
                nc_log("xbased-app", "another xbased started: this one to the front%s", d[0] ? ", its game left" : "");
                window_raise(win);
            }
        }
#endif

        /* the GPU can't draw the game (no Vulkan device, a driver lacking
         * what it needs): the game ran on with its sound over a black
         * window, the reason only in the log */
        if (nc_hle_fatal_kind() == NC_FATAL_DRIVER) {
            pause_core(true);           /* (its sound went on under the box, #378) */
            audio_pause(true);
            fatal_box("xbased", nc_hle_fatal());
            run_next(run_over(), NULL);
            break;
        }
        /* the GPU's device lost: the game ran on, with its sound and the
         * controllers, behind the last picture, and not even the in-game
         * menu was drawn. Started from the dashboard, xbased starts again
         * there; on its own (a launcher's), it closes */
        if (nc_hle_gpu_lost_why()) {
            pause_core(true);
            audio_pause(true);
            fatal_box("xbased", run_over() == NEXT_DASH && gpu_lost_again() ?
                      "The graphics driver stopped responding, so xbased has to start again. The log says more." :
                      "The graphics driver stopped responding, so xbased has to close. The log says more.");
            run_next(run_over(), NULL);
            break;
        }
        const int state = SDL_GetAtomicInt(&g_core_state);
        if (anim && (state < 0 || SDL_GetTicks() - run_t0 - paused_total() > 60000)) {
            /* the animation over: its own end (a quit or a relaunch), a boot
             * that failed (the log says why), or still on after a minute */
            nc_log("xbased-app", "boot animation: %s", state >= 0 ? "still on after a minute" :
                   g_core.kernel.quit || g_core.kernel.relaunch ? "over" : "it couldn't run");
            run_next(NEXT_AGAIN, NULL);
            break;
        }
        if (state < 0) {
            if (g_core.kernel.relaunch) {
                run_next(NEXT_AGAIN, "relaunch");
                break;
            }
            if (g_core.kernel.quit) {
                if (g_core.kernel.quit_no_dash) {
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "xbased", T(S_NO_DASHBOARD), win);
                } else if (!fx_to_dash(run_over())) {
                    fx_out();
                }
                run_next(run_over(), NULL);
                break;
            }
            /* it couldn't start, or the game itself crashed: that one stayed
             * behind its last picture, with no menu to leave it by (#1006) */
            const char *why = nc_hle_fatal();
            if (why || run_over() != NEXT_DASH) {
                audio_pause(true);
                fatal_box("xbased", why ? why : T(S_GAME_CRASHED));
            } else {
                dash_notice(T(S_GAME_CRASHED));
            }
            run_next(run_over(), NULL);
            break;
        }
        overlay_tick();
        reload_poll();
#ifdef __linux__
        display_nominal(win);
#endif
        if (minimized || g_nw.width <= 0 || !nc_present_frame(&g_nw)) {
            SDL_Delay(8); /* nothing to wait for the display on */
        }
        if (g_real_drive && nc_gdox_waiting() != g_disc_out) {
            /* the drive's disc taken out: the game held, a note up, until
             * the same disc is back (core/gdox_image.c waits for it) */
            g_disc_out = !g_disc_out;
            g_notice_held = g_disc_out;
            if (g_disc_out) {
                notice(T(S_INSERT_DISC), NULL);
            }
            nc_log("xbased-app", "the drive's disc %s", g_disc_out ? "taken out: the game held" : "back");
            pause_core(held(paused, minimized));
            audio_pause(held(paused, minimized));
        }
    }
    nc_log("xbased-app", "native core: the run ends");
    run_end();
    if (anim && g_next.kind == NEXT_AGAIN) {
        hle_disp_blank();       /* (the animation's last picture off: the game from black) */
        g_after_anim = true;
    }
#ifdef XBASED_DEVCTL
    nc_leak_run_end(g_data_dir, wtitle);
#endif
    return g_next.kind;
}

/* A game's session: its runs one after the other, each where the last
 * one left off, until it goes back to the dashboard or xbased closes */
static int game_session(SDL_Window *win, bool xbox_dash, const char *disc)
{
    for (bool again = false;; again = true) {
        const int next = game_run(win, xbox_dash, disc, again);
        if (next != NEXT_AGAIN) {
            nc_kernel_handoff_drop();   /* (a relaunch whose run never booted: its page, its memory) */
            return next;
        }
        cmdline_next(g_next.extra[0] ? g_next.extra : NULL);
    }
}

/* ------------------------------------------------------------ xbased */

/* A game started on its own: its window as a game's always was, 4:3,
 * 1280x960 (on Windows at the screen's scale), made smaller, still 4:3,
 * where it wouldn't fit the screen's free area (at 125% or 150% on a
 * 1080p screen its title bar went above the top edge, out of reach);
 * the dashboard's is 1280x720, and a game started from it stays in it */
static void game_window_size(int *w, int *h)
{
    const SDL_DisplayID d = screen_now();
    float k = 1.0f;
#ifdef _WIN32
    k = d ? SDL_GetDisplayContentScale(d) : 1.0f;
    k = k > 0.0f ? k : 1.0f;
#endif
    int cw = (int)(1280.0f * k + 0.5f), ch = (int)(960.0f * k + 0.5f);
    SDL_Rect ub;
    if (d && SDL_GetDisplayUsableBounds(d, &ub) && ub.w > 0 && ub.h > 0) {
        /* (95% of it, less a window's edges and title bar) */
        const int fit_w = ub.w * 95 / 100 - (int)(16.0f * k), fit_h = ub.h * 95 / 100 - (int)(40.0f * k);
        if (fit_w > 0 && fit_h > 0 && (cw > fit_w || ch > fit_h)) {
            if ((int64_t)fit_w * 3 < (int64_t)fit_h * 4) {
                cw = fit_w;
                ch = fit_w * 3 / 4;
            } else {
                ch = fit_h;
                cw = fit_h * 4 / 3;
            }
        }
    }
    *w = cw;
    *h = ch;
}

/* The GPU's caches (shaders, pipelines) beside the hard disk's folder, the
 * settings' (a game's own hdd= keeps them there too): the GPU reads where
 * they are as its device is made */
static void gpu_base(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    const char *hv = opt_value("hdd");
    char base[1100];
    if (hv) {
        snprintf(base, sizeof(base), "%s/../hle", hv);
    } else {
        snprintf(base, sizeof(base), "%shle", g_data_dir);
    }
    mkdir(base, 0775);
    setenv("XBASED_NATIVE_BASE", base, 1);
    shader_cache_by_version(base);
}

/* The user's gamepad mappings, beside the program */
static void pad_mappings(void)
{
    char db[MAX_PATH + 32];
    snprintf(db, sizeof(db), "%sgamecontrollerdb.txt", g_exe_dir);
    const int n = SDL_AddGamepadMappingsFromFile(db);
    if (n > 0) {
        nc_log("xbased-app", "%d gamepad mappings from %s", n, db);
    }
}

/* The devices and the screen the settings chose, before anything is on them
 * (the dashboard's settings tell of others: dash.c) */
static void devices_chosen(void)
{
    nc_sound_choose(NC_SOUND_OUT, opt_value("audio.device"));
    nc_sound_choose(NC_SOUND_MIC, opt_value("voice.mic"));
    nc_sound_choose(NC_SOUND_VOICE, opt_value("voice.device"));
    const char *v = opt_value("voice.volume");
    nc_comm_set_volume(v ? atoi(v) : 100);
    screen_choose(opt_value("monitor"));
}

/* The one window, the dashboard's and every game's, and its presenter:
 * the game's pictures and, over them, the interface (the dashboard, the
 * in-game menu, the transitions, the notices) as its overlay. */
static SDL_Window *window_up(bool game)
{
    char fonts[MAX_PATH + 16];
    snprintf(fonts, sizeof(fonts), "%sfonts/", g_exe_dir);
#if !defined(XBASED_UWP) && !defined(__ANDROID__)
    {
        /* the program without the rest of its download (opened inside the
         * zip, or copied by itself): it couldn't write a word */
        char font[MAX_PATH + 40];
        snprintf(font, sizeof(font), "%sPlay-Regular.ttf", fonts);
        if (!SDL_GetPathInfo(font, NULL)) {
            fatal_box("xbased", "The files that come with xbased aren't next to it (its \"fonts\" folder is missing).\n\n"
                      "Unpack the whole download into a folder and open xbased from there.");
            return NULL;
        }
    }
#endif
#ifdef _WIN32
    const SDL_WindowFlags vk_flag = 0;            /* the presenter makes its own Win32 surface */
#else
    const SDL_WindowFlags vk_flag = SDL_WINDOW_VULKAN; /* SDL_Vulkan_CreateSurface's (swapchain.c) */
#endif
    int ww = 1280, wh = 720;
#if !defined(XBASED_UWP) && !defined(__ANDROID__)
    if (game) {
        game_window_size(&ww, &wh);
    }
#else
    (void)game;
#endif
    SDL_Window *win = SDL_CreateWindow("xbased", ww, wh,
                                       vk_flag | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!win) {
        fatal_box("xbased", SDL_GetError());
        return NULL;
    }
#ifdef _WIN32
    screen_start(win, game);
#else
    screen_start(win, false);
#endif
    window_fullscreen(win);
    SDL_ShowWindow(win);
#if defined(_WIN32) && !defined(XBASED_UWP)
    /* the gamepads looked for behind the window, while the GPU's device is
     * made: 130 ms here, which the window waited for (#831) */
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        nc_log("xbased-app", "no gamepads: %s", SDL_GetError());
    }
    pad_mappings();
#endif
    ptr_install(win);   /* xbased's pointer (pointer.h) */
    g_play_win = win;
    SDL_PropertiesID props = SDL_GetWindowProperties(win);
#ifdef XBASED_UWP
    ptr_hide(win);      /* shown as the mouse moves */
    g_nw.hwnd = uwp_core_window(win);   /* Dozen's surface takes the CoreWindow (vk/swapchain.c) */
#else
    SDL_HideCursor();   /* shown as the mouse moves */
    g_nw.hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
#endif
    g_nw.hinstance = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, NULL);
    g_nw.sdl_window = win;
    win_size();
    gpu_base();
#ifdef __ANDROID__
    {
        /* a GPU driver of the user's own (gpu_driver.h): the device is made
         * once, here, with the one the settings chose */
        Config global;
        cfg_load(&global, cfg_global_path());
        gpu_driver_use(cfg_get(&global, "gpu.driver"));
    }
#endif
    /* the GPU's device and the presenter, once: the dashboard and every game
     * draw through them */
    char why[512] = "";
    bool gpu;
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (g_gpu_early.on) {
        gpu_early_wait();
        gpu = g_gpu_early.ok;
        snprintf(why, sizeof(why), "%s", g_gpu_early.why);
    } else
#endif
    {
        gpu = nc_hle_gpu_init(why, sizeof(why));
    }
    if (!gpu) {
        nc_log("xbased-app", "no GPU device: %s; the dashboard on a renderer of its own, no game can run", why);
    } else if (!nc_present_init() || !ui_init_overlay(fonts, ov_present, ov_size)) {
        nc_log("xbased-app", "no presenter: the dashboard on a renderer of its own, no game can run");
    } else {
#if defined(_WIN32) && !defined(XBASED_UWP)
        nc_present_prepare_start(&g_nw);
#endif
    }
    return win;
}

#ifdef XBASED_UWP
/* The Xbox's entry: the start's arguments (the dev tools' note, uwp.h),
 * the guest's addresses held before anything else (SDL, the app's
 * window), then SDL runs the app (a CoreWindow) and calls xb_main. */
static int xb_main(int argc, char *argv[]);
static int g_uwp_argc;
static char **g_uwp_argv;

static int SDLCALL uwp_app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    uwp_app_started();
    return xb_main(g_uwp_argc, g_uwp_argv);
}

int main(int argc, char *argv[])
{
    char **next = NULL;
    const int n = uwp_next_run(argc > 0 ? argv[0] : "xbased", &next);
    /* (a start from the console's menu: no arguments of ours, only the
     * app's activation, -ServerName:App.AppX...mca, no disc) */
    g_uwp_argc = n > 0 ? n : argc > 1 ? 1 : argc;
    g_uwp_argv = n > 0 ? next : argv;
    nc_vm_reserve_early();
    uwp_uri_listen();
    return SDL_RunApp(g_uwp_argc, g_uwp_argv, uwp_app_main, NULL);
}

static int xb_main(int argc, char *argv[])
#else
/* The processor's SSE4.1 and POPCNT, which the build uses everywhere (win.cmake,
 * linux.cmake): without them the first such instruction ended the run with
 * no word (a Core 2's, #757); said now before anything runs. */
static bool cpu_ok(void)
{
#if !defined(__x86_64__) && !defined(__i386__)
    return true;    /* (aarch64: ARMv8.0 is all the translator needs) */
#else
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_SSE4_1) || !(c & bit_POPCNT)) {
        static const char msg[] = "xbased needs a processor with SSE4.1 and POPCNT (an Intel Core i, "
                                  "an AMD FX or newer), and this one doesn't have them.";
#ifdef _WIN32
        MessageBoxA(NULL, msg, "xbased", MB_OK | MB_ICONERROR);
#else
        fprintf(stderr, "xbased: %s\n", msg);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "xbased", msg, NULL);
#endif
        return false;
    }
    return true;
#endif
}

#ifdef __ANDROID__
/* Android's entry (SDL_main, on SDLActivity's thread): the start's
 * arguments (the dev tools' note, uwp.h), else the dashboard */
static int xb_main(int argc, char *argv[]);

int main(int argc, char *argv[])
{
    char **next = NULL;
    const int n = uwp_next_run(argc > 0 ? argv[0] : "xbased", &next);
    return n > 0 ? xb_main(n, next) : xb_main(argc, argv);
}

static int xb_main(int argc, char *argv[])
#else
int main(int argc, char *argv[])
#endif
#endif
{
#ifndef XBASED_UWP
    if (!cpu_ok()) {
        return 1;
    }
#endif
#if defined(_WIN32) && !defined(XBASED_UWP)
    xb_aslr_check();    /* Windows' first memory where the guest's goes: run again without (win_aslr.h) */
#endif
    if (!short_options(&argc, argv)) {
        return 0;
    }
    /* The gamepads with the window in the background (the dashboard behind a
     * launcher, a game after a click elsewhere): as the environment's, which
     * SDL takes where the hint set at run time didn't (a virtual gamepad's
     * moves behind another window were dropped with it). */
    if (!getenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS")) {
#ifdef _WIN32
        _putenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=1");
#else
        setenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", 0);
#endif
        SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", false);
    }
    exe_dir();
    const char *disc = NULL;
    /* the lone words the options take; the first other one is the disc
     * ("xbased pick" took "pick" for a disc's path) */
    static const char *const k_words[] = {"uncap", "relaunch", "fullscreen", "console", "dash", "pick", "online"};
    for (int i = 1; i < argc; i++) {
        bool word = is_option_arg(argv[i]);
        for (size_t w = 0; w < sizeof(k_words) / sizeof(k_words[0]) && !word; w++) {
            word = !strcmp(argv[i], k_words[w]);
        }
        if (!disc && !word) {
            disc = argv[i];
        } else if (g_ncmdline < MAX_ARGS && argv[i][0]) {
            g_cmdline[g_ncmdline++] = strdup(argv[i]);
        }
    }
    run_args();
#ifndef XBASED_SOLE_APP
    /* one xbased a data folder (#590, win_session.h): another one there
     * comes to the front, given the game this one was started with */
    if (!xs_claim(disc, (const char *const *)g_cmdline, g_ncmdline)) {
        return 0;
    }
    nc_vm_reserve_early();      /* the guest's addresses before SDL and the window's hooks (#321) */
#endif
    log_setup(opt_flag("console"));
    nc_log("xbased-app", "xbased " XBASED_VERSION " (an original Xbox emulator by crazyriddler), " NC_PLATFORM_NAME);
    /* xbased.ini's debug options before the GPU's device is made, once for every game: caps= and gpu= act there, and
     * quirks= on what the dashboard sets up ahead of the first one (#794) */
    for (int i = 0; i < g_nargs; i++) {
        nc_debug_set(g_args[i]);
    }
#ifdef __ANDROID__
    {
        char modes[1024];
        if (nc_android_string("displayModes", modes, sizeof(modes)) && modes[0]) {
            nc_log("xbased-app", "screen %s", modes);
        }
    }
#endif
    net_logins();
    nc_win_mods_cleanup(g_exe_dir);     /* what an update took away (win_mods.h) */
    xb_game_register();                 /* Windows' Game Mode for xbased (win_game.h, #737) */
#if defined(_WIN32) && !defined(XBASED_UWP)
    gpu_base();
    g_gpu_early.on = pthread_create(&g_gpu_early.t, NULL, gpu_early_thread, NULL) == 0;
#endif

    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef XBASED_UWP
    /* SDL3-uwp's one joystick driver, Windows.Gaming.Input: off unless asked
     * (no controller worked on the console) */
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
#endif
    /* SDL's own PS3 drivers, off unless asked, the DualShock 3's buttons'
     * pressure with them (input_map.c pad_pressure, #420). Windows: the one
     * for Sony's driver (sixaxis.sys) and DsHidMini's SXS mode, which takes
     * the pad's state as a feature report. The other one with it took every
     * DualShock 3 first, being first in SDL's list, and reads them as their
     * USB reports: none from those two drivers, no pressure (#634). Linux:
     * that one, through hidraw. PCSX2 asks for them the same way. */
#ifdef _WIN32
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER, "1");
#else
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
#endif
#if defined(__APPLE__)
    {
        /* SDL's window takes the Vulkan driver xbased does (MoltenVK in the
         * app); fullscreen without a Space of its own */
        const char *vk = nc_vk_library_path();
        if (vk) {
            SDL_SetHint(SDL_HINT_VULKAN_LIBRARY, vk);
            nc_log("xbased-app", "Vulkan: %s", vk);
        }
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");
    }
#elif !defined(_WIN32) && !defined(__ANDROID__)
    /* PulseAudio's API first: PipeWire desktops serve it too, and where
     * PipeWire's own is missing (WSLg) SDL waits half a minute on it */
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "pulseaudio,pipewire,alsa");
#endif
#ifdef __ANDROID__
    /* Android's back a key of the app's (the dashboard's Back, the game's
     * menu), not the activity's end (the screen's orientation: the
     * activity's, XbasedActivity.setOrientationBis) */
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    /* a mouse (DeX, a Chromebook) only a mouse: SDL makes fingers of it too
     * on phones, and each click counted twice */
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
#endif
#if defined(_WIN32) && !defined(XBASED_UWP)
    const SDL_InitFlags sdl = SDL_INIT_VIDEO;   /* the gamepads once the window is up (window_up) */
#else
    const SDL_InitFlags sdl = SDL_INIT_VIDEO | SDL_INIT_GAMEPAD;
#endif
    if (!SDL_Init(sdl)) {
        fatal_box("xbased", SDL_GetError());
#if defined(_WIN32) && !defined(XBASED_UWP)
        gpu_early_wait();
#endif
        return 1;
    }
#ifndef _WIN32
    {
        /* a hangup (the terminal xbased was started from, closed) taken as
         * SDL takes SIGTERM: a quit, the windows taken down first
         * (xs_wl_settle), not an end in the middle of things */
        struct sigaction hup;
        if (sigaction(SIGHUP, NULL, &hup) == 0 && hup.sa_handler == SIG_DFL) {
            signal(SIGHUP, on_hangup);
        }
    }
#endif
#ifdef XBASED_UWP
    /* the app's activation comes as an event: SDL activates its CoreWindow
     * (the console's splash screen goes) only as events are taken. Taken
     * here, before anything waits (the dashboard's sound device opening
     * waited for good with the splash screen up). */
    for (int i = 0; i < 20; i++) {
        SDL_PumpEvents();
        SDL_Delay(5);
    }
    static char asked[1024];
    if (!disc && uwp_game_asked(asked, sizeof(asked), true)) {
        disc = asked;
    }
#endif
#if !defined(_WIN32) || defined(XBASED_UWP)
    pad_mappings();
#endif
#ifdef __APPLE__
    og_pad_start();
#endif
    bool app_type = false;
#ifdef XBASED_UWP
    if (uwp_mem_limit() && uwp_mem_limit() < (2048ull << 20)) {
        /* Dev Home's App type (1 GB): no game, only the dashboard's notice
         * and its OK, which closes the app (dash.c app_type_check, #734) */
        nc_log("xbased-app", "App type: the dashboard's notice only%s", disc ? ", the game asked for left" : "");
        disc = NULL;
        app_type = true;
    }
#endif
    /* "dash" with no disc: the Xbox dashboard from the hard disk's C: drive,
     * the tray empty (its Xbox Live account pages, its settings) */
    bool xbox_dash = !app_type && opt_flag("dash") && (!disc || !strcmp(disc, "none"));
    if (!xbox_dash && (!disc || !strcmp(disc, "none")) && !app_type && opt_flag("pick")) {
        disc = pick_disc();
        if (!disc) {
            app_exit(0);
        }
    }
    /* the window closed: the game's session over, or xbased's (the
     * window's loop says which), not SDL's quit */
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    nc_win_thread_name("window");
    devices_chosen();
    /* (a game first: its own window's size; the dashboard first: the dashboard's) */
    SDL_Window *win = window_up(xbox_dash || (disc && strcmp(disc, "none")));
    if (!win) {
        app_exit(1);
    }
    nc_vsync_start(g_nw.hwnd);
    nc_auto_init(g_data_dir, save_state, load_state);
    nc_auto_set_dash(quit_to_dash);
#ifdef XBASED_DEVCTL
    nc_devctl_init(g_data_dir, &g_core);   /* (dev builds: win_devctl.h) */
#endif
    for (;;) {
        if (!xbox_dash && (!disc || !strcmp(disc, "none"))) {
            /* the dashboard: the library and settings, on the same window
             * (its full screen xbased.ini's, a game's own left behind) */
            if (g_from_dash) {
                nc_log("xbased-app", "---- back to the dashboard");
            }
            g_from_dash = true;
            cmdline_clear();
            run_args();
            window_fullscreen(win);
            char exe[MAX_PATH];
            GetModuleFileNameA(NULL, exe, sizeof(exe));
            dash_run(win, exe);
            play_pointer_off();     /* (a game opened with the mouse: its pointer stayed till it moved) */
            if (nc_hle_gpu_lost_why()) {
                gpu_lost_exit();
            }
            const char *extra = NULL;
            if (!dash_go(&disc, &extra)) {
                break;      /* xbased's Exit */
            }
            nc_log("xbased-app", "---- the game, from the dashboard");
            /* its options: one a line (the dashboard's choice: a state to
             * load, the Xbox dashboard; another xbased's start, win_session.h) */
            for (const char *o = extra; o && *o;) {
                const char *nl = strchr(o, '\n');
                char one[MAX_PATH * 2 + 16];
                const size_t len = nl ? (size_t)(nl - o) : strlen(o);
                snprintf(one, sizeof(one), "%.*s", (int)(len < sizeof(one) ? len : sizeof(one) - 1), o);
                cmdline_add(one);
                o = nl ? nl + 1 : NULL;
            }
            xbox_dash = opt_cmdline("dash") && (!disc || !strcmp(disc, "none"));
        }
        g_session_paused_ms = 0;
        int next = game_session(win, xbox_dash, disc);
#ifdef XBASED_UWP
        if (uwp_returns()) {
            next = NEXT_CLOSE;
        }
#endif
        /* its time played (the dashboard's game), the dashboard's settings
         * written if xbased closes now */
        dash_game_over(g_session_paused_ms, next == NEXT_CLOSE);
        if (next == NEXT_CLOSE) {
            break;
        }
        if (nc_hle_gpu_lost_why()) {
            gpu_lost_exit();    /* (the game's box said why) */
        }
        hle_disp_blank();   /* (the game's last picture off the screen, the dashboard over black) */
        disc = NULL;
        xbox_dash = false;
    }
    app_exit(0);
}
