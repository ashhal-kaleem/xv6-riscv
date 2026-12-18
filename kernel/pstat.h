// Shared MLFQ scheduler statistics structures, used by the
// getpinfo() and get_sched_stats() system calls in both the kernel
// and user space.  xv6 has no pre-existing pstat header, so this
// file defines the ABI; kernel and user code must include it
// rather than redeclaring the structures.
//
// Times are in ticks (roughly 0.1s each).  ctime is stamped in
// allocproc(), first_run on first dispatch, etime on exit;
// num_switches counts dispatches, total_run is charged one tick
// per timer tick spent RUNNING and total_wait one per global tick
// spent RUNNABLE (tick-granularity sampling, so partial ticks are
// rounded).  A derived time of -1 means "not known yet" -- for
// example response_time before a process has ever run.

#include "types.h"
#include "param.h"
#include "mlfq.h"

// Per-process scheduler information.  state uses the kernel's
// enum procstate values: 0=UNUSED, 1=USED, 2=SLEEPING,
// 3=RUNNABLE, 4=RUNNING, 5=ZOMBIE.
struct pinfo {
  int inuse;          // 1 if this proc-table slot is occupied
  int pid;
  int state;
  int level;          // MLFQ queue level, 0 (highest) to 3
  int ticks_in_level; // ticks consumed in the current quantum
  int wait_ticks;     // consecutive ticks RUNNABLE but not running
  uint ctime;         // creation tick
  int first_run;      // first dispatch tick, or -1 if never run
  uint etime;         // exit tick (valid once state is ZOMBIE)
  uint total_wait;    // cumulative ticks RUNNABLE but not running
  uint total_run;     // cumulative ticks RUNNING
  int num_switches;   // times dispatched by the scheduler
  int response_time;  // first_run - ctime, or -1
  int turnaround_time; // etime (or now, if live) - ctime, or -1
  int waiting_time;   // total_wait
  char name[16];
};

// One entry per proc-table slot, in slot order.  This is a
// per-entry snapshot, not an atomic system-wide snapshot: each
// entry is filled under that process's lock, but processes may
// fork, exit or change state while the table is being copied, so
// consecutive entries need not describe the same instant.  That is
// the right trade-off here -- holding every p->lock at once would
// need a global lock order and would stall scheduling -- and it is
// sufficient for workload statistics sampled over time.
struct pstat {
  struct pinfo proc[NPROC];
};

// System-wide scheduler statistics.  Averages are integer ticks,
// computed over the processes for which the value is known, or -1
// if it is known for none of them.
struct sched_stats {
  uint ticks;                     // current global tick count
  int num_procs;                  // live processes (not UNUSED/ZOMBIE)
  int queue_occupancy[NMLFQ];     // RUNNABLE processes per level
  int avg_waiting_time;
  int avg_turnaround_time;
  int avg_response_time;
  int total_switches;             // sum of num_switches over live procs
};
