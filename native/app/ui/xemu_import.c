/*
 * xbased front end — xemu's saves brought in (xemu_import.h).
 *
 * xemu.toml's [sys.files] names the files: bootrom_path (the MCPX 1.0 boot
 * ROM), flashrom_path (the BIOS), eeprom_path (the EEPROM, default beside
 * xemu.toml) and hdd_path (the hard disk: qcow2, or raw). The disk's E:
 * partition is FATX; its UDATA and TDATA trees are copied into the hard
 * disk folder's Partition1, then re-signed:
 *
 * Games sign with XAPI's XCalculateSignature: roamable = HMAC-SHA1(title
 * key, data), the title key being HMAC-SHA1(certificate key, the XBE
 * certificate's signature key)[0:16]; locked to the console = HMAC-SHA1(HD
 * key, roamable). Downloaded content's ContentMeta.xbx: HMAC-SHA1(HMAC-SHA1
 * (HD key, title id), its header). xbased's kernel signs as a console whose
 * title keys are zero and whose HD key is its EEPROM's (native/kernel/ex.c,
 * nc_kernel_set_hd_key). A signature is looked for where games put it (the
 * start, 4, the end, the end before padding, a .sig file beside) and
 * replaced only when it checks with xemu's keys. Every game has its own
 * places, so a file whose signatures aren't found (or its header's alone,
 * with others over it perhaps) stays as it was, and the kernel accepts it as
 * the game checks it (native/kernel/save_sig.c), by the note each title
 * brought in gets (note_saves).
 *
 * The certificate key comes from the BIOS's 2BL (RC4 under the boot ROM's
 * key at 0x1A5; the 24 KiB below the flash's last 512 bytes), found by the
 * EEPROM key before it (its HMAC midstates), and isn't kept; the HD key, in
 * the note, from the EEPROM's encrypted section.
 */
#include "native/app/ui/xemu_import.h"
#include "native/app/ui/config.h"
#include "native/app/ui/library.h"
#include "native/kernel/host_name.h"
#include "native/kernel/save_mac.h"
#include "native/kernel/save_sig.h"
#include "native/kernel/xc_crypto.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <sys/utime.h>
#else
#include <utime.h>
#endif

/* raw deflate, for a qcow2 image's compressed clusters */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#define E_OFFSET 0xABE80000ull      /* the E: partition (Partition1) on the disk */
#define E_SIZE 0x1312D6000ull
#define MAX_FILE (128u << 20)
/* A console's E:\UDATA holds a folder per game it ever saved: a well-used
 * one had more than 512 (#721), and the titles past the list were copied
 * but never re-signed. */
#define MAX_TITLES 4096
#define MAX_FILES 32768

static uint32_t rd32le(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64be(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

static uint32_t rd32be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* ------------------------------------------------------------ the keys */

/* The retail and debug kernels' EEPROM keys by their HMAC-SHA1 midstates
 * (inner, outer), as xemu's hw/xbox/eeprom_generation.c gives them. */
static const uint32_t k_eeprom_keys[][2][5] = {
    {{0x72127625, 0x336472B9, 0xBE609BEA, 0xF55E226B, 0x99958DAC},
     {0x76441D41, 0x4DE82659, 0x2E8EF85E, 0xB256FACA, 0xC4FE2DE8}},
    {{0x39B06E79, 0xC9BD25E8, 0xDBC6B498, 0x40B4389D, 0x86BBD7ED},
     {0x9B49BED3, 0x84B430FC, 0x6B8749CD, 0xEBFE5FE5, 0xD96E7393}},
    {{0x8058763A, 0xF97D4E0E, 0x865A9762, 0x8A3D920D, 0x08995B2C},
     {0x01075307, 0xA2F1E037, 0x1186EEEA, 0x88DA9992, 0x168A5609}},
    {{0x85F9E51A, 0xE04613D2, 0x6D86A50C, 0x77C32E3C, 0x4BD717A4},
     {0x5D7A9C6B, 0xE1922BEB, 0xB82CCDBC, 0x3137AB34, 0x486B52B3}},
};
#define N_EEPROM_KEYS (sizeof(k_eeprom_keys) / sizeof(k_eeprom_keys[0]))

static void hmac_mid(unsigned key, const uint8_t *data, size_t len, uint8_t out[20])
{
    NcSha1 s;
    uint8_t inner[20];
    nc_sha1_init(&s);
    memcpy(s.h, k_eeprom_keys[key][0], sizeof(s.h));
    s.len = 64;
    nc_sha1_update(&s, data, len);
    nc_sha1_final(&s, inner);
    nc_sha1_init(&s);
    memcpy(s.h, k_eeprom_keys[key][1], sizeof(s.h));
    s.len = 64;
    nc_sha1_update(&s, inner, sizeof(inner));
    nc_sha1_final(&s, out);
}

/* The HD key in an EEPROM image's encrypted section; false: it checks with
 * none of the keys (kept in the clear). */
static bool eeprom_hd_key(const uint8_t *e, uint8_t key[16])
{
    for (unsigned k = 0; k < N_EEPROM_KEYS; k++) {
        uint8_t seed[20], plain[0x1C], hash[20];
        hmac_mid(k, e, 20, seed);
        memcpy(plain, e + 20, sizeof(plain));
        NcRc4 r;
        nc_rc4_key(&r, seed, sizeof(seed));
        nc_rc4_crypt(&r, plain, sizeof(plain));
        hmac_mid(k, plain, sizeof(plain), hash);
        if (!memcmp(hash, e, 20)) {
            memcpy(key, plain + 8, 16);
            return true;
        }
    }
    return false;
}

/* The certificate key in a BIOS for the MCPX 1.0 boot ROM. */
static bool bios_cert_key(const uint8_t *mcpx, size_t mn, const uint8_t *flash, size_t fn, uint8_t key[16])
{
    enum { BL_SIZE = 0x6000, BL_END = 0x200, RC4_AT = 0x1A5 };
    if (mn != 512 || fn < BL_SIZE + BL_END) {
        return false;
    }
    uint8_t *bl = malloc(BL_SIZE);
    if (!bl) {
        return false;
    }
    memcpy(bl, flash + fn - BL_END - BL_SIZE, BL_SIZE);
    NcRc4 r;
    nc_rc4_key(&r, mcpx + RC4_AT, 16);
    nc_rc4_crypt(&r, bl, BL_SIZE);
    bool found = false;
    for (size_t off = 0; off + 48 <= BL_SIZE && !found; off++) {
        uint8_t pad[64];
        memset(pad, 0x36, sizeof(pad));
        for (int i = 0; i < 16; i++) {
            pad[i] ^= bl[off + i];
        }
        NcSha1 s;
        nc_sha1_init(&s);
        nc_sha1_update(&s, pad, sizeof(pad));      /* one block: s.h is the midstate */
        for (unsigned k = 0; k < N_EEPROM_KEYS; k++) {
            if (!memcmp(s.h, k_eeprom_keys[k][0], sizeof(s.h))) {
                memcpy(key, bl + off + 16, 16);
                found = true;
                break;
            }
        }
    }
    free(bl);
    return found;
}

/* SHA-1 of the MCPX 1.0 boot ROM's RC4 key (its bytes 0x1A5-0x1B4), the
 * boot ROM xemu runs: a boot ROM without it opens no BIOS here. */
static const uint8_t k_mcpx10_key_sha1[20] = {0xd9, 0xff, 0xec, 0xb1, 0xda, 0x78, 0xa4, 0x02, 0xe1, 0x1d,
                                              0xde, 0x3e, 0x98, 0x52, 0x65, 0x20, 0x87, 0x4d, 0x83, 0xef};

/* A 512-byte boot ROM's RC4 key the MCPX 1.0's */
static bool is_mcpx10(const uint8_t *mcpx)
{
    uint8_t h[20];
    NcSha1 sh;
    nc_sha1_init(&sh);
    nc_sha1_update(&sh, mcpx + 0x1A5, 16);
    nc_sha1_final(&sh, h);
    return !memcmp(h, k_mcpx10_key_sha1, sizeof(h));
}

/* The certificate key from xemu's boot ROM and BIOS (paths from its
 * xemu.toml, "" not named); none: why, for the log and the message. The
 * key is the same on every retail Xbox, in the 2BL of an Xbox v1.0's own
 * BIOS and of most modified ones (Complex 4627); an Xbox v1.1 or later's
 * own BIOS (kernels 4817 to 5838) has its 2BL opened by a flash loader
 * under the MCPX 1.1's key instead, and can't be read with the MCPX 1.0's,
 * and some modified ones that boot in xemu keep no key there (EvoX M8,
 * #776). */
static bool cert_from_files(const char *mcpxp, const char *flashp, uint8_t key[16], char *why, size_t wn)
{
    why[0] = 0;
    /* the files by their names (the message shows it; the log has xemu.toml's paths) */
    const char *ms = strrchr(mcpxp, '/'), *mb = strrchr(mcpxp, '\\');
    const char *fs = strrchr(flashp, '/'), *fb = strrchr(flashp, '\\');
    const char *mname = (mb > ms ? mb : ms) ? (mb > ms ? mb : ms) + 1 : mcpxp;
    const char *fname = (fb > fs ? fb : fs) ? (fb > fs ? fb : fs) + 1 : flashp;
    if (!mcpxp[0]) {
        snprintf(why, wn, "xemu.toml names no boot ROM (bootrom_path)");
        return false;
    }
    if (!flashp[0]) {
        snprintf(why, wn, "xemu.toml names no BIOS (flashrom_path)");
        return false;
    }
    size_t mn = 0, fn = 0;
    uint8_t *mcpx = SDL_LoadFile(mcpxp, &mn);
    uint8_t *flash = mcpx ? SDL_LoadFile(flashp, &fn) : NULL;
    bool ok = false;
    if (!mcpx) {
        snprintf(why, wn, "the boot ROM %s can't be read", mname);
    } else if (!flash) {
        snprintf(why, wn, "the BIOS %s can't be read", fname);
    } else if (mn != 512) {
        snprintf(why, wn, "the boot ROM %s is %zu bytes, not the 512 of the MCPX 1.0 boot ROM", mname, mn);
    } else {
        if (!is_mcpx10(mcpx)) {
            snprintf(why, wn, "the boot ROM %s isn't the MCPX 1.0 one xemu uses (an MCPX 1.1 or a damaged dump)", mname);
        } else if (fn < 0x40000) {
            snprintf(why, wn, "the BIOS %s is %zu bytes, less than a BIOS's 256 KiB", fname, fn);
        } else if (!(ok = bios_cert_key(mcpx, mn, flash, fn, key))) {
            snprintf(why, wn,
                     "the BIOS %s has no key where the MCPX 1.0 boot ROM opens it (an Xbox v1.1 or later's own BIOS, "
                     "kernels 4817 to 5838, and some modified ones such as EvoX M8 have none there; an Xbox v1.0's own "
                     "BIOS or Complex 4627 has, the key is the same on every Xbox)",
                     fname);
        }
    }
    SDL_free(mcpx);
    SDL_free(flash);
    return ok;
}

/* The certificate key from a BIOS and the MCPX 1.0 boot ROM put in the
 * folder of a folder import (#487): an Xbox's saves, or an Xbox 360's of
 * its original Xbox games (they sign as an Xbox does), are signed with it,
 * not with xbased's zero key. Found by their contents, not their names: the
 * boot ROM a 512-byte file holding the MCPX 1.0's RC4 key, the BIOS a file
 * of 256 KiB to 1 MiB whose 2BL opens with it. Their paths into mcpxp and
 * flashp; none: why, if the folder has a boot ROM that isn't one (a .bin or
 * .rom of 512 bytes) or a BIOS that doesn't open, "" if it has neither. */
static bool cert_from_folder(const char *dir, char *mcpxp, size_t mpn, char *flashp, size_t fpn, uint8_t key[16],
                             char *why, size_t wn)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    uint8_t *mcpx = NULL;
    bool ok = false;
    why[0] = 0;
    char other[300] = "", bios[300] = "", boot[300] = "";  /* a 512-byte .bin / .rom not the MCPX 1.0's;
                                                              a BIOS tried; the boot ROM's name */
    for (int pass = 0; pass < 2 && !ok; pass++) {
        for (int i = 0; names && i < n && !ok && (pass == 0 ? !mcpx : mcpx != NULL); i++) {
            char p[1300];
            snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
            SDL_PathInfo pi;
            if (!SDL_GetPathInfo(p, &pi) || pi.type != SDL_PATHTYPE_FILE ||
                (pass == 0 ? pi.size != 512 : pi.size < 0x40000 || pi.size > 0x100000)) {
                continue;
            }
            size_t len = 0;
            uint8_t *d = SDL_LoadFile(p, &len);
            if (d && pass == 0 && len == 512 && is_mcpx10(d)) {
                mcpx = d;
                snprintf(mcpxp, mpn, "%s", p);
                snprintf(boot, sizeof(boot), "%s", names[i]);
                continue;
            }
            const char *ext = strrchr(names[i], '.');
            if (d && pass == 0 && ext && (!SDL_strcasecmp(ext, ".bin") || !SDL_strcasecmp(ext, ".rom"))) {
                snprintf(other, sizeof(other), "%s", names[i]);
            }
            if (d && pass == 1 && bios_cert_key(mcpx, 512, d, len, key)) {
                snprintf(flashp, fpn, "%s", p);
                ok = true;
            } else if (d && pass == 1) {
                snprintf(bios, sizeof(bios), "%s", names[i]);
            }
            SDL_free(d);
        }
    }
    if (!ok && mcpx && bios[0]) {
        snprintf(why, wn,
                 "the BIOS %s in the folder has no key where the MCPX 1.0 boot ROM opens it (an Xbox v1.1 or later's "
                 "own BIOS, kernels 4817 to 5838, and some modified ones such as EvoX M8 have none there; an Xbox "
                 "v1.0's own BIOS or Complex 4627 has, the key is the same on every Xbox)", bios);
    } else if (!ok && mcpx) {
        snprintf(why, wn, "no BIOS of 256 KiB to 1 MiB in the folder beside the boot ROM %s", boot);
    } else if (!ok && other[0]) {
        snprintf(why, wn, "the boot ROM %s in the folder isn't the MCPX 1.0 one (an MCPX 1.1 or a damaged dump)",
                 other);
    }
    SDL_free(mcpx);
    SDL_free(names);
    return ok;
}

/* xbased's kernel's HD key for the EEPROM it keeps as <hdd>/eeprom.bin (ex.c):
 * its encrypted section's; for an image that kept the section in the clear,
 * its bytes 0x36-0x45; before its first run, the one it will be made with. */
static void native_hd_key(const char *hdd, uint8_t key[16])
{
    static const uint8_t legacy[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00,
                                       0x00, 0x01};
    char p[1100];
    snprintf(p, sizeof(p), "%s/eeprom.bin", hdd);
    size_t n = 0;
    uint8_t *e = SDL_LoadFile(p, &n);
    if (!e || n < 0x46) {
        memcpy(key, legacy, 16);
    } else if (!eeprom_hd_key(e, key)) {
        memcpy(key, e + 0x36, 16);
    }
    SDL_free(e);
}

/* A console's MAC address: its EEPROM image's bytes 0x40-0x45 (in the clear). */
static bool eeprom_mac(const uint8_t *e, size_t n, uint8_t mac[6])
{
    if (!e || n < 0x46) {
        return false;
    }
    memcpy(mac, e + 0x40, 6);
    return true;
}

/* xbased's kernel's MAC address (ex.c): its eeprom.bin's; before its first
 * run, the one it will be made with, planned here as <hdd>/eeprom.mac (12
 * hex digits) if it isn't yet: one at random in Microsoft's 00:50:F2 block,
 * as the kernel picks them. */
static void native_mac(const char *hdd, uint8_t mac[6])
{
    char p[1100];
    snprintf(p, sizeof(p), "%s/eeprom.bin", hdd);
    size_t n = 0;
    uint8_t *e = SDL_LoadFile(p, &n);
    const bool have = eeprom_mac(e, n, mac);
    SDL_free(e);
    if (have) {
        return;
    }
    snprintf(p, sizeof(p), "%s/eeprom.mac", hdd);
    char *s = SDL_LoadFile(p, &n);
    unsigned v[6];
    bool planned = s && n >= 12 && sscanf(s, "%2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6;
    for (int i = 0; i < 12 && planned; i++) {
        planned = isxdigit((unsigned char)s[i]);
    }
    SDL_free(s);
    if (planned && !(v[0] & 1)) {
        for (int i = 0; i < 6; i++) {
            mac[i] = (uint8_t)v[i];
        }
        return;
    }
    const Uint32 r = SDL_rand_bits();
    const uint8_t m[6] = {0x00, 0x50, 0xF2, (uint8_t)(r >> 16), (uint8_t)(r >> 8), (uint8_t)r};
    memcpy(mac, m, 6);
    char t[16];
    snprintf(t, sizeof(t), "%02X%02X%02X%02X%02X%02X\n", m[0], m[1], m[2], m[3], m[4], m[5]);
    SDL_CreateDirectory(hdd);
    SDL_SaveFile(p, t, strlen(t));
}

/* ------------------------------------------------------------ the disk */

typedef struct Disk {
    SDL_IOStream *io;
    bool qcow;
    int cbits;                  /* qcow2: cluster bits */
    uint64_t *l1;
    uint32_t l1n;
    struct {
        uint64_t off;
        uint64_t *t;
    } l2c[16];
    unsigned l2next;
    uint8_t *cl, *zbuf;         /* a cluster's bytes; a compressed one's */
    uint64_t size;              /* the disk's bytes (qcow2: as the guest sees it) */
    char err[200];
} Disk;

static bool io_at(SDL_IOStream *io, uint64_t off, void *buf, size_t n)
{
    return SDL_SeekIO(io, (Sint64)off, SDL_IO_SEEK_SET) == (Sint64)off && SDL_ReadIO(io, buf, n) == n;
}

static bool disk_open(Disk *d, const char *path)
{
    memset(d, 0, sizeof(*d));
    d->io = SDL_IOFromFile(path, "rb");
    if (!d->io) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image can't be opened (is xemu still running?): %s", path);
        return false;
    }
    uint8_t h[104];
    if (!io_at(d->io, 0, h, sizeof(h))) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is too short");
        return false;
    }
    if (memcmp(h, "QFI\xfb", 4)) {
        const Sint64 sz = SDL_GetIOSize(d->io);
        d->size = sz > 0 ? (uint64_t)sz : 0;
        return true;    /* raw */
    }
    d->qcow = true;
    d->size = rd64be(h + 24);
    const uint32_t ver = rd32be(h + 4);
    d->cbits = (int)rd32be(h + 20);
    if (ver < 2 || ver > 3 || rd64be(h + 8) || d->cbits < 9 || d->cbits > 21 || rd32be(h + 32) ||
        (ver == 3 && (rd64be(h + 72) & 0x6))) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is a qcow2 image of a kind xbased can't read "
                 "(a backing file, encryption or an external data file)");
        return false;
    }
    d->l1n = rd32be(h + 36);
    const uint64_t l1off = rd64be(h + 40);
    uint8_t *t = malloc((size_t)d->l1n * 8 + 1);
    d->l1 = malloc((size_t)d->l1n * 8 + 1);
    d->cl = malloc((size_t)1 << d->cbits);
    d->zbuf = malloc((size_t)2 << d->cbits);
    if (!t || !d->l1 || !d->cl || !d->zbuf || !io_at(d->io, l1off, t, (size_t)d->l1n * 8)) {
        free(t);
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is damaged (its L1 table)");
        return false;
    }
    for (uint32_t i = 0; i < d->l1n; i++) {
        d->l1[i] = rd64be(t + i * 8);
    }
    free(t);
    return true;
}

