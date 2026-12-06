#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

#ifdef SCHEDULER_MLFQ
#define WORKERS 3
#define BUSY_TICKS 3
#define POLLS 100
#define SLEEPING_STATE 2
#define RUNNABLE_STATE 3
#define ZOMBIE_STATE 5
#define READY 0
#define START 1
#define DONE 2

struct event {
  int kind, phase, worker, pid;
  uint elapsed;
};

static struct pinfo procs[NPROC];
static int gates[WORKERS][2], events[2];
static int pids[WORKERS], created, passed, failed;

static int
check(int ok, const char *label)
{
  printf("  %s: %s\n", ok ? "PASS" : "FAIL", label);
  if (ok)
    passed++;
  else
    failed++;
  return ok;
}

static void
closefd(int *fd)
{
  if (*fd >= 0) {
    close(*fd);
    *fd = -1;
  }
}

static void
send_event(int kind, int phase, int worker, uint elapsed)
{
  struct event e = {kind, phase, worker, getpid(), elapsed};
  if (write(events[1], &e, sizeof(e)) != sizeof(e))
    exit(1);
}

static void
worker(int id)
{
  close(events[0]);
  for (int i = 0; i < WORKERS; i++) {
    close(gates[i][1]);
    if (i != id)
      close(gates[i][0]);
  }
  send_event(READY, -1, id, 0);
  for (int phase = 0; phase < 2; phase++) {
    char command;
    if (read(gates[id][0], &command, 1) != 1 || command != '0' + phase)
      exit(1);
    send_event(START, phase, id, 0);
    uint start = uptime(), elapsed = 0;
    volatile uint64 value = getpid();
    for (uint block = 0; block < 1000000 && elapsed < BUSY_TICKS; block++) {
      for (uint i = 0; i < 10000; i++)
        value += (value << 1) ^ i;
      elapsed = (uint)(uptime() - start);
    }
    if (elapsed < BUSY_TICKS)
      exit(1);
    send_event(DONE, phase, id, elapsed);
    // Next iteration blocks on the gate; wakeup must give us a new timestamp.
  }
  close(gates[id][0]);
  close(events[1]);
  exit(0);
}

// Only the gate read can sleep: small event writes cannot fill the pipe.
static int
allstate(int state)
{
  int n = getprocs(procs, NPROC), ready = 1;
  if (n <= 0 || n > NPROC)
    return -1;
  for (int j = 0; j < created; j++) {
    struct pinfo *p = 0;
    for (int i = 0; i < n; i++)
      if (procs[i].pid == pids[j])
        p = &procs[i];
    if (p == 0 || p->queue_level != MLFQ_Q3 ||
        (p->state == ZOMBIE_STATE && state != ZOMBIE_STATE))
      return -1;
    if (p->state != state)
      ready = 0;
  }
  return ready;
}

static int
awaitstate(int state)
{
  for (int i = 0; i < POLLS; i++) {
    int ready = allstate(state);
    if (ready != 0)
      return ready > 0;
    if (pause(1) < 0)
      break;
  }
  return 0;
}

static int
read_event(struct event *e)
{
  // Read only after every worker has blocked again or exited. Its events are
  // already queued, so a failed worker cannot strand us in a pipe read.
  for (int used = 0; used < sizeof(*e);) {
    int n = read(events[0], (char *)e + used, sizeof(*e) - used);
    if (n <= 0)
      return 0;
    used += n;
  }
  return 1;
}

static int
wave(int phase, int *order, int single)
{
  printf("  release order:");
  for (int i = 0; i < WORKERS; i++)
    printf(" %d", pids[order[i]]);
  printf("\n");
  // In single-core mode the Q3 parent cannot be timer-preempted here. These
  // one-byte writes do not block; do not print between them.
  for (int i = 0; i < WORKERS; i++) {
    char command = '0' + phase;
    if (write(gates[order[i]][1], &command, 1) != 1)
      return check(0, "gate release writes");
  }
  if (single && !check(allstate(RUNNABLE_STATE) == 1,
                       "entire Q3 cohort queued before parent releases CPU"))
    return 0;
  if (!check(awaitstate(phase == 0 ? SLEEPING_STATE : ZOMBIE_STATE),
             "workers completed bounded bursts and blocked/exited"))
    return 0;

  int started[WORKERS] = {0}, done[WORKERS] = {0};
  int active = 0, position = 0, protocol = 1, serial = 1, ordered = 1, ticks = 1;
  for (int i = 0; i < 2 * WORKERS; i++) {
    struct event e;
    if (!read_event(&e) || e.worker < 0 || e.worker >= WORKERS ||
        e.pid != pids[e.worker] || e.phase != phase ||
        (e.kind != START && e.kind != DONE))
      return check(0, "valid PID-tagged event stream");
    int id = e.worker;
    if (e.kind == START) {
      if (started[id])
        protocol = 0;
      if (active != 0)
        serial = 0;
      if (position >= WORKERS || id != order[position])
        ordered = 0;
      started[id] = 1;
      position++;
      active++;
    } else {
      if (!started[id] || done[id])
        protocol = 0;
      done[id] = 1;
      active--;
      if (e.elapsed < BUSY_TICKS)
        ticks = 0;
    }
    printf("  phase=%d pid=%d event=%s elapsed=%u\n", phase, e.pid,
           e.kind == START ? "START" : "DONE", e.elapsed);
  }
  for (int i = 0; i < WORKERS; i++)
    if (!started[i] || !done[i])
      protocol = 0;
  int ok = check(protocol && active == 0, "one START/DONE pair per worker");
  ok &= check(ticks, "every CPU burst spans at least three clock ticks");
  if (single) {
    ok &= check(ordered, "dispatch order follows this wave's enqueue order");
    ok &= check(serial, "no competing Q3 worker starts inside another burst");
  } else {
    printf("  INFO: multi-core mode permits overlapping bursts and completion order\n");
  }
  return ok;
}
#endif

