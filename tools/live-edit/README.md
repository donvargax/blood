# Blood with live editing

This branch is Blood v0.0.29 (`e81cbcb1`) plus a server that keeps a program's source and checks
each edit to it, and a build switch for a [kernel filter](#kernel-filter). The standard library and
the packages are stock's, and without that switch so is code generation, so a program it builds has
stock task and wait behaviour.

## What it adds

- `blood --truth-serve STORE ROOT DB` keeps a program in a store, one record per top-level item, and
  holds its source in memory. It checks the whole program with each edit in place and records the
  edit only when the check passes.
- `try` checks an edit and runs the tests you name without recording it.
- `check` after an edit that adds names binds the files the edit can reach instead of staging the
  whole program again. `BLOOD_CHECKOUT_FULL=1` turns that path off, to compare its verdict. A check of a named
  package that has its own store head takes the full stage, as stock does.

## Kernel filter

`blood build --kernel-filter` makes a Linux x86_64 program's `main` start by installing a seccomp and
Landlock filter, built from the services `main` declares and provides and never wider than the
package's `caps`. C constructors have run by then, and a thread one of them started is not under
Landlock. `--filter-dir DIR` narrows what a file system right reaches to one folder; every filtered
program can still read the system library folders and a few other places, and one with the right to
start programs can read and run every file. A program with the network right can connect anywhere.
The filter is off by default. [What it gives, stops and leaves
open](../../docs/suspend-decisions/kernel-filter.md).

## Requests

The server reads requests from stdin, one tab-separated line each, and first prints a reply of its
own when it is ready. A reply is `OK` or `ERR`, a tab, the length of the body in bytes, a newline and
the body. It ends when its input closes or on `quit`.

| Request | Does |
|---|---|
| `import DIR` | records a source directory; this is the only time source is read from files |
| `head` | the id of the recorded revision |
| `list PREFIX` | the definitions in files whose path starts with PREFIX |
| `read FILE LABEL` | one definition's text |
| `callers NAME` | the definitions that name NAME |
| `edit BASE N` | applies N operations against revision BASE |
| `try BASE N [TEST-ARGS...]` | the same, then runs `test TEST-ARGS`, and records nothing |
| `check`, `test ...`, `build ...` | the compiler verb over the recorded source |
| `export DIR` | writes the source out as files |
| `stats` | the server's memory use |

`edit` and `try` are followed by N operations. Each is a header line
`KIND FILE LABEL AFTER SIZE`, tab-separated, and then SIZE bytes of text. KIND is `create` (AFTER
names the definition it follows), `update`, `rename` or `delete`. LABEL is the declaration line up to
its parameters or body, such as `pub fn greeting`.

[`ci/main.blood`](ci/main.blood) is a complete session.

## Image

```sh
docker build -f tools/live-edit/Dockerfile -t blood-live-edit .
```

`/opt/blood-suspend` holds `blood`, `share`, `std-store`, `src` (std, pkg and package.blood), the
pinned AWS-LC archive in `v1/pkgs/native` and the licenses. The directory has the name consumers of
the suspend image use. The image is Ubuntu 24.04 with Clang and LLD 23 (23.1.8 or later) from
apt.llvm.org, x86-64 only. A program it builds needs the glibc of Ubuntu 24.04 (2.39) or a newer one.

The directories under `share` are owned by root with mode 0700, so another user cannot read them. A
consumer that runs as a different user has to open them when it copies `share`.

## Checks

[`live-edit.yml`](../../.github/workflows/live-edit.yml) runs on a push to `live-edit` and publishes
`ghcr.io/donvargax/blood-live-edit:<commit>` when the blocking jobs pass. To run the checks by hand,
put stock v0.0.29 in `build/stock`, this compiler with its `share` and `std-store` in `build/fork`,
a checkout of `e81cbcb1` in `build/stock-tree`, and LLVM 23 on `PATH`, then from the repository root:

```sh
(cd tools/live-edit/ci && ../../../build/stock/blood build --release live.main -o ../../../build/live)
./build/live edit
./build/live waits
./build/live suite editing   # or std, check, drive, backend, analysis, rest
docker build --network none --build-arg IMAGE=blood-live-edit tools/live-edit/offline
```

`suite` runs a set of test files with both compilers (`editing` is the live-editing tests, the others
cover `std/` and `compiler/`) and fails if this one
fails a test stock passes, or does not run a test stock ran. The tests of `pkg/` and `apps/` are not
run.

## Limits

- The server has no limit of its own on memory or time.
- An edit against an old revision is refused only when it touches a definition that has changed since.
- Linux is the only target tried.
- The fork's `--loop-checks` and state-machine tasks are not here; they are on the `suspend` branch.
