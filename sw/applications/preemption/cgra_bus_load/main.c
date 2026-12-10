/*
 * cgra_bus_load — preemption latency under bus load (TODO_cgra_preemption.md
 * T6 "measure first", T11 option A + DMA)
 *
 * The bus is X-HEEP onetoM: one round-robin arbiter for CPU instruction fetch,
 * CPU data, DMA and the 4 CGRA column masters. This measures how much that
 * contention delays preemption, for Level 1 (flag in SRAM) and Level 2
 * (KILL_REQ register).
 *
 * Victim: a kernel on column 0, killed / flagged by the CPU.
 * Load:   none | CGRA max | CGRA light | DMA | CGRA max + DMA
 *   CGRA load: a 3-column kernel on columns 1-3; every row does LWI+SWI on a
 *     fixed address each iteration (light: 8 NOPs of padding per iteration).
 *   DMA load:  channel 0 copies one word to one word repeatedly (no pointer
 *     increment), so it loads the bus without needing a buffer.
 *
 * Nothing advances through memory: victims write via SWI to one fixed address
 * and the load kernels use LWI/SWI on fixed addresses, so no kernel can run
 * over a buffer however long it runs.
 *
 * Timing uses the CPU's mcycle CSR (no bus access, unlike rv_timer):
 *   store_cy   cycles for the preempting store itself (flag or KILL_REQ write)
 *   e2e_cy     store issued -> completion interrupt observed by main()
 *   kill_lat   KILL_LAT_CYCLES hardware counter (Level 2 only, CGRA-side)
 *   loop_cy    CPU time for 200 iterations of a busy loop under the same load
 *              (shows how much the load slows the CPU itself)
 * The victim column must be column 0 (launched before the load kernel), so
 * the Level 1 victim's BNE is not in the last physical column.
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "csr.h"
#include "hart.h"
#include "handler.h"
#include "core_v_mini_mcu.h"
#include "rv_plic.h"
#include "rv_plic_regs.h"
#include "heepsilon.h"
#include "cgra.h"
#include "cgra_regs.h"
#include "dma_regs.h"
#include "soc_ctrl.h"
#include "bus_disturber.h"

#define INSTR(ma, mb, op, rs, we, fs, imm) \
    (  ((uint32_t)((ma)  & 0xF ) << 28) \
     | ((uint32_t)((mb)  & 0xF ) << 24) \
     | ((uint32_t)((op)  & 0x1F) << 19) \
     | ((uint32_t)((rs)  & 0x3 ) << 17) \
     | ((uint32_t)((we)  & 0x1 ) << 16) \
     | ((uint32_t)((fs)  & 0x7 ) << 13) \
     | ((uint32_t)((imm) & 0x1FFF)    ))

#define SRC_ZERO  0
#define SRC_R0    6
#define SRC_R1    7
#define SRC_R2    8
#define SRC_R3    9
#define SRC_IMM   10

#define OP_SADD  1
#define OP_BNE   17
#define OP_JUMP  20
#define OP_LWD   21
#define OP_LWI   23
#define OP_SWI   24
#define OP_EXIT  25

#define KMEM_WORD(cols, start, n) \
    (((uint32_t)(cols) << 12) | ((uint32_t)(start) << 5) | ((uint32_t)(n) - 1))

#define BKSZ CGRA_CMEM_BK_DEPTH
#define IM(row, idx) imem[(row) * BKSZ + (idx)]

#define K_V2        1   /* Level 2 victim: endless loop, no flag check */
#define K_V1        2   /* Level 1 victim: polls preempt_flag          */
#define K_LOAD_MAX  3   /* 3-column load, no padding                   */
#define K_LOAD_LT   4   /* 3-column load, 8 NOPs padding               */
#define K_LOAD_FL   5   /* 3-column load reading the SPI flash (slow)  */

#define V2_START    0
#define V2_N        5
#define V1_START    (V2_START + V2_N)
#define V1_N        8
#define LMAX_START  (V1_START + V1_N)
#define LMAX_PAD    0
#define LMAX_N      (5 + LMAX_PAD)
#define LLT_START   (LMAX_START + 3 * LMAX_N)
#define LLT_PAD     8
#define LLT_N       (5 + LLT_PAD)
#define LFL_START   (LLT_START + 3 * LLT_N)
#define LFL_N       6

/* Memory-mapped SPI flash (obi_spimemio): every read clocks a full SPI read
 * command, so it is a slow slave. Nothing needs to be attached to the pins. */
