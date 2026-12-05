#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static struct pinfo procs[NPROC];

static const char *
statename(int state)
{
  // Match enum procstate in kernel/proc.h without importing kernel internals.
  static const char *states[] = {
    "UNUSED", "USED", "SLEEPING", "RUNNABLE", "RUNNING", "ZOMBIE"
  };

  if (state < 0 || state >= sizeof(states) / sizeof(states[0]))
    return "UNKNOWN";
  return states[state];
}

int
main(void)
{
  int n = getprocs(procs, NPROC);

  if (n < 0) {
    fprintf(2, "ps: getprocs failed\n");
    exit(1);
  }

#ifdef SCHEDULER_MLFQ
  printf("PID    PPID    STATE    SIZE    NAME    QUEUE    WAIT    BURST    CONF\n");
#else
  printf("PID    PPID    STATE    SIZE    NAME\n");
#endif
  for (int i = 0; i < n; i++) {
    printf("%d    %d    %s    %lu    %s", procs[i].pid, procs[i].ppid,
           statename(procs[i].state), procs[i].sz, procs[i].name);
#ifdef SCHEDULER_MLFQ
    printf("    %d    %u    %d    %d", procs[i].queue_level,
           procs[i].waiting_ticks, procs[i].burst_time, procs[i].confidence);
#endif
    printf("\n");
  }
  exit(0);
}