int
main(int argc, char *argv[])
{
#ifndef SCHEDULER_MLFQ
  fprintf(2, "fcfstest: requires a SCHEDULER=MLFQ build\n");
  exit(1);
#else
  if (argc != 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "multi"))) {
    fprintf(2, "usage: fcfstest single (CPUS=1) | fcfstest multi (CPUS>1)\n");
    exit(1);
  }
  int single = strcmp(argv[1], "single") == 0;
  int order[2][WORKERS] = {{2, 0, 1}, {1, 2, 0}};
  events[0] = events[1] = -1;
  for (int i = 0; i < WORKERS; i++)
    gates[i][0] = gates[i][1] = -1;
  printf("fcfstest: %s; workers use Q3 defaults, no promotion hook\n", argv[1]);
  if (!check(pipe(events) == 0, "event pipe created"))
    goto cleanup;
  for (int i = 0; i < WORKERS; i++)
    if (!check(pipe(gates[i]) == 0, "worker gate created"))
      goto cleanup;
  for (int i = 0; i < WORKERS; i++) {
    int pid = fork();
    if (pid < 0)
      break;
    if (pid == 0)
      worker(i);
    pids[created++] = pid;
  }
  closefd(&events[1]);
  for (int i = 0; i < WORKERS; i++)
    closefd(&gates[i][0]);
  if (!check(created == WORKERS && awaitstate(SLEEPING_STATE),
             "three Queue 3 workers synchronized on gates"))
    goto cleanup;
  int seen[WORKERS] = {0}, ready = 1;
  for (int i = 0; i < WORKERS; i++) {
    struct event e;
    if (!read_event(&e) || e.kind != READY || e.worker < 0 ||
        e.worker >= WORKERS || e.pid != pids[e.worker] || seen[e.worker]) {
      ready = 0;
      break;
    }
    seen[e.worker] = 1;
    printf("  created worker=%d pid=%d\n", e.worker, e.pid);
  }
  if (!check(ready, "all workers acknowledged readiness"))
    goto cleanup;
  printf("\nA/B: enqueue ordering and non-preemptive CPU bursts\n");
  if (!wave(0, order[0], single))
    goto cleanup;
  printf("\nC: same workers reenter in a different order\n");
  if (!wave(1, order[1], single))
    goto cleanup;

cleanup:
  printf("\nD: cleanup\n");
  for (int i = 0; i < WORKERS; i++) {
    closefd(&gates[i][0]);
    closefd(&gates[i][1]);
  }
  closefd(&events[0]);
  closefd(&events[1]);
  if (failed)
    for (int i = 0; i < created; i++)
      kill(pids[i]);
  int clean = 1, statuses = 1;
  for (int i = 0; i < created; i++) {
    int status = -1, pid = wait(&status), known = 0;
    for (int j = 0; j < created; j++) {
      if (pids[j] == pid && pid > 0) {
        pids[j] = 0;
        known = 1;
      }
    }
    if (!known)
      clean = 0;
    if (status != 0)
      statuses = 0;
  }
  for (int i = 0; i < created; i++)
    if (pids[i] != 0)
      clean = 0;
  check(clean, "all created children reaped; all parent pipe descriptors closed");
  check(statuses, "all workers exited successfully");
  printf("\nTests passed: %d\nTests failed: %d\nOverall: %s\n", passed, failed,
         failed ? "FAIL" : "PASS");
  exit(failed ? 1 : 0);
#endif
}