#define FLASH_ADDR  0x40000000u

#define REPS        4
#define TIMEOUT     2000
#define DMA_WORDS   20000
#define DMA_FL_WORDS 2000  /* flash reads are slow; this still outlasts a run */
#define LOOP_N      200

enum { LOAD_NONE, LOAD_CGRA_MAX, LOAD_CGRA_LT, LOAD_DMA, LOAD_CGRA_DMA,
       LOAD_DMA_FL, LOAD_CGRA_FL, LOAD_CGRA_FL_DMA_FL,
       LOAD_TG_SRAM, LOAD_TG_SRAM25, LOAD_TG_SLOW50, LOAD_TG_SLOW200, N_LOAD };
static const char *LOAD_NAME[N_LOAD] = {
    "none", "cgra-max", "cgra-light", "dma", "cgra-max+dma",
    "dma-flash", "cgra-flash", "cgra-fl+dma-fl",
    "tg-sram", "tg-sram-25%", "tg-slow50", "tg-slow200"
};

static volatile int cgra_done;
static cgra_t       cgra;
static mmio_region_t dma;

static volatile int32_t preempt_flag;
static volatile int32_t victim_out;
static int32_t          v_in[2]      __attribute__((aligned(4)));
static volatile int32_t load_scratch[12] __attribute__((aligned(4)));
static int32_t          load_in[3][4] __attribute__((aligned(4)));
static int32_t          load_fl_in[3][8] __attribute__((aligned(4)));
static volatile int32_t load_dummy_out[4] __attribute__((aligned(4)));
static volatile int32_t dma_src = 0x5a5a5a5a, dma_dst;

static uint32_t imem[CGRA_CMEM_TOT_DEPTH];
static uint32_t kmem[CGRA_KMEM_DEPTH];

void handler_irq_cgra(uint32_t id) { cgra_done = 1; }

static inline uint32_t cycles(void)
{
    uint32_t c;
    CSR_READ(CSR_REG_MCYCLE, &c);
    return c;
}

static int wait_status(uint32_t mask, uint32_t want)
{
    for (int i = 0; i < TIMEOUT; i++)
        if ((cgra_get_status(&cgra) & mask) == want) return 1;
    return 0;
}

static void put_load(int start, int pad)
{
    int n = 5 + pad;
    for (int c = 0; c < 3; c++) {
        int b = start + c * n;
        for (int r = 0; r < CGRA_N_ROWS; r++) {
            IM(r, b + 0) = INSTR(0,      0,      OP_LWD, 1, 1, 0, 4); /* R1 = addr  */
            IM(r, b + 1) = INSTR(0,      SRC_R1, OP_LWI, 0, 1, 0, 0); /* R0 = *R1   */
            IM(r, b + 2) = INSTR(SRC_R0, SRC_R1, OP_SWI, 0, 0, 0, 0); /* *R1 = R0   */
            IM(r, b + 4 + pad) = INSTR(0, 0, OP_EXIT, 0, 0, 0, 0);    /* unreached  */
        }
        /* One branch for the whole kernel: row 0 of logical column 0 */
        if (c == 0)
            IM(0, b + 3 + pad) = INSTR(SRC_ZERO, SRC_IMM, OP_JUMP, 0, 0, 0, 1);
    }
}

