/*
 * xbased native core — the core's faults on Linux aarch64: one SIGSEGV and
 * SIGBUS handler hands them to nc_core_fault (MMIO, the dirty tracking, a
 * title's pager, a guest's own page fault) with the signal's own ucontext,
 * as fault_win.c does with an exception's CONTEXT. Faults that aren't the
 * core's go to the previous disposition (a crash report, the default
 * action). The ucontext helpers of cpu.h live here for every backend.
 *
 * SA_NODEFER: the core leaves a handler by nc_longjmp (fault scopes), and the
 * signal must not stay blocked behind it.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "native/core/core.h"
#include "native/core/fault_a64.h"

#include <signal.h>
#include <string.h>

static NcCore *g_fault_core;
static struct sigaction g_old_segv, g_old_bus;

static void chain(const struct sigaction *old, int sig, siginfo_t *si, void *uc)
{
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) {
            old->sa_sigaction(sig, si, uc);
            return;
        }
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
        return;
    }
    /* the default: a crash, with the core it leaves */
    signal(sig, SIG_DFL);
    raise(sig);
}

static void on_signal(int sig, siginfo_t *si, void *uc)
{
    if (g_fault_core && nc_core_fault(g_fault_core, sig, si, uc)) {
        return;
    }
    chain(sig == SIGBUS ? &g_old_bus : &g_old_segv, sig, si, uc);
}

void nc_core_fault_install(NcCore *c)
{
    static bool installed;
    g_fault_core = c;
    if (!installed) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_signal;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &g_old_segv);
        sigaction(SIGBUS, &sa, &g_old_bus);
        installed = true;
    }
}

uintptr_t nc_cpu_context_pc(const void *ucontext)
{
    return (uintptr_t)((const ucontext_t *)ucontext)->uc_mcontext.pc;
}

bool nc_cpu_fault_is_write(const void *ucontext)
{
    /* ISS.WnR of a data abort */
    return (nc_a64_esr(ucontext) >> 6) & 1;
}
