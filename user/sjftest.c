#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

#ifdef MLFQ_SJF_TEST
#include "kernel/sjfdiag.h"
#define WORKERS 3
#define POLLS 100
#define SLEEPING_STATE 2
#define RUNNABLE_STATE 3
#define ZOMBIE_STATE 5

struct trial {
  char *label;
  int burst[WORKERS], confidence[WORKERS];
  uint seed;
  int first, draws, random[2], ascending;
};

// Expected draws were calculated independently with integer arithmetic mod 2^32.
static struct trial trials[] = {
  {"B: shortest first", {10, 8, 12}, {100, 100, 100}, 1, 1, 1, {48, -1}, 1},
  {"C: accept P2", {10, 8, 12}, {80, 60, 90}, 1, 1, 1, {48, -1}, 0},
  {"C: reject P2, accept P1", {10, 8, 12}, {80, 60, 90}, 2, 0, 2, {73, 72}, 0},
  {"C: reject both, final P3", {10, 8, 12}, {80, 60, 90}, 6, 2, 2, {73, 92}, 0},
  {"D: equality at 60", {10, 8, 12}, {80, 60, 90}, 7133, 1, 1, {60, -1}, 0},
  {"D: confidence 0 accepts 0", {10, 8, 12}, {80, 0, 90}, 32937, 1, 1, {0, -1}, 0},
  {"D: confidence 100 accepts 99", {10, 8, 12}, {80, 100, 90}, 48420, 1, 1, {99, -1}, 0},
  {"D: equal bursts use PID", {8, 8, 12}, {100, 100, 100}, 1, -1, 1, {48, -1}, 1},
};

static struct pinfo procs[NPROC];
static int gates[WORKERS][2], events[2], pids[WORKERS];
static int created, passed, failed;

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

static struct pinfo *
findpid(int pid)
{
  int n = getprocs(procs, NPROC);
  if (n <= 0 || n > NPROC)
    return 0;
  for (int i = 0; i < n; i++)
    if (procs[i].pid == pid)
      return &procs[i];
  return 0;
}

static int
parameters(void)
{
  printf("\nA/F: defaults and invalid requests\n");
  struct pinfo *p = findpid(getpid());
  if (!check(p && p->queue_level == MLFQ_Q3 && p->burst_time == 2 &&
             p->confidence == 50, "ordinary parent keeps Queue 3 / burst 2 / confidence 50"))
    return 0;
  struct pinfo before = *p;
  uint64 bursts[] = {0, (uint64)-1, 1, 1, 0x80000000ULL};
  int confidences[] = {50, 50, -1, 101, 50};
  int ok = 1;
  for (int i = 0; i < sizeof(bursts) / sizeof(bursts[0]); i++) {
    int result = sjfdiag(SJF_CONFIG, bursts[i], confidences[i]);
    p = findpid(getpid());
    ok &= result == -1 && p && p->queue_level == before.queue_level &&
          p->burst_time == before.burst_time && p->confidence == before.confidence;
  }
  return check(ok, "invalid burst/confidence rejected without partial metadata changes");
}

