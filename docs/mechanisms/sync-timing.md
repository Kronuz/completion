> Status: CURRENT (2026-12-01) `SyncTimer`: every sync of a `PosixIO` or its files reports its start and its end, on every backend.

# Sync timing

A host that accounts for time spent on storage (Detent's authority counts the owner's storage wait) needs to know when each sync starts and ends, whichever engine runs it. A sync runs in one of two ways: a thread blocks in the system call (`drive_synchronously`, `InlineCompletion`, `HeldCompletion`, either queue's fallback worker), or a native queue hands it to the kernel and reaps it later (`IORING_OP_FSYNC` on Linux, `aio_fsync` on FreeBSD) while its owner runs on. One seam reports both.

```cpp
enum class SyncRun : unsigned char { call, queued };
using SyncTimer = void (*)(SyncRun run, bool started) noexcept;
io.time_syncs(&timer);   // PosixIO; before opening the files it should see
```

The timer lives in the file's `SyncSeam` beside its sync calls, so a `PosixFile` still names its seam in one byte. `PosixIO::time_syncs` sets it and `replace_sync_calls` keeps it; each keeps the other's half. Null (the default) reports nothing and costs one load and one branch per sync.

## What reports, and where

| Backend | Primitive | Start reported | End reported | `run` | Thread |
|---|---|---|---|---|---|
| Any thread that runs the call (`drive_synchronously`, `InlineCompletion`, `HeldCompletion`, a queue's fallback worker, `PosixIO`'s own methods) | every durable sync call: `fsync`, `fdatasync`, `F_FULLFSYNC`, `F_BARRIERFSYNC`, `IO::flush_device`'s flush (`syncfs` on Linux), each EINTR retry its own | before the call | after it returns, error or not | `call` | the caller's |
| Linux ring | `Sync`, `SyncData` of a `PosixFile`; `DirectorySync` of a `PosixIO` | before the entry is published to the ring | when `poll` consumes its completion, error or not | `queued` | the queue's owner |
| FreeBSD queue | `Sync`, `SyncData` of a `PosixFile` | before `aio_fsync` | when `poll` reaps it with `aio_return`; at once when `aio_fsync` refuses it (a fallback then reports its own `call`) | `queued` | the queue's owner |

Not timed: the Linux `sync_file_range` writeback hint (it starts writeback and does not wait), `fstat`, and a foreign `File`'s own `sync` (its backend's business). A reported interval bounds the real sync: the kernel cannot start before the start is reported, nor has finished later than the end.

## Lifecycle

A native queue holds at most one original, so it holds at most one queued sync's timer.

| Event | State before | Reports | State after |
|---|---|---|---|
| A thread enters a sync call | | `(call, true)` | in the call |
| The call returns (any result) | in the call | `(call, false)` | |
| Ring `submit` of a timed sync, after every check that can throw | idle | `(queued, true)`, then the entry is published | `timer_` held |
| Ring `poll` consumes the completion | `timer_` held | `(queued, false)` | idle |
| Ring `poll` sees no completion, or a refused one (`logic_error`) | `timer_` held | nothing | unchanged |
| FreeBSD `aio_fsync` accepted | idle | `(queued, true)` before the call | `timer_` held |
| FreeBSD `aio_fsync` refused | idle | `(queued, true)` before, `(queued, false)` after | idle; a fallback reports its own `call` pair on the worker |
| FreeBSD `poll` reaps (`aio_return`) | `timer_` held | `(queued, false)` | idle |
| Queue destroyed | idle (an undrained queue terminates) | nothing | |

A timer runs on the reporting thread, inside the queue's `submit` or `poll` or around the call, so it must be cheap and must not throw (`noexcept` is part of its type). It may not touch the queue.

## Tests

`test/sync_seam_test.cc`, `timing_*`: a recording timer on a `PosixIO` whose sync calls are replaced by slow, recording ones. On the calling thread and on a queue's worker, each sync's reported start is before the call is entered and its end after it returns, on the thread that ran it, as `call`. On the Linux ring and the FreeBSD queue, the reported start falls inside `submit` and the end inside the `poll` that returns the completion, on the owner's thread, as `queued`, the interval at least the time the test let pass before polling; a ring completion turned into `EIO` still reports its end.
