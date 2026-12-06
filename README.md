# xv6-riscv: Operating Systems Phase 1

## 1. Project overview

This university project extends MIT xv6-riscv with a process-information syscall,
a user-space `ps` command, a three-level Multi-Level Feedback Queue (MLFQ)
scheduler, and a simplified Completely Fair Scheduler (CFS) bonus implementation.
The original Round Robin (RR) scheduling policy remains the default.

MLFQ combines FIFO-based Round Robin, probabilistic Shortest Job First (SJF),
non-preemptive First Come First Served (FCFS), and aging to mitigate starvation.
CFS uses weighted virtual runtime and weighted execution slices. Dedicated tests
cover single-core scheduling and three-core correctness.

The documented implementation is commit `fd54727`, based on upstream commit
`fa2ddcb`. Technical descriptions were checked against the source. Results below
are historical manual QEMU observations, not newly executed tests.

## 2. Prerequisites

Use a Linux terminal, including an Ubuntu terminal under WSL2. Run all host
commands from the repository root, where `Makefile` is located.

Required tools:

- A RISC-V 64-bit GCC/binutils toolchain supporting `rv64gc`. The Makefile detects
  common prefixes such as `riscv64-linux-gnu-` and `riscv64-unknown-elf-`.
- A native C compiler (`gcc`) for the filesystem-image utility.
- GNU Make, Git, Perl, `bc`, and standard Unix shell utilities.
- `qemu-system-riscv64`, version 7.2 or later.

The tools must be available on `PATH` in the Linux/WSL environment. If automatic
toolchain detection fails, pass the installed prefix using `TOOLPREFIX`, for
example `TOOLPREFIX=riscv64-linux-gnu-`. `clang-format` is needed only for the
repository's formatting target and formatting CI check.

## 3. Build and execution

**Run `make clean` whenever changing scheduler, Q1 quantum, or diagnostic/trace
flags.** Make does not track changes in these command-line options as object-file
dependencies. Existing ignored artifacts may belong to a different configuration.
Cleaning also recreates `fs.img`, discarding files created inside the old image.

Only `RR`, `MLFQ`, and `CFS` are accepted scheduler selections. Omitting
`SCHEDULER` selects RR. The default QEMU CPU count is three; commands below set it
explicitly. Changing only `CPUS` does not require recompilation.

### Default RR, single core

```sh
make clean
make -j4 kernel/kernel fs.img
make CPUS=1 qemu
```

After exiting, run the same RR build with three cores:

```sh
make CPUS=3 qemu
```

### MLFQ, single core

```sh
make clean
make -j4 SCHEDULER=MLFQ kernel/kernel fs.img
make SCHEDULER=MLFQ CPUS=1 qemu
```

After exiting, run the same MLFQ build with three cores:

```sh
make SCHEDULER=MLFQ CPUS=3 qemu
```

### CFS, single core

```sh
make clean
make -j4 SCHEDULER=CFS kernel/kernel fs.img
make SCHEDULER=CFS CPUS=1 qemu
```

After exiting, run the same CFS build with three cores:

```sh
make SCHEDULER=CFS CPUS=3 qemu
```

Exit QEMU by pressing **Ctrl+A**, releasing the keys, and then pressing **X**.
Exit before starting another QEMU instance against the same filesystem image.

## 4. `getprocs` and `ps`

The user interface is:

```c
int getprocs(struct pinfo *buf, int max);
```

`kernel/pinfo.h` defines the shared kernel/user structure:

```c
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
```

The RV64 ABI size is **56 bytes**, including alignment padding. With `NPROC=64`,
the maximum snapshot uses 3,584 bytes and fits in one allocated kernel page;
a compile-time assertion checks this bound.

The syscall copies up to `min(max, NPROC)` non-UNUSED entries and returns the
number copied. It returns `-1` for a null buffer, nonpositive capacity, allocation
failure, an invalid destination range, or copyout failure. A process without a
parent has PPID 0. Names are null-terminated.

The kernel obtains the user address with `argaddr`, stages records in a zeroed
page, and uses overflow-safe range checks and `copyout`. It never directly
dereferences the user buffer. Parent relationships use `wait_lock`; process
fields use `p->lock`. These locks are released before copyout, and staging memory
is freed on success and failure. Copyout failure can leave a partially written
user buffer.

