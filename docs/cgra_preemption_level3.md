# CGRA Preemption — Level 3 design ("super interrupt")

Status: **design only, nothing implemented** (2026-12-01). Levels 1 and 2 are in
`docs/cgra_preemption.md`; plan and history in `TODO_cgra_preemption.md` (T6).

## Goal

A kill path into the CGRA that does not go over the bus:

1. The CPU triggers it with a single instruction, no load/store.
2. Optionally, hardware events trigger it with no CPU involvement at all
   (switches, timers, external signals) — an "event router".

Both land on the same place as Level 2 (`KILL_REQ`), so all Level 2 semantics
stay: per-column mask, dropped on idle columns, `KILLED` status,
`KILL_LAT_CYCLES`, completion interrupt.

## What the measurements say it can and cannot buy

From `docs/cgra_preemption.md`, "Under bus load" (ZCU104 = Verilator):

| Load | L2 store | L2 `kill_lat` | L2 end-to-end |
|---|---|---|---|
| none | 8 | 5 | 130 |
| CGRA max + DMA (SRAM) | 31 | 6 | 403 |
| disturber, 200-cy slow window | 415 | 4 | 7007 |
| CGRA + DMA reading flash | 1289 | 138 | 15122 |

- Level 3 removes the **store** column: up to ~1300+ cycles under slow-slave
  load, but only 8–31 cycles under SRAM load.
- It does **not** remove `kill_lat`: the kill still waits for the victim's
  in-flight memory access, because an issued OBI request cannot be taken
  back. Under slow-slave load this can be 100+ cycles.
- It does **not** speed up the CPU learning about the kill (completion
  interrupt + handler), which is most of end-to-end and stalls with the bus.
- So the "time until the CGRA is free" (store + `kill_lat`) becomes nearly
  load independent; end-to-end notification does not.
- The event router removes the CPU from the trigger entirely — the main reason
  to build Level 3 beyond the slow-slave case.
- **The bus topology matters more than Level 3** (measured 2026-12-01, see
  `docs/cgra_preemption.md`, "Bus topology"): with X-HEEP's `NtoM` crossbar the
  same loads leave preemption at 123–140 cycles e2e (vs. up to 15k with
  `onetoM`) and the L2 store at 7 cycles — except when the disturbing traffic
  targets the same slave as `KILL_REQ` (the peripheral path: 142 cycles under
  a 200-cycle slow window). Level 3 still helps there, and for the event
  router; as a fix for bus contention, switching to `NtoM` is cheaper
  (~2.4k LUT for the crossbar, no RTL to write).

## Mechanism 1 — custom instruction via CORE-V-XIF

### Facts from the tree

- CPU is CV32E20 (`cve2`), instantiated through
  `hw/vendor/esl_epfl_x_heep/hw/core-v-mini-mcu/cve2_xif_wrapper.sv`.
  The generated `cpu_subsystem.sv` uses `X_INTERFACE = 0` today.
- XIF is enabled by an X-HEEP **Python** config with `system.set_xif(CvXIf(...))`
  (example: `hw/vendor/esl_epfl_x_heep/configs/cv32e20_xif_fpu.py`). HEEPsilon
  currently generates from `configs/general.hjson`; it would need its own
  Python config (passed as `PYTHON_X_HEEP_CFG` to `make mcu-gen`).
- `hw/rtl/heepsilon_top.sv` already instantiates `if_xif ext_if` and connects
  it to `x_heep_system`; the coprocessor attaches to its coprocessor-side
  modports.
- CV32E20 XIF subset: issue, commit, result. No memory interface (not needed).
- Offload rule (`cve2_id_stage.sv`): an instruction the core decodes as illegal
  is offered on `x_issue` while the XIF scoreboard is free.
- Commit is asserted **in the same cycle** as the issue handshake
  (`x_commit_valid = x_issue_valid & x_issue_ready`, `commit_kill = 0`), so the
  instruction is non-speculative immediately.
- `accept = 1, writeback = 0` retires the instruction in one cycle, **but** the
  accept sets a scoreboard bit (per instruction id) that only a result
  transaction clears. The coprocessor must therefore send `x_result` (with
  `we = 0`) for every accepted instruction, or the core stops offloading after
  `2^x_id_width` kills.

