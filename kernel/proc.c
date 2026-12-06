#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "pinfo.h"
#ifdef MLFQ_SJF_TEST
#include "sjfdiag.h"
#endif

_Static_assert(NPROC * sizeof(struct pinfo) <= PGSIZE,
               "pinfo snapshot exceeds one page");
_Static_assert(DEFAULT_CONFIDENCE >= 0 && DEFAULT_CONFIDENCE <= 100,
               "default confidence must be in 0..100");
_Static_assert(sizeof(uint32) * __CHAR_BIT__ == 32, "LCG needs uint32");

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

#ifdef SCHEDULER_MLFQ
// Selection -> one p->lock. No other path takes this lock, and it is never
// held across swtch, allocation, console output, or a tickslock acquisition.
static struct spinlock mlfq_select_lock;
static int next_queue = MLFQ_Q1;
static int rr_next[2];

// Shared snapshots and LCG state are used only with mlfq_select_lock held.
// Keep NPROC-sized storage off the one-page kernel stack.
struct sjf_candidate {
  struct proc *p;
  uint64 entry;
  int pid, burst, confidence, random;
};
static struct sjf_candidate sjf_candidates[NPROC];
static uint32 sjf_lcg;

#ifdef MLFQ_SJF_TEST
static struct {
  int armed, count, selected, draws, dispatches;
  int pids[NPROC], random[NPROC], history[NPROC];
} sjf_observed;
#endif

#ifdef MLFQ_SJF_TRACE
#define SJF_TRACE_ROUNDS 24
#define SJF_TRACE_STEPS 8
struct sjf_trace_step {
  int pid, burst, confidence, random, final;
};
// A CPU owns its pending trace until runproc returns. It cannot start another
// scheduler decision before that; other CPUs have separate trace slots.
static struct sjf_trace {
  uint64 round;
  int active, count, selected, shown, omitted, retries, final, last;
  struct sjf_trace_step step[SJF_TRACE_STEPS];
} sjf_traces[NCPU];
static uint64 sjf_round;
static int sjf_trace_records;
#endif
#endif

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHEDULER_MLFQ
  initlock(&mlfq_select_lock, "mlfq_select");
  // Seed once, before other CPUs enter scheduler. This is not an entropy source
  // suitable for security; explicit deterministic seeding is diagnostic-only.
  sjf_lcg = (uint32)r_time();
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  // Every allocation starts fresh; children never inherit scheduler metadata.
  p->queue_level = MLFQ_Q3;
  p->queue_enter_time = 0;
  p->waiting_ticks = 0;
  p->burst_time = DEFAULT_BURST_TIME;
  p->confidence = DEFAULT_CONFIDENCE;
  p->quantum_ticks = 0;
#ifdef MLFQ_FCFS_TRACE
  p->fcfs_ticks = 0;
#endif
  p->shell_candidate = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->queue_level = 0;
  p->queue_enter_time = 0;
  p->waiting_ticks = 0;
  p->burst_time = 0;
  p->confidence = 0;
  p->quantum_ticks = 0;
#ifdef MLFQ_FCFS_TRACE
  p->fcfs_ticks = 0;
#endif
  p->shell_candidate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->queue_level = MLFQ_Q1;
  p->queue_enter_time = r_time();
  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  // Publish the new logical size to getprocs after the VM work is done.
  acquire(&p->lock);
  p->sz = sz;
  release(&p->lock);
  return 0;
}

