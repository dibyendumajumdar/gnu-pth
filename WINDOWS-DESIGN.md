# Native Windows port of GNU Pth

**Status:** The port packages native M:N scheduling and cooperative TCP
and UDP I/O through vendored wepoll. The follow-up phases in section 7
are complete. A blocking native call stalls every green thread on its
scheduler.

### Requirements

| | Supported |
|---|---|
| Processor | x64 only. ARM64 and 32-bit builds are rejected at configure time. |
| Windows | Windows 10 or Windows Server 2016 and newer. |
| Compiler | MSVC from Visual Studio 2022 17.8 or newer, or Visual Studio 2026. `PTH_MP=ON` needs C11 `<threads.h>`, which arrived in 17.8. |
| CMake | 3.19 or newer; 3.20 for the `ctest --test-dir` form used below. The Visual Studio 2026 generator needs 4.2. |
| Python | 3.8 or newer, at build time only. |
| Library form | Static library. `BUILD_SHARED_LIBS` is rejected. |

The library links `ws2_32` and `synchronization`, both part of the
Windows SDK. The exported `pth::pth` target names them.

CI builds and tests on two hosted images: `windows-2022` (Windows
Server 2022, Visual Studio 2022) and `windows-latest` (Windows Server
2025, which shares the Windows 11 24H2 kernel, with the newest Visual
Studio). GitHub hosts no x64 Windows 11 client image, so Windows 11
itself is covered only through that shared kernel. Development and the
measurements in this document used Windows 10 build 19045 with Visual
Studio 2026.

### Building and testing on Windows

No Git Bash is needed. From the project root in PowerShell run

```powershell
cmake -S . -B build-win -G "Visual Studio 18 2026" -A x64 -DPTH_MP=ON
cmake --build build-win --config Debug
ctest --test-dir build-win -C Debug --output-on-failure
```

Leave out `-G` to use the newest installed Visual Studio, or name
`"Visual Studio 17 2022"`. Repeat the build and test commands with
Release for the optimized build.
New builds default to `PTH_MP=ON`. Use `-DPTH_MP=OFF` for a single-scheduler build. Unix
defaults are unchanged.

### Installation and package verification

After building Release, run these commands from the source root.

```powershell
cmake --install build-win --config Release --prefix "$PWD/stage"
cpack --config build-win/CPackConfig.cmake -C Release -B packages/Release
cmake -S windows-consumer -B client -A x64 "-Dpth_DIR=$PWD/stage/lib/cmake/pth" -DEXPECT_MP=ON
cmake --build client --config Release
ctest --test-dir client -C Release --output-on-failure
```

For a ZIP, extract it and point `pth_DIR` at the extracted package's
`lib/cmake/pth`. The example needs only CMake, an x64 MSVC toolchain and
the installed package. It uses `find_package(pth CONFIG REQUIRED)` and
links `pth::pth`, which supplies the public header path, Winsock linkage
and the MP definition. The program exchanges a loopback UDP datagram
across schedulers when MP is enabled. Pass `-DEXPECT_MP=OFF` for single mode.

Keep MP and single builds in separate prefixes. Debug (`pthd.lib`) and
Release (`pth.lib`) can share a prefix within a mode. Match the consumer
configuration and MSVC runtime to the library (default /MDd or /MD).
Create ZIPs in separate configuration directories because their names
include the scheduler mode only. The archive includes the vendored wepoll
code in the static library and both projects' license notices.

CI builds both modes in Debug and Release on both hosted images, repeats
the socket, lifecycle and applicable worker tests three times, then
builds the example against each extracted ZIP on a separate
`windows-latest` runner. Only the test library
contains failure injection hooks. The lifecycle test forces failed fiber,
poller, wake socket and worker setup, checks recovery and reports handle
and private byte counts across 32 cycles after warmup.

### Windows performance sample

Configure with `-DPTH_BUILD_BENCHMARKS=ON`, build Release and run
`build-win/Release/bench_windows.exe`. The following are column-wise
medians of three runs per mode on Windows 10 build 19045, Intel Core
i9-9980HK (16 logical processors), MSVC 19.52.37032 x64 Release, NMake.

| Measurement | MP off, 1 scheduler | MP on, 4 schedulers |
|---|---:|---:|
| Fiber transfers/s | 5,505,507 | 5,468,554 |
| Idle CPU seconds over 3 s | 0 recorded | 0 recorded |
| Private bytes per parked fiber | 35,584 | 35,536 |
| Message delivery p50 / p95 / p99 (µs) | 4.4 / 4.7 / 6.6 | 186.0 / 256.2 / 281.9 |
| Locked increments/s, all tasks on scheduler 0 | 23,529,412 | 5,376,995 |
| Locked increments/s, tasks spread across 4 schedulers | n/a | 5,755,131 |

The yield loop counts two transfers per yield over 500,000 iterations
after warmup, including scheduler overhead. Process CPU accounting can
miss short bursts. Memory is the change in private commit divided by
256 mutex waiters, including allocator overhead. Each of 500 messages
follows a 2 ms requested nap to let the receiver park. Timing starts
before enqueue and ends when the wait returns on the last scheduler,
so the MP case includes a remote wake. Eight tasks perform 25,000
protected increments each, including spawn and join in elapsed time.
On one scheduler tasks can run serially without contention. MP results
with all tasks on scheduler 0 ranged from 4.3 to 13.7 million increments/s.
These samples are local baselines, unsuitable as CI thresholds.
They predate Phase 10, which changed the contended figures, and the
message port change, which changed the MP message delivery figure. See
"Phase 10" and "Message port notification" in section 7 for current
measurements.

### Current Windows behavior

- Call `pth_init` and `pth_kill` from the same ordinary Windows thread.
  Initialization rejects a host already running as a fiber with `EPERM`.
