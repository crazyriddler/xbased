/*
 * xbased native core — a USB keyboard (HID, the boot keyboard's fixed
 * report) in a slot of player 1's controller (slots=, #939), for the
 * titles linked with the XDK's keyboard library, such as Phantasy Star
 * Online. On the console it goes in a controller's port through an adapter;
 * the title looks for it in the ports and in their slots alike.
 *
 * The library asks each input device for its XID descriptor first and goes
 * on with the boot protocol when it's refused: SET_PROTOCOL 0, SET_IDLE 0,
 * then the 8-byte report on interrupt IN 1: the modifiers' bits, a byte
 * unused, and up to six keys as their HID usages. The title makes the
 * letters of them itself, with its own layout.
 *
 * What's held comes from the front end (nc_kbd_set) by usage, which SDL's
 * scancodes are.
 */
#include "native/dev/usb.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define EP_IN     1
#define REPORT    8
#define MODIFIERS 0xE0      /* the usages of the eight, from left Ctrl to the right GUI key */
#define MOD_LALT  0x04
#define MOD_GUI   0x88
#define KEY_FIRST 0x04      /* A; 1 to 3 are the keyboard's errors */
#define KEY_LAST  0xA4

static const uint8_t k_dev_desc[18] = {
    18, 1, 0x10, 0x01,      /* USB 1.1 */
    0, 0, 0, 8,             /* class in the interface; endpoint 0: 8 bytes */
    0x5e, 0x04, 0x0b, 0x00, /* Microsoft, Natural Keyboard Elite (045e:000b) */
    0x00, 0x01, 1, 2, 0, 1,
};

/* the boot keyboard's report (HID 1.11, appendix B.1) */
static const uint8_t k_report_desc[63] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};

#define HID_DESC 9, 0x21, 0x10, 0x01, 0, 1, 0x22, sizeof(k_report_desc), 0
static const uint8_t k_hid_desc[9] = {HID_DESC};
static const uint8_t k_cfg_desc[34] = {
    9, 2, 34, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 3, 1, 1, 0,          /* HID, boot interface, keyboard */
    HID_DESC,
    7, 5, 0x80 | EP_IN, 0x03, REPORT, 0, 10,
};

static const char *const k_strings[] = {"xbased", "USB Keyboard"};

typedef struct Kbd {
    NcUsbDev dev;
    uint8_t protocol, idle;
    uint8_t last[REPORT];               /* the report last sent, and the reload count then */
    bool sent;
    unsigned epoch;
} Kbd;

static Kbd *g_kbd;                      /* the run's (the machine's threads) */
static bool g_on;                       /* one plugged in (the window's thread asks) */
static unsigned g_epoch;                /* a savestate loaded: the next poll reports */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_now[REPORT];           /* what's held, as the report gives it (g_lock) */

bool nc_kbd_on(void)
{
    return __atomic_load_n(&g_on, __ATOMIC_ACQUIRE);
}

void nc_kbd_resend(void)
{
    __atomic_add_fetch(&g_epoch, 1, __ATOMIC_RELAXED);
}

void nc_kbd_set(const bool *down)
{
    uint8_t r[REPORT] = {0};
    pthread_mutex_lock(&g_lock);
    for (int i = 0; down && i < 8; i++) {
        r[0] |= (uint8_t)(down[MODIFIERS + i] << i);
    }
    /* (with Alt or the Windows key a key is the window's or the system's:
     * Alt+Enter, Alt+Tab) */
    if (down && !(r[0] & (MOD_LALT | MOD_GUI))) {
        int n = 2;
        for (int i = 2; i < REPORT; i++) {
            if (g_now[i] && down[g_now[i]]) {
                r[n++] = g_now[i];      /* held since before: in the order they were pressed */
            }
        }
        for (int u = KEY_FIRST; u <= KEY_LAST && n < REPORT; u++) {
            if (down[u] && !memchr(r + 2, u, REPORT - 2)) {
                r[n++] = (uint8_t)u;
            }
        }
    }
    memcpy(g_now, r, REPORT);
    pthread_mutex_unlock(&g_lock);
}

