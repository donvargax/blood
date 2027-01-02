# Waiting tasks are state machines made by Blood's compiler

## Problem

Stock Blood gives each waiting task an OS thread. A server with many clients waiting at once runs out
of threads long before it runs out of work it could do.

## Decision

Blood's compiler turns the calls that can park a task into states of a resumable frame, and a run loop
written in Blood resumes the frames on a few threads. The program's source does not change.

The compiler follows a pause back through the callers that must resume the waiting child.
An indirect Blood call can return such a child. The runtime's C job trampoline returns to the
scheduler, which owns the job's state. The linker still traces the job's targets and charges
their effects. The VM fiber probe and the reference that keeps the export trap handler linked
cannot themselves park a native caller.

Within a frame, a local stays live until the last instruction that can use its storage has
finished, including every resume of a call and its cleanup. A move can give the callee the
actual address of that storage. The compiler can reuse it once the callee has returned and
ownership rules out further reads or drops. It uses straight-line chains of blocks with a
single entry and no early exits to prove that two such lifetimes are disjoint. An escaping
address, a possible return drop or a second return from `setjmp` can prevent this reuse.

When both arms of a fallible call return the same result unchanged, the callee can write
directly to the caller's result storage. A result returned in registers instead travels
through the task's result words on resume. The parent still waits for the child to finish
before dropping arguments. The compiler keeps the original arms when forwarding could
skip a step, loop or recursion check.

## Not chosen

- **A thread for each waiting task**, as stock does. This is the problem itself. Measured here: 200
  sleeping `fork` jobs took 202 threads on stock 0.0.25 and 9 on this fork at 8 carriers
  ([case results](../../README.md#case-results)).
- **C++ passes at link time**, which built the state machines from the linked LLVM module. They needed
  a C++ compiler, LLVM's development files and a separate plugin for libraries, and they had to work
  out again, after Blood's compiler had finished, which code could wait and which belonged to the
  runtime.
- **A stack for each task**, as [Myaku](https://github.com/NathanFlurry/myaku/blob/d9e981ac0ed3e37a5aecf1918f5200409b09f2b2/DETAILS.md)
  has. Each stack is a fixed reservation that does not grow. A frame holds what lives across the wait.
  An earlier prototype of this fork, Blood 0.0.25 with a C++ link pass and a run loop in Blood, ran
  Myaku's web demo, unchanged (`d9e981a`, 10,000 clients, 50 ms waits, six runs each). Both served all
  clients on 17 OS threads. The medians were 183,587 requests a second for the prototype and 182,447
  for Myaku, with overlapping ranges, which ranks neither. The median resident memory of the whole
  server after the load was 29.2 MB against 58.8 MB. That is one workload. The state machines the
  compiler makes today have not been measured against Myaku's stacks.
- **Marking in the source what may wait.** Existing programs would need changes. Rust's
  [`async fn`](https://doc.rust-lang.org/reference/items/functions.html#async-functions) and C#'s
  [`async` methods with `await`](https://learn.microsoft.com/en-us/dotnet/csharp/asynchronous-programming/async-scenarios)
  are explicit forms, from which the compiler builds state machines. Not measured against either.

## Tradeoff

- Only a wait the compiler and runtime know about parks. A C call outside
  [their list](../../compiler/llvm/task_io.blood) holds its thread, along with every task queued there.
- Nothing preempts a task that computes without waiting. Its queue moves to another thread
  ([stuck queues](stuck-threads.md)).
- A started task stays in its queue, so a busy queue delays its own tasks while others sit idle.
- The measured builds served fewer requests a second than the C++ passes did
  ([comparison](../../README.md#all-four-builds-in-alternating-order), which also says how the two
  differ in behaviour).

## Held by

[Wait cases](../../tools/suspend/cases/main.blood), [run loop tests](../../std/rt/smloop_tests.blood),
[link tests](../../compiler/link/direct_module_tests.blood),
[return tests](../../compiler/llvm/llvm_body_tests.blood),
[lifetime tests](../../compiler/llvm/llvm_lifetime_tests.blood)
and [pause tests](../../compiler/llvm/task_pause_tests.blood).
