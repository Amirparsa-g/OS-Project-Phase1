#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#ifdef CFS_TEST
#include "cfsinfo.h"
#endif

extern struct proc proc[NPROC];

// Assignment/Linux integer weights, indexed by nice + 20.
static const int weights[40] = {
  88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
  9548, 7620, 6100, 4904, 3906, 3121, 2501, 1991, 1586, 1277,
  1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
  110, 87, 70, 56, 45, 36, 29, 23, 18, 15
};

#ifdef CFS_TEST
static uint64 decisions, selection_errors, ties, slice_errors;
#endif

#ifdef SCHEDULER_CFS
// tickslock/wait_lock/device locks -> cfs_select -> one p->lock.
// All eligible-state transitions and vruntime/weight changes use this lock.
// Never acquire an outer lock, allocate, copyout, print or swtch while held.
static struct spinlock cfs_select;
static uint64 min_vruntime;
#ifdef CFS_TRACE
struct trace {
  uint64 id, vruntime, before, floor;
  int pid, cpu, nice, weight, kind;
  uint slice, used;
};
static struct trace traces[64];
static uint trace_start, trace_count, trace_dropped, trace_budget[3];
static uint64 trace_id;

static void
record(struct proc *p, int kind, uint64 before)
{
  // Separate budgets keep wakeup and expiration evidence after dispatch cap.
  if (trace_budget[kind] >= 32) return;
  trace_budget[kind]++;
  struct trace e = {++trace_id, p->vruntime, before, min_vruntime,
                    p->pid, cpuid(), p->nice, p->weight, kind,
                    p->cfs_slice, p->cfs_used};
  if (trace_count == NELEM(traces)) {
    trace_start = (trace_start + 1) % NELEM(traces);
    trace_count--;
    trace_dropped++;
  }
  traces[(trace_start + trace_count++) % NELEM(traces)] = e;
}
#else
#define record(p, kind, before) ((void)0)
#endif

void cfs_init(void) { initlock(&cfs_select, "cfs_select"); }
void cfs_lock(void) { acquire(&cfs_select); }
void cfs_unlock(void) { release(&cfs_select); }

// Selection lock held, no process lock held. Empty workload retains the last
// floor (initially zero). RUNNING processes participate on every CPU.
void
cfs_update_min(void)
{
  uint64 lowest = ~0ULL;
  int found = 0;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if ((p->state == RUNNABLE || p->state == RUNNING) &&
        (!found || p->vruntime < lowest)) {
      lowest = p->vruntime;
      found = 1;
    }
    release(&p->lock);
  }
  if (found && lowest > min_vruntime) min_vruntime = lowest;
}

// Selection + this process lock held; caller refreshed floor before locking p.
void
cfs_ready(struct proc *p)
{
  uint64 old = p->vruntime;
  if (p->vruntime < min_vruntime) p->vruntime = min_vruntime;
#ifdef CFS_TEST
  p->cfs_admit_old = old;
  p->cfs_admit_floor = min_vruntime;
  p->cfs_admit_result = p->vruntime;
  p->cfs_admissions++;
#endif
  p->state = RUNNABLE;
  record(p, 2, old);
  (void)old;
}

struct proc *
cfs_pick(void)
{
  cfs_lock();
  cfs_update_min();
  struct proc *best = 0;
  uint64 lowest = 0, total = 0;
  int pid = 0;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING) total += p->weight;
    if (p->state == RUNNABLE &&
        (!best || p->vruntime < lowest || (p->vruntime == lowest && p->pid < pid))) {
      best = p; lowest = p->vruntime; pid = p->pid;
    }
    release(&p->lock);
  }
  if (!best) { cfs_unlock(); return 0; }
#ifdef CFS_TEST
  // Independent observation of the actual eligible set at this decision.
  int equal = 0;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE) {
      if (p->vruntime < lowest || (p->vruntime == lowest && p->pid < pid))
        selection_errors++;
      if (p->vruntime == lowest) equal++;
    }
    release(&p->lock);
  }
  if (equal > 1) ties++;
#endif
  acquire(&best->lock);
  // Revalidate identity/state/value before claiming; no lower fallback.
  if (best->state != RUNNABLE || best->pid != pid || best->vruntime != lowest) {
    release(&best->lock); cfs_unlock(); return 0;
  }
  // Floor division, then minimum granularity. Total includes all RUNNING CPUs
  // plus RUNNABLE peers. NPROC*88761 and PERIOD*88761 fit comfortably in uint64.
  uint slice = (uint)((uint64)CFS_PERIOD * best->weight / total);
  if (slice < CFS_MIN_GRAN) slice = CFS_MIN_GRAN;
  best->cfs_slice = slice;
  best->cfs_used = 0;
  best->state = RUNNING;
