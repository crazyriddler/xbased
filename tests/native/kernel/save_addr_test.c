/*
 * Saves that hold addresses in RAM, read with the block they are of
 * elsewhere (native/kernel/save_addr.c): Psi-Ops' two layouts, put together
 * here as the game writes them, and the same ones with bytes changed, which
 * may move nothing but must stay within the save.
 */
#include "native/kernel/save_addr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TITLE = 0x4D570016, SIZE = 0x11800, FROM = 0x829DB000, TO = 0x829D1000 };

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

/* A stream in the making: blocks from 20 on, names from the end down. */
typedef struct Out {
    uint8_t *s;
    uint32_t size, at, names, block;
} Out;

static uint32_t name(Out *o, const char *n)
{
    o->names -= (uint32_t)strlen(n) + 1;
    memcpy(o->s + o->names, n, strlen(n) + 1);
    return o->names;
}

static void block(Out *o, uint32_t kind, uint32_t what)
{
    o->block = o->at;
    wr32(o->s + o->at, kind);
    wr32(o->s + o->at + 12, what);
    o->at += 16;
}

static void value(Out *o, const char *n, const void *d, uint32_t len)
{
    wr32(o->s + o->at, name(o, n) << 14 | len);
    memcpy(o->s + o->at + 4, d, len);
    wr32(o->s + o->block + 4, o->at + 4 + len - o->block);
    o->at = (o->at + 4 + len + 3) & ~3u;
}

static void begin(Out *o, uint8_t *s, uint32_t size)
{
    *o = (Out){s, size, 20, size, 0};
    memset(s, 0, size);
}

static void end(Out *o)
{
    wr32(o->s, 1);
    wr32(o->s + 8, o->names);
    wr32(o->s + 12, o->at);
    wr32(o->s + 16, o->size);
}

/* The save with the level at base, six addresses in it; raw: what values
 * that only look like one of them hold. */
static void make(uint8_t *d, uint32_t version, uint32_t base, uint32_t raw)
{
    const uint32_t head = version == 12 ? 0xA0 : 0xB0;
    const uint32_t near_zero[4] = {0, 0x82B03C30, 0, 0};    /* a position, not an address */
    const uint32_t list[4] = {3, base + 0x20, base + 0x1B3FE0, raw + 0x1B4000};     /* (the last: past the block) */
    uint8_t in[203];
    Out o;
    memset(d, 0, SIZE);
    wr32(d, version);
    strcpy((char *)d + 4, "$Change: 56075 $");
    wr32(d + head - 20, 0x180000);
    wr32(d + head - 16, base);

    begin(&o, in, sizeof(in));
    block(&o, 2, base + 0xBC740);
    value(&o, "position", near_zero, 16);
    value(&o, "On", "\1", 1);
    end(&o);

    Out s;
    begin(&s, d + head, SIZE - head);
    block(&s, 4, name(&s, "GameStatus"));
    value(&s, "PlayMode", &raw, 4);
    block(&s, 2, base + 0x60);
    value(&s, "orientation", near_zero, 16);
    value(&s, "MaterialMask", "\4\40\0", 3);
    block(&s, 3, name(&s, "segC6"));
    value(&s, "Locators", list, 16);
    value(&s, "Hibernators", in, sizeof(in));
    block(&s, 2, base);
    value(&s, "closed", "\0\0\0", 4);
    end(&s);
}

int main(void)
{
    static uint8_t d[SIZE], want[SIZE], was[SIZE];
    CHECK(nc_save_addr_block(TITLE) == 0x1B4000, "the block's size");
    CHECK(!nc_save_addr_block(0x4D530004), "another title's");
    for (uint32_t version = 12; version <= 13; version++) {
        make(d, version, FROM, FROM);
        make(want, version, TO, FROM);
        memcpy(was, d, SIZE);
        CHECK(!nc_save_addr_move(TITLE, d, SIZE, FROM) && !memcmp(d, was, SIZE), "version %u: where it was", version);
        CHECK(!nc_save_addr_move(0x4D530004, d, SIZE, TO) && !memcmp(d, was, SIZE), "another title's");
        CHECK(!nc_save_addr_move(TITLE, d, 0x40, TO) && !memcmp(d, was, SIZE), "a piece of it");
        const unsigned n = nc_save_addr_move(TITLE, d, SIZE, TO);
        CHECK(n == 6, "version %u: %u addresses", version, n);
        CHECK(!memcmp(d, want, SIZE), "version %u: what it holds", version);
        CHECK(nc_save_addr_move(TITLE, d, SIZE, FROM) == n && !memcmp(d, was, SIZE), "version %u: and back", version);
    }
    make(d, 11, FROM, FROM);
    memcpy(was, d, SIZE);
    CHECK(!nc_save_addr_move(TITLE, d, SIZE, TO) && !memcmp(d, was, SIZE), "a version not known");

    /* damaged ones, each on the heap so that a step outside is seen */
    srand(1);
    for (unsigned i = 0; i < 20000; i++) {
        uint8_t *h = malloc(SIZE);
        make(d, 12 + (i & 1), FROM, FROM);
        memcpy(h, d, SIZE);
        for (unsigned k = 0; k < 1 + i % 5; k++) {
            h[0xA0 + rand() % 0x200] = (uint8_t)rand();
        }
        nc_save_addr_move(TITLE, h, SIZE, TO);
        free(h);
    }
    printf("save_addr_test: %s\n", g_fail ? "FAILED" : "ok");
    return g_fail != 0;
}
