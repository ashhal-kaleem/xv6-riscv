#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "mlfq.h"
#include "pstat.h"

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

// Current global tick count.  tickslock is taken and released here,
// before any process lock: sys_pause() takes tickslock and then a
// process lock (via sleep_prepare()), so acquiring tickslock while
// holding p->lock would invert that order.  Every timestamp capture
// below therefore reads the tick count first and stamps the process
// afterwards under p->lock; the value can be a tick stale by the
// time it is stored, which is immaterial at tick granularity.
static uint
mlfq_now(void)
{
  uint now;

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);
  return now;
}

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
  mlfq_init();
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
  // Read before taking any p->lock (see mlfq_now()).
  uint now = mlfq_now();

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

  // MLFQ state: new processes start in the highest-priority queue.
  // Stamp ctime and clear the counters here, under p->lock and
  // before the slot becomes USED, so a reused proc slot never
  // exposes the previous occupant's values.
  p->mlfq_level = 0;
  p->ticks_in_level = 0;
  p->wait_ticks = 0;
  p->ctime = now;
  p->first_run = -1;
  p->etime = 0;
  p->total_wait = 0;
  p->total_run = 0;
  p->num_switches = 0;

  p->state = USED;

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
  // Only RUNNABLE processes are queued, and a process being freed is
  // USED (allocation failure) or ZOMBIE, so it must not be in a
  // queue.  Check rather than silently dequeue, to catch any path
  // that breaks the queue invariant.
  if (mlfq_remove(p))
    panic("freeproc: queued proc");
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

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  // First process: starts in Q0 like every new process.
  p->state = RUNNABLE;
  mlfq_enqueue(p);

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
  // New processes start in Q0 (mlfq_level set by allocproc),
  // regardless of the parent's level: a forked child has not yet
  // shown itself to be CPU-bound.
  np->state = RUNNABLE;
  mlfq_enqueue(np);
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

  // Exit timestamp, read before wait_lock/p->lock (see mlfq_now())
  // and stored below with the transition to ZOMBIE, so a parent
  // inspecting the zombie via getpinfo() sees a consistent etime
  // and turnaround_time.
  uint now = mlfq_now();

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  // The exiting process is RUNNING, so it is not in any queue, and
  // as a ZOMBIE it must not acquire a queue entry.  Verify the
  // invariant instead of dequeuing silently.
  if (mlfq_remove(p))
    panic("kexit: queued proc");
  p->xstate = status;
  p->etime = now;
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

// Per-CPU MLFQ scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - dequeue the head of the highest-priority non-empty queue
//    (Q0 first, then Q1, Q2, Q3), so higher-priority work always
//    runs before lower-priority work;
//  - lock that process and revalidate its state;
//  - swtch to start running it;
//  - eventually that process transfers control via swtch back to
//    the scheduler, having already set its new state and, if it
//    became RUNNABLE again, re-enqueued itself (see yield(),
//    mlfq_timer_tick(), sleep() and kexit()).
//
// SMP safety: mlfq_dequeue_highest() removes the process from its
// queue under the queue lock, so two CPUs can never dequeue the
// same process.  The queue lock is released before p->lock is
// acquired, preserving the lock order (p->lock before the queue
// lock) used by every enqueue path.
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

    p = mlfq_dequeue_highest();
    if (p == 0) {
      // Nothing RUNNABLE on any queue; stop running on this core
      // until an interrupt.  The timer interrupt arrives every
      // tick, so a process enqueued by a wakeup on another CPU is
      // picked up within a tick even without an IPI.
      asm volatile("wfi");
      continue;
    }

    // The process was dequeued without its lock held, so its state
    // must be revalidated under p->lock before dispatch.  With the
    // queue invariant intact (exactly one entry per RUNNABLE
    // process, none for other states) it is still RUNNABLE; if it
    // somehow is not, drop the stale entry rather than dispatch a
    // non-RUNNABLE process or requeue it in a state that must not
    // be queued.
    // Read the tick count before p->lock (see mlfq_now()).
    uint now = mlfq_now();
    acquire(&p->lock);
    if (p->state != RUNNABLE) {
      release(&p->lock);
      continue;
    }

    // Switch to chosen process.  It is the process's job
    // to release its lock and then reacquire it
    // before jumping back to us.  Count every dispatch as a
    // context switch in, and stamp first_run once, so
    // response_time = first_run - ctime is available from the
    // first time the process runs.
    p->state = RUNNING;
    p->wait_ticks = 0;
    if (p->first_run < 0)
      p->first_run = (int)now;
    p->num_switches++;
    c->proc = p;
    swtch(&c->context, &p->context);

    // Don't re-enable interrupts on release.
    mycpu()->intena = 0;

    // Process is done running for now.
    // It should have changed its p->state before coming back.
    c->proc = 0;
    release(&p->lock);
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