- `pth_init()` starts scheduler 0. Call `pth_mp_init(n)` to grow to a total
  of up to 64 schedulers. Serialize lifecycle calls on scheduler 0. Finish
  submitting work and join threads before `pth_mp_shutdown()`, then call
  `pth_kill()`. Calling `pth_kill()` with live workers fails with `EBUSY`.
- Each auxiliary scheduler uses a C11 thread. OS-thread TLS identifies
  the active scheduler. Green-thread keys remain in the thread control
  block. The scheduler count includes new workers only after the entire
  group has initialized. Failed expansion leaves existing workers running.
- Windows Interlocked operations protect the inbox and lock words without
  requiring experimental compiler flags. Each scheduler owns a wepoll
  instance. M:N builds register a verified TCP loopback pair per scheduler
  before publishing it. Producers post, then send a byte only if the
  target scheduler has declared it is about to block. Consumers drain
  notification bytes and recheck the inbox and message ports. A full
  buffer leaves earlier bytes outstanding. A one-second watchdog bounds
  long M:N waits. Shutdown keeps notification sockets alive until all
  workers have finished. Pth balances its own Winsock references. The
  vendored wepoll library retains its separate process-wide reference.
- The scheduler and green threads use Win32 fibers with floating-point
  context switching. Stack sizes are reserve requests with a 64 KiB
  minimum and 16 KiB initial commit request. Windows rounds these sizes.
  A non-null `PTH_ATTR_STACK_ADDR` fails with `ENOSYS`.
- Relative naps and execution accounting use QueryPerformanceCounter.
  Timed waits end on a system timer tick, 15.6 ms by default. Pth does
  not call `timeBeginPeriod`. An application that needs finer timers
  calls `timeBeginPeriod(1)` itself.
  Absolute timer events use Unix wall time in Winsock's `timeval`.
  Its signed 32-bit seconds field limits dates to January 2038.
- `PTH_HAVE_POSIX` is 0. Select and signal events fail with `ENOSYS`.
  `pth_ctrl_t` is pointer-sized on Windows for `PTH_CTRL_GETNAME` and
  remains `long` on Unix.
- `test_windows_mp` checks simultaneous worker progress on distinct OS
  threads, stable affinity across yields, repeated expansion and shutdown,
  and 1,600 remote spawn/join pairs per run.
- `test_windows_fiber` exercises host conversion, cancellation, timer waits,
  repeated startup and shutdown, and reports process private bytes before
  spawning 256 fibers, while parked, and after exit before join.

### Cooperative socket I/O

After `pth_init()`, use Winsock to create, bind and listen on sockets.
Use `pth_connect`, `pth_accept`, `pth_send`, `pth_recv`, `pth_sendto` and
`pth_recvfrom` for cooperative operations. They try the operation first
and park only the calling fiber on `WSAEWOULDBLOCK`. Asynchronous connect
checks `SO_ERROR`. Address lengths and byte-count results use `int`.
Accept returns a full-width `pth_socket_t` or `INVALID_SOCKET`. Other
calls return `SOCKET_ERROR` on failure. Native failures set `errno` and
preserve the Winsock error for `WSAGetLastError()`.

The first wrapper call sets nonblocking mode and leaves it enabled.
Do not switch it back. Accepted sockets start nonblocking and may be
handed to another scheduler before first use. TCP writes can be short.
Loop over the remaining bytes. Requests above `INT_MAX` fail with
`EMSGSIZE`. Receive with `MSG_WAITALL` fails with `EOPNOTSUPP`.

Each operation has an `_ev` variant taking an extra event ring. For
example, pass `pth_event(PTH_EVENT_TIME, pth_timeout(2, 0))` as the final
argument to `pth_recv_ev` for a two-second deadline. If that event wakes
the wait first, the operation fails with `EINTR` and the timer is marked
as occurred. The caller owns and frees the ring. An interrupted connect
can still complete in Winsock. Close the socket to abandon the attempt.

### Waiting for sockets

Use `pth_socket_event(s, PTH_UNTIL_FD_READABLE)` or the write or exception
goal with a nonblocking Winsock `SOCKET`. Pass the event to `pth_wait`
and inspect `pth_event_status` before retrying I/O. Multiple waiters can
share a socket using separate events. Readiness may indicate EOF or an
error. For direct events the caller sets nonblocking mode and frees the
events.

The first wrapper use or successful event registration binds a socket to
its scheduler through timeouts and cancellation. Use `pth_socket_close(s)`
on that scheduler before shutdown. A foreign operation fails with `EBUSY`
even if it could complete immediately. Managed
close deregisters before calling `closesocket` and marks outstanding
events failed. Direct native close of a managed socket is unsupported.
The runtime closes only its internal sockets at teardown.

The registry maps full-width socket values to per-scheduler slots.
A generation and index travel through wepoll, so a stale result cannot
target a later registration. A separate identity check after each wait
protects a ready fiber from retrying on a recycled handle. This identity
lasts through changes to the wepoll interest mask. `test_windows_netio`
exercises loopback TCP and UDP, timer and cancellation cleanup, multiple
readers racing with close, and two rounds of 120 concurrent receivers.
`test_windows_wepoll` exercises stale tokens,
shared interests, close, cancellation, TCP half-close, 160 UDP sockets,
and a saturated notification pair at the sleep boundary.

This document complements [MULTISCHED-DESIGN.md](MULTISCHED-DESIGN.md).

## 1. Goals and scope

Run the existing cooperative M:N scheduler natively on Windows 10/11 x64,
initially as a static library built with CMake and a recent Visual Studio
2022 toolchain. Neither WSL nor Cygwin should be needed to build or run it.

Keep scheduling policy, thread ownership, queues, cancellation, joins,
message ports, Pth synchronization and event composition in shared code.
One OS thread runs each scheduler. Each green thread stays on its owning
scheduler. Windows supplies context switching, not scheduling policy.