static void disk_close(Disk *d)
{
    if (d->io) {
        SDL_CloseIO(d->io);
    }
    free(d->l1);
    for (int i = 0; i < 16; i++) {
        free(d->l2c[i].t);
    }
    free(d->cl);
    free(d->zbuf);
}

static const uint64_t *l2_table(Disk *d, uint64_t off)
{
    for (int i = 0; i < 16; i++) {
        if (d->l2c[i].t && d->l2c[i].off == off) {
            return d->l2c[i].t;
        }
    }
    const size_t cs = (size_t)1 << d->cbits;
    unsigned slot = d->l2next++ % 16;
    if (!d->l2c[slot].t) {
        d->l2c[slot].t = malloc(cs);
    }
    uint64_t *t = d->l2c[slot].t;
    if (!t || !io_at(d->io, off, t, cs)) {
        d->l2c[slot].off = 0;
        return NULL;
    }
    for (size_t i = 0; i < cs / 8; i++) {
        t[i] = rd64be((const uint8_t *)&t[i]);
    }
    d->l2c[slot].off = off;
    return t;
}

/* A guest cluster into d->cl. */
static bool qcow_cluster(Disk *d, uint64_t gc)
{
    const size_t cs = (size_t)1 << d->cbits;
    const int l2bits = d->cbits - 3;
    const uint64_t l1i = gc >> l2bits;
    uint64_t e = 0;
    if (l1i < d->l1n && (d->l1[l1i] & 0x00FFFFFFFFFFFE00ull)) {
        const uint64_t *t = l2_table(d, d->l1[l1i] & 0x00FFFFFFFFFFFE00ull);
        if (!t) {
            return false;
        }
        e = t[gc & (((uint64_t)1 << l2bits) - 1)];
    }
    if (e & (1ull << 62)) {
        /* compressed: raw deflate, sectors from the host offset */
        const int x = 62 - (d->cbits - 8);
        const uint64_t host = e & (((uint64_t)1 << x) - 1);
        const uint64_t sectors = ((e >> x) & (((uint64_t)1 << (d->cbits - 8)) - 1)) + 1;
        size_t len = (size_t)(sectors * 512 - (host & 511));
        if (len > (2u << d->cbits)) {
            len = 2u << d->cbits;
        }
        SDL_SeekIO(d->io, (Sint64)host, SDL_IO_SEEK_SET);
        len = SDL_ReadIO(d->io, d->zbuf, len);
        const int n = stbi_zlib_decode_noheader_buffer((char *)d->cl, (int)cs, (const char *)d->zbuf, (int)len);
        if (n < 0) {
            return false;
        }
        memset(d->cl + n, 0, cs - (size_t)n);
        return true;
    }
    const uint64_t off = e & 0x00FFFFFFFFFFFE00ull;
    if (!off || (e & 1)) {
        memset(d->cl, 0, cs);
        return true;
    }
    return io_at(d->io, off, d->cl, cs);
}

static bool disk_read(Disk *d, uint64_t off, void *buf, size_t n)
{
    if (!d->qcow) {
        return io_at(d->io, off, buf, n);
    }
    const size_t cs = (size_t)1 << d->cbits;
    uint8_t *o = buf;
    while (n) {
        const uint64_t gc = off >> d->cbits;
        const size_t in = (size_t)(off & (cs - 1));
        const size_t k = n < cs - in ? n : cs - in;
        if (!qcow_cluster(d, gc)) {
            return false;
        }
        memcpy(o, d->cl + in, k);
        o += k;
        off += k;
        n -= k;
    }
    return true;
}

/* ------------------------------------------------------------ FATX */

typedef struct Fatx {
    Disk *d;
    uint64_t base;
    uint32_t root, csize;
    uint64_t data, nclusters;
    bool wide;
    uint8_t *fat;
} Fatx;

typedef struct FxEntry {
    char name[43];
    uint8_t attr;
    uint32_t first, size, written;
} FxEntry;

/* A FATX volume at base: its sectors 512 bytes (the hard disk's) or 4096 (a
 * memory unit's: 4 a cluster as the console and xemu format one) */
static bool fatx_open(Fatx *f, Disk *d, uint64_t base, uint64_t size, uint32_t sector)
{
    memset(f, 0, sizeof(*f));
    f->d = d;
    f->base = base;
    uint8_t sb[16];
    if (!disk_read(d, base, sb, sizeof(sb)) || memcmp(sb, "FATX", 4)) {
        return false;
    }
    const uint32_t spc = rd32le(sb + 8);
    if (!spc || spc > 1024 || (spc & (spc - 1))) {
        return false;
    }
    f->root = rd32le(sb + 12);
    /* (xbased's own images before #583 said 32: 16 KB in 512-byte sectors) */
    f->csize = sector == 4096 && spc == 32 ? 16384 : spc * sector;
    if (f->csize > (1u << 20)) {
        return false;
    }
    const uint64_t clusters = size / f->csize;
    f->wide = clusters >= 0xFFF0;
    const uint64_t es = f->wide ? 4 : 2;
    const uint64_t fat_size = ((clusters + 1) * es + 0xFFF) & ~0xFFFull;
    f->data = 0x1000 + fat_size;
    f->nclusters = (size - f->data) / f->csize;
    f->fat = malloc((size_t)fat_size);
    return f->fat && disk_read(d, base + 0x1000, f->fat, (size_t)fat_size);
}

static uint32_t fatx_next(const Fatx *f, uint32_t c)
{
    return f->wide ? rd32le(f->fat + (size_t)c * 4) : (uint32_t)(f->fat[c * 2] | f->fat[c * 2 + 1] << 8);
}

static bool fatx_valid(const Fatx *f, uint32_t c)
{
    return c >= 1 && c <= f->nclusters;
}

static uint32_t fatx_follow(const Fatx *f, uint32_t c)
{
    const uint32_t n = fatx_next(f, c);
    return !n || n >= (f->wide ? 0xFFFFFFF0u : 0xFFF0u) ? 0 : n;
}

static bool fatx_cluster(Fatx *f, uint32_t c, uint8_t *buf)
{
    return disk_read(f->d, f->base + f->data + (uint64_t)(c - 1) * f->csize, buf, f->csize);
}

/* A directory's entries (malloc'ed, *n of them). */
static FxEntry *fatx_list(Fatx *f, uint32_t first, int *n)
{
    *n = 0;
    int cap = 64;
    FxEntry *out = malloc(sizeof(FxEntry) * (size_t)cap);
    uint8_t *buf = malloc(f->csize);
    unsigned guard = 0;
    for (uint32_t c = first; out && buf && fatx_valid(f, c) && guard++ < 65536; c = fatx_follow(f, c)) {
        if (!fatx_cluster(f, c, buf)) {
            break;
        }
        for (uint32_t o = 0; o + 64 <= f->csize; o += 64) {
            const uint8_t len = buf[o];
            if (len == 0 || len == 0xFF) {
                goto done;
            }
            if (len == 0xE5 || len > 42) {
                continue;
            }
            if (*n == cap) {
                cap *= 2;
                FxEntry *g = realloc(out, sizeof(FxEntry) * (size_t)cap);
                if (!g) {
                    goto done;
                }
                out = g;
            }
            FxEntry *e = &out[(*n)++];
            memcpy(e->name, buf + o + 2, len);
            e->name[len] = 0;
            e->attr = buf[o + 1];
            e->first = rd32le(buf + o + 0x2C);
            e->size = rd32le(buf + o + 0x30);
            e->written = rd32le(buf + o + 0x34);
        }
    }
done:
    free(buf);
    return out;
}

/* FAT time (low word) and date (high word), years from 2000, as a time_t (UTC). */
static time_t fat_time(uint32_t v)
{
    if (!v || v == 0xFFFFFFFFu) {
        return 0;
    }
    struct tm t = {0};
    const uint32_t tm = v & 0xFFFF, dt = v >> 16;
    t.tm_year = 100 + (int)(dt >> 9);
    t.tm_mon = (int)((dt >> 5) & 0xF) - 1;
    t.tm_mday = (int)(dt & 0x1F);
    t.tm_hour = (int)(tm >> 11);
    t.tm_min = (int)((tm >> 5) & 0x3F);
    t.tm_sec = (int)(tm & 0x1F) * 2;
#ifdef _WIN32
    return _mkgmtime(&t);
#else
    return timegm(&t);
#endif
}

