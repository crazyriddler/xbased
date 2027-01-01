/*
 * xbased native core — saves that hold addresses in RAM.
 *
 * Psi-Ops: The Mindgate Conspiracy's saves name a level's objects by where
 * they are in memory, and say where that memory was: the same place every
 * time on a console. In xbased it moved from one version to another, and
 * isn't the console's: with a save from there the game read objects where
 * none were, and crashed as the level started (#1006).
 */
#ifndef XBASED_NATIVE_KERNEL_SAVE_ADDR_H
#define XBASED_NATIVE_KERNEL_SAVE_ADDR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The size of the contiguous block that title_id's saves hold addresses of,
 * 0: they hold none. */
uint32_t nc_save_addr_block(uint32_t title_id);

/* The n bytes at d, a save of title_id's as it has read it: its addresses
 * made the same places of that block where it is now (base). Returns how
 * many, 0 with d unchanged: not a save, or one made with the block there. */
unsigned nc_save_addr_move(uint32_t title_id, uint8_t *d, size_t n, uint32_t base);

#ifdef __cplusplus
}
#endif

#endif