static void build_bitstream(void)
{
    memset(imem, 0, sizeof(imem));
    memset(kmem, 0, sizeof(kmem));

    /* Level 2 victim: R3 = &victim_out; loop { R2++; *R3 = R2 } */
    IM(0, V2_START + 0) = INSTR(0,        0,       OP_LWD,  3, 1, 0, 4);
    IM(0, V2_START + 1) = INSTR(SRC_R2,   SRC_IMM, OP_SADD, 2, 1, 0, 1);
    IM(0, V2_START + 2) = INSTR(SRC_R2,   SRC_R3,  OP_SWI,  0, 0, 0, 0);
    IM(0, V2_START + 3) = INSTR(SRC_ZERO, SRC_IMM, OP_JUMP, 0, 0, 0, 1);
    IM(0, V2_START + 4) = INSTR(0,        0,       OP_EXIT, 0, 0, 0, 0);
    kmem[K_V2] = KMEM_WORD(0x1, V2_START, V2_N);

    /* Level 1 victim: R1 = &flag, R3 = &victim_out;
     * loop { if (*R1) exit; R2++; *R3 = R2 } */
    IM(0, V1_START + 0) = INSTR(0,        0,        OP_LWD,  1, 1, 0, 4);
    IM(0, V1_START + 1) = INSTR(0,        0,        OP_LWD,  3, 1, 0, 4);
    IM(0, V1_START + 2) = INSTR(0,        SRC_R1,   OP_LWI,  0, 1, 0, 0);
    IM(0, V1_START + 3) = INSTR(SRC_R0,   SRC_ZERO, OP_BNE,  0, 0, 0, 7);
    IM(0, V1_START + 4) = INSTR(SRC_R2,   SRC_IMM,  OP_SADD, 2, 1, 0, 1);
    IM(0, V1_START + 5) = INSTR(SRC_R2,   SRC_R3,   OP_SWI,  0, 0, 0, 0);
    IM(0, V1_START + 6) = INSTR(SRC_ZERO, SRC_IMM,  OP_JUMP, 0, 0, 0, 2);
    IM(0, V1_START + 7) = INSTR(0,        0,        OP_EXIT, 0, 0, 0, 0);
    kmem[K_V1] = KMEM_WORD(0x1, V1_START, V1_N);

    put_load(LMAX_START, LMAX_PAD);
    kmem[K_LOAD_MAX] = KMEM_WORD(0x7, LMAX_START, LMAX_N);
    put_load(LLT_START, LLT_PAD);
    kmem[K_LOAD_LT] = KMEM_WORD(0x7, LLT_START, LLT_N);

    /* Flash load: R1 = flash addr, R3 = SRAM addr; loop { R0 = *R1; *R3 = R0 } */
    for (int c = 0; c < 3; c++) {
        int b = LFL_START + c * LFL_N;
        for (int r = 0; r < CGRA_N_ROWS; r++) {
            IM(r, b + 0) = INSTR(0,      0,      OP_LWD, 1, 1, 0, 4);
            IM(r, b + 1) = INSTR(0,      0,      OP_LWD, 3, 1, 0, 4);
            IM(r, b + 2) = INSTR(0,      SRC_R1, OP_LWI, 0, 1, 0, 0);
            IM(r, b + 3) = INSTR(SRC_R0, SRC_R3, OP_SWI, 0, 0, 0, 0);
            IM(r, b + 5) = INSTR(0,      0,      OP_EXIT, 0, 0, 0, 0);
        }
        if (c == 0) IM(0, b + 4) = INSTR(SRC_ZERO, SRC_IMM, OP_JUMP, 0, 0, 0, 2);
    }
    kmem[K_LOAD_FL] = KMEM_WORD(0x7, LFL_START, LFL_N);
}

static void dma_start(int from_flash)
{
    mmio_region_write32(dma, DMA_SRC_PTR_REG_OFFSET,
                        from_flash ? FLASH_ADDR : (uint32_t)&dma_src);
    mmio_region_write32(dma, DMA_DST_PTR_REG_OFFSET, (uint32_t)&dma_dst);
    mmio_region_write32(dma, DMA_SRC_PTR_INC_D1_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_DST_PTR_INC_D1_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_SRC_DATA_TYPE_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_DST_DATA_TYPE_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_MODE_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_DIM_CONFIG_REG_OFFSET, 0);
    mmio_region_write32(dma, DMA_SIZE_D1_REG_OFFSET,
                        from_flash ? DMA_FL_WORDS : DMA_WORDS);  /* starts */
}

static int dma_busy(void)
{
    return !(mmio_region_read32(dma, DMA_STATUS_REG_OFFSET) & (1u << DMA_STATUS_READY_BIT));
}

static void dma_wait(void)
{
    while (dma_busy()) ;
}

typedef struct {
    uint32_t store, e2e, lat, loop;
    int ok, load_ok, dma_ok;
} sample_t;

static sample_t res[2][N_LOAD][REPS];   /* [level-1][load][rep] */

static void launch_victim(int level)
{
    cgra_wait_ready(&cgra);
    v_in[0] = (int32_t)(level == 1 ? (uint32_t)&preempt_flag : (uint32_t)&victim_out);
    v_in[1] = (int32_t)&victim_out;
    cgra_set_read_ptr (&cgra, (uint32_t)v_in, 0);
    cgra_set_write_ptr(&cgra, (uint32_t)load_dummy_out, 0);
    preempt_flag = 0;
    cgra_done = 0;
    cgra_set_kernel(&cgra, level == 1 ? K_V1 : K_V2);
}

