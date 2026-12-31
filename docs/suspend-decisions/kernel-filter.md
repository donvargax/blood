# A build can ask for a kernel filter

## Problem

A program that serves input from outside can be taken over through a flaw, such as a memory bug in a
C library it calls. Blood's `needs` and `caps` are checked when the program is compiled, so they do
not hold code that is no longer the code that was checked. The kernel can.

This protects the machine and the account that run the program. The attacker is someone outside who
reaches such a flaw. The owner, their machine and their build are trusted.

## Decision

`blood build --kernel-filter` makes a program's `main` start by installing a filter: a seccomp
allow-list, and a Landlock rule set for file paths, which seccomp cannot see. It cannot be lifted or
widened, and processes started afterwards keep it. C constructors have run by then, unfiltered. The
seccomp list covers every thread of the process, including one a constructor started; the Landlock
rules cover the thread that runs `main` and the threads it starts afterwards, not a thread that was
already running. Without the flag, which is the default, a program is built as before. Linux x86_64
executables only.

Nobody writes the filter. The compiler builds it from what `main` declares and provides:

- the services in `main`'s `needs`, and what the default layers built for them need;
- the services of every layer `main` names in `provide`, at what that layer really reaches: a layer
  in memory, such as `std.sys.MemFs`, costs nothing.

So a program whose `main` names what it uses keeps working unchanged. The package's `caps` stay the
author's hand-written ceiling, checked at compile time, and the filter is never wider than them.

A `main` that provides `std.sys.Host` gets everything the host has, within `caps`, and the build prints
a warning. It is not refused.

Blood has no way to name a folder, so whoever builds the program gives one: `--filter-dir DIR` narrows
what the `Fs` right reaches from the whole file system to `DIR`. It adds no right: without `Fs` it has
no effect. It does not take away what every filtered program can read (listed below) or what another
right opens, and with `Process` every file can still be read and run. There is no
option for hosts or ports. A kernel filter cannot limit a connection by host name or address: seccomp
cannot read the address a `connect` points to, and Landlock's network rules name ports. A program with
the network right can connect anywhere, and checking a declared host is the business of the code that
makes the connection. That code does not hold once the attacker runs their own.

The switch is part of the build's identity, so a database reused between builds with and without it
does not hand one build the other's program. A build with the flag is not answered from a stored
finished artifact: it closes the program each time, so its warning is printed each time.

### What a program that declares nothing gets

Memory, threads, waiting, clocks, signals to itself, reading and writing what is already open, asking a
terminal its size, reading the system library folders, `/usr/share`, `/proc/self`, the processor list,
cgroup files, `/etc/ld.so.cache` and `/dev/urandom`, and writing `/dev/null`. No network, no file
changes, no new programs.

| Right | What it adds |
|---|---|
| `Net` (also `Dns`, `Unix`) | socket calls for Unix, IPv4, IPv6 and netlink; reading the name lookup files in `/etc` and the resolver folders |
| `TlsRoots` (also follows `Fs`) | reading `/etc/ssl`, `/etc/pki` and `/etc/ca-certificates` |
| `Fs` | calls that change files; the whole file system, or with `--filter-dir` that folder |
| `Process` | `fork`, `exec`, `wait`, `kill`, any `clone`; reading and running every file |
| `Signals` (also follows `Process`) | waiting for signals and `signalfd` |
| `Tty` | every `ioctl`, `/dev/tty`, `/dev/pts` |

`std.sys.Env`, `Stdio`, `Clock`, `Random`, `Db` and the threads of `std.tasks` add no rule.
`io_uring` is never allowed, because seccomp does not see what it does. A C call grants nothing: an
`extern service` or `std.os.Libc` could be any call, so granting it would empty the filter.

A refused call returns `EPERM`, or `EACCES` for a path Landlock refuses. `clone3` answers `ENOSYS` so
that the C library uses `clone`. A kernel that refuses the filter ends the program with one line and
status 71.

## Not chosen

- **A filter the author writes**, as `seccomp` profiles usually are. It drifts from the program.
- **A filter built from `needs` alone.** Many programs write nothing there and provide the host inside
  `main`, so they would be refused everything.
- **A filter on by default.** A program that reaches the machine through its own C calls would stop.
- **Running apps as WebAssembly**, which confines them by construction. It is a different build and a
  different speed; this is for programs built natively.
- **Handing a listening socket to the program**, so that one that only serves needs no network right.
  Not built.

## Tradeoff

- `Net` is any address and port, `Fs` without `--filter-dir` is the whole file system, and `Process`
  is any program, which with `--filter-dir` can still read every file.
- It does not stop code inside the process from doing what the program may do, or from reading the
  program's memory and descriptors already open. Libraries loaded into the process share one filter.
- A program that reaches files or the network only through its own C calls gets no right for them and
  is refused at run time.
- Threads a C constructor starts before `main` are under seccomp but not under Landlock.
- A name lookup file replaced after start-up, outside the resolver folders, can no longer be read.
- A relative `--filter-dir` is read against the program's working directory when it starts. A folder
  that cannot be opened ends the program with status 71.
- A kernel without seccomp, or with a Landlock older than the file rights used here (Linux 6.10), ends
  the program. A program with `Fs` and no `--filter-dir` needs seccomp only.
- A library build refuses the flag, and test batches get no filter. The start-up cost measured in an
  earlier experiment was about 0.5 ms; the cost per request has not been settled.

## Held by

[`kernel_filter_tests.blood`](../../compiler/drive/kernel_filter_tests.blood) builds programs that ask
the kernel through a C call and runs them: the network right from `needs`, from a default layer and
from `provide`, `main` that declares nothing, `caps` narrowing the whole host, the warning, a folder,
an in-memory provider, and the same database across builds with and without the flag. They run on
Linux x86_64 only. The filter is [`kernel_filter.blood`](../../compiler/llvm/kernel_filter.blood).