static bool name_ok(const char *s)
{
    if (!*s || !strcmp(s, ".") || !strcmp(s, "..")) {
        return false;
    }
    for (; *s; s++) {
        if ((unsigned char)*s < 0x20 || strchr("<>:\"/\\|?*", *s)) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------ the run */

typedef struct Run {
    Fatx fx;
    char files[MAX_FILES][300];     /* copied files, relative to Partition1 ("UDATA/4d530004/...") */
    int nfiles;
    uint32_t titles[MAX_TITLES];
    int ntitles;
    bool titles_full, files_full;   /* more than the lists hold: the rest copied, not re-signed */
    bool failed;
    char err[512];
    FILE *log;                      /* <data>/xemu_import.log: each file's outcome */
    bool nosig[MAX_FILES];          /* resign: no signature found in it */
    bool again;                     /* resign: only those (a second key tried) */
} Run;

static void add_title(Run *r, uint32_t id)
{
    for (int i = 0; i < r->ntitles; i++) {
        if (r->titles[i] == id) {
            return;
        }
    }
    if (r->ntitles < MAX_TITLES) {
        r->titles[r->ntitles++] = id;
    } else {
        r->titles_full = true;
    }
}

static void set_time(const char *path, uint32_t fat)
{
    const time_t t = fat_time(fat);
    if (t > 0) {
        struct utimbuf u = {t, t};
        utime(path, &u);
    }
}

/* A FATX tree (dir's first cluster) into host folder to; rel the path from
 * Partition1 for the list of files. */
static void copy_tree(Run *r, uint32_t first, const char *to, const char *rel, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    FxEntry *e = fatx_list(&r->fx, first, &n);
    uint8_t *buf = malloc(r->fx.csize);
    for (int i = 0; e && buf && i < n && !r->failed; i++) {
        if (!name_ok(e[i].name)) {
            continue;
        }
        char name[3 * sizeof(e->name)], p[1300], rp[300];
        nc_name_to_host(e[i].name, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/%s", to, name);
        snprintf(rp, sizeof(rp), "%s/%s", rel, name);
        if (e[i].attr & 0x10) {
            copy_tree(r, e[i].first, p, rp, depth + 1);
            continue;
        }
        SDL_IOStream *out = SDL_IOFromFile(p, "wb");
        if (!out) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", p);
            break;
        }
        uint32_t left = e[i].size;
        unsigned guard = 0;
        for (uint32_t c = e[i].first; left && fatx_valid(&r->fx, c) && guard++ < 1u << 20; c = fatx_follow(&r->fx, c)) {
            if (!fatx_cluster(&r->fx, c, buf)) {
                r->failed = true;
                snprintf(r->err, sizeof(r->err), "xemu's hard disk image can't be read (%s)", rp);
                break;
            }
            const uint32_t k = left < r->fx.csize ? left : r->fx.csize;
            SDL_WriteIO(out, buf, k);
            left -= k;
        }
        SDL_CloseIO(out);
        set_time(p, e[i].written);
        if (r->nfiles < MAX_FILES) {
            snprintf(r->files[r->nfiles++], sizeof(r->files[0]), "%s", rp);
        } else {
            r->files_full = true;
        }
    }
    free(buf);
    free(e);
}

/* ------------------------------------------------------------ re-signing */

typedef struct Keys {
    uint8_t cert[16], src_hd[16], dst_hd[16];
    uint8_t src_mac[6], dst_mac[6];  /* the consoles' MAC addresses (save_mac.c) */
    bool have_mac;
    bool have_cert;
    bool retail;                    /* have_cert: the retail one (nc_cert_hmac), the BIOS's not read */
    char why[400];                  /* the BIOS's key not read: why (cert_from_files) */
    /* per title: its auth key (HMAC(cert, title's signature key)[0:16]) */
    uint32_t ids[MAX_TITLES];
    uint8_t auth[MAX_TITLES][16];
    bool have[MAX_TITLES];
    /* ... from another game's alternate title, for those none has as its own */
    uint8_t alt[MAX_TITLES][16];
    bool alt_have[MAX_TITLES];
    int n;
} Keys;

static const uint8_t k_zero[16];

static void hmac(const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t out[20])
{
    nc_hmac_sha1(key, kl, d, n, NULL, 0, out);
}

/* The BIOS's key not read (none given, or one such as Cerbios or EvoX M8
 * where it isn't found, #800): the retail one xbased's kernel has, the same
 * on every Xbox. */
static void cert_or_retail(Keys *k)
{
    k->retail = !k->have_cert;
    k->have_cert = true;
}

/* HMAC under the console's certificate key: the BIOS's, or the retail one */
static void cert_mac(const Keys *k, const uint8_t key[16], uint8_t mac[20])
{
    if (k->retail) {
        nc_cert_hmac(key, 16, mac);
    } else {
        hmac(k->cert, 16, key, 16, mac);
    }
}

/* The library's games' keys for the titles imported: the games whose own
 * title is one first, then the others' alternate titles. */
static void title_keys(Run *r, Keys *k)
{
    k->n = r->ntitles;
    memcpy(k->ids, r->titles, sizeof(uint32_t) * (size_t)r->ntitles);
    bool *alt_have = k->alt_have;
    uint8_t(*alt)[16] = k->alt;
    memset(k->alt_have, 0, sizeof(k->alt_have));
    for (int pass = 0; pass < 2; pass++) {
        const int games = lib_count();
        for (int gi = 0; gi < games; gi++) {
            LibGame *lg = lib_get(gi);
            if (!lg) {
                continue;
            }
            int own = -1;
            for (int i = 0; i < k->n; i++) {
                own = k->ids[i] == lg->g.title_id ? i : own;
            }
            if ((pass == 0) != (own >= 0) || (own >= 0 && k->have[own])) {
                continue;
            }
            bool missing = false;
            for (int i = 0; i < k->n; i++) {
                missing |= !k->have[i];
            }
            if (!missing) {
                goto merge;
            }
            XdGame g;
            if (!xd_read_game(lg->g.path, &g) || !g.has_keys) {
                xd_free_game(&g);
                continue;
            }
            xd_free_game(&g);
            for (int i = 0; i < k->n; i++) {
                uint8_t mac[20];
                if (!k->have[i] && g.title_id == k->ids[i]) {
                    cert_mac(k, g.sig_key, mac);
                    memcpy(k->auth[i], mac, 16);
                    k->have[i] = true;
                }
                for (int a = 0; a < 16; a++) {
                    if (g.alt_ids[a] && g.alt_ids[a] == k->ids[i] && !alt_have[i]) {
                        cert_mac(k, g.alt_keys[a], mac);
                        memcpy(alt[i], mac, 16);
                        alt_have[i] = true;
                    }
                }
            }
        }
    }
merge:
    for (int i = 0; i < k->n; i++) {
        if (!k->have[i] && alt_have[i]) {
            memcpy(k->auth[i], alt[i], 16);
            k->have[i] = true;
        }
    }
}

enum { ROAM, NOROAM };

typedef struct Hit {
    int file;               /* this file's index in the run's list */
    uint32_t a, b;          /* the data it covers */
    int kind;
    int holder;             /* -1: the signature is in this file; else in that file of the list */
    uint32_t off;
    int title;              /* its title's index in the keys */
    bool zeroed;            /* [a, b) holds the signature's place, zeros while it's signed */
    bool with_len;          /* the file's length (4 bytes) signed after [a, b) (find_erf_sigs) */
} Hit;

static uint8_t *load(const char *p, size_t *n)
{
    return SDL_LoadFile(p, n);
}

static uint32_t unpadded(const uint8_t *d, uint32_t n, uint8_t pad)
{
    while (n > 0 && d[n - 1] == pad) {
        n--;
    }
    return n;
}

static int find_bytes(const uint8_t *hay, size_t n, const uint8_t s[20])
{
    for (size_t i = 0; i + 20 <= n; i++) {
        if (!memcmp(hay + i, s, 20)) {
            return (int)i;
        }
    }
    return -1;
}

static bool is_meta(const char *name)
{
    static const char *const k[] = {"titlemeta.xbx", "titleimage.xbx", "savemeta.xbx", "saveimage.xbx"};
    for (int i = 0; i < 4; i++) {
        if (!SDL_strcasecmp(name, k[i])) {
            return true;
        }
    }
    return false;
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static bool same_dir(const char *a, const char *b)
{
    const size_t la = (size_t)(base_name(a) - a), lb = (size_t)(base_name(b) - b);
    return la == lb && !memcmp(a, b, la);
}

/* Where file fi's signature is, under auth and the source HD key. */
static bool find_sig(Run *r, const char *root, int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16],
                     const uint8_t hd[16], Hit *hit)
{
    uint32_t ms[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    for (int mi = 0; mi < 3; mi++) {
        const uint32_t m = ms[mi];
        if (m <= 20 || (mi >= 1 && m == ms[0]) || (mi == 2 && m == ms[1])) {
            continue;
        }
        const int64_t ends[4] = {(int64_t)m - 24, (int64_t)m - 20, (int64_t)m - 4, m};
        static const uint32_t starts[4] = {0, 4, 20, 24};
        for (int ai = 0; ai < 4; ai++) {
            const uint32_t a = starts[ai];
            for (int bi = 0; bi < 4; bi++) {
                const int64_t b = ends[bi];
                if (b <= (int64_t)a) {
                    continue;
                }
                uint8_t sig[2][20];
                hmac(auth, 16, d + a, (size_t)(b - a), sig[ROAM]);
                hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
                const int64_t ps[4] = {0, 4, (int64_t)m - 24, (int64_t)m - 20};
                for (int pi = 0; pi < 4; pi++) {
                    const int64_t p = ps[pi];
                    if (p < 0 || p + 20 > m || (p + 20 > a && p < b)) {
                        continue;
                    }
                    for (int kind = 0; kind < 2; kind++) {
                        if (!memcmp(d + p, sig[kind], 20)) {
                            *hit = (Hit){fi, a, (uint32_t)b, kind, -1, (uint32_t)p};
                            return true;
                        }
                    }
                }
                if (a == 0 && b == n) {
                    /* in a small file beside it (a .sig file) */
                    for (int s = 0; s < r->nfiles; s++) {
                        if (s == fi || !same_dir(r->files[s], r->files[fi])) {
                            continue;
                        }
                        char sp[1400];
                        snprintf(sp, sizeof(sp), "%s/%s", root, r->files[s]);
                        size_t sn = 0;
                        uint8_t *sd = load(sp, &sn);
                        if (sd && sn >= 20 && sn <= 4096) {
                            for (int kind = 0; kind < 2; kind++) {
                                const int q = find_bytes(sd, sn, sig[kind]);
                                if (q >= 0) {
                                    *hit = (Hit){fi, a, (uint32_t)b, kind, s, (uint32_t)q};
                                    SDL_free(sd);
                                    return true;
                                }
                            }
                        }
                        SDL_free(sd);
                    }
                }
            }
        }
    }
    return false;
}

/* The wider look, when find_sig's places miss (#46: some games' saves came
 * back damaged): a signature at any 4-byte step of the first or the last
 * 512 bytes, over what follows it to the end, or what comes before it from
 * the start (each end as the file has it, or before its padding). A file up
 * to 1 MiB: some 500 signatures over it at most. In the first 64 bytes of a
 * file up to 64 KiB, at any byte (007 Nightfire's at 9 over [29, end),
 * #806). */
static bool find_sig_wide(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                          Hit *hit)
{
    if (n > (1u << 20)) {
        return false;
    }
    const uint32_t ends[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    for (int ei = 0; ei < 3; ei++) {
        const uint32_t m = ends[ei];
        if (m <= 40 || (ei >= 1 && m == ends[0]) || (ei == 2 && m == ends[1])) {
            continue;
        }
        for (int side = 0; side < 2; side++) {
            for (uint32_t k = 0; k <= 512; k += 4) {
                /* side 0: the signature at p = k (+ 1 to 3), over [p + 20, m);
                 * side 1: at p = m - 20 - k (4-aligned from the end), over [0, p) */
                const uint32_t steps = side == 0 && k < 64 && n <= (1u << 16) ? 4 : 1;
                for (uint32_t step = 0; step < steps; step++) {
                    const int64_t p = side == 0 ? (int64_t)(k + step) : (int64_t)m - 20 - (int64_t)k;
                    if (p < 0 || p + 20 > m) {
                        break;
                    }
                    const uint32_t a = side == 0 ? (uint32_t)p + 20 : 0, b = side == 0 ? m : (uint32_t)p;
                    if (b <= a + 4) {
                        continue;
                    }
                    uint8_t sig[2][20];
                    hmac(auth, 16, d + a, b - a, sig[ROAM]);
                    hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
                    for (int kind = 0; kind < 2; kind++) {
                        if (!memcmp(d + p, sig[kind], 20)) {
                            *hit = (Hit){fi, a, b, kind, -1, (uint32_t)p};
                            return true;
                        }
                    }
                }
            }
        }
    }
    return false;
}

/* len bytes written over the file's at off, its date kept. */
static void write_bytes(const char *p, uint32_t off, const uint8_t *b, size_t len)
{
    SDL_PathInfo pi;
    const bool dated = SDL_GetPathInfo(p, &pi);
    SDL_IOStream *io = SDL_IOFromFile(p, "r+b");
    if (io) {
        SDL_SeekIO(io, off, SDL_IO_SEEK_SET);
        SDL_WriteIO(io, b, len);
        SDL_CloseIO(io);
    }
    if (dated) {
        const time_t t = (time_t)(pi.modify_time / 1000000000);
        struct utimbuf u = {t, t};
        utime(p, &u);
    }
}

static void write_at(const char *p, uint32_t off, const uint8_t sig[20])
{
    write_bytes(p, off, sig, 20);
}

/* ContentMeta.xbx: its header [0x14, header size) signed at 0 with
 * HMAC(HMAC(HD key, title id at 0x24), header). */
static bool resign_content(const char *p, const uint8_t *d, size_t n, const Keys *k, bool to_xemu)
{
    if (n < 0x28) {
        return false;
    }
    const uint32_t size = rd32le(d + 0x18);
    if (size <= 0x14 || size > n) {
        return false;
    }
    uint8_t ck[20], sig[20];
    hmac(to_xemu ? k->dst_hd : k->src_hd, 16, d + 0x24, 4, ck);
    hmac(ck, 20, d + 0x14, size - 0x14, sig);
    if (memcmp(d, sig, 20)) {
        return false;
    }
    hmac(to_xemu ? k->src_hd : k->dst_hd, 16, d + 0x24, 4, ck);
    hmac(ck, 20, d + 0x14, size - 0x14, sig);
    write_at(p, 0, sig);
    return true;
}

/* Signatures over a file's header, at its end: [0, p) at p for p up to 64,
 * either kind (Conker: Live & Reloaded signs its first 12 bytes at 12, then
 * the whole file, the first signature in it, at the end). Into hits. */
static int find_header_sigs(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                            const Hit *primary, Hit *hits)
{
    int k = 0;
    for (uint32_t p = 4; p <= 64 && p + 20 <= n; p += 4) {
        if (primary && p + 20 > primary->off && p < primary->off + 20 && primary->holder < 0) {
            continue;   /* the primary's own place */
        }
        uint8_t sig[2][20];
        hmac(auth, 16, d, p, sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (int kind = 0; kind < 2; kind++) {
            if (!memcmp(d + p, sig[kind], 20)) {
                hits[k++] = (Hit){fi, 0, p, kind, -1, p};
                break;
            }
        }
        if (k == 2) {
            break;
        }
    }
    return k;
}

/* Signatures in a signed header over the blocks after it (EA's games:
 * "20CM", the header [0, 56) signed at 56, and in it at 0x10 the signature
 * of the 192-byte block after it, at 0x24 that of the data after that, the
 * two sizes at 8 and 12; the header's own the only one found before, the
 * other two left xemu's: Def Jam: Fight for NY, SSX On Tour, the Need for
 * Speed games damaged, #646). A slot in the header before its signature at
 * hdr, over [s, s + v) or [s, end), s the header's end or that past one
 * block, v a size the header holds. Into hits (up to max); how many. */
#define BLOCK_SIZES 14
static int find_block_sigs(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                           uint32_t hdr, Hit *hits, int max)
{
    const uint32_t s0 = hdr + 20;
    if (hdr < 24 || s0 >= n) {
        return 0;
    }
    uint32_t v[BLOCK_SIZES];
    int nv = 0;
    for (uint32_t o = 0; o + 4 <= hdr && nv < BLOCK_SIZES; o += 4) {
        const uint32_t x = rd32le(d + o);
        if (x >= 4 && x <= n - s0) {
            v[nv++] = x;
        }
    }
    uint32_t span[1 + BLOCK_SIZES * (BLOCK_SIZES + 2)][2];
    int ns = 0;
    span[ns][0] = s0;
    span[ns++][1] = n;
    for (int i = 0; i < nv; i++) {
        const uint32_t s1 = s0 + v[i];
        span[ns][0] = s0;
        span[ns++][1] = s1;
        if (s1 < n) {
            span[ns][0] = s1;
            span[ns++][1] = n;
            for (int j = 0; j < nv; j++) {
                if (v[j] <= n - s1) {
                    span[ns][0] = s1;
                    span[ns++][1] = s1 + v[j];
                }
            }
        }
    }
    int k = 0;
    uint32_t taken = 0;                         /* the header's slots found (a bit each 4 bytes) */
    uint64_t hashed = 0;                        /* (a big file isn't hashed hundreds of times) */
    for (int i = 0; i < ns && k < max && hashed < (256u << 20); i++) {
        bool dup = false;
        for (int j = 0; j < i; j++) {
            dup |= span[j][0] == span[i][0] && span[j][1] == span[i][1];
        }
        if (dup) {
            continue;
        }
        hashed += span[i][1] - span[i][0];
        uint8_t sig[2][20];
        hmac(auth, 16, d + span[i][0], span[i][1] - span[i][0], sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (uint32_t q = 0; q + 20 <= hdr && q / 4 < 32 && k < max; q += 4) {
            if (taken & (1u << (q / 4))) {
                continue;
            }
            for (int kind = 0; kind < 2; kind++) {
                if (!memcmp(d + q, sig[kind], 20)) {
                    hits[k++] = (Hit){fi, span[i][0], span[i][1], kind, -1, q};
                    taken |= 1u << (q / 4);
                    break;
                }
            }
        }
    }
    return k;
}

/* A signature over the whole file (or before its padding) with its own
 * place in it zeros while signed: Neversoft's Tony Hawk games, the place
 * the file's first 20 bytes (THUG, THUG 2, American Wasteland: "no
 * signature found", the saves left xemu's, #646); Buffy the Vampire Slayer
 * after a 16-byte header (its .ses saves, the same, #320). The place at
 * each 4 bytes of the first 52, or at the end. */
static bool find_sig_zeroed(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16], Hit *hit)
{
    uint8_t *z = malloc(n);
    if (!z) {
        return false;
    }
    memcpy(z, d, n);
    const uint32_t ms[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    bool found = false;
    for (int mi = 0; mi < 3 && !found; mi++) {
        const uint32_t m = ms[mi];
        if (m <= 40 || (mi >= 1 && m == ms[0]) || (mi == 2 && m == ms[1])) {
            continue;
        }
        const uint32_t ps[11] = {0, 4, 8, 12, 16, 20, 24, 28, 32, m - 24, m - 20};
        for (int pi = 0; pi < 11 && !found; pi++) {
            const uint32_t p = ps[pi];
            if (p + 20 > m) {
                continue;       /* (a short file's end) */
            }
            uint8_t sig[2][20];
            memset(z + p, 0, 20);
            hmac(auth, 16, z, m, sig[ROAM]);
            hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
            memcpy(z + p, d + p, 20);
            for (int kind = 0; kind < 2 && !found; kind++) {
                if (!memcmp(d + p, sig[kind], 20)) {
                    *hit = (Hit){fi, 0, m, kind, -1, p};
                    hit->zeroed = true;
                    found = true;
                }
            }
        }
    }
    free(z);
    return found;
}

/* A save in blocks, from at on: each len bytes of data and then the
 * signature over them, the last block shorter. Each whose signature is there
 * is one hit, none when the first one's isn't. Into *hits (grown); how many. */
static int find_blocks_at(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                          uint32_t at, uint32_t len, Hit **hits, int nh, int *cap)
{
    uint8_t sig[2][20];
    if (at >= n || len < 4 || len > n - at || n - at - len < 20) {
        return 0;
    }
    hmac(auth, 16, d + at, len, sig[ROAM]);
    hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
    if (memcmp(d + at + len, sig[ROAM], 20) && memcmp(d + at + len, sig[NOROAM], 20)) {
        return 0;
    }
    const uint32_t bs = len + 20;
    const int blocks = (int)((n - at + bs - 1) / bs);
    Hit *t = realloc(*hits, (size_t)(*cap + blocks) * sizeof(Hit));     /* (the room there was is the other files') */
    if (!t) {
        return 0;
    }
    *hits = t;
    *cap += blocks;
    int k = 0;
    for (uint32_t a = at; a < n; a += bs) {
        const uint32_t e = n - a > bs ? a + bs : n;
        if (e - a <= 20) {
            break;
        }
        hmac(auth, 16, d + a, e - 20 - a, sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (int kind = 0; kind < 2; kind++) {
            if (!memcmp(d + e - 20, sig[kind], 20)) {
                (*hits)[nh + k++] = (Hit){fi, a, e - 20, kind, -1, e - 20};
                break;
            }
        }
    }
    return k;
}

/* Blocks of a power of two with their signatures from the file's start
 * (Scarface: 8 KiB, its profile "damaged" after the import, #646) */
static int find_block_chain(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                            Hit **hits, int nh, int *cap)
{
    for (uint32_t bs = 256; bs <= (1u << 16) && bs < n; bs <<= 1) {
        const int k = find_blocks_at(fi, d, n, auth, hd, 0, bs - 20, hits, nh, cap);
        if (k) {
            return k;
        }
    }
    return 0;
}

/* Blocks after a header signed at hdr, of a size it holds (Serious Sam II:
 * 12 bytes, 8192 one of its words, their signature, then blocks of 8192 with
 * theirs after each: the header's alone was replaced, the save "damaged",
 * #646) */
static int find_header_chain(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                             uint32_t hdr, Hit **hits, int nh, int *cap)
{
    for (uint32_t o = 0; o + 4 <= hdr; o += 4) {
        const uint32_t v = rd32le(d + o);
        const int k = v >= 64 ? find_blocks_at(fi, d, n, auth, hd, hdr + 20, v, hits, nh, cap) : 0;
        if (k) {
            return k;
        }
    }
    return 0;
}

/* The last look, when no place above holds one (NASCAR Thunder 2004's saves,
 * Spy vs Spy's and Gotcha!'s among those left the other console's, #646): a
 * signature anywhere in the file over data that starts in its first 64 bytes
 * and ends at any 4-byte step, or in a file over 64 KiB at a 512-byte one, a
 * length its first bytes hold, or near its end. The data is hashed once from
 * each start, the signature worked out at every end from there and looked
 * for among the file's bytes. *left: bytes an import may still hash so. Into
 * hits (up to max); how many. */
#define DEEP_FILE  (1u << 20)
#define DEEP_BYTES (2ull << 30)
static int find_sig_deep(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16], Hit *hits,
                         int max, uint64_t *left)
{
    if (n < 44 || n > DEEP_FILE) {
        return 0;
    }
    /* where each 4 bytes are: chains by their hash */
    enum { HB = 16 };
    int32_t *head = malloc(sizeof(int32_t) << HB), *next = malloc(sizeof(int32_t) * n);
    if (!head || !next) {
        free(head);
        free(next);
        return 0;
    }
    memset(head, 0xFF, sizeof(int32_t) << HB);
    for (uint32_t i = 0; i + 20 <= n; i++) {
        const uint32_t h = rd32le(d + i) * 2654435761u >> (32 - HB);
        next[i] = head[h];
        head[h] = (int32_t)i;
    }
    NcSha1 in, out, hin, hout;          /* the two keys' first blocks */
    uint8_t pad[4][64];
    for (int i = 0; i < 64; i++) {
        const uint8_t a = i < 16 ? auth[i] : 0, h = i < 16 ? hd[i] : 0;
        pad[0][i] = a ^ 0x36, pad[1][i] = a ^ 0x5C, pad[2][i] = h ^ 0x36, pad[3][i] = h ^ 0x5C;
    }
    NcSha1 *const ks[4] = {&in, &out, &hin, &hout};
    for (int i = 0; i < 4; i++) {
        nc_sha1_init(ks[i]);
        nc_sha1_update(ks[i], pad[i], 64);
    }
    const bool small = n <= (1u << 16);
    int k = 0;
    for (uint32_t a = 0; a < 64 && k < max; a += n <= (1u << 14) ? 1 : 4) {
        NcSha1 run = in;
        uint32_t at = a;
        for (uint32_t e = a + 4; e <= n && k < max; e++) {
            bool cut = n - e <= 64 || (small ? !(e & 3) || !((n - e) & 3) : !(e & 511) || !((e - a) & 511));
            for (uint32_t o = 0; !cut && !small && o < 64; o += 4) {
                const uint32_t v = rd32le(d + o);
                cut = e == v || e - a == v || (e > o + 4 && e - o - 4 == v);
            }
            if (!cut) {
                continue;
            }
            const uint64_t cost = (e - at) + 320;
            if (*left < cost) {
                a = 64;
                break;
            }
            *left -= cost;
            nc_sha1_update(&run, d + at, e - at);
            at = e;
            uint8_t sig[2][20];
            NcSha1 t = run, u = out;
            nc_sha1_final(&t, sig[ROAM]);
            nc_sha1_update(&u, sig[ROAM], 20);
            nc_sha1_final(&u, sig[ROAM]);
            t = hin, u = hout;
            nc_sha1_update(&t, sig[ROAM], 20);
            nc_sha1_final(&t, sig[NOROAM]);
            nc_sha1_update(&u, sig[NOROAM], 20);
            nc_sha1_final(&u, sig[NOROAM]);
            for (int kind = 0; kind < 2 && k < max; kind++) {
                for (int32_t i = head[rd32le(sig[kind]) * 2654435761u >> (32 - HB)]; i >= 0; i = next[i]) {
                    bool taken = (uint32_t)i + 20 > a && (uint32_t)i < e;
                    if (memcmp(d + i, sig[kind], 20) || taken) {
                        continue;
                    }
                    for (int j = 0; j < k; j++) {
                        taken |= hits[j].off == (uint32_t)i;
                    }
                    if (!taken) {
                        hits[k++] = (Hit){fi, a, e, kind, -1, (uint32_t)i};
                    }
                    break;
                }
            }
        }
    }
    free(head);
    free(next);
    return k;
}

/* Hit h's data signed under key (its roaming signature): [a, b) of d, and
 * for a BioWare header the file's length n after it. */
static void sign_hit(const uint8_t key[16], const uint8_t *d, uint32_t n, const Hit *h, uint8_t out[20])
{
    const uint8_t len[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
    nc_hmac_sha1(key, 16, d + h->a, h->b - h->a, h->with_len ? len : NULL, h->with_len ? 4 : 0, out);
}

/* BioWare's saves (Star Wars: Knights of the Old Republic and its sequel,
 * #132): an ERF archive ("MOD V1.0") signed in three parts, each signature
 * in a file of its own beside it: its 160-byte header with the file's
 * length after it (SAVE_HEADER.sig), the key and resource lists after the
 * header (SAVE_HEADERVAR.sig), the data after those (SAVE_DATA.sig);
 * REBOOT.sav the same with REBOOT_*.sig. None covers the whole file, so
 * none was found: SAVEGAME.sav kept the other console's three and the game
 * took every save for damaged. (The header without the length is looked
 * for too, one of them taken.) Into hits (up to 3); how many. */
static int find_erf_sigs(Run *r, const char *root, int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16],
                         const uint8_t hd[16], Hit *hits)
{
    static const char *const types[4] = {"MOD ", "ERF ", "SAV ", "HAK "};
    bool erf = false;
    for (int i = 0; i < 4 && n >= 0xA0; i++) {
        erf |= !memcmp(d, types[i], 4) && !memcmp(d + 4, "V1.0", 4);
    }
    if (!erf) {
        return 0;
    }
    const uint32_t count = rd32le(d + 0x10), res = rd32le(d + 0x1C);
    if (res < 0xA0 || res > n || count > (n - res) / 8) {
        return 0;
    }
    const uint32_t data = res + count * 8;
    const Hit want[4] = {{fi, 0, 0xA0, .with_len = true}, {fi, 0, 0xA0}, {fi, 0xA0, data}, {fi, data, n}};
    uint8_t sig[4][2][20];
    for (int w = 0; w < 4; w++) {
        sign_hit(auth, d, n, &want[w], sig[w][ROAM]);
        hmac(hd, 16, sig[w][ROAM], 20, sig[w][NOROAM]);
    }
    int k = 0;
    bool got[4] = {false, false, false, false};
    for (int s = 0; s < r->nfiles && k < 3; s++) {
        if (s == fi || !same_dir(r->files[s], r->files[fi])) {
            continue;
        }
        char sp[1400];
        snprintf(sp, sizeof(sp), "%s/%s", root, r->files[s]);
        size_t sn = 0;
        uint8_t *sd = load(sp, &sn);
        for (int w = 0; sd && sn >= 20 && sn <= 4096 && w < 4; w++) {
            for (int kind = 0; kind < 2 && !got[w] && !(w < 2 && got[1 - w]); kind++) {
                const int q = find_bytes(sd, sn, sig[w][kind]);
                if (q >= 0) {
                    hits[k] = want[w];
                    hits[k].kind = kind;
                    hits[k].holder = s;
                    hits[k++].off = (uint32_t)q;
                    got[w] = true;
                }
            }
        }
        SDL_free(sd);
    }
    return k;
}

static int cmp_span(const void *x, const void *y)
{
    const Hit *a = x, *b = y;
    const uint32_t sa = a->b - a->a, sb = b->b - b->a;
    return sa < sb ? -1 : sa > sb;
}

#define LOG(...) (r->log ? (void)fprintf(r->log, __VA_ARGS__) : (void)0)

/* A save its title encrypts under the console's MAC address (save_mac.c)
 * encrypted for the console it goes to (#23), d as the file is now; its
 * signature is made after, over what it holds then. */
static void recrypt(Run *r, const char *p, const char *rel, uint32_t tid, uint8_t *d, size_t n, const Keys *k,
                    bool to_xemu)
{
    const uint8_t *from = to_xemu ? k->dst_mac : k->src_mac, *to = to_xemu ? k->src_mac : k->dst_mac;
    if (!memcmp(from, to, 6)) {
        return;
    }
    if (nc_save_mac_recrypt(tid, base_name(rel), d, n, from, to)) {
        write_bytes(p, 0, d, n);
        LOG("%s: encrypted anew for the MAC address of the console it goes to\n", rel);
    } else {
        LOG("%s: not encrypted under the MAC address of the console it comes from: left as it was\n", rel);
    }
}

/* The files' signatures made xbased's (to_xemu: xbased's made xemu's
 * console's, for a memory unit's image taken out). */
static void resign(Run *r, const char *root, Keys *k, XiReport *rep, bool to_xemu)
{
    int cap = r->nfiles * 6 + 1;
    Hit *hits = calloc((size_t)cap, sizeof(Hit));
    int nh = 0;
    uint64_t deep = DEEP_BYTES;
    bool nokey[MAX_TITLES] = {0};
    for (int fi = 0; hits && fi < r->nfiles; fi++) {
        if (r->again && !r->nosig[fi]) {
            continue;
        }
        r->nosig[fi] = false;
        const char *rel = r->files[fi];
        /* AREA/<title id>/... */
        const char *s1 = strchr(rel, '/');
        const char *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        if (!s2 || s2 - s1 != 9 || is_meta(base_name(rel))) {
            continue;
        }
        char idt[9];
        memcpy(idt, s1 + 1, 8);
        idt[8] = 0;
        char *endp;
        const uint32_t tid = (uint32_t)strtoul(idt, &endp, 16);
        if (*endp) {
            continue;
        }
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", root, rel);
        size_t n = 0;
        uint8_t *d = load(p, &n);
        if (!d || n <= 20 || n > MAX_FILE) {
            SDL_free(d);
            continue;
        }
        if (!SDL_strcasecmp(base_name(rel), "ContentMeta.xbx")) {
            if (resign_content(p, d, n, k, to_xemu)) {
                rep->resigned++;
                LOG("%s: content signature replaced\n", rel);
            } else {
                rep->unsigned_files++;
                LOG("%s: content signature not found\n", rel);
            }
            SDL_free(d);
            continue;
        }
        int ti = -1;
        for (int i = 0; i < k->n; i++) {
            ti = k->ids[i] == tid ? i : ti;
        }
        if (ti < 0 || !k->have[ti]) {
            if (ti >= 0) {
                nokey[ti] = true;
            }
            LOG("%s: its game isn't in the library\n", rel);
            SDL_free(d);
            continue;
        }
        Hit h;
        const uint8_t *auth = to_xemu ? k_zero : k->auth[ti], *hd = to_xemu ? k->dst_hd : k->src_hd;
        bool found = find_sig(r, root, fi, d, (uint32_t)n, auth, hd, &h);
        const int heads = nh;
        const int nhead = find_header_sigs(fi, d, (uint32_t)n, auth, hd, found ? &h : NULL, hits + nh);
        for (int i = 0; i < nhead; i++) {
            hits[nh + i].title = ti;
        }
        h.title = ti;
        for (int i = 0; i < nhead; i++) {
            LOG("%s: %s signature of its header [0, %u) at %u\n", rel, hits[nh + i].kind == NOROAM ? "console" : "roaming",
                hits[nh + i].b, hits[nh + i].off);
        }
        nh += nhead;
        for (int i = nh - nhead, end = nh, left = 3; i < end; i++) {   /* (6 a file at most, with the two and one) */
            const int nb = find_block_sigs(fi, d, (uint32_t)n, auth, hd, hits[i].off, hits + nh, left);
            left -= nb;
            for (int j = 0; j < nb; j++) {
                hits[nh + j].title = ti;
                LOG("%s: %s signature of [%u, %u) at %u, in its header\n", rel,
                    hits[nh + j].kind == NOROAM ? "console" : "roaming", hits[nh + j].a, hits[nh + j].b, hits[nh + j].off);
            }
            nh += nb;
        }
        int nerf = found || nhead ? 0 : find_erf_sigs(r, root, fi, d, (uint32_t)n, auth, hd, hits + nh);
        for (int i = 0; i < nerf; i++) {
            hits[nh + i].title = ti;
            LOG("%s: %s signature of [%u, %u)%s at %s+%u\n", rel, hits[nh + i].kind == NOROAM ? "console" : "roaming",
                hits[nh + i].a, hits[nh + i].b, hits[nh + i].with_len ? " and its length" : "",
                r->files[hits[nh + i].holder], hits[nh + i].off);
        }
        nh += nerf;
        const int nblk = found || nhead || nerf ? 0 : find_block_chain(fi, d, (uint32_t)n, auth, hd, &hits, nh, &cap);
        for (int i = 0; i < nblk; i++) {
            hits[nh + i].title = ti;
        }
        if (nblk) {
            LOG("%s: %s signatures of %d blocks of %u bytes\n", rel, hits[nh].kind == NOROAM ? "console" : "roaming", nblk,
                hits[nh].b + 20);
        }
        nerf += nblk;
        nh += nblk;
        int nchain = 0;
        for (int i = 0; i < nhead && !nchain; i++) {
            nchain = find_header_chain(fi, d, (uint32_t)n, auth, hd, hits[heads + i].off, &hits, nh, &cap);
        }
        for (int i = 0; i < nchain; i++) {
            hits[nh + i].title = ti;
        }
        if (nchain) {
            LOG("%s: %s signatures of %d blocks of %u bytes after its header\n", rel,
                hits[nh].kind == NOROAM ? "console" : "roaming", nchain, hits[nh].b - hits[nh].a + 20);
        }
        nh += nchain;
        if (!found && !nhead && !nerf) {
            found = find_sig_zeroed(fi, d, (uint32_t)n, auth, hd, &h) || find_sig_wide(fi, d, (uint32_t)n, auth, hd, &h);
            h.title = ti;
        }
        if (!found && !nerf && nh == heads + nhead) {   /* (or its header's alone) */
            const int nd = find_sig_deep(fi, d, (uint32_t)n, auth, hd, hits + nh, 4, &deep);
            for (int i = 0, at = nh; i < nd; i++) {
                bool have = false;
                for (int j = heads; j < heads + nhead; j++) {
                    have |= hits[j].off == hits[at + i].off;
                }
                if (have) {
                    continue;
                }
                hits[nh] = hits[at + i];
                hits[nh].title = ti;
                LOG("%s: %s signature of [%u, %u) at %u\n", rel, hits[nh].kind == NOROAM ? "console" : "roaming",
                    hits[nh].a, hits[nh].b, hits[nh].off);
                nh++;
                nerf++;
            }
        }
        if (found) {
            hits[nh++] = h;
            LOG("%s: %s signature of [%u, %u) at %s+%u%s\n", rel, h.kind == NOROAM ? "console" : "roaming", h.a, h.b,
                h.holder >= 0 ? r->files[h.holder] : "itself", h.off, h.zeroed ? " (its place zeros)" : "");
        } else if (nhead && nh == heads + nhead && !to_xemu) {
            /* one over what follows may cover the header's, and be wrong
             * with that one changed: the kernel takes them as they are */
            nh = heads;
            LOG("%s: only its header's found, left as it was\n", rel);
        } else if (!nhead && !nerf) {
            rep->unsigned_files++;
            r->nosig[fi] = true;
            LOG("%s: no signature found (%u bytes)\n", rel, (unsigned)n);
        }
        if (found && k->have_mac && nc_save_mac_file(tid, base_name(rel))) {
            recrypt(r, p, rel, tid, d, n, k, to_xemu);
        }
        SDL_free(d);
    }
    /* a signature over another one's place after it (narrower ranges first,
     * and none before the ones in its range: EA's header over the two in
     * it), and a file holding others' signatures signs itself last, over
     * theirs */
    qsort(hits, (size_t)nh, sizeof(Hit), cmp_span);
    int *ord = calloc((size_t)nh + 1, sizeof(int));
    bool *placed = calloc((size_t)nh + 1, 1);
    for (int no = 0; ord && placed && no < nh;) {
        bool any = false;
        for (int i = 0; i < nh; i++) {
            bool wait = false;
            for (int j = 0; j < nh && !placed[i] && !wait; j++) {
                wait = j != i && !placed[j] && hits[j].holder < 0 && hits[j].file == hits[i].file &&
                       hits[j].off < hits[i].b && hits[j].off + 20 > hits[i].a;
            }
            if (!placed[i] && !wait) {
                placed[i] = true;
                ord[no++] = i;
                any = true;
            }
        }
        for (int i = 0; i < nh && !any; i++) {
            if (!placed[i]) {           /* (a ring of them: the rest as they are) */
                placed[i] = true;
                ord[no++] = i;
            }
        }
    }
    for (int pass = 0; ord && placed && pass < 2; pass++) {
        for (int oi = 0; oi < nh; oi++) {
            const int i = ord[oi];
            bool holder = false;
            for (int j = 0; j < nh; j++) {
                holder |= hits[j].holder == hits[i].file;
            }
            if ((hits[i].holder < 0 && holder) != (pass == 1)) {
                continue;
            }
            char p[1400], sp[1400];
            snprintf(p, sizeof(p), "%s/%s", root, r->files[hits[i].file]);
            size_t n = 0;
            uint8_t *d = load(p, &n);
            if (!d || hits[i].b > n) {
                SDL_free(d);
                continue;
            }
            uint8_t sig[20], nr[20];
            if (hits[i].zeroed) {
                memset(d + hits[i].off, 0, 20);
            }
            sign_hit(to_xemu ? k->auth[hits[i].title] : k_zero, d, (uint32_t)n, &hits[i], sig);
            if (hits[i].kind == NOROAM) {
                hmac(to_xemu ? k->src_hd : k->dst_hd, 16, sig, 20, nr);
                memcpy(sig, nr, 20);
            }
            SDL_free(d);
            if (hits[i].holder >= 0) {
                snprintf(sp, sizeof(sp), "%s/%s", root, r->files[hits[i].holder]);
            }
            write_at(hits[i].holder >= 0 ? sp : p, hits[i].off, sig);
            rep->resigned++;
        }
    }
    for (int i = 0; i < k->n; i++) {
        rep->no_key += nokey[i];
    }
    free(ord);
    free(placed);
    free(hits);
}

/* The titles brought in noted, with the console they come from (its HD key
 * known or not): the signatures left as they were are accepted as the games
 * check them (native/kernel/save_sig.c). */
static void note_saves(const Run *r, const Keys *k, const char *hdd, bool console)
{
    for (int i = 0; i < r->ntitles; i++) {
        const uint8_t *title_key = NULL;
        for (int j = 0; j < k->n && k->have_cert && !k->retail; j++) {
            title_key = k->ids[j] == r->titles[i] && k->have[j] ? k->auth[j] : title_key;
        }
        nc_save_sig_note(hdd, r->titles[i], title_key, console ? k->src_hd : NULL);
    }
}

/* ------------------------------------------------------------ xemu.toml */

/* key = 'value' or "value" in [sys.files] */
static bool toml_value(const char *text, const char *key, char *out, size_t n)
{
    const char *sec = strstr(text, "[sys.files]");
    if (!sec) {
        return false;
    }
    for (const char *s = strchr(sec, '\n'); s && *s;) {
        s++;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s == '[') {
            return false;
        }
        const size_t kl = strlen(key);
        if (!strncmp(s, key, kl) && (s[kl] == ' ' || s[kl] == '=' || s[kl] == '\t')) {
            const char *v = strchr(s, '=');
            if (!v) {
                return false;
            }
            v++;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            const char q = *v;
            if (q != '\'' && q != '"') {
                return false;
            }
            v++;
            size_t m = 0;
            for (; *v && *v != q && *v != '\n' && m + 1 < n; v++) {
                if (q == '"' && *v == '\\' && v[1]) {
                    v++;    /* basic strings: \\ and \" */
                }
                out[m++] = *v;
            }
            out[m] = 0;
            return m > 0;
        }
        s = strchr(s, '\n');
    }
    return false;
}

bool xi_find_toml(char *out, size_t n)
{
    char c[4][1100];
    int k = 0;
#ifdef _WIN32
    const char *app = getenv("APPDATA");
    if (app) {
        snprintf(c[k++], sizeof(c[0]), "%s\\xemu\\xemu\\xemu.toml", app);
    }
#else
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) {
        snprintf(c[k++], sizeof(c[0]), "%s/xemu/xemu/xemu.toml", xdg);
    }
    if (home) {
        snprintf(c[k++], sizeof(c[0]), "%s/.local/share/xemu/xemu/xemu.toml", home);
        snprintf(c[k++], sizeof(c[0]), "%s/.var/app/app.xemu.xemu/data/xemu/xemu/xemu.toml", home);
    }
#endif
    for (int i = 0; i < k; i++) {
        if (SDL_GetPathInfo(c[i], NULL)) {
            snprintf(out, n, "%s", c[i]);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ the thread */

static SDL_AtomicInt g_running, g_have_report;
static XiReport g_report;
static char g_toml[1100], g_hdd[1100];

/* Partition1's folder for a FATX top-level name, as the disk folder has it
 * already (any case), else the name. */
static void area_dir(const char *p1, const char *name, char *out, size_t n)
{
    int cnt = 0;
    char **names = SDL_GlobDirectory(p1, NULL, 0, &cnt);
    for (int i = 0; names && i < cnt; i++) {
        if (!SDL_strcasecmp(names[i], name)) {
            snprintf(out, n, "%s/%s", p1, names[i]);
            SDL_free(names);
            return;
        }
    }
    SDL_free(names);
    snprintf(out, n, "%s/%s", p1, name);
}

static int import_thread(void *arg)
{
    XiReport rep = {0};
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    Disk disk;
    memset(&disk, 0, sizeof(disk));
    size_t tn = 0;
    char *toml = SDL_LoadFile(g_toml, &tn);
    char hddp[1100] = "", eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "";
    if (!r || !k || !toml) {
        snprintf(rep.error, sizeof(rep.error), "xemu's settings (%s) can't be read", g_toml);
        goto out;
    }
    if (!toml_value(toml, "hdd_path", hddp, sizeof(hddp))) {
        snprintf(rep.error, sizeof(rep.error), "xemu's settings name no hard disk image (hdd_path)");
        goto out;
    }
    if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        /* xemu's default: eeprom.bin beside xemu.toml */
        snprintf(eep, sizeof(eep), "%s", g_toml);
        char *s = strrchr(eep, '/'), *b = strrchr(eep, '\\');
        s = b > s ? b : s;
        snprintf(s ? s + 1 : eep, sizeof(eep) - (size_t)(s ? s + 1 - eep : 0), "eeprom.bin");
    }
    toml_value(toml, "bootrom_path", mcpxp, sizeof(mcpxp));
    toml_value(toml, "flashrom_path", flashp, sizeof(flashp));
    /* the keys: xemu's console's, and this one's */
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(eep, &en);
    if (!ee || en < 0x30 || !eeprom_hd_key(ee, k->src_hd)) {
        SDL_free(ee);
        snprintf(rep.error, sizeof(rep.error), "xemu's EEPROM (%s) can't be read", eep);
        goto out;
    }
    k->have_mac = eeprom_mac(ee, en, k->src_mac);
    SDL_free(ee);
    k->have_cert = cert_from_files(mcpxp, flashp, k->cert, k->why, sizeof(k->why));
    cert_or_retail(k);
    native_hd_key(g_hdd, k->dst_hd);
    native_mac(g_hdd, k->dst_mac);
    /* the disk */
    if (!disk_open(&disk, hddp)) {
        snprintf(rep.error, sizeof(rep.error), "%s", disk.err);
        goto out;
    }
    if (!fatx_open(&r->fx, &disk, E_OFFSET, E_SIZE, 512)) {
        snprintf(rep.error, sizeof(rep.error), "xemu's hard disk image has no E: drive xbased can read");
        goto out;
    }
    char p1[1200];
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    int n = 0;
    FxEntry *top = fatx_list(&r->fx, r->fx.root, &n);
    for (int i = 0; top && i < n && !r->failed; i++) {
        if (!(top[i].attr & 0x10) || (SDL_strcasecmp(top[i].name, "UDATA") && SDL_strcasecmp(top[i].name, "TDATA"))) {
            continue;
        }
        char area[1300];
        area_dir(p1, top[i].name, area, sizeof(area));
        const char *an = base_name(area);
        int tn2 = 0;
        FxEntry *ts = fatx_list(&r->fx, top[i].first, &tn2);
        for (int t = 0; ts && t < tn2 && !r->failed; t++) {
            char *endp;
            const uint32_t id = (uint32_t)strtoul(ts[t].name, &endp, 16);
            if (!(ts[t].attr & 0x10) || strlen(ts[t].name) != 8 || *endp || !name_ok(ts[t].name)) {
                continue;
            }
            char to[1400], rel[64];
            snprintf(to, sizeof(to), "%s/%s", area, ts[t].name);
            snprintf(rel, sizeof(rel), "%s/%s", an, ts[t].name);
            copy_tree(r, ts[t].first, to, rel, 0);
            add_title(r, id);
        }
        free(ts);
    }
    free(top);
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%sxemu_import.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    LOG("xemu's settings: %s\nhard disk image: %s (%s)\nBIOS key: %s%s\n", g_toml, hddp, disk.qcow ? "qcow2" : "raw",
        k->retail ? "the retail one, not read from the BIOS: " : "found", k->retail ? k->why : "");
    title_keys(r, k);
    resign(r, p1, k, &rep, false);
    note_saves(r, k, g_hdd, true);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
    SDL_Log("xemu import: %d files of %d titles, %d signatures replaced, %d without one found, %d titles "
                "without their game, key %s", rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key,
                k->retail ? "the retail one" : "the BIOS's");
out:
    if (r && r->log) {
        fclose(r->log);
    }
    disk_close(&disk);
    free(r ? r->fx.fat : NULL);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));      /* the keys aren't kept */
    }
    free(k);
    SDL_free(toml);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

/* ---- saves from a folder (#283): a copy of an Xbox's or xemu's E:\UDATA /
 * E:\TDATA (that folder, one holding them, the title folders or one title's
 * folder), re-signed with the keys of a BIOS and the MCPX 1.0 boot ROM put in
 * the folder (cert_from_folder), else of xemu's (#487: the folder's first,
 * xemu's moved or gone files stopped an import that had its own), for the
 * roaming signatures, and of the eeprom.bin put in the folder, else xemu's
 * EEPROM, for saves locked to a console. xbased itself needs none of them;
 * only this import does. With no BIOS in the folder and no xemu (the Xbox
 * never has it) the saves are another xbased's, as its Export saves wrote
 * them: signed as xbased signs (the zero roaming key, the HD key every xbased
 * console has, or the one of the eeprom.bin put in the folder). */

/* The HD key every xbased console has (ex.c's k_legacy_hd_key) */
static const uint8_t k_xbased_hd_key[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00,
                                            0x00, 0x01};

static char g_folder[1100];

static bool hex8(const char *s)
{
    if (strlen(s) != 8) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static bool is_dir(const char *p)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}

/* A host tree into to (rel: the path from Partition1, for the list). */
static void copy_host_tree(Run *r, const char *from, const char *to, const char *rel, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    char **names = SDL_GlobDirectory(from, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        if (!name_ok(names[i])) {
            continue;
        }
        char src[1300], dst[1300], rp[300];
        snprintf(src, sizeof(src), "%s/%s", from, names[i]);
        snprintf(dst, sizeof(dst), "%s/%s", to, names[i]);
        snprintf(rp, sizeof(rp), "%s/%s", rel, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(src, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            copy_host_tree(r, src, dst, rp, depth + 1);
            continue;
        }
        if (pi.type != SDL_PATHTYPE_FILE || pi.size > MAX_FILE) {
            continue;   /* too big for a save: left out */
        }
        size_t len = 0;
        void *d = SDL_LoadFile(src, &len);
        if (!d && pi.size) {
            continue;   /* unreadable: left out */
        }
        if (!SDL_SaveFile(dst, d ? d : "", len)) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", dst);
        }
        SDL_free(d);
        const time_t t = (time_t)(pi.modify_time / 1000000000);
        struct utimbuf u = {t, t};
        utime(dst, &u);
        if (r->nfiles < MAX_FILES) {
            snprintf(r->files[r->nfiles++], sizeof(r->files[0]), "%s", rp);
        } else {
            r->files_full = true;
        }
    }
    SDL_free(names);
}

/* One title's folder src into Partition1's area, its name in lower case as
 * the console writes it. */
static void copy_title(Run *r, const char *src, const char *name, const char *p1, const char *area_name)
{
    char area[1300], to[1400], rel[64], low[9];
    for (int c = 0; c < 9; c++) {
        low[c] = (char)tolower((unsigned char)name[c]);
    }
    area_dir(p1, area_name, area, sizeof(area));
    snprintf(to, sizeof(to), "%s/%s", area, low);
    snprintf(rel, sizeof(rel), "%s/%s", base_name(area), low);
    copy_host_tree(r, src, to, rel, 0);
    add_title(r, (uint32_t)strtoul(low, NULL, 16));
}

/* The title folders under dir into Partition1's area ("UDATA", "TDATA"). */
static void copy_titles(Run *r, const char *dir, const char *p1, const char *area_name)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300];
        snprintf(src, sizeof(src), "%s/%s", dir, names[i]);
        if (hex8(names[i]) && is_dir(src)) {
            copy_title(r, src, names[i], p1, area_name);
        }
    }
    SDL_free(names);
}

static int folder_thread(void *arg)
{
    (void)arg;
    XiReport rep = {0};
    rep.folder = true;
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    size_t tn = 0;
    char *toml = g_toml[0] ? SDL_LoadFile(g_toml, &tn) : NULL;
    char eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "", own[1300], fwhy[400] = "";
    bool own_eeprom = false, xemu_eeprom = false;
    if (!r || !k) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (!toml) {
        /* another xbased's saves */
    } else if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        snprintf(eep, sizeof(eep), "%s", g_toml);
        char *sl = strrchr(eep, '/'), *bs = strrchr(eep, '\\');
        sl = bs > sl ? bs : sl;
        snprintf(sl ? sl + 1 : eep, sizeof(eep) - (size_t)(sl ? sl + 1 - eep : 0), "eeprom.bin");
    }
    /* the console the saves come from: its eeprom.bin in the folder, else xemu's */
    snprintf(own, sizeof(own), "%s/eeprom.bin", g_folder);
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(own, &en);
    own_eeprom = ee != NULL;
    if (!ee && toml) {
        ee = SDL_LoadFile(eep, &en);
        xemu_eeprom = ee != NULL;
    }
    if (!ee) {
        /* none, or xemu's settings name one that's gone: xbased's (#487) */
        memcpy(k->src_hd, k_xbased_hd_key, 16);
    } else if (en < 0x30 || (!eeprom_hd_key(ee, k->src_hd) && (xemu_eeprom || en < 0x46))) {
        SDL_free(ee);
        snprintf(rep.error, sizeof(rep.error), "the EEPROM (%s) can't be read", own_eeprom ? own : eep);
        goto out;
    } else if (!xemu_eeprom && !eeprom_hd_key(ee, k->src_hd)) {
        memcpy(k->src_hd, ee + 0x36, 16);      /* an xbased image kept in the clear (ex.c) */
    }
    if (ee) {
        k->have_mac = eeprom_mac(ee, en, k->src_mac);
    }
    SDL_free(ee);
    /* the BIOS key: the folder's BIOS and boot ROM, else xemu's (the key is
     * the same on every Xbox); none: why, the folder's if it has them */
    const bool folder_cert =
        cert_from_folder(g_folder, mcpxp, sizeof(mcpxp), flashp, sizeof(flashp), k->cert, fwhy, sizeof(fwhy));
    k->have_cert = folder_cert;
    if (!k->have_cert && toml) {
        char xm[1100] = "", xf[1100] = "";
        toml_value(toml, "bootrom_path", xm, sizeof(xm));
        toml_value(toml, "flashrom_path", xf, sizeof(xf));
        k->have_cert = cert_from_files(xm, xf, k->cert, k->why, sizeof(k->why));
        if (k->have_cert) {
            snprintf(mcpxp, sizeof(mcpxp), "%s", xm);
            snprintf(flashp, sizeof(flashp), "%s", xf);
        } else if (!fwhy[0]) {
            snprintf(fwhy, sizeof(fwhy), "no BIOS and boot ROM in the folder, and from xemu's settings %s", k->why);
        }
    }
    native_hd_key(g_hdd, k->dst_hd);
    native_mac(g_hdd, k->dst_mac);
    char p1[1200];
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    /* the layouts: a folder holding UDATA / TDATA, one of them, title folders, one title's */
    const char *base = base_name(g_folder);
    const char *bsl = strrchr(base, '\\');
    base = bsl ? bsl + 1 : base;
    bool any = false;
    static const char *const areas[2] = {"UDATA", "TDATA"};
    for (int a = 0; a < 2; a++) {
        char sub[1300];
        area_dir(g_folder, areas[a], sub, sizeof(sub));
        if (is_dir(sub)) {
            copy_titles(r, sub, p1, areas[a]);
            any = true;
        } else if (!SDL_strcasecmp(base, areas[a])) {
            copy_titles(r, g_folder, p1, areas[a]);
            any = true;
        }
    }
    if (!any && hex8(base)) {
        copy_title(r, g_folder, base, p1, "UDATA");
    } else if (!any) {
        copy_titles(r, g_folder, p1, "UDATA");
    }
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    if (!r->ntitles) {
        snprintf(rep.error, sizeof(rep.error), "no game saves in %s (folders named by a title ID, as E:\\UDATA has them)",
                 g_folder);
        goto out;
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%ssave_import.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    const char *eep_used = own_eeprom ? own : xemu_eeprom ? eep : "xbased's own";
    if (folder_cert) {
        LOG("folder: %s\nkeys: an Xbox's, from the BIOS %s with the boot ROM %s in the folder, the console's EEPROM "
            "%s\n", g_folder, base_name(flashp), base_name(mcpxp), eep_used);
    } else if (k->have_cert) {
        LOG("folder: %s\nkeys: an Xbox's, from the BIOS %s with the boot ROM %s of xemu's settings %s, the console's "
            "EEPROM %s\n%s%s%s", g_folder, base_name(flashp), base_name(mcpxp), g_toml, eep_used,
            fwhy[0] ? "not the folder's: " : "", fwhy, fwhy[0] ? "\n" : "");
    } else if (!toml) {
        LOG("folder: %s\nkeys: another xbased's, the console's EEPROM %s (no BIOS with the MCPX 1.0 boot ROM in "
            "the folder%s%s)\n", g_folder, eep_used, fwhy[0] ? ": " : "", fwhy);
    } else {
        LOG("folder: %s\nkeys: xemu's settings %s, the console's EEPROM %s, the retail key (the BIOS's not read: "
            "%s)\n", g_folder, g_toml, eep_used, fwhy);
        cert_or_retail(k);
    }
    if (!k->have_cert) {
        /* xbased's roaming key: zero for every title (k->auth calloc'd) */
        k->n = r->ntitles;
        memcpy(k->ids, r->titles, sizeof(uint32_t) * (size_t)r->ntitles);
        for (int i = 0; i < k->n; i++) {
            k->have[i] = true;
        }
    } else {
        title_keys(r, k);
    }
    resign(r, p1, k, &rep, false);
    if (!k->have_cert && rep.unsigned_files) {
        /* not signed as xbased signs: an Xbox's, an Xbox 360's or xemu's
         * saves (a Series X has no xemu, #806), with the retail key */
        LOG("%d files not signed as xbased signs: as an Xbox signs\n", rep.unsigned_files);
        memset(k->have, 0, sizeof(k->have));
        cert_or_retail(k);
        title_keys(r, k);
        XiReport again = {0};
        r->again = true;
        resign(r, p1, k, &again, false);
        rep.resigned += again.resigned;
        rep.unsigned_files = again.unsigned_files;
        rep.no_key = again.no_key;
    }
    note_saves(r, k, g_hdd, own_eeprom || xemu_eeprom);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
out:
    if (r && r->log) {
        fclose(r->log);
    }
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));      /* the keys aren't kept */
    }
    free(k);
    SDL_free(toml);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

