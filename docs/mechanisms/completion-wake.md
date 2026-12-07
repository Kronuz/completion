> Status: CURRENT (2026-12-02) how a finished primitive wakes the loop that awaits it, on each platform.

# Completion wake

A native queue has one notification descriptor (`notification_descriptor()`). A loop that waits on
it alone reaps every primitive the moment it finishes: each finished primitive makes it readable,
and the first `poll()` after that returns the completion. `AsioCompletionDriver` waits on a
duplicate of it with one `async_wait`, bounded by a 1 ms `task::deadline` on the scheduler's timer
wheel: a watchdog against a lost wake. It fires one wheel tick plus the loop's wake late: with
every wake lost, a write is reaped 1.8-2.5 ms after its file call ends (macOS x86_64, job
261202-045807-c2959a). The wake
ends the wait at once; the deadline is disarmed when the wait returns, with no Asio timer or
operation group to cancel and reap, so the coroutine resumes in the handler that saw the wake.
If the descriptor's wait fails, the driver polls every 1 ms (`task::sleep_for`) from then on.

| Platform | Primitive | Runs on | What makes the descriptor readable |
|---|---|---|---|
| Linux | ring opcodes (`Write`, `Read`, `Sync`, `SyncData`, ...) | the kernel, `io_uring` | the CQE, through the eventfd registered with `IORING_REGISTER_EVENTFD` |
| Linux | any other, or without a ring | the queue's worker | the worker's `write` to the eventfd, after it stores the result |
| FreeBSD | `Write`, `Read`, `Sync`, `SyncData` on a `PosixFile` | the kernel, POSIX AIO | the AIO request's `SIGEV_KEVENT` on the queue's kqueue |
| FreeBSD | any other | the queue's worker | `EVFILT_USER` `NOTE_TRIGGER`, after it stores the result |
| macOS | every primitive | the queue's worker | `EVFILT_USER` `NOTE_TRIGGER`, after it stores the result |

macOS runs no primitive as POSIX AIO. Darwin refuses every AIO notification that could reach a
kqueue: `aio_write` with `SIGEV_KEVENT` or `SIGEV_THREAD` fails with `EAGAIN`, and `EVFILT_AIO`
registration fails with `ENOTSUP`. `SIGEV_SIGNAL` reaches a kqueue through `EVFILT_SIGNAL`, but
only with a process-wide signal disposition, which a library may not take from its host. With
`SIGEV_NONE`, the only remaining choice, a finished write waited for the driver's 1 ms watchdog;
Darwin's AIO runs each request on a kernel thread anyway, so the worker costs it no parallelism
(the queue has one slot). `bench/aio_notify_probe.cc` prints what a host accepts.

## Ordering

The worker stores the result, then publishes `ready_` with release, then triggers the event. The
owner's `poll()` drains the kqueue and reads `ready_` with acquire, so a wake always finds the
result, and a result stored after a drain raises a new wake. A lost trigger (a failed `kevent`,
counted in `CompletionStats::notification_errors`) leaves the result in place for the watchdog.

## Tests

- `test/queue_wake_test.cc` (CTest `completion_queue_wake`): writes, reads and syncs on a
  `PosixFile`, each awaited by `poll(2)` on the descriptor alone with a 2 s bound, each result
  checked by value, reaped by the first `poll()` after the wake.
- `test/driver_watchdog_test.cc` (CTest `completion_driver_watchdog`): every wake lost (the driver
  watches a descriptor nothing writes); each write is held in the file until the driver's first
  poll, then reaped by a deadline poll (polls >= 2 x writes), by value, the slowest file-call-end
  to reap under 100 ms.
- `test/completion_stress_test.cc` (CTest `completion_stress`): concurrent operations of writes,
  reads and syncs through the driver while another thread cancels some; every submitted primitive
  completes exactly once. CI runs it under TSan.
- `bench/write_latency_probe.cc`: single-write latency through each engine, with where the time
  goes; the numbers are in [PLATFORM_FINDINGS.md](../PLATFORM_FINDINGS.md), "Completion wake".
