// Copyright 2026 HEEPsilon contributors
// Licensed under the Apache License, Version 2.0, see LICENSE for details.
// SPDX-License-Identifier: Apache-2.0
//
// Driver for hw/rtl/bus_disturber.sv: a configurable source of bus contention.
// Transparent after reset (all window delays 0, traffic master off).
//
// Slow windows: an access to window k completes only after its delay. The
// unit sits behind X-HEEP's internal bus, so a pending access holds the
// shared bus path (like a slow memory). Any master can access a window —
// CPU, DMA, CGRA, or the unit's own traffic master.
//
// Traffic master: one access at a time to [addr, addr + span), during the
// first `active` cycles of every `period`-cycle period (period 0: always).
// Full-word accesses only.

#ifndef BUS_DISTURBER_H_
#define BUS_DISTURBER_H_

#include <stdint.h>
#include "heepsilon.h"

#define BD_CTRL_OFF        0x000
#define BD_TG_ADDR_OFF     0x004
#define BD_TG_SPAN_OFF     0x008
#define BD_TG_PERIOD_OFF   0x00C
#define BD_TG_ACTIVE_OFF   0x010
#define BD_TG_WDATA_OFF    0x014
#define BD_TG_REQS_OFF     0x020
#define BD_TG_WAIT_GNT_OFF 0x024
#define BD_TG_WAIT_RSP_OFF 0x028
#define BD_DELAY_OFF(k)    (0x040 + 4 * (k))
#define BD_ACCESSES_OFF(k) (0x060 + 4 * (k))
#define BD_WINDOW_OFF(k)   (0x800 + 0x100 * (k))

#define BD_CTRL_TG_EN      (1u << 0)
#define BD_CTRL_TG_WRITE   (1u << 1)
#define BD_CTRL_CLEAR      (1u << 2)

#define BD_NUM_WINDOWS     4

#define BD_REG(off) (*(volatile uint32_t *)(DISTURB_PERIPH_START_ADDRESS + (off)))

/* Address of slow window k, for any master to access */
#define BD_WINDOW_ADDR(k) (DISTURB_PERIPH_START_ADDRESS + BD_WINDOW_OFF(k))

static inline void bd_set_window_delay(int k, uint32_t cycles) { BD_REG(BD_DELAY_OFF(k)) = cycles; }
static inline uint32_t bd_window_accesses(int k) { return BD_REG(BD_ACCESSES_OFF(k)); }

/* Configure the traffic master; it stays off until bd_tg_start() */
static inline void bd_tg_config(uint32_t addr, uint32_t span, uint32_t period,
                                uint32_t active, uint32_t wdata)
{
    BD_REG(BD_TG_ADDR_OFF)   = addr;
    BD_REG(BD_TG_SPAN_OFF)   = span;
    BD_REG(BD_TG_PERIOD_OFF) = period;
    BD_REG(BD_TG_ACTIVE_OFF) = active;
    BD_REG(BD_TG_WDATA_OFF)  = wdata;
}

static inline void bd_tg_start(int write) { BD_REG(BD_CTRL_OFF) = BD_CTRL_TG_EN | (write ? BD_CTRL_TG_WRITE : 0); }
static inline void bd_tg_stop(void)       { BD_REG(BD_CTRL_OFF) = 0; }

/* Clear all counters (traffic master and window access counts); master off */
static inline void bd_clear(void) { BD_REG(BD_CTRL_OFF) = BD_CTRL_CLEAR; }

static inline uint32_t bd_tg_reqs(void)     { return BD_REG(BD_TG_REQS_OFF); }
static inline uint32_t bd_tg_wait_gnt(void) { return BD_REG(BD_TG_WAIT_GNT_OFF); }
static inline uint32_t bd_tg_wait_rsp(void) { return BD_REG(BD_TG_WAIT_RSP_OFF); }

/* Back to the reset state: master off, all delays 0, counters cleared */
static inline void bd_reset(void)
{
    bd_clear();
    for (int k = 0; k < BD_NUM_WINDOWS; k++) bd_set_window_delay(k, 0);
}

#endif  // BUS_DISTURBER_H_
