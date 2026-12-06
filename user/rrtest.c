#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

#ifdef MLFQ_QUANTUM_TEST
#define NWORKERS 3
static struct pinfo procs[NPROC];

static void
worker(int reader, int writer, int ready_reader, int ready_writer)
{
  char byte;
  close(writer);
  close(ready_reader);
  if (rrtest_q1() < 0)
    exit(1);

  int n = getprocs(procs, NPROC);
  int in_q1 = 0;
  if (n > 0 && n <= NPROC) {
    for (int i = 0; i < n; i++)
      if (procs[i].pid == getpid() && procs[i].queue_level == MLFQ_Q1)
        in_q1 = 1;
  }
  if (!in_q1)
    exit(1);
  // All workers must be Q1 before release. Otherwise strict priority can let
  // the first promoted child run repeatedly while its peers are still Q3.
  byte = 'r';
  if (write(ready_writer, &byte, 1) != 1)
    exit(1);
  close(ready_writer);
  int released = read(reader, &byte, 1);
  close(reader);
  if (released != 0)
    exit(1);

  // uptime bounds wall time only; kernel quantum accounting uses local timers.
  // Three competing workers run long enough for several turns on one CPU.
  uint start = uptime();
  uint64 duration = (uint64)RR_QUANTUM * 4 * NWORKERS;
  volatile uint64 value = getpid();
  int completed = 0;
  // The iteration cap also keeps the workload finite if ticks stop advancing.
  for (uint block = 0; block < 1000000; block++) {
    for (uint i = 0; i < 10000; i++)
      value += (value << 1) ^ i;
    if ((uint)(uptime() - start) >= duration) {
      completed = 1;
      break;
    }
  }
  if (!completed)
    exit(1);
  // An early block must work immediately, even with an unfinished quantum.
  int slept = pause(1);
  exit(slept == 0 ? 0 : 1);
}
#endif

int
main(void)
{
#ifndef MLFQ_QUANTUM_TEST
  fprintf(2, "rrtest: disabled; rebuild SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1\n");
  exit(1);
#else
  int gate[2];
  int ready[2];
  int pids[NWORKERS];
  int created = 0, failed = 0;
  if (pipe(gate) < 0) {
    fprintf(2, "rrtest: pipe failed\n");
    exit(1);
  }
  if (pipe(ready) < 0) {
    close(gate[0]);
    close(gate[1]);
    fprintf(2, "rrtest: readiness pipe failed\n");
    exit(1);
  }
  for (int i = 0; i < NWORKERS; i++) {
    int pid = fork();
    if (pid < 0) {
      failed = 1;
      break;
    }
    if (pid == 0)
      worker(gate[0], gate[1], ready[0], ready[1]);
    pids[created++] = pid;
  }
  close(gate[0]);
  close(ready[1]);
  for (int i = 0; i < created; i++) {
    char byte;
    if (read(ready[0], &byte, 1) != 1) {
      failed = 1;
      break;
    }
  }
  close(ready[0]);
  printf("rrtest: parent=%d quantum=%u; worker PIDs:", getpid(),
         (uint)RR_QUANTUM);
  for (int i = 0; i < created; i++)
    printf(" %d", pids[i]);
  printf("\nrrtest: releasing workers; inspect quantum traces\n");
  // EOF releases every child. No worker inherits Q1 from its parent.
  close(gate[1]);
  if (failed)
    for (int i = 0; i < created; i++)
      kill(pids[i]);
  for (int i = 0; i < created; i++) {
    int status = -1;
    int pid = wait(&status);
    int known = 0;
    for (int j = 0; j < created; j++) {
      if (pid == pids[j]) {
        pids[j] = 0;
        known = 1;
        break;
      }
    }
    printf("rrtest: reaped pid=%d status=%d\n", pid, status);
    if (!known || status != 0)
      failed = 1;
  }
  for (int i = 0; i < created; i++)
    if (pids[i] != 0)
      failed = 1;
  printf("rrtest: %s (workload/cleanup; verify quantum lengths in trace)\n",
         failed ? "FAIL" : "PASS");
  exit(failed ? 1 : 0);
#endif
}
