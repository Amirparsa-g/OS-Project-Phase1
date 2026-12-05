#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

#define NCHILD 3
#define POLLS 100
#define REPEATS 200
#define UNUSED_STATE 0
#define SLEEPING_STATE 2
#define ZOMBIE_STATE 5

static struct pinfo procs[NPROC];
static struct {
  uint64 before;
  struct pinfo records[NPROC];
  uint64 after;
} guarded;
static const char readonly_buf[sizeof(struct pinfo)] = "read-only destination";
static int pids[NCHILD + 1];
static int created;
static int gate[2] = {-1, -1};
static int passed, failed;

static void
check(int ok, const char *label)
{
  printf("  %s: %s\n", ok ? "PASS" : "FAIL", label);
  if (ok)
    passed++;
  else
    failed++;
}

static int
snapshot(void)
{
  int n = getprocs(procs, NPROC);
  return n > 0 && n <= NPROC ? n : -1;
}

static struct pinfo *
findpid(int n, int pid)
{
  for (int i = 0; i < n; i++)
    if (procs[i].pid == pid)
      return &procs[i];
  return 0;
}

static int
unchanged(void *buf, int len)
{
  uchar *p = buf;
  for (int i = 0; i < len; i++)
    if (p[i] != 0xa5)
      return 0;
  return 1;
}

// Poll only known children. A pipe read is their only blocking operation.
static int
awaitstate(int first, int count, int state)
{
  for (int attempt = 0; attempt < POLLS; attempt++) {
    int n = snapshot();
    int ready = n > 0;
    for (int i = first; i < first + count; i++) {
      if (pids[i] == 0)
        continue;
      struct pinfo *p = findpid(n, pids[i]);
      if (p == 0 || p->state != state)
        ready = 0;
    }
    if (ready)
      return 1;
    if (pause(1) < 0)
      break;
  }
  return 0;
}

static int
reaped(int pid)
{
  for (int i = 0; i < created; i++) {
    if (pids[i] == pid) {
      pids[i] = 0;
      return 1;
    }
  }
  return 0;
}

static void
basic(void)
{
  printf("\nTest 1: basic enumeration\n");
  int n = snapshot();
  check(n > 0, "positive count bounded by NPROC");
  int self = 0, init = 0, states = n > 0, names = n > 0;
  for (int i = 0; i < n; i++) {
    int terminated = 0;
    for (int j = 0; j < sizeof(procs[i].name); j++)
      if (procs[i].name[j] == 0)
        terminated = 1;
    if (!terminated)
      names = 0;
    if (procs[i].state == UNUSED_STATE)
      states = 0;
    if (procs[i].pid == getpid())
      self = 1;
    if (terminated && strcmp(procs[i].name, "init") == 0 && procs[i].ppid == 0)
      init = 1;
  }
  check(self, "caller PID is present");
  check(init, "init is present with PPID 0");
  check(states, "no UNUSED records");
  check(names, "all names are null-terminated");
}

static void
family(void)
{
  printf("\nTest 2: parent-child relationships\n");
  if (pipe(gate) == 0) {
    for (int i = 0; i < NCHILD; i++) {
      int pid = fork();
      if (pid < 0)
        break;
      if (pid == 0) {
        char byte;
        close(gate[1]);
        // Parent keeps the writer open until testing finishes; EOF releases us.
        int n = read(gate[0], &byte, 1);
        close(gate[0]);
        exit(n == 0 ? 0 : 1);
      }
      pids[created++] = pid;
    }
    close(gate[0]);
    gate[0] = -1;
  }
  check(created == NCHILD, "three children created behind a pipe gate");
  printf("  parent PID %d; child PIDs:", getpid());
  int n = snapshot();
  int ok = created == NCHILD && n > 0;
  for (int i = 0; i < created; i++) {
    printf(" %d", pids[i]);
    struct pinfo *p = findpid(n, pids[i]);
    if (p == 0 || p->ppid != getpid())
      ok = 0;
  }
  printf("\n");
  check(ok, "each child PID has the correct PPID");

  printf("\nTest 3: sleeping children\n");
  int sleeping = created == NCHILD && awaitstate(0, NCHILD, SLEEPING_STATE);
  check(sleeping, "all three children observed SLEEPING on the pipe");

  printf("\nIntegration: ps with live test children\n");
  if (!sleeping) {
    check(0, "ps demonstration requires three sleeping children");
    return;
  }
  printf("  --- ps listing begins (match child PIDs above) ---\n");
  int pid = fork();
  if (pid == 0) {
    close(gate[1]);
    char *args[] = {"ps", 0};
    exec("ps", args);
    fprintf(2, "getprocstest: exec ps failed\n");
    exit(1);
  }
  int okps = 0;
  if (pid > 0) {
    int index = created;
    pids[created++] = pid;
    int ended = awaitstate(index, 1, ZOMBIE_STATE);
    if (!ended)
      kill(pid);
    int status = -1;
    int got = wait(&status);
    reaped(got);
    okps = ended && got == pid && status == 0;
  }
  printf("  --- ps listing ends ---\n");
  check(okps, "fork/exec/wait ps completed successfully");
}

