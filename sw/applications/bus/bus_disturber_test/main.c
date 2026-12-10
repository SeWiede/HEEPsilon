/*
 * bus_disturber_test — functional test of hw/rtl/bus_disturber.sv
 *
 *   1. reset state: master off, delays 0, window reads as fast as a register
 *   2. window delay: CPU read time grows by the programmed delay
 *   3. scratch words and per-window access counters
 *   4. traffic master, reads: full rate vs. 10% duty, counters
 *   5. traffic master, writes: data lands at the target address
 *   6. traffic master on a slow window: response wait counter; CPU slowdown
 *      is reported, not checked (it depends on the bus topology)
 *
 * Timing uses mcycle (no bus access).
 */

#include <stdio.h>
#include <stdint.h>

#include "csr.h"
#include "core_v_mini_mcu.h"
#include "heepsilon.h"
#include "bus_disturber.h"

static int errors;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("  FAIL: %s\n", what);
        errors++;
    }
}

static inline uint32_t cycles(void)
{
    uint32_t c;
    CSR_READ(CSR_REG_MCYCLE, &c);
    return c;
}

static uint32_t time_window_read(int k)
{
    uint32_t t0 = cycles();
    volatile uint32_t v = *(volatile uint32_t *)BD_WINDOW_ADDR(k);
    uint32_t t1 = cycles();
    (void)v;
    return t1 - t0;
}

static uint32_t time_busy_loop(void)
{
    uint32_t t0 = cycles();
    for (volatile int i = 0; i < 200; i++) ;
    return cycles() - t0;
}

static void wait_cycles(uint32_t n)
{
    uint32_t t0 = cycles();
    while (cycles() - t0 < n) ;
}

static volatile uint32_t tg_target[64] __attribute__((aligned(4)));

int main(void)
{
    CSR_WRITE(CSR_REG_MCOUNTINHIBIT, 0);

    printf("[1] reset state\n");
    check(BD_REG(BD_CTRL_OFF) == 0, "CTRL not 0 after reset");
    for (int k = 0; k < BD_NUM_WINDOWS; k++)
        check(BD_REG(BD_DELAY_OFF(k)) == 0, "window delay not 0 after reset");
    uint32_t base = time_window_read(0);
    uint32_t reg  = (uint32_t)0;
    {
        uint32_t t0 = cycles();
        volatile uint32_t v = BD_REG(BD_TG_REQS_OFF);
        reg = cycles() - t0;
        (void)v;
    }
    printf("  window read %u cycles, register read %u cycles\n", (unsigned)base, (unsigned)reg);
    check(base <= reg + 2, "window at delay 0 slower than a register read");

    printf("[2] window delay\n");
    static const uint32_t D[] = {0, 10, 50, 200, 1000};
    uint32_t t[5];
    for (int i = 0; i < 5; i++) {
        bd_set_window_delay(0, D[i]);
        t[i] = time_window_read(0);
        printf("  delay=%-4u read=%u cycles (extra %d)\n", (unsigned)D[i], (unsigned)t[i],
               (int)(t[i] - t[0]));
        check(t[i] >= t[0] + D[i] && t[i] <= t[0] + D[i] + 4, "read time != base + delay");
    }
    bd_set_window_delay(0, 0);

    printf("[3] scratch words and access counters\n");
    bd_clear();
    for (int k = 0; k < BD_NUM_WINDOWS; k++)
        *(volatile uint32_t *)BD_WINDOW_ADDR(k) = 0xA0 + k;
    for (int k = 0; k < BD_NUM_WINDOWS; k++)
        check(*(volatile uint32_t *)BD_WINDOW_ADDR(k) == 0xA0u + k, "scratch word mismatch");
    for (int k = 0; k < BD_NUM_WINDOWS; k++)
        check(bd_window_accesses(k) == 2, "window access count != 2");
    /* any word inside the 256-byte window maps to the same window */
    check(*(volatile uint32_t *)(BD_WINDOW_ADDR(1) + 0x40) == 0xA1, "window alias mismatch");

    printf("[4] traffic master, reads\n");
    bd_clear();
    bd_tg_config((uint32_t)tg_target, sizeof(tg_target), 0, 0, 0);
    bd_tg_start(0);
    wait_cycles(5000);
    bd_tg_stop();
    wait_cycles(100);
    uint32_t full = bd_tg_reqs();

    bd_clear();
    bd_tg_config((uint32_t)tg_target, sizeof(tg_target), 100, 10, 0);
    bd_tg_start(0);
    wait_cycles(5000);
    bd_tg_stop();
    wait_cycles(100);
    uint32_t duty = bd_tg_reqs();
    printf("  5000 cycles: full rate %u reqs, 10%% duty %u reqs\n", (unsigned)full, (unsigned)duty);
    check(full > 500, "full-rate master issued too few requests");
    check(duty > 0 && duty < full / 4, "10% duty not well below full rate");

    printf("[5] traffic master, writes\n");
    for (int i = 0; i < 64; i++) tg_target[i] = 0;
    bd_clear();
    bd_tg_config((uint32_t)tg_target, sizeof(tg_target), 0, 0, 0x5EED5EED);
    bd_tg_start(1);
    wait_cycles(2000);
    bd_tg_stop();
    wait_cycles(100);
    int written = 0;
    for (int i = 0; i < 64; i++) written += (tg_target[i] == 0x5EED5EED);
    printf("  %d/64 words written, %u reqs\n", written, (unsigned)bd_tg_reqs());
    check(written == 64, "master did not write the whole span");

    printf("[6] traffic master on a slow window\n");
    uint32_t loop_idle = time_busy_loop();
    bd_clear();
    bd_set_window_delay(2, 100);
    bd_tg_config(BD_WINDOW_ADDR(2), 0, 0, 0, 0);
    bd_tg_start(0);
    wait_cycles(200);
    uint32_t loop_slow = time_busy_loop();
    bd_tg_stop();
    wait_cycles(300);
    uint32_t reqs = bd_tg_reqs(), wrsp = bd_tg_wait_rsp(), acc = bd_window_accesses(2);
    printf("  reqs=%u wait_rsp=%u (%u/req) window accesses=%u | busy loop %u -> %u cycles\n",
           (unsigned)reqs, (unsigned)wrsp, (unsigned)(reqs ? wrsp / reqs : 0), (unsigned)acc,
           (unsigned)loop_idle, (unsigned)loop_slow);
    check(reqs > 0 && acc == reqs, "window accesses != master requests");
    check(reqs && wrsp / reqs >= 100, "response wait per request below the window delay");
    /* Informational: with the onetoM bus a pending slow access holds the shared
     * path and the CPU slows down; with NtoM the CPU fetching from SRAM is
     * unaffected. Not a pass/fail criterion. */
    printf("  CPU slowdown from slow-window traffic: %ux (onetoM: expected > 1, NtoM: ~1)\n",
           (unsigned)(loop_slow / (loop_idle ? loop_idle : 1)));

    bd_reset();
    printf("Total errors: %d\n", errors);
    printf("### DONE ###\n");
    return errors;
}
