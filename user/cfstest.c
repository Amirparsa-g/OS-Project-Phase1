#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"
#ifdef CFS_TEST
#include "kernel/cfsinfo.h"
#endif

#define MAXWORKERS 4
#define DURATION 300U
#define SLEEPING_STATE 2
#define ZOMBIE_STATE 5
struct result { int id, pid, nice, weight; uint elapsed; uint64 ops; };
static struct pinfo procs[NPROC];
static int gate[2], config[2], results[2], pids[MAXWORKERS];
static int workers, created, passed, failed;
static struct result measured[MAXWORKERS];
#ifdef CFS_TEST
static struct cfs_info before[MAXWORKERS], after[MAXWORKERS];
#endif

static int
check(int ok, const char *label)
{
  printf("%s: %s\n", ok ? "PASS" : "FAIL", label);
  if (ok) passed++; else failed++;
  return ok;
}

static void
closefd(int *fd)
{
  if (*fd >= 0) { close(*fd); *fd = -1; }
}

static int
readall(int fd, void *buf, int len)
{
  int used = 0;
  while (used < len) {
    int n = read(fd, (char *)buf + used, len - used);
    if (n <= 0) return 0;
    used += n;
  }
  return 1;
}

static void
burn(uint ticks)
{
  uint start = uptime();
  volatile uint64 value = 1;
  for (uint64 block = 0; block < 100000000ULL; block++) {
    for (uint i = 0; i < 10000; i++) value = (value << 1) ^ (value + i);
    if ((uint)(uptime() - start) >= ticks) return;
  }
}

static int
parameters(void)
{
  int self = getpid(), ok = 1;
#ifdef CFS_TEST
  struct cfs_info first, current;
  if (!check(cfsinfo(self, &first) == 0 && first.nice == 0 && first.weight == 1024,
             "default nice 0 / weight 1024")) return 0;
  burn(3);
  if (cfsinfo(self, &first) < 0) return check(0, "read initial metadata");
#endif
  for (int nice = -20; nice <= 19; nice++) {
    ok &= setnice(self, nice) == 0;
#ifdef CFS_TEST
    if (cfsinfo(self, &current) < 0) { ok = 0; break; }
    ok &= current.nice == nice && current.weight > 0 && current.vruntime >= first.vruntime;
    if (nice == -20) ok &= current.weight == 88761;
    if (nice == -5) ok &= current.weight == 3121;
    if (nice == 0) ok &= current.weight == 1024;
    if (nice == 5) ok &= current.weight == 335;
    if (nice == 10) ok &= current.weight == 110;
    if (nice == 19) ok &= current.weight == 15;
    first = current;
#endif
  }
  ok &= setnice(self, 0) == 0;
#ifdef CFS_TEST
  check(ok, "all nice values -20..19 accepted; vruntime preserved");
#else
  check(ok, "all nice values -20..19 accepted");
#endif
  int invalid = setnice(0, 0) == -1 && setnice(-1, 0) == -1 &&
                setnice(0x7fffffff, 0) == -1 && setnice(self, -21) == -1 &&
                setnice(self, 20) == -1;
#ifdef CFS_TEST
  invalid &= cfsinfo(self, &current) == 0 && current.nice == 0 && current.weight == 1024;
#endif
  check(invalid, "invalid PID/nice rejected without partial metadata changes");
  return ok && invalid;
}

