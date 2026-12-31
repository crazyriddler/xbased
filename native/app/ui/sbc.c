/*
 * xbased front end — the Steel Battalion controller (#373): its inputs'
 * names, its games, and its panel's picture (sbc.h).
 */
#include "native/app/ui/sbc.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the settings' names, ISB_*'s order */
static const char *const k_keys[ISB_INPUTS] = {
    "main", "sub", "lockon", "eject", "hatch", "ignition", "start", "openclose", "mapzoom", "modeselect",
    "submonitor", "zoomin", "zoomout", "fss", "manipulator", "linecolor", "washing", "extinguisher", "chaff",
    "tankdetach", "override", "nightscope", "f1", "f2", "f3", "wmain", "wsub", "magazine", "comm1", "comm2",
    "comm3", "comm4", "comm5", "sightchange", "filter", "oxygen", "fuel", "buffer", "vt", "aimup", "aimdown",
    "aimleft", "aimright", "rotleft", "rotright", "sightup", "sightdown", "sightleft", "sightright", "slide",
    "brake", "accel", "gearup", "geardown", "tunerleft", "tunerright", "panel"};

/* The panel's buttons and switches as the controller prints them (the
 * game's own names for them, in every language) */
static const char *const k_printed[ISB_BUTTONS] = {
    "Main weapon", "Sub weapon", "Lock on", "Eject", "Cockpit hatch", "Ignition", "Start", "Open/Close",
    "Map zoom in/out", "Mode select", "Sub monitor mode", "Zoom in", "Zoom out", "F.S.S.", "Manipulator",
    "Line color change", "Washing", "Extinguisher", "Chaff", "Tank detach", "Override", "Night scope", "F1", "F2",
    "F3", "Weapon main", "Weapon sub", "Magazine change", "Comm 1", "Comm 2", "Comm 3", "Comm 4", "Comm 5",
    "Sight change", "Filt control system", "Oxygen supply system", "Fuel flow rate", "Buffer material",
    "VT-location measurement"};

const char *sbc_input_key(int input)
{
    return input >= 0 && input < ISB_INPUTS ? k_keys[input] : "";
}

const char *sbc_input_label(int input)
{
    static char buf[4][96];
    static int at;
    if (input >= 0 && input < ISB_BUTTONS) {
        return k_printed[input];
    }
    char *b = buf[at++ & 3];
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_DOWN, S_DIR_LEFT, S_DIR_RIGHT};
    if (input >= ISB_AIM_UP && input <= ISB_AIM_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_AIM), T(k_dir[input - ISB_AIM_UP]));
    } else if (input == ISB_ROT_LEFT || input == ISB_ROT_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_ROTATION), T(input == ISB_ROT_LEFT ? S_DIR_LEFT : S_DIR_RIGHT));
    } else if (input >= ISB_SIGHT_UP && input <= ISB_SIGHT_RIGHT) {
        snprintf(b, 96, "%s %s", k_printed[ISB_SIGHT_CHANGE], T(k_dir[input - ISB_SIGHT_UP]));
    } else if (input == ISB_TUNER_LEFT || input == ISB_TUNER_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_TUNER), T(input == ISB_TUNER_LEFT ? S_DIR_LEFT : S_DIR_RIGHT));
    } else {
        const enum UiStr s = input == ISB_SLIDE     ? S_SB_SLIDE
                             : input == ISB_BRAKE   ? S_SB_BRAKE
                             : input == ISB_ACCEL   ? S_SB_ACCEL
                             : input == ISB_GEAR_UP ? S_W_GEAR_UP
                             : input == ISB_GEAR_DOWN ? S_W_GEAR_DOWN
                                                      : S_SB_PANEL;
        snprintf(b, 96, "%s", T(s));
    }
    return b;
}

bool sbc_title(uint32_t title_id)
{
    /* Steel Battalion (CC-002, every region), Line of Contact (CC-009) */
    return title_id == 0x43430002u || title_id == 0x43430009u;
}

/* ---- the picture ---- */

/* The light of a button's: the report's lights go with its buttons from
 * Eject to Comm 5 */
#define LIGHT(i) ((i) - ISB_EJECT)

/* The controller as it is, in a space of 1000 x 600: its three blocks side
 * by side and the pedals under them, each control where the real one has it.
 * On the left the gears, the rotation lever with the sight's stick on its
 * head and the five switches; in the center the communication buttons, the
 * radio's dial, the function switches and the weapons' buttons; on the right
 * the aiming lever with its three, Eject in its stripes, the hatch, the
 * ignition, Start and the monitors' buttons. */
