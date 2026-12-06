#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "pinfo.h"

#ifdef SCHEDULER_MLFQ
#define RR_QUEUE 1
#define SJF_QUEUE 2
#define FCFS_QUEUE 3
#define RR_QUANTUM 5

static struct spinlock mlfq_lock;
static int rr_next;
static uint64 scheduler_ticks;
static uint64 enqueue_order;
#endif

#define CFS_MIN_NICE (-20)
#define CFS_MAX_NICE 19
#define CFS_NICE_0_WEIGHT 1024

#ifdef SCHEDULER_CFS
#define CFS_PERIOD 12
#define CFS_MIN_SLICE 2
#define CFS_SCALE 1000

static struct spinlock cfs_lock;
static uint64 cfs_min_vruntime;
#endif

static const int nice_weights[] = {
  88761, 71755, 56483, 46273, 36291,
  29154, 23254, 18705, 14949, 11916,
  9548, 7620, 6100, 4904, 3906,
  3121, 2501, 1991, 1586, 1277,
  CFS_NICE_0_WEIGHT, 820, 655, 526, 423,
  335, 272, 215, 172, 137,
  110, 87, 70, 56, 45,
  36, 29, 23, 18, 15,
};

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHEDULER_MLFQ
  initlock(&mlfq_lock, "mlfq");
#endif
#ifdef SCHEDULER_CFS
  initlock(&cfs_lock, "cfs");
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  p->nice = 0;
  p->weight = CFS_NICE_0_WEIGHT;
  p->vruntime = 0;
#ifdef SCHEDULER_MLFQ
  p->queue = FCFS_QUEUE;
  p->wait_ticks = 0;
  p->burst_time = 2;
  p->confidence = 50;
  p->rr_ticks = 0;
#endif

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

void
scheduler_clock_tick(void)
{
#ifdef SCHEDULER_MLFQ
  __atomic_add_fetch(&scheduler_ticks, 1, __ATOMIC_RELAXED);
#endif
}

#ifdef SCHEDULER_MLFQ
static void
record_queue_entry(struct proc *p)
{
  p->queue_enter_tick = __atomic_load_n(&scheduler_ticks, __ATOMIC_RELAXED);
  p->queue_enter_order = __atomic_fetch_add(&enqueue_order, 1, __ATOMIC_RELAXED);
}
#endif

void
scheduler_age(void)
{
#ifdef SCHEDULER_MLFQ
  uint64 now = __atomic_load_n(&scheduler_ticks, __ATOMIC_RELAXED);

  acquire(&mlfq_lock);
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue_enter_tick < now) {
      if (p->wait_ticks < AGING_THRESHOLD)
        p->wait_ticks++;
      if (p->queue > RR_QUEUE && p->wait_ticks == AGING_THRESHOLD) {
        p->queue--;
        p->wait_ticks = 0;
        record_queue_entry(p);
      }
    }
    release(&p->lock);
  }
  release(&mlfq_lock);
#endif
}

static void
make_runnable(struct proc *p)
{
#ifdef SCHEDULER_MLFQ
  p->wait_ticks = 0;
  record_queue_entry(p);
#endif
#ifdef SCHEDULER_CFS
  if (p->state != RUNNING) {
    uint64 floor = __atomic_load_n(&cfs_min_vruntime, __ATOMIC_RELAXED);
    if (p->vruntime < floor)
      p->vruntime = floor;
  }
#endif
  p->state = RUNNABLE;
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;
#ifdef SCHEDULER_MLFQ
  p->queue = RR_QUEUE;
#endif

  p->cwd = namei("/");

  make_runnable(p);

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
#ifdef SCHEDULER_MLFQ
  if (p == initproc)
    np->queue = RR_QUEUE;
#endif
  make_runnable(np);
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

#ifdef SCHEDULER_MLFQ
struct sjf_candidate {
  int slot;
  int pid;
  int burst_time;
  int confidence;
};

static uint32 sjf_state = 1;

static uint
sjf_random(void)
{
  sjf_state = 1664525U * sjf_state + 1013904223U;
  return (sjf_state >> 8) % 100;
}

static struct proc *
pick_sjf(void)
{
  struct sjf_candidate candidates[NPROC];
  int count = 0;

  for (int slot = 0; slot < NPROC; slot++) {
    struct proc *p = &proc[slot];

    acquire(&p->lock);
    if (p->state != RUNNABLE || p->queue != SJF_QUEUE) {
      release(&p->lock);
      continue;
    }
    struct sjf_candidate candidate = {
      .slot = slot,
      .pid = p->pid,
      .burst_time = p->burst_time,
      .confidence = p->confidence,
    };
    release(&p->lock);

    int pos = count;
    while (pos > 0) {
      struct sjf_candidate prev = candidates[pos - 1];
      if (prev.burst_time < candidate.burst_time ||
          (prev.burst_time == candidate.burst_time && prev.pid < candidate.pid))
        break;
      candidates[pos] = prev;
      pos--;
    }
    candidates[pos] = candidate;
    count++;
  }

  for (int i = 0; i < count; i++) {
    struct sjf_candidate *candidate = &candidates[i];
    if (i + 1 < count && sjf_random() > (uint)candidate->confidence)
      continue;

    struct proc *p = &proc[candidate->slot];
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue == SJF_QUEUE && p->pid == candidate->pid)
      return p;
    release(&p->lock);
  }

  return 0;
}

