#ifndef XV6_MLFQDIAG_H
#define XV6_MLFQDIAG_H

// Test-only mlfqdiag(op, arg, value). CONFIG sets the caller's queue and tag
// (0=controller, 1..NPROC=worker). PARAMS sets burst/confidence without moving
// queues. No operation assigns waiting counters or manufactures promotions.
enum { MLFQ_CONFIG = 1, MLFQ_PARAMS, MLFQ_INFO, MLFQ_LOG, MLFQ_CLEAR, MLFQ_CPUS };
enum { MLFQ_DISPATCH = 1, MLFQ_PROMOTE, MLFQ_EXPIRE, MLFQ_SLEEP, MLFQ_EXIT, MLFQ_YIELD };
#define MLFQ_LOG_BATCH 32

struct mlfq_promotion {
  uint tick, start, waited, reset, quantum;
  int previous, queue;
  uint64 old_entry, entry, order;
};

struct mlfq_stats {
  uint dispatches[3], expirations, bad_expirations;
  uint running_ticks, sleeping_ticks, running_wait_max, sleeping_wait_max;
  uint dispatch_wait_before, dispatch_wait_after, promotions;
  struct mlfq_promotion promotion[2];
};

struct mlfq_info {
  int pid, state, queue, burst, confidence, tag;
  uint tick, waiting, wait_begin, quantum;
  uint64 order, entry, decision;
  struct mlfq_stats stats;
};

struct mlfq_event {
  uint64 id, decision, order, eligible, entry;
  uint tick, waited, ticks, ready_queues;
  int type, pid, queue, previous, tag, cpu;
};
// INFO copies one info structure (value=PID). LOG copies up to LOG_BATCH
// records after cursor value, returns count, or -2 on history overrun. CLEAR
// returns the new cursor. CONFIG/PARAMS/CPUS/CLEAR use no user pointer.

#endif
