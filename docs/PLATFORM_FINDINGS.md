# Platform findings for storage I/O

Measurements and mechanisms that strata found while tuning its index on top of this
library, recorded here for every consumer (Detent's journal and authority, strata,
Xapiand). Each entry names the platforms measured, the numbers, what this library now
does about it, and what a consumer should do. Summaries of record are in strata's
`docs/perf/`. The timing probes are in `bench/` (`sync_probe.cc`, `commit_probe.cc`,
`unlink_probe.cc`, `dirflush_probe.cc`; build with `-DCOMPLETION_BUILD_BENCH=ON`, commands in
`AGENTS.md`): each entry names its probe and states its method (what it writes, how many
rounds, which statistic). The numbers below are the original runs on the platforms listed;
a probe prints the same shape on any host. What this library does about each finding is
asserted by its own tests (`test/sync_calls_test.cc`, `test/sync_files_test.cc`,
`test/dir_lock_test.cc`, `test/owner_lock_test.cc`).

Platforms: macOS 15.8 x86_64 APFS (i9-9980HK, internal SSD), Linux 6.8 x86_64 ext4
(QEMU VM under the macOS Hypervisor framework, virtio, `cache=none`), FreeBSD 14.4 x86_64
UFS with soft updates (VM, virtio), and macOS 27 arm64 APFS (M1 Pro) where noted.

## 1. Make many files durable with one flush per device: `IO::sync_files`

A durable commit that syncs each new file separately pays one device flush per file.
On macOS `File::sync` in full mode is `F_FULLFSYNC`, which flushes the drive's whole cache, so the
cost is the flush count, not the bytes.

The probe (`bench/sync_probe.cc`, `completion_sync_probe DIRECTORY 9 15`): N new files of 200 KB written, made durable, then a
directory barrier; median of 15 rounds. It times one full sync each, `IO::sync_files`, concurrent `fsync` threads,
`fdatasync` each, and where they exist `syncfs` (Linux) and `aio_fsync` (FreeBSD).

| 9 files | One full sync each | Batched | Batched form |
|---|---:|---:|---|
| macOS x86_64 APFS | 214 ms | 46 ms | `fsync` each, then one `F_FULLFSYNC` |
| macOS arm64 APFS (M1 Pro) | 45 ms | 12 ms | `fsync` each, then one `F_FULLFSYNC` |
| Linux ext4 | 31.9 ms | 9.5 ms | `sync_file_range(SYNC_FILE_RANGE_WRITE)` on all, then `fsync` each |
| FreeBSD UFS | 13.4 ms | 11.1 ms | `aio_fsync` all (`fdatasync` each: 8.6 ms) |

Also measured: concurrent `fsync` threads (APFS 107 ms, ext4 14.7 ms, UFS 10.7 ms) and
one `syncfs` on Linux (10.1 ms, but it flushes every file on the filesystem).

**In this library:** `IO::sync_files(std::span<File* const>)`. The default calls
`File::sync` on each. `PosixIO` batches POSIX files from any backend: on macOS, `fsync`
each, then one `F_FULLFSYNC` per distinct `st_dev`; on Linux, start writeback on every
file, then `fsync` each; elsewhere (FreeBSD), `fsync` each, unchanged for now. A file
from another backend falls back to its own `sync`. After a failure, which files are
durable is unspecified.

The measured batches above reside on one device. The cross-device regression models
separate device caches, checks that every file is staged before any cache is flushed,
and injects interrupted and failed stat, staging and full-flush calls. It exercises the
same grouping code on all platforms; actual power-loss behavior is outside that test.

**In strata** (commit of flushed segments, live-docs files, and metadata as one batch;
the soak workload, 48 commits per side, interleaved): macOS commit phase 187 → 106 ms
median (p90 275 → 120 ms); Linux ext4 24.8 → 16.2 ms (p90 31.4 → 22.1 ms).

**For a consumer:** wherever several files must be durable before one ordering point (a
manifest rename, a checkpoint publication, a snapshot install), write them all, call
`sync_files` once, then take the directory barrier. Do not flip in-memory state (for
example, "this file is written") until the batch returns: a failure part-way leaves no
way to know which files are durable, so the next attempt must write them again.

