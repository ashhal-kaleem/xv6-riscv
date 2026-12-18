// Few-long-jobs workload: 3 jobs of 60 ticks each.  All demote
// to Q3 and round-robin there with 32-tick quanta under MLFQ
// (aging/boosting also fire during the ~180-tick makespan);
// under RR they slice every tick.  Probes context-switch counts
// and long-job turnaround.
#include "user/wlcommon.h"

int
main(void)
{
  static struct wl_job jobs[] = {
    {"long", WL_CPU, 60, 0, 0},
    {"long", WL_CPU, 60, 0, 0},
    {"long", WL_CPU, 60, 0, 0},
  };
  exit(wl_run("few", jobs, 3));
}
