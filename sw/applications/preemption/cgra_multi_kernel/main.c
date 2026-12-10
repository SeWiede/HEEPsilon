/*
 * cgra_multi_kernel — killing one of two concurrently running kernels
 *
 * Two single-column kernels run at the same time on different columns:
 *   K_ENDLESS  counts forever into one word (no EXIT reachable)
 *   K_FINITE   counts to N into one word, then EXITs
 * Both write through SWI to a fixed address, so neither can run over a buffer.
 *
 * Tests:
 *   1. kill one of two endless kernels: the other keeps running, KILLED and
 *      COL_STATUS are per column
 *   2. kill the endless kernel while the finite one runs: the finite one ends
 *      with exactly N, not flagged as killed
 *   3. kill the finite kernel mid-run: it stops short of N, the endless one
 *      keeps running
 *   4. relaunch on the freed column while the other kernel still runs: the new
 *      kernel completes correctly (no kill leaks onto it)
 *
 * Each 1-column kernel takes the first free column, so the first launch lands
 * on column 0 and the second on column 1.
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

#define INSTR(ma, mb, op, rs, we, fs, imm) \
    (  ((uint32_t)((ma)  & 0xF ) << 28) \
     | ((uint32_t)((mb)  & 0xF ) << 24) \
     | ((uint32_t)((op)  & 0x1F) << 19) \
     | ((uint32_t)((rs)  & 0x3 ) << 17) \
     | ((uint32_t)((we)  & 0x1 ) << 16) \
     | ((uint32_t)((fs)  & 0x7 ) << 13) \
     | ((uint32_t)((imm) & 0x1FFF)    ))

#define SRC_ZERO  0
#define SRC_R1    7
#define SRC_R2    8
#define SRC_R3    9
#define SRC_IMM   10

#define OP_SADD  1
#define OP_BNE   17
#define OP_JUMP  20
#define OP_LWD   21
#define OP_SWI   24
#define OP_EXIT  25

#define KMEM_WORD(cols, start, n) \
    (((uint32_t)(cols) << 12) | ((uint32_t)(start) << 5) | ((uint32_t)(n) - 1))

#define K_ENDLESS 1
#define K_FINITE  2
#define E_START   0
#define E_N       6
#define F_START   (E_START + E_N)
#define F_N       7

#define N_FINITE  2000
#define TIMEOUT   20000   /* status polls */

static volatile int irq_count;
static cgra_t       cgra;

static volatile int32_t word_a, word_b, word_c;
static int32_t in_a[2] __attribute__((aligned(4)));
static int32_t in_b[2] __attribute__((aligned(4)));
static int32_t in_c[2] __attribute__((aligned(4)));
static int32_t dummy_out[4] __attribute__((aligned(4)));

static uint32_t imem[CGRA_CMEM_TOT_DEPTH];
static uint32_t kmem[CGRA_KMEM_DEPTH];

static int errors;

void handler_irq_cgra(uint32_t id) { irq_count++; }

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("  FAIL: %s\n", what);
        errors++;
    }
}

static void build_bitstream(void)
{
    memset(imem, 0, sizeof(imem));
    memset(kmem, 0, sizeof(kmem));

    /* K_ENDLESS: R3 = &word; R2 = 0; loop { R2++; *R3 = R2 } */
    imem[E_START + 0] = INSTR(0,        0,       OP_LWD,  3, 1, 0, 4);
    imem[E_START + 1] = INSTR(SRC_ZERO, SRC_IMM, OP_SADD, 2, 1, 0, 0);
    imem[E_START + 2] = INSTR(SRC_R2,   SRC_IMM, OP_SADD, 2, 1, 0, 1);
    imem[E_START + 3] = INSTR(SRC_R2,   SRC_R3,  OP_SWI,  0, 0, 0, 0);
    imem[E_START + 4] = INSTR(SRC_ZERO, SRC_IMM, OP_JUMP, 0, 0, 0, 2);
    imem[E_START + 5] = INSTR(0,        0,       OP_EXIT, 0, 0, 0, 0);
    kmem[K_ENDLESS] = KMEM_WORD(0x1, E_START, E_N);

    /* K_FINITE: R3 = &word; R1 = N; R2 = 0; do { R2++; *R3 = R2 } while (R2 != R1) */
    imem[F_START + 0] = INSTR(0,        0,       OP_LWD,  3, 1, 0, 4);
    imem[F_START + 1] = INSTR(0,        0,       OP_LWD,  1, 1, 0, 4);
    imem[F_START + 2] = INSTR(SRC_ZERO, SRC_IMM, OP_SADD, 2, 1, 0, 0);
    imem[F_START + 3] = INSTR(SRC_R2,   SRC_IMM, OP_SADD, 2, 1, 0, 1);
    imem[F_START + 4] = INSTR(SRC_R2,   SRC_R3,  OP_SWI,  0, 0, 0, 0);
    imem[F_START + 5] = INSTR(SRC_R2,   SRC_R1,  OP_BNE,  0, 0, 0, 3);
    imem[F_START + 6] = INSTR(0,        0,       OP_EXIT, 0, 0, 0, 0);
    kmem[K_FINITE] = KMEM_WORD(0x1, F_START, F_N);
}

static void launch(uint32_t kernel_id, int32_t *in)
{
    cgra_wait_ready(&cgra);
    cgra_set_read_ptr (&cgra, (uint32_t)in, 0);
    cgra_set_write_ptr(&cgra, (uint32_t)dummy_out, 0);
    cgra_set_kernel(&cgra, kernel_id);
}

