# Native Windows port of GNU Pth

**Status:** Phase 6 packages native M:N scheduling and cooperative TCP
and UDP I/O through vendored wepoll. A blocking native call stalls every
green thread on its scheduler.

### Building and testing on Windows

Use Visual Studio 2026 x64, CMake 4.2 or newer for its generator, and
Python 3.8 or newer for private header generation. No Git Bash is needed.
From the project root in PowerShell run

```powershell
cmake -S . -B build-win -G "Visual Studio 18 2026" -A x64 -DPTH_MP=ON
cmake --build build-win --config Debug
ctest --test-dir build-win -C Debug --output-on-failure
```

Repeat the build and test commands with Release for the optimized build.
New builds default to `PTH_MP=ON`. Set it explicitly when reusing a Phase 2
build directory. Use `-DPTH_MP=OFF` for a single-scheduler build. Unix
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

CI builds both modes in Debug and Release, repeats the socket, lifecycle
and applicable worker tests three times, then builds the example against
each extracted ZIP on a separate Windows runner. Only the test library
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
  before publishing it. Producers send after posting. Consumers drain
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
emulation, caller-provided stacks, and readiness for regular files, console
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
- Adapt test_netio_mp and test_epoll_scale to loopback sockets. Include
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

## References

- [Microsoft: Fibers](https://learn.microsoft.com/en-us/windows/win32/procthread/fibers)
- [Microsoft: CreateFiberEx](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createfiberex)
- [Microsoft: C11 threads in Visual Studio](https://devblogs.microsoft.com/cppblog/c11-threads-in-visual-studio-2022-version-17-8-preview-2/)
- [wepoll API and limitations](https://github.com/piscisaureus/wepoll)