The first release targets applications using these facilities, timers and
TCP/UDP sockets. It is **not** a POSIX compatibility layer. Defer process
forking, POSIX signals and signal masks, syscall interposition, pthread
emulation (both since removed from the library on every platform),
caller-provided stacks, and readiness for regular files, console
handles and arbitrary pipes. Blocking native calls can stall a whole
scheduler. Document this prominently in pth.pod.

Expose capabilities in the generated public header. Omit APIs whose types
have no Windows equivalent; reject unsupported options on shared APIs with
a documented error. Never silently ignore a requested feature. Preserve
existing Unix signatures, defaults and behaviour.

## 2. Platform boundaries

Use small internal functions and compile-time backend selection. Avoid a
second scheduler loop or runtime dispatch on every context switch.

| Responsibility | Existing Unix path | Proposed Windows path |
| --- | --- | --- |
| Scheduler workers | pthreads | C11 threads |
| Machine contexts | pth_mctx.c methods | Win32 fibers |
| Persistent socket readiness | epoll or kqueue | wepoll over Winsock2 |
| Scheduler notification | nonblocking pipe | nonblocking loopback socket pair |
| Elapsed time | existing time helpers | QueryPerformanceCounter |
| Atomic operations | existing pth_atomic.h | C11 atomics or Interlocked |

### Workers and scheduler state

Replace the unsigned long worker identifier and direct OS macros in
pth_sched.c with a private worker type and start/join adapters. Compile
and link a probe for thrd_t, thrd_create and thrd_join. Adapt the worker
entry point to return int and translate C11 result codes explicitly.
Retain the existing bootstrap acknowledgement and exit protocol: creating
a worker does not mean its scheduler is ready. Never block in join while
the worker still needs progress from the calling scheduler.

Keep signal masking in the Unix backend. Keep pthreads on Unix initially;
changing that backend is a separate decision. If C11 threads are missing,
fail configuration with a clear diagnostic for M:N builds. A future
_beginthreadex adapter can support older runtimes.

Use OS-thread TLS for the current scheduler, not for green-thread keys.
Keep Pth keys and cleanup handlers in the thread control block (TCB).
Verify errno and Winsock error handling across yields; capture failures
before calling helpers that may overwrite the error.

### Contexts and stacks

1. Convert the calling thread and each worker with ConvertThreadToFiberEx.
   Record the original fiber as the return context. Reject an already
   converted host thread initially, before taking ownership of its state.
2. Create scheduler and green-thread fibers with CreateFiberEx. Use a
   correctly typed Windows callback that enters the Pth trampoline. Apply
   a consistent floating-point context policy to all fibers.
3. Switch with SwitchToFiber. Route normal return and cancellation through
   Pth cleanup and transfer back to the scheduler. **Never return from the
   fiber entry callback**: that would terminate the hosting OS thread.
4. Delete stopped fibers only after switching off their stacks. Separate
   stack reclamation from the joinable TCB's lifetime. Switch back to the
   original fiber before deleting the scheduler and converting back with
   ConvertFiberToThread. Unwind failed initialisation in reverse order.

In pth_tcb.c bypass malloc, stack sentinels and free for fiber-owned stacks.
Map requested stack size to reserve size with a documented minimum and
separate initial commit. Test actual memory use with many idle fibers.
Audit stack checks in the scheduler and pointer-to-long casts throughout
the port: Windows x64 has 32-bit long and 64-bit pointers.

### Time and contention

Use a monotonic clock for elapsed intervals and retain wall-clock semantics
for public absolute timestamps. Recompute remaining time after wakeups;
round positive sub-millisecond waits up and clamp large values before
passing milliseconds to wepoll. Reserve infinite waits for no deadline.

Preserve the adaptive spinlock fast path and the acquire/release guarantees
of pth_atomic.h, including pointer publication in the inbox. Probe atomics
separately from threads. Use YieldProcessor for short spins, thrd_yield
for OS yields and a bounded OS sleep for prolonged contention. Do not
call Pth scheduling or interposed sleep functions while acquiring a lock.
Measure Windows timer granularity before choosing backoff constants.

Consider WaitOnAddress plus WakeByAddressSingle only after benchmarking.
Parking requires an unlock notification protocol and a retry loop; it is
not a drop-in replacement for sleep. Compare throughput, CPU and tail
latency under oversubscription with test_mutexcontend.

Phase 10 made these measurements and replaced the timed backoff with
parking. See section 7.

## 3. Networking and wakeups

### Why wepoll

Pth waits for readiness and retries an operation. wepoll preserves that
model. Native I/O completion ports (IOCP) report completion of submitted
operations, requiring new rules for buffer lifetime, timeout, cancellation
and late completions. Choose wepoll for the first release. Keep backend
details private, but do not assume IOCP could later replace wepoll without
changes to the I/O wrappers.

Pin a reviewed wepoll revision, record its licence and provide an offline
build path. Link Winsock2 and any dependencies required by that revision.
Balance WSAStartup and WSACleanup across successful and failed starts;
release the library's Winsock reference only after all workers stop.

### Handle types and API

The existing epoll path in pth_sched.c uses an int poller and indexes
evp_reg by descriptor. Neither assumption holds on Windows.

- Use HANDLE for the wepoll instance, check for NULL and use epoll_close.
- Use SOCKET and INVALID_SOCKET for sockets, and closesocket for disposal.
  Do not cast sockets to int or treat CRT descriptors as sockets.
- Introduce a public pth_socket_t (int on Unix, SOCKET on Windows) for
  socket operations, including accept results. Audit prototypes, event
  storage, variadic extraction, formatting and tests together. Provide a
  typed socket-event constructor so callers need not guess a vararg type.
- Retain Unix direct indexing. On Windows map SOCKET to a compact slot per
  scheduler. Return a slot ID and generation in epoll_event.data.u64;
  discard stale events after removal or reuse. Never expose a pointer into
  a reallocatable array. Keep readiness aggregation for multiple waiters.

