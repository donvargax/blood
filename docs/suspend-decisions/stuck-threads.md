# A stuck queue moves to another thread, and a task that holds a C lock keeps its own

## Problem

A task queue has one thread. A task that computes for a long time, or sits in a C call the runtime
does not know, holds up every task queued behind it, and their timers. Moving the queue to another
thread fixes that, but C locks belong to threads: a task that took a `pthread` mutex must unlock it on
the same thread.

## Decision

- Each queue publishes a monotonic start time and a turn number before it runs a task. A monitor
  sleeps until the first turn reaches 1 ms. It can take the queue only if the turn number still
  matches. It gives the queue to a spare thread, starting one if none is free. The old thread
  finishes the turn, hands its task back if it parked, and becomes a spare.
- With no turn running, the monitor announces that it is parking and checks the queues again.
  The next turn wakes it. A queue that starts a turn during a scan can need a spare at the
  earliest 1 ms after the scan began, so the monitor caps its sleep at that deadline.
- A started task stays in its queue, so it can resume on a different thread. The compiler asks for
  the thread's address again after each suspend, and a scope belongs to its task, not to a thread.
- With peers, each new job carries a semaphore ticket that any queue can take. A single queue
  takes jobs straight from its inbox. A ready task, or a job with no peers, rings the queue's
  wake descriptor if no turn is running. Otherwise the turn or its replacement will see the
  published count before sleeping. Both queues still admit only a snapshot of their backlog.
- A thread keeps one free frame per size class. It borrows a queue list for a single push or
  pop by exchanging the head for 1. A handover can happen even in the middle of returning a
  frame. A thread that reads 1 uses libc immediately. The first thread publishes the new head
  before allocating or running any user code. Pinned tasks still use their original queue's lists.
- A task that holds a `pthread` mutex or rwlock keeps its thread. `std` defines the program's lock
  calls to count them, and each calls glibc's own. A program marks nothing. For other per-thread
  state, `std.tasks.pinned` keeps a task on its thread for the length of a closure.
- While such a task waits, its thread serves only that task, and another thread runs the queue.
- A child that finds a recursive mutex held by a parent that is joining it, directly or through other
  joins, borrows the lock. Children start at once, whether or not their parent holds a lock.

## Not chosen

- **Sampling every 50 µs**, as in the measurements below. A task saved a clock read per turn,
  but even short bursts kept the monitor polling for 200 idle samples. The start time lets the
  monitor sleep through short turns and counts time before the monitor first gets to run.
- **Queues that stay on their thread** (this fork before). A long turn delayed everything behind it,
  and an unrelated task on the same thread could enter a recursive lock that a parked task held.
- **Running the children of a lock holder one at a time on its thread.** Tried: a holder that computed
  until its child had run never finished, and eight 50 ms children took 400 ms instead of about 60.
- **A thread for each task that might lock**, as stock has. See
  [waiting tasks](waiting-tasks.md).
- **Marking in the source what must keep its thread** as the only way. Existing programs would need
  changes, and an unmarked lock would fail at run time. `std.tasks.pinned` remains for state the
  runtime cannot see.

## Tradeoff

All on x86-64 Linux with 8 logical CPUs. Medians; load was recorded and not waited for, so compare
within a row only. "Before" is this fork without the change, unless a row says otherwise. Measured
before the change was moved onto the commit that added the kernel filter, and not again after.

| Measure | Stock 0.0.28 | Before | With this |
|---|---|---|---|
| Uncontended lock and unlock, ns (6 runs, one CPU) | 14.5 | 14.1 | 37.0 |
| 8 tasks, 8 million pairs on one recursive mutex, ms (5 runs, 4 CPUs) | 498 | 538 | 693 |
| Fork and join of a child that takes the held lock, µs (6 runs) | did not end 2,000 | | 9–11 |
| Demo server, requests a second (10,000 clients, 6 runs, 4 CPUs) | 4,987 (253 clients served) | 94,588 | 88,411 |
| Demo server, memory after the load, MiB | 14 | 32 | 112 |
| Demo server, threads after the load | 255 | 21 | 16 |
| webhook-hub, ms (9 runs, 4 CPUs) | 2,158 | 3,334 | 2,383 |
| bgrep, ms (6 runs, 4 CPUs) | 1,190 | 1,204 | 1,180 |