static void
worker(int id)
{
  close(gate[1]); close(config[1]); close(results[0]);
  struct result r = {id, getpid(), id & 1 ? 5 : 0, id & 1 ? 335 : 1024, 0, 0};
  if (setnice(r.pid, r.nice) < 0) exit(1);
  uint window[2];
  if (!readall(config[0], window, sizeof(window))) exit(1);
  close(config[0]);
  char byte;
  if (read(gate[0], &byte, 1) != 0) exit(1);
  close(gate[0]);
  volatile uint64 value = r.pid;
  uint now = uptime();
  // A common future start and end; preparation and waiting are not measured.
  for (uint64 block = 0; block < 100000000ULL && (int)(now - window[0]) < 0; block++) {
    for (uint j = 0; j < 10000; j++) value = (value << 1) ^ (value + j);
    now = uptime();
  }
  if ((int)(now - window[0]) < 0 || (int)(now - window[1]) >= 0) exit(1);
  uint start = now;
  for (uint64 block = 0; block < 100000000ULL && (int)(now - window[1]) < 0; block++) {
    for (uint j = 0; j < 10000; j++) value = (value << 1) ^ (value + j);
    r.ops += 10000;
    now = uptime();
  }
  if ((int)(now - window[1]) < 0) exit(1);
  r.elapsed = now - start;
  if (write(results[1], &r, sizeof(r)) != sizeof(r)) exit(1);
  close(results[1]);
  exit(0);
}

static int
allstate(int state)
{
  int n = getprocs(procs, NPROC), ready = 1;
  if (n <= 0 || n > NPROC) return -1;
  for (int j = 0; j < created; j++) {
    struct pinfo *p = 0;
    for (int i = 0; i < n; i++) if (procs[i].pid == pids[j]) p = &procs[i];
    if (!p || (p->state == ZOMBIE_STATE && state != ZOMBIE_STATE)) return -1;
    if (p->state != state) ready = 0;
  }
  return ready;
}

static int
awaitstate(int state, uint limit)
{
  for (uint i = 0; i < limit; i++) {
    int ready = allstate(state);
    if (ready) return ready > 0;
    if (pause(1) < 0) return 0;
  }
  return 0;
}

