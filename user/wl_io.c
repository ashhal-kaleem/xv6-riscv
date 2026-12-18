// I/O-bound workload: 4 jobs, each 10 rounds of 2 ticks of CPU
// then 5 ticks asleep.  Bursts are shorter than the Q0 quantum,
// so under MLFQ these jobs should stay in Q0/Q1 and get prompt
// service after every wakeup; under RR they queue behind
// whatever else is runnable.  Probes interactive response time.
#include "user/wlcommon.h"

int
main(void)
{
  static struct wl_job jobs[] = {
    {"io", WL_IO, 10, 2, 5},
    {"io", WL_IO, 10, 2, 5},
    {"io", WL_IO, 10, 2, 5},
    {"io", WL_IO, 10, 2, 5},
  };
  exit(wl_run("io", jobs, 4));
}