The listing is **not an atomic system-wide snapshot**: processes can change state
between observations. MLFQ metadata is observed under the same process lock.

Inside xv6:

```text
ps
```

All modes display `PID`, `PPID`, `STATE`, `SIZE`, and `NAME`. MLFQ additionally
displays `QUEUE`, `WAIT`, `BURST`, and `CONF`. States are uppercase names with an
`UNKNOWN` fallback. `ps` uses one syscall and a static buffer, prints sizes with
`%lu`, and avoids unsupported printf field-width formatting. CFS metadata is
available through `procdump`, not additional `ps` columns.

## 5. MLFQ implementation

| Queue | Policy |
| --- | --- |
| Q1 | FIFO-based Round Robin |
| Q2 | Probabilistic SJF |
| Q3 | Non-preemptive FCFS |

At each dispatch, Q1 has priority over Q2, and Q2 over Q3. RUNNABLE publication,
queue changes, selection, and claiming synchronize through the MLFQ selection
lock. Candidates are revalidated before becoming RUNNING.

### Initialization and Q1

Init and the actual initial shell start in Q1. Ordinary forked processes start
in Q3 with burst estimate **2** and confidence **50**. Ordinary exec preserves
priority; the initial-shell exception is limited to init's child executing its
first successful image as `sh`. Allocation and freeing clear scheduler metadata.

Q1 uses FIFO admission tickets. Enqueue, wakeup, and quantum-expiration reentry
place a process behind already-waiting peers. A process may receive another turn
when no eligible peer is waiting. Each dispatch receives a fresh quantum.

The default quantum is **5 local CPU timer interrupts**. A positive 32-bit
`RR_QUANTUM` override changes Q1's quantum, not the original RR policy. Example:

```sh
make clean
make -j4 SCHEDULER=MLFQ RR_QUANTUM=7 kernel/kernel fs.img
make SCHEDULER=MLFQ RR_QUANTUM=7 CPUS=1 qemu
```

### Q2 and Q3

Q2 sorts RUNNABLE candidates by ascending `burst_time`, breaking ties by PID.
It draws values from the synchronized 32-bit LCG:

```text
state = (1664525 * state + 1013904223) mod 2^32
random_value = state mod 100
accept when random_value <= confidence
```

The comparison is inclusive: confidence 0 can accept random value 0. The final
candidate is selected unconditionally without consuming a random draw. Q2 yields
on each delivered local timer interrupt; burst estimates affect selection rather
than defining a non-preemptive execution length.

Q3 uses the latest queue-entry timestamp from `r_time()`, with smaller PID breaking
timestamp ties. Wakeup and reentry refresh that timestamp. Timer interrupts still
update the clock and process wakeups, but do not cause Q3 to yield.

### Aging and priority semantics

Only RUNNABLE waiting time contributes to aging:

- Q3 promotes to Q2 after **800 global ticks**.
- A further **800 RUNNABLE waiting ticks** are required for Q2 to promote to Q1.
- There is no demotion or promotion above Q1, and no double promotion from one
  waiting interval.
- Admission/reentry, dispatch, and promotion reset waiting metadata. Dispatch
  starts a fresh quantum; promotion also resets quantum metadata and refreshes
  queue-entry time and FIFO ordering. Burst/confidence values are preserved.
- RUNNING, SLEEPING, USED, ZOMBIE, and UNUSED time does not accumulate waiting.

CPU 0 updates aging once per global tick before tick wakeups. Other CPUs do not
repeat the process-table aging update, so three CPUs do not triple waiting time.
Unsigned tick differences handle wraparound, and waiting totals saturate.
Hardware queue-entry timestamps and global waiting ticks are separate units.

Strict priority applies **at dispatch boundaries**, not through asynchronous
cross-queue preemption. An already-running Q3 process keeps the CPU until it
blocks, exits, or otherwise yields. Aging mitigates waiting but cannot guarantee
immediate service while such a process runs indefinitely on the only CPU.

## 6. Bonus CFS implementation

CFS supports nice values **-20 through 19**. Each new process defaults to nice
**0** and weight **1024**. The complete 40-entry integer table is in
`kernel/cfs.c`; representative weights are:

| Nice | Weight |
| ---: | ---: |
| -20 | 88761 |
| -5 | 3121 |
| 0 | 1024 |
| 5 | 335 |
| 10 | 110 |
| 19 | 15 |

