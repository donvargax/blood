# Loop checks are compiled in and end the call

## Problem

A host that runs several apps in one process has to be able to stop one that loops without waiting.
Nothing in the task loop preempts it.

## Decision

The compiler puts a check on loop back edges in every build, outside the runtime's own code. The check
does nothing until the host sets the thread's flag. A set flag ends the running call with the
step-budget trap. [The README](../../README.md#loop-checks) says where checks go and how a host sets
the flag.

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
- A trap skips the callers' `defer` and drops, so memory they own stays allocated. In a local trial on
  the unmodified fork, four trapped calls that each held 16 MiB below the trap left about 64 MiB in use.
- A trapped call is not always only a refused call. In a local trial on the unmodified fork, a loop
  check that tripped in a simple one-loop export ended the host process with exit 101.

## Held by

No test in this tree trips a check. The [unit tests](../../compiler/llvm/llvm_unit_tests.blood) cover
that a unit declares the trap, not what happens when a check trips.