void xi_start_folder(const char *folder, const char *toml, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_folder, sizeof(g_folder), "%s", folder);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(folder_thread, "save-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

/* ---- downloads and title updates from a folder (#516): E:\TDATA, a folder
 * holding it, a title's folder in it (its $c downloads, its $u updates), its
 * $c or $u folder, or one download's folder (its ContentMeta.xbx names the
 * title), copied into Partition1's TDATA as they are; their ContentMeta.xbx
 * signed for this console after (xi_resign_downloads). No keys are needed. */

/* p's last part, with either separator, a trailing one left out */
static void last_part(const char *p, char *out, size_t n)
{
    char t[1100];
    snprintf(t, sizeof(t), "%s", p);
    size_t l = strlen(t);
    while (l > 1 && (t[l - 1] == '/' || t[l - 1] == '\\')) {
        t[--l] = 0;
    }
    const char *a = strrchr(t, '/'), *b = strrchr(t, '\\');
    const char *s = a > b ? a : b;
    snprintf(out, n, "%s", s ? s + 1 : t);
}

/* p's folder above it ("" at the top) */
static void parent_of(const char *p, char *out, size_t n)
{
    snprintf(out, n, "%s", p);
    size_t l = strlen(out);
    while (l > 1 && (out[l - 1] == '/' || out[l - 1] == '\\')) {
        out[--l] = 0;
    }
    char *a = strrchr(out, '/'), *b = strrchr(out, '\\');
    char *s = a > b ? a : b;
    if (s) {
        *s = 0;
    } else {
        out[0] = 0;
    }
}

/* A file copied in slices (downloads are larger than saves); false: it
 * couldn't be written */
static bool copy_file_stream(const char *src, const char *dst)
{
    SDL_IOStream *in = SDL_IOFromFile(src, "rb");
    if (!in) {
        return true;    /* unreadable: left out */
    }
    SDL_IOStream *out = SDL_IOFromFile(dst, "wb");
    if (!out) {
        SDL_CloseIO(in);
        return false;
    }
    static uint8_t buf[1 << 20];
    bool ok = true;
    for (;;) {
        const size_t n = SDL_ReadIO(in, buf, sizeof(buf));
        if (!n) {
            break;
        }
        if (SDL_WriteIO(out, buf, n) != n) {
            ok = false;
            break;
        }
    }
    SDL_CloseIO(in);
    ok = SDL_CloseIO(out) && ok;
    return ok;
}

static void copy_content_tree(Run *r, const char *from, const char *to, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    char **names = SDL_GlobDirectory(from, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300], dst[1300];
        if (strpbrk(names[i], "/\\")) {
            continue;   /* (the glob lists the whole tree: this level's own, the call below the rest) */
        }
        snprintf(src, sizeof(src), "%s/%s", from, names[i]);
        snprintf(dst, sizeof(dst), "%s/%s", to, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(src, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            copy_content_tree(r, src, dst, depth + 1);
            continue;
        }
        if (pi.type != SDL_PATHTYPE_FILE) {
            continue;
        }
        if (!copy_file_stream(src, dst)) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", dst);
            break;
        }
        const time_t t = (time_t)(pi.modify_time / 1000000000);
        struct utimbuf u = {t, t};
        utime(dst, &u);
        r->nfiles++;
    }
    SDL_free(names);
}

