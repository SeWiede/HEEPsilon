# HEEPsilon applications

Each app is a folder with a `main.c` (or `main.cpp`). Apps may sit in group
subfolders; the app **name** is the folder name and must be unique across
`sw/`.

```bash
make app PROJECT=<name>            # finds the app's folder by itself
make run-verilator PROJECT=<name>
./run.py --target sim --tests <name>
./run.py --list                    # all apps found (sw/applications, sw/satmapit)
```

`make` looks `PROJECT` up under `sw/applications/` and `sw/satmapit/` and sets
`APP_DIR` to its parent folder relative to `sw/` (override with
`APP_DIR=…`). `run.py` searches both trees recursively; `--apps-root DIR`
adds another folder below `sw/`.

## Layout

Upstream HEEPsilon apps stay flat at the top level; apps added on this fork
are grouped by purpose.

| Folder | Apps | Purpose |
|---|---|---|
| (top level) | `cgra_check_conf`, `cgra_dbl_search`, `cgra_fft`, `cgra_func_test`, `cgra_load_store_test`, `kernel_test`, `mmul_os`, `transformer`, `transformer_without_cgra`, `trans_versasense` | Upstream HEEPsilon apps |
| `preemption/` | `cgra_loop_preempt` | Level 1: kernel polls a flag in SRAM |
| | `cgra_hw_preempt` | Level 2: `KILL_REQ` register, 7 test cases |
| | `cgra_multi_kernel` | Two kernels running concurrently, kill one (4 cases) |
| | `cgra_bus_load` | Preemption latency under bus load (CGRA, DMA, flash, disturber) |
| `bus/` | `bus_disturber_test` | Functional test of `hw/rtl/bus_disturber.sv` |
| `cgra_tests/` | `cgra_alu_test`, `cgra_fullgrid_test`, `cgra_leftright_test` | CGRA ISA / grid / mesh tests |
| `cgra_kernels/` | `cgra_fir`, `cgra_sad`, `cgra_cpu_parallel` | Hand-written CGRA kernels, CPU+CGRA in parallel |
| `board/` | `rgb_led` | Board demo (GPIO) |

Toolchain-generated kernel apps live in `sw/satmapit/` (see
`docs/cgra_kernel_toolchain.md`).

Docs: preemption `docs/cgra_preemption.md`, `docs/cgra_preemption_level3.md`;
bus disturber `docs/bus_disturber.md`.
