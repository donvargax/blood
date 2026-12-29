# Experiment: waits that pause (`suspend` branch)

This branch is an experiment on top of Blood v0.0.25 (`427981f4`). It is not part of Blood, not a
release, and not ready for real use. Read [what does not work](#what-does-not-work) first: some
programs that run fine on stock Blood hang here.

Stock Blood gives each waiting task an OS thread. Here a link-time pass turns code that waits into a
state machine, so a waiting call gives its thread back. Your code does not change. There are two passes:

- **Programs.** A forked task that waits in `recv`, `send`, `poll` or `sleep` is resumed by a run loop
  written in Blood, many tasks on one thread per CPU.
- **Libraries** (`--emit cdylib`). An export that reaches a wait returns with the call pending, and the
  program that loaded the library resumes it. See [libraries](#libraries).

The branch also changes the compiler for programs that hold such libraries, and has a
[Dockerfile](#image) for an image of the result.

With Myaku's demo web server, unchanged, stock Blood 0.0.25 served 254 of 10,000 clients and this
branch served all 10,000. [Numbers below](#measured).

## Run it

Tested on x86-64 Linux only. Needs `git`, `curl`, LLVM 23 (`clang`, `ld.lld`, `llvm-config`), `g++`,
and Go 1.27 for the demo's load tool (not for `libdemo`). Set `REPO` to where you got this repository.

```sh
git clone -b suspend "$REPO" blood-experiment
cd blood-experiment

# the stock 0.0.25 release, which builds this tree's compiler and is the comparison
mkdir -p build/stock
curl -fsSLO --output-dir build https://github.com/anomalyco/blood/releases/download/v0.0.25/blood-0.0.25-linux-x86_64.tar.gz
curl -fsSLO --output-dir build https://github.com/anomalyco/blood/releases/download/v0.0.25/SHA256SUMS.txt
(cd build && sha256sum -c --ignore-missing SHA256SUMS.txt)
tar -xzf build/blood-0.0.25-linux-x86_64.tar.gz -C build/stock

# the tool, then the compiler, its std store and the two link passes (about 10 minutes, 9 GiB of memory)
(cd tools/suspend && ../../build/stock/blood build --release suspend.main -o ../../build/suspend)
./build/suspend setup

# the demo, stock and with the pass, then 10,000 clients for 10 s, 3 runs each, taking turns
./build/suspend demo
ulimit -n "$(ulimit -Hn)"
./build/suspend compare 10000 10 3

# a program of your own
./build/suspend build tools/suspend/join jointest.main build/join
./build/join 5000

# a library whose wait pauses, and the host that resumes it
./build/suspend libdemo
```

For your own program: `./build/suspend build PACKAGE_DIR module.main OUTPUT`, from this directory.
It builds at full LTO from an empty cache and writes what the pass converted to `OUTPUT.pass`. If that
file says `no forked job reaches a wait`, nothing changed. Port 8080 must be free for `compare`.

## Libraries

`./build/suspend libdemo` builds [`tools/suspend/libdemo/app`](tools/suspend/libdemo/app/main.blood),
a library with one export that waits in `poll`, and runs [`host.c`](tools/suspend/libdemo/host.c) on it.
The host calls the export twice on one thread. Both calls return pending, and the second, shorter one
ends first:

```text
A (300 ms): returned at 0 ms, pending
B (100 ms): returned at 0 ms, pending
B: resumed, answered 200 at 100 ms
A: resumed, answered 600 at 300 ms
```

The pass is [`blood_suspend_lib.cpp`](tools/suspend/pass/blood_suspend_lib.cpp). A compiler loads it
on every release `--emit cdylib` link when `blood_suspend.so` is in its own folder, which `setup` does.
Without that file it makes plain libraries. `blood_sm_path()` in a built library answers 1 when the
pass made a state machine.

The host provides the `blood_sm_*` functions the pass calls: which call is running, where its result
goes, and, for each wait, whether to pause. The demo has only what one waiting export needs. The pass
says what the rest do. Overlapping requests through one export need more: a `std` or server package
that hands each request to a function named `http.host_call_*`. **This repository's `std` and `pkg/http`
do not**, so `http.serve` here does not take requests from a host.

## Image

```sh
docker build -f tools/suspend/Dockerfile -t blood-suspend .
```

`/opt/blood-suspend` in it holds `blood`, `blood_suspend.so` beside it, `share`, `std-store`, the
licences and `src` (`std`, `pkg`, `package.blood`). Another image copies that folder instead of compiling
the compiler. It is built for x86-64 with Ubuntu 24.04's LLVM 20: link with the same one, because lld
loads the pass. No image is published.

## A server that keeps the source

`blood --truth-serve STORE ROOT DB` keeps a program in a store, one record per top-level item, and holds
its source in memory. It takes edits on stdin, checks the whole program and records a change only when
it passes. `try` checks a change and runs the tests you name without recording it. The protocol is
described at the head of [`compiler/drive/truth/serve.blood`](compiler/drive/truth/serve.blood). It
also makes `check` faster after an edit that adds names. It has no limit on memory or time, and a stale
write is noticed only when the same definition changed. Its end-to-end scenarios belong to the program
that uses it and are not in this repository.

## Measured

These numbers are from before the compiler changes below, so their binaries have no loop checks.

`load http 127.0.0.1:8080 10000 10` (10,000 clients for 10 s, the demo taking 50 ms a request), three
runs each, stock and this branch taking turns, measured with the sources of
`ff1dbef38`; after it only this file and one comment in the pass changed. Machine: 16-CPU x86-64 (8 cores), Linux under WSL2, LLVM 23.1.4. Server and load tool were both
limited to 10 CPUs (5 cores, `taskset -c 0-5,12-15`); the 1-minute load was 1.3 to 4.5 before each run.
Expect other rates elsewhere: an earlier set with the other 6 CPUs fully busy gave this branch 98,000
to 108,000 requests/s.

| | stock 0.0.25 | this branch |
|---|---|---|
| clients served, of 10,000 | 254, 254, 254 | 10,000, 10,000, 10,000 |
| errors | 525, 528, 529 | 0, 0, 0 |
| requests/s | 4,989, 4,987, 5,020 | 176,645, 174,646, 175,398 |
| median latency | 50.3 to 50.4 ms | 54.2 to 54.4 ms |
| 99th percentile latency | 52 ms | 81 to 94 ms |
| server threads | 255 | 11 |
| server resident memory | 10 to 11 MB | 28 MB |

Stock's latency is that of the 254 clients it serves; the rest wait and fail.

## What does not work

### Libraries and the compiler changes

- **Loop checks are compiled into every program**, not only libraries: each loop back-edge outside
  `std.rt`, `std.sync`, `std.tasks` and `std.sys` reads a per-thread word that only an embedding host
  sets, and such a function loses its memory attributes. What this costs was not measured.
- A release `--emit cdylib` links at full LTO, where stock Blood uses ThinLTO.
- In a library the pass knows `poll`, `epoll_wait`, `epoll_pwait2`, `fsync`, `fdatasync`,
  `std.sync.WaitFlag.wait_timeout` and a host marker (`blood_host_park`). `std.tasks.sleep` does **not**
  pause with this repository's `std`, and neither do `recv`, `send`, `connect`, `accept` or file reads:
  they hold the thread. So do waits inside `std.rt` and `std.sync`.
- A function that waits and is passed as a value may keep the thread; the link prints a
  `blood-suspend: warning:` line when it can tell.
- A link fails when the exports reach more than one waiting call, or a variadic function waits.
- Only x86-64 Linux was tried.

### Programs

Each row was run as a plain executable, on this branch and on stock 0.0.25. "Converted" means a task
the pass turned into a state machine. A "carrier" is one of the loop's threads; there are as many as
the pool is wide (`BLOOD_THREADS`, or one per CPU). The poll, pool-only, work-stealing and arena
points also come from reading `std/rt/smloop.blood` and the pass.

| case | stock 0.0.25 | this branch |
|---|---|---|
| a converted task forks a task and joins it, 1 carrier | finishes | **hangs** |
| 100 tasks each fork one task and join it, 10 carriers | finishes | **hangs** |
| converted task waits on a channel with no time limit, 1 carrier | finishes | **hangs** |
| the same with a mutex held by a sleeping task, 1 carrier | finishes | traps as a deadlock, exit 101 |
| the channel and mutex cases at 10 carriers, two tasks | finish | finish (they happened to land on different carriers; no guarantee) |
| SIGTERM while a carrier is stuck like that | process ends | **signal is ignored**; only SIGKILL ends it |
| SIGTERM otherwise, after the first converted fork | ends, exit 143 | prints the loop's counters and exits 143; your own SIGTERM handling does not run |
| `cancel` of a task in a 2 s `sleep` | sleep ends at once | sleeps the full 2 s, then reports cancelled |
| reading a file (a FIFO) inside a converted task, 1 carrier | other task runs meanwhile | blocks the carrier and every task on it |
| `poll` that would wait, with 0 or 2 descriptors | returns | **process exits 70** |
| `poll` that would wait, on a descriptor `epoll` cannot watch (`/dev/null`) | returns | **process exits 70** |
| `poll` with zero timeout, a ready descriptor or an error; one pipe that would wait | returns | same as stock |
| a task queued behind one that computes for 1.5 s, 2 threads | runs at once | waits 1.5 s: no work stealing |
| 200 sleeping `std.sys.Thread`s | 201 threads | 201 threads: only `fork` jobs on the pool are converted |
| 200 sleeping `fork` jobs | 202 threads | 11 threads |
| division by zero in a task | process exits 101 | same: nothing new here |
| arena blocks held across a `sleep`, 200 tasks, 20 rounds | no wrong values | no wrong values seen. The loop does nothing about per-task arenas, so this is not shown to be safe |

A task whose only wait is one the pass does not know (a channel or a join with no `recv`, `send`,
`poll` or `sleep`) is not converted and runs on the pool as before. `accept`, `connect`, file reads,
`epoll_wait` and every other blocking call hold the carrier. Ordinary calls from `main` are untouched.

## The changes

On top of v0.0.25, oldest first:

| commit | what it does |
|---|---|
| `c897c4862` | `std.rt`: `pool_fork` hands a job with a resumable body to the new loop in `std/rt/smloop.blood` (carriers, `epoll`, timers, joining) |
| `e675444de` | the link pass that finds which tasks can wait and builds their state machines, and the licence for these changes |
| `ff1dbef38` | `tools/suspend`: the `suspend` tool (setup, build, demo, compare), written in Blood, and a small example |
| `3ccac2020` | this description, and one corrected path in the pass's comment |
| `333320520` | compiler: `--truth-serve`, the server that keeps a program in a store |
| `927ad3664` | compiler: edits that add names no longer restage the whole program |
| `7baac0af5` | compiler: that quick path reads source held in memory |
| `31149fa4f` | compiler: `try` an edit and its tests without recording it; `package.blood` admits `setenv` and `unsetenv` |
| `7ce93f84d` | compiler: a CPU-budget check in app loops, and the `blood_cpu_flag_addr` export |
| `d24ea0112` | compiler: release libraries link at full LTO and load `blood_suspend.so` from the compiler's folder; the `blood_sm_path` export |
| `85c2fe3fe` | the library pass, its demo, and `setup` building it |
| `e0cefee49` | the image |

`std` differs from v0.0.25 only by the run loop for programs. The passes are C++
(`tools/suspend/pass/`), loaded by the linker. The program pass also still holds its side of an earlier
run loop written in C, which is not included and is not used.

## Numbers and settings

None of these was asked for by a user of Blood; agents chose or copied them. Change what you like.

- Carriers: the pool's width (Blood's own setting and its own maximum of 4096).
- Up to 256 events are taken per `epoll_wait`; the rest come on the next turn.
- Each carrier's timer list starts with room for 256 and doubles.
- A converted `poll` handles one descriptor (see the table).
- The loop exits with status 70 when it cannot go on (no memory, `epoll` refused, an unsupported
  `poll`), and 143 on SIGTERM.
- `compare`: port 8080; checks every 10 ms whether the server listens yet, with no time limit; the
  README's inputs are 10,000 clients, 10 seconds, 3 runs.
- Myaku's load tool gives up connecting after 4 s and dials with 256 workers; the demo server takes
  50 ms per request.
- The passes are compiled with `-O2`.
- `libdemo` waits 300 ms and 100 ms.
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
> The ownership checker has [known gaps](.github/SECURITY.md#what-blood-does-and-doesnt-protect). The cryptography and TLS are unaudited. **Do not use them in production.**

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
curl -fsSLO https://github.com/anomalyco/blood/raw/HEAD/tools/install/install.sh &&
  sh install.sh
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
| macOS 15+ on Apple Silicon | Xcode Command Line Tools |
| Linux x86-64 | glibc 2.27+, Clang 16+, an Intel Haswell or AMD Zen CPU or newer |
| Linux arm64 | glibc 2.27+, Clang 16+, an AWS Graviton2 or Raspberry Pi 5 CPU or newer |
| Windows 10/11 x86-64 | Experimental, see the [Windows guide](docs/windows-bootstrap.md) |

To build for older CPUs, set `BLOOD_CPU=generic`. WebAssembly builds need `wasm-ld`. See [`docs/targets.md`](docs/targets.md) for all `--target` values.

On macOS and Linux, `blood update` installs the latest release, and Blood downloads the compiler version a project pins if you don't have it. On Windows, run the installer again. Blood sends no usage data and never checks for updates by itself.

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

This code draws the switches and the button, and handles their clicks. The [whole app](pkg/ui/examples/checklist.blood) is 64 lines.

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
    provide { std.sys.Clock.Live, sql.sqlite.Memory } {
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
| Data formats | [`toml`](pkg/toml/), [`yaml`](pkg/yaml/), [`csv`](pkg/csv/), [`cbor`](pkg/cbor/), [`msgpack`](pkg/msgpack/), [`proto`](pkg/proto/), [`md`](pkg/md/) |
| Compression and archives | [`std.compress`](std/compress/) (deflate, gzip, zstd), [`lz4`](pkg/lz4/), [`xz`](pkg/xz/), [`snappy`](pkg/snappy/), [`zip`](pkg/zip/), [`tar`](pkg/tar/) |
| Text | [`regex`](pkg/regex/), [`diff`](pkg/diff/), [`fuzzy`](pkg/fuzzy/), [`syntax`](pkg/syntax/) |
| Images, audio and math | [`image`](pkg/image/), [`audio`](pkg/audio/), [`color`](pkg/color/), [`math`](pkg/math/) |

### Tools

The `blood` command builds, checks, lints, tests, benchmarks and profiles code. It also manages packages and includes a language server. [Editor support](editors/README.md) covers VS Code, Zed, Neovim and Sublime Text.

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
