> Status: CURRENT (2026-12-08) the flush mode every `PosixIO` sync follows. Source chapter for the Architecture and Design book, beside section 5.1 (`commit-barriers.md`).

# Flush modes: one choice for every sync

On macOS `fsync` hands data to the drive and returns while it sits in the drive's cache; only `F_FULLFSYNC` asks the drive to write its cache to the media, at about 20 ms a call. Linux's and FreeBSD's `fsync` already ask for that flush. So on macOS a backend must choose, per process or per store, between surviving a power loss and paying a full flush per sync. `PosixIOOptions::flush_mode` is that choice, made once by whoever builds the `PosixIO`.

## How it works

- **Required.** `FlushMode` is a class over `plain` and `full` with no default constructor, so `PosixIOOptions{}`, `PosixIOOptions{true, true}` and `PosixIO(directory)` do not compile, and there is no process-wide switch (`test/sync_primitives_test.cc` asserts it with `static_assert`). Its `Value` has no zero (`plain = 1`, `full = 2`): a `FlushMode` built from a value-initialized or out-of-range `Value` throws `std::invalid_argument`, and so does a `PosixIO` whose options' bytes hold one, so no mode is ever chosen by default (`flush_mode_values`).
- **One place.** `sync_call(site, mode, platform)` (`posix_sync.h`) is the one table from a flush mode and a sync site (`SyncSite::file`, `data`, `directory`, `order`, `device`) to the call (`SyncCall::fsync`, `fdatasync`, `full_fsync`, `barrier_fsync`, `syncfs`); `platform` defaults to the host. `file_sync`, `files_sync_devices` (which reads the macOS row: it is macOS's batch) and `PosixIO::sync_directory` and `flush_device` issue what it names and nothing else; `order_files_and_directory` is always the ordered batch, and the table makes it a full flush in full mode. The mode lives in `detail::SyncCalls`, two bytes: the mode and the index of the backend's seam. faultlab's crash model can adopt the same table.
- **Files carry it.** Each `PosixFile` copies its backend's `SyncCalls` when it opens, because files may outlive their backend; a reusable file gets it from `make_closed_file`, and no open into it changes it. `File::sync` and `File::sync_data` follow it, which is how the turn barrier's `SyncData`, run by a queue worker straight on the file, follows the mode. A file opened before `replace_sync_calls` keeps the calls it opened with. A `PosixFile` is 16 bytes on 64-bit targets: the vtable pointer, the descriptor, `SyncCalls` and the lease flag (`static_assert` in `posix_file.h`).
- **A batch never weakens a file.** A backend batches another backend's `PosixFile`s too. A file the batch would sync with a weaker call than its own (`batch_weakens`: on macOS, a `full` file in a `plain` batch) syncs itself through `File::sync` first, as a file of a non-POSIX backend does; a `plain` file in a `full` batch shares the batch's full flush, which is stronger. This holds on every batch path: `sync_files`, `sync_files_and_directory`, `order_files_and_directory`, and the `Sync`, `SyncFiles` and `OrderFiles` primitives, which call them (`cross_backend`).
- **macOS full.** Every durable sync and every ordering point is `F_FULLFSYNC`: a single file directly; a batch `fsync`s each file (and the directory) and then flushes each distinct device once; `sync_directory` flushes through `owner.lock` when held.
- **macOS plain.** A durable sync is `fsync` alone, a batch included, with no device lookup; an ordering point `fsync`s every file and the directory, then issues one `F_BARRIERFSYNC` on the directory's device. A file on another device keeps its `fsync`: a barrier orders only its own device, and plain mode promises nothing against power loss. `File::sync_data` is one `F_BARRIERFSYNC` on the file: see below.
- **Linux and FreeBSD.** Both modes make the same calls: `fsync` (Linux: `fdatasync` for `sync_data`, and a writeback hint before a batch). The io_uring and AIO drivers issue their own `fsync`/`fdatasync` and never read the mode.

## `sync_data` in plain mode: a barrier per turn

On macOS in plain mode `File::sync_data` (the turn barrier's `SyncData`, `SyncSite::data`) issues `F_BARRIERFSYNC`, still one call per turn (D198). The call writes the file's dirty pages to the drive as `fsync` does, then orders them: everything handed to the drive before it, this turn and every earlier sync, persists before anything issued after it, the next turn's write included. It does not flush the drive's cache, so a returned turn is no more durable than with `fsync`; what changes is the order a power cut can leave. With a bare `fsync`, turns pushed after the last ordering point sat in the cache in no order, so a cut could keep turn N+2's sector and drop turn N's; journal recovery reads an incomplete turn before a complete one as damage and loses every group its block names (journal `docs/mechanisms/record-order.md`, L1). With the barrier a cut keeps a prefix of the turns, the first one it drops torn at most, which is what recovery's rule assumes (a write starts only after the earlier write's barrier returned).

Like every plain barrier it falls back to `F_FULLFSYNC` where the filesystem lacks the call (`ENOTSUP`, `EOPNOTSUPP`, `ENOTTY`), and any other error fails `sync_data` with its errno, never retried as a flush (`errno_rule` in `test/sync_calls_test.cc`). Its order holds only on Apple SSDs ([barriers.md](barriers.md)); a `sync_data` barrier does not itself report the volume: the backend's first ordering point does. Full mode (`F_FULLFSYNC`), Linux (`fdatasync`) and FreeBSD (`fsync`) are unchanged: their call is durable, so it already orders.

The cost per call is measured below ("Cost").

## `flush_device`: a device flush in any mode

`IO::flush_device()` (`io.h`) asks the device to flush its write cache now, whatever the flush mode, plain included, for the writes already synced. A host calls it where a promise must survive a power loss although its syncs are plain (Xapiand's strata re-found flushes the journal's device before the commit point that names it). It is synchronous, a `void` shaped like `sync_directory()`, and a failure throws `std::system_error` with the call's errno, as `sync_directory()` does.

| Platform | Call (both modes) | What it promises |
|---|---|---|
| macOS | `F_FULLFSYNC` through `owner.lock` while the owner file is held, else through the directory (the table's `SyncSite::device` row, `full_fsync` in plain mode too) | A drive cache flush for data already handed to the drive. `F_FULLFSYNC` writes back the descriptor's own dirty pages first; another file's writes are covered once they have been synced (plain mode's `fsync`), so call it after the syncs of the writes it must cover. |
| Linux | `syncfs(directory fd)` | `fs/sync.c` `syncfs` runs `sync_filesystem`, which writes back the filesystem's dirty inodes and calls the filesystem's `->sync_fs(sb, wait=1)`: ext4 (`ext4_sync_fs`) forces the journal commit and XFS (`xfs_fs_sync_fs`) forces the log, each with the block-layer cache flush. Unlike a directory `fsync`, it does not depend on the directory having pending changes: `xfs_dir_fsync` is `xfs_log_force_inode`, which does nothing for a clean directory. It writes back every dirty file of the filesystem, not only the journal's, and reports the filesystem's writeback errors. |
| FreeBSD | `fsync` on the directory | The directory's own durability, as `sync_directory()`. UFS's `ffs_fsync` and `ffs_syncvnode` issue no `BIO_FLUSH`, and no unprivileged device-flush call is known: on UFS no cache flush is guaranteed. ZFS is not checked. |
| Another `IO` | its own | The member is pure, with no default. |

The Linux and FreeBSD rows are read from kernel sources (Linux master, FreeBSD main), not measured on a device; the tests prove which call is issued, not what the device did. `PosixIO` is the one implementation: the thread pool, the io_uring ring and the FreeBSD AIO queue run `IO` methods and have no primitive of their own for it, so the call blocks the thread that makes it. A failed `F_FULLFSYNC` or `syncfs` is never replaced by `fsync` (`flush_device_refusal` on macOS). The call is timed like every sync: one `SyncRun::call` pair around it, on the caller's thread (`sync-timing.md`; `timing_flush_device`). On Linux the test seam records `syncfs` (`replace_sync_calls`' fourth argument; `sync_calls_test` expects `syncfs:dir`).

