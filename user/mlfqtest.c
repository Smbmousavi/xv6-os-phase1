#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

#ifdef SCHEDULER_MLFQ
static struct pinfo procs[NPROC];

static int
expect_queue(int pid, int expected)
{
  int count = getprocs(procs, NPROC);
  for (int i = 0; i < count; i++) {
    struct pinfo *p = &procs[i];
    if (p->pid == pid) {
      printf("aging: pid %d queue %d wait %d\n",
             p->pid, p->queue, p->wait_ticks);
      return p->state == RUNNABLE && p->queue == expected;
    }
  }
  fprintf(2, "aging: pid %d missing from getprocs\n", pid);
  return 0;
}

static int
check_aging(int fd)
{
  int pid;
  if (read(fd, &pid, sizeof(pid)) != sizeof(pid))
    return 1;
  close(fd);

  if (!expect_queue(pid, 3))
    return 1;

  uint start = uptime();
  while ((uint)uptime() - start < AGING_THRESHOLD + 20)
    ;
  if (!expect_queue(pid, 2))
    return 1;

  while ((uint)uptime() - start < 2 * AGING_THRESHOLD + 20)
    ;
  return expect_queue(pid, 1) ? 0 : 1;
}

static void
sjf_worker(int channel[], char token)
{
  int self = getpid();
  int count = getprocs(procs, NPROC);
  close(channel[0]);

  for (int i = 0; i < count; i++) {
    struct pinfo *p = &procs[i];
    if (p->pid == self && p->queue == 2 && p->state == RUNNING) {
      printf("sjf: pid %d queue %d burst %d\n",
             self, p->queue, p->burst_time);
      exit(write(channel[1], &token, 1) == 1 ? 0 : 1);
    }
  }

  fprintf(2, "sjf: pid %d did not start in queue 2\n", self);
  exit(1);
}

static int
check_sjf(void)
{
  int channel[2];
  if (pipe(channel) < 0)
    return 1;

  int blocker = fork();
  if (blocker < 0)
    return 1;
  if (blocker == 0) {
    close(channel[0]);
    close(channel[1]);
    uint start = uptime();
    while ((uint)uptime() - start < AGING_THRESHOLD + 20)
      ;
    exit(0);
  }

  int longer = fork();
  if (longer < 0)
    return 1;
  if (longer == 0)
    sjf_worker(channel, 'L');

  int shorter = fork();
  if (shorter < 0)
    return 1;
  if (shorter == 0)
    sjf_worker(channel, 'S');

  close(channel[1]);
  if (setsjf(longer, 10, 100) < 0 || setsjf(shorter, 1, 100) < 0) {
    fprintf(2, "mlfqtest: setsjf failed\n");
    return 1;
  }

  printf("sjf: waiting for both workers to reach queue 2\n");
  char first = 0, second = 0;
  int passed = read(channel[0], &first, 1) == 1 &&
               read(channel[0], &second, 1) == 1 &&
               first == 'S' && second == 'L';
  close(channel[0]);

  for (int i = 0; i < 3; i++) {
    int status;
    if (wait(&status) < 0 || status != 0)
      passed = 0;
  }

  if (!passed) {
    fprintf(2, "mlfqtest: sjf FAIL\n");
    return 1;
  }
  printf("mlfqtest: sjf PASS\n");
  return 0;
}
static void
rr_worker(void)
{
  int self = getpid();
  int count = getprocs(procs, NPROC);
  for (int i = 0; i < count; i++) {
    struct pinfo *p = &procs[i];
    if (p->pid == self && p->queue == 1 && p->state == RUNNING) {
      uint start = uptime();
      while ((uint)uptime() - start < 25)
        ;
      exit(0);
    }
  }

  fprintf(2, "rr: pid %d did not start in queue 1\n", self);
  exit(1);
}

