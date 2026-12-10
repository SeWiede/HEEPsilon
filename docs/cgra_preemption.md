# CGRA Preemption

This document describes how to preempt (interrupt/abort) a running CGRA kernel and the architectural constraints involved.

---

## Overview

Two mechanisms exist:

| Level | Mechanism | Kernel cooperation | Measured (4x4, Verilator = ZCU104) |
|---|---|---|---|
| 1 | Kernel polls a flag in SRAM via `LWI` and exits itself | Required | 178 cy end-to-end |
| 2 | CPU writes the `KILL_REQ` register; the column aborts | None | 186 cy end-to-end, 4 cy CGRA-side |

Both discard the kernel's state. Level 1 is described first; Level 2 is in
[Level 2: Hardware Kill Register](#level-2-hardware-kill-register-kill_req).

Level 1 mirrors the "FLEP" approach used in GPU research, adapted to the
shared-SRAM, OBI-bus architecture of HEEPsilon.

---

## How It Works: LWI for Fixed-Address Polling

OpenEdgeCGRA has two load instructions:

| Instruction | Address source | Sequential pointer |
|-------------|---------------|-------------------|
| `LWD` | `rd_data_cnt` (sequential counter) | **advances** each call |
| `LWI` | `muxB` register (any register) | **never advances** |

`LWI` is the key. The kernel loads `&preempt_flag` into a register once at startup via `LWD`, then polls it every iteration via `LWI` — the same physical address, re-read each loop, with no pointer advancement.

### Kernel Design

```
PC 0: LWD R1           ; load &preempt_flag from input (sequential, once)
PC 1: LWI R0, [R1]     ; R0 = *R1 = preempt_flag  ← fixed address, no pointer advance
PC 2: BNE(R0, 0) → 6  ; exit if preempt_flag ≠ 0
PC 3: SADD(R2,1)→R2   ; R2++ (work)
PC 4: SWD R2           ; write output
PC 5: JUMP 1           ; loop back to LWI
PC 6: EXIT
```

### Triggering Preemption: One Store

```c
preempt_flag = 1;   // that's it — CGRA stops within one iteration
```

No slot tracking. No output polling. No iteration knowledge. The CPU writes to one fixed address at any time and the CGRA stops at its next flag check.

---

## Verified Behavior

Tested in `sw/applications/preemption/cgra_loop_preempt` — CPU busy-loops for DELAY iterations then writes `preempt_flag = 1`:

```
cpu_delay=0     cgra_iters=5     preempt_cy=178
cpu_delay=50    cgra_iters=72    preempt_cy=178
cpu_delay=150   cgra_iters=205   preempt_cy=178
cpu_delay=300   cgra_iters=405   preempt_cy=178
cpu_delay=500   cgra_iters=672   preempt_cy=178
```

Proportional preemption, 0 errors. Measured 2026-09-04 on Verilator 5.040 and on
the ZCU104 (4x4 grid, 6 memory banks). **Both produce bit-identical numbers in
every row and both columns.**

The CPU sets the flag at any time — the CGRA stops within one iteration
regardless of when.

### Why the iteration counts moved

An earlier, uninstrumented version of this test reported `cgra_iters` of
0/67/200/400/667 — five lower in every row. The difference is the cost of the
`rv_timer` read taken immediately before the store: it delays the flag write by
roughly five CGRA iterations. That is measurement overhead in the iteration
column, not a change in behaviour.

---

## Preemption Latency

`preempt_cy` is **178 cycles, constant** across every delay in the sweep, in
simulation and on hardware alike.

**This is an upper bound on the CGRA's stop latency, not the stop latency
itself.** The measured interval spans:

```
store preempt_flag = 1
  -> CGRA reaches its next LWI, sees the flag, takes BNE to EXIT
  -> acc_end asserted, col_status cleared
  -> EXT_INTR_0 -> PLIC -> interrupt dispatch
  -> handler_irq_cgra() sets cgra_done
  -> polling loop in main() observes it, second rv_timer read
```

Everything from `acc_end` onward is CPU-side overhead the CGRA does not control.
Software cannot separate the two halves: the CGRA performance counters report
`col_active` only from kernel start — and `col_active` already includes stall
cycles — never time-since-flag. Isolating the CGRA-internal component requires
hardware support.

On the constancy: the variable part of this interval (where in the 5-instruction
kernel loop the flag write lands) is at most a few cycles, while the fixed part
(EXIT, `acc_end`, PLIC, dispatch) dominates. Whether the total is genuinely
phase-locked or the jitter is simply too small to surface at this resolution has
**not** been established — the sweep varies only the CPU delay, which may not
decorrelate the two loops.

178 cycles is the end-to-end number any hardware preemption mechanism has to
beat, measured on the same path. Level 2 measures 186 cycles on that path; see
below.

---

## Timing Notes

The CGRA iterates faster than a CPU busy-loop on this workload (~4:3 ratio). This
was originally recorded as a Verilator observation; the ZCU104 run reproduces it
exactly, so it is not a simulation artefact. The exact ratio depends on the
kernel's memory access pattern.

---

## Level 2: Hardware Kill Register (`KILL_REQ`)

Registers in the CGRA control block (base `0x20070000`), appended after the
performance counters. Offsets below are for the 4x4 build (`cgra_regs.h` has
the generated values for other grids).

| Offset | Register | Access | Meaning |
|---|---|---|---|
| `0x54` | `KILL_REQ` | write-1-to-set | Bit N aborts column N. Cleared by hardware when the column ends; dropped while the column is idle |
| `0x58` | `KILL_CLR` | write, self-clearing | Bit N cancels a pending kill on column N (niche: a kill normally takes effect within ~2 cycles; only useful while the column is stalled or still loading; not covered by a test) |
| `0x5c` | `KILLED` | read-only | Bit N: column N ended because of a kill, not `EXIT`. Cleared at the next launch on that column |
| `0x60` | `KILL_LAT_CYCLES` | read-only | Cycles from the kill being registered to the column ending, most recent kill. Minimum 2 |

Driver: `cgra_kill(mask)`, `cgra_kill_running()`, `cgra_kill_clear(mask)`,
`cgra_get_killed()`, `cgra_get_kill_latency()`.

Behaviour:
- In `RCS_FSM_EXEC` a kill freezes the PC and, once no ALU or data stall is
  pending, takes the same EXEC → DONE → IDLE path as `EXIT`: `acc_end` fires,
  `COL_STATUS` clears, the completion interrupt is raised.
- A kill during kernel load (CONF/SYNCH) is held and takes effect when
  execution starts.
- A kill to an idle column is dropped. It cannot abort a kernel launched later.
- Kills accumulate: a second `cgra_kill()` does not cancel the first.
- If `EXIT` and the kill land in the same cycle, the kernel counts as finished
  (`KILLED` stays 0).
- Gap: a kill written after `cgra_set_kernel()` but before the launch ack
  finds the column not yet busy and is dropped.

### Questa: `CVE2DataReqPayloadX`

Questa reports 4× `CVE2DataReqPayloadX` in CGRA apps (not in `hello_world`).
The X is on the CPU's write-data lines **during a load**, where the bus
ignores them; the CV32E20 X-check covers `data_wdata_o` for loads too.
Real hardware has no X; Verilator maps X to 0. Treated as simulator noise.
(Not proven to predate the Level 2 RTL; that would need a Questa build of the
old tree — not worth it.)

### Multi-column kernels

The mask is in physical columns. `cgra_kill_running()` kills every busy
column. Killing only some columns of a kernel does not hang anything, but the
outcome depends on where the loop branch is: the branch requests of a
multi-column kernel are merged and exactly one column branches for all of them.
- Kill the column holding the branch: the other columns lose their loop branch
  and run into their own `EXIT`.
- Kill a column without the branch: the others keep running until killed.

Kill every column of a kernel.

### Measurements

`sw/applications/preemption/cgra_hw_preempt` (7 tests), 4x4, identical on Verilator 5.040
and ZCU104:

```
cpu_delay=0     cgra_iters=12    preempt_cy=186   kill_lat=4
cpu_delay=50    cgra_iters=113   preempt_cy=186   kill_lat=4
cpu_delay=500   cgra_iters=1013  preempt_cy=186   kill_lat=4
2-column kernel:                                  kill_lat=5
```

`preempt_cy` uses the same path as Level 1 (timer read → store → interrupt →
`cgra_done` observed). `kill_lat` is the hardware counter: CGRA-side only, no
bus write, no interrupt.

For this 3-instruction loop Level 2 is 8 cycles slower end-to-end than Level 1:
the time is dominated by the register write over the peripheral bus and the
interrupt path. Level 2 needs no flag check in the kernel, and its CGRA-side
latency does not grow with the length of the kernel's loop; Level 1's does.

### Under bus load

`sw/applications/preemption/cgra_bus_load`, 4x4, CPU cycles via `mcycle` (no bus access),
4 runs each (min/avg/max; single values below are the average). Measured
2026-12-01 on the bitstream with the bus disturber; **Verilator and ZCU104
produce identical output.** The bus is X-HEEP `onetoM`: one round-robin
arbiter shared by CPU fetch, CPU data, DMA, the CGRA column masters and the
bus disturber's master.

| Load | CPU busy loop | L1 store | L2 store | L1 e2e | L2 e2e | L2 `kill_lat` |
|---|---|---|---|---|---|---|
| none | 2405 (1.0×) | 12 | 8 | 134 | 130 | 5 |
| CGRA light | 4737 (2.0×) | 33 | 12 | 236 | 230 | 4 |
| DMA | 4410 (1.8×) | 29 | 17 | 239 | 228 | 6 |
| CGRA max | 5452 (2.3×) | 33 | 23 | 281 | 266 | 4 |
| CGRA max + DMA | 7616 (3.2×) | 55 | 31 | 426 | 403 | 6 |
| DMA reading flash | 16616 (6.9×) | 39 | 23 | 822 | 807 | 7 |
| CGRA reading flash | 196989 (82×) | 1628 | 1314 | 12022 | 11412 | 4 |
| both reading flash | 248855 (103×) | 1977 | 1289 | 15809 | 15122 | 138 |
| disturber master, SRAM, full rate | 3406 (1.4×) | 16 | 10 | 145 | 139 | 5 |
| disturber master, SRAM, 25% | 2586 (1.1×) | 13 | 8 | 139 | 131 | 5 |
| disturber master, 50-cy slow window | 44858 (18.7×) | 225 | 115 | 1962 | 1907 | 4 |
| disturber master, 200-cy slow window | 165008 (68.6×) | 825 | 415 | 7212 | 7007 | 4 |

Load sources:
- CGRA: a 3-column kernel on columns 1–3; every row does `LWI`+`SWI` on a
  fixed SRAM address each iteration (light: 8 NOPs padding).
- DMA: channel 0 copying one word to one word repeatedly.
- Flash: the memory-mapped SPI flash (`0x40000000`, `obi_spimemio`) as a slow
  slave — one read takes 121 cycles vs. 7 for SRAM. The CGRA variant has all
  12 rows of columns 1–3 reading it; the DMA variant reads it as source.
- Disturber: the traffic master of `hw/rtl/bus_disturber.sv`
  (`docs/bus_disturber.md`) — an extra bus master independent of CGRA and DMA,
  reading SRAM, or reading one of its own slow windows with the given delay.

Columns: `store` = the preempting store alone (interrupts masked around it;
Level 2 as a direct register write, not `cgra_kill()`, whose call adds ~23
cycles); `e2e` = store → completion interrupt seen by `main()`; `kill_lat` =
hardware counter, CGRA side only.

What it shows:
- **SRAM-only load costs ≤ ~3×**, bounded by round-robin fairness: end-to-end
  grows like the CPU busy loop; the CGRA side stays at 4–6 cycles. One extra
  master on SRAM (the disturber at full rate) costs 1.4×.
- **A slow slave costs up to ~100×.** While a slow access is in flight the
  shared bus path is held, so every master waits behind it. This holds for the
  real flash and for the disturber's slow window alike, and scales with the
  slave's latency (50 cy → 18.7×, 200 cy → 68.6× CPU slowdown).
- The CPU has no cache and fetches over the same bus, so a busy bus stalls the
  CPU itself, including the code that issues the preemption and the
  interrupt handler.
- **The CGRA side can grow too:** a kill waits for the victim's in-flight
  memory access (no dangling OBI request), and that access can wait behind
  slow reads (`kill_lat` 138 in one flash case). Level 1's flag `LWI` is stuck
  behind them the same way.
- Single values (store times, `kill_lat`) depend on where in the traffic the
  store or the victim's access lands. They are deterministic per binary but
  shift when the code layout changes, so compare trends, not single cells.
  Example: the flash rows of an earlier binary (2026-11-24) showed L1 store
  1225 and `kill_lat` 406 for "CGRA reading flash".
- Level 1 and Level 2 end-to-end stay within ~10% of each other in every row.

### Bus topology: `onetoM` vs `NtoM`

Same binaries, X-HEEP generated with `make mcu-gen BUS=NtoM` (a real N-to-M
crossbar: masters only contend when they target the same slave). Measured
2026-12-01, **Verilator and ZCU104 identical** for `NtoM` as well. CPU cycles,
average of 4 runs:

| Load | CPU busy loop `onetoM` → `NtoM` | L1 e2e `onetoM` → `NtoM` | L2 e2e `onetoM` → `NtoM` | L2 `kill_lat` `NtoM` |
|---|---|---|---|---|
| none | 2405 → 2005 | 134 → 133 | 130 → 123 | 2 |
| CGRA max + DMA | 7616 → 2005 | 426 → 139 | 403 → 131 | 3 |
| CGRA reading flash | 196989 → 2005 | 12022 → 133 | 11412 → 123 | 2 |
| both reading flash | 248855 → 2005 | 15809 → 133 | 15122 → 123 | 2 |
| disturber, 200-cy slow window | 165008 → 2005 | 7212 → 133 | 7007 → 258 | 2 |

(`NtoM` rows for the other loads are all within 123–140 cycles e2e, CPU loop
2005 everywhere; full output in the `TODO_cgra_preemption.md` log.)

- With `NtoM` **no load slows the CPU**, which fetches from its own SRAM bank,
  and preemption stays at 123–140 cycles e2e under every load, flash included.
  The `onetoM` slowdowns of up to ~100× are a property of the bus topology.
- The remaining case: L2 store 142 cycles under the 200-cycle slow-window
  load. `KILL_REQ` and the disturber's windows sit behind the same slave (the
  always-on peripheral subsystem), so the kill write queues behind the pending
  slow access. With `NtoM`, contention remains only between masters targeting
  the same slave — here the peripheral path.