static int
experiment(int multi)
{
  int ok = 0, clean = 1;
  gate[0] = gate[1] = config[0] = config[1] = results[0] = results[1] = -1;
  workers = multi ? MAXWORKERS : 2;
  if (pipe(gate) < 0 || pipe(config) < 0 || pipe(results) < 0) goto cleanup;
  uint window[2];
  for (int i = 0; i < workers; i++) {
    int pid = fork();
    if (pid < 0) goto cleanup;
    if (pid == 0) worker(i);
    pids[created++] = pid;
  }
  closefd(&gate[0]); closefd(&config[0]); closefd(&results[1]);
  // All windows fit in the pipe. Each child reads exactly one then sleeps on
  // the gate. These writes and close wake any config sleepers before polling.
  window[0] = (uint)uptime() + 30;
  window[1] = window[0] + DURATION;
  for (int i = 0; i < workers; i++)
    if (write(config[1], window, sizeof(window)) != sizeof(window)) goto cleanup;
  closefd(&config[1]);
  if (!awaitstate(SLEEPING_STATE, 20)) goto cleanup;
#ifdef CFS_TEST
  for (int i = 0; i < created; i++)
    if (cfsinfo(pids[i], &before[i]) < 0) goto cleanup;
#endif
  // Let the sole runnable controller advance the floor beyond old child CPU
  // service. Closing one shared gate wakes the cohort at a common floor.
  burn(10);
  if ((int)((uint)uptime() - window[0]) >= 0) goto cleanup;
#ifdef CFS_TEST
  int sleep_ok = 1;
  for (int i = 0; i < created; i++) {
    if (cfsinfo(pids[i], &after[i]) < 0) goto cleanup;
    sleep_ok &= after[i].state == SLEEPING_STATE &&
                after[i].runtime == before[i].runtime &&
                after[i].vruntime == before[i].vruntime;
    before[i] = after[i];
  }
  check(sleep_ok, "sleeping children accrue no execution ticks or vruntime");
#endif
  closefd(&gate[1]);
  if (!awaitstate(ZOMBIE_STATE, DURATION + 100)) goto cleanup;
  uint mask = 0;
  for (int i = 0; i < workers; i++) {
    struct result r;
    if (!readall(results[0], &r, sizeof(r)) || r.id < 0 || r.id >= workers ||
        pids[r.id] != r.pid || (mask & (1U << r.id)) ||
        r.nice != (r.id & 1 ? 5 : 0) || r.weight != (r.id & 1 ? 335 : 1024) ||
        r.ops == 0 || r.elapsed == 0 || r.elapsed > DURATION + 30) goto cleanup;
    mask |= 1U << r.id; measured[r.id] = r;
    printf("PID=%d nice=%d weight=%d operations=%lu duration=%u ticks\n",
           r.pid, r.nice, r.weight, r.ops, r.elapsed);
  }
#ifdef CFS_TEST
  for (int i = 0; i < created; i++)
    if (cfsinfo(pids[i], &after[i]) < 0) goto cleanup;
#ifdef SCHEDULER_CFS
  int invariant = 1, wake = 1;
  for (int i = 0; i < created; i++) {
    struct cfs_info *s = &after[i];
    invariant &= s->runtime > 0 && s->dispatches > 0 && s->expirations > 0 &&
                 s->bad_expirations == 0 && s->selection_errors == 0 &&
                 s->slice_errors == 0 && s->vruntime >= before[i].vruntime &&
                 s->slice >= CFS_MIN_GRAN && s->slice <= CFS_PERIOD;
    uint64 floor = s->admit_old > s->admit_floor ? s->admit_old : s->admit_floor;
    wake &= s->admissions > before[i].admissions && s->admit_result == floor &&
            s->admit_floor > before[i].vruntime;
  }
  check(invariant, "real minimum-vruntime/PID selection and exact slice expirations");
  check(after[0].ties > before[0].ties, "actual equal-vruntime dispatches checked for PID ties");
  check(wake, "sleep does not accrue runtime; stale wakeup vruntime clamps to current floor");
#endif
#endif
  if (!multi) {
    uint64 ratio = measured[0].ops * 100 / measured[1].ops;
    printf("Observed operations ratio=%lu.%s%lu; expected weight ratio=3.06 (1024/335)\n",
           ratio / 100, ratio % 100 < 10 ? "0" : "", ratio % 100);
#ifdef SCHEDULER_CFS
    check(ratio >= 200 && ratio <= 430, "empirical CFS share ratio within 2.00..4.30");
#elif defined(SCHEDULER_RR)
    printf("RR expected CPU-share ratio=1.00; nice is metadata only\n");
    check(ratio >= 70 && ratio <= 140, "empirical RR share ratio within 0.70..1.40");
#endif
  } else {
    printf("INFO: four workers; run with CPUS=3. Overlap is valid; no single-core ratio assertion.\n");
  }
  ok = 1;
cleanup:
  closefd(&gate[0]); closefd(&gate[1]); closefd(&config[0]); closefd(&config[1]);
  closefd(&results[0]); closefd(&results[1]);
  if (!ok) for (int i = 0; i < created; i++) kill(pids[i]);
  for (int i = 0; i < created; i++) {
    int status = -1, pid = wait(&status), found = -1;
    for (int j = 0; j < created; j++) if (pids[j] == pid && pid > 0) found = j;
    if (found < 0) clean = 0;
    else { pids[found] = 0; if (status != 0) clean = 0; }
  }
  for (int i = 0; i < created; i++) if (pids[i]) clean = 0;
  check(ok, "synchronized finite CPU workload completed");
  check(clean && created == workers, "all children reaped and parent descriptors closed");
  return ok;
}

int
main(int argc, char *argv[])
{
#if !defined(SCHEDULER_CFS) && !defined(SCHEDULER_RR)
  fprintf(2, "cfstest: comparison requires SCHEDULER=CFS or RR\n");
  exit(1);
#endif
  if (argc != 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "multi"))) {
    fprintf(2, "usage: cfstest single (CPUS=1) | cfstest multi (CPUS=3)\n");
    exit(1);
  }
#ifndef CFS_TEST
  printf("INFO: rebuild with CFS_TEST=1 for read-only metadata/invariant checks\n");
#endif
  if (parameters()) experiment(strcmp(argv[1], "multi") == 0);
  printf("Tests passed: %d\nTests failed: %d\nOverall: %s\n", passed, failed, failed ? "FAIL" : "PASS");
  exit(failed ? 1 : 0);
}
