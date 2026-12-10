/*
 * cgra_hw_preempt — force-abort a running CGRA kernel from the CPU (Level 2)
 *
 * Counterpart to cgra_loop_preempt (Level 1). That test needs the kernel's
 * cooperation: the kernel polls a flag in SRAM via LWI every iteration and
 * exits on its own. This one needs none. The kernels are plain infinite loops
 * with no flag check and no exit path, and the CPU stops them through the
 * KILL_REQ register:
 *
 *     cgra_kill(&cgra, 0x1);   // abort column 0
 *
 * KILL_REQ forces the column out of RCS_FSM_EXEC into RCS_FSM_DONE on the same
 * path EXIT uses, so acc_end fires, col_status clears and the completion
 * interrupt is raised exactly as at a normal kernel end. State is discarded.
 *
 * Tests (see TODO_cgra_preemption.md, T1-T5):
 *   1. sweep          kill an infinite loop after varying CPU delays
 *   2. natural end    a finite kernel that EXITs must not be flagged as killed
 *   3. stale kill     a kill sent to an idle column must not abort the next
 *                     kernel launched there
 *   4. kill on load   kill right after the launch ack, while the kernel loads
 *   5. pre-ack kill   kill right after cgra_set_kernel(), before the ack.
 *                     Documented gap: expected to be dropped. Informational.
 *   6. multi-column   2-column kernel, cgra_kill_running() stops both
 *   7. partial kill   kill one column of a 2-column kernel. Informational,
 *                     except a column that cannot be stopped at all (hang).
 *
 * preempt_cy is measured on the same path as cgra_loop_preempt (store to
 * cgra_done observed) and is comparable with it. kill_lat is the hardware
 * KILL_LAT_CYCLES counter: register update to column end, no bus, no IRQ.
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
#include "rv_timer.h"
#include "soc_ctrl.h"
#include "heepsilon.h"
#include "cgra.h"
#include "cgra_regs.h"

#define INSTR(ma, mb, op, rs, we, fs, imm) \
    (  ((uint32_t)((ma)  & 0xF ) << 28) \
     | ((uint32_t)((mb)  & 0xF ) << 24) \
     | ((uint32_t)((op)  & 0x1F) << 19) \
     | ((uint32_t)((rs)  & 0x3 ) << 17) \
     | ((uint32_t)((we)  & 0x1 ) << 16) \
     | ((uint32_t)((fs)  & 0x7 ) << 13) \
     | ((uint32_t)((imm) & 0x1FFF)    ))

#define SRC_ZERO  0
#define SRC_R2    8
#define SRC_IMM   10

#define OP_SADD  1
#define OP_JUMP  20
#define OP_SWD   22
#define OP_EXIT  25

#define KMEM_WORD(cols, start, n) \
    (((uint32_t)(cols) << 12) | ((uint32_t)(start) << 5) | ((uint32_t)(n) - 1))

/* Row-0 bank only; rows 1..N-1 stay NOP */
#define BKSZ CGRA_CMEM_BK_DEPTH

#define K_LOOP      1   /* 1 column, infinite loop                */
#define K_FINITE    2   /* 1 column, writes 42, EXITs             */
#define K_LOOP_2COL 3   /* 2 columns, infinite loop, JUMP in col 0 */
#define K_LOOP_2C_J1 4  /* 2 columns, infinite loop, JUMP in col 1 */

#define FINITE_VAL  42

#define MAX_ITER    5000
#define MAX_ITER_2C 4000
/* Bounded so a kernel that keeps running cannot overrun its output buffer */
#define TIMEOUT      500   /* status polls before a wait gives up      */
#define DONE_TIMEOUT 2000  /* loop iterations waiting for the CGRA IRQ */
#define HART_ID     0

static const int DELAYS[] = {0, 50, 150, 300, 500};
#define N_SWEEP ((int)(sizeof(DELAYS) / sizeof(DELAYS[0])))

static volatile int cgra_done;
static cgra_t       cgra;
static rv_timer_t   timer;

