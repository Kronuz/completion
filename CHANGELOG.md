# Changelog

All notable changes to `completion`, newest first. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the library has no releases, so
entries are dated.

Upgrading a pin from before 2026-10-30: [the consumer upgrade note](https://github.com/Kronuz/cpp-libraries/blob/main/docs/UPGRADING-2026-10.md#completion) lists what changes for callers, how to find affected inputs, the commits not to pin, and the speedup.

## 2027-01-01

### Changed

- **An existing name that kept moving fails with `ESTALE`, not `ENOENT`.** The give-up of
  `open_existing`, `open_existing_read_only` and the other existing-name opens, after
  `detail::moved_name_reopens` reopens (17 opens in all) that each found the name renamed over,
  throws `std::system_error(ESTALE, std::generic_category())`. An absent name, or one removed
  under the open, keeps `ENOENT`, so a caller can retry the first and treat the second as missing.
  Nothing else about the open changes.

### Fixed

- **A reclaimed file is checked on the descriptor it opened.** `open_reclaim_candidate`,
  `open_reclaim_candidate_read_only` and their `_into` forms check the name by `fstatat`, open
  it, and keep the descriptor only if its `fstat` passes the same rule
  (`detail::reclaimable_file`: a regular file of this uid, one link, not `0022`, mode `0600`, the
  directory's device). Before, the descriptor faced only the ownership rule, so a candidate
  changed or renamed over between the two calls was reclaimed at mode `0400`, `0200` or `0444`.
  A candidate that fails on its descriptor, or whose open fails on a name that no longer passes
  (absent, a symlink, a mode it cannot open), is refused with `false` or null, as the name check
  refuses it; before, a hard link, a `0022` mode or a vanished name there threw. A reclaim that
  found the name renamed over reopens it, as every existing-name open does.

## 2026-12-31

### Fixed

- **An open of an existing name that races a rename over it reopens the name.** When the
  inode `openat` returned has no link left by its `fstat` (a rename replaced the name),
  `open_existing`, `open_existing_read_only` and the other existing-name opens close it and
  open the name again after a pause (1 µs doubling, 65.5 ms in all), at most
  `detail::moved_name_reopens` (16) times, then throw
  `std::system_error(ENOENT)` (`ESTALE` from 2027-01-01); before, they threw the ownership `std::runtime_error`. Every
  other refusal is unchanged (another uid, a `0022` mode, a hard link, not a regular file,
  another device, and `st_nlink == 0` on a create). `PosixIO::replace_opened` is a test seam
  run after each `openat`. See `docs/mechanisms/open-existing.md`.

## 2026-12-26

### Added

- **`syncs_need_device_flush`: whether a sync leaves data only in the drive's cache.**
  `syncs_need_device_flush(FlushMode, SyncPlatform)` (`posix_sync.h`, beside `sync_call`) is true
  for macOS plain only; `IO::syncs_need_device_flush()` exposes it, defaults to true, and `PosixIO`
  answers by its mode. A caller that skips `flush_device()` on false skips it only where it adds
  nothing; a wrapper `IO` forwards the query.

## 2026-12-15

### Changed

- **One `CompletionPolicy` for both native queues.** `LinuxCompletionPolicy` is renamed
  `CompletionPolicy` (in `completion.h`), and `BsdCompletionQueue` now takes it too, with
  `native_available()` and `setup_error()` as on Linux. On FreeBSD, `Fallback` runs every
  primitive on the worker and never calls `aio_*`, so a host can honour a fallback-only storage
  setting and a test can bound the worker's writes with `RLIMIT_FSIZE` (FreeBSD's AIO daemons are
  kernel threads that never see it). `RequireNative` completes a refused AIO admission with its
  error instead of falling back; on macOS, which has no backend, it throws
  `std::system_error(ENOTSUP)`. `Automatic`, the default, is the previous behavior. Callers
  rename `LinuxCompletionPolicy` to `CompletionPolicy`; `test/policy_test.cc` checks each policy
  by its counters.

## 2026-12-08

### Changed

- **macOS plain mode orders each turn.** `File::sync_data` (`sync_call(SyncSite::data,
  FlushMode::plain, SyncPlatform::macos)`) issues `F_BARRIERFSYNC` in place of `fsync`: each
  turn's write reaches the drive ahead of every later write, so a power cut keeps a prefix of
  the turns instead of a later turn without an earlier one, which journal recovery reads as
  damage (D198). Still one call per turn, no more durable than before; it falls back to
  `F_FULLFSYNC` where the filesystem lacks the barrier. Full mode, Linux and FreeBSD are
  unchanged. Cost per call: `docs/mechanisms/flush-mode.md`, "Cost".

## 2026-12-02

### Changed

- **macOS completions wake the loop at once.** `BsdCompletionQueue` on macOS runs every primitive,
  reads and writes included, on its worker, whose `EVFILT_USER` trigger makes the notification
  descriptor readable when the primitive finishes. Darwin's POSIX AIO cannot notify a kqueue
  (`SIGEV_KEVENT` and `SIGEV_THREAD` are refused, `EVFILT_AIO` is unsupported), so a native
  write waited for `AsioCompletionDriver`'s 1 ms timer. On macOS x86_64 the driver's
  single-write p99 falls from 1.54 ms to 152 us. FreeBSD's queue (AIO with `SIGEV_KEVENT`) and
  Linux's are unchanged; `needs_native_polling()` is false on every platform. See
  `docs/mechanisms/completion-wake.md` and `docs/PLATFORM_FINDINGS.md`, "Completion wake".
- **`AsioCompletionDriver` waits on the descriptor alone, on every platform.** One `async_wait`
  bounded by a 1 ms `task::deadline` replaces the operation group of the descriptor and a
  `steady_timer`, which resumed only after the cancelled timer's handler ran: about 20 us less
  per wake. The watchdog now reaps a lost wake 1.8-2.5 ms after the primitive ends (one wheel
  tick plus the loop's wake), and Linux's ring-full retry waits as long.

## 2026-12-01

### Added

- **`IO::flush_device()`**: a pure virtual that asks the device to flush its write cache now, in
  any flush mode, plain included, for the writes already synced. macOS: `F_FULLFSYNC` (through
  `owner.lock` while held, else the directory); call it after the syncs of the writes it must
  cover. Linux: `syncfs` on the directory (the filesystem's `sync_fs`: journal or log forced, block
  layer flushed on ext4 and XFS). FreeBSD: the directory's `fsync`, which gives no cache-flush
  guarantee on UFS. It throws `std::system_error` as `sync_directory()` does, never settles for a
  weaker call, and the `SyncTimer` times it as a `SyncRun::call`. Every `IO` must implement it (the
  member is pure). On Linux `PosixIO::replace_sync_calls` takes a fourth argument, the `syncfs`
  call. See `docs/mechanisms/flush-mode.md`.
- **`SyncTimer`** and **`SyncRun`** (`posix_sync.h`, aliased in `kronuz::io::completion`):
  `PosixIO::time_syncs(timer)` installs a timer told each sync's start and end, whichever backend
  runs it. A blocking call (`fsync`, `fdatasync`, `F_FULLFSYNC`, `F_BARRIERFSYNC`, on the calling
  thread or a queue's worker) reports `SyncRun::call` around the call; the Linux ring's
  `IORING_OP_FSYNC` (`Sync`, `SyncData`, `DirectorySync`) and FreeBSD's `aio_fsync` (`Sync`,
  `SyncData`) report `SyncRun::queued`, the start in `submit` before the kernel can start it and
  the end in the `poll` that reaps it. It lives in the file's interned seam, so `PosixFile` stays
  the same size; `replace_sync_calls` keeps it. `PosixIO::sync_timer()` and
  `PosixFile::sync_timer()` name it. See `docs/mechanisms/sync-timing.md`.

## 2026-11-24

### Changed (breaking)

- **`PosixIOOptions::flush_mode`** (`FlushMode::plain` or `FlushMode::full`) is required and
  replaces `PosixIOOptions::full_flush_ordering`, which is gone. `FlushMode` has no default, so
  `PosixIOOptions{}` and `PosixIO(directory)` no longer compile; the field is first, so positional
  options gain it in front (`{FlushMode::plain, true, true}`).
- The constructors and `make_posix_io` take the options before the artifact mode, which keeps its
  `0600` default: `PosixIO(directory, options, mode)` and
  `make_posix_io(context, directory, options, mode)`.
- On macOS every sync follows the mode. `full`: `F_FULLFSYNC` for `File::sync`, `File::sync_data`,
  the creation of `owner.lock`, each device of a batch and `sync_directory`, and for
  `order_files_and_directory` (what `full_flush_ordering` did). `plain`: `fsync` for all of those
  and one `F_BARRIERFSYNC` per ordering point, or `F_FULLFSYNC` where the filesystem lacks the
  barrier (the ordering call fails where that is unsupported too); nothing it returns is promised
  to survive a power loss. Before, durable syncs were always `F_FULLFSYNC` and ordering points `F_BARRIERFSYNC`,
  a sequence neither mode issues now. Linux and FreeBSD make the same calls as before in both
  modes. Full mode never falls back to `fsync`: a failed `F_FULLFSYNC` fails the call.
- **`sync_call(SyncSite, FlushMode, SyncPlatform)`** (added, `posix_sync.h`) is the one table from a
  sync site (`file`, `data`, `directory`, `order`) and the mode to the call (`fsync`, `fdatasync`,
  `full_fsync`, `barrier_fsync`); every sync PosixIO makes is the call it names.
- `PosixIO::replace_sync_calls` covers `File::sync`, `File::sync_data` and the owner lock file,
  through the files opened after it is set; on Linux it takes `fdatasync` too:
  `replace_sync_calls(fsync, fdatasync, writeback)`. It is no longer `noexcept`: a process holds
  255 distinct seams, and one more throws `std::length_error`.
- `FlushMode::Value` has no zero (`plain = 1`, `full = 2`): a `FlushMode` built from any other
  value, a value-initialized `Value` included, throws `std::invalid_argument`, and so does a
  `PosixIO` whose options' bytes hold one.
- A batch never weakens a file: a `full` file in a `plain` backend's `sync_files`,
  `sync_files_and_directory`, `order_files_and_directory` or `Sync` primitive syncs itself
  (`F_FULLFSYNC` on macOS) before the batch, as another backend's file does (`batch_weakens`,
  added). A `plain` file in a `full` batch shares the batch's full flush.
- `detail::PosixFile` is 16 bytes on 64-bit targets again (48 with the per-file seam copy): a file
  keeps its mode and a one-byte index into a process-wide table of seams.

## 2026-11-17

### Added

- **`IO::sync_data_files(std::span<File* const>)`**, the data-only counterpart of `sync_files`; the
  default runs `File::sync_data` on each file. Adding a virtual with a default breaks no backend.

### Changed

- The executor's `Sync` and `SyncData` primitives call `IO::sync_files` and `IO::sync_data_files`
  on the primitive's file instead of `File::sync` and `File::sync_data`, so a host that overrides
  the IO sees every sync run by `drive_synchronously`, `InlineCompletion`, `HeldCompletion` and either
  queue's worker. A `Sync` or `SyncData` without a file fails with `std::invalid_argument`. On macOS
  a `PosixFile`'s `Sync` run by the worker is `sync_files` of one file: an `fsync`, then the
  `F_FULLFSYNC` it did before.

## 2026-11-15

### Added

- **`SyncData`**, a primitive for `File::sync_data()` (the data and the metadata to read it back, not
  the timestamps), on every backend: `drive_synchronously`, the worker of either queue, the io_uring
  ring (`IORING_FSYNC_DATASYNC`), FreeBSD's `aio_fsync(O_DSYNC)` and the Asio driver. The statistics
  extension arrays grow from 13 to 14 entries, so `completion_extension_count` is 14; the legacy
  arrays are unchanged. A turn log written in place needs it per commit instead of `Sync`.
- **The seam** (`completion/seam.h`, target `completion::task`, over `task.hh` alone):
  `completion_ref`, a non-owning reference to any driver whose
  `run(std::shared_ptr<IOOperation>, task::cancel_token)` returns `task::task<void>`;
  `InlineCompletion`, which runs every primitive on the caller's thread; and `HeldCompletion`, which
  holds each primitive until its owner executes, delivers, fails or drops it, in any order. The token
  is read before each primitive is issued; an issued primitive completes into its operation first.
- `drive_synchronously(operation, proceed)`: the one synchronous loop, stopping before a primitive
  when `proceed()` is false. The one-argument form is unchanged, and is the loop
  `InlineCompletion` runs.
- `AsioCompletionDriver::run` and `run_one` take an optional token. Operations may now run at once:
  they share the queue's one slot a primitive at a time. `IOOperation::lane()` (default
  `IOLane::Bulk`) admits a `Turn` operation's primitive ahead of every waiting Bulk one; one Turn
  operation runs per driver at a time (asserted in Debug). A token requested while an operation
  waits for the slot releases its caller at once with `task::cancelled`.