static const SbcBox k_boxes[] = {
    {ISB_GEAR_UP, 18, 36, 92, 28, -1},
    {ISB_GEAR_DOWN, 18, 248, 92, 28, -1},
    {ISB_ROT_LEFT, 118, 216, 44, 40, -1},
    {ISB_ROT_RIGHT, 248, 216, 44, 40, -1},
    {ISB_SIGHT_UP, 173, 52, 64, 26, -1},
    {ISB_SIGHT_LEFT, 148, 90, 36, 44, -1},
    {ISB_SIGHT_CHANGE, 187, 94, 36, 36, -1},
    {ISB_SIGHT_RIGHT, 226, 90, 36, 44, -1},
    {ISB_SIGHT_DOWN, 173, 146, 64, 26, -1},
    {ISB_OXYGEN, 15, 304, 88, 48, -1},
    {ISB_BUFFER, 107, 304, 88, 48, -1},
    {ISB_VT, 199, 304, 88, 48, -1},
    {ISB_FILTER, 15, 358, 88, 48, -1},
    {ISB_FUEL, 107, 358, 88, 48, -1},

    {ISB_COMM1, 330, 44, 30, 40, LIGHT(ISB_COMM1)},
    {ISB_COMM2, 364, 44, 30, 40, LIGHT(ISB_COMM2)},
    {ISB_COMM3, 398, 44, 30, 40, LIGHT(ISB_COMM3)},
    {ISB_COMM4, 432, 44, 30, 40, LIGHT(ISB_COMM4)},
    {ISB_COMM5, 466, 44, 30, 40, LIGHT(ISB_COMM5)},
    {ISB_TUNER_LEFT, 330, 204, 78, 30, -1},
    {ISB_TUNER_RIGHT, 418, 204, 78, 30, -1},
    {ISB_F1, 514, 44, 48, 40, LIGHT(ISB_F1)},
    {ISB_TANK_DETACH, 571, 44, 48, 40, LIGHT(ISB_TANK_DETACH)},
    {ISB_FSS, 628, 44, 48, 40, LIGHT(ISB_FSS)},
    {ISB_F2, 514, 117, 48, 40, LIGHT(ISB_F2)},
    {ISB_OVERRIDE, 571, 117, 48, 40, LIGHT(ISB_OVERRIDE)},
    {ISB_MANIPULATOR, 628, 117, 48, 40, LIGHT(ISB_MANIPULATOR)},
    {ISB_F3, 514, 190, 48, 40, LIGHT(ISB_F3)},
    {ISB_NIGHT_SCOPE, 571, 190, 48, 40, LIGHT(ISB_NIGHT_SCOPE)},
    {ISB_LINE_COLOR, 628, 190, 48, 40, LIGHT(ISB_LINE_COLOR)},
    {ISB_WASHING, 326, 294, 112, 36, LIGHT(ISB_WASHING)},
    {ISB_EXTINGUISHER, 444, 294, 112, 36, LIGHT(ISB_EXTINGUISHER)},
    {ISB_CHAFF, 562, 294, 112, 36, LIGHT(ISB_CHAFF)},
    {ISB_WEAPON_MAIN, 326, 356, 112, 36, LIGHT(ISB_WEAPON_MAIN)},
    {ISB_WEAPON_SUB, 444, 356, 112, 36, LIGHT(ISB_WEAPON_SUB)},
    {ISB_MAGAZINE, 562, 356, 112, 36, LIGHT(ISB_MAGAZINE)},

    {ISB_AIM_UP, 773, 18, 54, 26, -1},
    {ISB_AIM_LEFT, 714, 86, 36, 44, -1},
    {ISB_LOCK_ON, 761, 92, 32, 32, -1},
    {ISB_MAIN_WEAPON, 800, 64, 34, 58, -1},
    {ISB_AIM_RIGHT, 850, 86, 36, 44, -1},
    {ISB_SUB_WEAPON, 746, 160, 40, 44, -1},
    {ISB_AIM_DOWN, 773, 230, 54, 26, -1},
    {ISB_EJECT, 908, 40, 76, 92, LIGHT(ISB_EJECT)},
    {ISB_HATCH, 908, 198, 76, 48, LIGHT(ISB_HATCH)},
    {ISB_IGNITION, 908, 275, 76, 48, LIGHT(ISB_IGNITION)},
    {ISB_START, 908, 352, 76, 48, LIGHT(ISB_START)},
    {ISB_OPEN_CLOSE, 716, 284, 88, 26, LIGHT(ISB_OPEN_CLOSE)},
    {ISB_MAP_ZOOM, 810, 284, 88, 26, LIGHT(ISB_MAP_ZOOM)},
    {ISB_MODE_SELECT, 716, 329, 88, 26, LIGHT(ISB_MODE_SELECT)},
    {ISB_SUB_MONITOR, 810, 329, 88, 26, LIGHT(ISB_SUB_MONITOR)},
    {ISB_ZOOM_IN, 716, 374, 88, 26, LIGHT(ISB_ZOOM_IN)},
    {ISB_ZOOM_OUT, 810, 374, 88, 26, LIGHT(ISB_ZOOM_OUT)},

    {ISB_SLIDE, 284, 446, 132, 142, -1},
    {ISB_BRAKE, 434, 446, 132, 142, -1},
    {ISB_ACCEL, 584, 446, 132, 142, -1},
    {ISB_PANEL, 764, 436, 236, 160, -1},
};
#define NBOX ((int)(sizeof(k_boxes) / sizeof(k_boxes[0])))

int sbc_boxes(void)
{
    return NBOX;
}

const SbcBox *sbc_box(int i)
{
    return i >= 0 && i < NBOX ? &k_boxes[i] : NULL;
}