static void report(uint8_t r[REPORT])
{
    pthread_mutex_lock(&g_lock);
    memcpy(r, g_now, REPORT);
    pthread_mutex_unlock(&g_lock);
}

static int kbd_control(NcUsbDev *d, const uint8_t *s, uint8_t *data, int len)
{
    Kbd *k = (Kbd *)d;
    const uint16_t value = nc_rd16(s + 2);
    switch ((s[0] << 8) | s[1]) {
    case 0x8106: /* GET_DESCRIPTOR, the interface's: HID, report */
        if (value == 0x2100 || value == 0x2200) {
            const bool hid = value == 0x2100;
            const int n = MIN(len, (int)(hid ? sizeof(k_hid_desc) : sizeof(k_report_desc)));
            memcpy(data, hid ? k_hid_desc : k_report_desc, (size_t)n);
            return n;
        }
        return NC_USB_STALL;
    case 0xA101: /* GET_REPORT, input */
        if (value == 0x0100) {
            uint8_t r[REPORT];
            report(r);
            memcpy(data, r, (size_t)MIN(len, REPORT));
            return MIN(len, REPORT);
        }
        return NC_USB_STALL;
    case 0xA102: /* GET_IDLE */
        data[0] = k->idle;
        return 1;
    case 0xA103: /* GET_PROTOCOL */
        data[0] = k->protocol;
        return 1;
    case 0x2109: /* SET_REPORT, output: its three lights */
        return value == 0x0200 ? 0 : NC_USB_STALL;
    case 0x210A: /* SET_IDLE: it reports changes only, as at 0 */
        k->idle = (uint8_t)(value >> 8);
        return 0;
    case 0x210B: /* SET_PROTOCOL: both have the boot report's form here */
        k->protocol = (uint8_t)value;
        return 0;
    default:
        return NC_USB_STALL;            /* the XID descriptor (C1 06) among them */
    }
}

static int kbd_data(NcUsbDev *d, bool in, int ep, uint8_t *buf, int len)
{
    Kbd *k = (Kbd *)d;
    if (!in || ep != EP_IN) {
        return NC_USB_STALL;
    }
    uint8_t r[REPORT];
    report(r);
    const unsigned epoch = __atomic_load_n(&g_epoch, __ATOMIC_RELAXED);
    if (k->sent && k->epoch == epoch && !memcmp(r, k->last, REPORT)) {
        return NC_USB_NAK;
    }
    if (!k->sent) {
        nc_log("xbased-native-usb", "keyboard: polled");
    }
    memcpy(k->last, r, REPORT);
    k->sent = true;
    k->epoch = epoch;
    memcpy(buf, r, (size_t)MIN(len, REPORT));
    return MIN(len, REPORT);
}

static void kbd_reset(NcUsbDev *d)
{
    Kbd *k = (Kbd *)d;
    k->protocol = 1;
    k->idle = 0;
    k->sent = false;
}

NcUsbDev *nc_kbd_new(void)
{
    Kbd *k = g_kbd ? NULL : calloc(1, sizeof(*k));
    if (!k) {
        return NULL;
    }
    k->dev.name = "keyboard";
    k->dev.dev_desc = k_dev_desc;
    k->dev.dev_desc_len = sizeof(k_dev_desc);
    k->dev.cfg_desc = k_cfg_desc;
    k->dev.cfg_desc_len = sizeof(k_cfg_desc);
    k->dev.strings = k_strings;
    k->dev.nstrings = 2;
    k->dev.control = kbd_control;
    k->dev.data = kbd_data;
    k->dev.reset = kbd_reset;
    k->dev.pending_addr = -1;
    k->protocol = 1;
    g_kbd = k;
    nc_kbd_set(NULL);
    __atomic_store_n(&g_on, true, __ATOMIC_RELEASE);
    return &k->dev;
}

/* The run's end (ohci.c nc_dev_ohci_end) */
void nc_kbd_end(void)
{
    __atomic_store_n(&g_on, false, __ATOMIC_RELEASE);
    free(g_kbd);
    g_kbd = NULL;
}
