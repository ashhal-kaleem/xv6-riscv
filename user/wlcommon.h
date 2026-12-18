// Shared harness for the five MLFQ evaluation workloads
// (wl_cpu, wl_io, wl_mixed, wl_many, wl_few).
//
// Each workload forks a fixed set of child jobs, waits for them,
// and prints CSV rows (prefixed "CSV,") so the serial log can be
// scraped directly into a spreadsheet or the Step 10 dashboard:
//
//   CSV,header,workload,role,pid,fork_tick,start_tick,end_tick,
//       response_wall,turnaround_wall,ctime,first_run,response,
//       turnaround,waiting,run,switches,level
//   CSV,job,...            one row per child job, printed by the
//                          child itself just before exit
//   CSV,sample,workload,tick,occ_q0,occ_q1,occ_q2,occ_q3,num_procs
//                          queue occupancy sampled every 10 ticks
//                          by a sampler child (MLFQ branch only)
//   CSV,summary,workload,children,start_tick,end_tick,makespan,
//       avg_response_wall,avg_turnaround_wall,avg_waiting,
//       total_run,total_switches
//                          aggregated by the parent from the
//                          per-job results children report over a
//                          pipe (avg_waiting/total_* are -1 on
//                          the RR baseline)
//
// The same source builds and runs on both branches: wall-clock
// fields come from uptime() and work everywhere, while the
// getpinfo()/get_sched_stats() fields are filled only when those
// syscalls exist (probed once by the parent; on the RR baseline
// they are unknown syscalls returning -1, and the fields are
// reported as -1).  That keeps the work performed identical on
// both branches, which is what makes the Step 9 comparison fair.
//
// Times are ticks (roughly 0.1s).  Job parameters are sized for
// CPUS=1, where queueing effects are visible; on more CPUs spare
// cores hide them.

#include "kernel/types.h"
#include "user/user.h"
#include "kernel/pstat.h"

#define WL_CPU 0 // busy-wait a ticks, never blocks
#define WL_IO 1  // a rounds of: busy b ticks, pause c ticks

struct wl_job {
  char *role;
  int kind;
  int a, b, c;
};

// Burn n ticks of CPU time.  This must be a fixed amount of
// work, not a wall-clock busy-wait: jobs sharing one CPU would
// otherwise each finish after n wall ticks having consumed only
// a fraction of n CPU ticks, and demotion/queueing would barely
// register.  The parent calibrates iterations-per-tick once
// (wl_calibrate) and children inherit it, so every job performs
// the same work on either branch and on any host speed.
static int wl_units_per_tick; // 1000-iteration units per CPU tick

static void
wl_burn_units(int units)
{
  volatile int x = 0;
  for (int u = 0; u < units; u++)
    for (int i = 0; i < 1000; i++)
      x += i;
  (void)x;
}

static void
wl_calibrate(void)
{
  // Check uptime() only every 100 units: a syscall per small
  // block would dominate the calibration loop and overestimate
  // the work per tick (the burn loop itself makes no syscalls).
  int start = uptime();
  int units = 0;
  while (uptime() - start < 10) {
    wl_burn_units(100);
    units += 100;
  }
  wl_units_per_tick = units / 10;
}

static void
wl_busy(int n)
{
  wl_burn_units(n * wl_units_per_tick);
}

// Per-job result sent from child to parent over a pipe so the
// parent can aggregate the summary row.
struct wl_result {
  int response_wall;
  int turnaround_wall;
  int waiting;
  int run;
  int switches;
};
static int wl_pipe[2];

static int wl_mlfq; // set by parent before forking; children inherit

// Print this job's CSV row.  Called by the child just before
// exit, so turnaround is "so far" (etime is stamped in kexit
// moments later) and the MLFQ counters are final for practical
// purposes.
static void
wl_report(char *workload, char *role, int fork_tick, int start_tick)
{
  int end_tick = uptime();
  int ctime = -1, first_run = -1, response = -1, turnaround = -1;
  int waiting = -1, run = -1, switches = -1, level = -1;

  if (wl_mlfq) {
    static struct pstat ps;
    if (getpinfo(&ps) == 0) {
      for (int i = 0; i < NPROC; i++) {
        if (ps.proc[i].inuse && ps.proc[i].pid == getpid()) {
          ctime = (int)ps.proc[i].ctime;
          first_run = ps.proc[i].first_run;
          response = ps.proc[i].response_time;
          turnaround = ps.proc[i].turnaround_time;
          waiting = ps.proc[i].waiting_time;
          run = (int)ps.proc[i].total_run;
          switches = ps.proc[i].num_switches;
          level = ps.proc[i].level;
          break;
        }
      }
    }
  }

  printf("CSV,job,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
         workload, role, getpid(), fork_tick, start_tick, end_tick,
         start_tick - fork_tick, end_tick - fork_tick,
         ctime, first_run, response, turnaround, waiting, run,
         switches, level);

  struct wl_result r;
  r.response_wall = start_tick - fork_tick;
  r.turnaround_wall = end_tick - fork_tick;
  r.waiting = waiting;
  r.run = run;
  r.switches = switches;
  write(wl_pipe[1], &r, sizeof(r));
}

