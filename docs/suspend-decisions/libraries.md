# The host resumes a library's paused calls

## Problem

A server that loads a Blood library calls its exports on the server's own threads. An export that waits
keeps that thread, so the server cannot start its next call there.

## Decision

An export can return to its caller with the call still pending. The host supplies a few functions,
keeps the pending call and calls the export again on the same thread when the wait is over. The app's
code needs no callback or protocol, and the export keeps its C signature.
[The README](../../README.md#libraries) says which exports can pause.

## Not chosen

- **Leaving library calls synchronous**, as stock does. Overlapping calls on one host thread then run
  one after the other. Measured here at `7e6945a60`: a 300 ms call and then a 100 ms call took 401 ms
  on stock 0.0.25. On this fork both returned pending at once, the second answered at 100 ms and the
  first at 300 ms ([table](../../README.md#libraries)).
- **A C++ plugin for libraries.** It was a second pass to build and ship next to the one for programs.
  See [waiting tasks](waiting-tasks.md).
- **A protocol written into each app.** An ordinary export would have to be rewritten for the host that
  loads it.

## Tradeoff

- The host has work to do: it has to implement the functions, watch what each pending call waits for
  and come back on the right thread. A host without them gets calls that block, as before.
- An export whose arguments or result are more than plain register values blocks too. The C wrapper's
  temporaries are gone once it returns, and there is no protocol for copying them back later.
- The only host in this tree is a test host.

## Held by

The [test host](../../tools/suspend/libdemo/host.c) and the
[library it loads](../../tools/suspend/libdemo/app/main.blood).
