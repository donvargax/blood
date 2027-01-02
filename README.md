# Experiment with forked tasks as state machines

This fork of Blood v0.0.30 targets x86-64 Linux. **Blood's compiler makes the state machines**: it
determines which calls can park a pool task and emits LLVM switched-resume coroutine states for
them, and the run loop in `std/rt/smloop.blood` schedules the tasks and resumes their frames. An
earlier version did this with C++ LLVM passes; both are removed. The source of the program stays the
same.

A call that can park has two bodies: a native one for ordinary threads and a resumable one for tasks.
The C calls handled are `poll`, `recv`, `send`, `usleep`, `epoll_wait`, `read`, `accept` and `accept4`
on the loop, and `open`, `write`, the vector and positioned reads and writes, `fsync`, `fdatasync`,
`close`, `connect`, the other socket messages, `sendfile`, `pthread_join`, `nanosleep`, `waitpid`,
`wait4`, `select` and the other poll variants on the blocking pool (`compiler/llvm/task_io.blood`).
Joins and `std.sync` waits park too. Any other blocking C call still holds its carrier, as does a
computing task: there is no preemption.

On Linux a task calls libc directly for `recv` and `send` with `MSG_DONTWAIT` and for `poll` and
`epoll_wait` with a zero timeout. A runtime mutex owned by the OS thread, the blocking handoff,
a retired pool thread's join, pool sizing, the cancellation wake hook, the runtime's diagnostic
write and the fallback sleep for a native wait stay on the calling thread. They do not make
their callers resumable. A contended runtime lock or a blocked diagnostic descriptor can delay
every task on that carrier. A program's `std.sync.Mutex` still parks a waiting task.

A wait on a single descriptor can use the carrier's epoll set. Multi-descriptor polls, a second
waiter on the same descriptor and files that epoll refuses share a `ppoll` vector. With no
vector entries the loop uses `epoll_pwait2`, falling back to `ppoll` on the set itself if
unavailable. A wake makes the task retry its own operation, so an old event cannot by
itself report a new descriptor ready.

After a nonblocking socket operation returns `EAGAIN`, a task in the standard library's
sliced wait can park directly for a positive slice of at most 250 ms. It retries the
operation after a wake or timeout. This saves the polls before and after a wait. Longer
and untimed slices keep the poll path, as do callers asking for readiness itself.
Scope slices start at 20 ms and then use one eighth of the elapsed wait, bounded
to 20–250 ms. Cancellation can take that long to be observed, plus scheduling delay.
The socket timeout still caps the wait. The carrier tells the task whether its timer
expired, saving another clock read. As with an ordinary poll, a pool-requested timeout
gives the pool a hint. Readiness handled before the timer wins even if the task resumes
after the deadline. It gets the same retry and gives no timeout hint.

Linux can silently drop a closed descriptor from epoll. A parked `poll` with descriptors
and a parked `recv` or `send` recheck at most 250 ms of idle time apart, even for an
infinite wait. A still-closed descriptor yields `POLLNVAL` on the next poll probe. The
original finite deadline stays in force. An occupied carrier can delay a probe, and a
number already reused by the time of the probe refers to the new file. Synchronize close
and reuse when that distinction matters.

## Design decisions

Why the fork is built this way, what was not chosen and what that costs:

