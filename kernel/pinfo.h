#ifndef XV6_PINFO_H
#define XV6_PINFO_H

enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE };

struct pinfo {
  int pid;
  int ppid;
  int state;
  uint64 sz;
  char name[16];
#ifdef SCHEDULER_MLFQ
  int queue;
  int wait_ticks;
  int burst_time;
  int confidence;
#endif
};

#endif
