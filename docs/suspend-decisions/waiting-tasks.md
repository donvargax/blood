# Waiting tasks are state machines made by Blood's compiler

## Problem

Stock Blood gives each waiting task an OS thread. A server with many clients waiting at once runs out
of threads long before it runs out of work it could do.

## Decision

Blood's compiler turns the calls that can park a task into states of a resumable frame, and a run loop
written in Blood resumes the frames on a few threads. The program's source does not change.

## Not chosen

- **A thread for each waiting task**, as stock does. This is the problem itself: see the sleeping jobs
  in the [case results](../../README.md#case-results).
- **C++ passes at link time**, which built the state machines from the linked LLVM module. They needed
  a C++ compiler, LLVM's development files and a separate plugin for libraries, and they had to work
  out again, after Blood's compiler had finished, which code could wait and which belonged to the
  runtime.
- **A stack for each task**, as [Myaku](https://github.com/NathanFlurry/myaku/blob/d9e981ac0ed3e37a5aecf1918f5200409b09f2b2/DETAILS.md)
  has. Each stack is a fixed reservation that does not grow. A frame holds what lives across the wait.
  This fork has not built stacks of its own, so it has no speed or memory comparison to offer.
- **Marking in the source what may wait.** Existing programs would need changes.

## Tradeoff

- Only a wait the compiler and runtime know about parks. A C call outside
  [their list](../../compiler/llvm/task_io.blood) holds its thread, along with every task queued there.
- Nothing preempts a task that computes without waiting.
- A started task never moves to another thread ([why](../../std/rt/smloop.blood)), so a busy thread
  delays its own tasks while others sit idle.
- The measured builds served fewer requests a second than the C++ passes did
  ([comparison](../../README.md#all-four-builds-in-alternating-order), which also says how the two
  differ in behaviour).

## Held by

[Wait cases](../../tools/suspend/cases/main.blood), [run loop tests](../../std/rt/smloop_tests.blood)
and [pause tests](../../compiler/llvm/task_pause_tests.blood).