// Collect process observations, then copy them out without process locks.
// States may change during the scan; this is not an atomic system snapshot.
int
kgetprocs(uint64 addr, int max)
{
  struct proc *p;
  struct proc *caller = myproc();
  struct pinfo *info;
  int n = 0;
  uint64 len;

  if (addr == 0 || max <= 0)
    return -1;
  if (max > NPROC)
    max = NPROC;

  info = kalloc();
  if (info == 0)
    return -1;
  // Clear names and ABI padding as well as the fields we explicitly fill.
  memset(info, 0, PGSIZE);

  acquire(&wait_lock);
  for (p = proc; p < &proc[NPROC] && n < max; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED) {
      info[n].pid = p->pid;
      // wait_lock keeps the parent relationship and its PID stable.
      info[n].ppid = p->parent ? p->parent->pid : 0;
      info[n].state = p->state;
      info[n].sz = p->sz;
      safestrcpy(info[n].name, p->name, sizeof(info[n].name));
      info[n].queue_level = p->queue_level;
      info[n].waiting_ticks = p->waiting_ticks;
      info[n].burst_time = p->burst_time;
      info[n].confidence = p->confidence;
      n++;
    }
    release(&p->lock);
  }
  release(&wait_lock);

  // Validate only the bytes collected, using subtraction to avoid overflow.
  len = n * sizeof(struct pinfo);
  if (addr > caller->sz || len > caller->sz - addr) {
    kfree(info);
    return -1;
  }
  // copyout may allocate lazy pages or partially copy before failing.
  int result = copyout(caller->pagetable, caller->sz, addr, (char *)info, len);
  kfree(info);
  return result < 0 ? -1 : n;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  // init forks the real shell. Do not infer this from a mutable parent later.
  np->shell_candidate = (p == initproc);

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->queue_enter_time = r_time();
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

#ifdef SCHEDULER_MLFQ
// Full-period uint32 LCG: c is odd and a-1 is divisible by 4, so the state
// period modulo 2^32 is 2^32. Unsigned arithmetic supplies the modulus.
// %100 is assignment-mandated; it has slight bias and correlated low bits.
// Caller holds mlfq_select_lock. Never reseed during ordinary selection.
static uint
sjf_random(void)
{
  sjf_lcg = sjf_lcg * 1664525U + 1013904223U;
  return sjf_lcg % 100U;
}

static int
sjf_valid(struct sjf_candidate *s)
{
  struct proc *p = s->p; // caller holds this process's lock
  return p->state == RUNNABLE && p->pid == s->pid &&
         p->queue_level == MLFQ_Q2 && p->queue_enter_time == s->entry &&
         p->burst_time == s->burst && p->confidence == s->confidence;
}

#if defined(MLFQ_SJF_TEST) || defined(MLFQ_SJF_TRACE)
// Record actual successful choices, not a second invocation of the policy.
// Called with selection lock and the chosen process lock held; no printing.
static void
sjf_record(int count, int selected, int attempt)
{
  (void)attempt;
#ifdef MLFQ_SJF_TEST
  if (sjf_observed.armed) {
    if (sjf_observed.selected == 0) {
      sjf_observed.count = count;
      sjf_observed.selected = sjf_candidates[selected].pid;
      for (int i = 0; i < count; i++) {
        sjf_observed.pids[i] = sjf_candidates[i].pid;
        sjf_observed.random[i] = sjf_candidates[i].random;
        if (sjf_candidates[i].random >= 0)
          sjf_observed.draws++;
      }
    }
    if (sjf_observed.dispatches < NPROC)
      sjf_observed.history[sjf_observed.dispatches] = sjf_candidates[selected].pid;
    if (sjf_observed.dispatches <= NPROC)
      sjf_observed.dispatches++;
  }
#endif
#ifdef MLFQ_SJF_TRACE
  uint64 round = ++sjf_round;
  if (sjf_trace_records < SJF_TRACE_ROUNDS) {
    struct sjf_trace *t = &sjf_traces[cpuid()];
    t->active = 1;
    t->round = round;
    t->count = count;
    t->selected = sjf_candidates[selected].pid;
    t->shown = selected + 1;
    if (t->shown > SJF_TRACE_STEPS)
      t->shown = SJF_TRACE_STEPS;
    t->omitted = selected + 1 - t->shown;
    t->retries = attempt;
    t->final = selected == count - 1;
    t->last = ++sjf_trace_records == SJF_TRACE_ROUNDS;
    for (int i = 0; i < t->shown; i++) {
      t->step[i].pid = sjf_candidates[i].pid;
      t->step[i].burst = sjf_candidates[i].burst;
      t->step[i].confidence = sjf_candidates[i].confidence;
      t->step[i].random = sjf_candidates[i].random;
      t->step[i].final = i == count - 1;
    }
  }
#endif
}
#endif