A linear scan selects the RUNNABLE process with the smallest vruntime, breaking
ties by smaller PID. Already-RUNNING processes cannot be selected again.

### Fixed-point accounting

The mathematical update is:

```text
vruntime += delta_ticks * 1024 / weight
scaled_vruntime += delta_ticks * 1024 * 1000 / weight
```

The stored scale is **1000**. Each relevant local timer interrupt contributes
one execution tick for its RUNNING process, using:

```text
numerator = 1024 * 1000 + previous_remainder
increment = floor(numerator / weight)
remainder = numerator mod weight
scaled_vruntime = saturating_add(scaled_vruntime, increment)
```

Carrying the remainder avoids cumulative truncation loss while weight is fixed.
Arithmetic uses wide unsigned values; vruntime saturates at `UINT64_MAX` instead
of wrapping. Sleeping and runnable waiting time are not execution ticks, and
other CPUs do not charge the same process. Ordinary exec preserves vruntime.

### Weighted slices and admission floor

With scheduling period `L=12` ticks and minimum granularity `min_gran=2` ticks:

```text
total_weight = sum(weight of all RUNNABLE or RUNNING processes)
slice_i = max(2, floor(12 * weight_i / total_weight))
```

The denominator includes RUNNING processes across all CPUs as well as RUNNABLE
peers, and excludes sleepers. For weights 1024, 1024, and 335, total weight is
2383 and assigned slices are **5, 5, and 2 ticks**. This example is verified from
the source arithmetic. Runtime tests verify expiration at assigned slices; they
do not independently establish every weighted-slice calculation.

Consumed-slice ticks reset at dispatch. Reaching the assigned slice causes a
yield. A slice remains fixed for that turn and is recalculated at the next
dispatch; the timer frequency is unchanged.

A monotonic minimum-vruntime floor is derived from RUNNABLE or RUNNING processes.
On startup, fork admission, ordinary wakeup, and kill-induced wakeup:

```text
vruntime = max(current_vruntime, min_vruntime)
```

An empty workload retains its last floor, initially zero. This prevents new or
long-sleeping processes from gaining an unfair historical advantage. Ordinary
yield preserves accumulated vruntime.

### `setnice` and process diagnostics

```c
int setnice(int pid, int nice);
```

`setnice` returns 0 on success and `-1` for an invalid/nonpositive PID, a zombie,
or nice outside -20..19. It changes nice and weight together without resetting
accumulated vruntime. A successful call clears the fractional remainder, losing
less than one scaled unit. Subsequent accounting uses the new weight; the next
dispatch recalculates the slice. In RR and MLFQ, nice/weight are metadata only.

Press **Ctrl+P** inside xv6 to invoke `procdump`. CFS adds nice and raw scaled
vruntime; RR and MLFQ retain their existing output. This emergency dump is
deliberately unlocked and may show approximate concurrent observations.

CFS uses a shared eligible workload and supports simultaneous execution on
multiple CPUs. Single-core proportional-share expectations do not directly apply
when workers can occupy separate CPUs.

## 7. Concurrency and synchronization

For paths requiring scheduler-selection synchronization, the reviewed order is:

```text
tickslock / wait_lock / wakeup caller's device-or-channel lock
    -> active scheduler-selection lock
        -> one process lock
```

Scans hold one process lock at a time. MLFQ synchronizes READY publication and
queue changes with selection. CFS additionally synchronizes eligible-state
changes, vruntime accounting, and weight changes. A candidate is revalidated and
claimed RUNNING under its process lock before another CPU can dispatch it.

Selection locks are released before `sched()`/`swtch()`, preserving xv6's required
process-lock handoff. They do not serialize entire process execution. No selection
lock is held during allocation, diagnostic copyout, or trace printing. Diagnostic
copyout and trace printing also occur without process locks. `getprocs` separately
follows `wait_lock -> p->lock` and releases both before copyout.

MLFQ local quantum accounting uses the current process lock; global aging uses
CPU 0's clock path. CFS local timer accounting uses selection and process locks.
The user/kernel trap paths account each relevant timer interrupt once, avoiding
double charging across a syscall and a nested kernel timer interrupt.

These conclusions come from source inspection and targeted tests, not a formal
proof of deadlock freedom or race freedom.

## 8. Test instructions