// Voluntarily give up the CPU.  This is not quantum expiration:
// the process keeps its level and its ticks_in_level, so it resumes
// with the remainder of its quantum and is demoted only once it has
// actually consumed the full quantum at this level.  Preserving
// ticks_in_level (rather than resetting it) also stops a process
// from avoiding demotion forever by yielding just before its
// quantum expires.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  mlfq_enqueue(p);
  sched();
  release(&p->lock);
}

// Timer tick for the process running on this CPU, called from
// usertrap() and kerneltrap() on a timer interrupt.  Each CPU's
// timer fires once per tick, so the running process is charged one
// tick of its quantum here; the global ticks counter, incremented
// only on CPU 0 in clockintr(), is a separate wall-clock measure.
//
// Pre-emption rules, in order:
//  - Quantum expired: demote one level (Q3 stays in Q3), reset
//    ticks_in_level, and requeue at the tail of the new level.
//    This is the only path that demotes.
//  - Higher-priority work is queued: pre-empt without demoting and
//    without resetting ticks_in_level, requeueing at the tail of
//    the current level, so strict priority is honoured promptly
//    rather than at quantum expiry.
//  - Otherwise keep running: a process runs for its full quantum
//    unless it blocks, yields, exits, or higher-priority work
//    arrives.  In particular there is no round-robin pre-emption
//    within a level before the quantum expires.
void
mlfq_timer_tick(void)
{
  struct proc *p = myproc();

  if (p == 0)
    return;

  acquire(&p->lock);
  p->ticks_in_level++;
  // Charge the running process one tick of CPU time.  This is
  // sampling at tick granularity: a process that blocks or yields
  // part-way through a tick is not charged for the partial tick,
  // and one dispatched just before a tick is charged a whole one.
  // Over a workload the totals track real CPU time closely enough
  // for waiting/turnaround comparisons.
  p->total_run++;

  if (p->ticks_in_level >= mlfq_quantum(p->mlfq_level)) {
    int new_level = p->mlfq_level + 1;
    if (new_level >= NMLFQ)
      new_level = NMLFQ - 1;
    p->ticks_in_level = 0;
    // The running process is not queued, so mlfq_move() only
    // updates its level; enqueue then places it in that queue.
    mlfq_move(p, new_level);
    p->state = RUNNABLE;
    mlfq_enqueue(p);
    sched();
  } else if (mlfq_higher_queued(p->mlfq_level)) {
    p->state = RUNNABLE;
    mlfq_enqueue(p);
    sched();
  }
  release(&p->lock);
}

// Aging, called once per global tick from clockintr() on CPU 0,
// after tickslock has been released (see trap.c).  Every RUNNABLE
// process has waited one more tick; a process that has waited more
// than MLFQ_AGE_LIMIT consecutive ticks is promoted one level, so
// strict priority cannot starve low-queue processes forever: a Q3
// process reaches Q2, Q1 and then Q0 after successive aging
// intervals if it still has not run.
//
// Only RUNNABLE processes age.  RUNNING processes are receiving CPU
// time, and SLEEPING processes are waiting for an event, not for
// the CPU; ageing either would let a process climb queues without
// ever having been denied the CPU.  wait_ticks is reset on dispatch
// (scheduler()), so it counts consecutive ticks spent RUNNABLE
// without running, and it is reset again on promotion so each level
// must be waited out in full.  Promotion also resets
// ticks_in_level: the process starts its higher queue with that
// queue's full quantum, rather than carrying over quantum already
// consumed at the lower level.
//
// Locking: one p->lock at a time, with the queue lock taken inside
// mlfq_move() after it, preserving the established order
// (p->lock before the queue lock).  No other lock is held here --
// in particular not tickslock -- and no lock is acquired while
// holding the queue lock, so this scan cannot invert against
// wakeup(), scheduler() or the enqueue paths.  Running in timer
// interrupt context on CPU 0 is safe for the same reason wakeup()
// is: acquiring a spinlock disables interrupts on the local CPU,
// so this scan never interrupts a lock holder on CPU 0, and lock
// holders on other CPUs keep making progress while it waits.
void
mlfq_age(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE) {
      p->wait_ticks++;
      // Cumulative waiting time: one tick per global tick spent
      // RUNNABLE but not running.  Unlike wait_ticks this is never
      // reset, so waiting_time survives promotion and dispatch.
      // SLEEPING processes are not charged: they wait for an
      // event, not for the CPU.
      p->total_wait++;
      if (p->wait_ticks > MLFQ_AGE_LIMIT) {
        p->wait_ticks = 0;
        if (p->mlfq_level > 0) {
          p->ticks_in_level = 0;
          // Queued (RUNNABLE), so mlfq_move() also moves the queue
          // entry to the tail of the higher queue, atomically
          // under p->lock plus the queue lock.
          mlfq_move(p, p->mlfq_level - 1);
        }
        // Already in Q0: never promote above Q0.  wait_ticks was
        // still reset above, so the counter cannot overflow or
        // trigger repeated work while the process waits in Q0.
      }
    }
    release(&p->lock);
  }
}

