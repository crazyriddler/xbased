/*
 * xbased native core, app front end — presenting the HLE GPU's front image.
 *
 * Once per display refresh the window's thread hands its window to the HLE
 * GPU's presenter (hw/xbox/hle/vk/swapchain.h), which draws the
 * front frame into it through a Vulkan swapchain: here, the frame's place in
 * the window (letterboxed to the chosen shape) and the anti-aliasing chosen
 * (nc_present_set_fxaa, nc_present_set_upscale).
 */
#include "native/app/app.h"
#include "native/dev/dev.h"
#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/swapchain.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "native/core/devenv.h"
#include "native/core/props.h"
#include "hw/xbox/hle/prop.h"
#include <time.h>

static int g_aspect = NC_ASPECT_AUTO;
static bool g_widescreen;
static bool g_ws_patch;     /* a widescreen patch on: auto's SD frames 16:9 (#532) */
static int g_overscan;          /* percent: > 0 the edges cut off, < 0 a border */
static int g_crop_l, g_crop_r, g_crop_t, g_crop_b;  /* console pixels off each edge */
static bool g_fxaa;
static int g_upscale = NC_UPSCALE_BILINEAR;
static int g_down;              /* downsampling: the console's resolution times it (0 off) */
static bool g_shown;

/* Frame rate from the HLE GPU's presented frames. */
static uint64_t g_win_presented, g_win_start_ns, g_last_present_ns, g_seen_presented;
static float g_fps, g_avg_ms, g_last_ms;

/* debug.xbased.present, for comparisons on the device (read every 64
 * refreshes): "fxaa" / "nofxaa", "fsr" / "bilinear" (the upscaling),
 * "noaverage" (a larger frame sampled bilinearly); otherwise the settings. */
static struct {
    int fxaa, upscale;      /* -1: the setting's */
    bool average;
} g_dbg = {-1, -1, true};

int nc_upscale_from_name(const char *v)
{
    return v && (!strcmp(v, "fsr") || !strcmp(v, "sgsr")) ? NC_UPSCALE_FSR
           : v && !strcmp(v, "nearest")                     ? NC_UPSCALE_NEAREST
           : v && !strcmp(v, "integer")                     ? NC_UPSCALE_INTEGER
                                                            : NC_UPSCALE_BILINEAR;
}

static pthread_t g_prep;
static bool g_prep_on;

static void *prep_thread(void *arg)
{
    hle_present_prepare(arg);
    return NULL;
}

void nc_present_prepare_start(HleWindow *win)
{
    g_prep_on = pthread_create(&g_prep, NULL, prep_thread, win) == 0;
}

void nc_present_prepare_wait(void)
{
    if (g_prep_on) {
        pthread_join(g_prep, NULL);
        g_prep_on = false;
    }
}

bool nc_present_init(void)
{
    hle_disp_gamma_by_consumer(true); /* before the core starts: frames come without it */
    nc_log("xbased-app", "present: Vulkan; FXAA %s, upscaling %s", g_fxaa ? "on" : "off",
           g_upscale == NC_UPSCALE_FSR ? "FSR" : g_upscale == NC_UPSCALE_NEAREST ? "nearest" :
           g_upscale == NC_UPSCALE_INTEGER ? "integer" : "bilinear");
    return true;
}

void nc_present_set_fxaa(bool on)
{
    g_fxaa = on;
}

void nc_present_set_upscale(int mode)
{
    g_upscale = mode;
}

void nc_present_set_down(int k)
{
    g_down = k == 1 || k == 2 || k == 4 ? k : 0;
}

void nc_present_set_aspect(int mode)
{
    g_aspect = mode;
}

void nc_present_set_widescreen(bool on)
{
    g_widescreen = on;
}

void nc_present_set_widescreen_patch(bool on)
{
    g_ws_patch = on;
}