static struct proc *
pick_fcfs(void)
{
  struct proc *oldest = 0;
  uint64 tick = 0;
  uint64 order = 0;

  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue == FCFS_QUEUE &&
        (oldest == 0 || p->queue_enter_tick < tick ||
         (p->queue_enter_tick == tick && p->queue_enter_order < order))) {
      oldest = p;
      tick = p->queue_enter_tick;
      order = p->queue_enter_order;
    }
    release(&p->lock);
  }

  if (oldest != 0) {
    acquire(&oldest->lock);
    if (oldest->state == RUNNABLE && oldest->queue == FCFS_QUEUE)
      return oldest;
    release(&oldest->lock);
  }
  return 0;
}

static struct proc *
pick_mlfq(void)
{
  acquire(&mlfq_lock);

  for (int offset = 0; offset < NPROC; offset++) {
    int slot = (rr_next + offset) % NPROC;
    struct proc *p = &proc[slot];

    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue == RR_QUEUE) {
      rr_next = (slot + 1) % NPROC;
      release(&mlfq_lock);
      return p;
    }
    release(&p->lock);
  }

  struct proc *p = pick_sjf();
  if (p == 0)
    p = pick_fcfs();

  release(&mlfq_lock);
  return p;
}
#endif

#ifdef SCHEDULER_CFS
struct cfs_snapshot {
  struct proc *next;
  uint64 next_vruntime;
  int next_pid;
  uint next_weight;
  uint total_weight;
};

static struct cfs_snapshot
scan_cfs(void)
{
  struct cfs_snapshot result = {0};
  uint64 minimum = ~(uint64)0;

  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING) {
      result.total_weight += p->weight;
      if (p->vruntime < minimum)
        minimum = p->vruntime;
    }
    if (p->state == RUNNABLE &&
        (result.next == 0 || p->vruntime < result.next_vruntime ||
         (p->vruntime == result.next_vruntime && p->pid < result.next_pid))) {
      result.next = p;
      result.next_vruntime = p->vruntime;
      result.next_pid = p->pid;
      result.next_weight = p->weight;
    }
    release(&p->lock);
  }

  if (result.total_weight != 0 &&
      minimum > __atomic_load_n(&cfs_min_vruntime, __ATOMIC_RELAXED))
    __atomic_store_n(&cfs_min_vruntime, minimum, __ATOMIC_RELAXED);

  return result;
}

static struct proc *
pick_cfs(void)
{
  acquire(&cfs_lock);
  struct cfs_snapshot ready = scan_cfs();
  struct proc *p = ready.next;

  if (p != 0) {
    acquire(&p->lock);
    if (p->state != RUNNABLE || p->pid != ready.next_pid) {
      release(&p->lock);
      p = 0;
    } else {
      uint total = ready.total_weight - ready.next_weight + p->weight;
      uint slice = (CFS_PERIOD * p->weight + total / 2) / total;
      p->cfs_slice = slice < CFS_MIN_SLICE ? CFS_MIN_SLICE : slice;
      p->cfs_ticks = 0;
    }
  }

  release(&cfs_lock);
  return p;
}
#endif

