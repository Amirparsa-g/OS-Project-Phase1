#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

#ifdef MLFQ_AGING_TEST
#include "kernel/mlfqdiag.h"
#define MAXJOBS 5
#define SLEEPING_STATE 2
#define RUNNABLE_STATE 3
#define ZOMBIE_STATE 5

struct job { int queue; uint work; };
static struct job jobs[MAXJOBS];
static int gates[MAXJOBS][2], events[2], pids[MAXJOBS], stopped[MAXJOBS];
static int count, created, passed, failed, cpus, cursor;
static struct pinfo procs[NPROC];
static struct mlfq_info info[MAXJOBS];
static struct mlfq_event logbuf[MLFQ_LOG_BATCH];
static uint64 owed[MAXJOBS];
static uint seen, expired, coverage;
static int log_ok;

static int
check(int ok, const char *label)
{
  printf("  %s: %s\n", ok ? "PASS" : "FAIL", label);
  if (ok) passed++; else failed++;
  return ok;
}

static int
snapshot(void)
{
  for (int i = 0; i < created; i++)
    if (mlfqdiag(MLFQ_INFO, (uint64)&info[i], pids[i]) < 0)
      return 0;
  return 1;
}

static void
closefd(int *fd)
{
  if (*fd >= 0) { close(*fd); *fd = -1; }
}

static void
message(int id)
{
  int data[2] = {id, getpid()};
  if (write(events[1], data, sizeof(data)) != sizeof(data)) exit(1);
}

static void
worker(int id)
{
  close(events[0]);
  for (int j = 0; j < count; j++) {
    close(gates[j][1]);
    if (j != id) close(gates[j][0]);
  }
  if (mlfqdiag(MLFQ_CONFIG, jobs[id].queue, id + 1) < 0) exit(1);
  if (count == MAXJOBS && id == 3 && mlfqdiag(MLFQ_PARAMS, 7, 61) < 0) exit(1);
  message(id);
  char byte;
  int n = read(gates[id][0], &byte, 1);
  if (n == 0) exit(0); // sleeping accounting worker is released only at cleanup
  if (n != 1) exit(1);
  uint start = uptime(), elapsed = 0;
  volatile uint64 value = getpid();
  // Finite instruction cap as well as a global-tick deadline. No I/O/blocking
  // inside the workload, so READY/RUNNING workers genuinely compete for CPUs.
  for (uint64 block = 0; block < 500000000ULL && elapsed < jobs[id].work; block++) {
    for (uint j = 0; j < 10000; j++) value += (value << 1) ^ j;
    elapsed = (uint)(uptime() - start);
  }
  if (elapsed < jobs[id].work) exit(1);
  message(id);
  if (read(gates[id][0], &byte, 1) != 0) exit(1);
  close(gates[id][0]);
  close(events[1]);
  exit(0);
}

static int
messages(int expected)
{
  uint mask = 0;
  // Every expected writer has already blocked or exited before these reads.
  for (int i = 0; i < expected; i++) {
    int data[2];
    for (int used = 0; used < sizeof(data);) {
      int n = read(events[0], (char *)data + used, sizeof(data) - used);
      if (n <= 0) return 0;
      used += n;
    }
    int id = data[0];
    if (id < 0 || id >= created || pids[id] != data[1] || (mask & (1U << id))) return 0;
    mask |= 1U << id;
  }
  return 1;
}

static int
all_sleeping(void)
{
  if (!snapshot()) return -1;
  int ready = 1;
  for (int i = 0; i < created; i++) {
    if (info[i].state == ZOMBIE_STATE) return -1;
    if (info[i].state != SLEEPING_STATE || info[i].tag != i + 1) ready = 0;
  }
  return ready;
}

