#ifndef XV6_SJFDIAG_H
#define XV6_SJFDIAG_H

// Test-only sjfdiag(op, arg, value), compiled with MLFQ_SJF_TEST=1.
// CONFIG: caller's burst/confidence. SEED: uint32 seed, value=0; also clears
// observations and arms capture of the first real Q2 decision and dispatches.
// RANDOM: arg=value=0, consumes the same LCG used by the scheduler.
// READ: arg is a result field, value is an index (zero for scalar fields).
enum { SJF_CONFIG = 1, SJF_SEED, SJF_RANDOM, SJF_READ };
enum {
  SJF_SELECTED, SJF_COUNT, SJF_PID, SJF_DRAW, SJF_DRAWS,
  SJF_DISPATCHES, SJF_DISPATCH_PID
};
// DRAW returns -1 for an unvisited or unconditional final candidate.
// Dispatch history holds NPROC PIDs; DISPATCHES=NPROC+1 signals overflow.

#endif