Use level-triggered readiness. Require nonblocking sockets for cooperative
I/O and document mode ownership for externally supplied sockets. On
WSAEWOULDBLOCK, wait and retry. Check SO_ERROR after asynchronous connect.
Translate Winsock errors consistently and test EOF, reset and half-close.

For the first milestone with networking, restrict each socket's waits and
close to one owner scheduler. Reject conflicting registrations explicitly.
On managed close, invalidate the generation, deregister before closesocket,
and resolve outstanding waiters with an error. Document that direct native
close while registered is unsupported. Cross-scheduler socket sharing
requires coordinated deregistration and acknowledgement before reuse.

### Cross-scheduler notification

The current sigpipe also wakes idle schedulers for inbox messages.
wepoll cannot monitor a Windows anonymous pipe. Create a connected TCP
pair on loopback per scheduler, verify the accepted peer, close the
temporary listener and make both endpoints nonblocking. Register the read
endpoint before publishing the scheduler as ready.

1. Producer publishes the message to the existing atomic inbox, then
   sends a notification byte. The byte carries no message data.
2. Consumer drains the socket until it would block, then consumes the
   inbox. Check pending work again before sleeping.
3. Treat backpressure as a pending wake only when delivery is assured.
   Use a bounded wait and inbox recheck as a fallback during bring-up.
   Treat EOF or permanent socket errors as scheduler failures, not idle
   readiness. Stop producers before tearing down the pair.

Start without explicit wake coalescing. Stress the race between draining,
publishing and entering the wait before optimising it. A Win32 event
alone cannot interrupt a blocked wepoll wait.

Phase 10 added coalescing: a byte is sent only to a scheduler that has
declared it is about to block. See section 7.

## 4. Implementation plan

Each phase should leave the Unix build and tests passing. Estimates are
engineering days for planning, not measured delivery commitments.

| Phase | Work | Exit criterion | Days |
| --- | --- | --- | ---: |
| 1. Build | Isolate POSIX checks, headers and sources; add capability probes and Windows configuration | Clean native configure, header generation and public-header compile test | 3-5 |
| 2. Fibers | Implement contexts, stack ownership, time and single-scheduler waits | Spawn, yield, join, cancel, timers and repeated init/kill pass | 3-5 |
| 3. M:N | Add C11 workers, TLS, atomics and notification interface; use a temporary native event for idle waits if necessary | Multiple workers make progress, wake and shut down without application networking | 3-5 |
| 4. Readiness | Integrate wepoll, socket registry and loopback notifications | Idle worker wakes from wepoll; stale events and shutdown races tested | 5-10 |
| 5. Socket API | Port wrappers, socket events, error translation and close handling | Loopback TCP/UDP, cancellation, timeouts and handle reuse pass | 5-10 |
| 6. Release | Stress, performance, CI, packaging and pth.pod capability table | Installed library builds and runs a standalone consumer on clean Windows | 5-10 |

Total: **24-45 engineering days**, excluding full POSIX emulation. Revisit
after phases 1 and 2, especially if the compiler exposes further assumptions
about Unix headers, C extensions or stack management.

### Build details

Replace the blanket native Windows rejection in CMakeLists.txt only once
the platform branch can diagnose unsupported combinations. Select fibers
instead of probing Unix context methods. Keep wepoll distinct from Linux
PTH_SCHED_EPOLL and its poll dependencies. Disable unsupported emulation
and interposition options with explicit configuration errors if requested.

The emulation and interposition options have since been removed everywhere.
The Windows build rejects `BUILD_SHARED_LIBS`, the three `PTH_SCHED_*`
options and any `PTH_MCTX_MTH` other than `fiber`.

The current pth_p.h generator invokes sh and shtool scpp to extract private
declarations. Provide a portable generator or equivalent CMake step and
compare its output against the existing generator on Unix. Verify dependency
tracking by editing an input and rebuilding. Test on a Windows host without
Git Bash on PATH. Do not require developers to maintain two private headers.

## 5. Verification and release gates

- Run Debug and Release CTest jobs on Windows x64, plus Linux epoll and
  Unix fallback configurations. Run both single and multiple schedulers.
  Report unsupported tests as such, not as passing.
- Port test_mpsched, test_join_mp, test_mutexfair_mp, test_msgport_mp and
  test_syncstress first. Split signal-specific assertions from cancellation
  tests. Verify actual worker overlap and stable scheduler affinity.
- Adapt test_netio_mp and test_epoll_scale to loopback sockets (in the
  end `test_windows_netio` and `test_windows_wepoll` were written instead
  and the two Unix tests are not built on Windows). Include
  more sockets than FD_SETSIZE, sparse handle values, many idle sockets,
  concurrent timers, rapid close/reopen and cancellation during waits.
- Force inbox publication at the sleep boundary and saturate the wakeup
  socket. Check every message is processed exactly once. Use watchdogs and
  count fallback wakeups so a periodic timeout cannot hide lost notifications.
- Inject failures during worker creation, fiber allocation and socket setup.
  Repeat startup and shutdown while monitoring handle count and committed
  memory. Verify that host threads survive green-thread exit.
- Record context switches per second, idle CPU, wake latency percentiles,
  memory per fiber and lock contention results. Compare like-for-like
  workloads and publish toolchain, hardware and scheduler counts.

## 6. Post-implementation review through Phase 6

Reviewed commit `60da909` against the design and release gates above.
The port is ready for application integration testing. Before recommending
production use, resolve the two reproduced failures below and audit the
lifetime of cross-scheduler wakeups. The review found no need to redesign
the scheduler or replace the networking backend.

### Implementation and verification status

| Area | Evidence at Phase 6 |
| --- | --- |
| Native build | MSVC x64, portable header generation and capability probes |
| Fibers and timers | Host conversion, stack reclamation, monotonic intervals and absolute wall-clock events |
| M:N scheduling | C11 workers, scheduler TLS, Interlocked operations, worker overlap, affinity and startup rollback |
| Networking | Vendored wepoll, generation checks, socket ownership, cooperative TCP/UDP and loopback wakeups |
| Windows tests | Visual Studio 2026 on Windows 10 passed 19/19 M:N and 8/8 single-scheduler tests in each of Debug and Release |
| Linux regression tests | WSL passed 20/20 epoll and 7/7 poll tests |
| Packaging | The standalone UDP consumer passed against all four relocated ZIPs locally. Hosted clean-machine verification remains open |