static int
prepare(int n)
{
  count = n; created = 0;
  events[0] = events[1] = -1;
  for (int i = 0; i < MAXJOBS; i++) {
    gates[i][0] = gates[i][1] = -1;
    pids[i] = stopped[i] = 0;
  }
  if (pipe(events) < 0) return 0;
  for (int i = 0; i < count; i++) if (pipe(gates[i]) < 0) return 0;
  for (int i = 0; i < count; i++) {
    int pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) worker(i);
    pids[created++] = pid;
  }
  closefd(&events[1]);
  for (int i = 0; i < count; i++) closefd(&gates[i][0]);
  for (int poll = 0; poll < 100; poll++) {
    int ready = all_sleeping();
    if (ready < 0) return 0;
    if (ready) {
      if (!messages(count)) return 0;
      cursor = mlfqdiag(MLFQ_CLEAR, 0, 0);
      seen = expired = coverage = 0; log_ok = 1;
      memset(owed, 0, sizeof(owed));
      return cursor >= 0;
    }
    if (pause(1) < 0) return 0;
  }
  return 0;
}

static int
release_job(int id)
{
  char byte = 'x';
  return write(gates[id][1], &byte, 1) == 1;
}

static void
drain(int fairness)
{
  for (int batch = 0; batch < 8; batch++) {
    int n = mlfqdiag(MLFQ_LOG, (uint64)logbuf, cursor);
    if (n < 0 || n > MLFQ_LOG_BATCH) { log_ok = 0; return; }
    if (n == 0) return;
    for (int i = 0; i < n; i++) {
      struct mlfq_event *e = &logbuf[i];
      if (e->id > 0x7fffffffU) { log_ok = 0; return; }
      cursor = e->id;
      int id = e->tag - 1;
      // Late end records from a reaped earlier case are not this cohort.
      if (id < 0 || id >= count || pids[id] != e->pid) continue;
      if (e->type == MLFQ_DISPATCH) {
        int highest = e->ready_queues & 1 ? 1 : e->ready_queues & 2 ? 2 : 3;
        if (!e->ready_queues || e->queue != highest) log_ok = 0;
        seen |= 1U << id;
        if (e->queue == 1 && e->ready_queues == 7) coverage |= 1;
        if (e->queue == 2 && e->ready_queues == 6) coverage |= 2;
        if (e->queue == 3 && e->ready_queues == 4) coverage |= 4;
        if (fairness && e->queue == MLFQ_Q1) {
          uint64 bit = 1ULL << id;
          for (int j = 0; j < count; j++) owed[j] &= ~bit;
          if (!(e->eligible & bit) || (owed[id] & e->eligible)) log_ok = 0;
          owed[id] = e->eligible & ((1ULL << count) - 1) & ~bit;
        }
      } else if (e->type == MLFQ_EXPIRE) {
        if (e->ticks != RR_QUANTUM) log_ok = 0;
        expired |= 1U << id;
      }
    }
  }
}

static int
wait_done(uint limit, int fairness)
{
  for (uint poll = 0; poll < limit; poll++) {
    int ready = all_sleeping();
    drain(fairness);
    if (ready < 0 || !log_ok) return 0;
    if (ready) {
      if (!messages(count)) return 0;
      if (pause(2) < 0) return 0;
      drain(fairness);
      return log_ok && snapshot();
    }
    if (pause(1) < 0) return 0;
  }
  return 0;
}

static void
cleanup(int abort)
{
  for (int i = 0; i < MAXJOBS; i++) {
    closefd(&gates[i][0]); closefd(&gates[i][1]);
  }
  closefd(&events[0]); closefd(&events[1]);
  if (abort) for (int i = 0; i < created; i++) {
    stopped[i] = 1; kill(pids[i]);
  }
  int ok = 1;
  for (int i = 0; i < created; i++) {
    int status = -1, pid = wait(&status), found = -1;
    for (int j = 0; j < created; j++) if (pids[j] == pid && pid > 0) found = j;
    if (found < 0) ok = 0;
    else {
      if (status != 0 && !(stopped[found] && status == -1)) ok = 0;
      pids[found] = 0;
    }
  }
  for (int i = 0; i < created; i++) if (pids[i]) ok = 0;
  check(ok, "children reaped; descriptors closed (intentional stops distinguished)");
}