static int crop_side(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

void nc_present_set_crop(int l, int r, int t, int b)
{
    g_crop_l = crop_side(l, 96);
    g_crop_r = crop_side(r, 96);
    g_crop_t = crop_side(t, 72);
    g_crop_b = crop_side(b, 72);
}

/* the console's pixels left after the crop, across and down */
static float crop_w(void)
{
    return 640.0f - (float)(g_crop_l + g_crop_r);
}

static float crop_h(void)
{
    return 480.0f - (float)(g_crop_t + g_crop_b);
}

/* How much overscan and the crop grow the frame, each axis: what's past
 * the frame's place is cut off (hle_present_set_clip) */
static void growth(float *kx, float *ky)
{
    const float k = g_overscan > 0 ? 100.0f / (100.0f - (float)g_overscan) : 1.0f + (float)g_overscan / 100.0f;
    *kx = k * 640.0f / crop_w();
    *ky = k * 480.0f / crop_h();
}

void nc_present_set_overscan(int pct)
{
    g_overscan = pct < -20 ? -20 : pct > 20 ? 20 : pct;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void count_frames(void)
{
    const uint64_t now = now_ns();
    const uint64_t presented = hle_disp_stats().presented;
    nc_osd_tick(presented);
    if (!g_win_start_ns) {
        g_win_start_ns = now;
        g_win_presented = g_seen_presented = presented;
        return;
    }
    if (presented > g_seen_presented) {
        if (g_last_present_ns) {
            g_last_ms = (float)(now - g_last_present_ns) / 1e6f / (float)(presented - g_seen_presented);
        }
        g_last_present_ns = now;
        g_seen_presented = presented;
    }
    /* Frames over the time between the first and the last of them seen, a
     * second or more apart: counted in fixed half seconds, a frame more or
     * less in one read as 58 or 62 at a steady 60. */
    if (g_last_present_ns > g_win_start_ns && g_last_present_ns - g_win_start_ns >= 1000000000ull) {
        const uint64_t n = presented - g_win_presented;
        const float ms = (float)(g_last_present_ns - g_win_start_ns) / 1e6f;
        g_fps = (float)n * 1000.0f / ms;
        g_avg_ms = n ? ms / (float)n : 0.0f;
        g_win_start_ns = g_last_present_ns;
        g_win_presented = presented;
    } else if (now - g_win_start_ns >= 2000000000ull) {
        g_fps = 0.0f;                       /* nothing shown for a while */
        g_avg_ms = 0.0f;
        g_win_start_ns = now;
        g_win_presented = presented;
    }
}

void nc_present_stats(float *fps, float *avg_ms, float *last_ms)
{
    *fps = g_fps;
    *avg_ms = g_avg_ms;
    *last_ms = g_last_ms;
}

bool nc_present_shown(void)
{
    return __atomic_load_n(&g_shown, __ATOMIC_RELAXED);
}

static void debug_poll(void)
{
    static unsigned n;
    if (n++ % 64) {
        return;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.present", v);
    g_dbg.fxaa = strstr(v, "nofxaa") ? 0 : strstr(v, "fxaa") ? 1 : -1;
    g_dbg.upscale = strstr(v, "fsr")        ? NC_UPSCALE_FSR
                    : strstr(v, "integer")  ? NC_UPSCALE_INTEGER
                    : strstr(v, "nearest")  ? NC_UPSCALE_NEAREST
                    : strstr(v, "bilinear") ? NC_UPSCALE_BILINEAR
                                            : -1;
    g_dbg.average = !strstr(v, "noaverage");
}

/* The frame's half size in the window (clip space): letterboxed to the
 * chosen shape: auto (a TV's for standard definition, HD frames their
 * own), 4:3, 16:9, or the window's (stretched). */
static void place(uint32_t fw, uint32_t fh, uint32_t ww, uint32_t wh, float *sx, float *sy)
{
    const float wa = (float)ww / (float)wh;
    float fa = (float)fw / (float)fh;
    switch (g_aspect) {
    case NC_ASPECT_4_3:
        fa = 4.0f / 3.0f;
        break;
    case NC_ASPECT_16_9:
        fa = 16.0f / 9.0f;
        break;
    case NC_ASPECT_STRETCH:
        fa = wa;
        break;
    default:
        /* A standard-definition frame (640x480, 720x480, 640x576, 720x576:
         * under 16:10) is the TV's whole 4:3 picture, whatever its pixel
         * count (the XDK's video modes: all four are native resolutions of
         * one picture; 720x480 at its own 3:2 was 12 % too wide, PAL's
         * 576 lines 6 to 17 % too narrow), or anamorphic 16:9: 16:9 only
         * for a title that draws it, 4:3 for one that doesn't, whatever
         * the console's setting. The title's own D3DPRESENTFLAG_WIDESCREEN
         * (native/kernel/ex.c nc_kernel_av_title_scan: the one choice that
         * holds at 480p, whose AV mode is the same for both shapes); else,
         * on a standard-definition output, the AV mode's WSS flag (bit 28,
         * which D3D sets from it); else the console's setting. A frame
         * fills its shape, but for the 10x11 pixel modes (below). A
         * widescreen patch's picture is 16:9 whatever the title says: Bloody
         * Roar Extreme's and Rayman 3's still tell D3D 4:3, and their 16:9
         * came out squeezed into a 4:3 box (#532). */
        if (fa < 1.6f) {
            const uint32_t t = nc_dev_nv2a_av_title(), m = nc_dev_nv2a_av_mode();
            const bool wide = g_ws_patch ? true
                              : t        ? t == 2
                              : m && !(m & 0x80000000u) ? (m & 0x10000000u) != 0
                                                        : g_widescreen;
            fa = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
        }
        break;
    }
    /* The 10x11 pixel modes (D3DPRESENTFLAG_10X11PIXELASPECTRATIO, the AV
     * mode's registers 0x0F-0x12, 640 pixels wide only): a TV shows their
     * pixels taller and thinner, the picture 10/11 of its shape's width with
     * black at each side, and their titles draw for that (the XDK: a
     * projection of 4:3.3). Filling the shape made them 10 % too wide:
     * Grand Theft Auto San Andreas's round map an ellipse (#754). Not when
     * the picture is stretched, or set to 16:9 whatever the title draws. */
    if (g_aspect != NC_ASPECT_STRETCH && g_aspect != NC_ASPECT_16_9) {
        const uint32_t m = nc_dev_nv2a_av_mode(), reg = (m >> 16) & 0xFFu;
        if (m && reg >= 0x0F && reg <= 0x12) {
            fa *= 10.0f / 11.0f;
        }
    }
    /* the crop cuts the frame, it doesn't stretch it: the place takes the
     * shape of what is left (Metal Gear Solid 2's 640 x 448 picture inside
     * its 480 lines, 16 cut off the top and the bottom: 1.43, not 4:3 with
     * the picture stretched 7 % taller), and the frame, grown each way by
     * what is cut off that way (growth), keeps its own */
    if (g_aspect != NC_ASPECT_STRETCH) {
        fa *= crop_w() / 640.0f * 480.0f / crop_h();
    }
    *sx = *sy = 1.0f;
    if (wa > fa) {
        *sx = fa / wa;
    } else {
        *sy = wa / fa;
    }
    /* overscan as a TV's: that much of the frame hidden past its place's
     * edges (the frame grown: 10% hidden, 90% shown), or underscan, that
     * much border; the same shape */
    float kx, ky;
    growth(&kx, &ky);
    *sx *= kx;
    *sy *= ky;
}

/* A change of the shape chosen (Settings, the in-game menu's over the
 * picture) eases the frame into its new place over a fifth of a second
 * instead of jumping; the frame's own changes (a game's mode) don't. */
static float g_cur_sx = -1.0f, g_cur_sy, g_from_sx, g_from_sy;
static uint64_t g_tween_t0;
static uint64_t g_shape = ~0ull;

/* the four crops in one number, 8 bits each */
static uint64_t crops(void)
{
    return (uint64_t)(uint32_t)g_crop_l | (uint64_t)(uint32_t)g_crop_r << 8 | (uint64_t)(uint32_t)g_crop_t << 16 |
           (uint64_t)(uint32_t)g_crop_b << 24;
}

static void tween(float *sx, float *sy)
{
    const uint64_t shape = (uint64_t)(uint32_t)g_aspect | (uint64_t)g_widescreen << 4 |
                           (uint64_t)(uint32_t)(g_overscan + 64) << 8 | crops() << 16;
    const uint64_t now = now_ns();
    if (g_cur_sx < 0.0f) {
        g_shape = shape;
    } else if (shape != g_shape) {
        g_shape = shape;
        g_from_sx = g_cur_sx;
        g_from_sy = g_cur_sy;
        g_tween_t0 = now;
    }
    if (g_tween_t0) {
        const float k = (float)(now - g_tween_t0) / 220e6f;
        if (k >= 1.0f) {
            g_tween_t0 = 0;
        } else {
            const float e = 1.0f - (1.0f - k) * (1.0f - k) * (1.0f - k);
            *sx = g_from_sx + (*sx - g_from_sx) * e;
            *sy = g_from_sy + (*sy - g_from_sy) * e;
        }
    }
    g_cur_sx = *sx;
    g_cur_sy = *sy;
}

static uint64_t g_presented_ns;     /* the last picture's present */
static uint64_t g_fresh_ns;         /* the last one with a new frame of the game's */
static bool g_run_over;             /* the game's run ended (nc_present_run_end): no frame of its to come */
#ifdef XBASED_UWP
static uint32_t g_fronts;           /* the game's frames seen (nc_vsync_presented) */
#endif

/* With nothing new to show, the refresh goes by: the panel keeps the image,
 * and the loop waits for the next vsync, as acquiring an image paced it. */
static void wait_next_vsync(void)
{
    const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(now);
    uint64_t until = next ? next + 500000ull : now + 4000000ull;
    /* (or till the subframes start again: hle_present_subframes_at) */
    const int64_t sub = hle_present_subframes_at();
    if (sub > 0 && (uint64_t)sub < until) {
        until = (uint64_t)sub > now ? (uint64_t)sub : now;
    }
    const struct timespec ts = {(time_t)(until / 1000000000ull), (long)(until % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/* ---- pictures faster than the display ----
 * With V-Sync a present waits for its refresh once a few are queued, on some
 * drivers (NVIDIA's) with the queue the game's draws go by: a game over the
 * display's rate, its own lifted or fast forward's, went no faster than it.
 * One a refresh then goes out, the newest picture there is, and the others
 * are never sent. By the clock, up to half a refresh early: a game at the
 * display's rate, give or take, sends them all. */
static uint64_t g_turn_ns;          /* the next one's turn */

static uint64_t display_refresh(void)
{
#ifdef XBASED_UWP
    return nc_dev_nv2a_display_period();
#else
    return nc_dev_nv2a_mode_period();
#endif
}

static void turn_taken(uint64_t now)
{
    const uint64_t pd = display_refresh(), next = g_turn_ns + pd, least = now + pd / 2;
    g_turn_ns = !pd || !hle_present_vsynced() ? 0 : next > least ? next : least;
}

/* Waits for it (true: it did) */
static bool turn_wait(void)
{
    if (g_turn_ns <= now_ns()) {
        return false;
    }
    const struct timespec ts = {(time_t)(g_turn_ns / 1000000000ull), (long)(g_turn_ns % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    return true;
}

#if !defined(__ANDROID__) && !defined(__APPLE__)
#define FILL_REFRESHES 1
/* ---- a picture for each refresh ----
 * With V-Sync, each vblank's picture goes out as many times as the display
 * refreshes in one: twice at 120 Hz beside 60, four times at 240, twice at
 * 120 beside 50. One rule for every display. One with a fixed rate shows the
 * same as with one present, and a variable one (G-Sync, FreeSync) is never
 * left without a picture: given one every 16.7 or 33 ms it repeats the last
 * by itself, when the driver sees fit, and a new one coming meanwhile waits
 * for that to end. Dead or Alive 2 Ultimate on a Radeon 890M, 120 Hz: one
 * picture in three repeated so, 57 % of them on more than 4 ms off their
 * beat; Black, at 30, torn there with V-Sync off.
 *
 * Where the refreshes are a whole number (60 and 30 beside 120) the vblank
 * keeps to them (nv2a.c display_grid), its picture out a lead before the vsync
 * it is for, and they go out together, behind the picture on the GPU. Where
 * they aren't (50 beside 120, 60 beside 144) no vsync evens them out: the
 * pictures go to the display at one instant after their vblank, that of the
 * slowest, and the rest evenly over the frame (fill_at). Together there, the
 * second was over long before the next picture, and the driver repeated it by
 * itself 12.5 ms on: one picture in three of Serious Sam at 50, on that
 * Radeon, went on 8 to 12 ms late. A vblank without a new one (a game at 30)
 * sends the last again, when one would be ready at the latest.
 *
 * The driver says when each went on (hle_present_on: a thread waits for them,
 * never this one, or the wait for a picture held the next one back), and
 * three things come from it:
 * - the display's vsyncs (fill_vsync), the compositor's too far from them
 *   (nv2a.c);
 * - the lead: from the vblank to the picture's flip, from its pass's start to
 *   the GPU done with it, the slowest of late (fill_slowest), and the room
 *   the driver takes to put it on, which grows when one ready in time went on
 *   a refresh late (at 3x an RTX 4080, near idle, took 5.5 ms from a present
 *   to the display, 2.5 at 8x). From the flip, not from when this got to it:
 *   what kept this busy once counted for good;
 * - the pictures on their way. As many go out as the display shows, so one
 *   late leaves every later one late: the driver's queue, 4 or 5 long, stayed
 *   as full as a hitch had left it (35 ms from the flip to the display, not
 *   6). After a late one the next go out for a refresh less, till one is on
 *   time.
 *
 * The Xbox shows the newest picture at each of its compositor's refreshes, 60
 * a second (vk/swapchain.c MAILBOX), and tells nothing of them: none queues,
 * the vblank keeps to those refreshes by vsync.c, and only the rule is left,
 * one a vblank. Its output is a variable one all the same where the TV is:
 * Far Cry Instincts at 30 went on unevenly at 120 Hz where Rayman 3 at 60 did
 * not, and its vsyncs moved half a refresh now and then (25.1 ms). */
#ifdef XBASED_UWP
#define FILL_TOLD 0
#define FILL_NEAR 25                /* (nv2a.c LOCK_PART) */
#define FILL_AFTER 3000000ull       /* its two images: a picture right behind a repeat waits a refresh for its own */
#else
#define FILL_TOLD 1
#define FILL_NEAR 100
#define FILL_AFTER 300000ull
#endif
#define LEAD_WATCH   64
#define LEAD_LEAST   3000000ull
#define LEAD_SHORT   1000000ull     /* of a vblank and the slowest picture: the longest */
#define LEAD_DOWN    50000ull       /* a picture */
#define LEAD_SPARE   500000ull
#define ROOM_FIRST   3000000ull
#define ROOM_STEP    1000000ull
#define ROOM_SPARE   500000ull
#define SLOW_RUN     8
#define AHEAD_SPARE  500000ull
#define DRAG_MOST    250000.0
#define DRAG_LOOK    2000000.0      /* the most one of them counts */
#define VSYNC_MOVED  1500000.0
#define REPEAT_AFTER 1500000ull
/* The slowest of the last SLOW_PARTS times LEAD_WATCH, but for a hitch: one
 * SLOW_ODD over the rest of its LEAD_WATCH, or over all of the last SLOW_NEAR
 * (a load's, a menu's) */
#define SLOW_PARTS   16
#define SLOW_NEAR    3
#define SLOW_ODD     3000000ull
typedef struct FillSlow {
    uint64_t past[SLOW_PARTS], most, next;
    unsigned n;
} FillSlow;
static struct {
    uint64_t vblank;                /* the one sent for, */
    unsigned sent, left;            /* the refreshes seen to for it, and the presents to go now */
    unsigned late;                  /* the refreshes the next one would be late */
    uint64_t picture, id, from;     /* the new one watched, its present, its vblank, */
    uint64_t went, done;            /* when it went to the GPU, and this ended it (0: not yet) */
    bool watch, full;               /* it is the next one; it waited for its image */
    uint64_t newest;                /* the vblank of the last new one */
    unsigned due, less;             /* the refreshes it was sent late by, and those it went without */
    FillSlow came, took;            /* from the vblanks to their pictures, from those to the GPU's end */
    uint64_t lead, room;
    bool down;                      /* the lead on its way down */
    uint32_t skipped;               /* the frame not sent at all (hle_disp_fronts), */
    bool skipping;                  /* ... with none on time since */
    unsigned chain;                 /* the swapchain all this is of, */
    bool slow;                      /* ... whose pictures take a vblank and more */
    unsigned miss, since;           /* pictures late though ready, and those since the last */
    unsigned run;                   /* pictures late in a row */
    double vsync, period;           /* the display's: one, and from it to the next */
    unsigned seen, odd;
    double off;                     /* the last picture from them */
    double drag;                    /* how long after the lead the pictures go on, summed, */
    unsigned over, held;            /* those DRAG_MOST after, and all since fill_drag_reset */
} g_fill;

static uint64_t fill_slow_part(const FillSlow *f)
{
    return f->n == 1 || f->most <= f->next + SLOW_ODD ? f->most : f->next;
}

static void fill_slow_add(FillSlow *f, uint64_t t)
{
    if (f->n % LEAD_WATCH == 0) {
        f->most = f->next = 0;
    }
    f->next = t > f->most ? f->most : t > f->next ? t : f->next;
    f->most = t > f->most ? t : f->most;
    f->n++;
    f->past[(f->n - 1) / LEAD_WATCH % SLOW_PARTS] = fill_slow_part(f);
}

static uint64_t fill_slowest(const FillSlow *f)
{
    const unsigned last = f->n ? (f->n - 1) / LEAD_WATCH : 0;
    uint64_t near = 0, a = 0;
    for (unsigned i = 0; i < SLOW_PARTS; i++) {
        const uint64_t t = f->past[(last + SLOW_PARTS - i) % SLOW_PARTS];
        near = i < SLOW_NEAR && t > near ? t : near;
        a = t > a && t <= near + SLOW_ODD ? t : a;
    }
    return a;
}

/* The presents a vblank (0: as the pictures come) */
static unsigned fill_refreshes(uint64_t now)
{
    if (g_fill.chain != hle_present_chain()) {
        memset(&g_fill, 0, sizeof(g_fill));     /* another window size, screen or mode */
        g_fill.chain = hle_present_chain();
    }
    const uint64_t vb = nc_dev_nv2a_last_vblank(), pd = display_refresh();
    const uint64_t frame = nc_dev_nv2a_vblank_period();
    const unsigned m = pd ? (unsigned)((frame + frame / FILL_NEAR) / pd) : 0;
    if (!m || !vb || nc_dev_nv2a_uncapped() || g_run_over || now > vb + 3 * frame || !hle_present_vsynced() || g_fill.slow ||
        (FILL_TOLD && g_presented_ns && !hle_present_id())) {
        return 0;
    }
    return m < 8 ? m : 8;
}

/* How long after a vblank its repeats go out: with the slowest pictures, so
 * one on its way still comes first */
static uint64_t fill_after(void)
{
    const uint64_t t = fill_slowest(&g_fill.came) + FILL_AFTER;
    return t > REPEAT_AFTER ? t : REPEAT_AFTER;
}

/* Whether the refreshes are no whole number in a frame: each present goes to
 * the display at an instant of its own (fill_at) */
static bool fill_spread(unsigned m)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period();
    return display_refresh() * m + frame / FILL_NEAR < frame;
}

/* ... that of the present n of a vblank: as long after it as the slowest
 * picture is ready, then evenly over the frame */
static uint64_t fill_at(uint64_t vb, unsigned n, unsigned m)
{
    const uint64_t first = fill_after();
    return vb + (g_fill.lead > first ? g_fill.lead : first) + nc_dev_nv2a_vblank_period() * n / m;
}

/* When the next one without a new picture goes out: this vblank's or, all
 * sent, the next one's, which no new picture may tell of (30 fps: every other
 * vblank). Those with an instant of their own, one by one, for the GPU to be
 * done with it by then. */
static uint64_t fill_next(unsigned m)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period(), vb = g_fill.vblank + (g_fill.sent < m ? 0 : frame);
    uint64_t t = vb + fill_after();
    if (fill_spread(m)) {
        const uint64_t took = fill_slowest(&g_fill.took) + AHEAD_SPARE, most = frame / m / 2;
        const uint64_t at = fill_at(vb, g_fill.sent < m ? g_fill.sent : 0, m) - (took < most ? took : most);
        t = at > t ? at : t;
    }
    return t;
}

/* What goes out now: whether a present does. fresh: a new picture came
 * (frame, hle_disp_fronts). */
static bool fill_due(unsigned m, uint64_t now, bool fresh, uint32_t frame)
{
    const uint64_t period = nc_dev_nv2a_vblank_period();
    uint64_t vb = nc_dev_nv2a_last_vblank();
    const bool spread = fill_spread(m);
    const uint64_t came = now - (uint64_t)hle_disp_front_age();    /* (this may have been busy with the last one) */
    fresh = fresh && frame != g_fill.skipped;
    if (fresh && came + period < vb + fill_slowest(&g_fill.came) + SLOW_ODD && g_fill.newest + period / 2 < vb - period) {
        vb -= period;               /* (the one before's, which had none: pictures that come as a vblank does) */
    }
    if (vb != g_fill.vblank && (fresh || (g_fill.sent >= m && !g_fill.left) || !g_fill.vblank)) {
        g_fill.vblank = vb;         /* (what the last one still had to go is late: not sent) */
        g_fill.sent = g_fill.left = 0;
    }
    if (fresh) {
        fill_slow_add(&g_fill.came, came > vb ? came - vb : 0);
        g_fill.newest = vb;
        g_fill.watch = !g_fill.picture;     /* (one at a time) */
    }
    if (!fresh && !g_fill.left && now < fill_next(m)) {
        return false;
    }
    if (spread) {
        /* the picture and its repeats go to the GPU together, before the
         * game's next frame; the display has refreshes to spare, and none is
         * left out after a late one */
        const unsigned n = g_fill.sent < m ? g_fill.sent : m - 1;
        if (fresh || !g_fill.left) {
            g_fill.left = fresh ? m - n : 1;
        }
        if (fresh && g_fill.watch) {
            g_fill.from = vb;
            g_fill.due = g_fill.less = 0;
            g_fill.full = hle_present_waits();
        }
        g_fill.late = 0;
        g_fill.sent = n + 1;
        hle_present_at(fill_at(g_fill.vblank, n, m));
        return true;
    }
    if (!fresh && g_fill.left) {
        return true;
    }
    /* m refreshes for this vblank, less those before it still to be shown:
     * the last ones' and, for a picture after its vblank's repeats, those */
    const unsigned late = FILL_TOLD ? g_fill.late + (fresh ? g_fill.sent : 0) : 0;
    unsigned most = fresh ? m - 1 : m;
    if (fresh && m == 1 && late) {
        /* one a refresh (60 at 60 Hz): a whole picture less, right behind the
         * hitch that left them late */
        most = 1;
        g_fill.skipped = frame;
        g_fill.skipping = true;
    }
    const unsigned less = late < most ? late : most;
    g_fill.late = late - less;
    g_fill.left = m - less;
    g_fill.sent = m;
    if (fresh && g_fill.watch) {
        g_fill.from = vb;
        g_fill.due = late;
        g_fill.less = less;
        g_fill.full = late || hle_present_waits();
    }
    return g_fill.left != 0;
}

/* A repeat waited for its image, the queue full, and a new picture came
 * meanwhile (frame): that one goes in its place. Taken for a repeat, a start
 * with the queue full stayed so for seconds, no picture seen. */
static void fill_turned(unsigned m, uint32_t frame)
{
    g_fill.sent -= fill_spread(m) ? 1 : g_fill.left;
    g_fill.left = 0;
    if (!fill_due(m, now_ns(), true, frame)) {
        g_fill.left = 1;
    }
}

/* One of the m went out */
static void fill_sent(bool fresh)
{
    g_fill.left--;
    if (fresh && g_fill.watch) {
        g_fill.watch = false;
        g_fill.picture = hle_present_last();
        g_fill.went = hle_present_sent();
        g_fill.done = 0;
        g_fill.id = hle_present_id();
    }
}

/* From here on, how long after the lead the pictures go on */
static void fill_drag_reset(void)
{
    g_fill.drag = 0;
    g_fill.over = g_fill.held = 0;
}

static uint64_t fill_room_most(void)
{
    return nc_dev_nv2a_vblank_period() / 4 * 3;
}

/* A picture went on at: the display's vsyncs from it */
static void fill_vsync(uint64_t at)
{
    const double mode = (double)display_refresh(), t = (double)at;
    if (!g_fill.seen || fabs(g_fill.period - mode) > mode / 50 || t < g_fill.vsync) {
        g_fill.vsync = t;
        g_fill.period = mode;
        g_fill.seen = 1;
        g_fill.odd = 0;
        g_fill.off = 0;
        return;
    }
    const double n = round((t - g_fill.vsync) / g_fill.period), on = g_fill.vsync + n * g_fill.period, e = t - on;
    if (fabs(e) > g_fill.period / 4) {
        g_fill.seen = ++g_fill.odd < 4 ? g_fill.seen : 0;      /* they moved: from the next on */
        return;
    }
    if (fabs(e - g_fill.off) > VSYNC_MOVED) {
        g_fill.seen = g_fill.seen > 16 ? 16 : g_fill.seen;     /* (a hitch: quick on them again) */
        fill_drag_reset();
    }
    g_fill.off = e;
    const double a = g_fill.seen < 32 ? 0.25 : 1.0 / 16;
    g_fill.odd = 0;
    g_fill.vsync = on + e * a;
    if (n >= 1) {
        /* (a mode's own is near what it says: a panel that waits for its
         * pictures would look slower than it is) */
        g_fill.period = fmax(fmin(g_fill.period + e / n * a * a / 2, mode + mode / 250), mode - mode / 250);
    }
    g_fill.seen++;
}

/* Whether a picture ready in time, none before it in its way, went on a
 * refresh late: twice near each other (or right after one left out), and the
 * driver takes more room than thought */
static void fill_missed(bool missed)
{
    const uint64_t base = fill_slowest(&g_fill.came) + fill_slowest(&g_fill.took), most = fill_room_most();
    if (!missed) {
        if (g_fill.miss && ++g_fill.since > LEAD_WATCH) {
            g_fill.miss = 0;
        }
        return;
    }
    g_fill.since = 0;
    if (++g_fill.miss < 2 && !g_fill.skipping) {
        return;
    }
    if (g_fill.miss == 2 && g_fill.down && g_fill.lead > base + g_fill.room) {
        /* on the lead's way down: what it was just before does */
        g_fill.room = g_fill.lead - base + ROOM_SPARE < most ? g_fill.lead - base + ROOM_SPARE : most - ROOM_STEP;
        g_fill.down = false;
    } else if (g_fill.room + ROOM_STEP <= most) {
        g_fill.room += ROOM_STEP;
    } else if (g_fill.run >= SLOW_RUN) {
        /* a compositor's window, a refresh behind and more: as the pictures
         * come from now on (nc_present_frame) */
        g_fill.slow = true;
        nc_log("xbased-app", "present: the display takes a vblank and more to show a picture: one present each");
    }
    g_fill.miss = 0;
}

/* The new picture was so many refreshes late: the next one, less those this
 * one went without */
static void fill_was_late(unsigned late)
{
    g_fill.run = late ? g_fill.run + 1 : 0;
    if (late) {
        fill_drag_reset();                   /* (what follows a hitch tells nothing of the lead) */
    } else {
        g_fill.skipping = false;
    }
    late = late > g_fill.less ? late - g_fill.less : 0;
    g_fill.late = late < 8 ? late : 8;
}

/* The new picture went on at: how late, and what comes of it */
static void fill_judge(uint64_t at)
{
    const double due = (double)(g_fill.done + g_fill.room);
    unsigned late = 0;
    if (nc_dev_nv2a_vblank_locked()) {
        const double to = (double)(g_fill.from + g_fill.lead);
        /* a variable refresh rate display waits for a picture not there in
         * time, a little later each: its vsyncs move, and the vblank after
         * them, the lead never reached */
        const double x = (double)at - to;
        /* (every picture so for a second: the vblank and the vsyncs take
         * some to find each other again after a hitch) */
        g_fill.drag += fmax(fmin(x, DRAG_LOOK), -DRAG_LOOK);
        g_fill.over += x > DRAG_MOST;
        if (++g_fill.held >= LEAD_WATCH) {
            if (g_fill.over >= LEAD_WATCH - 2 && g_fill.room < fill_room_most()) {
                g_fill.room += (uint64_t)(g_fill.drag / LEAD_WATCH) + ROOM_SPARE;
            }
            fill_drag_reset();
        }
        const double on = g_fill.vsync + round((to - g_fill.vsync) / g_fill.period) * g_fill.period;
        if (g_fill.seen < 8 || fabs(to - on) > g_fill.period / 8) {
            return;                         /* (the vblank still on its way to them) */
        }
        const double r = round(((double)at - on) / g_fill.period);
        late = r > 0 ? (unsigned)r : 0;
        fill_missed(late > g_fill.due && due < on);
    } else if ((double)at > due) {
        late = (unsigned)(((double)at - due) / g_fill.period);
    }
    fill_was_late(late);
}

/* The lead for the slowest of them: up at once, down LEAD_DOWN a picture
 * once it is well over */
static void fill_lead(bool spread, uint64_t most)
{
    uint64_t want = fill_slowest(&g_fill.came) + fill_slowest(&g_fill.took) + (spread ? LEAD_SPARE : g_fill.room);
    want = want < LEAD_LEAST ? LEAD_LEAST : want > most ? most : want;
    g_fill.lead = g_fill.lead > most ? most : g_fill.lead;
    if (want >= g_fill.lead) {
        if (want > g_fill.lead + 100000) {
            fill_drag_reset();
        }
        g_fill.lead = want;
        g_fill.down = false;
    } else if ((g_fill.down || g_fill.lead - want > LEAD_SPARE) && !g_fill.miss) {
        g_fill.lead -= g_fill.lead - want < LEAD_DOWN ? g_fill.lead - want : LEAD_DOWN;
        g_fill.down = g_fill.lead > want;
        fill_drag_reset();
    }
}

/* All sent: the new picture seen off the GPU, then on the display once the
 * driver has told of it (but for those with an instant of their own) */
static void fill_learn(unsigned m)
{
    const bool spread = fill_spread(m);
    const uint64_t most = fill_slowest(&g_fill.came) + nc_dev_nv2a_vblank_period() - LEAD_SHORT;
    g_fill.room = g_fill.room ? g_fill.room : ROOM_FIRST;
    if (!g_fill.done) {
        /* waited for till the next one may come, a frame after this one, or
         * another is to go to the display */
        const uint64_t last = g_fill.from + most + LEAD_SHORT / 2, was = now_ns(), held = hle_present_held_next();
        const uint64_t end = held && held < last ? held : last;
        const bool before = hle_present_done(g_fill.picture, 0);
        if (!before && (was >= end || !hle_present_done(g_fill.picture, end - was))) {
            return;
        }
        g_fill.done = now_ns();
        if (!g_fill.full && (!before || was - g_fill.went < 1000000)) {     /* (done long before this look: not when) */
            fill_slow_add(&g_fill.took, g_fill.done - g_fill.went);
        }
    }
    uint64_t on = 0;
    if (!spread && !hle_present_on(g_fill.id, &on)) {
        return;
    }
    if (on) {
        fill_vsync(on);
        fill_judge(on);
    }
    g_fill.picture = 0;
    fill_lead(spread, most);
    if (!spread && g_fill.seen >= 8) {
        hle_host_display_sync((uint64_t)g_fill.vsync, (uint64_t)g_fill.period, g_fill.lead);
    }
}
#endif

/* Desktop, the vblank not locked to the display (a variable refresh rate
 * display, G-Sync or FreeSync, or a refresh a frame isn't a whole number
 * of): with nothing new to show, the loop waits for the next frame and
 * shows it as it comes, at most until the next vsync (+0.5 ms; 4 ms without
 * one) for the window's events. Waiting for the vsync instead, a frame went
 * out on the panel's first tick after it came: at 60 fps beside a 280 Hz
 * mode 8 to 26 ms apart, and a variable refresh rate display, whose refresh
 * follows each present, swung with the game at a steady 60. Locked (60 Hz,
 * 120 Hz), the presents keep to the vsyncs as before: shown as they came
 * there, they were a little less even (0.8 to 1.1 ms of jitter, 0.7 to
 * 0.95 before). */
static void wait_next_frame(uint32_t seen, unsigned fill)
{
    const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(now);
    const uint64_t until = next ? next + 500000ull : now + 4000000ull;
    /* the subframes starting again before (hle_present_subframes_at): a new
     * frame looked for till then, to the instant */
    int64_t sub = hle_present_subframes_at();
#ifdef FILL_REFRESHES
    if (fill) {
        const uint64_t held = hle_present_held_next(), due = fill_next(fill);
        sub = (int64_t)(held && held < due ? held : due);
    }
#else
    (void)fill;
#endif
    if (sub > 0 && (uint64_t)sub < until) {
        if ((uint64_t)sub > now + 1000000ull && hle_disp_wait_front(seen, (int)(((uint64_t)sub - now) / 1000000ull))) {
            return;
        }
        if ((uint64_t)sub > now_ns()) {
            const struct timespec ts = {(time_t)((uint64_t)sub / 1000000000ull), (long)((uint64_t)sub % 1000000000ull)};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        }
        return;
    }
    const int ms = until > now ? (int)((until - now + 999999ull) / 1000000ull) : 1;
    hle_disp_wait_front(seen, ms);
}

/* debug: XBASED_HLE_EARLY=0, every frame as it's flipped (A/B) */
static bool early_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = nc_devenv("XBASED_HLE_EARLY");
        on = !(e && !strcmp(e, "0"));
    }
    return on;
}

bool nc_present_frame(HleWindow *win)
{
    nc_present_prepare_wait();
#ifdef FILL_REFRESHES
    hle_present_held(now_ns());
#endif
    const uint32_t fronts = hle_disp_fronts();     /* before the look: one coming meanwhile ends the wait */
    count_frames();
    debug_poll();
    const bool fxaa = g_dbg.fxaa < 0 ? g_fxaa : g_dbg.fxaa != 0;
    const int upscale = g_dbg.upscale < 0 ? g_upscale : g_dbg.upscale;
    /* what places and filters the frame, beside it and the window (the
     * crops folded over the AV mode's bits: a change of one is a change of
     * the key, and the shape's tween catches any other) */
    const uint64_t key = ((uint64_t)fxaa | (uint64_t)upscale << 1 | (uint64_t)g_dbg.average << 4 |
                          (uint64_t)g_widescreen << 5 | (uint64_t)(g_down == 4 ? 3 : g_down) << 6 |
                          (uint64_t)(uint32_t)g_aspect << 8 | (uint64_t)(uint32_t)(g_overscan + 64) << 16 |
                          (uint64_t)(nc_dev_nv2a_av_mode() >> 16) << 40 | (uint64_t)nc_dev_nv2a_av_title() << 56) ^
                         crops() << 24;
    /* A display that shows each frame as it comes, and a GPU behind the
     * flips: each one taken as it's written, to queue right behind it
     * (hle_disp_early_after). With the vblank locked to the display a frame
     * has a refresh to be done in, and goes out by the vsyncs. */
    const bool locked = nc_dev_nv2a_vblank_locked();
    bool as_they_come = !locked || nc_dev_nv2a_vblank_timed(), send = false;
    bool fresh = hle_present_front_new();
    bool by_vsync = locked;
    unsigned fill = 0;
#ifdef FILL_REFRESHES
    fill = fill_refreshes(now_ns());
    by_vsync &= !(FILL_TOLD && fill);
    if (fill && g_fill.picture && !g_fill.left) {
        fill_learn(fill);
    }
#ifndef XBASED_UWP
    nc_dev_nv2a_display_filled(fill != 0);
#endif
    hle_present_set_repeats(fill && fill_spread(fill) ? fill + 1 : fill);
    if (fill) {
        as_they_come = true;
        send = fill_due(fill, now_ns(), fresh, fronts);
    }
#endif
    hle_disp_early_after(!by_vsync && early_on() && !hle_present_each_refresh() ? 1000000 : 0);
    hle_present_by_vsync(by_vsync);
    /* Without a new frame of the game's, the overlay's changes (a notice
     * fading in or out, a menu's) go out with its next one while it sends
     * them (one in the last 50 ms), and at most once a refresh when it
     * doesn't. Presented each time the loop came round, each picture the
     * frame filtered and scaled down from its render size again, up to 360
     * a second beside the game's 60, the game's own frames waited behind
     * them on the GPU: Dead or Alive 2 Ultimate at 5x on a GTX 1060 dropped
     * frames as the notice of a screenshot faded (#628). */
    bool again = false;
    if (g_presented_ns && !fresh && !fill && !hle_present_each_refresh()) {
        const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(g_presented_ns);
        again = now < (next ? next : g_presented_ns + 4000000ull) || (!g_run_over && now - g_fresh_ns < 50000000ull);
    }
    if (fill ? !send : again || (!g_tween_t0 && hle_present_unchanged(win, key))) {
        if (as_they_come) {
            wait_next_frame(fronts, fill);
        } else {
            nc_dev_nv2a_display_pickup(now_ns()); /* it looked: the vblank keeps clear of it */
            wait_next_vsync();
        }
        return true;
    }
    if (!fill && (!locked || nc_dev_nv2a_uncapped()) && turn_wait()) {
        return true;
    }
    uint32_t ww = 0, wh = 0, fw = 0, fh = 0;
    if (!hle_present_begin(win, &ww, &wh)) {
        return false;
    }
    if (!as_they_come) {
        nc_dev_nv2a_display_pickup(now_ns()); /* the vblank keeps clear of it */
    }
#ifdef FILL_REFRESHES
    if (fill && !fresh && hle_present_front_new()) {
        fresh = true;
        fill_turned(fill, hle_disp_fronts());
    }
#endif
    float sx = 1.0f, sy = 1.0f;
    if (hle_present_frame(&fw, &fh)) {
        place(fw, fh, ww, wh, &sx, &sy);
        tween(&sx, &sy);
        /* grown (overscan, the crop): what's past the frame's place is cut
         * off there, as a TV's frame does, not shown over the bars beside
         * it (a 4:3 game's edges in a wide window stayed in sight) */
        float kx, ky;
        growth(&kx, &ky);
        hle_present_set_clip(kx > 1.0f ? sx / kx : 1.0f, ky > 1.0f ? sy / ky : 1.0f);
        hle_present_set_growth(kx, ky);
        /* a crop more on one side than the other: the frame moved over by
         * half the difference, so what is left of it fills the place (#756:
         * Tomb Raider's flicker at the bottom alone cut off, the top kept) */
        hle_present_set_shift((float)(g_crop_l - g_crop_r) / 640.0f, (float)(g_crop_t - g_crop_b) / 480.0f);
        /* (the run before's last picture isn't this one's first: a state's load
         * faded into it, drawn in a shape this run hadn't told yet, #860) */
        if (!hle_present_frame_kept()) {
            __atomic_store_n(&g_shown, true, __ATOMIC_RELAXED);
        }
    }
    const float fps = nc_osd_fps();
    hle_present_set_osd(nc_osd_level() ? (fps > 0 ? fps : 0.01f) : 0);
    hle_present_end(sx, sy, fxaa, upscale, g_dbg.average, g_down, key);
    g_presented_ns = now_ns();
    turn_taken(g_presented_ns);
#ifdef FILL_REFRESHES
    if (fill) {
        fill_sent(fresh);
    }
#endif
    if (fresh) {
        g_fresh_ns = g_presented_ns;
    }
#ifdef XBASED_UWP
    if (fronts != g_fronts) {
        g_fronts = fronts;
        nc_vsync_presented(now_ns());   /* a new frame's (its lead after its vblank) */
    }
#endif
    return true;
}

void nc_present_run_end(void)
{
    g_run_over = true;
}

void nc_present_run_reset(void)
{
    g_run_over = false;
    g_aspect = NC_ASPECT_AUTO;
    g_widescreen = g_ws_patch = false;
    g_overscan = 0;
    g_crop_l = g_crop_r = g_crop_t = g_crop_b = 0;
    g_fxaa = false;
    g_upscale = NC_UPSCALE_BILINEAR;
    g_down = 0;
    __atomic_store_n(&g_shown, false, __ATOMIC_RELAXED);
    g_win_presented = g_win_start_ns = g_last_present_ns = g_seen_presented = 0;
    g_fps = g_avg_ms = g_last_ms = 0.0f;
    g_cur_sx = -1.0f;
    g_cur_sy = g_from_sx = g_from_sy = 0.0f;
    g_tween_t0 = 0;
    g_shape = ~0ull;
    g_presented_ns = g_fresh_ns = g_turn_ns = 0;
#ifdef XBASED_UWP
    g_fronts = 0;
#endif
}
