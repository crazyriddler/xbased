/*
 * Host test of where the kernel puts a title's reservations
 * (native/kernel/mm.c), as the console's kernel does: past the last one made,
 * into the lowest hole that holds them once there's no room there. The first
 * addresses are the ones Jet Set Radio Future gets from the console's own
 * kernel as it starts (#868).
 *
 * Built by tools/native/host-tests.sh.
 */
#include "native/kernel/kernel.h"
#include "native/state/sections.h"
#include "native/state/state.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------ what it calls elsewhere */

struct NcFrame {
    uint32_t r[8];
};
static struct { const char *name; NcKFn fn; } g_impl[64];
static unsigned g_nimpl;

void nc_kernel_impl(NcKernel *k, const char *name, NcKFn fn)
{
    (void)k;
    if (g_nimpl < sizeof(g_impl) / sizeof(g_impl[0])) {
        g_impl[g_nimpl].name = name;
        g_impl[g_nimpl++].fn = fn;
    }
}

static uint8_t g_mem[NC_PAGE];      /* guest page 0: the calls' parameters */
static NcVm g_vm;
static NcKernel g_k;

struct NcKernel *nc_state_kernel(void) { return &g_k; }
uint32_t nc_frame_gpr(const NcFrame *f, int reg) { return f->r[reg]; }
void nc_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len) { (void)cpu; (void)va; (void)len; }
const char *nc_io_state_drain(NcKernel *k, uint64_t timeout_ns) { (void)k; (void)timeout_ns; return NULL; }
void nc_kernel_av_device(NcKernel *k, NcFrame *f, bool made) { (void)k; (void)f; (void)made; }
void nc_kernel_frame_chain(NcKernel *k, NcFrame *f, char *buf, size_t len) { (void)k; (void)f; (void)len; buf[0] = 0; }
uint32_t nc_pool_give_back(NcKernel *k) { (void)k; return 0; }
uint32_t nc_pool_spare_bytes(NcKernel *k) { (void)k; return 0; }
uint32_t nc_ps_over_bytes(NcKernel *k) { (void)k; return 0; }
uint32_t nc_ps_over_give_back(NcKernel *k, uint32_t want) { (void)k; (void)want; return 0; }
bool nc_ps_stack_alloc(NcKernel *k, uint32_t size, uint32_t *base) { (void)k; (void)size; (void)base; return false; }
void nc_ps_stack_free(NcKernel *k, uint32_t base, uint32_t size) { (void)k; (void)base; (void)size; }

/* No physical memory: the test only reserves, and a commit fails. */
NcVmDma nc_vm_dma;
void (*nc_vm_read_hook)(uint32_t va, uint32_t len);
uint32_t (*nc_vm_short_hook)(NcVm *vm, uint32_t want);
uint32_t nc_vm_alloc_phys(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi)
{
    (void)vm; (void)len; (void)lo; (void)hi;
    return UINT32_MAX;
}
uint32_t nc_vm_alloc_phys_compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
    (void)vm; (void)len; (void)lo; (void)hi; (void)align; (void)moved;
    return UINT32_MAX;
}
uint32_t nc_vm_alloc_phys_compact_known(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                                        uint32_t *moved)
{
    return nc_vm_alloc_phys_compact(vm, len, lo, hi, align, moved);
}
uint32_t nc_vm_alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
    return nc_vm_alloc_phys_compact(vm, len, lo, hi, align, moved);
}
uint32_t nc_vm_hold_for_pool(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint8_t mark,
                             uint32_t *moved)
{
    (void)mark;
    return nc_vm_alloc_phys_compact(vm, len, lo, hi, align, moved);
}
uint32_t nc_vm_shadow_alloc(NcVm *vm, uint32_t len, uint32_t align, uint8_t mark)
{
    (void)vm; (void)len; (void)align; (void)mark;
    return UINT32_MAX;
}
bool nc_vm_shadow_open(NcVm *vm) { (void)vm; return false; }
bool nc_vm_claim_phys(NcVm *vm, uint32_t pa, uint32_t len) { (void)vm; (void)pa; (void)len; return false; }
uint32_t nc_vm_free_bytes(const NcVm *vm) { (void)vm; return 0; }
uint8_t nc_vm_free_mark(const NcVm *vm) { (void)vm; return 0; }
void nc_vm_free_phys(NcVm *vm, uint32_t pa, uint32_t len) { (void)vm; (void)pa; (void)len; }
void nc_vm_free_runs(const NcVm *vm, char *buf, size_t len) { (void)vm; (void)len; buf[0] = 0; }
void nc_vm_guest_ro(NcVm *vm, uint32_t va, uint32_t len, bool ro) { (void)vm; (void)va; (void)len; (void)ro; }
bool nc_vm_guest_ro_has(const NcVm *vm, uint32_t va) { (void)vm; (void)va; return false; }
bool nc_vm_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len) { (void)vm; (void)va; (void)pa; (void)len; return false; }
bool nc_vm_unmap(NcVm *vm, uint32_t va, uint32_t len) { (void)vm; (void)va; (void)len; return true; }
bool nc_vm_noaccess_has(NcVm *vm, uint32_t pa) { (void)vm; (void)pa; return false; }
void nc_vm_pin(NcVm *vm, uint32_t pa, bool known, int lock) { (void)vm; (void)pa; (void)known; (void)lock; }
void nc_vm_release_mark(NcVm *vm, uint8_t mark) { (void)vm; (void)mark; }
uint32_t nc_vm_settle_low(NcVm *vm, uint32_t pa) { (void)vm; return pa; }

