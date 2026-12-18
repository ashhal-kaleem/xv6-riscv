# RR vs MLFQ comparison (Step 9)

## Protocol

- Branches: `rr-baseline` at `fa2ddcb` (untouched; workloads copied into a
  detached worktree as uncommitted files, plus syscall-number defines so the
  user stubs assemble — the RR kernel returns -1 for the MLFQ syscalls) vs
  `mlfq-scheduler` at `1d98047`.
- `CPUS=1` (spare cores hide queueing), tick duration unchanged on both
  branches, fresh `fs.img` per branch.
- All five Step 8 workloads per boot, 3 repetitions per branch:
  `wl_cpu; wl_io; wl_mixed; wl_many; wl_few`.
- Jobs burn a fixed amount of work calibrated in iterations-per-tick at
  startup, so nominal CPU demand is the same on both branches.
- Metrics are means over the 3 repetitions, in ticks (~0.1s each).
  Response/turnaround are wall-clock (`uptime()`), measurable on both
  branches. Waiting time and context switches come from the MLFQ counters
  and are **not measurable on RR** (no such counters), shown as —.

## Results

| Workload | Metric | RR | MLFQ | Change |
|---|---|---:|---:|---:|
| cpu (4×30) | makespan | 98.7 | 106.3 | +7.7% |
| | avg response | 1.0 | 6.0 | worse |
| | avg turnaround | 97.3 | 104.7 | +7.6% |
| | avg waiting / switches | — | 78.3 / 85.7 | |
| io (4×10×(2+5)) | makespan | 85.0 | 85.7 | +0.8% |
| | avg response | 1.0 | 2.0 | |
| | avg turnaround | 79.0 | 77.3 | −2.2% |
| | avg waiting / switches | — | 61.7 / 173.7 | |
| mixed (2 hogs + 4 io) | makespan | 128.3 | 129.0 | +0.5% |
| | avg response | 2.0 | 7.0 | worse |
| | avg turnaround | 112.7 | 103.7 | −8.0% |
| | avg waiting / switches | — | 82.3 / 171.3 | |
| many (20×3) | makespan | 56.3 | 55.0 | −2.3% |
| | avg response | 9.0 | 24.7 | worse |
| | avg turnaround | 48.3 | 27.3 | **−43.5%** |
| | avg waiting / switches | — | 24.7 / 20.0 | |
| few (3×60) | makespan | 156.0 | 153.0 | −1.9% |
| | avg response | 1.0 | 4.0 | |
| | avg turnaround | 154.3 | 151.3 | −1.9% |
| | avg waiting / switches | — | 100.7 / 135.7 | |

Per-repetition avg turnaround was tight (e.g. many: RR 48/49/48,
MLFQ 27/28/27; mixed: RR 115/110/113, MLFQ 104/104/103), so the
differences above are not run-to-run noise, except `cpu` makespan.

### Mixed workload by role (means over all jobs and repetitions)

| Role | RR turnaround | MLFQ turnaround | MLFQ waiting | MLFQ end level |
|---|---:|---:|---:|---:|
| io | 107.8 | 92.8 (−13.9%) | 79.8 | 0.6 |
| cpu (hog) | 124.2 | 127.7 (+2.8%) | 89.2 | 2.3 |

## Interpretation

- **Many short jobs** is MLFQ's clearest win: jobs finish inside the Q0
  quantum in FIFO order (exactly one dispatch per job, 20 switches), so
  average turnaround drops 43%. The cost is response time: under RR every
  job gets a slice within ~9 ticks, while under MLFQ a job's first run
  waits for all jobs ahead of it (avg 24.7). MLFQ trades response for
  turnaround here — the classic SJF-like behaviour.
- **Mixed** shows the intended separation: I/O jobs stay in Q0/Q1
  (end level 0.6) and finish 14% sooner than under RR, paid for by the
  hogs ending in Q2/Q3 and finishing ~3% later. Overall average
  turnaround improves 8% at equal makespan.
- **I/O-only and few-long** are roughly neutral, as expected: with no
  competing hogs there is little for priority to fix, and long jobs
  round-robin in Q3 much as they do under RR.
- **CPU-only** is MLFQ's worst case: identical long jobs gain nothing
  from priority, response is worse (full quanta before peers run), and
  makespan/turnaround were ~8% worse. Part of that gap is measurement
  overhead that exists only on the MLFQ side (occupancy sampler child,
  per-tick aging scan) and calibration variance; it should not be read
  as pure scheduler cost.

## Caveats

- Waiting time and context switches cannot be measured on the RR
  baseline without adding the very counters being evaluated, so those
  columns are MLFQ-only.
- The MLFQ runs include a sampler child printing queue occupancy every
  10 ticks; the RR runs have no equivalent process. This slightly
  penalises MLFQ makespans.
- 12 of 222 per-job CSV rows were garbled by concurrent serial output
  and excluded from the by-role breakdown; all 30 summary rows (the
  source of the main table) were intact.
- Work calibration is per-boot; nominal CPU demand can vary a few
  percent between boots with host speed.