static volatile int32_t output_buf[MAX_ITER]    __attribute__((aligned(4)));
static volatile int32_t output_c1[MAX_ITER_2C]  __attribute__((aligned(4)));
static int32_t          input_buf[1]            __attribute__((aligned(4)));

static uint32_t imem[CGRA_CMEM_TOT_DEPTH];
static uint32_t kmem[CGRA_KMEM_DEPTH];

static int total_errors;

/* Debug switch (pass via COMPILER_FLAGS): ONLY_T7 runs only test 7. */

void handler_irq_cgra(uint32_t id) { cgra_done = 1; }

static void timer_init_cy(void)
{
    soc_ctrl_t soc_ctrl;
    soc_ctrl.base_addr = mmio_region_from_addr((uintptr_t)SOC_CTRL_START_ADDRESS);
    uint32_t freq_hz   = soc_ctrl_get_frequency(&soc_ctrl);

    rv_timer_init(mmio_region_from_addr((uintptr_t)RV_TIMER_AO_START_ADDRESS),
                  (rv_timer_config_t){ .hart_count = 2, .comparator_count = 1 },
                  &timer);

    rv_timer_tick_params_t tick_params;
    rv_timer_approximate_tick_params(freq_hz, freq_hz, &tick_params);
    rv_timer_set_tick_params(&timer, HART_ID, tick_params);

    rv_timer_counter_set_enabled(&timer, HART_ID, kRvTimerEnabled);
}

static uint64_t get_time_cy(void)
{
    uint64_t t;
    rv_timer_counter_read(&timer, HART_ID, &t);
    return t;
}

static uint32_t read_kill_req(void)
{
    return mmio_region_read32(cgra.base_addr, (ptrdiff_t)CGRA_KILL_REQ_REG_OFFSET);
}

/* Wait until none of the columns in mask is busy. Returns 0 on timeout. */
static int wait_idle(uint32_t mask)
{
    for (int i = 0; i < TIMEOUT; i++)
        if ((cgra_get_status(&cgra) & mask) == 0) return 1;
    return 0;
}

/* Wait for the completion interrupt. Returns 0 on timeout. */
static int wait_done(void)
{
    for (volatile int i = 0; i < DONE_TIMEOUT; i++)
        if (cgra_done) return 1;
    return 0;
}

/* Wait until all columns in mask are busy. Returns 0 on timeout. */
static int wait_busy(uint32_t mask)
{
    for (int i = 0; i < TIMEOUT; i++)
        if ((cgra_get_status(&cgra) & mask) == mask) return 1;
    return 0;
}

static int count_written(volatile int32_t *buf, int max)
{
    int n = 0;
    while (n < max && buf[n] != 0) n++;
    return n;
}

/* buf[0..n-1] must be consecutive, buf[n..max-1] untouched */
static int check_consecutive(volatile int32_t *buf, int n, int max)
{
    int errors = 0;
    for (int i = 1; i < n; i++)
        if (buf[i] != buf[0] + i) errors++;
    for (int i = n; i < max; i++)
        if (buf[i] != 0) errors++;
    return errors;
}

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("  FAIL: %s\n", what);
        total_errors++;
    }
}

static void launch(uint32_t kernel_id, volatile int32_t *out0, volatile int32_t *out1)
{
    cgra_wait_ready(&cgra);
    cgra_set_read_ptr (&cgra, (uint32_t)input_buf, 0);
    cgra_set_write_ptr(&cgra, (uint32_t)out0,      0);
    if (out1) {
        cgra_set_read_ptr (&cgra, (uint32_t)input_buf, 1);
        cgra_set_write_ptr(&cgra, (uint32_t)out1,      1);
    }
    cgra_done = 0;
    cgra_set_kernel(&cgra, kernel_id);
}

static void clear_bufs(void)
{
    for (int i = 0; i < MAX_ITER;    i++) output_buf[i] = 0;
    for (int i = 0; i < MAX_ITER_2C; i++) output_c1[i]  = 0;
}