Host commands below build the kernel and filesystem; commands in the following
`text` blocks run at the xv6 shell prompt. Exit QEMU before switching builds.
Historical counts use the default five-tick Q1 quantum.

### Process information and `ps`

In any normal scheduler build:

```text
getprocstest
ps
```

`getprocstest` checks enumeration, parent relationships, sleeping children,
capacity limits, invalid destinations, buffer guards, repetition, cleanup, and
successful fork/exec/wait integration with `ps`. It does not parse every output
column automatically.

### MLFQ single-core tests

This configuration enables the three test interfaces without trace output:

```sh
make clean
make -j4 SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1 MLFQ_SJF_TEST=1 MLFQ_AGING_TEST=1 kernel/kernel fs.img
make SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1 MLFQ_SJF_TEST=1 MLFQ_AGING_TEST=1 CPUS=1 qemu
```

```text
getprocstest
ps
rrtest
fcfstest single
sjftest single
mlfqtest
```

Run each experiment sequentially, without background workloads. `sjftest` uses
controlled LCG seeds and should run alone. **The real aging test in `mlfqtest`
must run alone and takes approximately 160 seconds for its two waiting intervals,
plus setup and other checks.** It uses production aging logic, not injected
waiting counters. Its Q1 controller avoids starvation, and three Q1 load workers
keep the low-priority target genuinely waiting.

`rrtest` reports workload/cleanup success; its PASS alone does not assert quantum
lengths. `mlfqtest` checks actual dispatch records, FIFO fairness with four Q1
workers, and completed quantum lengths. Use the trace configuration below to
inspect `rrtest` expiration lengths directly.

### MLFQ three-core tests

After exiting the single-core session, reuse the same build:

```sh
make SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1 MLFQ_SJF_TEST=1 MLFQ_AGING_TEST=1 CPUS=3 qemu
```

```text
rrtest
fcfstest multi
sjftest multi
mlfqtest
```

Multi-core FCFS allows overlapping bursts. Multi-core SJF verifies actual
concurrent selection/completion but intentionally omits the deterministic branch
assertions used in single-core mode. MLFQ's four-worker fairness case has more
workers than the three CPUs.

### CFS single-core tests

```sh
make clean
make -j4 SCHEDULER=CFS CFS_TEST=1 kernel/kernel fs.img
make SCHEDULER=CFS CFS_TEST=1 CPUS=1 qemu
```

```text
cfstest single
getprocstest
ps
```

`cfstest single` synchronizes nice-0 and nice-5 CPU-bound children around a common
300-tick uptime measurement window (approximately 30 seconds, plus setup). The
volatile workload prevents its removal by optimization. Children report PID,
configured nice/weight, operations, and observed elapsed ticks. With `CFS_TEST=1`,
the test also checks defaults, valid/invalid requests, actual minimum-vruntime/PID
selection, assigned-slice expiration, sleeping accounting, wakeup clamping, and
child/descriptor cleanup.

### CFS three-core correctness

After exiting, reuse the CFS diagnostic build:

```sh
make SCHEDULER=CFS CFS_TEST=1 CPUS=3 qemu
```

```text
cfstest multi
```

This case uses four workers on three CPUs. It checks correctness and completion
without requiring the single-core throughput ratio.

### Equivalent RR comparison

```sh
make clean
make -j4 SCHEDULER=RR CFS_TEST=1 kernel/kernel fs.img
make SCHEDULER=RR CFS_TEST=1 CPUS=1 qemu
```

```text
cfstest single
```

The workload is the same, but nice does not affect RR scheduling. The empirical
ratio tolerance is 0.70..1.40 for RR and 2.00..4.30 for single-core CFS. These are
performance tolerances, separate from mathematical invariant checks.

### Optional diagnostics and traces

Every flag below defaults to **0** and accepts 0 or 1. MLFQ flags require
`SCHEDULER=MLFQ`; `CFS_TRACE` requires CFS. `CFS_TEST` supplies read-only metadata
diagnostics and is used by the CFS and RR comparison configurations.

