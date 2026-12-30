# Loop checks are compiled in, and a set flag raises a trap

## Problem

A host that runs several apps in one process has to be able to stop one that loops without waiting.
Nothing in the task loop preempts it.

## Decision

The compiler puts checks on loop back edges into the program, with no build switch.
[The emitter](../../compiler/llvm/cpu_check.blood) holds the rule for which code gets none. A check does
nothing until the host sets the thread's flag. A set flag raises the step-budget trap, which can refuse
the running call or, as observed below, end the host process.
[The README](../../README.md#loop-checks) says how a host sets the flag.

## Not chosen

- **Upstream Blood's [preemption safepoints](../../compiler/llvm/preempt.blood).** They leave out
  library builds and exported functions, which is where a host needs the budget.
- **Pausing the call at the check and resuming it later.** A local experiment did this for library
  calls and it is not part of the fork. A paused call can still hold a lock, and functions with loops
  have to become resumable, which was slower in some of the experiment's workloads on a busy machine.

## Tradeoff

- Programs that have no host pay for the check as well, and there is no build switch. The cost has not
  been settled by measurement.
- C code between checks is not interrupted.
- A trap is not always only a refused call. In a local trial on the unmodified fork, a loop check that
  tripped in a simple one-loop export ended the host process with exit 101.
- A trapped call may leave memory allocated. A separate trial on the unmodified fork used a failed
  assertion, not a loop check, in calls that each held 16 MiB. After four calls with the assertion in the
  function that owned the buffers, glibc held 12,640 bytes. With the assertion one call deeper, it held
  67,123,136 bytes.

## Held by

No test in this tree trips a check. The [unit tests](../../compiler/llvm/llvm_unit_tests.blood) cover
that a unit declares the trap, not what happens when a check trips.
