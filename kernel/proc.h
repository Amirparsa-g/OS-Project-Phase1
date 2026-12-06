#ifdef MLFQ_AGING_TEST
#include "mlfqdiag.h"
#endif

// Saved registers for kernel context switches.
struct context {
  uint64 ra;
  uint64 sp;

  // callee-saved
  uint64 s0;
  uint64 s1;
  uint64 s2;
  uint64 s3;
  uint64 s4;
  uint64 s5;
  uint64 s6;
  uint64 s7;
  uint64 s8;
  uint64 s9;
  uint64 s10;
  uint64 s11;
};

// Per-CPU state.
struct cpu {
  struct proc *proc;      // The process running on this cpu, or null.
  struct context context; // swtch() here to enter scheduler().
  int noff;               // Depth of push_off() nesting.
  int intena;             // Were interrupts enabled before push_off()?
};

extern struct cpu cpus[NCPU];

// per-process data for the trap handling code in trampoline.S.
// sits in a page by itself just under the trampoline page in the
// user page table. not specially mapped in the kernel page table.
// uservec in trampoline.S saves user registers in the trapframe,
// then initializes registers from the trapframe's
// kernel_sp, kernel_hartid, kernel_satp, and jumps to kernel_trap.
// prepare_return() and userret in trampoline.S set up
// the trapframe's kernel_*, restore user registers from the
// trapframe, switch to the user page table, and enter user space.
struct trapframe {
  /*   0 */ uint64 kernel_satp;   // kernel page table
  /*   8 */ uint64 kernel_sp;     // top of process's kernel stack
  /*  16 */ uint64 kernel_trap;   // usertrap()
  /*  24 */ uint64 epc;           // saved user program counter
  /*  32 */ uint64 kernel_hartid; // saved kernel tp
  /*  40 */ uint64 ra;
  /*  48 */ uint64 sp;
  /*  56 */ uint64 gp;
  /*  64 */ uint64 tp;
  /*  72 */ uint64 t0;
  /*  80 */ uint64 t1;
  /*  88 */ uint64 t2;
  /*  96 */ uint64 s0;
  /* 104 */ uint64 s1;
  /* 112 */ uint64 a0;
  /* 120 */ uint64 a1;
  /* 128 */ uint64 a2;
  /* 136 */ uint64 a3;
  /* 144 */ uint64 a4;
  /* 152 */ uint64 a5;
  /* 160 */ uint64 a6;
  /* 168 */ uint64 a7;
  /* 176 */ uint64 s2;
  /* 184 */ uint64 s3;
  /* 192 */ uint64 s4;
  /* 200 */ uint64 s5;
  /* 208 */ uint64 s6;
  /* 216 */ uint64 s7;
  /* 224 */ uint64 s8;
  /* 232 */ uint64 s9;
  /* 240 */ uint64 s10;
  /* 248 */ uint64 s11;
  /* 256 */ uint64 t3;
  /* 264 */ uint64 t4;
  /* 272 */ uint64 t5;
  /* 280 */ uint64 t6;
};

enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE };

// Per-process state
struct proc {
  struct spinlock lock;

  // p->lock must be held when using these:
  enum procstate state; // Process state
  void *chan;           // If non-zero, sleeping on chan
  int killed;           // If non-zero, have been killed
  int xstate;           // Exit status to be returned to parent's wait
  int pid;              // Process ID

  int nice, weight;     // setnice metadata; scheduling effect only in CFS
  uint64 vruntime;      // scaled execution ticks (CFS_VR_SCALE)
#ifdef SCHEDULER_CFS
  uint cfs_slice, cfs_used, cfs_remainder;
#endif
#ifdef CFS_TEST
  uint64 cfs_runtime, cfs_dispatches, cfs_expirations, cfs_bad_expirations;
  uint64 cfs_admit_old, cfs_admit_floor, cfs_admit_result, cfs_admissions;
#endif

  // Scheduler infrastructure, also protected by p->lock.
  int queue_level;
  // Latest RUNNABLE enqueue (or queue change), in r_time() units, not ticks.
  // Zero until first enqueue. Reading the hardware clock needs no tickslock.
  uint64 queue_enter_time;
  uint64 ready_order;   // FIFO admission ticket, protected by selection lock too
  uint wait_stamp;      // last accounted global tick (not hardware time)
  uint wait_begin;      // beginning of this uninterrupted waiting interval
  uint waiting_ticks;   // RUNNABLE global ticks; saturates rather than wrapping
  int burst_time;
  int confidence;       // 0..100
  uint quantum_ticks;   // Q1 timer interrupts in the current MLFQ turn
#ifdef MLFQ_FCFS_TRACE
  uint fcfs_ticks;      // delivered Q3 timer interrupts; diagnostics only
#endif
  int shell_candidate; // init child awaiting its first successful exec
#if defined(MLFQ_AGING_TEST) || defined(MLFQ_AGING_TRACE)
  uint64 dispatch_id;
#endif
#ifdef MLFQ_AGING_TEST
  int test_active, test_tag;
  struct mlfq_stats test_stats;
#endif

  // wait_lock must be held when using this:
  struct proc *parent; // Parent process

  // sz and name: writes and reads by other processes require p->lock.
  // The owning process may read them without the lock.
  // The other fields below are private, so p->lock need not be held.
  uint64 kstack;               // Virtual address of kernel stack
  uint64 sz;                   // Size of process memory (bytes)
  pagetable_t pagetable;       // User page table
  struct trapframe *trapframe; // data page for trampoline.S
  struct context context;      // swtch() here to run process
  struct file *ofile[NOFILE];  // Open files
  struct inode *cwd;           // Current directory
  char name[16];               // Process name (debugging)
};