/* src into TDATA/<id>[/sub] */
static void copy_content(Run *r, const char *src, uint32_t id, const char *tdata, const char *sub)
{
    char to[1400];
    snprintf(to, sizeof(to), "%s/%08x", tdata, id);
    if (sub && sub[0]) {
        SDL_CreateDirectory(to);
        const size_t l = strlen(to);
        snprintf(to + l, sizeof(to) - l, "/%s", sub);
    }
    copy_content_tree(r, src, to, 0);
    add_title(r, id);
}

static void copy_content_titles(Run *r, const char *dir, const char *tdata)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300];
        snprintf(src, sizeof(src), "%s/%s", dir, names[i]);
        if (hex8(names[i]) && is_dir(src)) {
            copy_content(r, src, (uint32_t)strtoul(names[i], NULL, 16), tdata, NULL);
        }
    }
    SDL_free(names);
}

/* the title ID a download's ContentMeta.xbx names (at 0x24), 0 if none */
static uint32_t meta_title(const char *dir)
{
    char p[1300];
    snprintf(p, sizeof(p), "%s/ContentMeta.xbx", dir);
    size_t len = 0;
    uint8_t *d = load(p, &len);
    const uint32_t id = d && len >= 0x28 ? rd32le(d + 0x24) : 0;
    SDL_free(d);
    return id;
}