/* --------------------------------------------------------------- the calls */

#define COMMIT   0x1000u
#define RESERVE  0x2000u
#define RELEASE  0x8000u
#define TOP_DOWN 0x100000u

static NcKFn impl(const char *name)
{
    for (unsigned i = 0; i < g_nimpl; i++) {
        if (!strcmp(g_impl[i].name, name)) {
            return g_impl[i].fn;
        }
    }
    printf("FAIL no %s\n", name);
    exit(1);
}

/* The base it gave, 0 as the call failed. */
static uint32_t alloc_at(uint32_t base, uint32_t size, uint32_t type)
{
    NcFrame f = {{0}};
    const uint32_t a[5] = {0x10, 0, 0x14, type, 4 /* PAGE_READWRITE */};
    nc_wr32(g_mem + 0x10, base);
    nc_wr32(g_mem + 0x14, size);
    return (uint32_t)impl("NtAllocateVirtualMemory")(&g_k, &f, a) ? 0 : nc_rd32(g_mem + 0x10);
}
static uint32_t reserve(uint32_t size) { return alloc_at(0, size, RESERVE); }

static bool release(uint32_t base, uint32_t size)
{
    NcFrame f = {{0}};
    const uint32_t a[3] = {0x10, 0x14, RELEASE};
    nc_wr32(g_mem + 0x10, base);
    nc_wr32(g_mem + 0x14, size);
    return !(uint32_t)impl("NtFreeVirtualMemory")(&g_k, &f, a);
}

static int g_fail;
static void want(int line, uint32_t got, uint32_t expected)
{
    if (got != expected) {
        printf("FAIL %s:%d %08x, not %08x\n", __FILE__, line, got, expected);
        g_fail++;
    }
}
#define WANT(got, expected) want(__LINE__, got, expected)

static void title(uint32_t image)
{
    nc_mm_end(false);
    nc_mm_note_image(0x10000, image);
}

