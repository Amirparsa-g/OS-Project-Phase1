#ifndef XV6_CFSINFO_H
#define XV6_CFSINFO_H
// Read-only optional diagnostics. No operation changes scheduling metadata.
struct cfs_info {
  int pid, state, nice, weight;
  uint slice, used;
  uint64 vruntime, runtime, dispatches, expirations, bad_expirations;
  uint64 admit_old, admit_floor, admit_result, admissions;
  uint64 decisions, selection_errors, ties, slice_errors;
};
#endif
