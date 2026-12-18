// Multilevel Feedback Queue (MLFQ) scheduler: the queues themselves.
//
// Each level is an explicit circular buffer of process pointers with
// FIFO order, rather than a scan of the proc table, so dispatch is
// "pop the head of the first non-empty queue" and queue occupancy is
// known exactly.  A queue can hold at most NPROC processes (every
// process in the system), so the buffers are sized NPROC and can
// never overflow if each process is queued at most once -- an
// invariant mlfq_enqueue() checks explicitly.
//
// This file owns only queue membership.  Scheduling policy -- when to
// demote, promote, boost, or dispatch -- lives with the callers in
// proc.c and trap.c, which use the interface in mlfq.h.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "mlfq.h"

// Quanta in ticks, indexed by level.  See mlfq_quantum() in mlfq.h
// for why higher queues get shorter quanta.
static const int mlfq_quanta[NMLFQ] = {4, 8, 16, 32};

struct mlfq_queue {
  struct proc *buf[NPROC]; // circular buffer of queued processes
  int head;                // index of the oldest queued process
  int tail;                // index where the next process is added
  int count;               // number of processes currently queued
};

static struct mlfq_queue mlfq_queues[NMLFQ];

// Protects mlfq_queues.  Leaf lock: always acquired after p->lock,
// and no other lock is acquired while holding it (see mlfq.h).
static struct spinlock mlfq_lock;

void
mlfq_init(void)
{
  int level, i;

  initlock(&mlfq_lock, "mlfq");
  for (level = 0; level < NMLFQ; level++) {
    mlfq_queues[level].head = 0;
    mlfq_queues[level].tail = 0;
    mlfq_queues[level].count = 0;
    for (i = 0; i < NPROC; i++)
      mlfq_queues[level].buf[i] = 0;
  }
}

int
mlfq_quantum(int level)
{
  if (level < 0 || level >= NMLFQ)
    panic("mlfq_quantum: bad level");
  return mlfq_quanta[level];
}

// The queue operations below with a "_locked" suffix require the
// caller to hold mlfq_lock; the public wrappers acquire it.

// Is p already in this queue?  Used to enforce the queued-at-most-
// once invariant.  NPROC is small (64), so a linear scan is fine and
// avoids extra per-process state that would itself need to be kept
// consistent.
static int
mlfq_queued_locked(struct mlfq_queue *q, struct proc *p)
{
  int i;

  for (i = 0; i < q->count; i++) {
    if (q->buf[(q->head + i) % NPROC] == p)
      return 1;
  }
  return 0;
}

static void
mlfq_enqueue_locked(struct proc *p)
{
  struct mlfq_queue *q;
  int level;

  if (p->mlfq_level < 0 || p->mlfq_level >= NMLFQ)
    panic("mlfq_enqueue: bad level");

  // A process must be in exactly one queue.  Checking every level,
  // not just its own, catches level/queue mismatches as well as
  // double-enqueues.
  for (level = 0; level < NMLFQ; level++) {
    if (mlfq_queued_locked(&mlfq_queues[level], p))
      panic("mlfq_enqueue: already queued");
  }

  q = &mlfq_queues[p->mlfq_level];
  if (q->count >= NPROC)
    panic("mlfq_enqueue: queue full");
  q->buf[q->tail] = p;
  q->tail = (q->tail + 1) % NPROC;
  q->count++;
}

static int
mlfq_remove_locked(struct proc *p)
{
  struct mlfq_queue *q;
  int i, j;

  if (p->mlfq_level < 0 || p->mlfq_level >= NMLFQ)
    panic("mlfq_remove: bad level");
  q = &mlfq_queues[p->mlfq_level];

  for (i = 0; i < q->count; i++) {
    if (q->buf[(q->head + i) % NPROC] == p) {
      // Shift the processes behind p one slot towards the head so
      // the FIFO order of the rest is preserved.
      for (j = i; j < q->count - 1; j++)
        q->buf[(q->head + j) % NPROC] = q->buf[(q->head + j + 1) % NPROC];
      q->tail = (q->tail - 1 + NPROC) % NPROC;
      q->buf[q->tail] = 0;
      q->count--;
      return 1;
    }
  }
  return 0;
}

void
mlfq_enqueue(struct proc *p)
{
  if (!holding(&p->lock))
    panic("mlfq_enqueue: p->lock not held");
  acquire(&mlfq_lock);
  mlfq_enqueue_locked(p);
  release(&mlfq_lock);
}

struct proc *
mlfq_dequeue_highest(void)
{
  struct mlfq_queue *q;
  struct proc *p;
  int level;

  acquire(&mlfq_lock);
  for (level = 0; level < NMLFQ; level++) {
    q = &mlfq_queues[level];
    if (q->count > 0) {
      p = q->buf[q->head];
      q->buf[q->head] = 0;
      q->head = (q->head + 1) % NPROC;
      q->count--;
      release(&mlfq_lock);
      return p;
    }
  }
  release(&mlfq_lock);
  return 0;
}

int
mlfq_remove(struct proc *p)
{
  int removed;

  if (!holding(&p->lock))
    panic("mlfq_remove: p->lock not held");
  acquire(&mlfq_lock);
  removed = mlfq_remove_locked(p);
  release(&mlfq_lock);
  return removed;
}

void
mlfq_move(struct proc *p, int new_level)
{
  int was_queued;

  if (!holding(&p->lock))
    panic("mlfq_move: p->lock not held");
  if (new_level < 0 || new_level >= NMLFQ)
    panic("mlfq_move: bad level");

  // Remove under the old level first: mlfq_remove_locked() looks in
  // the queue for p->mlfq_level, so the level must not change until
  // p is out of its old queue.  A process that is not queued (for
  // example RUNNING or SLEEPING) simply has its level updated and
  // will be enqueued at the new level when it next becomes RUNNABLE.
  acquire(&mlfq_lock);
  was_queued = mlfq_remove_locked(p);
  p->mlfq_level = new_level;
  if (was_queued)
    mlfq_enqueue_locked(p);
  release(&mlfq_lock);
}

int
mlfq_higher_queued(int level)
{
  int higher, found;

  if (level < 0 || level >= NMLFQ)
    panic("mlfq_higher_queued: bad level");
  acquire(&mlfq_lock);
  found = 0;
  for (higher = 0; higher < level; higher++) {
    if (mlfq_queues[higher].count > 0)
      found = 1;
  }
  release(&mlfq_lock);
  return found;
}

int
mlfq_occupancy(int level)
{
  int count;

  if (level < 0 || level >= NMLFQ)
    panic("mlfq_occupancy: bad level");
  acquire(&mlfq_lock);
  count = mlfq_queues[level].count;
  release(&mlfq_lock);
  return count;
}

int
mlfq_total_queued(void)
{
  int level, total;

  acquire(&mlfq_lock);
  total = 0;
  for (level = 0; level < NMLFQ; level++)
    total += mlfq_queues[level].count;
  release(&mlfq_lock);
  return total;
}
