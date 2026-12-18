/*
 * xbased native core — a host fault's signal frame on Linux aarch64: the
 * records the kernel puts behind the registers (fpsimd_context for the
 * FP/SIMD registers, esr_context for a data abort's syndrome).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef NATIVE_CORE_FAULT_A64_H
#define NATIVE_CORE_FAULT_A64_H

#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>
#include <asm/sigcontext.h>

/* The frame's record with this magic (FPSIMD_MAGIC, ESR_MAGIC), or NULL */
static inline struct _aarch64_ctx *nc_a64_record(const ucontext_t *uc, uint32_t magic)
{
    const uint8_t *area = (const uint8_t *)uc->uc_mcontext.__reserved;
    for (size_t off = 0; off + sizeof(struct _aarch64_ctx) <= sizeof(uc->uc_mcontext.__reserved);) {
        struct _aarch64_ctx *h = (struct _aarch64_ctx *)(area + off);
        if (h->magic == magic) {
            return h;
        }
        if (!h->magic || !h->size) {
            break;
        }
        off += h->size;
    }
    return NULL;
}

static inline struct fpsimd_context *nc_a64_fpsimd(const ucontext_t *uc)
{
    return (struct fpsimd_context *)nc_a64_record(uc, FPSIMD_MAGIC);
}

/* A data abort's ESR_EL1, 0 when the frame has none */
static inline uint64_t nc_a64_esr(const ucontext_t *uc)
{
    const struct esr_context *e = (const struct esr_context *)nc_a64_record(uc, ESR_MAGIC);
    return e ? e->esr : 0;
}

#endif
