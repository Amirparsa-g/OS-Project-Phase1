#ifndef XV6_PINFO_H
#define XV6_PINFO_H

// Include kernel/types.h before this shared kernel/user interface.
struct pinfo {
  int pid;
  int ppid;
  int state;
  uint64 sz;
  char name[16];
  int queue_level;
  uint waiting_ticks;
  int burst_time;
  int confidence;
};

#endif
