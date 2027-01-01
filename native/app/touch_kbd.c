/*
 * xbased — the console's keyboard on the touch screen (Android, touch_kbd.h).
 *
 * Its keys are a real one's, each its HID usage: the title makes the letters
 * with its own layout, and what's written on them is the United States', the
 * one of the XDK's keyboard library. A key is down while its finger is, so
 * that two at once and the title's own repeat work as on a real one. Shift
 * and Ctrl stay down after a tap for the next key, after two until the next
 * tap, or while a finger holds them.
 */
#ifdef __ANDROID__
#include "native/app/touch_kbd.h"
#include "native/app/touch.h"
#include "native/app/ui/ui.h"
#include "native/dev/usb.h"

#include <math.h>
#include <string.h>

enum { ROWS = 6, FROW_H = 48, ROW_H = 66, PAD = 8, PANEL_H = FROW_H + (ROWS - 1) * ROW_H + 2 * PAD };
#define ROW_W 14.5f         /* a row's width, in keys */
#define FKEY  (ROW_W / 16)  /* the first row's sixteen */

/* The usages of the keys drawn, not written, and of the panel's own two: to
 * the screen's other end, and away (1 to 3 are a real keyboard's errors) */
enum {
    K_MOVE = 1, K_AWAY = 2, K_ENTER = 0x28, K_BACKSPACE = 0x2A, K_RIGHT = 0x4F, K_LEFT, K_DOWN, K_UP,
    K_CTRL = 0xE0, K_SHIFT
};

typedef struct Key {
    uint8_t row, use;
    float w;                /* its width, in keys */
    const char *low, *up;   /* on it: its name, or what it writes, alone and with Shift */
} Key;

static const Key k_key[] = {
    {0, 0x29, FKEY, "Esc"}, {0, 0x3A, FKEY, "F1"}, {0, 0x3B, FKEY, "F2"}, {0, 0x3C, FKEY, "F3"},
    {0, 0x3D, FKEY, "F4"}, {0, 0x3E, FKEY, "F5"}, {0, 0x3F, FKEY, "F6"}, {0, 0x40, FKEY, "F7"},
    {0, 0x41, FKEY, "F8"}, {0, 0x42, FKEY, "F9"}, {0, 0x43, FKEY, "F10"}, {0, 0x44, FKEY, "F11"},
    {0, 0x45, FKEY, "F12"}, {0, 0x4C, FKEY, "Del"}, {0, K_MOVE, FKEY}, {0, K_AWAY, FKEY},

    {1, 0x35, 1, "`", "~"}, {1, 0x1E, 1, "1", "!"}, {1, 0x1F, 1, "2", "@"}, {1, 0x20, 1, "3", "#"},
    {1, 0x21, 1, "4", "$"}, {1, 0x22, 1, "5", "%"}, {1, 0x23, 1, "6", "^"}, {1, 0x24, 1, "7", "&"},
    {1, 0x25, 1, "8", "*"}, {1, 0x26, 1, "9", "("}, {1, 0x27, 1, "0", ")"}, {1, 0x2D, 1, "-", "_"},
    {1, 0x2E, 1, "=", "+"}, {1, K_BACKSPACE, 1.5f},

    {2, 0x2B, 1.5f, "Tab"}, {2, 0x14, 1, "q", "Q"}, {2, 0x1A, 1, "w", "W"}, {2, 0x08, 1, "e", "E"},
    {2, 0x15, 1, "r", "R"}, {2, 0x17, 1, "t", "T"}, {2, 0x1C, 1, "y", "Y"}, {2, 0x18, 1, "u", "U"},
    {2, 0x0C, 1, "i", "I"}, {2, 0x12, 1, "o", "O"}, {2, 0x13, 1, "p", "P"}, {2, 0x2F, 1, "[", "{"},
    {2, 0x30, 1, "]", "}"}, {2, 0x31, 1, "\\", "|"},

    {3, K_CTRL, 1.75f, "Ctrl"}, {3, 0x04, 1, "a", "A"}, {3, 0x16, 1, "s", "S"}, {3, 0x07, 1, "d", "D"},
    {3, 0x09, 1, "f", "F"}, {3, 0x0A, 1, "g", "G"}, {3, 0x0B, 1, "h", "H"}, {3, 0x0D, 1, "j", "J"},
    {3, 0x0E, 1, "k", "K"}, {3, 0x0F, 1, "l", "L"}, {3, 0x33, 1, ";", ":"}, {3, 0x34, 1, "'", "\""},
    {3, K_ENTER, 1.75f},

    {4, K_SHIFT, 2.25f, "Shift"}, {4, 0x1D, 1, "z", "Z"}, {4, 0x1B, 1, "x", "X"}, {4, 0x06, 1, "c", "C"},
    {4, 0x19, 1, "v", "V"}, {4, 0x05, 1, "b", "B"}, {4, 0x11, 1, "n", "N"}, {4, 0x10, 1, "m", "M"},
    {4, 0x36, 1, ",", "<"}, {4, 0x37, 1, ".", ">"}, {4, 0x38, 1, "/", "?"}, {4, K_UP, 1},
    {4, K_SHIFT, 1.25f, "Shift"},

    {5, 0x4A, 1, "Home"}, {5, 0x4D, 1, "End"}, {5, 0x4B, 1, "PgUp"}, {5, 0x4E, 1, "PgDn"}, {5, 0x2C, 7.25f},
    {5, K_LEFT, 1}, {5, K_DOWN, 1}, {5, K_RIGHT, 1.25f},
};
#define NKEY ((int)(sizeof(k_key) / sizeof(k_key[0])))