The two "Before" lock figures come from a separate alternating run, which measured 34.4 ns and 683 ms
with this change. The demo server was 6.5% slower than before. An earlier, different build (the
monitor with pinning asked for by `std.tasks.pinned`, no lock counting and no lending) measured
141,768 against 153,683 requests a second, 7.8% slower, on another run of the same load.

Threads and memory grow with the tasks that hold a lock across a wait: each takes a thread of its own.
Measured on the earlier build above, 1,000 such tasks parked at once made about 1,010 threads. With
every one of 10,000 demo clients pinned it served 9,624 of them at 19,226 requests a second, against
128,742 for all 10,000 unpinned.

## Known debts

- **glibc internals.** The runtime reads a mutex's owner and kind at their places in 64-bit glibc's
  `pthread_mutex_t` (bytes 8 and 16) and needs `pthread_mutex_clocklock` (glibc 2.30). Nothing checks
  the C library. On one with another layout, a mutex would be taken for the wrong kind or owner, so a
  lock could be wrongly lent or never lent. A missing function aborts the program at its first use.
  Only glibc on x86-64 Linux was run.
- **Two compiler exemptions by symbol name.** `pthread_mutex_lock` and `pthread_mutex_unlock` are
  allowed as `std` definitions, so a program that defines either gets no early collision error.
- **A crossed sibling hangs**, as it does on stock: the child a holder joins waits for a sibling that
  needs the lock. The `crossed` case in the lock report keeps it visible.
- **Borrowing is not thread ownership.** glibc still names the parent's thread, so
  `pthread_cond_wait` on a borrowed lock would fail (not tried). A parent that waits for its child on
  a latch or a channel, not a join, lends nothing.
- **Locks not seen.** C11 `mtx_*`, spin locks, semaphores, `flockfile`, the `clock*` lock forms and
  glibc's own locks are not counted. An unlock by another task leaves the taker pinned. Libraries
  loaded with `dlopen` were not tried.
- **Cost.** Every contended recursive lock by a task goes through one loan lock and list, not tried
  beyond 8 tasks, and the threads, memory and speed above.
- **The compiler cannot build itself.** Unresolved. A compiler built from this tree aborted while
  building the tree, with `LLVM ERROR: Cannot select: intrinsic %llvm.coro.begin` (SIGABRT). The cause
  is not known, nor whether the fork before this change does the same, nor whether another program can
  meet it.
- **How the compiler is built instead.** Stock Blood rejects the `pthread_mutex_lock` and
  `pthread_mutex_unlock` exports. So it builds the compiler from a temporary copy of the tree in which
  every `pthread_` export annotation in `std/rt/smlock.blood` is removed, not only those two; the
  function bodies stay. The compiler itself therefore counts no locks. The std store and `src` that
  programs build against come from the tree as it is, with every hook.
- **Per-thread state of C libraries** can change across a wait unless the task holds a counted lock or
  runs in `std.tasks.pinned`.

## Numbers

None refuses work. The monitor moves a queue after a 1 ms turn, subject to scheduling delay.
A task waiting for a taken recursive or
error-checking mutex waits in C for 20 µs, doubling to 1 ms, then asks again whether it may borrow it.
Spare threads have no cap and are not ended. A failure to start a thread ends the program with status
70.

## Held by

[Lock and progress cases](../../tools/suspend/locks/main.blood), run at widths 1, 2 and the default,
and [run loop tests](../../std/rt/smloop_tests.blood). Both block publishing an image.
`suspend locks report` measures the stall gaps, lock costs, joins, memory and threads on each push and
fails nothing.