static int
lcg(void)
{
  printf("\nE: actual kernel LCG sequence\n");
  static int expected[] = {48, 67, 38, 65, 32, 47, 86, 21,
                           8, 35, 62, 1, 80, 95, 86, 29};
  int values = 1, range = 1;
  for (int repeat = 0; repeat < 2; repeat++) {
    if (sjfdiag(SJF_SEED, 1, 0) != 0)
      return check(0, "seed accepted");
    for (int i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
      int value = sjfdiag(SJF_RANDOM, 0, 0);
      range &= value >= 0 && value <= 99;
      values &= value == expected[i];
    }
  }
  int ok = check(range, "all 32 generated values are in 0..99");
  ok &= check(values, "seed 1 reproduces the independent 16-value vector twice");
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
message(int id)
{
  int data[2] = {id, getpid()};
  if (write(events[1], data, sizeof(data)) != sizeof(data))
    exit(1);
}

static void
worker(int id, struct trial *t)
{
  close(events[0]);
  for (int i = 0; i < WORKERS; i++) {
    close(gates[i][1]);
    if (i != id)
      close(gates[i][0]);
  }
  struct pinfo *p = findpid(getpid());
  if (!p || p->queue_level != MLFQ_Q3 || p->burst_time != 2 || p->confidence != 50)
    exit(1);
  if (sjfdiag(SJF_CONFIG, t->burst[id], t->confidence[id]) != 0)
    exit(1);
  message(id); // readiness, then the only blocking operation before release
  char byte;
  if (read(gates[id][0], &byte, 1) != 1)
    exit(1);
  message(id); // evidence that the actual dispatched process reached user space
  close(gates[id][0]);
  close(events[1]);
  exit(0);
}

static int
allstate(struct trial *t, int state)
{
  int n = getprocs(procs, NPROC), ready = 1;
  if (n <= 0 || n > NPROC)
    return -1;
  for (int j = 0; j < created; j++) {
    struct pinfo *p = 0;
    for (int i = 0; i < n; i++)
      if (procs[i].pid == pids[j])
        p = &procs[i];
    if (!p || (state != ZOMBIE_STATE && p->state == ZOMBIE_STATE))
      return -1;
    if (p->state != state || p->queue_level != MLFQ_Q2 ||
        p->burst_time != t->burst[j] || p->confidence != t->confidence[j])
      ready = 0;
  }
  return ready;
}

static int
awaitstate(struct trial *t, int state)
{
  for (int i = 0; i < POLLS; i++) {
    int ready = allstate(t, state);
    if (ready != 0)
      return ready > 0;
    if (pause(1) < 0)
      break;
  }
  return 0;
}

static int
messages(void)
{
  int seen[WORKERS] = {0};
  // Only called after all writers have blocked on gates or exited. At most
  // six 8-byte messages exist, so writes cannot fill the local 512-byte pipe.
  for (int i = 0; i < WORKERS; i++) {
    int data[2];
    for (int used = 0; used < sizeof(data);) {
      int n = read(events[0], (char *)data + used, sizeof(data) - used);
      if (n <= 0)
        return 0;
      used += n;
    }
    int id = data[0];
    if (id < 0 || id >= WORKERS || pids[id] != data[1] || seen[id])
      return 0;
    seen[id] = 1;
  }
  return 1;
}

static int
result(int field, int index)
{
  return sjfdiag(SJF_READ, field, index);
}

static void
experiment(struct trial *t, int single)
{
  printf("\n%s (seed=%u)\n", t->label, t->seed);
  created = 0;
  events[0] = events[1] = -1;
  for (int i = 0; i < WORKERS; i++)
    gates[i][0] = gates[i][1] = -1;
  int ok = 0;
  if (pipe(events) < 0)
    goto cleanup;
  for (int i = 0; i < WORKERS; i++)
    if (pipe(gates[i]) < 0)
      goto cleanup;
  for (int i = 0; i < WORKERS; i++) {
    int pid = fork();
    if (pid < 0)
      goto cleanup;
    if (pid == 0)
      worker(i, t);
    pids[created++] = pid;
  }
  closefd(&events[1]);
  for (int i = 0; i < WORKERS; i++)
    closefd(&gates[i][0]);
  if (!awaitstate(t, SLEEPING_STATE) || !messages())
    goto cleanup;
  printf("  P1=%d P2=%d P3=%d; all configured and gated\n", pids[0], pids[1], pids[2]);
  // Parent remains non-preemptive Q3. No console I/O between seeding and
  // releasing the entire cohort; all Q2 workers are asleep when seed is set.
  if (sjfdiag(SJF_SEED, t->seed, 0) != 0)
    goto cleanup;
  for (int i = WORKERS - 1; i >= 0; i--) {
    char byte = 'x';
    if (write(gates[i][1], &byte, 1) != 1)
      goto cleanup;
  }
  if (single && allstate(t, RUNNABLE_STATE) != 1)
    goto cleanup;
  if (!awaitstate(t, ZOMBIE_STATE) || !messages())
    goto cleanup;

  int selected = result(SJF_SELECTED, 0), count = result(SJF_COUNT, 0);
  int selected_worker = -1;
  for (int i = 0; i < WORKERS; i++)
    if (pids[i] == selected)
      selected_worker = i;
  printf("  first kernel decision: candidates=%d selected PID=%d\n", count, selected);
  ok = count > 0 && count <= WORKERS && selected_worker >= 0;
  if (single) {
    int order[WORKERS] = {1, 0, 2};
    if (t->burst[0] == t->burst[1]) {
      order[0] = pids[0] < pids[1] ? 0 : 1;
      order[1] = 1 - order[0];
    }
    int first = t->first < 0 ? order[0] : t->first;
    ok &= count == WORKERS && selected == pids[first] &&
          result(SJF_DRAWS, 0) == t->draws;
    for (int i = 0; i < WORKERS; i++)
      ok &= result(SJF_PID, i) == pids[order[i]];
    for (int i = 0; i < 2; i++)
      ok &= result(SJF_DRAW, i) == t->random[i];
    ok &= result(SJF_DRAW, WORKERS - 1) == -1;
    if (t->ascending) {
      int history = result(SJF_DISPATCHES, 0), seen[WORKERS] = {0}, unique = 0;
      ok &= history >= WORKERS && history <= NPROC;
      for (int i = 0; i < history && i < NPROC; i++) {
        int pid = result(SJF_DISPATCH_PID, i), id = -1;
        for (int j = 0; j < WORKERS; j++)
          if (pids[j] == pid)
            id = j;
        if (id < 0) {
          ok = 0;
        } else if (!seen[id]) {
          ok &= unique < WORKERS && id == order[unique];
          seen[id] = 1;
          unique++;
        }
      }
      ok &= unique == WORKERS;
    }
  } else {
    printf("  INFO: concurrent dispatch/completion; strict branch checks require CPUS=1\n");
  }

cleanup:
  for (int i = 0; i < WORKERS; i++) {
    closefd(&gates[i][0]);
    closefd(&gates[i][1]);
  }
  closefd(&events[0]);
  closefd(&events[1]);
  if (!ok)
    for (int i = 0; i < created; i++)
      kill(pids[i]);
  int clean = 1;
  for (int i = 0; i < created; i++) {
    int status = -1, pid = wait(&status), known = 0;
    for (int j = 0; j < created; j++) {
      if (pid > 0 && pids[j] == pid) {
        pids[j] = 0;
        known = 1;
      }
    }
    if (!known || status != 0)
      clean = 0;
  }
  for (int i = 0; i < created; i++)
    if (pids[i] != 0)
      clean = 0;
  check(ok, single ? "actual kernel order/draws/selection match expectations" :
                    "actual concurrent Q2 selection observed");
  check(clean && created == WORKERS, "all workers completed; children reaped and pipes closed");
}
#endif

int
main(int argc, char *argv[])
{
#ifndef MLFQ_SJF_TEST
  fprintf(2, "sjftest: rebuild SCHEDULER=MLFQ MLFQ_SJF_TEST=1\n");
  exit(1);
#else
  if (argc != 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "multi"))) {
    fprintf(2, "usage: sjftest single (CPUS=1) | sjftest multi (CPUS>1)\n");
    exit(1);
  }
  printf("sjftest: %s; run alone so no other Q2 experiment consumes the LCG\n", argv[1]);
  if (parameters() && lcg())
    for (int i = 0; i < sizeof(trials) / sizeof(trials[0]); i++)
      experiment(&trials[i], strcmp(argv[1], "single") == 0);
  printf("\nTests passed: %d\nTests failed: %d\nOverall: %s\n", passed, failed,
         failed ? "FAIL" : "PASS");
  exit(failed ? 1 : 0);
#endif
}
