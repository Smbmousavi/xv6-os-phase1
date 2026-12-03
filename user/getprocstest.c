#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

#define CHILDREN 3

static struct pinfo procs[NPROC + 4];

static void
check(int ok, const char *message)
{
  if (!ok) {
    fprintf(2, "getprocstest: %s\n", message);
    exit(1);
  }
}

int
main(void)
{
  int gate[2];
  int children[CHILDREN];
  int parent = getpid();

  check(getprocs(0, 0) == 0, "max=0 should return 0");
  check(getprocs(procs, -1) == -1, "negative max should fail");
  check(getprocs(0, 1) == -1, "null buffer should fail");

  procs[1].pid = -1;
  check(getprocs(procs, 1) == 1, "max=1 should return one record");
  check(procs[1].pid == -1, "getprocs wrote past max");
  check(pipe(gate) == 0, "pipe failed");

  for (int i = 0; i < CHILDREN; i++) {
    int pid = fork();
    check(pid >= 0, "fork failed");
    if (pid == 0) {
      char byte;
      close(gate[1]);
      exit(read(gate[0], &byte, 1) == 0 ? 0 : 1);
    }
    children[i] = pid;
  }
  close(gate[0]);

  int sleeping = 0;
  for (int attempt = 0; attempt < 50 && sleeping != CHILDREN; attempt++) {
    int count = getprocs(procs, NPROC + 4);
    check(count > 1 && count <= NPROC, "unexpected count for a large max");

    sleeping = 0;
    for (int i = 0; i < count; i++) {
      if (procs[i].pid == 1)
        check(procs[i].ppid == 0, "init should have PPID 0");

      for (int j = 0; j < CHILDREN; j++) {
        if (procs[i].pid == children[j]) {
          check(procs[i].ppid == parent, "incorrect child PPID");
          if (procs[i].state == SLEEPING)
            sleeping++;
        }
      }
    }
    if (sleeping != CHILDREN)
      pause(1);
  }
  check(sleeping == CHILDREN, "children did not reach SLEEPING");

  int ps = fork();
  check(ps >= 0, "could not fork ps");
  if (ps == 0) {
    char *args[] = {"ps", 0};
    close(gate[1]);
    exec("ps", args);
    exit(1);
  }

  int status;
  check(wait(&status) == ps && status == 0, "ps failed");
  close(gate[1]);

  for (int i = 0; i < CHILDREN; i++)
    check(wait(&status) > 0 && status == 0, "child failed");

  printf("getprocstest: PASS\n");
  return 0;
}
