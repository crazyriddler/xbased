/*
 * xbased native core — no GP recompiler on this host (dsp_rec.h): the
 * interpreter (dsp_cpu.c) runs the GP's program.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "dsp_rec.h"

bool dsp_rec_run(DSPState *dsp, int cycles)
{
    return false;
}

bool dsp_rec_available(DSPState *dsp)
{
    return false;
}

void dsp_rec_destroy(DSPState *dsp)
{
}

void dsp_rec_frame_stats(DSPState *dsp)
{
}

int dsp_rec_selftest(int programs, uint32_t seed)
{
    return -1;
}