/* A press lasts this at least, and the next one of any key begins this after
 * it, or of the same one after its end: a title that reads the keyboard 30
 * times a second sees them one by one, the two l of "hello" too */
enum { PRESS_MS = 70, NEXT_MS = 50 };
enum { TWICE_MS = 400 };    /* two taps of Shift or Ctrl */

enum { SHIFT, CTRL, MODS };
enum { MOD_OFF, MOD_ONCE, MOD_ON };
static const uint8_t k_mod[MODS] = {K_SHIFT, K_CTRL};

static struct {
    bool on;
    bool top;               /* at the screen's top */
    float x, y, key;        /* the last frame's: its first key's corner, a key's width */
    /* what each finger pressed, till it's over for the title too */
    struct {
        SDL_FingerID id;
        int key;            /* -1: beside them */
        bool held;          /* its finger down */
        uint64_t from, until;   /* down from then till then (ms), and while held */
        bool mod[MODS];     /* with these */
    } p[24];
    struct {
        int state;
        bool used;          /* with a key, while held */
        uint64_t at;        /* its last tap (ms) */
    } m[MODS];
    /* the last three fingers put down: the tap that shows it */
    struct {
        SDL_FingerID id;
        float x, y;
        uint64_t t;
        bool still, ctl;    /* down and not moved; on a control of the touch controller */
    } d[3];
} g_tk;
#define PRESSES ((int)SDL_arraysize(g_tk.p))

/* a key the title gets as it is: not Shift, Ctrl nor the panel's own */
static bool types(int k)
{
    return k >= 0 && k_key[k].use > K_AWAY && k_key[k].use < K_CTRL;
}

static bool press_down(int i, uint64_t now)
{
    return types(g_tk.p[i].key) && now >= g_tk.p[i].from && (g_tk.p[i].held || now < g_tk.p[i].until);
}

static bool mod_down(int m)
{
    bool down = g_tk.m[m].state != MOD_OFF;
    for (int i = 0; i < PRESSES; i++) {
        down |= g_tk.p[i].held && g_tk.p[i].key >= 0 && k_key[g_tk.p[i].key].use == k_mod[m];
    }
    return down;
}

void touch_kbd_show(bool on)
{
    const bool top = g_tk.top;
    memset(&g_tk, 0, sizeof(g_tk));
    g_tk.on = on;
    g_tk.top = top;
}