/*
 * K_LOOP — 4 instructions, column 0, row 0. No flag check, no reachable EXIT.
 *   PC 0: SADD(R2,1)->R2   R2++ (iteration counter)
 *   PC 1: SWD R2           write count to output (sequential)
 *   PC 2: JUMP 0           loop forever
 *   PC 3: EXIT             never reached — only a kill ends this kernel
 *
 * K_FINITE — 3 instructions: R2 = 42, SWD R2, EXIT.
 *
 * K_LOOP_2COL — the K_LOOP body in each of 2 columns; only column 0 holds the
 * JUMP (see put_loop).
 */
#define LOOP_N   4
#define FIN_N    3
#define K1_START 0
#define K2_START (K1_START + LOOP_N)
#define K3_START (K2_START + FIN_N)
#define K4_START (K3_START + 2 * LOOP_N)

/*
 * In a multi-column kernel the branch requests of all its columns are merged
 * and must be one-hot (cgra_rcs.sv): exactly one column branches and the jump
 * applies to all of them. Two columns both issuing JUMP drop the branch.
 */
static void put_loop(int start, int with_jump)
{
    imem[start + 0] = INSTR(SRC_R2,   SRC_IMM, OP_SADD, 2, 1, 0, 1);
    imem[start + 1] = INSTR(SRC_R2,   0,       OP_SWD,  0, 0, 0, 4);
    imem[start + 2] = with_jump ? INSTR(SRC_ZERO, SRC_IMM, OP_JUMP, 0, 0, 0, 0) : 0;
    imem[start + 3] = INSTR(0,        0,       OP_EXIT, 0, 0, 0, 0);
}

static void build_bitstream(void)
{
    memset(imem, 0, sizeof(imem));
    memset(kmem, 0, sizeof(kmem));

    put_loop(K1_START, 1);
    kmem[K_LOOP] = KMEM_WORD(0x1, K1_START, LOOP_N);

    imem[K2_START + 0] = INSTR(SRC_ZERO, SRC_IMM, OP_SADD, 2, 1, 0, FINITE_VAL);
    imem[K2_START + 1] = INSTR(SRC_R2,   0,       OP_SWD,  0, 0, 0, 4);
    imem[K2_START + 2] = INSTR(0,        0,       OP_EXIT, 0, 0, 0, 0);
    kmem[K_FINITE] = KMEM_WORD(0x1, K2_START, FIN_N);

    /* Column c of a multi-column kernel starts at start + c * n_instr */
    put_loop(K3_START,          1);   /* column 0 branches for both */
    put_loop(K3_START + LOOP_N, 0);
    kmem[K_LOOP_2COL] = KMEM_WORD(0x3, K3_START, LOOP_N);

    put_loop(K4_START,          0);
    put_loop(K4_START + LOOP_N, 1);   /* column 1 branches for both */
    kmem[K_LOOP_2C_J1] = KMEM_WORD(0x3, K4_START, LOOP_N);
}

/* 1. Sweep: kill an infinite loop after varying CPU delays */
static void test_sweep(void)
{
    printf("[1] sweep\n");
    for (int s = 0; s < N_SWEEP; s++) {
        int delay = DELAYS[s];
        clear_bufs();
        launch(K_LOOP, output_buf, 0);

        volatile int cpu_work = 0;
        while (cpu_work < delay) cpu_work++;

        uint64_t t_flag = get_time_cy();
        cgra_kill(&cgra, 0x1);

        volatile int cpu_post = 0;
        while (!cgra_done && cpu_post < 100000) cpu_post++;
        uint32_t preempt_cy = (uint32_t)(get_time_cy() - t_flag);

        int iters = count_written(output_buf, MAX_ITER);
        printf("  cpu_delay=%-4d  cgra_iters=%-4d  preempt_cy=%-4d  kill_lat=%d\n",
               delay, iters, (int)preempt_cy, (int)cgra_get_kill_latency(&cgra));

        check(cgra_done, "no completion interrupt after kill");
        check(check_consecutive(output_buf, iters, MAX_ITER) == 0, "output not consecutive");
        check(cgra_get_status(&cgra) == 0, "col_status still busy after kill");
        check(cgra_get_killed(&cgra) == 0x1, "KILLED != 0x1");
        check(read_kill_req() == 0, "KILL_REQ not cleared after kill");
    }
}