### Fewer flushes per commit: `sync_files_and_directory` and `order_files_and_directory`

The asynchronous driver runs both as one primitive each (`SyncFiles`, `OrderFiles`); `docs/mechanisms/sync-files.md` has each platform's call sequence, what reaches stable storage, and what an error leaves undone.

A commit that publishes a manifest by rename paid about four device flushes on macOS: the data batch, the
directory, the manifest temporary, and the directory after the rename. Two additive calls remove up to three.
The ordering argument is per barrier:

1. **Directory folded into the data batch** (`sync_files_and_directory`). The directory's `fsync` joins the files'
   before the one flush, so when it returns the bytes and the directory entries are on the media, which is all the
   second flush added. Nothing depends on the state between the two flushes.
2. **Manifest temporary ordered, not flushed** (`order_files_and_directory`, one ordering point). `F_BARRIERFSYNC`
   guarantees that I/O `fsync`'d on the device before it persists before any I/O issued after it (`fcntl(2)`).
   The data files, the directory and the temporary are all `fsync`'d before the barrier and the rename is issued
   after it, so a manifest that is visible after power loss is complete and every file it names is on the media.
   The directory flush after the rename (`fsync` plus `F_FULLFSYNC`) is unchanged: it is the acknowledgement point
   and flushes everything. A file on a device other than the directory's is flushed in full inside the call.

Probe (`bench/commit_probe.cc`, `completion_commit_probe DIRECTORY 30 3 9`; one commit shape per pattern: 3 or 9 files of 200 KB, a manifest temporary, a
rename; 30 interleaved rounds, median, macOS x86_64 APFS, on an otherwise idle machine):

| Pattern | Device flushes | 3 files | 9 files |
|---|---|---:|---:|
| Before | 4 full | 85.7 ms | 89.6 ms |
| Directory folded in | 3 full | 63.9 ms | 68.9 ms |
| Temporary ordered | 2 full, 1 barrier | 45.1 ms | 48.9 ms |
| One ordering point | 1 full, 1 barrier | 24.9 ms | 27.9 ms |

These patterns predate the flush modes (`docs/mechanisms/flush-mode.md`): the last row mixed a barrier with a final
full flush, which neither mode issues now. The probe now runs "Before", "Directory folded in" and "One ordering
point" in full mode (4, 3 and 2 full flushes) and "Ordering point, plain" in plain mode (1 barrier, no full flush);
those numbers are not measured yet.

Strata's T11 bulk load (20000 documents, five interleaved rounds): wall time 3.39 s to 2.90 s (docs/s 5897 to 6898,
17% more), and the profile's engine row, which counts the flush wait as busy, falls 0.205 to 0.163 ms per document
(see the Xapiand note `docs/perf/t11-barriers/README.md`). Whole-process CPU per document is unchanged within noise
(0.818 to 0.809 ms): what is saved is waiting, not computation.

**Other platforms.** Linux and FreeBSD are unchanged: both calls run `sync_files` then `sync_directory` there, so they do not
help and cost nothing; no ordering-only call was tried on them. arm64 macOS is not measured.

**What the barrier guarantees.** `fcntl(2)` documents `F_BARRIERFSYNC` as ordering only: I/O `fsync`'d before it
persists before I/O issued after it, and "no assumption should be made on what has been persisted or not when this
call returns". It is not a flush. Apple documents it as "implemented on HFS and APFS" and requiring "hardware
support, which Apple SSDs are guaranteed to provide". `F_FULLFSYNC` is documented for any drive that honors a cache
flush. So the ordering holds on an internal Apple SSD; on external or third-party drives, Fusion or AppleRAID sets
and virtual disks, what APFS does with the call is undocumented, and if it degrades to a plain `fsync` a power loss
can leave a visible manifest whose files are not on the media (strata then refuses to open the index rather than
serving wrong data; acknowledged commits stay durable through the final `F_FULLFSYNC`). Hosts that cannot vouch for
their storage build their `PosixIO` in full flush mode: `order_files_and_directory` then issues `F_FULLFSYNC`
where plain mode issues the barrier, and plain mode issues no full flush at all. `PosixIOOptions::barrier_warning` is called once
per volume per process after the first barrier that ordered without flushing on storage IOKit does not identify as
an internal Apple SSD (`docs/mechanisms/barriers.md`).