static void launch_load(uint32_t kernel_id)
{
    cgra_wait_ready(&cgra);
    for (int c = 0; c < 3; c++) {
        cgra_set_read_ptr (&cgra, kernel_id == K_LOAD_FL ? (uint32_t)load_fl_in[c]
                                                         : (uint32_t)load_in[c], c);
        cgra_set_write_ptr(&cgra, (uint32_t)load_dummy_out, c);
    }
    cgra_set_kernel(&cgra, kernel_id);
}

static void run_one(int level, int load, sample_t *s)
{
    int cgra_load = (load == LOAD_CGRA_MAX || load == LOAD_CGRA_LT || load == LOAD_CGRA_DMA ||
                     load == LOAD_CGRA_FL || load == LOAD_CGRA_FL_DMA_FL);
    int dma_load  = (load == LOAD_DMA || load == LOAD_CGRA_DMA ||
                     load == LOAD_DMA_FL || load == LOAD_CGRA_FL_DMA_FL);
    int dma_flash = (load == LOAD_DMA_FL || load == LOAD_CGRA_FL_DMA_FL);
    uint32_t load_kernel = load == LOAD_CGRA_LT ? K_LOAD_LT :
                           (load == LOAD_CGRA_FL || load == LOAD_CGRA_FL_DMA_FL) ? K_LOAD_FL :
                           K_LOAD_MAX;

    memset(s, 0, sizeof(*s));
    s->load_ok = 1;

    /* Bus disturber traffic master (hw/rtl/bus_disturber.sv) */
    int tg_load = (load >= LOAD_TG_SRAM);
    if (tg_load) {
        bd_reset();
        if (load == LOAD_TG_SRAM || load == LOAD_TG_SRAM25) {
            bd_tg_config((uint32_t)load_scratch, sizeof(load_scratch),
                         load == LOAD_TG_SRAM25 ? 100 : 0, 25, 0);
        } else {
            bd_set_window_delay(0, load == LOAD_TG_SLOW50 ? 50 : 200);
            bd_tg_config(BD_WINDOW_ADDR(0), 0, 0, 0, 0);
        }
        bd_tg_start(0);
    }

    if (dma_load) dma_start(dma_flash);

    launch_victim(level);
    if (!wait_status(0x1, 0x1)) { s->ok = 0; return; }

    if (cgra_load) {
        launch_load(load_kernel);
        s->load_ok = wait_status(0xF, 0xF);
    }

    /* Let everything settle into steady state, then time a CPU busy loop */
    volatile int w = 0;
    while (w < 50) w++;
    uint32_t l0 = cycles();
    w = 0;
    while (w < LOOP_N) w++;
    s->loop = cycles() - l0;

    /*
     * Preempt the victim. Interrupts are masked around the timed store only:
     * a Level 2 kill completes within a few cycles, and the completion IRQ
     * would otherwise be taken before t1 and land in store_cy. It is taken
     * right after unmasking and stays inside e2e_cy.
     */
    CSR_CLEAR_BITS(CSR_REG_MSTATUS, 0x8);
    uint32_t t0 = cycles();
    /* Level 2: direct register write, not cgra_kill(), so both levels time a
     * single store instruction rather than a store plus a function call */
    if (level == 1) preempt_flag = 1;
    else            *(volatile uint32_t *)(CGRA_PERIPH_START_ADDRESS + CGRA_KILL_REQ_REG_OFFSET) = 0x1;
    uint32_t t1 = cycles();
    CSR_SET_BITS(CSR_REG_MSTATUS, 0x8);
    int n = 0;
    while (!cgra_done && n < 100000) n++;
    uint32_t t2 = cycles();

    s->ok     = cgra_done && (cgra_get_status(&cgra) & 0x1) == 0;
    s->dma_ok = dma_load ? dma_busy() : 1;   /* DMA still running at the end? */
    s->store  = t1 - t0;
    s->e2e    = t2 - t0;
    s->lat    = level == 2 ? cgra_get_kill_latency(&cgra) : 0;

    /* Stop the load */
    if (cgra_load) {
        cgra_kill(&cgra, 0xE);
        if (!wait_status(0xF, 0x0)) s->load_ok = 0;
    }
    if (dma_load) dma_wait();
    if (tg_load) {
        bd_tg_stop();
        volatile int d = 0;
        while (d < 300) d++;   /* let the last slow access complete */
        bd_reset();
    }
}