static int
initialization(void)
{
  printf("\nA: initialization\n");
  int n = getprocs(procs, NPROC), init = 0, shell = 0, self = 0, parent = 0;
  if (n <= 0 || n > NPROC) return check(0, "enumeration");
  for (int i = 0; i < n; i++) if (procs[i].pid == getpid()) parent = procs[i].ppid;
  for (int i = 0; i < n; i++) {
    struct pinfo *p = &procs[i];
    if (!strcmp(p->name, "init") && p->ppid == 0 && p->queue_level == 1) init = 1;
    if (p->pid == parent && !strcmp(p->name, "sh") && p->queue_level == 1) shell = 1;
    if (p->pid == getpid() && p->queue_level == 3 && p->burst_time == 2 && p->confidence == 50) self = 1;
  }
  int ok = check(init && shell, "init and actual parent shell start in Queue 1");
  ok &= check(self, "ordinary caller starts in Queue 3 with burst 2 / confidence 50");
  return ok;
}

static void
priority(void)
{
  printf("\nB: strict priority at real dispatch boundaries\n");
  for (int i = 0; i < 3; i++) jobs[i] = (struct job){i + 1, RR_QUANTUM + 1};
  int ok = prepare(3);
  if (ok) for (int i = 2; i >= 0; i--) if (!release_job(i)) ok = 0;
  if (ok) ok = wait_done(200, 0);
  check(ok && seen == 7 && log_ok, "each dispatch uses highest actually eligible queue");
  if (cpus == 1) check(ok && coverage == 7, "Q1 over Q2/Q3, Q2 over Q3, and Q3 fallback observed");
  else printf("  INFO: concurrent arrivals/completion; availability checked per kernel decision\n");
  cleanup(!ok);
}

static void
fairness(void)
{
  printf("\nC/F: four Q1 workers, FIFO fairness and fresh quanta\n");
  uint duration = RR_QUANTUM * 5 * 4;
  for (int i = 0; i < 4; i++) jobs[i] = (struct job){1, duration};
  int ok = prepare(4);
  if (ok) for (int i = 0; i < 4; i++) if (!release_job(i)) ok = 0;
  if (ok) ok = wait_done(duration + 200, 1);
  check(ok && seen == 15 && log_ok, "already-waiting Q1 peers receive turns before a repeat");
  int counters = ok && expired == 15;
  for (int i = 0; i < created && ok; i++) {
    struct mlfq_stats *s = &info[i].stats;
    counters &= s->expirations > 0 && s->bad_expirations == 0 && s->running_ticks > 0 &&
                s->running_wait_max == 0 && s->sleeping_wait_max == 0 &&
                s->dispatch_wait_after == 0 && info[i].waiting == 0 &&
                info[i].queue == 1 && s->promotions == 0;
  }
  check(counters, "full turns use RR_QUANTUM; dispatch resets wait; RUNNING time does not age");
  cleanup(!ok);
}