- `COMPLETION_TASK` (on for a top-level build) builds `completion::task` without Asio;
  `completion::asio` links it. `bench/lane_probe.cc` times a turn's wait behind Bulk writes.

### Changed

- `AsioCompletionDriver` no longer refuses a second concurrent `run`. `test/asio_extension_test.cc`
  gains a `SyncData` step so each of the 14 extension slots is still exercised once.

## 2026-11-02

### Changed

- **Breaking.** `AsioCompletionDriver::run()` and `run_one()` return `task::task<void>`, not
  `asio::awaitable<void>`; `task::task` is the family's only coroutine type. The constructor takes
  the owner `task::asio_scheduler&` instead of an `asio::any_io_executor`, and the scheduler must
  outlive the driver. A task awaiting `run()` must be running on that scheduler, as the
  awaitable had to run on the owner executor; any other gets `std::logic_error`, thrown when it
  awaits. Spawn the call with `task::spawn(task::scheduler_ref::of(scheduler), ...)` where
  `asio::co_spawn(executor, ...)` was. Behavior, statistics and cancellation semantics are
  unchanged: `run()` takes no cancel token, so nothing cancels a drive and it completes its original, and the 16-step yield
  and the 1 ms poll fallback stay.
- `completion::asio` links `task::asio` and builds when `COMPLETION_ASIO` is on (the default for a
  top-level build; a dependent sets it before `FetchContent_MakeAvailable`). It fetches
  [task](https://github.com/Kronuz/task) at `6558c2e`, which fetches Asio 1.36.0 unless
  `ASIO_INCLUDE_DIR` names a checkout. The core `completion::completion` is unchanged and needs
  neither. `asio_completion.h` includes the Asio headers it uses, not `<asio.hpp>`.
- The driver's test now runs in CI: it covers the scheduler a `run()` resumes on, the owner yield
  and a request mid-drive.
- Pins metrics at `db490b4` and allocators at `07de45d`, their heads; both moves past `d7d4c4d`
  and `6eb7fb2` are docs only.

## 2026-11-01

### Added

- `bench/`: the four timing probes behind `docs/PLATFORM_FINDINGS.md` (`sync_probe.cc`,
  `commit_probe.cc`, `unlink_probe.cc`, `dirflush_probe.cc`), built with
  `-DCOMPLETION_BUILD_BENCH=ON`. CI builds them and runs each once on a small input.
- `tools/mutants.py`: the 14 owner-lock mutants of the CL-2 review (CL2-5) as exact-anchor
  replacements. Each is applied to a scratch copy, rebuilt and run against the suite. The CTest
  test `completion_mutants_anchors` checks the anchors; the `mutants` workflow runs the script.
- `completion_sync_calls` asserts which descriptor the publication's full flush goes through on
  macOS (the owner file while it is held, the directory after it is released). Mutant `m14`
  (`owner_fd_` unrecorded) survived the suite until it did.

## 2026-10-30

### Changed

- `completion::AllocationContext` and `completion::OwnedAllocator<T>`, from
  `completion/allocation.h`, are aliases of the shared `allocators::resources` types. The
  resource lifetime and weak-control-block contract are unchanged. Completion links the
  header-only resource target, which neither builds nor links global allocation overrides or
  the optional cleanup runtime.
- The aliases keep the C++ source names, but the canonical type identities and some internal
  object layouts change. Rebuild C++ dependents together; do not mix precompiled objects from
  before and after this change. Persisted formats are unchanged.