static void print_stat(const char *name, sample_t *s, int field)
{
    uint32_t mn = 0xffffffff, mx = 0, sum = 0;
    for (int r = 0; r < REPS; r++) {
        uint32_t v = field == 0 ? s[r].store : field == 1 ? s[r].e2e :
                     field == 2 ? s[r].lat   : s[r].loop;
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        sum += v;
    }
    printf(" %s=%u/%u/%u", name, (unsigned)mn, (unsigned)(sum / REPS), (unsigned)mx);
}

int main(void)
{
    plic_Init();
    plic_irq_set_priority(CGRA_INTR, 1);
    plic_irq_set_enabled(CGRA_INTR, kPlicToggleEnabled);
    plic_assign_external_irq_handler(CGRA_INTR, &handler_irq_cgra);
    CSR_SET_BITS(CSR_REG_MSTATUS, 0x8);
    CSR_SET_BITS(CSR_REG_MIE, 1 << 11);
    CSR_WRITE(CSR_REG_MCOUNTINHIBIT, 0);

    cgra.base_addr = mmio_region_from_addr((uintptr_t)CGRA_PERIPH_START_ADDRESS);
    dma = mmio_region_from_addr((uintptr_t)DMA_START_ADDRESS);

    for (int c = 0; c < 3; c++)
        for (int r = 0; r < 4; r++) {
            load_in[c][r] = (int32_t)&load_scratch[c * 4 + r];
            load_fl_in[c][r]     = (int32_t)(FLASH_ADDR + 4u * (c * 4 + r));
            load_fl_in[c][r + 4] = (int32_t)&load_scratch[c * 4 + r];
        }

    /*
     * The flash pins are shared by spimemio (memory-mapped reads) and the SPI
     * host; the hardware picks spimemio only when execute_from_flash_i is set.
     * Select it in software, or flash reads never return.
     */
    soc_ctrl_t soc_ctrl;
    soc_ctrl.base_addr = mmio_region_from_addr((uintptr_t)SOC_CTRL_START_ADDRESS);
    soc_ctrl_select_spi_memio(&soc_ctrl);
    /* spimemio waits for START_SPIMEM before its first transfer (normally set
     * by the flash bootloader; on-chip boot never does). Until then any read
     * of the flash region never returns. */
    *(volatile uint32_t *)(SPI_MEMIO_START_ADDRESS + 0x0) = 1;

    /* Probe: one CPU read of the flash. Printed before and after, so a hang
     * shows up here and not in the middle of a measurement. */
    printf("probe: flash read...\n");
    uint32_t p0 = cycles();
    volatile uint32_t fv = *(volatile uint32_t *)FLASH_ADDR;
    uint32_t p1 = cycles();
    printf("probe: flash read %u cycles (value 0x%08x), SRAM read ", (unsigned)(p1 - p0), (unsigned)fv);
    p0 = cycles();
    fv = dma_src;
    p1 = cycles();
    printf("%u cycles\n", (unsigned)(p1 - p0));
#ifdef PROBE_ONLY
    printf("### DONE ###\n");
    return 0;
#endif

    build_bitstream();
    cgra_cmem_init(imem, kmem);

    int errors = 0;
    for (int level = 1; level <= 2; level++)
        for (int load = 0; load < N_LOAD; load++)
            for (int r = 0; r < REPS; r++) {
                sample_t *s = &res[level - 1][load][r];
                run_one(level, load, s);
                if (!s->ok || !s->load_ok) errors++;
            }

    /* Everything is stopped: safe to print */
    printf("min/avg/max over %d runs, CPU cycles (mcycle)\n", REPS);
    for (int level = 1; level <= 2; level++)
        for (int load = 0; load < N_LOAD; load++) {
            sample_t *s = res[level - 1][load];
            printf("L%d %-12s", level, LOAD_NAME[load]);
            print_stat("store", s, 0);
            print_stat("e2e", s, 1);
            if (level == 2) print_stat("kill_lat", s, 2);
            print_stat("loop", s, 3);
            int ok = 1, lok = 1, dok = 1;
            for (int r = 0; r < REPS; r++) {
                ok &= s[r].ok; lok &= s[r].load_ok; dok &= s[r].dma_ok;
            }
            if (!ok)  printf("  FAIL:victim");
            if (!lok) printf("  FAIL:load");
            if (!dok) printf("  WARN:dma-finished-early");
            printf("\n");
        }

    printf("Total errors: %d\n", errors);
    printf("### DONE ###\n");
    return errors;
}