// Snapshot, sort (burst, PID), and apply the assignment's inclusive comparison.
// New arrivals after the snapshot join the next decision. Never skip an invalid
// snapshot entry and accidentally turn some other entry into the final one.
static struct proc *
sjf_pick(void)
{
  for (int attempt = 0; attempt < 2; attempt++) {
    int count = 0;
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue_level == MLFQ_Q2) {
        struct sjf_candidate s = {p, p->queue_enter_time, p->pid,
                                  p->burst_time, p->confidence, -1};
        int j = count++;
        while (j > 0 && (sjf_candidates[j - 1].burst > s.burst ||
               (sjf_candidates[j - 1].burst == s.burst &&
                sjf_candidates[j - 1].pid > s.pid))) {
          sjf_candidates[j] = sjf_candidates[j - 1];
          j--;
        }
        sjf_candidates[j] = s;
      }
      release(&p->lock);
    }
    if (count == 0)
      return 0;
    int stable = 1;
    for (int i = 0; i < count; i++) {
      acquire(&sjf_candidates[i].p->lock);
      stable = sjf_valid(&sjf_candidates[i]);
      release(&sjf_candidates[i].p->lock);
      if (!stable)
        break;
    }
    if (!stable)
      continue;
    for (int i = 0; i < count; i++) {
      struct sjf_candidate *s = &sjf_candidates[i];
      acquire(&s->p->lock);
      if (!sjf_valid(s)) {
        release(&s->p->lock);
        break; // fresh snapshot on the next bounded attempt
      }
      // Short-circuit: the final candidate consumes no random number.
      if (i == count - 1 || (s->random = sjf_random()) <= s->confidence) {
#if defined(MLFQ_SJF_TEST) || defined(MLFQ_SJF_TRACE)
        sjf_record(count, i, attempt);
#endif
        return s->p; // process lock retained for claim and swtch handoff
      }
      release(&s->p->lock);
    }
  }
  return 0;
}

#ifdef MLFQ_SJF_TEST
// Test-only, scalar interface: no new user-memory copy path or production ABI.
int
sjf_diagnostic(int op, uint64 arg, int value)
{
  if (op == SJF_CONFIG) {
    if (arg == 0 || arg > 0x7fffffffU || value < 0 || value > 100)
      return -1;
    struct proc *p = myproc();
    acquire(&p->lock);
    p->burst_time = arg;
    p->confidence = value;
    p->queue_level = MLFQ_Q2;
    p->queue_enter_time = r_time();
    p->waiting_ticks = 0;
    p->quantum_ticks = 0;
    release(&p->lock);
    return 0;
  }
  if ((op == SJF_SEED && (arg > 0xffffffffU || value != 0)) ||
      (op == SJF_RANDOM && (arg != 0 || value != 0)) ||
      (op == SJF_READ && (arg > SJF_DISPATCH_PID || value < 0 || value >= NPROC)) ||
      (op != SJF_SEED && op != SJF_RANDOM && op != SJF_READ))
    return -1;

  int result = -1;
  acquire(&mlfq_select_lock);
  if (op == SJF_SEED) {
    sjf_lcg = (uint32)arg;
    memset(&sjf_observed, 0, sizeof(sjf_observed));
    sjf_observed.armed = 1;
    result = 0;
  } else if (op == SJF_RANDOM) {
    result = sjf_random();
  } else if (arg == SJF_PID || arg == SJF_DRAW) {
    if (value < sjf_observed.count)
      result = arg == SJF_PID ? sjf_observed.pids[value] : sjf_observed.random[value];
  } else if (arg == SJF_DISPATCH_PID) {
    if (value < sjf_observed.dispatches)
      result = sjf_observed.history[value];
  } else if (value == 0) {
    if (arg == SJF_SELECTED)
      result = sjf_observed.selected;
    else if (arg == SJF_COUNT)
      result = sjf_observed.count;
    else if (arg == SJF_DRAWS)
      result = sjf_observed.draws;
    else if (arg == SJF_DISPATCHES)
      result = sjf_observed.dispatches;
  }
  release(&mlfq_select_lock);
  return result;
}
#endif