### Reproduced correctness issues

1. **Disabled cancellation interrupts waits.** A green thread set
   `PTH_CANCEL_DISABLE | PTH_CANCEL_DEFERRED` and started a one-second
   nap. Another thread requested its cancellation. The nap returned
   `FALSE` after 0 ms instead of completing after one second.
   In `pth_win32.c`, `pth_sched_eventmanager` treats a pending cancellation
   request as sufficient to wake the waiter. In `pth_cancel.c`,
   `pth_cancel_point` checks whether cancellation is enabled and leaves
   the request pending when disabled. Subsequent waits may also wake
   early. Check the analogous Unix scheduler paths and verify that the
   pending request is honored once cancellation is enabled again.

2. **A condition wait reports success after socket registration fails.**
   With a socket event created before the socket was closed,
   `pth_cond_await` returned `TRUE` with `errno == EBADF` and event
   status `PTH_STATUS_FAILED`. In `pth_sync.c`, the function ignores
   the failure returned by `pth_wait`. Preserve the registration error
   through wait-queue cleanup and mutex reacquisition. Audit
   `pth_mutex_acquire` and `pth_rwlock_acquire` too. Their extra-event
   paths can replace the original error with `EINTR`.

### Risks identified by inspection

The following concerns need targeted tests. The review did not reproduce
a lifetime failure or loss of Winsock error state.

- **Queued wakeups.** In `pth_sched.c`, `pth_gsched_drain` writes through
  the raw event pointer in a wake message. Resetting a static event on
  reuse assumes the event is still alive. Audit whether a timeout,
  cancellation or thread exit can free or reuse the event or its thread
  control block before delivery. This code is shared with Unix.
- **Backend failures.** In `pth_wepoll.c`, failed interest refresh,
  permanent notification errors, notification EOF and failed
  `epoll_wait` can terminate the process via `abort()`. Distinguish
  recoverable failures and resource exhaustion from broken internal
  invariants. Provide diagnostics for fatal failures.
- **Error state across yields.** The fiber switch saves `errno` and
  `GetLastError()`. Give several fibers distinct Winsock errors and
  check `WSAGetLastError()` and `errno` after repeated switches.

### Outstanding verification

All four items below were closed in Phases 9 to 11; see section 7. The
`Sleep(1)` backoff mentioned in the third no longer exists.

- **Socket scale and reuse.** Extend the 160-socket readiness test and
  120-receiver workloads to thousands of idle sockets, deliberately sparse
  handles and sustained close/reopen cycles. Combine cancellation, timeout
  and managed close. The existing reuse test counts equal numeric handles
  but can pass with zero matches. Add deterministic coverage for a ready
  fiber resuming after its socket value has been recycled.
- **Endurance.** In one 32-cycle lifecycle run, handles stayed at 53 and
  private commit increased by 20 KiB. Add an opt-in run lasting several
  minutes to track trends during repeated fiber creation and destruction,
  socket registration and removal, worker expansion and shutdown.
- **Contention and latency.** Measure Windows timer granularity and the
  effect of `Sleep(1)` backoff. Extend `test_mutexcontend` to measure
  throughput, CPU use and tail acquisition latency under oversubscription.
  Investigate the 186 µs median remote message delivery time reported
  above by separating loopback TCP, wepoll and scheduling costs before
  changing the wakeup strategy.
- **Compatibility and CI.** Verify a recent Visual Studio 2022 toolchain
  with C11 threads, Windows 11, the hosted Debug/Release matrix in both
  scheduler modes and consumption of each ZIP on a fresh Windows runner.

The exclusions in section 1 remain intentional. Keep managed sockets
bound to one scheduler. IOCP, ARM64 and 32-bit Windows remain outside
the first release.

### Proposed follow-up phases

| Phase | Scope | Priority |
| --- | --- | --- |
| 7 | Correct disabled cancellation and registration error handling, with regression tests | Done |
| 8 | Audit cross-scheduler wakeup lifetimes and cancellation races | Done |
| 9 | Test socket scaling, resource exhaustion and endurance | Done |
| 10 | Measure contention, timer granularity and wake latency | Done |
| 11 | Verify compatibility, hosted CI and release documentation | Done |

## 7. Follow-up status

### Phase 7

Commit `b00a36a` resolved both reproduced correctness issues. A disabled
cancellation request stays pending without ending waits. A failed event
registration is reported by `pth_cond_await`, `pth_mutex_acquire` and
`pth_rwlock_acquire` after their queues and locks are restored.

### Phase 8: wakeup lifetimes

The audit of queued wakeups confirmed the risk and found a second fault
with the same cause. Both are in shared code and affect Unix too.

A releaser or notifier takes a waiter off the primitive's queue, then
posts a wake message. The waiter can leave first, through its extra
event, cancellation or a failed registration.

1. **Use after free.** The message carried the waiter's event pointer.
   If the waiter exited before delivery, `pth_gsched_drain` wrote to its
   freed static event. The sender also read the waiter's control block
   after dropping the lock. AddressSanitizer reports the write on Linux
   for commit `b00a36a`, in a single-scheduler run.
2. **Lost wakeup.** The departing waiter discarded the wakeup. With the
   default barging mutex and with read-write locks, the lock was then
   free while later waiters stayed parked. A cancelled condition waiter
   likewise swallowed a notification.

The wake message now names only the thread. The home scheduler owns the
event pointer and clears it when the wait ends. `pth_waitq_settle` ends
every wait under the primitive's lock. It reports whether a waker had
dequeued the thread, and counts the message as stale if it has not yet
arrived. The drain discards that many messages for the thread before
marking an event. A freed control block with stale messages outstanding
is kept until the last one is drained. The counters belong to the home
scheduler's OS thread and need no atomic operations.