- Unloaded, `NtoM` is also slightly faster: `cgra_hw_preempt` 186 → 173
  cycles, `cgra_loop_preempt` 178 → 168 (rv_timer path); `kill_lat` 4–5 → 2–3.
- Cost on ZCU104 (routed, `NtoM` + disturber vs. the 2026-11-23 `onetoM`
  build without disturber): `system_bus` 971 → 3368 LUT; whole design
  52,157 → 61,403 LUT. The disturber is 721 LUT / 737 FF; the remaining
  ~6k LUT difference is spread over X-HEEP and the CGRA and not attributed
  (no `onetoM` + disturber area report exists). Timing met (WNS +3.565 ns).
- The project default stays `onetoM`. Both bitstreams are kept:
  `fpga_builds/4x4/zcu104_onetoM_disturber/` and
  `fpga_builds/4x4/zcu104_NtoM_disturber/` (each with `manifest.txt`).
  Switching: `make mcu-gen BUS=NtoM` (back: `make mcu-gen`), then rebuild the
  simulator / bitstream. The generated X-HEEP files are untracked, so the
  switch leaves no git diff.

For Level 3 (direct wire): under SRAM load it can remove only the store (9–31
of 131–403 cycles); under slow-slave load the store alone can reach >1800
cycles, so the wire matters much more there. It does not fix the CPU-side
notification path, and it inherits the in-flight-access wait unless the kill
can abort without waiting — which OBI does not allow once a request is issued.
With an `NtoM` bus most of the motivation disappears (see above). Design:
`docs/cgra_preemption_level3.md`.

