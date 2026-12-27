# BlockOS: requirements and evidence (space/high-reliability track)

Status legend: **Verified** = run or tested on the target path. **Partial** = some evidence, gap noted.
**Open** = not started. Evidence files are relative to the kernel tree unless stated.

| ID | Requirement | Status | Evidence | Gap |
|----|-------------|--------|----------|-----|
| R1 | Detect a stalled kernel (no forward progress) | Partial | `kernel/progress_watch.hpp/.cpp`; host test `safety/test_progress.cpp` (13 checks); VM stall run logged `BLOCKOS-PROGRESS` after 30 s | Observe only, no reset. Cannot see `cli` hangs (the detector runs in the timer ISR). User-mode spin counts as progress. Counters not atomic on SMP. |
| R2 | Hardware-independent watchdog logic | Partial | `safety/safety.hpp` `Watchdog`; host test `safety/test_safety.cpp` (18 checks, incl. backward clock) | Not wired to the kernel. The existing `blockos_space_tick` heartbeat (`drivers/device_manager.cpp`) is fed by the timer, so it does not detect software hangs. |
| R3 | Corrupted state is detected and repaired | Partial | `safety/safety.hpp` `GuardedRecord` (CRC-32, 3 copies, majority repair); 480 single-bit flips recovered, 2-copy and 3-copy loss tested | Not used by the kernel. A store interrupted between copies can leave mixed generations. Kernel also has SECDED ECC + two state copies in `device_manager.cpp` (not verified by a test here). |
| R4 | Kernel allocator and linear-address guards reject wrapping ranges | Verified (runtime) | `mmaptest` in the VM: 7/7 PASS after the munmap fix (`kernel/user_syscall.cpp`, `SYS_munmap`) | Only the cases in `mmaptest.c`. |
| R5 | Driver-compatibility layer (LinuxKPI subset) | Partial | `linuxkpi/`; boot self-test `LKPI-SELFTEST ... 0 failure(s)` in the VM | No real Linux driver ported yet. `krealloc` omitted, mutex is a spinlock, no sleeping. |
| R6 | Deterministic real-time scheduling with fixed budgets | Partial | Analysis below; probe `jitter.c` run in the VM: 2000 x `nanosleep(1 ms)`, every wake-up within one 2 ms tick (max 2 ms) | Timer is 500 Hz (`pit_init(500)`), so timing resolution is 2 ms, not microseconds. Round-robin only, no priorities or budgets. Syscalls are not preemptible. Network send inside the timer ISR. Measured only on an idle system. |
| R7 | Temporal and memory partitioning of applications (ARINC 653 style) | Open | MMU isolation per process exists | No fixed time partitions. |
| R8 | SpaceWire / MIL-STD-1553 / CAN buses | Open | CAN, GPIO, I2C, SPI, ADC/DAC MMIO exist in `drivers/device_manager.cpp` | No SpaceWire or 1553 driver. No hardware test. |
| R9 | Reproducible regression testing | Partial | Host unit tests (`safety/`); VM run script `/tmp/claude-0/qemu_dolphin.sh` (not in repo) | No CI, no golden-log comparison, no coverage measurement. |
| R10 | Process standards (ECSS-E-ST-40C / ECSS-Q-ST-80C) | Open | This document is the first traceability step | No requirements baseline, no review records, no independent verification. |

## R6 analysis (scheduling determinism)

- Timer: `HardwareTablesManager::init` calls `pit_init(500)`, a 2 ms tick. Every timing claim is limited to this resolution.
- Dispatch: `kernel/preempt.cpp` `pick_next` is round-robin over `process::slot_count()` (128 fixed slots). There are no priorities and no budgets. `kernel/scheduler_preempt.cpp` also calls `pit_init(timer_hz)`, and `kernel/scheduler-deadline.cpp` exists; which one drives user processes was not confirmed.
- Bounded work in the tick: `wake_timed_tasks` scans 128 slots, which is bounded.
- Former unbounded work in the tick: `blockos_space_tick` sent the 1 Hz status frame through `udp_send` from interrupt context. Now the ISR only snapshots the status (`g_status_snap`), and `blockos_space_flush()` sends it from task context, called at syscall entry and in the idle sleeps (`drivers/device_manager.cpp`, `kernel/user_syscall.cpp`). The watchdog reset path stays in the ISR by design. Limitation: a process that runs without any syscall never triggers the flush. Ground link was not connected in the VM, so the wire output itself was not observed.
- Non-preemptible kernel paths: a syscall runs to completion before the task is preempted (see the comment in `preempt.cpp`). The worst-case latency is the longest syscall, which was not measured.
- Measurement (VM, idle): 2000 samples of a 1 ms sleep, every wake-up completed within 2 ms. Only idle load was measured. Under load and for long syscalls the latency is unknown.

## Known open defects found during this work

- `device_manager.cpp` `blockos_space_tick`: the status send was in the timer ISR (R6). Fixed: deferred to `blockos_space_flush()`. Still open: the wire output is not verified without a ground link.

- `device_manager.cpp` `blockos_space_tick`: the heartbeat is refreshed on every timer tick, so its timeout branch can never fire while the timer runs (see R1, R2).
- `kernel/user_syscall.cpp` `SYS_mmap` / `SYS_munmap`: range checks were tightened; keep the user-half bound (`0x0000800000000000`) in any new syscall that takes an address and length.
- Qt-based binaries still fault inside the dynamic loader (see earlier session notes); not related to the safety track.

## Test inventory

- `safety/test_safety.cpp`: watchdog, CRC-32 check value, GuardedRecord round trip, single-bit injection, two- and three-copy loss. Build: `g++ -std=c++17 -O2 -Wall -Wextra`.
- `safety/test_progress.cpp`: progress monitor logic. Includes the kernel header by absolute path.
- `linuxkpi/linuxkpi.cpp` `linuxkpi_selftest()`: runs once after heap init; results on the serial log.
- `userspace` `mmaptest` (source kept in the work directory): mmap/munmap range guards, run in the VM.