**Where the barrier warns.** On macOS x86_64 (Darwin 24.6, a T2 Mac), IOKit reports the internal drive as
`APPLE SSD AP1024M`, "Physical Interconnect" `PCI-Express`, "Physical Interconnect Location" `Internal`, on the
`IONVMeBlockStorageDevice` above the APFS volume's media; a disk image's device reports `Disk Image`, `Virtual
Interface`, `File`. `F_BARRIERFSYNC` returns success on disk images formatted APFS, HFS+, exFAT and FAT32: none
returns `ENOTTY`, so the full-flush fallback never runs there and the barrier warns. The system and data volumes of
an APFS volume group report the same `st_dev` (`/` and `/System/Volumes/Data` both read 16777220 here), so they
warn as one volume. `test/sync_calls_test.cc` with `COMPLETION_EXPECT_STORAGE=apple` (the internal SSD) or `other`
(a disk image) checks the classification and the real warning on such a volume.

**Barrier errors.** The barrier falls back to `F_FULLFSYNC` only when the filesystem lacks the call (`ENOTSUP`,
`EOPNOTSUPP`, `ENOTTY`; an unrecognised `fcntl` command returns `ENOTTY` on macOS, and FAT and exFAT volumes accept
the barrier). Any other error, `EIO` among them, fails the call, as a failed flush does. `EINVAL` is not treated as
unsupported: Apple documents no such use. `test/sync_calls_test.cc` records the real `fsync` and `fcntl` sequence
through `PosixIO::replace_sync_calls` and asserts the protocol and these rules.

**For a consumer:** publish with `write files; order_files_and_directory(files + temporary); replace; sync_directory`.
Do not flip in-memory state until `sync_directory` returns. Use `sync_files_and_directory` where no rename follows.


## 2. Freeing large files costs 7–130 ms per GiB and disturbs other I/O

`unlink` of a 2 GiB synced file: macOS x86_64 118–171 ms, Linux ext4 256–269 ms,
FreeBSD UFS 91–105 ms, M1 APFS 14–19 ms. On ext4, a 4 GiB unlink raises other files'
random 4 KiB read p99 from 0.26 ms to 10–28 ms; truncating from the end in 16 MiB steps
first cuts that to 4–5 ms (p99.9 still 12–31 ms). Truncation in steps costs up to 1.9×
one unlink's total time but bounds each pause. Truncating a mapped file raises SIGBUS on
a read past the new end, so truncate only after the last mapping is released.

The probe (`bench/unlink_probe.cc`, `completion_unlink_probe DIRECTORY 2048 16`) writes a file of the given
size, settles it with `sync(2)` (on ext4 a file removed right after its `fsync` frees in microseconds; the cost
appears once the blocks are committed), and times `IO::remove` three times. Then a thread reads random 4 KiB
blocks of other files, uncached (`O_DIRECT` on Linux, `F_NOCACHE` on macOS; FreeBSD reads through the page
cache), while the main thread waits, removes a file at once, and truncates one from the end in steps before
removing it; it prints each phase's read latency quantiles.

**For a consumer:** reclaim obsolete journal segments, snapshots, and images from a
queue, in bounded steps, off the latency-critical path; never unlink a large file inline
in a commit or an election-sensitive turn. Details: strata `docs/perf/reclamation.md`.

## 3. Errors after the commit point

A failed `truncate`, `unlink`, or directory sync during reclamation that runs after a
durable commit must not report the commit as failed or fence the writer: keep the file
queued and retry. If the manifests' removal could not be followed by a directory sync,
owe that sync before queuing their data files. `PosixIO::remove` treats a missing file as
success.

## 4. Space from a removed file is free only once the removal is durable

Filesystems release an unlinked file's blocks when the unlink reaches the journal or
transaction commit, and a crash before that leaves the file in place. Admission that
counts the bytes as free at the unlink admits work the disk then refuses (strata's
review, L8: a transaction admitted by draining a reclaim queue failed every commit with
ENOSPC until something synced the directory).