bool touch_kbd_shown(void)
{
    return g_tk.on;
}

static float panel_y(void)
{
    return g_tk.top ? 0 : ui_h() - PANEL_H;
}

bool touch_kbd_over(float y0, float y1)
{
    return g_tk.on && y1 > panel_y() && y0 < panel_y() + PANEL_H;
}

void touch_kbd_keys(const bool *real, bool down[SDL_SCANCODE_COUNT])
{
    if (real) {
        memcpy(down, real, SDL_SCANCODE_COUNT * sizeof(bool));
    } else {
        memset(down, 0, SDL_SCANCODE_COUNT * sizeof(bool));
    }
    const uint64_t now = SDL_GetTicks();
    int last = -1;
    for (int i = 0; i < PRESSES; i++) {
        if (press_down(i, now)) {
            down[k_key[g_tk.p[i].key].use] = true;
            last = last < 0 || g_tk.p[i].from > g_tk.p[last].from ? i : last;
        }
    }
    /* Shift and Ctrl as the last key had them, while it's down */
    for (int m = 0; m < MODS; m++) {
        down[k_mod[m]] |= last >= 0 ? g_tk.p[last].mod[m] : mod_down(m);
    }
}

/* ---- the fingers ---- */

static void key_box(int k, float *x, float *y, float *w, float *h)
{
    float before = 0;
    const int row = k_key[k].row;
    for (int i = k - 1; i >= 0 && k_key[i].row == row; i--) {
        before += k_key[i].w;
    }
    *x = g_tk.x + before * g_tk.key;
    *y = g_tk.y + (row ? FROW_H + (row - 1) * ROW_H : 0);
    *w = k_key[k].w * g_tk.key;
    *h = row ? ROW_H : FROW_H;
}

static int key_at(float x, float y)
{
    for (int k = 0; k < NKEY; k++) {
        float bx, by, bw, bh;
        key_box(k, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
            return k;
        }
    }
    return -1;
}

static void release(int i)
{
    g_tk.p[i].held = false;
    g_tk.p[i].until = SDL_max(g_tk.p[i].until, SDL_GetTicks());
}

static void press(SDL_FingerID id, int k)
{
    const uint64_t now = SDL_GetTicks();
    uint64_t from = now;
    int n = -1;
    for (int i = 0; i < PRESSES; i++) {
        if (!g_tk.p[i].held && now >= g_tk.p[i].until + NEXT_MS) {
            n = i;
        } else if (types(k) && types(g_tk.p[i].key)) {
            from = SDL_max(from, g_tk.p[i].from + NEXT_MS);
            if (g_tk.p[i].key == k) {
                release(i);
                from = SDL_max(from, g_tk.p[i].until + NEXT_MS);
            }
        }
    }
    if (n < 0) {
        return;
    }
    g_tk.p[n] = (typeof(g_tk.p[0])){.id = id, .key = k, .held = true, .from = from, .until = from + PRESS_MS};
    for (int m = 0; m < MODS; m++) {
        if (types(k)) {
            g_tk.p[n].mod[m] = mod_down(m);
            g_tk.m[m].used = true;
            g_tk.m[m].state = g_tk.m[m].state == MOD_ONCE ? MOD_OFF : g_tk.m[m].state;
        } else if (k >= 0 && k_key[k].use == k_mod[m]) {
            g_tk.m[m].used = false;
        }
    }
}

/* the finger of press i lifted, over its key still or not */
static void lift(int i, bool over)
{
    const uint64_t now = SDL_GetTicks();
    const int use = g_tk.p[i].key < 0 ? 0 : k_key[g_tk.p[i].key].use;
    release(i);
    for (int m = 0; m < MODS; m++) {
        if (use == k_mod[m]) {
            const int s = g_tk.m[m].state;
            g_tk.m[m].state = g_tk.m[m].used ? MOD_OFF
                              : s == MOD_ONCE && now - g_tk.m[m].at < TWICE_MS ? MOD_ON
                              : s == MOD_OFF ? MOD_ONCE
                                             : MOD_OFF;
            g_tk.m[m].at = now;
        }
    }
    if (use == K_MOVE && over) {
        g_tk.top = !g_tk.top;
    } else if (use == K_AWAY && over) {
        touch_kbd_show(false);
    }
}