static void
limits(void)
{
  printf("\nTest 4: small max values and buffer guards\n");
  for (int max = 1; max <= 2; max++) {
    memset(&guarded, 0xa5, sizeof(guarded));
    int n = getprocs(guarded.records, max);
    int tail = max * sizeof(struct pinfo);
    printf("  max = %d\n", max);
    check(n > 0 && n <= max, "count respects requested capacity");
    check(unchanged(&guarded.before, sizeof(guarded.before)) &&
            unchanged((char *)guarded.records + tail,
                      sizeof(guarded.records) - tail) &&
            unchanged(&guarded.after, sizeof(guarded.after)),
          "storage before and beyond requested capacity is unchanged");
  }

  printf("\nTest 5: large max values\n");
  int maxima[] = {NPROC, NPROC + 1, 2147483647};
  for (int i = 0; i < sizeof(maxima) / sizeof(maxima[0]); i++) {
    memset(&guarded, 0xa5, sizeof(guarded));
    int n = getprocs(guarded.records, maxima[i]);
    printf("  max = %d\n", maxima[i]);
    check(n > 0 && n <= NPROC, "count is bounded by NPROC");
    check(unchanged(&guarded.before, sizeof(guarded.before)) &&
            unchanged(&guarded.after, sizeof(guarded.after)),
          "NPROC buffer guards are unchanged");
  }
}

static void
invalid(void)
{
  printf("\nTest 6: invalid arguments\n");
  check(getprocs(0, NPROC) == -1, "null buffer rejected");
  check(getprocs(procs, 0) == -1, "max = 0 rejected");
  check(getprocs(procs, -1) == -1, "negative max rejected");
  check(getprocs((struct pinfo *)~(uint64)0, 1) == -1,
        "invalid high address rejected");
  char *top = sbrk(0);
  if (top == SBRK_ERROR || (uint64)top < sizeof(struct pinfo)) {
    check(0, "could not obtain logical memory boundary");
  } else {
    check(getprocs((struct pinfo *)top, 1) == -1,
          "destination at logical size rejected");
    check(getprocs((struct pinfo *)(top - sizeof(struct pinfo) + 1), 1) == -1,
          "record extending one byte beyond logical size rejected");
  }
  check(getprocs((struct pinfo *)readonly_buf, 1) == -1,
        "read-only destination rejected");
}

static void
repeat_and_cleanup(void)
{
  printf("\nTest 7: repeatability and resource cleanup\n");
  int ok = 1;
  for (int i = 0; i < REPEATS; i++) {
    if (snapshot() < 0 || getprocs((struct pinfo *)readonly_buf, 1) != -1) {
      ok = 0;
      break;
    }
  }
  check(ok, "200 successful calls interleaved with 200 copyout failures");

  // Closing the last writer releases every pipe reader, including on failure.
  for (int i = 0; i < 2; i++) {
    if (gate[i] >= 0) {
      close(gate[i]);
      gate[i] = -1;
    }
  }
  int graceful = awaitstate(0, created, ZOMBIE_STATE);
  int remaining = 0;
  for (int i = 0; i < created; i++) {
    if (pids[i] > 0) {
      remaining++;
      // Kill wakes a blocked child if graceful shutdown timed out.
      if (!graceful)
        kill(pids[i]);
    }
  }
  ok = graceful;
  // Only wait after releasing the pipe gate (or killing on timeout).
  for (int i = 0; i < remaining; i++) {
    int status = -1;
    int pid = wait(&status);
    if (pid < 0) {
      ok = 0;
      break;
    }
    if (!reaped(pid) || status != 0)
      ok = 0;
  }
  for (int i = 0; i < created; i++)
    if (pids[i] != 0)
      ok = 0;
  check(ok, "pipe descriptors closed and all created children reaped cleanly");
  check(snapshot() > 0, "getprocs still works after cleanup");
}

int
main(void)
{
  printf("getprocstest: getprocs and ps runtime tests\n");
  basic();
  family();
  limits();
  invalid();
  repeat_and_cleanup();
  printf("\nTests passed: %d\nTests failed: %d\nOverall: %s\n", passed, failed,
         failed == 0 ? "PASS" : "FAIL");
  exit(failed == 0 ? 0 : 1);
}