**For a consumer:** keep a removed file's bytes charged until the next directory barrier
returns; a drain that removes files to make room takes that barrier before admitting.
Likewise, an operation that reserved space and then drains must keep its own reservation
through the drain (strata's L5).

## 5. Unreliable reads: retry once, then report damage

Field studies of 1.5 million disks found latent sector errors on 3.45% of disks within 32
months and silent corruption on 0.86% of nearline disks within 17 months. Transient
faults (a read that fails or returns wrong bytes once) are also routine at scale.

strata now reads a file and its checksums again once when either fails: a transient
fault heals, and damage reports as corruption, a read error included, so the caller
repairs from a replica or an older generation. Under faultfs media faults at 782 offsets
of every file, every transient fault healed and no read ever returned a wrong answer.
Details: strata `docs/design/media-faults.md`.

**For a consumer:** a journal or checkpoint reader that fences on the first failed read
treats a transient fault as damage. Retrying the read once before fencing keeps the
fail-closed guarantee and removes those false positives. A truncated-looking tail in a
consensus log is not necessarily torn: protocol-aware recovery (Alagappan et al., FAST
2018) distinguishes a damaged acknowledged entry from an unacknowledged torn write.

## 6. macOS libc++ reads `std::cin` a character at a time

On macOS, libc++'s `std::cin` reads through `getc`, which locks stdin for every
character, and `std::ios::sync_with_stdio(false)` does not change it. Feeding 300,000
documents to strata's indexer through `std::getline(std::cin, ...)` took 64.5 s on the
M1; reading stdin with `read(2)`, up to 1 MiB at a time, took 7.9 s for byte-identical
output (strata `148eebb`). A profile shows the time in `__stdinbuf::__getchar`, `getc`,
and `pthread_mutex_lock`/`unlock`.

**For a consumer:** any macOS tool that streams input through `std::cin` (a bulk loader,
a replay, a benchmark driver) pays this per character. Read the file descriptor in large
blocks instead; `read(2)` returns what is available, so an interactive peer still gets
its answer.

## 7. An owner lock on the directory handle, warned on off local filesystems

strata's small-indexes review (`docs/reviews/small-indexes-design.md`, SI-R2 and SI-R18)
probed a directory `flock` and a directory-descriptor `F_FULLFSYNC` on macOS 15 x86_64:

- `flock(LOCK_EX | LOCK_NB)` on an `O_RDONLY` directory descriptor excludes a second
  description in one process and an unrelated process (`EWOULDBLOCK`) on APFS, HFS+, and
  exFAT; the lock follows the inode across a rename and a `SIGKILL`ed holder releases it.
  All three report `MNT_LOCAL`. ext4, tmpfs, and UFS rest on a designer's probe without
  kept output; this library's `dir_lock` suite is the evidence there (CI on Linux ext4 and
  tmpfs, FreeBSD, macOS APFS).
- `F_FULLFSYNC` on a directory descriptor is a device flush: 20.5 ms p50 after a staged
  write, against 20.4 ms on a regular file and 2 µs for `fsync(dir)`. No power cut has
  tested it. The probe is `bench/dirflush_probe.cc` (`completion_dirflush_probe DIRECTORY 50`): it
  stages a 200 KB write and times one flush per call, rotating the calls, and prints the median and p90.
- Over NFS, Linux emulates `flock` as a whole-file lock that needs the file open for
  writing, or keeps it local under `local_lock`; over SMB it is a mandatory byte-range
  lock (`flock(2)`). A directory cannot be opened for writing, so a directory lock there
  either fails or excludes no other client, and the call cannot tell which.

**In this library:** the directory lock (`OwnerLockMode::directory` and `both`, and the
legacy `IO::acquire_directory_owner()`; section 9) locks on any filesystem: the owner's ruling is that a user who runs on a network filesystem
gambles knowingly, so the library warns through the caller and does not refuse. A `flock`
reported unsupported throws `std::errc::not_supported`. `PosixIO::directory_filesystem()`
classifies the filesystem for that warning: `MNT_LOCAL` on macOS and the BSDs (FUSE
included), an `f_type` allow-list on Linux (FUSE is non-local there). On macOS
`sync_directory` flushes through the directory descriptor when no `owner.lock` is held,
where it used to throw `logic_error`. ZFS and overlayfs on Linux are classed local
unprobed.