/* 2. Natural end: a finite kernel must not be flagged as killed */
static void test_natural_end(void)
{
    printf("[2] natural end\n");
    clear_bufs();
    launch(K_FINITE, output_buf, 0);
    check(wait_done(), "finite kernel did not end");
    check(output_buf[0] == FINITE_VAL, "finite kernel output wrong");
    check(cgra_get_killed(&cgra) == 0, "KILLED set after natural EXIT");
}

/* 3. Stale kill: a kill to an idle column must not hit the next kernel */
static void test_stale_kill(void)
{
    printf("[3] stale kill\n");
    check(cgra_get_status(&cgra) == 0, "CGRA not idle before test");
    cgra_kill(&cgra, 0x1);
    check(read_kill_req() == 0, "KILL_REQ kept on idle column");

    clear_bufs();
    launch(K_FINITE, output_buf, 0);
    check(wait_done(), "finite kernel did not end");
    check(output_buf[0] == FINITE_VAL, "finite kernel aborted by stale kill");
    check(cgra_get_killed(&cgra) == 0, "KILLED set: stale kill hit the next kernel");
}

/*
 * 4. Kill on load: kill as soon as the column reports busy. K_FINITE ran last,
 * so K_LOOP is not cached and must be loaded (CONF) first. Whether the kill
 * lands in CONF or early EXEC depends on bus timing; both must stop the column.
 */
static void test_kill_on_load(void)
{
    printf("[4] kill on load\n");
    clear_bufs();
    launch(K_LOOP, output_buf, 0);
    int busy = wait_busy(0x1);
    cgra_kill(&cgra, 0x1);
    check(busy, "column never became busy");
    check(wait_idle(0x1), "column not stopped by kill during load");
    int iters = count_written(output_buf, MAX_ITER);
    printf("  iters before stop=%d  kill_lat=%d\n", iters, (int)cgra_get_kill_latency(&cgra));
    check(cgra_get_killed(&cgra) == 0x1, "KILLED != 0x1");
}

/*
 * 5. Pre-ack kill: kill immediately after cgra_set_kernel(). If the ack has not
 * happened yet the column is not busy and the kill is dropped (documented gap,
 * TODO T2). Informational: reports which case occurred, then cleans up.
 */
static void test_pre_ack_kill(void)
{
    printf("[5] pre-ack kill (informational)\n");
    clear_bufs();
    launch(K_LOOP, output_buf, 0);
    cgra_kill(&cgra, 0x1);
    if (wait_done()) {
        printf("  kill took effect (ack was already done)\n");
    } else {
        printf("  kill dropped: pre-ack window hit, as documented\n");
        cgra_kill_running(&cgra);
        check(wait_done(), "column not stopped by follow-up kill");
    }
}

/* 6. Multi-column: cgra_kill_running() must stop every column of the kernel */
static void test_multi_column(void)
{
    printf("[6] multi-column kill\n");
    clear_bufs();
    launch(K_LOOP_2COL, output_buf, output_c1);
    check(wait_busy(0x3), "2-column kernel did not occupy columns 0-1");

    volatile int cpu_work = 0;
    while (cpu_work < 100) cpu_work++;

    uint32_t mask = cgra_kill_running(&cgra);
    check(mask == 0x3, "cgra_kill_running mask != 0x3");
    check(wait_idle(0x3), "2-column kernel not stopped");

    int n0 = count_written(output_buf, MAX_ITER);
    int n1 = count_written(output_c1,  MAX_ITER_2C);
    printf("  mask=0x%x  iters col0=%d col1=%d  kill_lat=%d\n",
           (unsigned)mask, n0, n1, (int)cgra_get_kill_latency(&cgra));
    check(check_consecutive(output_buf, n0, MAX_ITER) == 0,    "col0 output not consecutive");
    check(check_consecutive(output_c1,  n1, MAX_ITER_2C) == 0, "col1 output not consecutive");
    check(cgra_get_killed(&cgra) == 0x3, "KILLED != 0x3");
}