/* a finger put down on the keyboard is its own till it lifts: true */
static bool on_keys(const SDL_Event *e, float x, float y)
{
    bool own = false;
    for (int i = 0; i < PRESSES; i++) {
        if (g_tk.p[i].held && g_tk.p[i].id == e->tfinger.fingerID) {
            own = true;
            if (e->type != SDL_EVENT_FINGER_MOTION) {
                /* (put down again: its lift went to a menu) */
                lift(i, e->type == SDL_EVENT_FINGER_UP && key_at(x, y) == g_tk.p[i].key);
            }
        }
    }
    if (e->type != SDL_EVENT_FINGER_DOWN) {
        return own;
    }
    if (!touch_kbd_over(y, y)) {
        return false;
    }
    press(e->tfinger.fingerID, key_at(x, y));
    return true;
}

/* Three fingers put down together and lifted where they were: true at the
 * first one's lift. Not the three on controls, which is playing. */
static bool tap3(const SDL_Event *e, float x, float y, bool ctl)
{
    enum { TOGETHER_MS = 350, TAP_MS = 700, STILL = 60 };
    const uint64_t now = SDL_GetTicks();
    if (e->type == SDL_EVENT_FINGER_DOWN) {
        memmove(&g_tk.d[0], &g_tk.d[1], 2 * sizeof(g_tk.d[0]));
        g_tk.d[2] = (typeof(g_tk.d[0])){e->tfinger.fingerID, x, y, now, true, ctl};
        return false;
    }
    for (int i = 0; i < 3; i++) {
        if (!g_tk.d[i].still || g_tk.d[i].id != e->tfinger.fingerID) {
            continue;
        }
        if (e->type == SDL_EVENT_FINGER_MOTION) {
            g_tk.d[i].still = hypotf(x - g_tk.d[i].x, y - g_tk.d[i].y) < STILL;
            return false;
        }
        const bool tap = e->type == SDL_EVENT_FINGER_UP && g_tk.d[0].still && g_tk.d[1].still && g_tk.d[2].still &&
                         g_tk.d[2].t - g_tk.d[0].t < TOGETHER_MS && now - g_tk.d[0].t < TAP_MS &&
                         !(g_tk.d[0].ctl && g_tk.d[1].ctl && g_tk.d[2].ctl);
        g_tk.d[i].still = false;
        return tap;
    }
    return false;
}

bool touch_kbd_event(const SDL_Event *e)
{
    int w = 0, h = 0;
    SDL_Window *win = SDL_GetWindowFromID(e->tfinger.windowID);
    if (!nc_kbd_on() || !win || !SDL_GetWindowSizeInPixels(win, &w, &h) || w <= 0 || h <= 0) {
        return touch_event(e);
    }
    const float unit = fminf((float)h / 720, (float)w / 960);   /* (as ui_begin's) */
    const float x = e->tfinger.x * (float)w / unit, y = e->tfinger.y * (float)h / unit;
    if (on_keys(e, x, y)) {
        return true;
    }
    const bool ctl = touch_event(e);
    if (tap3(e, x, y, ctl)) {
        touch_release_all();
        touch_kbd_show(!g_tk.on);
        return true;
    }
    return ctl;
}

/* ---- the picture ---- */

/* an arrow r long each way from (cx, cy), towards (dx, dy) */
static void arrow(float cx, float cy, float dx, float dy, float r, UiColor c)
{
    const float x = cx + dx * r, y = cy + dy * r, a = r * 0.6f;
    ui_line(cx - dx * r, cy - dy * r, x, y, 3, c);
    ui_line(x, y, x - dx * a - dy * a, y - dy * a - dx * a, 3, c);
    ui_line(x, y, x - dx * a + dy * a, y - dy * a + dx * a, 3, c);
}