// Periodic priority boost, called from clockintr() on CPU 0 every
// MLFQ_BOOST_INTERVAL ticks, after tickslock has been released
// (see trap.c).  Every live process is reset to Q0 with a fresh
// quantum and a cleared wait counter.
//
// Unlike aging, boosting applies in every state, not just
// RUNNABLE: a SLEEPING process boosted to Q0 is enqueued in Q0
// when it wakes, and a RUNNING process continues with a fresh Q0
// quantum.  Only the queue entry differs by state, and
// mlfq_move() handles both cases (queued RUNNABLE processes are
// moved to the tail of Q0; RUNNING and SLEEPING processes hold no
// entry, so only their level changes).  Processes already in Q0
// keep their queue position, so existing Q0 FIFO order is
// preserved and boosted processes join behind them in proc-table
// scan order.  UNUSED slots are skipped; a ZOMBIE will never run
// again, so its level is irrelevant and left alone.
//
// Locking is identical to mlfq_age(): one p->lock at a time, the
// queue lock taken inside mlfq_move() after it, and no other lock
// held -- in particular not tickslock.
void
mlfq_boost(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING ||
        p->state == SLEEPING) {
      // A boost tick runs instead of that tick's aging step (see
      // trap.c), so charge RUNNABLE processes their waiting tick
      // here to keep total_wait counting every tick.
      if (p->state == RUNNABLE)
        p->total_wait++;
      p->wait_ticks = 0;
      p->ticks_in_level = 0;
      if (p->mlfq_level != 0)
        mlfq_move(p, 0);
    }
    release(&p->lock);
  }
}