## `syncs_need_device_flush`: when the flush adds anything

`syncs_need_device_flush(mode, platform)` (`posix_sync.h`, beside `sync_call`) is the one place that says whether `flush_device()` makes durable what a sync in `mode` may leave only in the drive's cache. `IO::syncs_need_device_flush()` (`io.h`) exposes it: `PosixIO` answers by its mode, an `IO` that does not say answers true (a caller that skips the flush on false never skips one it needs), and a wrapper forwards.

| Platform | plain | full |
|---|---|---|
| macOS | true: `fsync` and `F_BARRIERFSYNC` leave data in the drive's cache | false: every sync is `F_FULLFSYNC` |
| Linux | false: `fsync` reaches the medium | false |
| FreeBSD and others | false: the flush is the same `fsync` | false |

`table_rows` in `test/sync_primitives_test.cc` holds it as static_asserts; `device_flush_query` checks `PosixIO` in each mode.

## Never degrade

Full mode has no fallback. An `F_FULLFSYNC` that fails, with `ENOTSUP`, `ENOTTY` or any other errno, fails the call with that errno, and no `fsync` follows it (`full_refusal` in `test/sync_calls_test.cc`, every call site and the creation of `owner.lock`). Plain mode's barrier falls back to `F_FULLFSYNC` where the filesystem lacks the call (`commit-barriers.md`, "Fail closed"): stronger, never weaker.