#ifdef MLFQ_SJF_TRACE
static void
sjf_trace_print(void)
{
  struct sjf_trace *t = &sjf_traces[cpuid()];
  if (!t->active)
    return;
  t->active = 0;
  for (int i = 0; i < t->shown; i++) {
    struct sjf_trace_step *s = &t->step[i];
    char *action = s->final ? "final" : s->random <= s->confidence ? "accept" : "reject";
    printk("sjf: cpu=%d round=%lu pid=%d burst=%d conf=%d random=%d action=%s\n",
           cpuid(), t->round, s->pid, s->burst, s->confidence, s->random, action);
  }
  printk("sjf: cpu=%d round=%lu selected=%d candidates=%d final=%d omitted=%d retries=%d\n",
         cpuid(), t->round, t->selected, t->count, t->final, t->omitted, t->retries);
  if (t->last)
    printk("sjf: trace limit reached; later decisions are not logged\n");
}
#endif

// Caller holds mlfq_select_lock. Return with only the candidate's p->lock
// additionally held. PID breaks timestamp ties, never primary FCFS ordering.
static struct proc *
fcfs_pick(void)
{
  // Bounded rescanning handles arrivals during a scan without spinning forever
  // with interrupts off. New entries cannot precede a candidate older than cut.
  for (int attempt = 0; attempt < 2; attempt++) {
    uint64 cut = r_time();
    struct proc *best = 0;
    uint64 entry = 0;
    int pid = 0;
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue_level == MLFQ_Q3 &&
          (best == 0 || p->queue_enter_time < entry ||
           (p->queue_enter_time == entry && p->pid < pid))) {
        best = p;
        entry = p->queue_enter_time;
        pid = p->pid;
      }
      release(&p->lock);
    }
    if (best == 0)
      return 0;
    if (entry >= cut)
      continue;
    acquire(&best->lock);
    if (best->state == RUNNABLE && best->pid == pid &&
        best->queue_level == MLFQ_Q3 && best->queue_enter_time == entry)
      return best;
    release(&best->lock);
  }
  return 0;
}

// Temporary policy: rotate Q1/Q2/Q3 classes, skipping empty classes. Q1 uses
// its RR cursor, Q2 uses probabilistic SJF, Q3 uses FCFS. Strict priority later.
static struct proc *
mlfq_pick(void)
{
  acquire(&mlfq_select_lock);
#ifdef MLFQ_SJF_TRACE
  sjf_traces[cpuid()].active = 0;
#endif
  for (int offset = 0; offset < 3; offset++) {
    int queue = (next_queue - 1 + offset) % 3 + 1;
    struct proc *chosen = 0;
    if (queue == MLFQ_Q3) {
      chosen = fcfs_pick();
    } else if (queue == MLFQ_Q2) {
      chosen = sjf_pick();
    } else {
      int cursor = rr_next[queue - MLFQ_Q1];
      for (int i = 0; i < NPROC; i++) {
        int slot = (cursor + i) % NPROC;
        struct proc *p = &proc[slot];
        acquire(&p->lock);
        if (p->state == RUNNABLE && p->queue_level == queue) {
          chosen = p;
          rr_next[queue - MLFQ_Q1] = (slot + 1) % NPROC;
          break;
        }
        release(&p->lock);
      }
    }
    if (chosen) {
      // Claim before another CPU can select. Retain p->lock for swtch handoff.
      chosen->state = RUNNING;
      next_queue = queue % 3 + 1;
      release(&mlfq_select_lock);
      return chosen;
    }
  }
  release(&mlfq_select_lock);
  return 0;
}
#endif