### Proposed coprocessor ("cgra_kill_xif", in `hw/rtl/`)

- Instruction: RISC-V `custom-0` opcode (`0001011`), R-type, one funct3/funct7
  pair reserved for "CGRA kill". `rs1` = column mask. No destination.
  Software: `asm volatile(".insn r CUSTOM_0, 0, 0, x0, %0, x0" :: "r"(mask));`
  — no compiler change.
- Issue: accept exactly that encoding (`accept = 1, writeback = 0,
  register_read = rs1`), reject everything else (`accept = 0`, so other
  illegal instructions still trap).
- On the issue handshake (= commit): drive `kill_wire[N_COL-1:0] = rs1[N_COL-1:0]`
  for one cycle.
- Next cycle: `x_result` with the instruction id, `we = 0`, to free the
  scoreboard.

### Into the CGRA

- New input on `cgra_top` (vendored → new patch in
  `hw/vendor/patches/esl_epfl_cgra/`): `kill_ext_i[N_COL-1:0]`, passed to
  `peripheral_regs`, OR-ed into the `KILL_REQ` **set** path:
  `d = (q | kill_ext_i) & kill_keep`, `de` also on `|kill_ext_i`.
  Reusing the register keeps every Level 2 behaviour and makes
  `KILL_LAT_CYCLES` measure Level 3 the same way.
- Cost: one extra register stage vs. driving the controller directly
  (~1 cycle). Worth it for identical semantics.

### Expected latency

Kill instruction decode → issue handshake → wire → `KILL_REQ` set: a few
cycles, no bus access. Plus `kill_lat` as today.

## Mechanism 2 — event router

A small block in `hw/rtl/` between event sources and `kill_ext_i`:

- Registers (a slot on the external peripheral demux, like the bus disturber):
  per source an enable and a column mask; a sticky "last source" for software.
- Candidate sources, to be checked one by one:
  - GPIO pins / ZCU104 switches and buttons (`gpio_io` is a top-level port of
    `heepsilon_top`; which board pins are mapped is in the XDC files).
  - A timer: either an own down-counter in the router (simplest, fully
    deterministic — good for experiments) or an X-HEEP timer interrupt, if it
    can be brought out of `x_heep_system` (internal peripheral interrupts are
    not exported today; only `ext_intr_vector` goes in).
  - The bus disturber (e.g. "kill when a slow access exceeds N cycles") —
    optional, for experiments.
  - Off-chip: a PMOD pin driven from a PC/network side, for the manual tests
    the user wants.
- Router OR-s the enabled sources into `kill_ext_i`, same path as the XIF
  coprocessor.

## Open questions

1. XIF configuration: does HEEPsilon's toolchain (`mcu-gen`, FuseSoC core
   files, FPGA flow) work with a Python X-HEEP config? Area/timing cost of
   `X_INTERFACE = 1` on ZCU104.
2. `if_xif ext_if` parameters in `heepsilon_top.sv` (id width, number of
   source registers) must match the `CvXIf` settings.
3. Kill while the column is still loading (CONF): Level 2 holds it until EXEC.
   Same for Level 3 unless an abort-from-CONF path is added (T2).
4. Should a Level 3 kill also be able to cancel a launch that is not yet
   acknowledged (the T2 pre-ack gap)? The wire could clear the pending
   `KERNEL_ID` request.
5. Event router sources: which GPIO / buttons are wired on the ZCU104 build.

## Verification plan

- `cgra_hw_preempt`-style test with the custom instruction instead of the
  register write: same 7 cases, same pass criteria.
- `cgra_bus_load` with a third level (L3): expect store ≈ 1–2 cycles in every
  load row, `kill_lat` unchanged, end-to-end dominated by the interrupt path.
- Event router: timer source with a known delay → `KILL_LAT_CYCLES` and
  `KILLED`; GPIO source tested on the board.

## Effort estimate (rough)

- XIF config + coprocessor + CGRA input + test: medium (new X-HEEP config is the
  unknown; the coprocessor itself is small).
- Event router with own timer + GPIO sources: small–medium.
- Each needs a bitstream rebuild; both can share one.