**For a consumer:** one descriptor per open directory carries both the lock and the
barrier. Call `directory_filesystem()` and warn when it is not `local`: there the lock may
fail or exclude only local holders. A host that needs real exclusion on a network
filesystem needs its own above the library (one process owning the whole root); do not
fall back to a lock file.

## 8. A symlinked root, and how its refusal shows

strata's data volumes are commonly symlinks, and `PosixIO` refused a symlinked root. The
owner's rule is to warn, not babysit, so `PosixIOOptions::follow_root_symlink` opens
through a final symlink and `allow_shared_directory` admits a foreign owner or a
group/other-writable mode; the defaults refuse as before (Detent links this library).

- `open(O_DIRECTORY | O_NOFOLLOW)` on a symlink to a directory fails with `ENOTDIR` on
  macOS 15 (probed), not `ELOOP`: `O_DIRECTORY` is checked before the symlink. Other kernels
  differ (`EMLINK` is FreeBSD's for `O_NOFOLLOW`), so the constructor treats `ELOOP`,
  `EMLINK`, and `ENOTDIR` as "maybe a symlink" and confirms with `lstat` before reopening
  through it; the suite runs on Linux and FreeBSD in CI. A symlink to a file, a dangling one, and a loop still fail.
- The flags describe the descriptor that is held (`fstat` of it), so a symlink retargeted
  afterwards moves nothing. Whether the root was a symlink is the one fact read from the
  path; it is informational.

**For a consumer:** construct the `PosixIO` with both options, read `directory_trust()`,
and warn on `foreign_owner` or `shared_writable`; a symlinked root alone needs no warning.

## 9. Two owner locks that do not exclude each other

The consolidation audit (`cpp-libraries/docs/reviews/consolidation-2026-10-19.md`, CL-2)
held `acquire_owner(true)` in one `PosixIO` and `acquire_directory_owner()` in another on
one APFS directory, and both succeeded: `flock` excludes per inode, and `owner.lock` and
the directory are different inodes. Detent used the first and strata the second.

- `owner_lock_test` runs every pairing of `file`, `directory` and `both`, through the
  legacy and options calls, in both orders, across processes and through distinct and
  shared IO objects (25 pairings each). The legacy file/directory pairing acquires in all
  three (8 of 25, the unsafe control); the other 17 exclude. CI runs it on macOS, Linux
  and FreeBSD.
- macOS has distinct `ENOTSUP` (45) and `EOPNOTSUPP` (102); Linux defines them equal. Both
  map to `std::errc::not_supported`, which is `ENOTSUP`.
- Linux NFS without lockd returns `ENOLCK` from `flock`. It surfaces as a plain `system_error`,
  not `not_supported`, so it fails closed: a consumer that proceeds unlocked on
  `not_supported` (strata's warn policy) refuses there instead.
- The directory-first lock error text now reads "lock journal directory: ... does not lock
  directories" (the legacy text was "directory owner lock: ..."); the code is unchanged.
- A new call does not repair binaries already running: an old file-only process and an
  old directory-only process still do not exclude each other.

**In this library:** `IO::acquire_owner(OwnerLockOptions)` with `OwnerLockMode::both` takes
the directory lock, then `owner.lock`, and releases in reverse; a `both` contender against
a directory-only holder stops before opening or creating `owner.lock`, so it writes
nothing. An unsupported directory lock fails closed in `both`, so a filesystem where
`owner.lock` locked but the directory does not now refuses.

**For a consumer:** move mutable owners to `both`, and qualify the directory lock on each
deployment filesystem first. Until every process that can address a directory takes the
same protocol, keep it under one protocol: a directory-only owner is safe only where no
file-only owner can ever reach the directory, including during creation.

## 10. Completion wake: Darwin AIO cannot notify a kqueue

Xapiand measured single-write latency through this library on macOS x86_64 (6 trials x 500
PUTs of one small document, medians of the trials' p50 and p99): `AsioCompletionDriver` p50
1.12 ms, p99 3.95 ms, against `InlineCompletion` on the same Asio loop at 0.93 / 1.50 ms. The
queue submitted each write as `aio_write` with `SIGEV_NONE`, so nothing woke the loop when it
finished: the driver reaped it when its 1 ms timer fired.

`bench/aio_notify_probe.cc` asks the host which notifications an AIO write can deliver. macOS
15.8 (Darwin 24.6, x86_64): `SIGEV_KEVENT` and `SIGEV_THREAD` fail at `aio_write` with `EAGAIN`;
`EVFILT_AIO` registration fails with `ENOTSUP`; `SIGEV_NONE` is accepted and the kqueue stays
silent; `SIGEV_SIGNAL` reaches a kqueue through `EVFILT_SIGNAL`, but only with a process-wide
signal disposition. FreeBSD accepts `SIGEV_KEVENT`.

**In this library:** macOS runs every primitive on the queue's worker, which triggers
`EVFILT_USER` when it stores the result, so the loop wakes as the write finishes
([mechanisms/completion-wake.md](mechanisms/completion-wake.md)). Darwin's AIO already ran each
request on a kernel thread, and the queue has one slot, so nothing is lost by it. The Asio
driver, on every platform, waits on the descriptor alone, bounded by a 1 ms `task::deadline`,
instead of an Asio operation group of the descriptor and a timer, which resumed the coroutine
only after the cancelled timer's handler had run. The deadline is a watchdog against a lost
wake: with every wake lost, a write is reaped 1.83 ms (p50) to 2.47 ms (max) after its file call
ends, one wheel tick plus the loop's wake late (500 writes, strict, at completion:56b18aa, job
261202-045807-c2959a). FreeBSD keeps native AIO with `SIGEV_KEVENT`; Linux's queue is unchanged.

**Before and after.** `bench/write_latency_probe.cc` times one 4 KiB append per write, 500 us
idle between writes, through `InlineCompletion` (on a `task::blocking_scheduler` and on the Asio
loop), the driver, the driver on a file only the worker can run, and (after) the handoff floor:
a semaphore to a thread and `EVFILT_USER` back, with no scheduler. It stamps each write's stages.
macOS 15.8 x86_64 (i9-9980HK, APFS), exclusive holds, four runs a side of 6 trials x 500 writes,
before at completion:bdc77ba (native AIO, timer group) and after at completion:56b18aa. Each
cell is the median over the 24 trials of the trial's p50 or p99, with the trials' range, in
microseconds:

| Arm | p50 before | p50 after | p99 before | p99 after |
|---|---|---|---|---|
| `InlineCompletion`, blocking scheduler | 41.7 (25.2-56.4) | 41.8 (25.8-59.6) | 111 (50-1471) | 118 (54-126) |
| `InlineCompletion`, Asio loop | 35.8 (26.9-52.9) | 38.0 (27.0-51.6) | 101 (47-135) | 94 (49-1187) |
| driver, `PosixIO` file | 1344 (39-1386) | 64.4 (47.1-76.5) | 1540 (1281-1578) | 152 (77-175) |
| driver, worker-only file | 79.2 (66.4-104.4) | 56.4 (47.8-80.5) | 180 (113-199) | 123 (78-182) |
| handoff floor | - | 52.7 (41.1-74.8) | - | 120 (65-10286) |

Jobs: before 261202-063629-aaf8a5, 261202-110245-1b1cec, 261202-110249-7989a1,
261202-110253-a1db12; after 261202-063617-c450ab, 261202-110247-7ad8a9, 261202-110251-81166d,
261202-110255-c1f664. Before, the driver's p50 was bimodal: a write that finished before the
driver's first poll after submitting it was reaped at once, the rest at the 1 ms timer. One run
caught most writes early (p50 39-88 us), three caught few (p50 1306-1386 us); every run's p99
was 1.28-1.58 ms. After, every write wakes the loop as it finishes: the driver's p99 falls by
about 10x and its p50 by 20x against the bimodal before.

**What is left: the handoff.** The driver stays above `InlineCompletion` on the loop: paired by
trial, its p50 is higher in 24 of 24 trials, by a median 23.4 us (9.9-35.8), outside the
trials' spread, and its p99 by a median 49 us. The stamps say where it goes (medians of the
four runs' stage medians, us):

| Arm, after | submit to the worker's call | the write | its end to the loop's reap |
|---|---|---|---|
| `InlineCompletion`, Asio loop | 0.2 | 39.3 | 0.3 |
| driver, worker-only file | 8.6 | 37.0 | 13.9 |
| handoff floor | 8.1 | 33.2 | 12.3 |
| driver, worker-only file, before | 9.6 | 41.1 | 33.5 |

Two thread wakes that inline does not pay, the worker's from its semaphore (about 8 us) and the
loop's from `kevent` (about 12 us), are the floor: paired by trial, the floor sits a median
15.4 us above inline. The driver adds about 2 us over the floor in those two stages (its own
wait cost 20 us more in the reap before the deadline replaced the operation group), and the
driver on a `PosixIO` file matches it on the worker-only file within 1.6 us (paired median).
At Xapiand's scale, a 0.93 ms write, the residue is about 2.5% of p50.

**Bounded spins.** `CompletionSpin{loop, worker}` (off by default) lets the owner spin on the
worker's result for `loop` before its descriptor wait, once per primitive, and the worker spin
on its semaphore for `worker` before blocking. The probe's spin arms (`SPIN_US`) run the
worker-only file with them, beside its A/A twin; strict, macOS 15.8 x86_64, 24 trials x 500
writes, at completion:7a2897d. Gap is the paired median of the trial's p50 or p99 over
`InlineCompletion` on the loop; vs none is the paired p50 against no spin (q25..q75); catch is
the share of primitives a spin reaped; CPU is getrusage over every thread, us per write and us
per second of the loop asleep:

| 500 us between writes (261206-224332-470f32) | p50 gap | p99 gap | p50 vs none | catch | CPU/write | idle CPU/s |
|---|---|---|---|---|---|---|
| no spin | +23.2 | +61.5 | - | - | 115.5 | 174 |
| no spin, A/A twin | +23.2 | +68.4 | -1.7 (-7.7..+3.6) | - | 113.9 | 176 |
| loop 20 us | +21.0 | +64.5 | -1.4 (-8.6..+7.5) | 36% | 121.7 | 216 |
| loop 50 us | +19.7 | +57.2 | -6.4 (-9.1..-1.2) | 61% | 120.2 | 203 |
| loop 100 us | +17.7 | +56.1 | -6.2 (-16.0..+4.2) | 81% | 124.2 | 191 |
| worker 50 us | +25.6 | +106.4 | +0.2 (-18.6..+17.3) | 0% | 165.4 | 178 |
| both 50 us | +23.9 | +91.0 | -6.7 (-17.7..+8.8) | 63% / 0% | 176.2 | 191 |

| back to back (261206-224338-4276cb) | p50 gap | p99 gap | p50 vs none | catch | CPU/write | idle CPU/s |
|---|---|---|---|---|---|---|
| no spin | +14.7 | +34.7 | - | - | 44.9 | 208 |
| no spin, A/A twin | +15.3 | +27.1 | +0.3 (-1.7..+4.0) | - | 43.6 | 196 |
| loop 50 us | +3.4 | +32.1 | -13.0 (-14.9..-8.1) | 85% | 28.2 | 229 |
| worker 50 us | +6.7 | +47.0 | -9.1 (-10.9..-4.8) | 97% | 36.0 | 205 |
| both 50 us | +1.7 | +11.4 | -13.3 (-15.3..-8.4) | 77% / 100% | 25.9 | 191 |

`InlineCompletion` on the loop: 64.5 / 14.7 CPU us per write, 228 / 183 idle. No spin costs idle
CPU: each is bounded and starts only after a submit or a primitive, and every arm's idle second
sits in the same 174-229 us band as inline's. With 500 us between writes no spin closes the
gap: the worker's semaphore wake (about 9 us) is past any worker spin by then, and an owner spin
that catches the result still pays the reap (wake stage 13.3 -> 7.5 us at 50 us); its best,
loop 50 us, sits at the edge of the A/A band. A worker spin there is pure cost (+39 us CPU per
write, p99 +33 us). Back to back, as the primitives of one operation run, the spins catch nearly
every primitive: the owner's spin cuts the p50 gap from 15 to 3 us and saves 16 us of CPU per write (fewer kernel
wakes), and both spins bring p50 within 2 us of inline. A loop spin also holds the loop's other
work up to its budget on each primitive, and spends its whole budget on a long one (a sync).
At Xapiand's 0.93 ms write, loop 50 us is worth about 6 us (0.7%) per isolated write.