A dequeued waiter now uses its wakeup or passes it on.

- `pth_mutex_acquire` and `pth_rwlock_acquire` contend for the lock
  instead of returning `EINTR`. They can therefore succeed although the
  extra event also occurred. `pth.pod` documents this.
- A cancelled or failed mutex or read-write lock waiter wakes the next
  waiter if the lock is free.
- A cancelled or failed condition waiter notifies one other waiter.
  Its cleanup handler now leaves the condition queue before it parks
  on the mutex. The old order linked one thread into two queues.

`test_sync` reproduces the lost wakeup for all three primitives on one
scheduler, on every platform. `test_windows_wakerace` uses an event
callback in the waiter's scheduler to time a remote release between the
inbox drain and the waiter's dispatch. It covers the timeout path for
mutexes and read-write locks, with joinable and detached waiters. Both
tests fail on commit `b00a36a`.

Verified after the change: Windows 20/20 M:N tests in Debug and Release
and 8/8 single-scheduler tests. WSL 21/21 epoll, 21/21 poll and 7/7
single-scheduler tests, 20/20 under AddressSanitizer, and
`test_syncstress`, `test_sync`, `test_cancelblock_mp` and `test_join_mp`
under ThreadSanitizer.

Remaining limits:

- A wake message was allocated with `malloc`, so a failed allocation
  lost the wakeup. Phase 9 removed the allocation.
- Asynchronous cancellation runs the condition cleanup handler in the
  scheduler's context. If the mutex is contended there, the handler
  tries to park. This predates the port and is not addressed here.
- A worker that has run dry does not drain messages posted after its
  exit. Messages and control blocks held for them are not reclaimed.

### Phase 9: resource exhaustion, socket scale and endurance

**Wakeups without allocation.** `pth_gsched_wake` no longer allocates
and cannot fail. Each call adds a token to an atomic counter in the
woken thread's control block. The first token links the control block
itself into a second lock-free stack on its home scheduler. The drain
takes all tokens of a thread at once and applies the stale count from
Phase 8. Other inbox messages still allocate. Their senders report
`EAGAIN`, except that a failed reap request leaks one dead control
block. This is shared code and also removes one `malloc` and `free`
from every wakeup on Unix.

**Backend failures.** `pth_wepoll.c` and `pth_win32.c` no longer call
a bare `abort()` outside test gates.

| Failure | Behavior |
| --- | --- |
| Registration cannot be added | The wait fails with the poller's error, as before |
| Interest mask cannot be changed or removed | Pending waiters on that socket fail with `EBADF` and the socket is no longer watched. This also covers a native close of a registered socket, which remains unsupported |
| `pth_socket_close` cannot deregister | The registration is dropped by force and the socket is closed |
| `epoll_wait` reports `ENOMEM` | Back off with `Sleep(1)`, which lasts one timer tick, and let the event manager retry |
| Notification send reports `WSAENOBUFS` | The byte is dropped. The target's one-second watchdog rechecks its inbox |
| Notification socket closed or failed, other `epoll_wait` errors, fiber conversion and worker join failures | Broken invariant. `pth_win_fatal` prints the cause, `errno` and the Windows error, then aborts |

The instrumented test library gained the injection points `FAIL_CTL`,
`FAIL_NOTIFY` and `FAIL_WAIT`. `test_windows_wepoll` uses them to check
each recoverable row.

**Socket scale and reuse.** `test_windows_wepoll` gained three tests.

- `test_sparse` creates 8,192 sockets and closes every other one, so
  4,096 registered sockets have gaps between their handle values. All
  wait in one ring. Eight scattered sockets receive a datagram and
  exactly those report readiness.
- `test_churn` runs 2,000 open and close cycles on every scheduler at
  once. Each blocked receive ends by data, timeout, cancellation or
  managed close in turn. The slot table must stop growing after the
  first cycles.
- `test_recycle` replaces the earlier reliance on the OS reusing a
  handle value. A low-priority fiber is made ready by a datagram. Before
  it runs, a test hook gives the socket value a new identity. The fiber
  must fail with `WSAENOTSOCK` and leave the datagram unread. Removing
  the identity comparison from `wait_socket` makes this test fail.

**Endurance.** `test_windows_endurance [seconds]` is built with the
tests and runs only on request. Each cycle initializes Pth, starts two
to four schedulers, runs 64 fibers, 32 sockets ended in the four ways
above and 16 threads contending on a mutex and condition variable with
50 to 200 microsecond timeouts, then shuts everything down. It fails if
the handle count exceeds its warmup value by more than 8 or if private
bytes grow by more than 512 KiB over the second half of the run.

```powershell
cmake -S . -B build-win -DPTH_ENDURANCE_SECONDS=300
cmake --build build-win --config Release
ctest --test-dir build-win -C Release -R endurance --output-on-failure
```

A 180-second Release run on the machine described above completed
2,283 cycles and 720,115 lock turns. Handles stayed at 56. Private
bytes were 2,293,760 after warmup, 2,191,360 at half time and 2,285,568
at the end, with samples between 2.0 and 2.4 MiB and no trend.

Verified after the change: Windows 20/20 M:N and 8/8 single-scheduler
tests in Debug and Release. WSL 20/20 epoll, 20/20 poll and 7/7
single-scheduler tests, 20/20 under AddressSanitizer, and six
synchronization tests three times each under ThreadSanitizer.

Not covered: real memory exhaustion inside wepoll or Winsock, as
opposed to injected failures, and sockets beyond a few thousand.

### Phase 10: contention, timer granularity and wake latency