/*
 * 7. Partial kill: kill only column 0 of a 2-column kernel. Open question
 * (TODO T4): what happens to column 1? The loop branch of a multi-column
 * kernel comes from exactly one column, so run both placements:
 *   7a  JUMP in column 0 (the killed column)
 *   7b  JUMP in column 1 (the surviving column)
 * and sweep the delay before the kill, because the outcome may depend on
 * where in the loop column 0 is when the kill lands.
 *
 * Nothing touches the output buffers while a column may still run: a column
 * that keeps running writes past its buffer for as long as the CPU takes, and
 * a slow printf, or a scan for the first zero that the writer stays ahead of,
 * is long enough to run over the stack at the top of RAM. Column 1's
 * survival is measured afterwards: if it kept running between the two kills,
 * it wrote more words than column 0.
 * Informational; only a column that a second kill cannot stop is an error.
 */
static const int PK_DELAYS[] = {0, 1, 2, 3, 5, 8, 13, 20};
#define N_PK ((int)(sizeof(PK_DELAYS) / sizeof(PK_DELAYS[0])))
#define PK_GAP 50   /* CPU loop iterations between the two kills */

static void partial_kill(uint32_t kernel_id, const char *tag, int delay)
{
    clear_bufs();
    launch(kernel_id, output_buf, output_c1);
    int busy = wait_busy(0x3);

    volatile int cpu_work = 0;
    while (cpu_work < delay) cpu_work++;

    cgra_kill(&cgra, 0x1);
    int c0_stopped = wait_idle(0x1);
    uint32_t killed_1 = cgra_get_killed(&cgra);
    cpu_work = 0;
    while (cpu_work < PK_GAP) cpu_work++;
    int c1_busy = (cgra_get_status(&cgra) & 0x2) != 0;

    cgra_kill(&cgra, 0x2);
    int all_stopped = wait_idle(0x3);
    uint32_t killed_2 = cgra_get_killed(&cgra);

    /* Both columns stopped (or the check below fails): safe to read and print */
    int n0 = count_written(output_buf, MAX_ITER);
    int n1 = count_written(output_c1,  MAX_ITER_2C);
    printf("  %s d=%-2d busy=%d c0stop=%d KILLED=0x%x | before 2nd kill: c1 busy=%d | "
           "words c0=%d c1=%d (c1 extra %d) | after 2nd kill KILLED=0x%x\n",
           tag, delay, busy, c0_stopped, (unsigned)killed_1, c1_busy, n0, n1, n1 - n0,
           (unsigned)killed_2);
    check(all_stopped, "HANG: column 1 cannot be stopped after partial kill");
}

static void test_partial_kill(void)
{
    printf("[7] partial kill (informational)\n");
    for (int i = 0; i < N_PK; i++) partial_kill(K_LOOP_2COL,  "7a", PK_DELAYS[i]);
    for (int i = 0; i < N_PK; i++) partial_kill(K_LOOP_2C_J1, "7b", PK_DELAYS[i]);
}

int main(void)
{
    plic_Init();
    plic_irq_set_priority(CGRA_INTR, 1);
    plic_irq_set_enabled(CGRA_INTR, kPlicToggleEnabled);
    plic_assign_external_irq_handler(CGRA_INTR, &handler_irq_cgra);
    CSR_SET_BITS(CSR_REG_MSTATUS, 0x8);
    CSR_SET_BITS(CSR_REG_MIE, 1 << 11);
    cgra.base_addr = mmio_region_from_addr((uintptr_t)CGRA_PERIPH_START_ADDRESS);

    timer_init_cy();
    build_bitstream();
    cgra_cmem_init(imem, kmem);

    input_buf[0] = 0;
    total_errors = 0;


#ifndef ONLY_T7
    test_sweep();
    test_natural_end();
    test_stale_kill();
    test_kill_on_load();
    test_pre_ack_kill();
    test_multi_column();
#endif
    test_partial_kill();

    printf("Total errors: %d\n", total_errors);
    printf("### DONE ###\n");
    return total_errors;
}