static int content_thread(void *arg)
{
    (void)arg;
    XiReport rep = {0};
    rep.content = true;
    Run *r = calloc(1, sizeof(Run));
    char p1[1200], tdata[1300], base[300], up[1100], upbase[300], sub[1300];
    uint32_t id;
    if (!r) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    area_dir(p1, "TDATA", tdata, sizeof(tdata));
    SDL_CreateDirectory(tdata);
    last_part(g_folder, base, sizeof(base));
    parent_of(g_folder, up, sizeof(up));
    last_part(up, upbase, sizeof(upbase));
    area_dir(g_folder, "TDATA", sub, sizeof(sub));
    if (is_dir(sub)) {
        copy_content_titles(r, sub, tdata);                 /* a folder holding TDATA */
    } else if (!SDL_strcasecmp(base, "TDATA")) {
        copy_content_titles(r, g_folder, tdata);
    } else if (hex8(base)) {
        copy_content(r, g_folder, (uint32_t)strtoul(base, NULL, 16), tdata, NULL);
    } else if ((!SDL_strcasecmp(base, "$c") || !SDL_strcasecmp(base, "$u")) && hex8(upbase)) {
        copy_content(r, g_folder, (uint32_t)strtoul(upbase, NULL, 16), tdata,
                     base[1] == 'u' || base[1] == 'U' ? "$u" : "$c");
    } else if ((id = meta_title(g_folder)) != 0) {
        char where[400];
        snprintf(where, sizeof(where), "$c/%s", base);      /* one download */
        copy_content(r, g_folder, id, tdata, where);
    } else {
        copy_content_titles(r, g_folder, tdata);            /* title folders */
    }
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    if (!r->ntitles || !r->nfiles) {
        snprintf(rep.error, sizeof(rep.error), "no downloads or updates in %s (E:\\TDATA, a title ID's folder in it, "
                 "or a download's folder with its ContentMeta.xbx)", g_folder);
        goto out;
    }
    for (int i = 0; i < r->ntitles; i++) {
        rep.resigned += xi_resign_downloads(g_hdd, r->titles[i]);
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    rep.ok = true;
out:
    free(r);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

void xi_start_content(const char *folder, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_folder, sizeof(g_folder), "%s", folder);
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(content_thread, "content-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

void xi_start(const char *toml, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_toml, sizeof(g_toml), "%s", toml);
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(import_thread, "xemu-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

bool xi_running(void)
{
    return SDL_GetAtomicInt(&g_running) != 0;
}

bool xi_take_report(XiReport *out)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_have_report, 1, 0)) {
        return false;
    }
    *out = g_report;
    return true;
}

/* ------------------------------------------------------------ downloads */

/* ContentMeta.xbx files under dir, depth levels down: each one signed for
 * this console (HMAC(HMAC(HD key, its title id at 0x24), its header) at 0),
 * re-signed where it isn't. */
static int resign_tree(const char *dir, int depth, const uint8_t hd[16])
{
    int done = 0, n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(p, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY && depth > 0) {
            done += resign_tree(p, depth - 1, hd);
            continue;
        }
        if (pi.type != SDL_PATHTYPE_FILE || SDL_strcasecmp(names[i], "ContentMeta.xbx")) {
            continue;
        }
        size_t len = 0;
        uint8_t *d = load(p, &len);
        const uint32_t size = d && len >= 0x28 ? rd32le(d + 0x18) : 0;
        if (size > 0x14 && size <= len) {
            uint8_t ck[20], sig[20];
            hmac(hd, 16, d + 0x24, 4, ck);
            hmac(ck, 20, d + 0x14, size - 0x14, sig);
            if (memcmp(d, sig, 20)) {
                write_at(p, 0, sig);
                done++;
            }
        }
        SDL_free(d);
    }
    SDL_free(names);
    return done;
}

