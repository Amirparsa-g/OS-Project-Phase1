#define NPROC       64                // maximum number of processes
#define NCPU        8                 // maximum number of CPUs
#define NOFILE      16                // open files per process
#define NFILE       100               // open files per system
#define NINODE      50                // maximum number of active i-nodes
#define NDEV        10                // maximum major device number
#define ROOTDEV     1                 // device number of file system root disk
#define MAXARG      32                // max exec arguments
#define MAXOPBLOCKS 10                // max # of blocks any FS op writes
#define LOGBLOCKS   (MAXOPBLOCKS * 3) // max data blocks in on-disk log
#define NBUF        (MAXOPBLOCKS * 3) // size of disk block cache
#define FSSIZE      2000              // size of file system in blocks
#define MAXPATH     128               // maximum file path name
#define USERSTACK   1                 // user stack pages

// Assignment-specific integrated MLFQ policies.
#define MLFQ_Q1             1         // highest priority, Round Robin
#define MLFQ_Q2             2         // intermediate priority, approximate SJF
#define MLFQ_Q3             3         // lowest priority, non-preemptive FCFS
#ifndef RR_QUANTUM
#define RR_QUANTUM          5         // timer interrupts per Q1 scheduling turn
#endif
#if RR_QUANTUM <= 0 || RR_QUANTUM > 0xffffffffU
#error RR_QUANTUM must be positive and fit in quantum_ticks
#endif
#if (defined(MLFQ_QUANTUM_TEST) || defined(MLFQ_QUANTUM_TRACE) || \
     defined(MLFQ_FCFS_TRACE) || defined(MLFQ_SJF_TEST) || \
     defined(MLFQ_SJF_TRACE) || defined(MLFQ_AGING_TEST) || \
     defined(MLFQ_AGING_TRACE)) && \
    !defined(SCHEDULER_MLFQ)
#error MLFQ test and trace options require SCHEDULER_MLFQ
#endif
#define AGING_THRESHOLD     800       // RUNNABLE waiting ticks per promotion
#if AGING_THRESHOLD <= 0
#error AGING_THRESHOLD must be positive
#endif
#define DEFAULT_BURST_TIME  2
#define DEFAULT_CONFIDENCE  50        // permitted confidence range: 0..100

#define CFS_VR_SCALE 1000ULL
#define CFS_PERIOD 12U
#define CFS_MIN_GRAN 2U
#if defined(CFS_TRACE) && !defined(SCHEDULER_CFS)
#error CFS_TRACE requires SCHEDULER_CFS
#endif