## The seam table

The test seam (`replace_sync_calls`) is a `SyncSeam` of system-call pointers. `detail::sync_seams` holds each distinct seam once, process-wide, so a file names its seam by a one-byte index instead of copying the pointers.

| Entry state | `replace_sync_calls` with this seam | A file opens | A sync | Process exit |
|---|---|---|---|---|
| Index 0 | the default seam: index 0, nothing written | copies the backend's index | reads the entry, no lock | stays |
| Unused (count to 255) | written under the mutex, count bumped, index returned; the 256th distinct seam throws `std::length_error` | not reachable: no backend holds its index | not reachable | stays |
| Written | found under the mutex, the same index returned | copies the backend's index | reads the entry, no lock: it never changes | stays |

A file reads only an entry written before its backend held the index, and an entry is never rewritten or freed, so a file outliving its backend still reads its seam.

## What survives

| Event | Full mode | Plain mode |
|---|---|---|
| Application or kernel crash | Every returned sync | Every returned sync |
| Power loss, macOS | Every returned sync | Nothing promised; on an Apple SSD, barrier order holds: each `sync_data` and ordering point ahead of every later write |
| Power loss, Linux and FreeBSD | As the filesystem's `fsync` | The same |

Plain mode matches Xapiand's write-ahead log on macOS (Xapiand PLAN D177); Detent passes full.

## Cost

One plain `File::sync_data` after a 4 KiB overwrite of a preallocated, synced file, before (`fsync`, completion:718aa37) and after (`F_BARRIERFSYNC`), on this host: an Intel i9-9980HK Mac (x86_64), the internal APFS PCIe SSD. Job 261208-122754-d793df, strict, 16 trials of 1,000 timed calls per arm after 50 warm-up calls, the arm order alternating per trial; each probe checks that every timed call issued exactly the one call its tree's table names (`test/sync_data_cost.sh`).

| Arm | Call issued | p50 per call | p99 per call | max | Trial p50 range |
|---|---|---|---|---|---|
| before | `fsync` | 34.2 µs | 96.5 µs | 222.5 µs | 31.0 to 35.6 µs |
| after | `F_BARRIERFSYNC` | 245.0 µs | 1,779.4 µs | 4,083.4 µs | 231.4 to 257.7 µs |

The barrier costs about 211 µs more per turn at the median (7.2x) and 1.7 ms more at p99 (18x); the trial ranges do not overlap. A writer that waits for each turn's `sync_data` goes from about 29,000 to about 4,100 turns a second at the median. That is still about 80 times cheaper than full mode's `F_FULLFSYNC` (about 20 ms a call, the figure above, not measured here), the only other call that orders a turn on macOS.

## Not measured

Either mode's commit cost (full: two full flushes per commit; plain: one barrier), and power loss on hardware.

## Code

`include/completion/posix_sync.h`: `FlushMode`, `SyncSite`, `SyncCall`, `sync_call`, `SyncCalls::issue`, `file_sync`, `files_sync_devices`. `include/completion/posix.h`: `PosixIOOptions::flush_mode`, `sync_directory`, `flush_device`, `order_files_and_directory`, `lock_owner`. `include/completion/posix_file.h`: `PosixFile`. Tests: `test/sync_primitives_test.cc` (`sequences`, `call_sites`, `cross_backend`, `reusable`, both modes, every platform; `flush_mode_values`; `table_rows`, the whole table by value, one `FAIL` line per wrong row), `test/sync_calls_test.cc` (`plain_protocol`, `full_protocol`, `full_refusal`, `errno_rule`; on Linux and FreeBSD, both modes' identical sequence), `test/sync_files_test.cc` (`plain_batches`). The cost probe: `test/sync_data_cost_probe.cc` and `test/sync_data_cost.sh`.