int xi_resign_downloads(const char *hdd, uint32_t title_id)
{
    char tdata[1200];
    snprintf(tdata, sizeof(tdata), "%s/Partition1/TDATA", hdd);
    char want[16];
    snprintf(want, sizeof(want), "%08x", title_id);
    uint8_t hd[16];
    native_hd_key(hdd, hd);
    int done = 0, n = 0;
    char **names = SDL_GlobDirectory(tdata, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        if (!SDL_strcasecmp(names[i], want)) {     /* the folder's name in either case */
            char p[1300];
            snprintf(p, sizeof(p), "%s/%s", tdata, names[i]);
            done += resign_tree(p, 3, hd);
        }
    }
    SDL_free(names);
    return done;
}

/* ------------------------------------------------------------ memory unit */

/* A memory unit's image (#533): xemu's xmu.img, 8 MB of FATX from its first
 * byte (raw, or qcow2), into the memory unit's folder (<hdd>/../mu, the
 * kernel's: native/kernel/io.c) with its superblock (the unit's name) as
 * <hdd>/../mu.raw; or that folder made into one. The saves re-signed each
 * way with the keys of xemu's files when its xemu.toml is found: into
 * xbased's on the way in, back into xemu's console's on the way out. */

#define MU_IMG_BYTES 0x800000u
#define MU_CLUSTER 16384u
#define MU_DATA 0x2000u
#define MU_NCLUSTERS ((MU_IMG_BYTES - MU_DATA) / MU_CLUSTER)

static char g_img[1100];

static void wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32le(uint8_t *p, uint32_t v)
{
    wr16le(p, (uint16_t)v);
    wr16le(p + 2, (uint16_t)(v >> 16));
}


/* xemu's console's keys (its EEPROM's HD key, its BIOS's certificate key)
 * from the xemu.toml at tomlp, and this one's HD key; false without the
 * EEPROM's. */
static bool xemu_keys(const char *tomlp, const char *hdd, Keys *k)
{
    size_t tn = 0;
    char *toml = tomlp && tomlp[0] ? SDL_LoadFile(tomlp, &tn) : NULL;
    if (!toml) {
        return false;
    }
    char eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "";
    if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        snprintf(eep, sizeof(eep), "%s", tomlp);
        char *sl = strrchr(eep, '/'), *bs = strrchr(eep, '\\');
        sl = bs > sl ? bs : sl;
        snprintf(sl ? sl + 1 : eep, sizeof(eep) - (size_t)(sl ? sl + 1 - eep : 0), "eeprom.bin");
    }
    toml_value(toml, "bootrom_path", mcpxp, sizeof(mcpxp));
    toml_value(toml, "flashrom_path", flashp, sizeof(flashp));
    SDL_free(toml);
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(eep, &en);
    const bool hd = ee && en >= 0x30 && eeprom_hd_key(ee, k->src_hd);
    k->have_mac = hd && eeprom_mac(ee, en, k->src_mac);
    SDL_free(ee);
    if (!hd) {
        return false;
    }
    k->have_cert = cert_from_files(mcpxp, flashp, k->cert, k->why, sizeof(k->why));
    cert_or_retail(k);
    native_hd_key(hdd, k->dst_hd);
    native_mac(hdd, k->dst_mac);
    return true;
}

/* Everything under dir deleted (dir stays). */
static void empty_dir(const char *dir, int depth)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        if (strchr(names[i], '/') || strchr(names[i], '\\')) {
            continue;   /* (a deeper one: its folder's turn) */
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        if (is_dir(p) && depth < 16) {
            empty_dir(p, depth + 1);
        }
        SDL_RemovePath(p);
    }
    SDL_free(names);
}

/* the title folders at the top of a list of copied files ("mu/<id>/...") */
static void titles_of(Run *r)
{
    for (int i = 0; i < r->nfiles; i++) {
        const char *s1 = strchr(r->files[i], '/');
        const char *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        char id[9];
        if (s2 && s2 - s1 == 9) {
            memcpy(id, s1 + 1, 8);
            id[8] = 0;
            if (hex8(id)) {
                add_title(r, (uint32_t)strtoul(id, NULL, 16));
            }
        }
    }
}

/* the image at g_img into the unit's folder (what it held replaced) */
static XiReport mu_import_do(void)
{
    XiReport rep = {0};
    rep.mu = true;
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    Disk disk;
    memset(&disk, 0, sizeof(disk));
    char root[1200], mu[1300], raw[1300];
    snprintf(root, sizeof(root), "%s/..", g_hdd);
    snprintf(mu, sizeof(mu), "%s/mu", root);
    snprintf(raw, sizeof(raw), "%s/mu.raw", root);
    uint8_t sb[8192];           /* the superblock, then the FAT's first page */
    if (!r || !k) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (!disk_open(&disk, g_img)) {
        snprintf(rep.error, sizeof(rep.error), "%s can't be opened", g_img);
        goto out;
    }
    if (disk.size < 0x100000 || disk.size > (64u << 20) || !disk_read(&disk, 0, sb, 4096)) {
        snprintf(rep.error, sizeof(rep.error), "%s isn't a memory unit's image (FATX, as xemu's xmu.img)", g_img);
        goto out;
    }
    if (memcmp(sb, "FATX", 4)) {
        /* never formatted (an empty file of its size, #583): a console
         * finds the unit "isn't working correctly" and erases it, so the
         * unit here is left empty, its image to be made of it (erased) */
        SDL_CreateDirectory(mu);
        empty_dir(mu, 0);
        SDL_RemovePath(raw);
        rep.erased = rep.ok = true;
        goto out;
    }
    if (!fatx_open(&r->fx, &disk, 0, disk.size, 4096)) {
        snprintf(rep.error, sizeof(rep.error), "%s: its FATX can't be read", g_img);
        goto out;
    }
    /* into a folder of its own, then put in the unit's place: a copy that
     * fails partway leaves the unit as it was (its leftovers, newer than the
     * image, would have gone out over it at the next sync) */
    char in[1300], old[1300];
    snprintf(in, sizeof(in), "%s/mu.in", root);
    snprintf(old, sizeof(old), "%s/mu.old", root);
    empty_dir(in, 0);
    SDL_RemovePath(in);
    copy_tree(r, r->fx.root, in, "mu", 0);
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    SDL_CreateDirectory(mu);
    empty_dir(old, 0);
    SDL_RemovePath(old);
    if (!SDL_RenamePath(mu, old)) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's folder is in use (%s)", SDL_GetError());
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    if (!SDL_RenamePath(in, mu)) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's folder can't be replaced (%s)", SDL_GetError());
        SDL_RenamePath(old, mu);
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    empty_dir(old, 0);
    SDL_RemovePath(old);
    /* its superblock (the name; the cluster size as the kernel answers it)
     * and a FAT of the root alone, as the kernel's head of an unwritten unit:
     * the files are the folder's */
    wr32le(sb + 8, 32);
    wr32le(sb + 12, 1);
    memset(sb + 4096, 0, 4096);
    wr16le(sb + 4096, 0xFFF8);
    wr16le(sb + 4098, 0xFFFF);
    SDL_SaveFile(raw, sb, sizeof(sb));
    titles_of(r);
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%smemory_unit.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    LOG("image: %s (%s, %llu bytes)\n", g_img, disk.qcow ? "qcow2" : "raw", (unsigned long long)disk.size);
    if (xemu_keys(g_toml, g_hdd, k)) {
        LOG("keys: xemu's settings %s, BIOS key %s%s\n", g_toml,
            k->retail ? "the retail one, not read from the BIOS: " : "found", k->retail ? k->why : "");
        title_keys(r, k);
        resign(r, root, k, &rep, false);
    } else {
        LOG("keys: none (no xemu settings or EEPROM): the signatures left as they were\n");
        rep.no_keys = true;
    }
    note_saves(r, k, g_hdd, !rep.no_keys);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
out:
    if (r && r->log) {
        fclose(r->log);
    }
    disk_close(&disk);
    free(r ? r->fx.fat : NULL);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));
    }
    free(k);
    return rep;
}

/* ---- the image made: FATX as a console formats a memory unit (the
 * superblock, its 16-bit FAT at 4 KB, 511 clusters of 16 KB from 8 KB, the
 * root folder at cluster 1), the folders and files laid in cluster order */