static void
aging(void)
{
  printf("\nD/E/F/G: real %d-tick aging twice (about %d seconds plus setup)\n",
         AGING_THRESHOLD, 2 * AGING_THRESHOLD / 10);
  for (int i = 0; i < 3; i++) jobs[i] = (struct job){1, 2 * AGING_THRESHOLD + 200};
  jobs[3] = (struct job){3, RR_QUANTUM + 1};
  jobs[4] = (struct job){3, 0}; // never released until cleanup: SLEEPING control
  int ok = prepare(5), observed = 0;
  if (ok) for (int i = 0; i < 4; i++) if (!release_job(i)) ok = 0;
  if (ok) ok = snapshot() && info[3].state == RUNNABLE_STATE && info[3].stats.promotions == 0;
  uint start = info[3].wait_begin;
  uint64 entry = info[3].entry;
  int boundaries = ok, finished = 0;
  for (uint poll = 0; ok && poll < 2 * AGING_THRESHOLD + 300; poll++) {
    if (!snapshot()) { ok = 0; break; }
    struct mlfq_info *t = &info[3];
    uint promotions = t->stats.promotions;
    if (t->state == ZOMBIE_STATE || promotions > 2) { ok = 0; break; }
    if (promotions < 2) {
      uint base = promotions ? t->stats.promotion[0].tick : start;
      boundaries &= t->state == RUNNABLE_STATE && t->queue == 3 - promotions &&
                    t->waiting == (uint)(t->tick - base) && t->waiting < AGING_THRESHOLD;
    }
    if (promotions > (uint)observed) {
      observed = promotions;
      printf("  target PID=%d promotions=%u global tick=%u queue=%d\n",
             t->pid, promotions, t->tick, t->queue);
    }
    if (promotions == 2 && t->state == SLEEPING_STATE) { finished = 1; break; }
    if (pause(1) < 0) { ok = 0; break; }
  }
  ok &= finished;
  struct mlfq_info *t = &info[3];
  struct mlfq_promotion *a = &t->stats.promotion[0], *b = &t->stats.promotion[1];
  check(ok && boundaries && a->previous == 3 && a->queue == 2 && a->start == start &&
        a->waited == AGING_THRESHOLD && (uint)(a->tick - start) == AGING_THRESHOLD &&
        a->reset == 0 && a->quantum == 0, "Q3 -> Q2 exactly at threshold, never early; counters reset");
  check(ok && b->previous == 2 && b->queue == 1 && b->start == a->tick &&
        b->waited == AGING_THRESHOLD && (uint)(b->tick - a->tick) == AGING_THRESHOLD &&
        b->reset == 0 && b->quantum == 0, "Q2 -> Q1 requires another full waiting interval");
  check(ok && a->old_entry == entry && a->entry > entry && b->old_entry == a->entry &&
        b->entry > a->entry && a->order != b->order && t->burst == 7 && t->confidence == 61 &&
        t->stats.dispatches[2] == 0 && t->stats.dispatches[1] == 0 && t->stats.dispatches[0] > 0,
        "genuine undispatched waiting; promotion refreshes entry and preserves estimates");
  check(ok && t->queue == 1 && t->stats.promotions == 2 && t->waiting == 0 &&
        t->stats.dispatch_wait_after == 0 && t->stats.running_wait_max == 0,
        "dispatch resets wait and no promotion above Q1");
  check(ok && info[4].state == SLEEPING_STATE && info[4].queue == 3 && info[4].waiting == 0 &&
        info[4].stats.promotions == 0 && info[4].stats.sleeping_ticks >= AGING_THRESHOLD &&
        info[4].stats.sleeping_wait_max == 0, "SLEEPING time never contributes to aging");
  check(ok && boundaries, "waiting follows global ticks, independent of CPU count");
  // Stop the finite saturating load after observations; target/sleeper exit via EOF.
  for (int i = 0; i < 3 && i < created; i++) { stopped[i] = 1; kill(pids[i]); }
  cleanup(!ok);
}
#endif

int
main(void)
{
#ifndef MLFQ_AGING_TEST
  fprintf(2, "mlfqtest: rebuild SCHEDULER=MLFQ MLFQ_AGING_TEST=1\n");
  exit(1);
#else
  cpus = mlfqdiag(MLFQ_CPUS, 0, 0);
  printf("mlfqtest: CPUs=%d quantum=%d threshold=%d; no synthetic waiting counters\n",
         cpus, RR_QUANTUM, AGING_THRESHOLD);
  if (!check(cpus == 1 || cpus == 3, "supported CPUS=1 / CPUS=3 experiment") || !initialization()) goto summary;
  if (!check(mlfqdiag(MLFQ_CONFIG, 1, 0) == 0, "controller enters Q1 to avoid starvation")) goto summary;
  priority();
  fairness();
  aging();
summary:
  printf("\nTests passed: %d\nTests failed: %d\nOverall: %s\n", passed, failed, failed ? "FAIL" : "PASS");
  exit(failed ? 1 : 0);
#endif
}