static void
wl_child(char *workload, struct wl_job *job, int fork_tick)
{
  int start_tick = uptime();
  if (job->kind == WL_CPU) {
    wl_busy(job->a);
  } else {
    // I/O-bound: short CPU bursts separated by sleeps.  Blocking
    // before the quantum expires keeps the job in a high queue
    // under MLFQ, which is the behaviour this workload probes.
    for (int i = 0; i < job->a; i++) {
      wl_busy(job->b);
      pause(job->c);
    }
  }
  wl_report(workload, job->role, fork_tick, start_tick);
  exit(0);
}

// Sampler child: print queue occupancy every 10 ticks until the
// parent kills it.  Only forked on the MLFQ branch.  It mostly
// sleeps in pause(), so its own scheduling footprint is small;
// it exists to feed the Step 10 occupancy-over-time chart.
static void
wl_sampler(char *workload)
{
  struct sched_stats st;
  for (;;) {
    pause(10);
    if (get_sched_stats(&st) < 0)
      exit(0);
    printf("CSV,sample,%s,%d,%d,%d,%d,%d,%d\n", workload,
           (int)st.ticks, st.queue_occupancy[0],
           st.queue_occupancy[1], st.queue_occupancy[2],
           st.queue_occupancy[3], st.num_procs);
  }
}

static int
wl_run(char *workload, struct wl_job *jobs, int njobs)
{
  struct sched_stats st;
  wl_mlfq = (get_sched_stats(&st) == 0);

  printf("CSV,header,workload,role,pid,fork_tick,start_tick,end_tick,"
         "response_wall,turnaround_wall,ctime,first_run,response,"
         "turnaround,waiting,run,switches,level\n");
  printf("WORKLOAD %s children=%d mlfq=%d start_tick=%d\n",
         workload, njobs, wl_mlfq, uptime());

  wl_calibrate();
  int start = uptime();
  pipe(wl_pipe);
  int sampler = -1;
  if (wl_mlfq) {
    sampler = fork();
    if (sampler == 0)
      wl_sampler(workload);
  }
  for (int i = 0; i < njobs; i++) {
    int fork_tick = uptime();
    int pid = fork();
    if (pid == 0)
      wl_child(workload, &jobs[i], fork_tick);
    if (pid < 0)
      printf("WORKLOAD %s fork failed at job %d\n", workload, i);
  }
  int status;
  for (int i = 0; i < njobs; i++)
    wait(&status);
  int end = uptime();
  if (sampler > 0) {
    kill(sampler);
    wait(&status);
  }

  // Aggregate the per-job results.  Children wrote theirs before
  // exiting and the pipe buffer holds them all, so reading after
  // reaping cannot block.
  close(wl_pipe[1]);
  int sum_resp = 0, sum_turn = 0, sum_wait = 0, sum_run = 0;
  int sum_switches = 0, got = 0;
  struct wl_result r;
  while (got < njobs && read(wl_pipe[0], &r, sizeof(r)) == sizeof(r)) {
    sum_resp += r.response_wall;
    sum_turn += r.turnaround_wall;
    if (r.waiting >= 0)
      sum_wait += r.waiting;
    if (r.run >= 0)
      sum_run += r.run;
    if (r.switches >= 0)
      sum_switches += r.switches;
    got++;
  }
  close(wl_pipe[0]);
  printf("CSV,summary,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", workload,
         njobs, start, end, end - start,
         got ? sum_resp / got : -1, got ? sum_turn / got : -1,
         wl_mlfq && got ? sum_wait / got : -1,
         wl_mlfq ? sum_run : -1, wl_mlfq ? sum_switches : -1);
  printf("WORKLOAD %s done makespan=%d ticks\n", workload, end - start);
  return 0;
}
