# Experiment with forked tasks as state machines

This fork of Blood v0.0.25 targets x86-64 Linux. Blood's compiler determines which
calls can park a pool task and emits LLVM coroutine states for those calls. The run
loop in `std/rt/smloop.blood` schedules the tasks and resumes their frames.
The source of the program stays the same. The tables below record the starting
point of the experiment and will be updated as the cases are rerun.

## Run it

Tested on x86-64 Linux only. Needs `git`, `curl`, LLVM 23 (`clang`, `ld.lld`),
and Go 1.27 for the demo's load tool. Set `REPO` to where you got this repository.

```sh
git clone "$REPO" blood-experiment
cd blood-experiment

# the stock 0.0.25 release, which builds this tree's compiler and is the comparison
mkdir -p build/stock
curl -fsSLO --output-dir build https://github.com/anomalyco/blood/releases/download/v0.0.25/blood-0.0.25-linux-x86_64.tar.gz
curl -fsSLO --output-dir build https://github.com/anomalyco/blood/releases/download/v0.0.25/SHA256SUMS.txt
(cd build && sha256sum -c --ignore-missing SHA256SUMS.txt)
tar -xzf build/blood-0.0.25-linux-x86_64.tar.gz -C build/stock

# the tool, then the compiler and its std store
(cd tools/suspend && ../../build/stock/blood build --release suspend.main -o ../../build/suspend)
./build/suspend setup

# the demo, stock and with the fork, then 10,000 clients for 10 s, 3 runs each, taking turns
./build/suspend demo
ulimit -n "$(ulimit -Hn)"
./build/suspend compare 10000 10 3

# build and exercise the executable and library wait cases on both compilers
taskset -c 0-5,12-15 ./build/suspend cases 6

# just the two overlapping calls in the local library host
./build/suspend libdemo

# a program of your own
./build/suspend build tools/suspend/join jointest.main build/join
./build/join 5000
```

For your own program, run `./build/suspend build PACKAGE_DIR module.main OUTPUT`
from this directory. This invokes the normal release build of `build/fork/blood`.
Port 8080 must be free for `compare`. Adjust the CPU list for your system.
The `cases` argument supplies the timeout in seconds for each process.

## Libraries

`libdemo` builds [one Blood function](tools/suspend/libdemo/app/main.blood)
with `build --release --emit cdylib libdemo` and runs the
[local C host](tools/suspend/libdemo/host.c). No C++ compiler or pass plugin
is needed. Stock finishes the two calls in sequence. With the fork, the
host calls the 300 ms export and then the 100 ms export on the same thread.
Each returns pending. Re-entering the second returns 200 first, then
re-entering the first returns 600. The host checks both results and order.

The compiler uses optional `blood_sm_current`, `blood_sm_set` and
`blood_sm_wait_poll` hooks. A host selects the call on the same thread
before re-entering it. This test covers register arguments and results and
a timed poll. `cases` also loads a library that runs the same pool jobs as
the executable. Those jobs park on the library's own carriers. The foreign
thread can still block in the synchronous export that joins them.

## Image

```sh
docker build -f tools/suspend/Dockerfile -t blood-suspend .
```

`/opt/blood-suspend` in it holds `blood`, `share`, `std-store`, the
licences and `src` (`std`, `pkg`, `package.blood`). Another image copies that folder instead of compiling
the compiler. The recipe targets x86-64 Linux with Ubuntu 24.04 and LLVM 20.
The current tests used LLVM 23 locally. This image has not been built or published here.

## A server that keeps the source

`blood --truth-serve STORE ROOT DB` keeps a program in a store, one record per top-level item, and holds
its source in memory. It takes edits on stdin, checks the whole program and records a change only when
it passes. `try` checks a change and runs the tests you name without recording it. The protocol is
described at the head of [`compiler/drive/truth/serve.blood`](compiler/drive/truth/serve.blood). It
also makes `check` faster after an edit that adds names. It has no limit on memory or time, and a stale
write is noticed only when the same definition changed. Its end-to-end scenarios belong to the program
that uses it and are not in this repository.

### Loop checks

The compiler emits a check on loop back edges outside `std.rt`, `std.sync`,
`std.tasks` and `std.sys`. An embedding host can set the thread's word through
`blood_cpu_flag_addr`. Ordinary programs pay for the reads too. The compiler
drops memory attributes for affected functions. The cost has not been measured.

## Measured on the earlier link pass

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

## What does not work on the earlier link pass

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

The executable path uses Blood's closed call graph and existing LLVM unit emitter.
The compiler emits the calls to save, suspend, resume and free each frame. The
carrier keeps the task's arena, scope, cancellation context and lock ownership
with the task. Wait registration and notification use the address of the same word
as the native wait. New jobs and wakeups have separate queues on each carrier.

Earlier changes inherited from the fork include the following.

| commit | change |
|---|---|
| `333320520` | compiler: `--truth-serve`, the server that keeps a program in a store |
| `927ad3664` | compiler: edits that add names no longer restage the whole program |
| `7baac0af5` | compiler: that quick path reads source held in memory |
| `31149fa4f` | compiler: `try` an edit and its tests without recording it; `package.blood` admits `setenv` and `unsetenv` |
| `7ce93f84d` | compiler: a CPU-budget check in app loops, and the `blood_cpu_flag_addr` export |
| `d24ea0112`, `85c2fe3fe` | Original library support, since replaced by Blood emission in `3c936610` |
| `e0cefee49` | Image recipe |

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