`spimemio` gotcha: it starts only after `START_SPIMEM` (offset 0x0 of
`SPI_MEMIO_START_ADDRESS`) is written and `soc_ctrl` selects it
(`soc_ctrl_select_spi_memio()`); the flash bootloader does this, on-chip boot
does not. Before that, any read of the flash region never returns and hangs
its master.

---

## Architectural Constraints

### 1. No State Save on Preemption

There is no mechanism to checkpoint the CGRA's register file or program counter. Preemption is "abort and discard" — partially-completed iterations produce no output. If resumption is needed, the software layer must track which iterations completed (via the output buffer) and re-launch from that point.

### 2. CMEM Is Safe to Overwrite During Execution

The CGRA reads CMEM (instruction memory) only during the **CONF phase** (kernel load). During EXEC it operates entirely from its local `conf_reg_file`. This means:

- The CPU (or DMA) can write a new kernel to CMEM while the current kernel runs.
- When the current kernel exits, the new kernel is already in place.

This enables a **preempt + hot-swap** pattern:
1. Preempt current kernel via output-observed flag write.
2. (In parallel) Write new kernel to CMEM via MMIO or DMA.
3. Launch new kernel via `cgra_set_kernel(new_id)`.

Use a kernel ID the columns have not just run. Each column caches the ID of
the kernel it last loaded (`col_ker_id` in `cgra_controller.sv`) and skips CONF
when the same ID is launched again, so rewriting CMEM under a reused ID does
not reload it. (Found by reading the RTL; not yet exercised by a test.)

