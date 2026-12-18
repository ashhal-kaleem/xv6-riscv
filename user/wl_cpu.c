// CPU-bound workload: 4 jobs that never block, 30 ticks each.
// Under MLFQ each job demotes Q0->Q1->Q2->Q3 (4+8+16 ticks of
// quantum) and finishes in Q3; under RR they share the CPU in
// 1-tick slices.  Probes demotion and long-job fairness.
#include "user/wlcommon.h"

int
main(void)
{
  static struct wl_job jobs[] = {
    {"cpu", WL_CPU, 30, 0, 0},
    {"cpu", WL_CPU, 30, 0, 0},
    {"cpu", WL_CPU, 30, 0, 0},
    {"cpu", WL_CPU, 30, 0, 0},
  };
  exit(wl_run("cpu", jobs, 4));
}