#ifdef CFS_TEST
  decisions++;
  best->cfs_dispatches++;
  if (slice < CFS_MIN_GRAN || slice > CFS_PERIOD) slice_errors++;
#endif
  record(best, 0, lowest);
  cfs_unlock(); // retain only p->lock for xv6's swtch handoff
  return best;
}

int
cfs_tick(void)
{
  struct proc *p = myproc();
  int expire = 0;
  cfs_lock();
  acquire(&p->lock);
  if (p->state == RUNNING) {
    uint64 numerator = 1024ULL * CFS_VR_SCALE + p->cfs_remainder;
    uint64 delta = numerator / p->weight;
    p->cfs_remainder = numerator % p->weight;
    p->vruntime = delta > ~0ULL - p->vruntime ? ~0ULL : p->vruntime + delta;
    p->cfs_used++;
    expire = p->cfs_used >= p->cfs_slice;
#ifdef CFS_TEST
    p->cfs_runtime++;
    if (expire) {
      p->cfs_expirations++;
      if (p->cfs_used != p->cfs_slice) p->cfs_bad_expirations++;
    }
#endif
    if (expire) record(p, 1, p->vruntime);
  }
  release(&p->lock);
  cfs_update_min();
  cfs_unlock();
  return expire;
}

void
cfs_trace_drain(void)
{
#ifdef CFS_TRACE
  for (int i = 0; i < 8; i++) {
    struct trace e;
    cfs_lock();
    uint dropped = trace_dropped;
    trace_dropped = 0;
    int have = trace_count != 0;
    if (have) {
      e = traces[trace_start];
      trace_start = (trace_start + 1) % NELEM(traces);
      trace_count--;
    }
    cfs_unlock();
    if (dropped) printk("cfs: trace dropped=%u\n", dropped);
    if (!have) break;
    printk("cfs: id=%lu cpu=%d pid=%d event=%s nice=%d weight=%d vr=%lu slice=%u used=%u before=%lu floor=%lu\n",
           e.id, e.cpu, e.pid, e.kind == 0 ? "dispatch" : e.kind == 1 ? "expire" : "admit",
           e.nice, e.weight, e.vruntime, e.slice, e.used, e.before, e.floor);
  }
#endif
}
#endif

int
ksetnice(int pid, int nice)
{
  if (pid <= 0 || nice < -20 || nice > 19) return -1;
#ifdef SCHEDULER_CFS
  cfs_lock();
#endif
  int result = -1;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->nice = nice;
      p->weight = weights[nice + 20];
#ifdef SCHEDULER_CFS
      p->cfs_remainder = 0; // discard <1 scaled unit on a weight change
#endif
      result = 0;
      release(&p->lock);
      break;
    }
    release(&p->lock);
  }
#ifdef SCHEDULER_CFS
  cfs_unlock();
#endif
  return result;
}

#ifdef CFS_TEST
int
cfs_diagnostic(int pid, uint64 addr)
{
  if (pid <= 0 || addr == 0) return -1;
  struct cfs_info s;
  memset(&s, 0, sizeof(s));
  int result = -1;
#ifdef SCHEDULER_CFS
  cfs_lock();
#endif
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED) {
      s.pid = p->pid; s.state = p->state; s.nice = p->nice; s.weight = p->weight;
      s.vruntime = p->vruntime;
      s.runtime = p->cfs_runtime; s.dispatches = p->cfs_dispatches;
      s.expirations = p->cfs_expirations; s.bad_expirations = p->cfs_bad_expirations;
      s.admit_old = p->cfs_admit_old; s.admit_floor = p->cfs_admit_floor;
      s.admit_result = p->cfs_admit_result; s.admissions = p->cfs_admissions;
#ifdef SCHEDULER_CFS
      s.slice = p->cfs_slice; s.used = p->cfs_used;
#endif
      result = 0;
      release(&p->lock); break;
    }
    release(&p->lock);
  }
  s.decisions = decisions; s.selection_errors = selection_errors;
  s.ties = ties; s.slice_errors = slice_errors;
#ifdef SCHEDULER_CFS
  cfs_unlock();
#endif
  struct proc *caller = myproc();
  if (result == 0 && (addr > caller->sz || sizeof(s) > caller->sz - addr ||
      copyout(caller->pagetable, caller->sz, addr, (char *)&s, sizeof(s)) < 0)) result = -1;
  return result;
}
#endif