/* Wait until COL_STATUS & mask == want. Returns 0 on timeout. */
static int wait_status(uint32_t mask, uint32_t want)
{
    for (int i = 0; i < TIMEOUT; i++)
        if ((cgra_get_status(&cgra) & mask) == want) return 1;
    return 0;
}

static void pause(int n)
{
    for (volatile int i = 0; i < n; i++) ;
}

/* Is the kernel writing `w` still making progress? */
static int progressing(volatile int32_t *w)
{
    int32_t a = *w;
    pause(200);
    return *w != a;
}

/* Stop everything that may still run, so the next test starts clean */
static void cleanup(void)
{
    cgra_kill_running(&cgra);
    wait_status(0xF, 0);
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

    build_bitstream();
    cgra_cmem_init(imem, kmem);

    in_a[0] = (int32_t)&word_a;
    in_b[0] = (int32_t)&word_b;
    in_c[0] = (int32_t)&word_c;
    in_a[1] = in_b[1] = in_c[1] = N_FINITE;

    /* ------------------------------------------------------------------ */
    printf("[1] kill one of two endless kernels\n");
    word_a = word_b = 0;
    irq_count = 0;
    launch(K_ENDLESS, in_a);
    check(wait_status(0x1, 0x1), "first kernel not on column 0");
    launch(K_ENDLESS, in_b);
    check(wait_status(0x3, 0x3), "second kernel not on column 1");
    pause(100);

    cgra_kill(&cgra, 0x1);
    check(wait_status(0x1, 0x0), "column 0 not stopped");
    uint32_t status = cgra_get_status(&cgra), killed = cgra_get_killed(&cgra);
    int a_after = word_a;
    int b_runs = progressing(&word_b);
    int a_frozen = (word_a == a_after);
    int irq1 = irq_count;
    cleanup();
    printf("  status=0x%x KILLED=0x%x  col1 running=%d  col0 frozen=%d  irqs=%d\n",
           (unsigned)status, (unsigned)killed, b_runs, a_frozen, irq1);
    check(status == 0x2, "COL_STATUS != 0x2 after killing column 0");
    check(killed == 0x1, "KILLED != 0x1");
    check(b_runs, "column 1 stopped although only column 0 was killed");
    check(a_frozen, "column 0 still writing after its kill");
    check(irq1 == 1, "expected exactly one completion interrupt");

    /* ------------------------------------------------------------------ */
    printf("[2] kill the endless kernel while the finite one runs\n");
    word_a = word_b = 0;
    irq_count = 0;
    launch(K_ENDLESS, in_a);
    check(wait_status(0x1, 0x1), "endless kernel not on column 0");
    launch(K_FINITE, in_b);
    check(wait_status(0x3, 0x3), "finite kernel not on column 1");
    cgra_kill(&cgra, 0x1);
    check(wait_status(0x3, 0x0), "kernels did not both end");
    killed = cgra_get_killed(&cgra);
    printf("  finite result=%d (expected %d)  KILLED=0x%x  irqs=%d\n",
           (int)word_b, N_FINITE, (unsigned)killed, irq_count);
    check(word_b == N_FINITE, "finite kernel result wrong");
    check(killed == 0x1, "KILLED != 0x1 (finite kernel must not count as killed)");
    check(irq_count == 2, "expected two completion interrupts");
    cleanup();

    /* ------------------------------------------------------------------ */
    printf("[3] kill the finite kernel mid-run\n");
    word_a = word_b = 0;
    irq_count = 0;
    launch(K_ENDLESS, in_a);
    check(wait_status(0x1, 0x1), "endless kernel not on column 0");
    launch(K_FINITE, in_b);
    check(wait_status(0x3, 0x3), "finite kernel not on column 1");
    pause(50);
    cgra_kill(&cgra, 0x2);
    check(wait_status(0x2, 0x0), "finite kernel not stopped");
    killed = cgra_get_killed(&cgra);
    int partial = word_b;
    int a_runs = progressing(&word_a);
    int b_frozen = (word_b == partial);
    cleanup();
    printf("  finite stopped at %d of %d  KILLED=0x%x  endless running=%d\n",
           partial, N_FINITE, (unsigned)killed, a_runs);
    check(partial > 0 && partial < N_FINITE, "finite kernel not stopped mid-run");
    check(killed == 0x2, "KILLED != 0x2");
    check(a_runs, "endless kernel stopped although only column 1 was killed");
    check(b_frozen, "finite kernel still writing after its kill");

    /* ------------------------------------------------------------------ */
    printf("[4] relaunch on the freed column while the other kernel runs\n");
    word_a = word_b = word_c = 0;
    launch(K_ENDLESS, in_a);
    check(wait_status(0x1, 0x1), "endless kernel not on column 0");
    launch(K_ENDLESS, in_b);
    check(wait_status(0x3, 0x3), "second endless kernel not on column 1");
    cgra_kill(&cgra, 0x1);
    check(wait_status(0x1, 0x0), "column 0 not stopped");
    irq_count = 0;
    launch(K_FINITE, in_c);                    /* takes the freed column 0 */
    int ok = 0;
    for (int i = 0; i < TIMEOUT && !ok; i++) ok = (irq_count >= 1 && word_c == N_FINITE);
    killed = cgra_get_killed(&cgra);
    int b_still = progressing(&word_b);
    cleanup();
    printf("  relaunched result=%d (expected %d)  KILLED=0x%x  column 1 running=%d\n",
           (int)word_c, N_FINITE, (unsigned)killed, b_still);
    check(ok, "relaunched kernel did not complete with the right result");
    check((killed & 0x1) == 0, "relaunched kernel flagged as killed");
    check(b_still, "column 1 disturbed by the relaunch");

    printf("Total errors: %d\n", errors);
    printf("### DONE ###\n");
    return errors;
}