All figures are from the machine described under "Windows performance
sample": 16 logical processors, Windows 10 build 19045, MSVC Release.
`bench_windows` gained the timer and wake measurements.
`test_mutexcontend` and `test_syncbench` now build on Windows (with
`-DPTH_BUILD_BENCHMARKS=ON` and `PTH_MP`) and report CPU time and the
distribution of time spent in `pth_mutex_acquire`.

```powershell
build-win/Release/test_mutexcontend.exe 32 64 20000
```

The arguments are schedulers, workers and iterations per worker. Ask
for more schedulers than processors to oversubscribe.

#### Timer granularity

The system timer interval is 15.625 ms by default and 0.5 ms at best.
A process gets a finer interval only if it asks for one.

| Request | Actual mean (ms) | Min | Max |
|---|---:|---:|---:|
| `Sleep(1)` | 15.9 | 15.5 | 24.7 |
| `pth_nap` 0.1 ms | 16.1 | 15.5 | 25.7 |
| `pth_nap` 1 ms | 16.1 | 15.6 | 28.2 |
| `pth_nap` 5 ms | 16.0 | 15.6 | 26.7 |
| `pth_nap` 20 ms | 31.1 | 20.1 | 42.9 |

Every timed wait ends on a timer tick, so short timeouts last up to
15.6 ms. A run made while another program held the system interval at
1 ms measured a mean of 10 to 16 ms with minimums near the request.
Pth does not call `timeBeginPeriod`. It is a process-wide setting with
a power cost and belongs to the application. An application that needs
millisecond timers calls `timeBeginPeriod(1)` itself.

This made `Sleep(1)` unusable as lock backoff: a waiter that reached it
stopped for a whole tick while the lock was held for nanoseconds.

#### Lock contention

Two workers per scheduler take one shared mutex 20,000 times each.
Medians of five runs. Times are microseconds spent in one acquire.

| Schedulers | Build | Acquires/s | Cores used | p50 | p99 | p99.9 | p99.99 | Max |
|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 4 | Phase 9 | 4,849,411 | 3.2 | 0.1 | 23 | 63 | 226 | 624 |
| 4 | Parking, no idle spin | 2,641,812 | 3.4 | 0.1 | 48 | 129 | 203 | 357 |
| 4 | Phase 10 | 1,884,299 | 3.9 | 0.4 | 28 | 44 | 70 | 159 |
| 16 | Phase 9 | 842,773 | 7.9 | 0.3 | 267 | 530 | 24,397 | 83,615 |
| 16 | Parking, no idle spin | 1,165,693 | 9.5 | 0.1 | 252 | 429 | 609 | 1,131 |
| 16 | Phase 10 | 972,198 | 15.8 | 0.2 | 290 | 470 | 646 | 1,099 |
| 32 | Phase 9 | 521,558 | 7.3 | 1.1 | 725 | 14,922 | 46,678 | 140,694 |
| 32 | Parking, no idle spin | 704,622 | 9.7 | 0.5 | 684 | 1,109 | 1,556 | 2,639 |
| 32 | Phase 10 | 637,569 | 13.8 | 0.2 | 860 | 1,449 | 2,036 | 4,013 |

The worst single acquire over the five runs fell from 34 ms, 133 ms and
165 ms to 0.2 ms, 4 ms and 11 ms.

`pth_spin_lock` on Windows is now a three-state lock (free, held, held
with waiters). A waiter spins 256 times, then parks with
`WaitOnAddress`. Release wakes one waiter with `WakeByAddressSingle`
only when the waiters state was set. The uncontended path is still one
interlocked operation each way. The library now links
`synchronization.lib`, which the exported CMake target carries.

Throughput at four schedulers fell, and fell further with the idle spin
described below. The likely cause is that waiters now wake sooner, so
more acquires find the mutex held and wait for a handoff: the median
acquire rose from 0.1 to 0.4 µs while every tail percentile improved.
The Phase 9 figure was high because the other schedulers were asleep.
This explanation fits the numbers but was not isolated further.

#### Remote wake latency

`bench_windows` wakes an idle OS thread 500 times by three mechanisms
outside Pth, then measures two Pth wakeups of an idle scheduler.

| Wake of an idle thread (µs) | p50 | p95 | p99 | Sender's call |
|---|---:|---:|---:|---:|
| Win32 event | 26.7 | 35.8 | 72.7 | 11.9 |
| Loopback TCP byte, blocking `recv` | 82.5 | 97.4 | 134.9 | 104.1 |
| Loopback TCP byte, wepoll then `recv` | 86.7 | 141.3 | 160.0 | 99.6 |
| Pth mutex release to a remote waiter | 151.0 | 166.8 | 201.9 | |
| Pth message to a remote receiver | 208.9 | 269.8 | 304.6 | |

Of the 151 µs for a directed Pth wakeup, about 27 µs is the cost of
waking any idle thread, about 55 µs is loopback TCP, about 5 µs is
wepoll and the remaining 65 µs is Pth: draining, rescanning the wait
queue and switching fibers on both sides. wepoll is not the problem.
Loopback TCP is, and it also charges the sender: `send` to a blocked
reader takes about 100 µs to return, against 12 µs for `SetEvent`.