static int
check_rr(void)
{
  int blocker = fork();
  if (blocker < 0)
    return 1;
  if (blocker == 0) {
    uint start = uptime();
    while ((uint)uptime() - start < 2 * AGING_THRESHOLD + 20)
      ;
    exit(0);
  }

  int first = fork();
  if (first < 0)
    return 1;
  if (first == 0)
    rr_worker();

  int second = fork();
  if (second < 0)
    return 1;
  if (second == 0)
    rr_worker();

  printf("rr: waiting for pids %d and %d to reach queue 1\n", first, second);
  int passed = 1;
  for (int i = 0; i < 3; i++) {
    int status;
    if (wait(&status) < 0 || status != 0)
      passed = 0;
  }
  if (!passed) {
    fprintf(2, "mlfqtest: rr FAIL\n");
    return 1;
  }
  printf("mlfqtest: rr PASS\n");
  return 0;
}
struct smp_sample {
  int pid;
  uint start;
  uint end;
};

static void
smp_worker(int channel[])
{
  struct smp_sample sample;
  close(channel[0]);

  sample.pid = getpid();
  sample.start = uptime();
  do {
    sample.end = uptime();
  } while (sample.end - sample.start < 8);

  exit(write(channel[1], &sample, sizeof(sample)) == sizeof(sample) ? 0 : 1);
}

static int
check_smp(void)
{
  int channel[2];
  if (pipe(channel) < 0)
    return 1;

  int first = fork();
  if (first < 0)
    return 1;
  if (first == 0)
    smp_worker(channel);

  int second = fork();
  if (second < 0)
    return 1;
  if (second == 0)
    smp_worker(channel);

  close(channel[1]);

  struct smp_sample samples[2];
  int passed = 1;
  for (int i = 0; i < 2; i++) {
    if (read(channel[0], &samples[i], sizeof(samples[i])) != sizeof(samples[i])) {
      passed = 0;
      break;
    }
  }
  close(channel[0]);

  if (passed) {
    for (int i = 0; i < 2; i++)
      printf("smp: pid %d start %u end %u\n",
             samples[i].pid, samples[i].start, samples[i].end);

    int correct_pids = (samples[0].pid == first && samples[1].pid == second) ||
                       (samples[0].pid == second && samples[1].pid == first);
    int overlap = samples[0].start < samples[1].end &&
                  samples[1].start < samples[0].end;
    passed = correct_pids && overlap;
  }

  for (int i = 0; i < 2; i++) {
    int status;
    if (wait(&status) < 0 || status != 0)
      passed = 0;
  }

  if (!passed) {
    fprintf(2, "mlfqtest: smp FAIL\n");
    return 1;
  }
  printf("mlfqtest: smp PASS\n");
  return 0;
}
#endif

int
main(int argc, char *argv[])
{
#ifdef SCHEDULER_MLFQ
  if (argc == 2 && strcmp(argv[1], "sjf") == 0)
    return check_sjf();
  if (argc == 2 && strcmp(argv[1], "rr") == 0)
    return check_rr();
  if (argc == 2 && strcmp(argv[1], "smp") == 0)
    return check_smp();
  if (argc != 1) {
    fprintf(2, "usage: mlfqtest [sjf|rr|smp]\n");
    return 1;
  }

  int control[2];
  if (pipe(control) < 0)
    return 1;

  int blocker = fork();
  if (blocker < 0)
    return 1;
  if (blocker == 0) {
    close(control[1]);
    exit(check_aging(control[0]));
  }

  int waiter = fork();
  if (waiter < 0)
    return 1;
  if (waiter == 0)
    exit(0);

  close(control[0]);
  if (write(control[1], &waiter, sizeof(waiter)) != sizeof(waiter))
    return 1;
  close(control[1]);

  int passed = 1;
  for (int i = 0; i < 2; i++) {
    int status;
    if (wait(&status) < 0 || status != 0)
      passed = 0;
  }

  if (!passed) {
    fprintf(2, "mlfqtest: aging FAIL\n");
    return 1;
  }
  printf("mlfqtest: aging PASS\n");
  return 0;
#else
  fprintf(2, "mlfqtest: build with SCHEDULER=MLFQ\n");
  return 1;
#endif
}
