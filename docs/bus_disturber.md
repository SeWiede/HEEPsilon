# Bus disturber

`hw/rtl/bus_disturber.sv` — a configurable source of bus contention for
experiments, independent of the CGRA. **Transparent after reset**: all window
delays 0, traffic master off. Driver: `sw/external/drivers/bus_disturber/bus_disturber.h`.
Test: `sw/applications/bus/bus_disturber_test`.

Two halves, usable separately or together:

- **Slow slave.** Four address windows; an access to window *k* completes only
  after `DELAY[k]` cycles. Any master can access a window: CPU, DMA, CGRA, or
  the unit's own traffic master.
- **Traffic master.** One access at a time, read or write, to
  `[TG_ADDR, TG_ADDR + TG_SPAN)`, during the first `TG_ACTIVE` cycles of every
  `TG_PERIOD`-cycle period (`TG_PERIOD = 0`: always). Counts granted requests,
  cycles waiting for grant and cycles waiting for the response, so the
  contention it met is measured, not just its offered load.

## Where it sits, and why

| Port | Connection | Address |
|---|---|---|
| Slow slave + config | 2nd external peripheral (register bus), next to the CGRA's registers | `0x20071000`–`0x20071FFF` |
| Traffic master | extra external master (`DISTURB_MASTER_IDX = N_COL`) | — |

X-HEEP routes each of its masters to "internal" or "external" *before* its
internal `onetoM` arbiter (`system_bus.sv`). A slow slave on the external OBI
segment (where the CGRA's context memory is) would only block masters
accessing that segment. The external *peripheral* port sits behind the
internal bus, so a pending window access holds the shared path — the same
situation as the memory-mapped SPI flash.

The traffic master enters X-HEEP's internal arbiter like the CGRA columns and
competes with every other master. It can target SRAM, peripherals, the flash,
or its own slow windows.

## Register map

Offsets from `DISTURB_PERIPH_START_ADDRESS` (`0x20071000`). Full-word accesses
only (byte enables are ignored).

| Offset | Name | Access | Meaning |
|---|---|---|---|
| `0x000` | `CTRL` | rw | `[0]` TG_EN, `[1]` TG_WRITE, `[2]` CLEAR counters (self-clearing; the write also sets bits 0–1) |
| `0x004` | `TG_ADDR` | rw | target base address, word aligned |
| `0x008` | `TG_SPAN` | rw | bytes stepped through from `TG_ADDR`; 0 or 4 = fixed address |
| `0x00C` | `TG_PERIOD` | rw | period in cycles; 0 = always active |
| `0x010` | `TG_ACTIVE` | rw | active cycles at the start of each period |
| `0x014` | `TG_WDATA` | rw | data written in write mode |
| `0x020` | `TG_REQS` | ro | granted requests |
| `0x024` | `TG_WAIT_GNT` | ro | cycles with a request waiting for grant |
| `0x028` | `TG_WAIT_RSP` | ro | cycles waiting for the response after grant |
| `0x040 + 4k` | `DELAY[k]` | rw | response delay of window *k*, cycles |
| `0x060 + 4k` | `ACCESSES[k]` | ro | completed accesses to window *k* |
| `0x800 + 0x100·k` | window *k* | rw | slow window; one scratch word, any address inside aliases it |

`CLEAR` resets `TG_REQS`, `TG_WAIT_*` and `ACCESSES[*]`. Window delays and
traffic-master settings are only changed by writing them.

## Usage

```c
#include "bus_disturber.h"

bd_set_window_delay(0, 100);                       // window 0: 100-cycle slave
bd_tg_config(BD_WINDOW_ADDR(0), 0, 0, 0, 0);       // master: read window 0, always
bd_tg_start(0);                                    // 0 = read, 1 = write
/* ... experiment ... */
bd_tg_stop();
/* let the last access complete (>= window delay), then: */
uint32_t reqs = bd_tg_reqs(), wait = bd_tg_wait_rsp();
bd_reset();                                         // back to transparent
```

Rate control: `bd_tg_config(addr, span, period, active, wdata)` — e.g.
`period = 100, active = 25` keeps the master active 25% of the time. At full
rate the master issues one SRAM access about every 4 cycles (it waits for each
response, and spends one idle cycle between accesses).

## Measured (`bus_disturber_test`, Verilator = ZCU104)

| | `onetoM` (default) | `NtoM` |
|---|---|---|
| Window read at delay 0 / 10 / 50 / 200 / 1000 | 8 / 18 / 58 / 208 / 1008 cycles | 7 / 17 / 57 / 207 / 1007 cycles |
| Master, SRAM reads, 5000 cycles: full rate / 10% duty | 1254 / 150 requests | 1671 / 200 requests |
| Master reading a 100-cycle window: CPU busy loop | 28× slower | unchanged |

Test case 6 reports the CPU slowdown but does not check it, because it depends
on the bus topology (`onetoM`: a pending slow access holds the shared path;
`NtoM`: only masters targeting the same slave wait). Both bitstreams pass the
test. Hardware cost on ZCU104: 721 LUT / 737 FF.

Note for experiments: the disturber's windows share the always-on peripheral
subsystem with the CGRA's `KILL_REQ` register, so with `NtoM` a slow-window
load still delays the Level 2 kill store (142 cycles at a 200-cycle window).
That is the one contention `NtoM` does not remove.

Preemption under disturber load: see `docs/cgra_preemption.md`, "Under bus
load".