| Flag | Purpose |
| --- | --- |
| `MLFQ_QUANTUM_TEST` | Test-only caller promotion to Q1 for `rrtest` |
| `MLFQ_QUANTUM_TRACE` | Completed Q1 turns and expiration lengths |
| `MLFQ_FCFS_TRACE` | Q3 dispatch and turn-end records |
| `MLFQ_SJF_TEST` | SJF configuration, deterministic seeds, and observations |
| `MLFQ_SJF_TRACE` | SJF candidates, draws, and selected PID |
| `MLFQ_AGING_TEST` | Controlled integration setup and actual scheduler observations |
| `MLFQ_AGING_TRACE` | Bounded dispatch and promotion records |
| `CFS_TEST` | Read-only process/accounting and selection diagnostics |
| `CFS_TRACE` | Bounded dispatch, expiration, and admission records |

For direct Q1 quantum trace inspection:

```sh
make clean
make -j4 SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1 MLFQ_QUANTUM_TRACE=1 kernel/kernel fs.img
make SCHEDULER=MLFQ MLFQ_QUANTUM_TEST=1 MLFQ_QUANTUM_TRACE=1 CPUS=1 qemu
```

```text
rrtest
```

At the default quantum, full-turn records should contain `ticks=5`, `limit=5`,
and `event=expire`. Early blocking can produce shorter turns legitimately.

To add another trace, include its flag consistently on the build and QEMU
commands after a clean rebuild. For example, add `MLFQ_AGING_TRACE=1` to the MLFQ
integration configuration or `CFS_TRACE=1` to the CFS configuration. Prefer traces
off for throughput measurements. Trace output is deferred and may print out of
order across CPUs; use event/decision identifiers where provided rather than
console order. Trace budgets/rings are bounded and do not promise a complete log.

Test-only syscall numbers are 24 (`rrtest_q1`), 25 (`sjfdiag`), 26 (`mlfqdiag`),
and 28 (`cfsinfo`). Their interfaces are absent unless enabled. Normal `getprocs`
and `setnice` use numbers 23 and 27. `fcfstest` works in normal MLFQ builds;
`rrtest`, `sjftest`, and `mlfqtest` report their required flags when disabled.
`cfstest` can benchmark normal CFS/RR builds but needs `CFS_TEST=1` for the extra
metadata/invariant checks.

Return to a production build with no diagnostic flags, for example:

```sh
make clean
make -j4 SCHEDULER=MLFQ kernel/kernel fs.img
```

## 9. Historical test results

These results were manually observed in earlier QEMU sessions. They were not
rerun when preparing this documentation.

| Test | Passed | Failed |
| --- | ---: | ---: |
| getprocstest | 29 | 0 |
| FCFS single-core | 20 | 0 |
| FCFS three-core | 14 | 0 |
| SJF single-core | 20 | 0 |
| SJF three-core | 20 | 0 |
| MLFQ single-core | 17 | 0 |
| MLFQ three-core | 16 | 0 |
| CFS single-core | 10 | 0 |
| RR comparison | 7 | 0 |
| CFS three-core | 9 | 0 |

Round Robin quantum tests also passed, with expiration traces showing five
ticks. No numeric assertion count is assigned to `rrtest`.

## 10. Historical aging results

The recorded target was PID 14 in each experiment:

| Configuration | Q3 to Q2 tick | Q2 to Q1 tick | Interval |
| --- | ---: | ---: | ---: |
| Single-core | 988 | 1788 | 800 |
| Three-core | 963 | 1763 | 800 |

The interval between promotions was exactly **800 global ticks** in both
configurations. The integration test separately checks the first interval from
its admission tick, waiting resets, refreshed entry metadata, and the absence of
an intervening low-priority dispatch.

## 11. Historical CFS and RR comparison

Operation counts are empirical proxies for CPU share, **not direct measurements
of CPU utilization**. The benchmark reports a truncated two-decimal ratio.

### Single-core measurements

| Scheduler | Nice | Weight | Completed operations |
| --- | ---: | ---: | ---: |
| CFS | 0 | 1024 | 6,710,380,000 |
| CFS | 5 | 335 | 2,167,710,000 |
| RR | 0 | 1024 | 4,542,800,000 |
| RR | 5 | 335 | 4,573,930,000 |

CFS reported **3.09**, close to the theoretical weight ratio
`1024 / 335 = 3.0567...`, approximately **3.06**. RR reported **0.99**, close to its
expected equal-share ratio **1.00** despite the different nice values.

### Three-core CFS measurements

| PID | Nice | Weight | Completed operations |
| ---: | ---: | ---: | ---: |
| 6 | 0 | 1024 | 8,427,770,000 |
| 4 | 0 | 1024 | 8,399,120,000 |
| 7 | 5 | 335 | 4,217,690,000 |
| 5 | 5 | 335 | 4,204,560,000 |