- [Waiting tasks are state machines made by Blood's compiler](docs/suspend-decisions/waiting-tasks.md)
- [The host resumes a library's paused calls](docs/suspend-decisions/libraries.md)
- [Loop checks are off unless a build asks for them](docs/suspend-decisions/loop-checks.md)
- [A build can ask for a kernel filter](docs/suspend-decisions/kernel-filter.md)
- [A stuck queue moves to another thread, and a task that holds a C lock keeps its
  own](docs/suspend-decisions/stuck-threads.md)

Narrower choices are explained where the code makes them, such as
[why a runtime wait stays on its thread](std/rt/smwait.blood) and
[why a closed descriptor is checked again](std/rt/smio.blood).

## Run it

Tested on x86-64 Linux only. Needs `git`, `curl`, LLVM 23 (`clang`, `ld.lld`),
and Go 1.27 for the demo's load tool. Set `REPO` to where you got this repository.

```sh
git clone "$REPO" blood-experiment
cd blood-experiment

# the stock 0.0.30 release, which builds this tree's compiler and is the comparison
mkdir -p build
sh tools/install/install.sh --version 0.0.28 --root "$PWD/build/stock-root" --no-default
ln -s stock-root/toolchains/v0.0.28 build/stock

# the tool, then the compiler and its std store. Stock rejects std's own pthread mutex exports, so it
# builds the compiler from a temporary copy with every pthread_ export annotation in
# std/rt/smlock.blood removed; the std store is built from the tree as it is
(cd tools/suspend && ../../build/stock/blood build --release suspend.main -o ../../build/suspend)
./build/suspend setup

# the demo, stock and with the fork, then 10,000 clients for 10 s, 3 runs each, taking turns
./build/suspend demo
ulimit -n "$(ulimit -Hn)"
./build/suspend compare 10000 10 3

# build and exercise the executable and library wait cases on both compilers
taskset -c 0-5,12-15 ./build/suspend cases 6

# two programs from this repository that use tasks, a server (webhook-hub) and a parallel CLI
# (bgrep): each one's tests with the fork, then stock against the fork on the same work, then profiles
for app in webhook-hub bgrep; do
  ./build/suspend apps test "$app"
  ./build/suspend apps compare "$app" 6
  ./build/suspend apps profile "$app"
done

# the local library host alone, with and without --loop-checks
./build/suspend locks check 60
./build/suspend locks report 5
./build/suspend libdemo

# a program of your own
./build/suspend build tools/suspend/join jointest.main build/join
./build/join 5000
```

For your own program, run `./build/suspend build PACKAGE_DIR module.main OUTPUT`
from this directory. This invokes the normal release build of `build/fork/blood`.
Port 8080 must be free for `compare` and port 3001 for `apps`. Adjust the CPU list for your system.
`apps` needs `/dev/shm`, where webhook-hub's database goes, and leaves its timings and profiles in
`build/apps/NAME`.
`compare` watches each server for 5 s after its load, then stops it with SIGTERM. A server that ends
any other way fails the run, with its exit status in the message.
The `cases` argument supplies the timeout in seconds for each process.

## Libraries

`libdemo` builds [one Blood package](tools/suspend/libdemo/app/main.blood)
with `build --release --emit cdylib libdemo` and runs the
[local C host](tools/suspend/libdemo/host.c). No C++ compiler or pass plugin is needed. At
`7e6945a60`, `build/suspend cases 6` ran it at 1 carrier and at the default (8):

| | stock 0.0.25 | this branch |
|---|---|---|
| a 300 ms call, then a 100 ms call, one host thread | one after the other, 401 ms | both return pending at 0 ms; B answers at 100 ms, A at 300 ms |
| seven further exports (repeated waits, sleep, flag, indirect call, notify, trap) | answer without pausing | pause and resume as the host expects |

The host provides `blood_sm_current`, `blood_sm_set` and `blood_sm_wait_poll`, and re-enters a call
on the thread that started it. Only an export whose arguments and result are plain register values can
pause this way; other exports, and a host without the hooks, run synchronously. `fork` jobs inside a
library run on the library's own carriers. This is a test host, not an application server.

## Kernel filter

`blood build --kernel-filter` makes a Linux x86_64 program's `main` start by installing a seccomp and
Landlock filter, built from the services `main` declares and provides and never wider than the
package's `caps`. C constructors have run by then, and a thread one of them started is not under
Landlock. `--filter-dir DIR` narrows what a file system right reaches to one folder; every filtered
program can still read the system library folders and a few other places, and one with the right to
start programs can read and run every file. A program with the network right can connect anywhere.
The filter is off by default. [What it gives, stops and leaves
open](docs/suspend-decisions/kernel-filter.md).

## Long turns and C locks

A task that computes, or blocks in a C call, for about a millisecond no longer holds up the tasks
queued behind it: another thread takes over its queue. A task that holds a `pthread` mutex or rwlock
stays on its thread without any mark, and `std.tasks.pinned` does the same for other per-thread state.
A child can borrow a recursive lock its joining parent holds. This costs lock speed, memory and, on
the demo server, 6.5% of requests a second: [the numbers and the known
debts](docs/suspend-decisions/stuck-threads.md).

## Blood releases

[A workflow](.github/workflows/suspend-release.yml) looks every six hours for a Blood release that this
branch or `live-edit` does not have. For each it opens its own pull request that merges it, assigned to the
repository's owner, runs that branch's checks on it and comments with the result and a link to the run. A
merge with conflicts opens a draft with the markers committed and runs no check; that run fails, as does one
with a failed blocking check. Each pull request keeps `.github/workflows` as the branch it merges into has
it, because the run's token may not change those files, and lists upstream's changes to them. Upgrade notes
and migration rules are not checked. Nothing is merged by the workflow.

## Image

[A workflow](.github/workflows/suspend-image.yml) builds the image for each push to `suspend` and
publishes it as `ghcr.io/donvargax/blood-suspend:COMMIT`, where `COMMIT` is the full 40-character id of
the pushed commit. The same image is also tagged `VERSION.RUN`, such as `0.0.28.123`: the Blood release
it is on, then the workflow's run number. Compared part by part as numbers, a higher tag is a newer run.
The same run checks that image: `check`, the runtime tests, the wait cases, a live edit, programs
built with the kernel filter, an offline app and a release `libdemo` library built with the image's own
Clang block publishing, as do the lock and progress cases; the library and compiler tests, speed runs, the lock report, the two programs' jobs and an
anonymous pull only report.
[suspend-checks.yml](.github/workflows/suspend-checks.yml) holds the checks that block and
[suspend-reports.yml](.github/workflows/suspend-reports.yml) the library, compiler, speed and program
runs. A program's job keeps its timings, profiles and both builds as the artifact `app-NAME`. A
commit has an image only if its blocking checks passed.
To build it yourself:

```sh
docker build -f tools/suspend/Dockerfile -t blood-suspend .
```

`/opt/blood-suspend` in it holds `blood`, `share`, `std-store`, the
licences and `src` (`std`, `pkg`, `package.blood`). Another image copies that folder instead of compiling
the compiler. The recipe targets x86-64 Linux with Ubuntu 24.04 and LLVM 23 (23.1.8 or later, from the apt repository at
apt.llvm.org).

It also holds `v1/pkgs/native`, the pinned static AWS-LC and Argon2 archive for x86-64 Linux that
`crypto.awslc` and `tls.awslc` link. The image build downloads it with `blood pkg fetch`. A build that
uses either package and has no network needs it in its own writable cache first:

```sh
export BLOOD_CACHE_DIR=/tmp/blood-cache
mkdir -p "$BLOOD_CACHE_DIR/v1/pkgs"
cp -R /opt/blood-suspend/v1/pkgs/native "$BLOOD_CACHE_DIR/v1/pkgs/"
```

The image leaves `BLOOD_CACHE_DIR` unset; `/tmp/blood-cache` is an example, and any writable folder
outside the source tree will do. Run the build with the same value. If `BLOOD_PKG_CACHE` is set, copy `native`
into that folder instead. This covers these archives only: not other targets, and not any other
package or dependency a build may need to fetch. An image that copies `/opt/blood-suspend` gets the
archive with it and still needs this copy step.
The tests and measurements above used LLVM 23, outside this image.

The nine images published for commits up to `70df852a1` have LLVM 20, which has a limit: it cannot
build `libdemo` with `--release --emit cdylib`. Clang stops on `llvm.coro.end` ("Intrinsic has
incorrect return type"). With one of them, use its compiler with LLVM 23 for such a library. The first
commit whose image has LLVM 23 is `17d787f32`.

### Images and builds with the `std.sync` refusal

These five published versions can refuse a downloaded package that uses `std.sync`, such as one
calling `Mutex.with`, although stock Blood accepts it. The error begins:

```
[access] rejected service_wiring: `std.sync.Mutex.with` uses the machine itself
```

Each has an image tagged with its full id:

- `ghcr.io/donvargax/blood-suspend:187e239cc9a92124db4b95df0b37487341ad3094`
- `ghcr.io/donvargax/blood-suspend:467d0cdbca0228ca41e3e22d305bea4a467859d2`
- `ghcr.io/donvargax/blood-suspend:212d56b04508102f13c3a7e5cdb4b2c17475a89a`
- `ghcr.io/donvargax/blood-suspend:ea9622c6017233df2887502e897873c8ad982922`
- `ghcr.io/donvargax/blood-suspend:3488a2a47362493bebf9c69994f15e1b2bf1cdd8`

It is fixed from commit `5cc0b3d5eceb5b07e9ae296fa934bc57838061f0`.

## A server that keeps the source

`blood --truth-serve STORE ROOT DB` keeps a program in a store, one record per top-level item, and holds
its source in memory. It takes edits on stdin, checks the whole program and records a change only when
it passes. `try` checks a change and runs the tests you name without recording it. The protocol is
described at the head of [`compiler/drive/truth/serve.blood`](compiler/drive/truth/serve.blood). It
also makes `check` faster after an edit that adds names. It has no limit on memory or time, and a stale
write is noticed only when the same definition changed. Its end-to-end scenarios belong to the program
that uses it and are not in this repository.

### Loop checks

A build has no loop checks unless it asks for them:

```sh
# without checks, the default
blood build --release --emit cdylib libdemo -o libdemo.so
# with checks
blood build --release --emit cdylib libdemo -o libdemo.so --loop-checks
```

`./build/suspend build` passes no flag; call `build/fork/blood build --loop-checks` for a program with
checks. With the flag the compiler emits a check on loop back edges outside `std.rt`, `std.sync`,
`std.tasks` and `std.sys`, in the standard library's code too, and drops memory attributes for affected
functions. An embedding host sets the thread's word through `blood_cpu_flag_addr`; the next check refuses
the call. A library built without the flag exports the same function, and setting the word does nothing.
The flag works on `build` only, not on `run` or `test`, and not with `--emit ir`.

The cost has not been measured. Fork builds from `7ce93f84` up to the commit that added the flag had
checks in every build, so measurements of those compilers include them.

## What was run, and what does not work

### Case results

The cases are in [`tools/suspend/cases`](tools/suspend/cases); each runs in a fresh process with a
6 s timeout, at 1 carrier (`BLOOD_THREADS=1`) and at the default, plus `steal` at 2. A "carrier" is
one of the loop's threads.

**At `73b857cb` and `87ba40d1`** the command `taskset -c 6-11 build/suspend cases 6`
gave **284 of 284** expected outcomes, exit 0, with a default width of 6. Both builds
also passed with `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`. The four timeouts per run
were stock Blood's 65-reader case in both build modes at both widths. The library
demo returned pending at 0 ms and answered at 100 and 300 ms on the first build,
101 and 300 ms on the second, at both widths with normal settings. A single carrier
still took about 1.5 s to run the probes queued behind a computing task in one
library run.

**At `7e6945a60`** (`build/suspend cases 6`, unpinned, Intel i7-4790K, 8 logical CPUs, x86-64 Linux,
LLVM 23.1.4, other work on the machine): **284 of 284** expected outcomes, exit 0: 71 each for stock
executables, stock libraries, this branch's executables and its libraries (35 cases at both widths,
plus `steal` at 2).

**At `3c936610`** the same command, then with 31 cases, gave **252 of 252** expected outcomes for
stock and this branch, executables and libraries (pinned to 10 of 16 logical CPUs, default 10).

The rows below are the executable results at `7e6945a60`. "OK" means the case's own check passed.

| case | stock 0.0.25 | this branch, 1 and default carriers |
|---|---|---|
| a task forks a task and joins it (`join`); 100 such tasks (`fan`) | OK | OK |
| channel, mutex, semaphore, latch, barrier, wait flag | OK | OK |
| SIGTERM, also with a task stuck (`term`, `stuck`) | exit 143 | exit 143 |
| your own SIGTERM handler (`handler`) | runs (exit 15) | runs (exit 15) |
| `cancel` of a task in a 2 s sleep, 10 ms after it starts | ends after about 10 ms | ends after about 10 ms |
| FIFO open and read while a sibling writes (`fifo`) | OK | OK |
| `open`, `write`, `fsync`, `pread` in a task (`flush`) | OK | OK |
| `poll` with 0 or 2 descriptors, `/dev/null`, a negative or repeated descriptor, zero timeout, ready, error, pipe | OK | OK |
| pipe read, `epoll_wait`, thread join, `Clock.sleep`, reads that must return at once | OK | OK |
| 65 tasks reading one pipe (`readers`) | **stuck until the timeout** (expected: they fill the blocking pool) | OK |
| 200 sleeping `fork` jobs | 202 threads | 2 threads at 1 carrier, 9 at 8 |
| 200 sleeping `std.sys.Thread`s | 201 threads | 201 threads: only pool jobs are converted |
| probes queued while one task computes for 1.5 s, 2 carriers | last one in 0.03 ms | last one in 0.08 ms (idle carriers take new jobs) |
| division by zero in a task | exit 101 | exit 101 |
| arena blocks held across a sleep, 200 tasks, 20 rounds | no wrong values | no wrong values seen; not a proof |
| 5,000 waits on one descriptor (`wave`, not run here) | not rerun | not rerun |

Still true: with 1 carrier a computing task makes every other task wait. A parked task stays on the
carrier that started it. An unlisted blocking C call holds its carrier.

### Runtime tests

At one carrier all 49 carrier and slab tests passed at `73b857cb`. The compiler
at `87ba40d1` passed 53 of 53 with both ordinary settings and scrubbing with no
cache. The same checks passed after `a7a80b31` changed the frame test to use an
already due timer and `448665a4` tested empty and ready zero-time epoll calls.
In separate one- and ten-carrier probes on both builds, closing
a descriptor after 3 ms woke an untimed single-descriptor poll about 250 ms
after the wait began. The poll reported `POLLNVAL`. At `87ba40d1` a 275 ms
finite poll through the recheck took 275.133–275.424 ms, and a 50 ms sleep took
50.114–50.750 ms. These ranges do not bound late wakes on a busy carrier.

The larger runtime, sync, task, poll and network selection at `73b857cb` passed
1,257 of 1,268 tests with 4 more skipped. A scrubbed carrier, slab, poll and
socket selection at `87ba40d1` passed 168 of 172. The same four network cases
failed at `5eef74439`, `73b857cb` and `6d01daa7`. Two expect native pool handoff
tokens on task carriers. The other two race multiple accepts on the same
listener against cancellation. One hit its 5 s timeout and one failed its
connection count check. The single accept loop in the HTTP comparison does
not test that race. Two deterministic-task cases timed out under native
execution even with 180 s per case on both the start and integration builds.
Both also rejected a fixture that expected to compile without `.Scheduler`.

Not rerun at `7e6945a60`. At `d2fd9f39`: native `std/sync` and `std/rt` 942 of 943 (4 skips) and 33
of 33 VM tests. The one native failure was a sandbox refusing a Unix socket; run with permission it
exposed a hang in `accept4`, fixed in `1a163f23`, after which that test passed alone at default width
and at 1 carrier.

### A real consumer: Vexxel

[Vexxel](https://github.com/donvargax/vexxel) 0.5.0 uses this fork at `467d0cdb` for native apps,
with LLVM 23. Stock Blood builds its server.

## Speed

The measurements in this section, and the library table above, were taken on the fork as it was
on Blood 0.0.25. They have not been rewritten for the move to later releases.

### Compiler and link pass on the same CPUs

The server and load tool are unchanged from Myaku `d9e981ac0`. Each client sends another
request as soon as it receives a reply. The server waits 50 ms per request. Both processes
shared CPUs `0-5,12-15` on a Ryzen 9 7940HS (8 cores, 16 logical CPUs, 23.5 GiB of RAM
visible to Linux under WSL2). Builds and tests used CPUs 6–11 and stopped for timings.
Each run started with less than 3% CPU use on each group over the previous second.

Stock Blood 0.0.25 built the development compilers at `5eef74439` (B) and `73b857cb` (I).
Each compiled its own standard library and built the server with `build --release`,
LLVM 23.1.4. L is the earlier full-LTO C++ link pass server supplied for `3ccac2020`
(same code as `ff1dbef38`). It was reused as built. This comparison includes the link
mode and runtime differences. In particular, for calls it converts, L tests socket
readiness before `recv` and `send` without checking `MSG_DONTWAIT`. It also treats a
timed park as a sleep that scope cancellation cannot end early. The current implementation
honors the flag and lets cancellation wake a parked sleeper.

Each width ran six rounds in order BIL, ILB, LBI, BLI, LIB, IBL. Each start used a
fresh server and `load http 127.0.0.1:18990 10000 6` with server counters from
`perf stat`. Rates are requests per second rounded after calculation. MAD is the
median absolute deviation.

| build | carriers | six rates in round order | median | MAD |
|---|---:|---|---:|---:|
| B | 10 | 115827, 129406, 129234, 126252, 122708, 120941 | 124,480 | 4,146 |
| I | 10 | 130695, 137916, 140162, 137987, 140094, 137076 | 137,951 | 1,509 |
| L | 10 | 157687, 139637, 161380, 161417, 161560, 164125 | 161,398 | 1,444 |
| B | 1 | 36336, 36418, 36716, 36144, 36431, 30228 | 36,377 | 143 |
| I | 1 | 37540, 37233, 37402, 37066, 37921, 34596 | 37,317 | 237 |
| L | 1 | 52031, 51603, 51987, 50391, 50399, 50531 | 51,067 | 672 |

At 10 carriers the integrated median was **10.8% above B and 14.5% below L**.
At one carrier it was 2.6% above B and 26.9% below L. All 36 runs connected and served
10,000 of 10,000 with zero reported errors. All servers survived the first second after
the load exited. B and I then ended on SIGTERM and L's handler exited 143. The server's
`Threads` count from `/proc/<server-pid>/status`, sampled once 1 s after starting
`perf stat`, was 11 at default width and 2 at one carrier. These short runs share
the machine with the load generator. The slowest one-carrier B run was 17% below its
median.

### Where the remaining time went

User-cycle samples during the same load showed work in socket polling, frame
allocation, timer removal and clock reads. Full LTO on I reduced instructions,
but its median rate in six alternating pairs at ten carriers was 0.5% lower.
The release link settings stayed the same.

At `6d01daa7`, parking a short socket retry directly removed two readiness
probes and several resumable calls. In four pairs against I, the median
rose 3.0% at ten carriers and 11.2% at one. The four-child heap and timer
wake checks together raised the median another 2.1% and 2.8% in a separate
six-pair comparison against `6d01daa7`. All six runs used fewer user cycles
per response than any of the six controls at each width. The paired 95%
intervals for the rate ratios were 1.002–1.073 and 0.993–1.109. Neither
establishes a 2% throughput improvement.

Larger heaps benefited most. In an isolated test of a million insertions
and removals, cancelling every third task, the new heap took 24.8 ns per
pair against 49.2 ns at 10,000 timers. At 1,000 timers it took 14.5 ns
against 13.3 ns. These are medians of six runs with no socket traffic.
The new layout doubles the array storage per timer.

### All four builds in alternating order

F is `87ba40d1`, rebuilt from stock with its own sealed standard library.
The server matched the combined trial byte for byte. Each width repeated
the same 6 s Myaku load with all four builds in order BILF, IFBL, FLIB,
LBFI, BLIF, LFBI, FILB, IBFL. Each build ran twice in each position.
Use the controls from this series when comparing F.

| build | carriers | eight rates in round order | median | MAD |
|---|---:|---|---:|---:|
| B | 10 | 133539, 123066, 129068, 131380, 128384, 131432, 131709, 126004 | 130,224 | 1,662 |
| I | 10 | 145834, 135160, 139149, 138147, 138321, 139329, 127546, 137660 | 138,234 | 1,006 |
| F | 10 | 142501, 146571, 142519, 143386, 144647, 148506, 148225, 147165 | 145,609 | 2,420 |
| L | 10 | 163940, 158066, 162133, 160949, 162791, 163282, 144250, 165217 | 162,462 | 1,495 |
| B | 1 | 36225, 35485, 35927, 35482, 35841, 36768, 33165, 34714 | 35,663 | 413 |
| I | 1 | 38262, 37984, 37637, 38040, 38074, 38475, 38303, 37934 | 38,057 | 164 |
| F | 1 | 43582, 43648, 42012, 43101, 43508, 43029, 42885, 43375 | 43,238 | 307 |
| L | 1 | 52063, 50639, 51730, 51681, 51120, 51407, 46427, 52676 | 51,544 | 471 |

At ten carriers F's median was **11.8% above B, 5.3% above I and 10.4% below L**.
It beat I in seven rounds. The median p99 latency fell from 157 to 138 ms
against I, but the p99 for the first response rose from 286 to 326 ms.
Server user cycles per completion fell from 23,967 to 19,538, still well
above L's 10,219. Counters include dialing and disconnects while the load
tool runs and exclude kernel execution.

At one carrier F's median was **21.2% above B, 13.6% above I and 16.1% below L**.
It beat I in all eight rounds. At ten and one carriers the 95% paired bootstrap
intervals for the F/I rate ratio were 1.024–1.084 and 1.118–1.143 respectively
(2,000 resamples). The small sample and the shared machine limit precision.

All 64 loads connected and served 10,000 of 10,000 with zero errors. All servers
survived the one-second disconnect check. B, I and F ended on SIGTERM and L
exited 143. The same thread sample as above showed 11 threads at ten carriers
and 2 at one. Three starts waited for quieter CPUs. All completed runs count.

### Earlier 10-second runs

These used Myaku's demo at `d9e981a`, unchanged (50 ms a request), `load http 127.0.0.1:8080 10000
10` (10,000 clients, 10 s), server and load tool both pinned with `taskset -c 0-5,12-15`, Ryzen 9
7940HS (8 cores, 16 logical CPUs), Linux under WSL2, LLVM 23.1.4. **These are quick runs.** No speed
was measured at `7e6945a60`.

| build | carriers | runs | served | threads | errors | requests/s |
|---|---|---:|---:|---:|---:|---:|
| stock 0.0.25 | 10 | 3 | 254 | 255 | 430 to 529 | 5,018 |
| this branch, `1a163f23`, release | 10 | 3 | 10,000 | 11 | 0 | 147,533 to 149,578 |
| this branch, `1a163f23`, release | 1 | 1 | 3,833 | 2 | 0 | 34,118 |
| stock 0.0.25 | 1 | 1 | 254 | 255 | 528 | 5,020 |
| diagnostic: `6541e095` plus the change in `9b04d98d` | 1 | 1 | **10,000** | 2 | 0 | 27,544 |
| diagnostic: same build | 10 | 1 | 10,000 | 11 | 0 | 121,232 |
| earlier C++ link pass, sources of `ff1dbef38` | 10 | 3 | 10,000 | see below | 0 | 174,646 to 176,645 |

`threads` is the `Threads` line of the server's `/proc/<server-pid>/status`, sampled once per run
5 s after the server started. The load started 0.25 s after the server, so the sample is about 5 s
into the 10 s run; it is not a peak or an average. Where a row has several runs, each read the same.

The diagnostic program was a release build made by a development compiler. The C++ pass rows were
measured separately (1-minute load 1.3 to 4.5 before each run), with median latency 54 ms and 99th
percentile 81 to 94 ms, 11 threads, 28 MB. The diagnostic default-width rate was lower than the
`1a163f23` runs. Those runs alone do not establish a cause.

The load tool stops counting before all server-side disconnect handling has finished. A zero
error count alone cannot show that the server survived. At `5eef74439`, keeping
`std.rt.enter_blocking` on the calling thread fixed a crash during that cleanup. The server
stayed up in 20 of 20 runs with the fix, compared with 4 of 20 without it.

## The changes

| commits | change |
|---|---|
| `89b5e89e` to `10b95b8e` | wait cases; pause reachability over the call graph |
| `c9085521`, `574cc188`, `33f95c62` | resumable frames emitted by the compiler; joins and `std.sync` waits park; executable C++ pass removed |
| `769e3c1a`, `f5492ac0`, `3bdf01bc` | SIGTERM left to the program; poll and socket calls park |
| `0947b691` to `c7845d46` | timed wakes, file I/O, `epoll_wait`, thread joins, clock sleeps |
| `893ef50a`, `9e18bb66`, `fcb62cc0` | idle carriers take new jobs; VM tests stay on VM fibers; separate native and resumable bodies |
| `3471a697`, `e7c17bfb`, `f431347d` | thread-join cases, the `cases` command, unwind state switched with tasks |
| `3c936610` | library calls emitted by Blood; library C++ plugin removed; ThinLTO default for release libraries restored |
| `d2fd9f39`, `1a163f23`, `6541e095`, `9b04d98d` | finite polls, `accept4`, shared-pipe readers, queued jobs admitted per turn |
| `363ca840`, `bb2429e5`, `7e6945a6` | library address waits pause and traps restore the host slot; variadic `open` checked; each suspended library call keeps its arena and task context |
| after `7e6945a6` | test and documentation fixes: `BLOOD_CHECKOUT_FULL` listed as a setting, loop-check and host-hook expectations |
| `5eef74439` | keep the blocking handoff on the calling thread, including in a task |
| `333320520` to `31149fa4` | `--truth-serve`, the server that keeps a program in a store, and `try` |
| `7ce93f84` | CPU-budget check in app loops and `blood_cpu_flag_addr` |
| `e0cefee4` | image recipe |
| `60c3f433`, `9d03fda0`, `73b857cb` | thread-owned waits, direct nonblocking calls, epoll with close rechecks and reusable task frames |
| `6d01daa7` | park short socket retries directly after a nonblocking attempt |
| `a12ba1eb`, `22896b69`, `87ba40d1`, `a7a80b31` | store deadlines in a four-child heap, test the frame table across a park and distinguish timer expiry from readiness |

The compiler at `87ba40d1` passed 11 focused regressions, including the
`enter_blocking` boundary, the other six thread-owned waits and the checks for
`BLOOD_CHECKOUT_FULL`, loop checks and library host hooks. The broader compiler
selection at `73b857cb` passed 208 of 217 on its first run. Four sanitizer
checks passed on rerun with process access. Five fixture failures reproduced
on `5eef74439` as well, four at link time and one in a C test harness.

A plain `wasm32-unknown-unknown` library export linked at `73b857cb` and
`87ba40d1`. A `wasm32-wasip1` program using two forked tasks failed to build
at both and at `5eef74439`. The compiler rejected the Linux-only
`__errno_location` reachable from `std.rt.sm_set_errno`. No WebAssembly
program was run.

## Numbers and settings

The implementation and the checks use these settings.

- Carriers: the pool's width (`BLOOD_THREADS` or one per CPU; Blood's own maximum of 4096).
- Blocking pool: Blood's default of 64 threads and a queue of 1024; when the queue is full the task
  yields and tries again.
- A blocking call handled for a task takes at most 6 arguments; one with more runs on the carrier.
- Wait addresses are hashed into 256 lists. Each carrier's four-child timer heap starts at
  256 entries and doubles. An entry stores the task and its deadline together, taking 16
  bytes instead of 8. Each group of four children occupies 64 bytes. This halves the
  tree depth for large heaps without rounding deadlines. With 10,000 timers on a single
  carrier, the array grows to 16,384 entries (256 KiB) and keeps that capacity.
- One extra epoll descriptor per carrier. Failure to create it or register the wake descriptors
  exits 70. A turn collects up to 256 events. More stay ready for later turns. The descriptor
  table grows to the larger of twice its prior capacity and the descriptor number plus one.
  It uses 8 bytes per slot, so sparse high descriptors can be expensive. Each carrier record
  takes 256 bytes and each task record 368 bytes. Long idle descriptor waits can cost four
  extra probes a second.
- Each carrier keeps 16 free lists for task frames, in 64-byte steps through 1,024 bytes.
  These retain each size class's high-water allocation until process exit. Larger frames,
  frames needing alignment above 16 bytes, threads without a table and builds run with
  `BLOOD_RT_NOCACHE=1` use libc directly.
- A queue whose task turn has run for 1 ms moves to another thread; the monitor looks every 50 µs
  and parks after 200 looks with nothing running. A wait in C for a taken recursive or error-checking
  mutex is retried after 20 µs, doubling to 1 ms. None of these refuses work.
- `locks check` is given 60 s per case in CI. `locks report` records a case that has not ended after
  60 s and runs each case 5 times, with 100 tasks blocked in C and 1,000 parked.
- The loop exits with status 70 when it cannot go on (for example no memory or no thread).
- `cases` allows 6 s per process with the argument above, then 1 s before a forced kill.
  It uses 65 pipe readers, 200 jobs and threads, 5,000 waits in `wave`, a 1.5 s computing task
  and a 750 ms bound for its probes above one carrier, and a 2 s sleep cancelled.
- `compare`: port 8080; checks every 10 ms whether the server listens yet, with no time limit; the
  README's inputs are 10,000 clients, 10 seconds, 3 runs. After each load it
  watches the server for 5 s before stopping it; a later death is not seen.
- Myaku's load tool gives up connecting after 4 s and dials with 256 workers.
- The 6 s comparisons above used port 18990 and an open-file limit of 1,048,576.
  The local runner deferred a start at 3% busy on either CPU group, checked for a
  listener up to 500 times at 10 ms intervals and gave the load 30 s after the
  1 s thread sample to finish. It checked survival 1 s after disconnect. A later
  crash would escape that check.
- The local C host is compiled with `-O2 -rdynamic`. Its two waits are 300 and 100 ms.
- Open files, the listen backlog and the process limit are your machine's. Raise the open-file limit
  as above: at 1024 an earlier run stopped at 988 tasks.

## Licences

Blood is MIT, copyright Anomaly: [LICENSE](LICENSE), unchanged. The changes on this branch are MIT:
[LICENSE-suspend](LICENSE-suspend). The demo is [Myaku](https://github.com/NathanFlurry/myaku)'s,
fetched at `d9e981a` and not copied here; its MIT notice is in
[tools/suspend/LICENSE-myaku](tools/suspend/LICENSE-myaku).

---

Blood's own README follows.

<div align="center">

<img src="docs/assets/blood.svg" alt="Blood" width="320">

**A stupidly fast language for building anything.**

[Website](https://blood-lang.org) · [Get started](#get-started) · [Guide](docs/guide/README.md) · [Examples](examples/README.md)

</div>

<p align="center">
  <a href="README.md">English</a> |
  <a href="README.zh.md">简体中文</a> |
  <a href="README.zht.md">繁體中文</a>
</p>

https://github.com/user-attachments/assets/57507bdd-90f0-4909-9957-9301376fa681

> [!WARNING]
> **Blood is early pre-alpha and will change a lot, with no backward compatibility before 1.0.**
> The ownership checker has [known gaps](.github/SECURITY.md#what-blood-does-and-doesnt-protect). For cryptography and TLS, see [Cryptography and TLS](#cryptography-and-tls).

Blood is a general-purpose programming language. It compiles to native code and WebAssembly.

- **Incremental checks.** `blood check` reuses earlier results, and `blood test` skips tests whose results can't have changed. In Blood's own 3.6 million lines, checking a one-line change to a compiler function took about 0.2 seconds.
- **Easy to test.** Functions list the services they use, such as the file system or the clock, so tests can replace them. The compiler resolves service calls at compile time.
  - **Property-based testing** runs a test with generated input and shrinks failures to small examples.
  - **Model checking** tests a condition in every reachable state of a finite model, using the [`verify`](pkg/verify/) library.
- **Memory safety.** Blood checks ownership at compile time, with no garbage collector and no lifetime parameters.
- **Structured concurrency.** Tasks can race, run in parallel or have a time limit. A scope waits for all of its tasks before it returns.
- **Compile-time code generation.** `@derive` generates JSON, command-line and HTTP code.
- **Batteries included.** The repository includes libraries for [native UI, SQL, HTTP and more](#batteries-included).
- **Small WebAssembly.** Our benchmark module is [25% to 27% smaller than the Rust version](bench/wasm/README.md#size) after gzip compression.

## Get started

Run these commands in a terminal:

```sh
curl -fsSL https://blood-lang.org/install.sh | sh
export PATH="$HOME/.blood/bin:$PATH"

blood new hello && cd hello
blood test
blood run
```

Or paste this prompt into your coding agent:

```text
Set up Blood from https://github.com/anomalyco/blood and read its skill.
```

| Platform | Needs |
|---|---|
| macOS 15+ on Apple Silicon | Xcode Command Line Tools (Apple Clang 17+ or Clang 18+) |
| Linux x86-64 | glibc 2.27+, Clang 16+, an Intel Haswell or AMD Zen CPU or newer |
| Linux arm64 | glibc 2.27+, Clang 18+, an AWS Graviton2 or Raspberry Pi 5 CPU or newer |
| Windows 10/11 x86-64 | Experimental, see the [Windows guide](docs/windows-bootstrap.md) |

To build for older CPUs, set `BLOOD_CPU=generic`. WebAssembly builds need `wasm-ld`. See [`docs/targets.md`](docs/targets.md) for all `--target` values.

On macOS and Linux, `blood update` installs the latest release, and Blood downloads the compiler version a project pins if you don't have it. On Windows, run the installer again. To migrate a project across releases on macOS or Linux, run `blood rewrite --to X.Y.Z` (preview; add `--apply` to write); see `blood guide upgrading`. Blood sends no usage data and never checks for updates by itself.

Starting in v0.0.23, Blood keeps its cache outside your projects, in `~/.cache/blood` (`%LOCALAPPDATA%\blood\cache` on Windows). See [how to move, limit or clear it](docs/compiler-workflow.md#the-cache).

## Examples

Paste an example at the end of `main.blood` in the `hello` project and run `blood test`.

### Replace a service in a test

`provide` gives `page_size` an in-memory file system for this test.

```rust
fn page_size() -> u64 needs { std.sys.Fs } {
    let text = std.sys.Fs.read_text("page_size.txt") ?? ""
    std.num.parse_u64(text.trim()) ?? 25
}

test "read the page size from a file" {
    provide { std.sys.MemFs } {
        std.sys.write_text("page_size.txt", "50\n")?
        assert page_size() == 50
    }
}
```

### Find a pagination error

This property test fails because `page_count` rounds down when the last page is partly full.

```rust
fn page_count(rows: u64) -> u64 { rows / 25 }

test "all rows fit on the pages" (seed: u64, mut random: std.Tape) {
    let rows = random.pick(1000)
    assert page_count(rows) * 25 >= rows
}
```

With seed 0, `blood test` shrinks the input from 535 rows to 1 row. Running the printed `--replay` command shows `assertion_failed: 0 < 1`.

### Race two requests

`race` takes the first result, cancels the other simulated request and waits for it to stop.

```rust
test "the faster replica responds first" {
    provide { std.tasks.Tasks.Deterministic } {
        let source = race {
            { std.tasks.sleep(std.time.millis(40))?; "primary" },
            { std.tasks.sleep(std.time.millis(10))?; "replica" },
        }
        assert source == "replica"
    }
}
```

## Batteries included

Blood has its own libraries for native UI, databases, networking, data formats, compression and more. They live in the same repository as the compiler.

### Native apps

The `ui` library draws native windows on the GPU and includes controls, layout, text and animation.

<img src="docs/assets/ui.png" alt="A release checklist app with four switches, a progress bar and a Publish button" width="400">

This code draws the switches and the button, and handles their clicks. The [whole app](pkg/ui/examples/checklist.blood) is 59 lines.

```rust
v.col("card", ui.Box { style: card }) { mut v =>
    for i in 0..4u64 {
        if i > 0 { ui.kit.divider_h(mut v, "d${i}", .Dark) }
        ui.kit.switch(mut v, ITEMS[i], ITEMS[i], s.done[i], .Toggle(i), .Dark)
    }
}
ui.kit.button(mut v, "publish", label, btn, .Dark, .Publish)
```

```rust
fn on(mut s: State, move msg: Msg, move cmds: ui.Cmds<Msg>) -> ui.Cmds<Msg> {
    match msg {
        .Toggle(i) => { s.done[i] = !s.done[i]; s.published = false }
        .Publish => s.published = true
    }
    move cmds
}
```

To run the app:

```sh
git clone https://github.com/anomalyco/blood && cd blood
blood run ui.checklist.main
```

On macOS, `ui` needs Xcode Command Line Tools 16.3 or newer. On Linux, it needs Clang 19 or newer, a Vulkan driver, `wgpu-native` v29 in `/usr/local`, and the development packages for Wayland, XCB, xkbcommon, FreeType, HarfBuzz and Fontconfig. Browser apps use the separate [`ui.web`](pkg/ui/web/) package.

### SQL

`sql` maps query results to structs. This example uses `bsqlite`, a SQLite implementation written in Blood. There is also a PostgreSQL client. To use it in a project, [add the packages](docs/guide/packages.md) `sql` and `sql.sqlite`.

```rust
@derive(sql.Row)
struct Order { customer: str, total: i64 }

test "find orders over 100" {
    provide { std.sys.Clock.Live, std.sys.Random.Live, sql.sqlite.Memory } {
        sql.exec_script("CREATE TABLE orders(customer TEXT, total INTEGER)")?
        let _ = sql.exec(
            "INSERT INTO orders(customer, total) VALUES(?, ?), (?, ?)",
            [sql.text("Acme"), sql.int(45), sql.text("Beacon"), sql.int(180)],
        )?
        let query = "SELECT customer, total FROM orders WHERE total > ?"
        let rows = sql.query_as<Order>(query, [sql.int(100)])?
        assert rows.len() == 1 && rows[0].customer == "Beacon"
    }
}
```

### HTTP and JSON

`@derive(http.Api)` generates a router and a client from one definition. The test calls the API without opening a socket. This example needs the `http` package.

```rust
@derive(std.Json, Eq, Show)
struct User { id: i64, name: str }

@derive(http.Api)
service Users {
    @http.get(path: "/users/{id}")
    fn get(id: i64) -> User
}

layer Users.Live: Users {
    fn get(id: i64) -> User { User { id, name: "Ada" } }
}

test "get a user" {
    provide { Users.Live, Users.Http.App, http.Call.Loopback } {
        assert Users.Http.Client { base: "http://local" }.get(42)?.name == "Ada"
    }
}
```

### More libraries

| Area | Packages |
|---|---|
| Apps and terminals | [`ui`](pkg/ui/), [`tui`](pkg/tui/), [`terminal`](pkg/terminal/), [`vt`](pkg/vt/), [`motion`](pkg/motion/) |
| Databases | [`sql`](pkg/sql/), [`bsqlite`](pkg/bsqlite/), [`pg`](pkg/pg/), [`redis`](pkg/redis/), [`kv`](pkg/kv/) |
| Networking and monitoring | [`http`](pkg/http/), [`grpc`](pkg/grpc/), [`jsonrpc`](pkg/jsonrpc/), [`otel`](pkg/otel/), [`metrics`](pkg/metrics/) |
| Cryptography and TLS | [`crypto`](pkg/crypto/), [`crypto.awslc`](pkg/crypto/awslc/), [`tls`](pkg/tls/), [`tls.awslc`](pkg/tls/awslc/), [`jwt`](pkg/jwt/) |
| Data formats | [`toml`](pkg/toml/), [`yaml`](pkg/yaml/), [`csv`](pkg/csv/), [`cbor`](pkg/cbor/), [`msgpack`](pkg/msgpack/), [`proto`](pkg/proto/), [`md`](pkg/md/) |
| Compression and archives | [`std.compress`](std/compress/) (deflate, gzip, zstd), [`lz4`](pkg/lz4/), [`xz`](pkg/xz/), [`snappy`](pkg/snappy/), [`zip`](pkg/zip/), [`tar`](pkg/tar/) |
| Text | [`regex`](pkg/regex/), [`diff`](pkg/diff/), [`fuzzy`](pkg/fuzzy/), [`syntax`](pkg/syntax/) |
| Images, audio and math | [`image`](pkg/image/), [`audio`](pkg/audio/), [`color`](pkg/color/), [`math`](pkg/math/) |

### Tools

The `blood` command builds, checks, lints, tests, benchmarks and profiles code. It also manages packages and includes a language server. [Editor support](editors/README.md) covers VS Code, Zed, Neovim and Sublime Text.

## Cryptography and TLS

Blood doesn't pick a crypto or TLS library for you. Packages like `http`, `grpc`, `pg`, `redis` and `jwt` ask for `crypto.Crypto` or `tls.Tls`, and you provide one in `main`:

- **AWS-LC (use this for real apps):** [`crypto.awslc`](pkg/crypto/awslc/) and [`tls.awslc`](pkg/tls/awslc/) wrap [AWS-LC](https://github.com/aws/aws-lc), an audited, production-proven fork of BoringSSL, plus the reference Argon2 library. Blood downloads it automatically and links it into your single binary, with nothing extra to install. Add them with `allow_ffi: true` in `package.blood`. (Our thin wrapper around them is new and hasn't been audited separately.)
- **Native Blood (in progress, unaudited):** `crypto.Unaudited` and `tls.Unaudited` are our own pure-Blood versions, with no C code. They're still in progress and haven't been audited yet, so use them for tests and experiments only (same for `std.crypto`, BLAKE3, `bls`, `kzg`, `merkle` and `secp256k1`).
- **No TLS:** `tls.Disabled` turns TLS off and rejects any TLS connection, for apps that only talk plain local `http://` or to an unencrypted database.

```rust
provide { crypto.awslc.Sys, crypto.awslc.Live, tls.awslc.Sys, tls.awslc.Live } {
    // http, grpc, pg, redis and jwt all use AWS-LC here
}
```

## Repository

| Directory | Contents |
|---|---|
| [`examples/`](examples/README.md) | Small programs |
| [`apps/`](apps/) | Applications including [`bgrep`](apps/bgrep/), [`bfd`](apps/bfd/) and [`bjq`](apps/bjq/) |
| [`std/`](std/) | Standard library |
| [`pkg/`](pkg/) | First-party packages |
| [`editors/`](editors/README.md) | Editor setup for VS Code, Zed, Neovim and Sublime Text |
| [`compiler/`](compiler/) | Self-hosting compiler |
| [`bench/wasm/`](bench/wasm/README.md) | WebAssembly benchmarks |
| [`skills/blood/`](skills/blood/SKILL.md) | Instructions for coding agents |

## Issues and license

Bug reports and ideas are welcome in [issues](https://github.com/anomalyco/blood/issues). We're not taking outside pull requests. Report security problems [privately](.github/SECURITY.md).

Blood is [MIT licensed](LICENSE).