int sbc_box_of(int input)
{
    for (int i = 0; i < NBOX; i++) {
        if (k_boxes[i].input == input) {
            return i;
        }
    }
    return -1;
}

int sbc_box_at(float ux, float uy)
{
    int best = -1;
    float bd = 12;      /* (a finger's: a little off one is on it) */
    for (int i = 0; i < NBOX; i++) {
        const SbcBox *b = &k_boxes[i];
        const float dx = fmaxf(fmaxf(b->x - ux, ux - b->x - b->w), 0);
        const float dy = fmaxf(fmaxf(b->y - uy, uy - b->y - b->h), 0), d = hypotf(dx, dy);
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

/* How far apart two stretches are, 0 when they share something */
static float apart(float a, float al, float b, float bl)
{
    return fmaxf(fmaxf(b - a - al, a - b - bl), 0);
}

int sbc_box_move(int from, int dx, int dy)
{
    if (from < 0 || from >= NBOX) {
        return 0;
    }
    const SbcBox *a = &k_boxes[from];
    const float ax = a->x + a->w * 0.5f, ay = a->y + a->h * 0.5f, edge = (dx ? a->w : a->h) * 0.5f;
    int best = from;
    float bd = 1e9f;
    for (int i = 0; i < NBOX; i++) {
        const SbcBox *b = &k_boxes[i];
        const float bx = b->x + b->w * 0.5f, by = b->y + b->h * 0.5f;
        /* its middle past the edge that way, and not too far to the side */
        const float along = dx ? (bx - ax) * (float)dx : (by - ay) * (float)dy;
        const float side = dx ? apart(a->y, a->h, b->y, b->h) : apart(a->x, a->w, b->x, b->w);
        const float off = fabsf(dx ? by - ay : bx - ax);
        if (along <= edge || side > along * 1.4f || (side > 0 && off > along * 2.2f)) {
            continue;
        }
        /* the nearest, the ones off to the side farther */
        const float d = along + side * 5 + off * 0.5f;
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

/* The picture's place on the screen: its corner and its scale */
typedef struct Pan {
    float x, y, k;
} Pan;

static float PX(const Pan *p, float ux)
{
    return p->x + ux * p->k;
}

static float PY(const Pan *p, float uy)
{
    return p->y + uy * p->k;
}

static const UiColor k_print = {0xB4, 0xC2, 0xAC, 0xFF};    /* what's printed on the plates */
static const UiColor k_case[2] = {{0x34, 0x40, 0x30, 0xFF}, {0x12, 0x18, 0x10, 0xFF}};     /* the levers' plastic */
static const UiColor k_hole = {0x03, 0x06, 0x02, 0xFF};

/* Words centred at cx, on one line or, where they don't fit, on two (split
 * at a " · ", else at the space nearest their middle), a little smaller if
 * they still don't; at: 0 from y down, 0.5 around it, 1 over it */
static void words(float cx, float y, float at, const char *t, float size, int font, UiColor c, float max_w)
{
    char a[2][96] = {"", ""};
    int n = 1;
    snprintf(a[0], sizeof(a[0]), "%s", t);
    if (ui_text_width(t, size, font) > max_w) {
        const char *dot = strstr(t, " \xc2\xb7 ");
        const int len = (int)strlen(t);
        int cut = dot ? (int)(dot - t) : -1;
        for (int i = 0; !dot && i < len; i++) {
            if (t[i] == ' ' && (cut < 0 || abs(i - len / 2) < abs(cut - len / 2))) {
                cut = i;
            }
        }
        if (cut > 0) {
            n = 2;
            snprintf(a[0], sizeof(a[0]), "%.*s", cut, t);
            snprintf(a[1], sizeof(a[1]), "%s", t + cut + (dot ? 4 : 1));
        }
        const float w = fmaxf(ui_text_width(a[0], size, font), ui_text_width(a[1], size, font));
        size *= fmaxf(0.7f, fminf(1, 0.97f * max_w / w));
    }
    /* (a capital's top is 0.2 under the line's, its foot 0.92) */
    const float step = size * 1.08f, top = y - size * 0.20f - at * (size * 0.72f + (float)(n - 1) * step);
    for (int i = 0; i < n; i++) {
        /* (the glyphs' widths don't scale exactly: not cut for a hair) */
        ui_text_fit(cx, top + (float)i * step, a[i], size, font, c, UI_ALIGN_CENTER, max_w * 1.08f);
    }
}

/* What a plate has printed at a point */
static void print(const Pan *p, float ux, float uy, const char *t, int align)
{
    ui_text(PX(p, ux), PY(p, uy), t, 9 * p->k, UI_FONT_BOLD, ui_alpha(k_print, 0.65f), align);
}

/* A shape of n points of the picture's, and its rim */
static void shape(const Pan *p, const float *u, int n, UiColor top, UiColor bottom, UiColor rim)
{
    float xy[16];
    for (int i = 0; i < n; i++) {
        xy[i * 2] = PX(p, u[i * 2]);
        xy[i * 2 + 1] = PY(p, u[i * 2 + 1]);
    }
    if (top.a) {
        ui_poly(xy, n, top, bottom);
    }
    ui_poly_outline(xy, n, 1.4f, rim);
}

/* A box with its corners cut */
static void octagon(const Pan *p, float cx, float cy, float rx, float ry, float cut, UiColor top, UiColor bottom,
                    UiColor rim)
{
    const float x0 = cx - rx, x1 = cx + rx, y0 = cy - ry, y1 = cy + ry;
    const float u[16] = {x0 + cut, y0, x1 - cut, y0, x1, y0 + cut, x1, y1 - cut,
                         x1 - cut, y1, x0 + cut, y1, x0, y1 - cut, x0, y0 + cut};
    shape(p, u, 8, top, bottom, rim);
}

/* One of the four parts: its case, the plate on it and the plate's screws */
static void block(const Pan *p, float ux, float uy, float uw, float uh)
{
    const float k = p->k, x = PX(p, ux), y = PY(p, uy), w = uw * k, h = uh * k, m = 9 * k;
    ui_round(x + 3 * k, y + 6 * k, w, h, 12 * k, ui_alpha(UI_BLACK, 0.5f));
    ui_round_outline(x, y, w, h, 12 * k, 8 * k, ui_alpha(UI_GREEN, 0.10f));
    ui_round_grad(x, y, w, h, 12 * k, (UiColor){0x19, 0x2E, 0x13, 0xFF}, (UiColor){0x08, 0x13, 0x06, 0xFF});
    ui_round_outline(x, y, w, h, 12 * k, 1.6f, ui_alpha(UI_GREEN, 0.9f));
    ui_round(x + m, y + m, w - 2 * m, h - 2 * m, 6 * k, (UiColor){0x07, 0x0D, 0x05, 0xFF});
    ui_round_outline(x + m, y + m, w - 2 * m, h - 2 * m, 6 * k, 1.0f, ui_alpha(UI_GREEN_DIM, 0.7f));
    for (int i = 0; i < 4; i++) {
        ui_circle(x + (i & 1 ? w - m - 7 * k : m + 7 * k), y + (i & 2 ? h - m - 7 * k : m + 7 * k), 2.6f * k,
                  ui_alpha(k_print, 0.35f));
    }
}

/* A lever: its boot on the plate, its neck and its eight sided head */
static void lever(const Pan *p, float cx, float cy, float rx, float ry, float base)
{
    const UiColor rim = ui_alpha(UI_GREEN, 0.75f);
    const float neck[8] = {cx - 19, cy + ry - 6, cx + 19, cy + ry - 6, cx + 30, base, cx - 30, base};
    const float k = p->k;
    ui_round_grad(PX(p, cx - 40), PY(p, base - 10), 80 * k, 26 * k, 6 * k, k_case[1], k_hole);
    ui_round_outline(PX(p, cx - 40), PY(p, base - 10), 80 * k, 26 * k, 6 * k, 1.2f, ui_alpha(UI_GREEN_DIM, 0.9f));
    shape(p, neck, 4, k_case[1], k_case[0], rim);
    octagon(p, cx, cy + 5, rx, ry, 24, k_case[1], k_hole, ui_alpha(UI_GREEN_DIM, 0.8f));    /* its thickness */
    octagon(p, cx, cy, rx, ry, 24, k_case[0], k_case[1], rim);
}

/* The mouse, one of its buttons lit: "Mouse Left", ... Right, ... Middle */
static bool mouse_shown(float cx, float cy, float h, const char *v, UiColor c)
{
    const char b = strncmp(v, "Mouse ", 6) ? 0 : v[6];
    if (b != 'L' && b != 'R' && b != 'M') {
        return false;
    }
    const float w = h * 0.68f, x = cx - w / 2, y = cy - h / 2, t = fmaxf(1.0f, h * 0.06f);
    ui_round(x, y, w, h, w * 0.45f, ui_alpha(UI_BLACK, 0.55f));
    if (b == 'M') {
        ui_round(cx - w * 0.11f, y + h * 0.10f, w * 0.22f, h * 0.30f, w * 0.11f, c);
    } else {
        ui_round(b == 'L' ? x + t : cx, y + t, w / 2 - t, h * 0.44f - t, w * 0.30f, c);
    }
    ui_round_outline(x, y, w, h, w * 0.45f, t, c);
    ui_line(x, y + h * 0.46f, x + w, y + h * 0.46f, t, c);
    if (b != 'M') {
        ui_line(cx, y, cx, y + h * 0.46f, t, c);
    }
    return true;
}

/* What a control is bound to, in the box around (cx, cy) */
static void bound(float cx, float cy, const char *v, float size, float max_w)
{
    if (v[0] && !mouse_shown(cx, cy, size * 1.7f, v, UI_WHITE)) {
        words(cx, cy, 0.5f, v, size, UI_FONT_BOLD, UI_WHITE, max_w);
    }
}

/* A button's colour, as bright as lit (0 to 1) */
static UiColor button_color(bool red, float lit)
{
    return red ? ui_mix((UiColor){0x3C, 0x0C, 0x0A, 0xFF}, (UiColor){0xFF, 0x4E, 0x3C, 0xFF}, lit)
               : ui_mix((UiColor){0x0A, 0x2C, 0x16, 0xFF}, (UiColor){0x46, 0xE6, 0x72, 0xFF}, lit);
}

/* A push button */
static void button(float x, float y, float w, float h, bool red, float lit, float k)
{
    const UiColor c = button_color(red, lit);
    if (lit > 0.5f) {
        ui_glow(x + w / 2, y + h / 2, fmaxf(w, h) * 0.9f, ui_alpha(c, 0.45f * lit));
    }
    ui_round(x - 2 * k, y - 2 * k, w + 4 * k, h + 4 * k, 5 * k, k_hole);
    ui_round_grad(x, y, w, h, 3 * k, ui_mix(c, UI_WHITE, 0.10f), ui_mix(c, UI_BLACK, 0.30f));
    ui_round_outline(x, y, w, h, 3 * k, 1.0f, ui_mix(c, UI_WHITE, 0.25f));
}

/* An arrow d (0 up, 1 down, 2 left, 3 right), r from its middle to its tip */
static void arrow(float cx, float cy, int d, float r, UiColor c)
{
    const float a = r * 0.9f, xy[4][6] = {{cx - a, cy + r * 0.6f, cx, cy - r * 0.7f, cx + a, cy + r * 0.6f},
                                          {cx - a, cy - r * 0.6f, cx + a, cy - r * 0.6f, cx, cy + r * 0.7f},
                                          {cx + r * 0.6f, cy - a, cx + r * 0.6f, cy + a, cx - r * 0.7f, cy},
                                          {cx - r * 0.6f, cy - a, cx + r * 0.7f, cy, cx - r * 0.6f, cy + a}};
    ui_poly(xy[d], 3, c, c);
}

/* the way an input goes (as arrow's), -1 none */
static int way_of(int in)
{
    return in >= ISB_AIM_UP && in <= ISB_AIM_RIGHT       ? in - ISB_AIM_UP
           : in >= ISB_SIGHT_UP && in <= ISB_SIGHT_RIGHT ? in - ISB_SIGHT_UP
           : in == ISB_ROT_LEFT || in == ISB_TUNER_LEFT  ? 2
           : in == ISB_ROT_RIGHT || in == ISB_TUNER_RIGHT ? 3
           : in == ISB_GEAR_UP                           ? 0
           : in == ISB_GEAR_DOWN                         ? 1
                                                         : -1;
}

/* A way: its arrow, and what it's bound to under it in a tall box, else at its side */
static void way(float x, float y, float w, float h, int d, const char *v, float k)
{
    const float cx = x + w / 2, cy = y + h / 2, r = 7 * k;
    ui_round(x, y, w, h, 5 * k, ui_alpha((UiColor){0x0A, 0x16, 0x07, 0xFF}, 0.92f));
    ui_round_outline(x, y, w, h, 5 * k, 1.0f, UI_GREEN_DIM);
    if (!v[0]) {
        arrow(cx, cy, d, r, UI_GREEN);
    } else if (h > w * 0.8f) {
        arrow(cx, y + 13 * k, d, r, UI_GREEN);
        bound(cx, y + h - 13 * k, v, 12 * k, w - 4 * k);
    } else {
        const float s = d == 3 ? -1 : 1;    /* (right's at the right) */
        arrow(cx - s * (w / 2 - 12 * k), cy, d, r, UI_GREEN);
        bound(cx + s * 9 * k, cy, v, 13 * k, w - 24 * k);
    }
}

/* Eject's frame: yellow with black stripes across */
static void stripes(const Pan *p, float ux, float uy, float uw, float uh)
{
    const float k = p->k, x = PX(p, ux), y = PY(p, uy), w = uw * k, h = uh * k, m = 11 * k, s = 9 * k;
    ui_round(x, y, w, h, 4 * k, (UiColor){0xD8, 0xB4, 0x18, 0xFF});
    for (int side = 0; side < 4; side++) {
        const bool across = side < 2;
        const float len = across ? w : h, ox = side == 3 ? x + w - m : x, oy = side == 1 ? y + h - m : y;
        for (float t = 0; t + s + m <= len; t += 2 * s) {
            const float v[8] = {ox + (across ? t + m : 0), oy + (across ? 0 : t + m),
                                ox + (across ? t + m + s : m), oy + (across ? 0 : t),
                                ox + (across ? t + s : m), oy + (across ? m : t + s),
                                ox + (across ? t : 0), oy + (across ? m : t + m + s)};
            ui_poly(v, 4, (UiColor){0x12, 0x12, 0x0C, 0xFF}, (UiColor){0x12, 0x12, 0x0C, 0xFF});
        }
    }
    ui_round(x + m, y + m, w - 2 * m, h - 2 * m, 3 * k, k_hole);
}

/* The gears: the lever's slot, the places' lights and its handle at gear */
static void gears(const Pan *p, int gear, const uint8_t *lights)
{
    static const char *const k_g[7] = {"5", "4", "3", "2", "1", "N", "R"};
    const float k = p->k, step = 25;
    const int at = gear == -2 ? 6 : gear >= 1 && gear <= 5 ? 5 - gear : 5;      /* (not known: N) */
    ui_round(PX(p, 40), PY(p, 72), 16 * k, 168 * k, 8 * k, k_hole);
    ui_round_outline(PX(p, 40), PY(p, 72), 16 * k, 168 * k, 8 * k, 1.2f, ui_alpha(UI_GREEN_DIM, 0.9f));
    for (int i = 0; i < 7; i++) {
        const float cy = PY(p, 81 + (float)i * step), lv = lights ? lights[31 + 6 - i] / 15.0f : 0;
        const bool here = gear >= -2 && i == at;
        words(PX(p, 87), cy, 0.5f, k_g[i], 15 * k, UI_FONT_BOLD, here ? UI_GREEN_HI : k_print, 30 * k);
        button(PX(p, 99), cy - 4 * k, 12 * k, 8 * k, i == 6, lights ? lv : 0.3f, k * 0.5f);
    }
    const float hy = PY(p, 81 + (float)at * step);
    ui_round_grad(PX(p, 16), hy - 11 * k, 60 * k, 22 * k, 6 * k, k_case[0], k_case[1]);
    ui_round_outline(PX(p, 16), hy - 11 * k, 60 * k, 22 * k, 6 * k, 1.4f, ui_alpha(UI_GREEN, 0.75f));
}

/* The radio's dial, turned to one of its 16 places */
static void dial(const Pan *p, float ux, float uy, float ur, int tuner)
{
    const float cx = PX(p, ux), cy = PY(p, uy), r = ur * p->k;
    for (int i = 0; i < 16; i++) {
        const float a = (float)i * 0.3926991f, c = sinf(a), s = -cosf(a);
        ui_line(cx + c * r * 1.18f, cy + s * r * 1.18f, cx + c * r * 1.36f, cy + s * r * 1.36f, 1.4f,
                i == tuner ? UI_GREEN_HI : ui_alpha(k_print, 0.55f));
    }
    ui_circle(cx, cy, r, k_case[1]);
    ui_ring(cx, cy, r, r, 0, 1.5f, ui_alpha(UI_GREEN, 0.75f));
    ui_circle(cx, cy, r * 0.78f, k_case[0]);
    const float a = (float)(tuner < 0 ? 0 : tuner) * 0.3926991f, c = sinf(a), s = -cosf(a);
    ui_line(cx + c * r * 0.35f, cy + s * r * 0.35f, cx + c * r * 0.9f, cy + s * r * 0.9f, 3 * p->k, UI_GREEN_HI);
}

/* A pedal: a metal plate with its rubber dots, under it what it's bound to and its name */
static void pedal(const Pan *p, const SbcBox *b, const char *v)
{
    /* the slide step's, the brake's, the accelerator's: the edge, and the
     * dots (x, y, radius) */
    static const float k_plate[3][12] = {{-34, 0, 26, 0, 36, 46, 38, 94, -22, 94, -30, 46},
                                         {-32, 0, 32, 0, 33, 46, 32, 94, -32, 94, -33, 46},
                                         {-32, -4, 34, -4, 37, 46, 34, 96, -34, 96, -36, 46}};
    static const float k_dot[3][8][3] = {
        {{-2, 16, 9}, {-16, 30, 4}, {16, 30, 4}, {3, 47, 9}, {-10, 63, 4}, {20, 63, 4}, {7, 78, 9}},
        {{-13, 18, 8}, {13, 18, 8}, {-13, 47, 8}, {13, 47, 8}, {-13, 76, 8}, {13, 76, 8}},
        {{0, 14, 9}, {-19, 30, 4}, {19, 30, 4}, {0, 46, 9}, {-19, 62, 4}, {19, 62, 4}, {0, 78, 9}}};
    const int n = b->input - ISB_SLIDE;
    const float cx = b->x + b->w * 0.5f, k = p->k;
    float u[12];
    for (int i = 0; i < 6; i++) {
        u[i * 2] = cx + k_plate[n][i * 2];
        u[i * 2 + 1] = b->y + 4 + k_plate[n][i * 2 + 1];
    }
    shape(p, u, 6, (UiColor){0xB4, 0xC0, 0xB0, 0xFF}, (UiColor){0x56, 0x62, 0x54, 0xFF}, UI_GREEN);
    for (int i = 0; i < 8 && k_dot[n][i][2] > 0; i++) {
        ui_circle(PX(p, cx + k_dot[n][i][0]), PY(p, b->y + 4 + k_dot[n][i][1]), k_dot[n][i][2] * k, k_hole);
    }
    if (v[0]) {
        words(PX(p, cx), PY(p, b->y + 111), 0.5f, v, 15 * k, UI_FONT_BOLD, UI_GREEN, b->w * k);
    }
    words(PX(p, cx), PY(p, b->y + (v[0] ? 130 : 118)), 0.5f, sbc_input_label(b->input), 11 * k, UI_FONT_BOLD, k_print,
          b->w * k);
}

/* What's beside the pedals and isn't the controller's: a dark plate */
static void plate(const Pan *p, float ux, float uy, float uw, float uh)
{
    const float k = p->k;
    ui_round(PX(p, ux), PY(p, uy), uw * k, uh * k, 10 * k, ui_alpha((UiColor){0x04, 0x0A, 0x03, 0xFF}, 0.85f));
    ui_round_outline(PX(p, ux), PY(p, uy), uw * k, uh * k, 10 * k, 1.2f, UI_GREEN_DIM);
}

/* This panel over the game, as a television with its blocks on it */
static void screen(const Pan *p, const SbcBox *b, const char *v)
{
    const float k = p->k, cx = b->x + b->w * 0.5f, x = PX(p, cx - 46), y = PY(p, b->y + 16);
    plate(p, b->x, b->y, b->w, b->h);
    ui_round(x, y, 92 * k, 58 * k, 6 * k, k_hole);
    ui_round_outline(x, y, 92 * k, 58 * k, 6 * k, 1.6f, UI_GREEN);
    ui_line(PX(p, cx - 18), y + 66 * k, PX(p, cx + 18), y + 66 * k, 3 * k, UI_GREEN);
    for (int i = 0; i < 3; i++) {
        ui_round_outline(x + (10 + (float)i * 25) * k, y + 12 * k, 22 * k, 22 * k, 3 * k, 1.2f, UI_GREEN_DIM);
    }
    ui_round_outline(x + 30 * k, y + 39 * k, 32 * k, 10 * k, 3 * k, 1.2f, UI_GREEN_DIM);
    words(PX(p, cx), PY(p, b->y + (v[0] ? 104 : 116)), 0.5f, sbc_input_label(b->input), 13 * k, UI_FONT_BOLD, k_print,
          (b->w - 16) * k);
    if (v[0]) {
        words(PX(p, cx), PY(p, b->y + 130), 0.5f, v, 16 * k, UI_FONT_BOLD, UI_GREEN, (b->w - 16) * k);
    }
}

/* One of the five switches: its slot, leaning, its name and what it's bound to */
static void toggle(const Pan *p, const SbcBox *b, bool up, const char *v)
{
    const float k = p->k, cx = PX(p, b->x + 14), cy = PY(p, b->y + b->h * 0.5f), tx = PX(p, b->x + 60);
    const float dx = 6 * k, dy = 9 * k, s = up ? 1 : -1;
    ui_line(cx - dx * 1.6f, cy + dy * 1.6f, cx + dx * 1.6f, cy - dy * 1.6f, 19 * k, ui_alpha(UI_GREEN_DIM, 0.55f));
    ui_line(cx - dx * 1.5f, cy + dy * 1.5f, cx + dx * 1.5f, cy - dy * 1.5f, 16 * k, k_hole);
    if (up) {
        ui_glow(cx + dx, cy - dy, 20 * k, ui_alpha(UI_GREEN, 0.7f));
    }
    ui_line(cx, cy, cx + dx * s, cy - dy * s, 6 * k, k_print);
    ui_circle(cx + dx * s, cy - dy * s, 6 * k, up ? UI_GREEN_HI : UI_WHITE);
    words(tx, PY(p, b->y + (v[0] ? 14 : 24)), 0.5f, k_printed[b->input], 9.3f * k, UI_FONT_BOLD, k_print, 60 * k);
    if (v[0]) {
        words(tx, PY(p, b->y + 38), 0.5f, v, 14 * k, UI_FONT_BOLD, UI_GREEN, 58 * k);
    }
}

/* the red buttons: the rest are green */
static bool is_red(int in)
{
    return in == ISB_MAIN_WEAPON || in == ISB_LOCK_ON || in == ISB_EJECT || in == ISB_START ||
           (in >= ISB_COMM1 && in <= ISB_COMM5);
}

void sbc_draw(float x, float y, float w, int sel, const uint8_t *lights, SbcValueFn value, uint8_t switches, int gear,
              int tuner)
{
    const Pan pan = {x, y, w / 1000.0f}, *p = &pan;
    const float k = pan.k;
    block(p, 0, 0, 300, 420);
    block(p, 310, 0, 380, 420);
    block(p, 700, 0, 300, 420);
    block(p, 250, 434, 500, 164);
    /* the left block */
    const UiColor ink = ui_alpha(k_print, 0.55f), none = {0};
    print(p, 26, 15, "GEAR LEVER", UI_ALIGN_LEFT);
    print(p, 274, 15, "LEFT BLOCK", UI_ALIGN_RIGHT);
    print(p, 205, 30, "SIGHT CHANGE", UI_ALIGN_CENTER);
    print(p, 20, 286, "TOGGLE SWITCHES", UI_ALIGN_LEFT);
    ui_line(PX(p, 9), PY(p, 282), PX(p, 291), PY(p, 282), 1.0f, ui_alpha(UI_GREEN_DIM, 0.7f));
    gears(p, gear, lights);
    lever(p, 205, 112, 62, 68, 240);
    /* the center block */
    print(p, 336, 15, "COMMUNICATION BUTTONS", UI_ALIGN_LEFT);
    print(p, 330, 118, "TUNER", UI_ALIGN_LEFT);
    print(p, 330, 129, "DIAL", UI_ALIGN_LEFT);
    print(p, 672, 246, "CENTER BLOCK", UI_ALIGN_RIGHT);
    print(p, 336, 397, "WEAPON CONTROLS", UI_ALIGN_LEFT);
    {
        const float cut[8] = {319, 268, 560, 268, 586, 242, 681, 242};
        for (int i = 0; i < 3; i++) {
            ui_line(PX(p, cut[i * 2]), PY(p, cut[i * 2 + 1]), PX(p, cut[i * 2 + 2]), PY(p, cut[i * 2 + 3]), 1.0f,
                    ui_alpha(UI_GREEN_DIM, 0.7f));
        }
    }
    dial(p, 413, 146, 36, tuner);
    /* the right block */
    print(p, 726, 15, "RIGHT", UI_ALIGN_LEFT);
    print(p, 726, 26, "BLOCK", UI_ALIGN_LEFT);
    octagon(p, 800, 135, 68, 104, 30, none, none, ink);
    ui_line(PX(p, 709), PY(p, 264), PX(p, 899), PY(p, 264), 1.0f, ui_alpha(UI_GREEN_DIM, 0.7f));
    lever(p, 800, 108, 50, 56, 208);
    for (int i = 0; i < NBOX; i++) {
        const SbcBox *b = &k_boxes[i];
        const int in = b->input, d = way_of(in);
        const float bx = PX(p, b->x), by = PY(p, b->y), bw = b->w * k, bh = b->h * k;
        const float cx = bx + bw / 2, cy = by + bh / 2;
        /* (with no lights known all of them half lit; a lever's have none) */
        const float lit = !lights ? 0.35f : b->light >= 0 ? lights[b->light] / 15.0f : 0.12f;
        const bool on = i == sel;
        char v[96] = "";
        if (value) {
            value(in, true, v, sizeof(v));
        }
        if (on) {
            ui_glow(cx, cy, fmaxf(bw, bh) * 0.9f, ui_alpha(UI_GREEN, 0.45f));
        }
        if (d >= 0) {
            way(bx, by, bw, bh, d, v, k);
        } else if (ISB_IS_SWITCH(in)) {
            toggle(p, b, switches >> (in - ISB_FILTER) & 1, v);
        } else if (in >= ISB_SLIDE && in <= ISB_ACCEL) {
            pedal(p, b, v);
        } else if (in == ISB_PANEL) {
            screen(p, b, v);
        } else if (in == ISB_SIGHT_CHANGE || in == ISB_LOCK_ON) {
            /* the sight's stick; the round button */
            const UiColor c = is_red(in) ? button_color(true, lit) : k_case[1];
            ui_circle(cx, cy, bw / 2 + 2 * k, k_hole);
            ui_circle(cx, cy, bw / 2, c);
            ui_ring(cx, cy, bw / 2, bw / 2, 0, 1.2f, is_red(in) ? ui_mix(c, UI_WHITE, 0.25f) : UI_GREEN);
            bound(cx, cy, v, 13 * k, bw - 6 * k);
        } else if (in == ISB_SUB_WEAPON) {
            /* the trigger, in front of the lever's neck */
            const float u[10] = {b->x + 2, b->y + 6, b->x + 40, b->y + 2, b->x + 36, b->y + 38,
                                 b->x + 16, b->y + 42, b->x + 4, b->y + 30};
            shape(p, u, 5, k_case[0], k_case[1], UI_GREEN);
            bound(cx, cy, v, 13 * k, bw - 10 * k);
        } else {
            if (in == ISB_EJECT) {
                stripes(p, b->x, b->y, b->w, b->h);
            }
            const float m = in == ISB_EJECT ? 15 * k : 0;
            button(bx + m, by + m, bw - 2 * m, bh - 2 * m, is_red(in), lit, k);
            bound(cx, cy, v, 14 * k, bw - 2 * m - 4 * k);
            if (in >= ISB_COMM1 && in <= ISB_COMM5) {
                const char n[2] = {(char)('1' + in - ISB_COMM1), 0};
                words(cx, by - 7 * k, 1, n, 10.5f * k, UI_FONT_BOLD, k_print, bw);
            } else if (in != ISB_MAIN_WEAPON) {
                words(cx, by - 7 * k, 1, k_printed[in], 10.5f * k, UI_FONT_BOLD, k_print, bw + 7 * k);
            }
        }
        if (on) {
            ui_round_outline(bx - 3 * k, by - 3 * k, bw + 6 * k, bh + 6 * k, 6 * k, 3.0f, UI_GREEN_HI);
        }
    }
    /* the one framed, in words that read from afar (none: whose controller it is) */
    plate(p, 0, 436, 236, 160);
    const int in = sel >= 0 && sel < NBOX ? k_boxes[sel].input : -1;
    char v[96] = "";
    if (in >= 0 && value) {
        value(in, false, v, sizeof(v));
    }
    words(PX(p, 118), PY(p, v[0] ? 478 : 516), 0.5f, in >= 0 ? sbc_input_label(in) : T(S_KIND_SBC), 24 * k,
          UI_FONT_BOLD, in >= 0 ? UI_WHITE : k_print, 220 * k);
    if (v[0]) {
        words(PX(p, 118), PY(p, 550), 0.5f, v, 24 * k, UI_FONT_BOLD, UI_GREEN_HI, 220 * k);
    }
}
