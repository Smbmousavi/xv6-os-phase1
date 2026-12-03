#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

static struct pinfo procs[NPROC];

static const char *states[] = {
  [UNUSED] = "UNUSED",
  [USED] = "USED",
  [SLEEPING] = "SLEEPING",
  [RUNNABLE] = "RUNNABLE",
  [RUNNING] = "RUNNING",
  [ZOMBIE] = "ZOMBIE",
};

int
main(void)
{
  int count = getprocs(procs, NPROC);
  if (count < 0) {
    fprintf(2, "ps: getprocs failed\n");
    return 1;
  }

  printf("PID PPID STATE SIZE NAME");
#ifdef SCHEDULER_MLFQ
  printf(" QUEUE WAIT BURST CONFIDENCE");
#endif
  printf("\n");
  for (int i = 0; i < count; i++) {
    struct pinfo *p = &procs[i];
    const char *state = "UNKNOWN";
    if (p->state >= UNUSED && p->state <= ZOMBIE)
      state = states[p->state];
    printf("%d %d %s %lu %s", p->pid, p->ppid, state, p->sz, p->name);
#ifdef SCHEDULER_MLFQ
    printf(" %d %d %d %d", p->queue, p->wait_ticks,
           p->burst_time, p->confidence);
#endif
    printf("\n");
  }
  return 0;
}