// set_priority(pid, level) system call: move a process to the
// given MLFQ level.  Returns 0 on success, -1 if the level is out
// of range or no live process has that pid.  The process gets a
// fresh quantum and a cleared wait counter at its new level, as
// with aging promotion and boosting, and a RUNNABLE process joins
// the tail of its new queue (mlfq_move() handles the queue entry
// atomically under p->lock plus the queue lock; RUNNING and
// SLEEPING processes hold no entry and are enqueued at the new
// level when they next become RUNNABLE).  ZOMBIE processes are
// rejected: they will never run again, so their level is moot.
int
mlfq_set_priority(int pid, int level)
{
  struct proc *p;

  if (level < 0 || level >= NMLFQ || pid <= 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->wait_ticks = 0;
      p->ticks_in_level = 0;
      mlfq_move(p, level);
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

// Fill one pinfo entry from p.  Caller must hold p->lock.  now is
// the current global tick count, read before the scan.
static void
mlfq_fill_pinfo(struct proc *p, struct pinfo *info, uint now)
{
  memset(info, 0, sizeof(*info));
  info->inuse = (p->state != UNUSED);
  if (!info->inuse)
    return;
  info->pid = p->pid;
  info->state = p->state;
  info->level = p->mlfq_level;
  info->ticks_in_level = p->ticks_in_level;
  info->wait_ticks = p->wait_ticks;
  info->ctime = p->ctime;
  info->first_run = p->first_run;
  info->etime = p->etime;
  info->total_wait = p->total_wait;
  info->total_run = p->total_run;
  info->num_switches = p->num_switches;
  info->response_time =
      (p->first_run >= 0) ? p->first_run - (int)p->ctime : -1;
  // ctime (and, for a very short-lived process, etime) can
  // legitimately be 0 early in boot, so decide from the state,
  // not from whether the timestamps are non-zero: a zombie's
  // turnaround is final, a live process's is so far.
  if (p->state == ZOMBIE)
    info->turnaround_time = (int)(p->etime - p->ctime);
  else
    info->turnaround_time = (int)(now - p->ctime);
  info->waiting_time = (int)p->total_wait;
  safestrcpy(info->name, p->name, sizeof(info->name));
}

// getpinfo(struct pstat*) system call: copy one pinfo entry per
// proc-table slot to user space.  Entries are copied one at a
// time from a small kernel buffer -- a whole struct pstat is
// larger than a kernel stack page -- each filled under that
// process's lock and copied out after releasing it, so copyout()
// never runs with a process lock held.  See pstat.h for the
// snapshot semantics.  Returns 0, or -1 if the user address is
// not writable.
int
mlfq_getpinfo(uint64 user_addr)
{
  struct proc *p;
  struct pinfo info;
  uint now = mlfq_now();
  int i = 0;

  for (p = proc; p < &proc[NPROC]; p++, i++) {
    acquire(&p->lock);
    mlfq_fill_pinfo(p, &info, now);
    release(&p->lock);
    if (copyout(myproc()->pagetable, myproc()->sz,
                user_addr + i * sizeof(info), (char *)&info,
                sizeof(info)) < 0)
      return -1;
  }
  return 0;
}

// get_sched_stats(struct sched_stats*) system call: system-wide
// averages and per-queue occupancy.  Averages are computed from
// the same per-entry snapshot discipline as getpinfo(): one
// p->lock at a time, no lock held across copyout().
int
mlfq_get_sched_stats(uint64 user_addr)
{
  struct sched_stats stats;
  struct proc *p;
  uint now = mlfq_now();
  int level;
  int wait_sum = 0, turn_sum = 0, resp_sum = 0;
  int turn_n = 0, resp_n = 0;

  memset(&stats, 0, sizeof(stats));
  stats.ticks = now;
  for (level = 0; level < NMLFQ; level++)
    stats.queue_occupancy[level] = mlfq_occupancy(level);

  for (p = proc; p < &proc[NPROC]; p++) {
    struct pinfo info;

    acquire(&p->lock);
    mlfq_fill_pinfo(p, &info, now);
    release(&p->lock);

    if (!info.inuse || info.state == ZOMBIE)
      continue;
    stats.num_procs++;
    stats.total_switches += info.num_switches;
    wait_sum += info.waiting_time;
    if (info.turnaround_time >= 0) {
      turn_sum += info.turnaround_time;
      turn_n++;
    }
    if (info.response_time >= 0) {
      resp_sum += info.response_time;
      resp_n++;
    }
  }

  stats.avg_waiting_time =
      stats.num_procs > 0 ? wait_sum / stats.num_procs : -1;
  stats.avg_turnaround_time = turn_n > 0 ? turn_sum / turn_n : -1;
  stats.avg_response_time = resp_n > 0 ? resp_sum / resp_n : -1;

  if (copyout(myproc()->pagetable, myproc()->sz, user_addr,
              (char *)&stats, sizeof(stats)) < 0)
    return -1;
  return 0;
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
    // Blocking is not quantum expiration: the process keeps its
    // level and ticks_in_level (see yield()), and as a SLEEPING
    // process it holds no queue entry.  It is enqueued again by
    // wakeup() or kkill() when it becomes RUNNABLE.
    if (mlfq_remove(p))
      panic("sleep: queued proc");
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
      // go to sleep, also set it back to RUNNABLE and enqueue it at
      // the tail of its level's queue.  It keeps the level and
      // remaining quantum it had when it blocked.  A process that
      // had not yet slept (still RUNNING, chan just cleared) is
      // not enqueued: RUNNING processes hold no queue entry, and
      // sleep() will see chan == 0 and return without sleeping.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
        mlfq_enqueue(p);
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
        // Wake process from sleep(), enqueueing it like wakeup()
        // does.  A RUNNABLE victim is already queued exactly once
        // and a RUNNING victim holds no entry, so neither needs
        // enqueueing here.
        p->state = RUNNABLE;
        mlfq_enqueue(p);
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
    printk("\n");
  }
}
