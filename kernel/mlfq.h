// Multilevel Feedback Queue (MLFQ) scheduler: queue interface.
//
// Four explicit priority queues, Q0 (highest) through Q3 (lowest).
// A process is queued in exactly the queue matching its mlfq_level,
// and only while it is RUNNABLE: the scheduler dequeues a process to
// run it, and a process is enqueued again when it becomes RUNNABLE
// (creation, wakeup, or giving up the CPU).  RUNNING and SLEEPING
// processes are therefore never in a queue.  New processes start in
// Q0 (see allocproc() in proc.c).
//
// Locking: the queues are protected by a private lock inside mlfq.c.
// That lock is a leaf lock in the kernel lock order -- it is always
// acquired after a process's p->lock, and no other lock is acquired
// while holding it.  Functions that inspect or change a specific
// process (mlfq_enqueue, mlfq_remove, mlfq_move) must therefore be
// called with that process's p->lock held, so that the process state
// and its queue membership change atomically with respect to other
// CPUs.  mlfq_dequeue_highest() is the exception: it returns a
// process with no lock held, and the caller must acquire p->lock and
// re-check that the process is still RUNNABLE before running it.

#define NMLFQ 4 // number of MLFQ priority levels, 0 (highest) to 3

// Aging threshold, in ticks: a RUNNABLE process that has waited
// more than this many consecutive ticks without running is promoted
// one level (never above Q0).  At roughly 0.1s per tick this is
// about 3 seconds per promotion, so even a Q3 process reaches Q0
// after roughly 9 seconds of continuous waiting and cannot starve
// indefinitely under higher-priority work.
#define MLFQ_AGE_LIMIT 30

// Priority-boost interval, in ticks: every this many ticks all
// processes are reset to Q0.  At roughly 0.1s per tick this is
// about every 10 seconds.  Boosting is the second starvation
// defence alongside aging, and also the mechanism that lets a
// process whose behaviour changes (for example a CPU-bound job
// that becomes interactive) be treated as interactive again
// without waiting to age up one level at a time.
#define MLFQ_BOOST_INTERVAL 100

struct proc;

// Initialise the queues.  Called once from procinit(), before any
// process exists.
void mlfq_init(void);

// Time quantum, in ticks, for a level: Q0=4, Q1=8, Q2=16, Q3=32.
// Higher-priority queues get short quanta so interactive/short jobs
// finish or block quickly; lower queues get long quanta so CPU-bound
// jobs that sink there are not context-switched as often.
int mlfq_quantum(int level);

// Add p to the tail of the queue for p->mlfq_level.
// Caller must hold p->lock; p must be RUNNABLE and not already queued.
void mlfq_enqueue(struct proc *p);

// Remove and return the head of the highest-priority non-empty queue,
// scanning Q0 down to Q3, or 0 if every queue is empty.  This strict
// priority scan is what makes Q0 work always run before Q1 work, and
// so on; aging and periodic boosting (later steps) are what stop
// low-queue processes from starving under it.
struct proc *mlfq_dequeue_highest(void);

// Remove p from its queue if it is queued, preserving the FIFO order
// of the remaining processes.  Returns 1 if p was queued, else 0.
// Caller must hold p->lock.
int mlfq_remove(struct proc *p);

// Move p to new_level: update p->mlfq_level and, if p is queued,
// move it to the tail of the new level's queue.  Counter resets
// (ticks_in_level, wait_ticks) are the caller's decision, because
// demotion, aging promotion, boosting and set_priority each want
// slightly different ones.  Caller must hold p->lock.
void mlfq_move(struct proc *p, int new_level);

// Is any process queued at a level higher than the given level?
// The timer tick uses this to pre-empt a running process promptly
// when higher-priority work becomes RUNNABLE, instead of letting it
// run to the end of its quantum.  Takes only the queue lock, so it
// may be called with the running process's p->lock held.
int mlfq_higher_queued(int level);

// Number of processes currently queued at a level, and in total.
// Used for scheduler statistics; takes only the queue lock.
int mlfq_occupancy(int level);
int mlfq_total_queued(void);
