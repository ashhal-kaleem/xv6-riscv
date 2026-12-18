// Mixed workload: 2 CPU-bound jobs (40 ticks each, demoting to
// Q3) competing with 4 I/O-bound jobs.  This is the classic
// MLFQ selling point: the interactive jobs should keep high
// priority and low response/waiting times while the hogs soak
// up the leftover CPU in the low queues.  Under RR all six
// share equally, so the I/O jobs wait behind the hogs.
#include "user/wlcommon.h"

int
main(void)
{
  static struct wl_job jobs[] = {
    {"cpu", WL_CPU, 40, 0, 0},
    {"cpu", WL_CPU, 40, 0, 0},
    {"io", WL_IO, 8, 2, 5},
    {"io", WL_IO, 8, 2, 5},
    {"io", WL_IO, 8, 2, 5},
    {"io", WL_IO, 8, 2, 5},
  };
  exit(wl_run("mixed", jobs, 6));
}
