#include "kernel/types.h"
#include "user/user.h"

static int
check_setnice(void)
{
  int pid = getpid();

  if (setnice(0, 0) != -1 || setnice(2147483647, 0) != -1 ||
      setnice(pid, -21) != -1 || setnice(pid, 20) != -1 ||
      setnice(pid, -20) != 0 || setnice(pid, 19) != 0 ||
      setnice(pid, 0) != 0) {
    fprintf(2, "cfstest: setnice FAIL\n");
    return 1;
  }

  printf("cfstest: setnice PASS\n");
  return 0;
}

struct run_window {
  uint start;
  uint end;
};

struct run_sample {
  int nice;
  uint64 count;
};

static void
run_worker(int gate[], int results[], int nice)
{
  struct run_window window;
  close(gate[1]);
  close(results[0]);

  if (read(gate[0], &window, sizeof(window)) != sizeof(window))
    exit(1);
  close(gate[0]);

  while ((int)(window.start - (uint)uptime()) > 0)
    pause(1);

  volatile uint64 count = 0;
  while ((int)(window.end - (uint)uptime()) > 0) {
    for (int i = 0; i < 2048; i++)
      count++;
  }

  struct run_sample sample = {.nice = nice, .count = count};
  exit(write(results[1], &sample, sizeof(sample)) == sizeof(sample) ? 0 : 1);
}

int
main(void)
{
  if (check_setnice() != 0)
    return 1;

  int gate[2], results[2];
  if (pipe(gate) < 0 || pipe(results) < 0)
    return 1;

  int normal_pid = fork();
  if (normal_pid < 0)
    return 1;
  if (normal_pid == 0)
    run_worker(gate, results, 0);

  int low_pid = fork();
  if (low_pid < 0)
    return 1;
  if (low_pid == 0)
    run_worker(gate, results, 5);

  close(gate[0]);
  close(results[1]);

  if (setnice(normal_pid, 0) < 0 || setnice(low_pid, 5) < 0)
    return 1;

  uint start = (uint)uptime() + 8;
  struct run_window windows[2] = {{start, start + 240}, {start, start + 240}};
  if (write(gate[1], windows, sizeof(windows)) != sizeof(windows))
    return 1;
  close(gate[1]);

  uint64 normal = 0, low = 0;
  int passed = 1;
  for (int i = 0; i < 2; i++) {
    struct run_sample sample;
    if (read(results[0], &sample, sizeof(sample)) != sizeof(sample)) {
      passed = 0;
      break;
    }
    if (sample.nice == 0)
      normal = sample.count;
    else if (sample.nice == 5)
      low = sample.count;
  }
  close(results[0]);

  for (int i = 0; i < 2; i++) {
    int status;
    if (wait(&status) < 0 || status != 0)
      passed = 0;
  }

  if (!passed || normal == 0 || low == 0) {
    fprintf(2, "cfstest: worker FAIL\n");
    return 1;
  }

  uint64 ratio = normal * 100 / low;
  printf("nice 0: %lu iterations\n", normal);
  printf("nice 5: %lu iterations\n", low);
  printf("nice0/nice5 x100: %lu\n", ratio);

#ifdef SCHEDULER_CFS
  passed = ratio >= 240 && ratio <= 380;
#else
  passed = ratio >= 80 && ratio <= 125;
#endif
  printf("cfstest: share %s\n", passed ? "PASS" : "FAIL");
  return passed ? 0 : 1;
}
