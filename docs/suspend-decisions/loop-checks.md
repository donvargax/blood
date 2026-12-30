# Loop checks are off unless a build asks for them

## Problem

A host that runs several apps in one process has to be able to stop one that loops without waiting.
Nothing in the task loop preempts it. A check in every loop costs something in programs that have no
such host.

## Decision

`blood build --loop-checks` compiles checks on loop back edges into the program. Without the flag,
which is the default, none are compiled in. The setting belongs to one build: there is no environment
variable or package setting, and `blood run` and `blood test` build without checks.
[The emitter](../../compiler/llvm/cpu_check.blood) holds the rule for which code gets none when the
flag is on.

A check does nothing until the host sets the thread's flag. A set flag raises the step-budget trap, and
a library export turns it into a refused call. The check clears the flag first, so the host can call
again. With the flag on, an export that loops, itself or in a function it calls, keeps its trap boundary
even when nothing else in it can trap.

A library built either way has `blood_cpu_flag_addr`, so one host links against both. In a library
built without checks nothing reads the flag: setting it refuses no call.

The standard library follows the program's setting. The std store is built once, without checks. A build
with the flag does not link the store's prebuilt `std` objects: it compiles the standard library's code
itself. The flag is part of the compiler identity that names cached objects, so the two settings share a
cache and a database without sharing code. A `--dev` build with the flag uses the LLVM backend, because
the direct one has no checks.

[The README](../../README.md#loop-checks) says how to build and how a host sets the flag.

## Not chosen

- **No checks for a host at all**, as stock Blood. A host then has no flag to stop a looping call with.
  CI runs a library with the checks and without them and tests what each does. No speed comparison
  between the two has been settled.
- **Running apps as WebAssembly under Wasmtime**, where a host opts in to
  [epoch interruption](https://docs.wasmtime.dev/api/wasmtime/struct.Config.html#method.epoch_interruption):
  compiled code checks a counter the host advances, and by default traps past its deadline. This fork
  has not been measured against Wasmtime.
- **Checks in every build.** The fork did that first. A program with no budget paid for them.
- **A second std store built with checks.** It would add to the image and to its build so that builds
  with the flag compile less. No cost of compiling the standard library has called for it.
- **Upstream Blood's [preemption safepoints](../../compiler/llvm/preempt.blood).** They leave out
  library builds and exported functions, which is where a host needs the budget.
- **Pausing the call at the check and resuming it later.** A local experiment did this for library
  calls and it is not part of the fork. A paused call can still hold a lock, and functions with loops
  have to become resumable, which was slower in some of the experiment's workloads on a busy machine.

## Tradeoff

- A host cannot ask a library whether it was built with checks, so the flag has to be in the host's
  build recipe.
- A build with the flag is slower to make, and its runtime cost has not been settled by measurement.
- C code between checks is not interrupted.
- With the flag, an export that loops sets up the trap boundary on every call. That cost has not been
  measured.
- A trapped call may leave memory allocated. A separate trial on the unmodified fork used a failed
  assertion, not a loop check, in calls that each held 16 MiB. After four calls with the assertion in the
  function that owned the buffers, glibc held 12,640 bytes. With the assertion one call deeper, it held
  67,123,136 bytes.

## Held by

[`suspend libdemo`](../../tools/suspend/main.blood) builds one library without the flag, with it and
without it again, against one cache and database. Its [host](../../tools/suspend/libdemo/host.c) sets
the thread's flag before three exports: one that loops itself, one that loops in a function it calls and
one whose loop is the standard library's. With checks each call has to be refused and the next one has
to answer. Without them each call has to answer and leave the flag set. The same command builds an
executable with no loop of its own both ways and looks for the check's symbol in it: the standard
library's code in an executable has checks only with the flag. The [unit tests](../../compiler/llvm/llvm_unit_tests.blood) cover what a unit
emits in each setting.
