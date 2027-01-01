/*
 * xbased native core — saves that hold addresses in RAM (save_addr.h).
 *
 * Psi-Ops': a header (its size is the version's: 12 on the USA's disc, 13 on
 * the PAL one), the block's address 16 bytes before its end, then a stream of
 * named values: 20 bytes (at 8 where its names start, at 12 where its blocks
 * end, at 16 its size), the blocks, the names. A block: its kind, its size
 * (24 bits at 4), at 12 the address of the object it is about (kind 2) or a
 * name, and its values from 16 on, each a word (where its name is << 14 |
 * bytes) and the bytes, to a multiple of 4. Two values hold addresses:
 * "Locators" (how many, then them), and "Hibernators", a stream itself.
 */
#include "native/kernel/save_addr.h"

#include <string.h>

enum {
    PSI_TITLE = 0x4D570016,
    PSI_BLOCK = 0x1B4000,
    PSI_SIZE = 0x11800,
    STREAM_HEAD = 20,
    BLOCK_HEAD = 16,
    BLOCK_OBJECT = 2,
};

typedef struct Move {
    uint8_t *d;
    uint32_t from, to;
    unsigned n;
} Move;

static uint32_t rd32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void move_at(Move *m, size_t at)
{
    const uint32_t off = rd32(m->d + at) - m->from;
    if (off < PSI_BLOCK) {
        const uint32_t va = m->to + off;
        for (unsigned i = 0; i < 4; i++) {
            m->d[at + i] = (uint8_t)(va >> 8 * i);
        }
        m->n++;
    }
}

static bool named(const uint8_t *s, uint32_t size, uint32_t name, const char *want)
{
    const size_t len = strlen(want) + 1;
    return name < size && len <= size - name && !memcmp(s + name, want, len);
}

/* The stream of len bytes at at. */
static void stream(Move *m, size_t at, size_t len, bool inner)
{
    const uint8_t *s = m->d + at;
    if (len < STREAM_HEAD) {
        return;
    }
    const uint32_t end = rd32(s + 12), size = rd32(s + 16);
    if (size > len || end > size) {
        return;
    }
    for (uint32_t b = STREAM_HEAD, next; b + BLOCK_HEAD <= end; b = next) {
        const uint32_t bsize = rd32(s + b + 4) & 0xFFFFFF;
        if (bsize < BLOCK_HEAD || bsize > end - b) {
            return;
        }
        next = (b + bsize + 3) & ~3u;
        if (s[b] == BLOCK_OBJECT) {
            move_at(m, at + b + 12);
        }
        for (uint32_t v = b + BLOCK_HEAD; v + 4 <= b + bsize;) {
            const uint32_t word = rd32(s + v), name = word >> 14, bytes = word & 0x3FFF;
            v += 4;
            if (bytes > b + bsize - v) {
                break;
            }
            if (bytes >= 4 && named(s, size, name, "Locators")) {
                for (uint32_t i = 1; i <= rd32(s + v) && 4 * i + 4 <= bytes; i++) {
                    move_at(m, at + v + 4 * i);
                }
            } else if (!inner && named(s, size, name, "Hibernators")) {
                stream(m, at + v, bytes, true);
            }
            v = (v + bytes + 3) & ~3u;
        }
    }
}

uint32_t nc_save_addr_block(uint32_t title_id)
{
    return title_id == PSI_TITLE ? PSI_BLOCK : 0;
}

unsigned nc_save_addr_move(uint32_t title_id, uint8_t *d, size_t n, uint32_t base)
{
    if (title_id != PSI_TITLE || n != PSI_SIZE || memcmp(d + 4, "$Change: ", 9)) {
        return 0;
    }
    const uint32_t version = rd32(d), head = version == 12 ? 0xA0 : version == 13 ? 0xB0 : 0;
    if (!head) {
        return 0;
    }
    Move m = {d, rd32(d + head - 16), base, 0};
    if (m.from == base || m.from >> 28 != 8 || (m.from & 0xFFF)) {
        return 0;
    }
    stream(&m, head, n - head, false);
    move_at(&m, head - 16);
    return m.n;
}