int main(void)
{
    g_vm.base = g_mem;
    g_vm.pte = calloc((1ull << 32) / NC_PAGE, sizeof(uint32_t));
    g_k.vm = &g_vm;
    if (!g_vm.pte) {
        return 1;
    }
    nc_mm_register(&g_k);

    /* one after the other from the image on, 64 KiB apart at least */
    static const uint32_t start[][2] = {
        {0x100000, 0x00290000}, {0x1000, 0x00390000}, {0x8000, 0x003A0000}, {0x1000, 0x003B0000},
        {0x2000, 0x003C0000}, {0x50000, 0x003D0000}, {0x1000, 0x00420000}, {0x100000, 0x00430000},
        {0x200000, 0x00530000}, {0x1000, 0x00730000},
    };
    title(0x27F000);
    for (unsigned i = 0; i < sizeof(start) / sizeof(start[0]); i++) {
        WANT(reserve(start[i][0]), start[i][1]);
    }

    /* what was given back stays unused while there's room past the last one,
     * whose own place goes again */
    WANT(release(0x003A0000, 0), true);
    WANT(release(0x00430000, 0), true);
    WANT(reserve(0x1000), 0x00740000);
    WANT(release(0x00740000, 0), true);
    WANT(reserve(0x3000), 0x00740000);

    /* one asked for at an address far past it isn't the last one, one up to
     * 64 KiB past its end is */
    WANT(alloc_at(0x20000000, 0x10000, RESERVE), 0x20000000);
    WANT(reserve(0x1000), 0x00750000);
    WANT(alloc_at(0x00760000, 0x1000, RESERVE), 0x00760000);
    WANT(reserve(0x1000), 0x00770000);
    WANT(alloc_at(0x003A0000, 0x1000, RESERVE), 0x003A0000);
    WANT(reserve(0x1000), 0x00430000);

    /* a state in between */
    NcBuf b = {0};
    WANT(nc_mm_state_save(&b), true);
    title(0x100000);
    NcRd r = {b.p, b.len, 0, false};
    WANT(nc_mm_state_load(&r, NC_STATE_V_MM), true);
    WANT(reserve(0x1000), 0x00440000);

    /* one from before v4, without the last one: the one with the most room past it */
    memmove(b.p + 20, b.p + 24, b.len - 24);
    r = (NcRd){b.p, b.len - 4, 0, false};
    WANT(nc_mm_state_load(&r, 3), true);
    WANT(reserve(0x1000), 0x20010000);
    nc_buf_free(&b);

    /* no room past the last one: the lowest hole that holds it, and on from there */
    title(0x27F000);
    WANT(reserve(0x20000), 0x00290000);
    WANT(reserve(0x10000), 0x002B0000);
    WANT(reserve(0x10000), 0x002C0000);
    WANT(release(0x00290000, 0), true);
    WANT(reserve(0x7FFE0000 - 0x002D0000 - 0x10000), 0x002D0000);
    WANT(reserve(0x20000), 0x00290000);
    WANT(reserve(0x8000), 0x7FFD0000);
    WANT(reserve(0x1000), 0);

    /* a part of the last one given back: the lower part stays the last one,
     * the upper one is it when less than 64 KiB went between them; one that
     * loses its start stays it */
    title(0x27F000);
    WANT(reserve(0x100000), 0x00290000);
    WANT(release(0x002B0000, 0x20000), true);
    WANT(reserve(0x10000), 0x002B0000);
    WANT(reserve(0x10000), 0x002C0000);     /* no room to spare: the lowest hole */
    WANT(reserve(0x10000), 0x00390000);
    title(0x27F000);
    WANT(reserve(0x100000), 0x00290000);
    WANT(release(0x002A0000, 0x8000), true);
    WANT(reserve(0x10000), 0x00390000);
    WANT(release(0x00390000, 0x4000), true);
    WANT(reserve(0x10000), 0x003A0000);
    WANT(release(0x002A8000, 0), true);
    WANT(reserve(0x10000), 0x003B0000);

    /* a commit without memory for it leaves nothing behind */
    WANT(alloc_at(0, 0x10000, COMMIT), 0);
    WANT(reserve(0x10000), 0x003C0000);

    /* from the top */
    WANT(alloc_at(0, 0x11000, RESERVE | TOP_DOWN), 0x7FFC0000);
    WANT(alloc_at(0, 0x1000, RESERVE | TOP_DOWN), 0x7FFB0000);
    WANT(reserve(0x1000), 0x003D0000);

    free(g_vm.pte);
    printf(g_fail ? "%d checks failed\n" : "all as on the console\n", g_fail);
    return g_fail != 0;
}
