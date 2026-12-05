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

  printf("PID    PPID    STATE    SIZE    NAME\n");
  for (int i = 0; i < n; i++) {
    printf("%d    %d    %s    %lu    %s\n", procs[i].pid, procs[i].ppid,
           statename(procs[i].state), procs[i].sz, procs[i].name);
  }
  exit(0);
}