static void draw_key(int k, bool shift, uint64_t now)
{
    const Key *key = &k_key[k];
    float x, y, w, h;
    key_box(k, &x, &y, &w, &h);
    const int m = key->use == K_SHIFT ? SHIFT : key->use == K_CTRL ? CTRL : MODS;
    bool held = m < MODS && mod_down(m);
    for (int i = 0; i < PRESSES; i++) {
        held |= g_tk.p[i].key == k && (g_tk.p[i].held || press_down(i, now));
    }
    const float cx = x + w / 2, cy = y + h / 2;
    ui_round(x + 3, y + 3, w - 6, h - 6, 9, held ? ui_alpha(UI_GREEN_DIM, 0.95f)
                                          : key->up ? (UiColor){0x1C, 0x2C, 0x16, 0xB0}
                                                    : (UiColor){0x0E, 0x18, 0x0A, 0xB0});
    ui_round_outline(x + 3, y + 3, w - 6, h - 6, 9, 1.5f, ui_alpha(held ? UI_GREEN_HI : UI_GREEN, held ? 1 : 0.45f));
    if (m < MODS && g_tk.m[m].state == MOD_ON) {
        ui_rect(cx - 18, y + h - 14, 36, 3, UI_GREEN_HI);   /* down until its next tap */
    }
    if (key->low) {
        const char *t = key->up && shift ? key->up : key->low;
        const float size = key->up ? 28 : 18;
        ui_text(cx, cy - size * 0.59f, t, size, key->up ? UI_FONT_BOLD : UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
        if (key->up && !shift && (key->low[0] < 'a' || key->low[0] > 'z')) {
            ui_text(x + w - 12, y + 6, key->up, 15, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT);
        }
        return;
    }
    switch (key->use) {
    case K_MOVE:
        arrow(cx, cy, 0, g_tk.top ? 1 : -1, 10, UI_GREEN_HI);
        ui_line(cx - 14, g_tk.top ? cy + 15 : cy - 15, cx + 14, g_tk.top ? cy + 15 : cy - 15, 3, UI_GREEN_HI);
        break;
    case K_AWAY:
        ui_line(cx - 9, cy - 9, cx + 9, cy + 9, 3, UI_GREEN_HI);
        ui_line(cx - 9, cy + 9, cx + 9, cy - 9, 3, UI_GREEN_HI);
        break;
    case K_ENTER:
        arrow(cx, cy + 6, -1, 0, 14, UI_WHITE);
        ui_line(cx + 14, cy + 6, cx + 14, cy - 10, 3, UI_WHITE);
        break;
    case K_BACKSPACE:
    case K_LEFT:
        arrow(cx, cy, -1, 0, key->use == K_LEFT ? 11 : 14, UI_WHITE);
        break;
    case K_RIGHT:
        arrow(cx, cy, 1, 0, 11, UI_WHITE);
        break;
    case K_UP:
        arrow(cx, cy, 0, -1, 11, UI_WHITE);
        break;
    case K_DOWN:
        arrow(cx, cy, 0, 1, 11, UI_WHITE);
        break;
    default:        /* the space bar */
        break;
    }
}

void touch_kbd_draw(void)
{
    if (!g_tk.on) {
        return;
    }
    const uint64_t now = SDL_GetTicks();
    g_tk.key = fminf((ui_w() - 40) / ROW_W, 98);
    g_tk.x = (ui_w() - g_tk.key * ROW_W) / 2;
    g_tk.y = panel_y() + PAD;
    ui_rect(0, panel_y(), ui_w(), PANEL_H, (UiColor){0x04, 0x08, 0x02, 0x78});
    for (int k = 0; k < NKEY; k++) {
        draw_key(k, mod_down(SHIFT), now);
    }
}
#endif