// Run a locked process, retaining xv6's lock handoff across swtch. Release its
// lock before returning or printing. MLFQ selection already claimed RUNNING.
static void
runproc(struct proc *p, struct cpu *c)
{
#ifdef MLFQ_FCFS_TRACE
  int fcfs = p->queue_level == MLFQ_Q3;
  int fcfs_pid = p->pid;
  uint64 entry = p->queue_enter_time;
  uint64 dispatch = r_time();
  p->fcfs_ticks = 0;
#endif
#ifdef SCHEDULER_MLFQ
  p->quantum_ticks = 0;
#endif
  p->state = RUNNING;
  c->proc = p;
  swtch(&c->context, &p->context);
  mycpu()->intena = 0;
  c->proc = 0;
#ifdef MLFQ_QUANTUM_TRACE
  int trace_pid = p->pid, trace_queue = p->queue_level;
  uint trace_ticks = p->quantum_ticks;
  enum procstate trace_state = p->state;
#endif
#ifdef MLFQ_FCFS_TRACE
  uint fcfs_ticks = p->fcfs_ticks;
  int end_queue = p->queue_level;
  enum procstate end_state = p->state;
  uint64 end = r_time();
#endif
  release(&p->lock);
#ifdef MLFQ_SJF_TRACE
  sjf_trace_print(); // deferred until this CPU's chosen process stops
#endif
#ifdef MLFQ_QUANTUM_TRACE
  if (trace_queue == MLFQ_Q1 && (trace_ticks > 0 || trace_state == ZOMBIE)) {
    char *event = trace_state == ZOMBIE ? "exit" :
                  trace_state == SLEEPING ? "sleep" :
                  trace_ticks >= RR_QUANTUM ? "expire" : "early-yield";
    printk("quantum: cpu=%d pid=%d q=%d ticks=%u limit=%u event=%s\n",
           cpuid(), trace_pid, trace_queue, trace_ticks, (uint)RR_QUANTUM, event);
  }
#endif
#ifdef MLFQ_FCFS_TRACE
  // Defer both records until the turn ends: no printing with p/selection locks
  // held, and no pre-dispatch console interference. Omit zero-tick sleeps.
  if (fcfs && (fcfs_ticks > 0 || end_state == ZOMBIE)) {
    char *event = end_state == ZOMBIE ? "exit" :
                  end_state == SLEEPING ? "sleep" : "yield";
    printk("fcfs: cpu=%d pid=%d q=3 entry=%lu time=%lu event=dispatch\n"
           "fcfs: cpu=%d pid=%d q=%d time=%lu ticks=%u event=%s\n",
           cpuid(), fcfs_pid, entry, dispatch, cpuid(), fcfs_pid, end_queue,
           end, fcfs_ticks, event);
  }
#endif
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
#ifdef SCHEDULER_MLFQ
    p = mlfq_pick();
    if (p) {
      runproc(p, c);
      found = 1;
    }
#else
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        runproc(p, c);
        found = 1;
      } else {
        release(&p->lock);
      }
    }
#endif
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Called once per timer interrupt by either usertrap or kerneltrap, not both.
// Return whether the caller should yield, with no process lock held.
int
quantum_tick(void)
{
#ifdef SCHEDULER_MLFQ
  struct proc *p = myproc();
  int preempt = 1;

  acquire(&p->lock);
  if (p->queue_level == MLFQ_Q1) {
    p->quantum_ticks++;
    preempt = p->quantum_ticks >= RR_QUANTUM;
  } else if (p->queue_level == MLFQ_Q3) {
    // Keep timer delivery, clock updates, wakeups, and kill handling active.
    preempt = 0;
#ifdef MLFQ_FCFS_TRACE
    if (p->fcfs_ticks != ~0U)
      p->fcfs_ticks++;
#endif
  }
  release(&p->lock);
  return preempt;
#else
  // Preserve the original RR behavior, including the temporary CFS policy.
  return 1;
#endif
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->queue_enter_time = r_time();
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        p->queue_enter_time = r_time();
        p->state = RUNNABLE;
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->queue_enter_time = r_time();
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
