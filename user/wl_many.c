// Many-short-jobs workload: 20 jobs of 3 ticks each, all
// forked at once.  Each fits inside the Q0 quantum, so under
// MLFQ they run to completion in FIFO order with no demotion;
// under RR they are time-sliced and all finish near the end.
// Probes short-job turnaround and response time.
#include "user/wlcommon.h"

int
main(void)
{
  static struct wl_job jobs[20];
  for (int i = 0; i < 20; i++) {
    jobs[i].role = "short";
    jobs[i].kind = WL_CPU;
    jobs[i].a = 3;
  }
  exit(wl_run("many", jobs, 20));
}
