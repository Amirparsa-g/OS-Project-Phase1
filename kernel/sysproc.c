#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_getprocs(void)
{
  uint64 addr;
  int max;

  argaddr(0, &addr);
  argint(1, &max);
  return kgetprocs(addr, max);
}

uint64
sys_setnice(void)
{
  int pid, nice;
  argint(0, &pid);
  argint(1, &nice);
  return ksetnice(pid, nice);
}

#ifdef CFS_TEST
uint64
sys_cfsinfo(void)
{
  int pid;
  uint64 addr;
  argint(0, &pid);
  argaddr(1, &addr);
  return cfs_diagnostic(pid, addr);
}
#endif

uint64
sys_fork(void)
{
  return kfork();
}

#ifdef MLFQ_QUANTUM_TEST
// Test builds only: opt the caller into Q1, without changing fork defaults.
uint64
sys_rrtest_q1(void)
{
  struct proc *p = myproc();
  mlfq_lock();
  acquire(&p->lock);
  mlfq_set_queue(p, MLFQ_Q1);
  release(&p->lock);
  mlfq_unlock();
  return 0;
}
#endif

#ifdef MLFQ_SJF_TEST
uint64
sys_sjfdiag(void)
{
  int op, value;
  uint64 arg;
  argint(0, &op);
  argaddr(1, &arg);
  argint(2, &value);
  return sjf_diagnostic(op, arg, value);
}
#endif

#ifdef MLFQ_AGING_TEST
uint64
sys_mlfqdiag(void)
{
  int op, value;
  uint64 arg;
  argint(0, &op);
  argaddr(1, &arg);
  argint(2, &value);
  return mlfq_diagnostic(op, arg, value);
}
#endif

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;
  struct proc *p = myproc();

  argint(0, &n);
  argint(1, &t);
  addr = p->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    // Publish the logical size under the lock used by getprocs readers.
    acquire(&p->lock);
    p->sz += n;
    release(&p->lock);
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}
