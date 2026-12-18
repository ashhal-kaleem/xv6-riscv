# xv6-riscv with an MLFQ scheduler

A university OS course project: MIT's [xv6-riscv](https://github.com/mit-pdos/xv6-riscv)
with its default round-robin scheduler replaced by a real kernel-level
**Multilevel Feedback Queue (MLFQ)** scheduler. This is an actual kernel
modification, not a user-space simulation.

Branches:

- `rr-baseline` — pristine upstream xv6 (`fa2ddcb`), never modified.
- `mlfq-scheduler` — the MLFQ implementation, built in 10 incremental,
  individually tested commits on top of `rr-baseline`.

## Scheduler design

Four explicit FIFO priority queues (circular buffers of `struct proc *`
in `kernel/mlfq.c`, not a scan of the process table), Q0 highest:

| Queue | Quantum (ticks) |
|---|---:|
| Q0 | 4 |
| Q1 | 8 |
| Q2 | 16 |
| Q3 | 32 |

One tick is ~0.1s, so the Q0 quantum is ~0.4s.

Rules:

- New processes (fork/exec path, `userinit`) start in Q0.
- A process that exhausts its level's quantum (cumulative
  `ticks_in_level`, so yielding just before expiry does not game the
  allotment) is demoted one level, capped at Q3.
- Blocking (sleep) or voluntary yield does **not** demote; level and
  remaining quantum are preserved across wakeup.
- A wakeup into a higher queue than the running process pre-empts it
  promptly, without demotion.
- **Aging:** a RUNNABLE process waiting more than 30 consecutive ticks
  is promoted one level (never above Q0), counters reset.
- **Priority boosting:** every 100 ticks all RUNNABLE/RUNNING/SLEEPING
  processes are reset to Q0, bounding starvation regardless of load.
- Exactly one queue entry per RUNNABLE process, none for other states;
  the scheduler dequeues under the queue lock, then locks and
  revalidates the process before dispatch. SMP-safe: dequeue is atomic,
  so two CPUs can never dispatch the same process. Lock order is
  `p->lock` → queue lock (leaf); aging/boosting run once per global
  tick on CPU 0 after `tickslock` is released, so no process lock is
  ever taken under `tickslock`.

## New system calls

Defined in `kernel/pstat.h` (shared kernel/user ABI), numbers 23–25:

- `int set_priority(int pid, int level)` — move a process to a queue
  level (0–3); -1 on invalid level/pid or zombie.
- `int getpinfo(struct pstat *out)` — per-process snapshot: pid, state,
  level, `ticks_in_level`, `wait_ticks`, `ctime`, `first_run`, `etime`,
  `total_wait`, `total_run`, `num_switches`, derived response /
  turnaround / waiting times (ticks; -1 = not known yet), name.
  Per-entry snapshots, not atomic system-wide.
- `int get_sched_stats(struct sched_stats *out)` — tick count, live
  process count, per-queue occupancy, average waiting/turnaround/
  response times, total context switches.

Timestamps/counters are captured in `allocproc()` (`ctime`), on
dispatch (`first_run`, `num_switches`), in `kexit()` (`etime`), per
timer tick while RUNNING (`total_run`), and per global tick while
RUNNABLE (`total_wait`).

## Build and run

Requires a RISC-V toolchain and QEMU, e.g. on Debian/Ubuntu:

```sh
sudo apt install gcc-riscv64-unknown-elf qemu-system-misc
make
make qemu          # default CPUS=3
make qemu CPUS=1   # single CPU: queueing effects are clearest
```

Exit QEMU with `Ctrl-a x`.

## Workloads and evaluation

Five workloads share a harness (`user/wlcommon.h`) and print CSV rows
(`CSV,job`, `CSV,sample`, `CSV,summary`) on the serial console. Jobs
burn a fixed amount of work calibrated in iterations-per-tick at
startup, and probe for the MLFQ syscalls once, so identical binaries
run on both branches (MLFQ-only fields print -1 on RR):

```sh
$ wl_cpu     # 4 CPU-bound jobs x 30 ticks
$ wl_io      # 4 I/O jobs, 10 rounds of 2-tick burst / 5-tick pause
$ wl_mixed   # 2 CPU hogs + 4 I/O jobs
$ wl_many    # 20 short jobs x 3 ticks
$ wl_few     # 3 long jobs x 60 ticks
```

Results of the RR-vs-MLFQ comparison (3 repetitions per branch,
`CPUS=1`) are in [RESULTS.md](RESULTS.md); [dashboard.html](dashboard.html)
visualises queue occupancy, a Gantt timeline, and the comparison bars
(Chart.js via CDN, data embedded from the serial CSV logs).

Headlines (average turnaround, ticks, RR → MLFQ): many-short-jobs
48.3 → 27.3 (−43%, response trades off 9.0 → 24.7), mixed 112.7 → 103.7
(−8%; I/O jobs −14%, hogs +3%), io and few roughly neutral, cpu-only
~8% worse for MLFQ including measurement overhead. Waiting time and
context switches are MLFQ-only metrics — the RR baseline has no
counters to measure them with. See RESULTS.md for protocol and caveats.

## Testing

Every kernel step was verified before committing: build, boot to shell,
focused tests (stress fork/exit/sleep/wakeup on multiple CPUs,
simultaneous-dispatch and queue-corruption instrumentation, pre-emption
and starvation/aging/boost benchmarks, syscall error cases), and the
full xv6 `usertests` suite passing (`ALL TESTS PASSED`) at both
`CPUS=3` and `CPUS=1`.

```sh
make qemu
$ usertests
```

## Layout of the changes

- `kernel/mlfq.c`, `kernel/mlfq.h` — queues, quanta, aging/boost limits
- `kernel/pstat.h` — `pinfo`/`pstat`/`sched_stats` ABI
- `kernel/proc.h`, `kernel/proc.c` — per-process MLFQ state, dispatch,
  timer quantum accounting, aging, boosting, syscall implementations
- `kernel/trap.c` — timer tick drives quantum accounting, aging, boosting
- `kernel/syscall.h`, `kernel/syscall.c`, `kernel/sysproc.c`,
  `user/user.h`, `user/usys.pl` — syscall wiring
- `user/wl_*.c`, `user/wlcommon.h` — evaluation workloads
- `RESULTS.md`, `dashboard.html` — comparison results and visualisation

Upstream xv6 acknowledgments and licence are in `README` and `LICENSE`.