static void
runproc(struct cpu *c, struct proc *p)
{
#ifdef SCHEDULER_MLFQ
  p->wait_ticks = 0;
#endif
  p->state = RUNNING;
  c->proc = p;
  swtch(&c->context, &p->context);
  c->intena = 0;
  c->proc = 0;
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
#if defined(SCHEDULER_MLFQ) || defined(SCHEDULER_CFS)
#ifdef SCHEDULER_MLFQ
    p = pick_mlfq();
#else
    p = pick_cfs();
#endif
    if (p != 0) {
#ifdef SCHEDULER_MLFQ
      p->rr_ticks = 0;
#endif
      runproc(c, p);
      release(&p->lock);
      found = 1;
    }
#else
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        runproc(c, p);
        found = 1;
      }
      release(&p->lock);
    }
#endif
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

int
scheduler_tick(void)
{
#ifdef SCHEDULER_MLFQ
  struct proc *p = myproc();
  int should_yield;

  acquire(&p->lock);
  if (p->queue == RR_QUEUE)
    should_yield = ++p->rr_ticks >= RR_QUANTUM;
  else
    should_yield = p->queue != FCFS_QUEUE;
#ifdef MLFQ_RR_TRACE
  int used = p->rr_ticks;
  int pid = p->pid;
#endif
  release(&p->lock);
#ifdef MLFQ_RR_TRACE
  if (should_yield && used == RR_QUANTUM)
    printk("rr: pid %d ran %d ticks\n", pid, used);
#endif
  return should_yield;
#elif defined(SCHEDULER_CFS)
  struct proc *p = myproc();

  acquire(&p->lock);
  p->vruntime += (uint64)CFS_NICE_0_WEIGHT * CFS_SCALE / p->weight;
  int should_yield = ++p->cfs_ticks >= p->cfs_slice;
  release(&p->lock);

  acquire(&cfs_lock);
  scan_cfs();
  release(&cfs_lock);
  return should_yield;
#else
  return 1;
#endif
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  make_runnable(p);
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        make_runnable(p);
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        make_runnable(p);
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

int
proc_getprocs(uint64 addr, int max)
{
  struct proc *caller = myproc();
  struct pinfo *rows;
  int count = 0;

  if (max < 0)
    return -1;
  if (max == 0)
    return 0;
  if (addr == 0)
    return -1;
  if (max > NPROC)
    max = NPROC;

  _Static_assert(NPROC * sizeof(struct pinfo) <= PGSIZE,
                 "pinfo array must fit in one page");

  rows = kalloc();
  if (rows == 0)
    return -1;
  memset(rows, 0, max * sizeof(*rows));

  acquire(&wait_lock);
  for (struct proc *p = proc; p < &proc[NPROC] && count < max; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      release(&p->lock);
      continue;
    }

    struct proc *parent = p->parent;
    struct pinfo *row = &rows[count];

    row->pid = p->pid;
    row->state = p->state;
    row->sz = p->sz;
#ifdef SCHEDULER_MLFQ
    row->queue = p->queue;
    row->wait_ticks = p->wait_ticks;
    row->burst_time = p->burst_time;
    row->confidence = p->confidence;
#endif
    safestrcpy(row->name, p->name, sizeof(row->name));
    release(&p->lock);

    if (parent != 0) {
      acquire(&parent->lock);
      row->ppid = parent->pid;
      release(&parent->lock);
    }
    count++;
  }
  release(&wait_lock);

  if (copyout(caller->pagetable, caller->sz, addr, (char *)rows,
              count * sizeof(*rows)) < 0)
    count = -1;

  kfree(rows);
  return count;
}

int
proc_setnice(int pid, int nice)
{
  if (pid <= 0 || nice < CFS_MIN_NICE || nice > CFS_MAX_NICE)
    return -1;

  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->nice = nice;
      p->weight = nice_weights[nice - CFS_MIN_NICE];
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

int
proc_setsjf(int pid, int burst_time, int confidence)
{
#ifdef SCHEDULER_MLFQ
  struct proc *caller = myproc();

  if (pid <= 0 || burst_time <= 0 || confidence < 0 || confidence > 100)
    return -1;

  acquire(&wait_lock);
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE &&
        (p == caller || p->parent == caller)) {
      p->burst_time = burst_time;
      p->confidence = confidence;
      release(&p->lock);
      release(&wait_lock);
      return 0;
    }
    release(&p->lock);
  }
  release(&wait_lock);
#endif
  return -1;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
#ifdef SCHEDULER_CFS
    printk(" nice %d vruntime %lu", p->nice, p->vruntime);
#endif
    printk("\n");
  }
}