### 3. Cross-Column Preemption Requires Software Coordination (Level 1)

With Level 1, if multiple columns are active, each column must check the flag independently — there is no hardware broadcast. (Level 2 kills columns directly; see above.) A typical multi-column pattern:

- **Column 0** checks an external (CPU-written) flag. On detection it writes a shared `local_stop` word to SRAM and EXITs.
- **Columns 1–3** check `local_stop` each iteration. They EXIT when they see it.

This introduces a lag of up to one iteration between the first column detecting the flag and the others stopping.

### 4. All Rows in a Column Share One Program Counter

Within a column, all rows execute the same instruction stream. There is no mechanism to have row 0 check the flag while rows 1–3 skip the check — all rows in a column execute the flag-check LWD simultaneously (each reading from their own sequential slot).

---

## Memory Layout

```c
volatile int32_t preempt_flag = 0;      // THE preemption address — one word
int32_t          input_buf[1]  = { (int32_t)&preempt_flag };
volatile int32_t output_buf[N];         // CGRA writes results here sequentially

cgra_set_read_ptr (&cgra, (uint32_t)input_buf,  col);
cgra_set_write_ptr(&cgra, (uint32_t)output_buf, col);
```

The input buffer contains only the address of `preempt_flag`. The kernel loads it once via `LWD`, stores it in `R1`, and then polls `*R1` via `LWI` every iteration. `preempt_flag` itself is not part of any sequential stream.