The message figure is higher because `pth_msgport_put` notified every
other scheduler in turn at the time (changed since, see "Message port
notification" below) and the benchmark's receiver is on the last
one. Two sends to idle schedulers come first.

#### Changes to the wakeup path

Two changes followed from the measurements. Neither replaces the
loopback pair.

1. **Coalescing.** A scheduler sets `g->sleeping` before it blocks,
   then rechecks its wake stack, inbox, stop flag and wait queue once
   more. `pth_wepoll_notify` sends a byte only if it can clear that
   flag. A scheduler that is running is never sent one, and a sleeping
   scheduler is sent one per sleep.
2. **Idle spin.** Before setting the flag a scheduler watches its wake
   stack and inbox for up to 50 µs (`PTH_IDLE_SPIN_US`, never longer
   than its next timer), calling `SwitchToThread` each time round so a
   ready thread on the same processor runs instead.

| Condition-variable handoffs/s (`test_syncbench`) | Same scheduler | Across schedulers |
|---|---:|---:|
| Phase 9 | 1,464,221 | 71,564 |
| Coalescing only | | 71,887 |
| Phase 10 | 1,556,107 | 1,412,444 |

A wake that arrives while the target is still spinning costs no system
call on either side. A wake of a scheduler that is really asleep costs
what it did before, so the latency table above did not move.

The idle spin has a price. An idle scheduler spends up to 50 µs on a
processor each time it runs out of work, which shows as the higher
"cores used" and lower throughput in the contention table. Idle CPU
over three seconds is still 0. Compile with `PTH_IDLE_SPIN_US=0` to
turn it off and keep coalescing.

`test_windows_wepoll` gained a case that hands a token between two
schedulers 8,000 times with the delay before each notification swept
from 0 to 120 µs, and fails if the one-second watchdog had to recover
any wakeup. With the recheck after setting the flag removed, it failed
in both of two runs.

#### Not done

- The cold wake still costs 150 µs. Posting a completion packet to the
  wepoll port in place of the TCP byte should save about 55 µs for the
  receiver and 90 µs for the sender. wepoll treats every packet as a
  socket result, so this needs a change to the vendored source.
- `pth_msgport_put` notified every scheduler. This was done afterwards;
  see "Message port notification" below.
- Timer granularity is unchanged, as explained above.

Verified after the change: Windows 20/20 M:N and 8/8 single-scheduler
tests in Debug and Release. Ten wakeup and
synchronization tests five times each in Release. WSL 20/20 epoll
tests; only the two benchmarks changed there, so the sanitizers were
not rerun.

### Phase 11: compatibility, hosted CI and release documentation

**Hosted CI before this phase.** The run for the Phase 9 commit
(`dc2b6c1`) passed all eight Windows jobs on `windows-latest`: both
scheduler modes in Debug and Release, and the example built against
each of the four ZIPs on a fresh runner. Linux and FreeBSD passed. The
same eight Windows jobs passed for the Phase 10 commit (`b66e6a3`). The
Phase 9 run as a whole was reported failed because GitHub never
assigned runners to the three macOS jobs. That is a hosting capacity problem,
unrelated to the code.

`windows-latest` now carries Visual Studio 2026, so those runs did not
exercise Visual Studio 2022, and no machine used for development has
it installed.

**CI matrix.** The Windows job now runs on `windows-2022` and
`windows-latest`, giving eight build jobs: two images, two scheduler
modes, two configurations. Each job prints the Windows version, the
Visual Studio version and the CMake version, so the log records what
was tested. `windows-2022` supplies Visual Studio 2022 17.14 and CMake
3.31, the oldest toolchain the port claims. All eight ZIPs are then
consumed on fresh `windows-latest` runners. A static library built by
an older MSVC may be linked by a newer one, so this also checks that a
Visual Studio 2022 package works from Visual Studio 2026. The reverse
is unsupported by Microsoft and is not tested.

**Configure-time checks.** A build with a compiler that lacks
`<threads.h>` now fails with a message naming Visual Studio 2022 17.8
and `-DPTH_MP=OFF`. Configuration also checks that `WaitOnAddress`
links, which Phase 10 made a requirement.

**Documentation.** The requirements table at the top of this file is
new. `README`, `INSTALL` and `pth.pod` state the supported Windows
versions and toolchains, and `pth.pod` documents the timer granularity
found in Phase 10. `pth.3` is generated from `pth.pod` with `pod2man`;
it was not regenerated in this phase and has been since.

**Verified locally** with Visual Studio 2026 and CMake 4.4, using the
commands from the CI job: for each scheduler mode and each of Debug
and Release, configure with benchmarks, build, run CTest (20/20 with
`PTH_MP=ON`, 8/8 with `OFF`), create the ZIP, extract it, and build and
run the example against the extracted package.

**Hosted CI.** All sixteen Windows jobs passed on the first pushed run,
including the eight on `windows-2022`.

**Not verified.** Windows 11 client editions and
Windows versions older than build 19045 were not tested on real
installations.

### Message port notification

Shared with Unix. `MULTISCHED-DESIGN.md` section 14 has the protocol.

A port now records which schedulers found it empty while a thread of
theirs was waiting on it. `pth_msgport_put` notifies those schedulers
only, where it used to notify every other scheduler. On Windows a
notification also ends the target's idle spin early, because the spin
watches the wake stack and inbox and cannot see a message port.

Four schedulers, Windows Release, same machine as above. Each figure is
the median of five runs after the change and of three to five before.
Latency is over 500 messages to an idle scheduler. Round trips are a
request and reply between two schedulers through two ports, with the
other two schedulers idle.

| | Before | After |
|---|---:|---:|
| Message to an idle scheduler, p50 (µs) | 239 | 153 |
| Same, p95 / p99 (µs) | 269 / 314 | 171 / 183 |
| Request and reply round trips/s | 20,064 | 287,482 |
| Cores used during round trips | 3.4 | 1.6 |

Message latency now matches a mutex handoff, as expected once the two
extra sends are gone. Most of the round-trip gain comes from ending the
idle spin: before, a message that arrived during the spin waited for
the spin to run out.

`test_msgport_mp` gained two cases: receivers on two schedulers sharing
one port, and 4,000 request and reply round trips with a 10 second
limit. With the recording of waiting schedulers removed, the second
took 49 seconds on Windows, where the watchdog recovers each missed
notification, and so failed.

## References

- [Microsoft: Fibers](https://learn.microsoft.com/en-us/windows/win32/procthread/fibers)
- [Microsoft: CreateFiberEx](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createfiberex)
- [Microsoft: C11 threads in Visual Studio](https://devblogs.microsoft.com/cppblog/c11-threads-in-visual-studio-2022-version-17-8-preview-2/)
- [wepoll API and limitations](https://github.com/piscisaureus/wepoll)