typedef struct MuImg {
    uint8_t *img;
    uint32_t next;          /* the next free cluster */
    bool full;
} MuImg;

static uint8_t *mi_cluster(MuImg *m, uint32_t c)
{
    return m->img + MU_DATA + (size_t)(c - 1) * MU_CLUSTER;
}

/* n clusters chained, the first one's number (0: no room) */
static uint32_t mi_alloc(MuImg *m, uint32_t n)
{
    if (!n || m->next + n - 1 > MU_NCLUSTERS) {
        m->full = m->full || n;
        return 0;
    }
    const uint32_t first = m->next;
    uint8_t *fat = m->img + 0x1000;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t c = first + i;
        wr16le(fat + c * 2, i + 1 < n ? (uint16_t)(c + 1) : 0xFFFF);
    }
    m->next += n;
    return first;
}

/* FAT date and time (years from 2000), from a host time */
static uint32_t fat_stamp(int64_t ns)
{
    const time_t t = (time_t)(ns / 1000000000);
    struct tm tm;
#ifdef _WIN32
    if (gmtime_s(&tm, &t)) {
        return 0;
    }
#else
    if (!gmtime_r(&t, &tm)) {
        return 0;
    }
#endif
    if (tm.tm_year < 100) {
        return 0;
    }
    const uint32_t date = (uint32_t)((tm.tm_year - 100) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    const uint32_t time = (uint32_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    return date << 16 | time;
}

/* the folder dir laid at its clusters; its first one */
static uint32_t mi_dir(MuImg *m, const char *dir, int depth)
{
    int n = 0, count = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    char name[256];                     /* as the console has it */
    for (int i = 0; names && i < n; i++) {
        nc_name_from_host(names[i], name, sizeof(name));
        count += name_ok(names[i]) && strlen(name) <= 42;
    }
    const uint32_t nc = count ? (uint32_t)(count + 255) / 256 : 1;
    const uint32_t first = mi_alloc(m, nc);
    if (!first) {
        SDL_free(names);
        return 0;
    }
    for (uint32_t i = 0; i < nc; i++) {
        memset(mi_cluster(m, first + i), 0xFF, MU_CLUSTER);     /* the list's end */
    }
    int e = 0;
    for (int i = 0; names && i < n && !m->full; i++) {
        nc_name_from_host(names[i], name, sizeof(name));
        const size_t len = strlen(name);
        if (!name_ok(names[i]) || len > 42) {
            continue;
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(p, &pi)) {
            continue;
        }
        uint32_t at = 0, size = 0;
        uint8_t attr = 0;
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            attr = 0x10;
            at = depth < 16 ? mi_dir(m, p, depth + 1) : 0;
        } else if (pi.type == SDL_PATHTYPE_FILE && pi.size <= MU_IMG_BYTES) {
            size = (uint32_t)pi.size;
            if (size) {
                size_t got = 0;
                uint8_t *d = SDL_LoadFile(p, &got);
                at = d && got == size ? mi_alloc(m, (size + MU_CLUSTER - 1) / MU_CLUSTER) : 0;
                for (uint32_t c = 0; at && c * MU_CLUSTER < size; c++) {
                    const uint32_t k = size - c * MU_CLUSTER < MU_CLUSTER ? size - c * MU_CLUSTER : MU_CLUSTER;
                    memcpy(mi_cluster(m, at + c), d + (size_t)c * MU_CLUSTER, k);
                }
                SDL_free(d);
            }
        } else {
            continue;
        }
        if (m->full) {
            break;
        }
        uint8_t *de = mi_cluster(m, first + (uint32_t)e / 256) + (size_t)(e % 256) * 64;
        memset(de, 0xFF, 64);
        de[0] = (uint8_t)len;
        de[1] = attr;
        memcpy(de + 2, name, len);
        wr32le(de + 0x2C, at);
        wr32le(de + 0x30, size);
        const uint32_t made = fat_stamp(pi.create_time), wrote = fat_stamp(pi.modify_time);
        wr32le(de + 0x34, made ? made : wrote);
        wr32le(de + 0x38, wrote);
        wr32le(de + 0x3C, fat_stamp(pi.access_time) ? fat_stamp(pi.access_time) : wrote);
        e++;
    }
    SDL_free(names);
    return first;
}

/* the unit's folder made into an image at g_img */
static XiReport mu_export_do(void)
{
    XiReport rep = {0};
    rep.mu = rep.mu_out = true;
    snprintf(rep.path, sizeof(rep.path), "%s", g_img);
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    MuImg m = {calloc(1, MU_IMG_BYTES), 1, false};
    char root[1200], mu[1300], raw[1300], tmp[1300], from[1400];
    snprintf(root, sizeof(root), "%s/..", g_hdd);
    snprintf(mu, sizeof(mu), "%s/mu", root);
    snprintf(raw, sizeof(raw), "%s/mu.raw", root);
    snprintf(tmp, sizeof(tmp), "%s/mu-export", root);
    snprintf(from, sizeof(from), "%s", mu);
    if (!r || !k || !m.img) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (xemu_keys(g_toml, g_hdd, k)) {
        /* a copy re-signed for xemu's console, the unit's own files as they are */
        SDL_CreateDirectory(tmp);
        empty_dir(tmp, 0);
        snprintf(from, sizeof(from), "%s/mu", tmp);
        copy_host_tree(r, mu, from, "mu", 0);
        if (r->failed) {
            snprintf(rep.error, sizeof(rep.error), "%s", r->err);
            goto out;
        }
        titles_of(r);
        title_keys(r, k);
        resign(r, tmp, k, &rep, true);
        rep.titles = r->ntitles;
    } else {
        rep.no_keys = true;
    }
    /* the superblock: the unit's own (its name), else a fresh one */
    size_t sn = 0;
    uint8_t *sb = SDL_LoadFile(raw, &sn);
    if (sb && sn >= 4096 && !memcmp(sb, "FATX", 4)) {
        memcpy(m.img, sb, 4096);
    } else {
        memcpy(m.img, "FATX", 4);
        wr32le(m.img + 4, (uint32_t)SDL_GetTicksNS() ^ 0x5842534Du);
        memset(m.img + 18, 0xFF, 4096 - 18);
    }
    SDL_free(sb);
    /* 4 sectors of 4096 bytes a cluster, as a console formats a unit (the
     * unit's own head says 32 of the 512 its device answers here: fatxfs
     * and xemu found the folders past the root empty) */
    wr32le(m.img + 8, 4);
    wr32le(m.img + 12, 1);
    wr16le(m.img + 0x1000, 0xFFF8);
    if (mi_dir(&m, from, 0) != 1 || m.full) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's files don't fit in 8 MB");
        goto out;
    }
    if (!SDL_SaveFile(g_img, m.img, MU_IMG_BYTES)) {
        snprintf(rep.error, sizeof(rep.error), "%s can't be written", g_img);
        goto out;
    }
    rep.files = (int)(m.next - 2);      /* the blocks the dashboard counts used (not the root's) */
    rep.ok = true;
out:
    if (from[0] && strcmp(from, mu)) {
        empty_dir(tmp, 0);
        SDL_RemovePath(tmp);
    }
    free(m.img);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));
    }
    free(k);
    return rep;
}

/* ---- the image linked (#583): the one last brought in or made stays the
 * unit's. The unit's folder and the image are compared with what they
 * were at the last copy (mu.link beside mu.raw): the folder changed (a game
 * saved) goes out to the image, the image changed (xemu wrote it) comes in,
 * the newer of them when both did. xi_mu_sync, before a game starts and
 * after it ends (no game has the unit's files open then). */

typedef struct MuLink {
    char img[1100];
    uint64_t size, fp;
    int64_t mtime;
} MuLink;

static void link_path(const char *hdd, char *out, size_t n)
{
    snprintf(out, n, "%s/../mu.link", hdd);
}

typedef struct FpWalk {
    uint64_t h;
    int64_t newest;
    size_t base;
    int depth;
} FpWalk;

static SDL_EnumerationResult SDLCALL fp_entry(void *ud, const char *dir, const char *name)
{
    FpWalk *w = ud;
    char p[1400];
    const size_t dl = strlen(dir);
    snprintf(p, sizeof(p), "%s%s%s", dir, dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\') ? "" : "/", name);
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(p, &pi)) {
        return SDL_ENUM_CONTINUE;
    }
    /* each entry's own hash, summed: the listing's order doesn't count */
    uint64_t h = 0xCBF29CE484222325ull;
    for (const char *c = strlen(p) > w->base ? p + w->base : p; *c; c++) {
        h = (h ^ (uint8_t)(*c == '\\' ? '/' : *c)) * 0x100000001B3ull;
    }
    h = (h ^ (uint64_t)pi.type) * 0x100000001B3ull;
    if (pi.type == SDL_PATHTYPE_FILE) {
        h = (h ^ pi.size) * 0x100000001B3ull;
        h = (h ^ (uint64_t)pi.modify_time) * 0x100000001B3ull;
    }
    /* a folder's time too: a save deleted changes no file's */
    if (pi.modify_time > w->newest) {
        w->newest = pi.modify_time;
    }
    w->h += h;
    if (pi.type == SDL_PATHTYPE_DIRECTORY && w->depth < 8) {
        w->depth++;
        SDL_EnumerateDirectory(p, fp_entry, w);
        w->depth--;
    }
    return SDL_ENUM_CONTINUE;
}

/* the unit as a number (its files' names, sizes and times, its
 * superblock's bytes: the name the dashboard gave it), and when it last
 * changed */
static uint64_t unit_fp(int64_t *newest)
{
    char mu[1300], raw[1300];
    snprintf(mu, sizeof(mu), "%s/../mu", g_hdd);
    snprintf(raw, sizeof(raw), "%s/../mu.raw", g_hdd);
    FpWalk w = {0x84222325CBF29CE4ull, 0, strlen(mu), 0};
    SDL_EnumerateDirectory(mu, fp_entry, &w);
    size_t n = 0;
    uint8_t *b = SDL_LoadFile(raw, &n);
    for (size_t i = 0; b && i < n; i++) {
        w.h = (w.h ^ b[i]) * 0x100000001B3ull;
    }
    SDL_free(b);
    SDL_PathInfo pi;
    if (SDL_GetPathInfo(raw, &pi) && pi.modify_time > w.newest) {
        w.newest = pi.modify_time;
    }
    if (SDL_GetPathInfo(mu, &pi) && pi.modify_time > w.newest) {
        w.newest = pi.modify_time;      /* (a title's folder deleted) */
    }
    if (newest) {
        *newest = w.newest;
    }
    return w.h;
}

static bool link_read(const char *hdd, MuLink *l)
{
    char p[1200];
    link_path(hdd, p, sizeof(p));
    size_t n = 0;
    char *t = SDL_LoadFile(p, &n);
    if (!t) {
        return false;
    }
    memset(l, 0, sizeof(*l));
    unsigned long long size = 0, fp = 0;
    long long mtime = 0;
    for (char *line = t; line && *line;) {
        char *e = strchr(line, '\n');
        if (e) {
            *e = 0;
        }
        if (!strncmp(line, "img=", 4)) {
            snprintf(l->img, sizeof(l->img), "%s", line + 4);
        } else {
            sscanf(line, "size=%llu", &size);
            sscanf(line, "mtime=%lld", &mtime);
            sscanf(line, "fp=%llu", &fp);
        }
        line = e ? e + 1 : NULL;
    }
    SDL_free(t);
    l->size = size;
    l->mtime = mtime;
    l->fp = fp;
    return l->img[0] != 0;
}

/* g_img the unit's image from now on, as it and the unit are now */
static void link_write(void)
{
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(g_img, &pi)) {
        return;
    }
    char p[1200], t[1400];
    link_path(g_hdd, p, sizeof(p));
    const int n = snprintf(t, sizeof(t), "img=%s\nsize=%llu\nmtime=%lld\nfp=%llu\n", g_img,
                           (unsigned long long)pi.size, (long long)pi.modify_time,
                           (unsigned long long)unit_fp(NULL));
    if (n > 0 && n < (int)sizeof(t)) {
        SDL_SaveFile(p, t, (size_t)n);
    }
}

/* an image brought in: a blank one made from the unit it erased */
static XiReport mu_import_link(void)
{
    XiReport rep = mu_import_do();
    if (rep.ok && rep.erased) {
        XiReport e = mu_export_do();
        if (!e.ok) {
            rep.ok = false;
            snprintf(rep.error, sizeof(rep.error), "%s", e.error);
        }
    }
    if (rep.ok) {
        link_write();
    }
    return rep;
}

static void publish(const XiReport *rep)
{
    g_report = *rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
}

static int mu_import_thread(void *arg)
{
    (void)arg;
    const XiReport rep = mu_import_link();
    publish(&rep);
    return 0;
}

static int mu_export_thread(void *arg)
{
    (void)arg;
    const XiReport rep = mu_export_do();
    if (rep.ok) {
        link_write();
    }
    publish(&rep);
    return 0;
}

bool xi_mu_linked(const char *hdd, char *img, size_t n)
{
    MuLink l;
    const bool ok = link_read(hdd, &l);
    if (ok && img) {
        snprintf(img, n, "%s", l.img);
    }
    return ok;
}

void xi_mu_unlink(const char *hdd)
{
    char p[1200];
    link_path(hdd, p, sizeof(p));
    SDL_RemovePath(p);
}

bool xi_mu_sync(const char *toml, const char *hdd, XiReport *out)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return false;
    }
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    MuLink l;
    SDL_PathInfo pi;
    bool did = false;
    if (link_read(hdd, &l) && SDL_GetPathInfo(l.img, &pi) && pi.type == SDL_PATHTYPE_FILE) {
        snprintf(g_img, sizeof(g_img), "%s", l.img);
        int64_t newest = 0;
        const uint64_t fp = unit_fp(&newest);
        const bool img_new = pi.size != l.size || pi.modify_time != l.mtime, unit_new = fp != l.fp;
        if (img_new || unit_new) {
            /* both changed (the last run ended without its copy out): the
             * one written last */
            const bool in = img_new && (!unit_new || pi.modify_time > newest);
            *out = in ? mu_import_link() : mu_export_do();
            if (!in && out->ok) {
                link_write();
            }
            did = true;
        }
    }
    SDL_SetAtomicInt(&g_running, 0);
    return did;
}

static void mu_start(const char *img, const char *toml, const char *hdd, SDL_ThreadFunction fn)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_img, sizeof(g_img), "%s", img);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(fn, "memory-unit", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

void xi_start_mu_import(const char *img, const char *toml, const char *hdd)
{
    mu_start(img, toml, hdd, mu_import_thread);
}

void xi_start_mu_export(const char *img, const char *toml, const char *hdd)
{
    mu_start(img, toml, hdd, mu_export_thread);
}