Four workers share three CPUs, and any one worker can execute on only one CPU at
a time. Two higher-weight workers can occupy two CPUs while the lower-weight
workers share the remaining capacity. The single-core theoretical ratio is
therefore not required; overlapping execution and completion order are valid.

## 12. Project file structure

The original xv6 layout is retained. Relevant added or modified files are:

| Files | Role |
| --- | --- |
| `Makefile` | Scheduler/diagnostic selection and user-program registration |
| `kernel/proc.c`, `kernel/proc.h` | Process observations, lifecycle metadata, MLFQ, scheduler dispatch |
| `kernel/cfs.c` | CFS selection, weight table, accounting, slices, floor, and `setnice` |
| `kernel/param.h` | Queue constants, quantum, aging, and CFS parameters |
| `kernel/trap.c` | Local timer accounting and CPU 0 aging integration |
| `kernel/exec.c` | Synchronized observations and initial-shell queue exception |
| `kernel/pinfo.h` | Shared 56-byte process-information ABI |
| `kernel/defs.h`, `kernel/syscall.h`, `kernel/syscall.c`, `kernel/sysproc.c` | Kernel interfaces and syscall registration/handlers |
| `kernel/sjfdiag.h`, `kernel/mlfqdiag.h`, `kernel/cfsinfo.h` | Optional diagnostic interfaces |
| `user/user.h`, `user/usys.pl` | User declarations and generated syscall stubs |
| `user/ps.c` | Process table command |
| `user/getprocstest.c` | Process-information and `ps` integration tests |
| `user/rrtest.c` | Q1 workload, early blocking, and cleanup test |
| `user/fcfstest.c` | FCFS enqueue/reentry order and multi-core tests |
| `user/sjftest.c` | SJF ordering, confidence branches, ties, and LCG tests |
| `user/mlfqtest.c` | Integrated priority, FIFO fairness, and real aging tests |
| `user/cfstest.c` | CFS/RR CPU-share comparison and optional invariant checks |

All seven project user programs are included through `UPROGS`. This host-side
`README.md` supplements the preserved upstream `README`; the unchanged Makefile
continues to copy the upstream `README` into `fs.img`.

## 13. Known limitations

- Process snapshots and the unlocked emergency `procdump` are not atomic
  system-wide observations.
- MLFQ priority is enforced at dispatch boundaries. Non-preemptive Q3 execution
  can delay a higher-priority arrival, including an aged process.
- Scheduler/quantum/diagnostic flag changes require clean rebuilds. Ignored local
  artifacts are not evidence of the configuration selected by a later command.
- CFS tests check assigned-slice expiration and slice bounds; they do not
  independently prove every weighted-slice formula evaluation. The 5/5/2 example
  is source-verified arithmetic. Tests check vruntime monotonicity rather than
  every exact per-tick numerical increment.
- CFS slices remain fixed until the next dispatch. Accounting samples delivered
  local timer interrupts, rather than measuring continuous CPU utilization.
- Throughput varies with emulator/host conditions, setup, timer granularity, and
  tracing. Empirical ratio tolerances are not mathematical proofs of fairness.
- Multi-core FCFS/SJF tests intentionally make fewer ordering assertions than
  their single-core counterparts. `rrtest` PASS alone is a workload/cleanup result.
- Process-table scans and shared selection locks trade scalability for a simple
  implementation suitable for xv6's bounded process table.
- Tick differences handle wraparound and waiting counters saturate. FIFO ticket
  ordering assumes live tickets are separated by fewer than `2^63` admissions;
  eventual CFS vruntime saturation would lose ordering precision.
- Source inspection and targeted tests do not exhaustively verify all concurrent
  interleavings, failure paths, or worst-case stack usage.
- The original assignment specification is unavailable in the workspace; complete
  compliance with requirements outside the supplied project instructions cannot
  be certified from this repository alone.

## 14. Attribution

This project is based on [MIT xv6-riscv](https://github.com/mit-pdos/xv6-riscv),
a teaching operating system inspired by Unix Version 6. The original upstream
[README](README) and [LICENSE](LICENSE), including the MIT copyright and permission
notice, are preserved unchanged. See `LICENSE` for the applicable licensing terms.
