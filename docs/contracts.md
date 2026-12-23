# Contracts and invariants

This page is the long-form design contract for `rsm::RecursiveSharedMutex`,
moved out of the comment block at the top of
[`include/recursive_shared_mutex/recursive_shared_mutex.hpp`](../include/recursive_shared_mutex/recursive_shared_mutex.hpp)
so the header stays readable. The header keeps a summary of the load-bearing
rules and points here for the reasoning and measurements. Measured behaviour per
toolchain is in [platform-notes.md](platform-notes.md), migration rules in
[migration.md](migration.md), and the validation contract in
[validation.md](validation.md).

## State model

Exclusive recursion is counted on the instance: `std::atomic<std::thread::id> owner_`
plus the owner-only counters `exclusive_count_` and `under_exclusive_`.

Shared recursion is counted in a per-thread table of POD slots keyed by the mutex
address. The table is a constant-initialized `thread_local`: no heap allocation, no
`thread_local` destructor.

Invariant: active slots are dense in `[0, used)` and every active slot has `depth > 0`.
Unlocking to zero recycles the slot via swap-with-last compaction; the destructor path
does the same. Free capacity is `slots[used]`. A reused mutex address starts from a
free slot, so it can never fake re-entrancy.

The recursion state lives in each instance plus the per-thread slot table. The
underlying `std::shared_mutex` is **never re-entered by the same thread** - that is
the invariant the whole design rests on, and `[thread.sharedmutex]` is why it was
built this way. Do not "simplify" it away.

`lock()` and `try_lock()` read the slot table too, not just readers: the table is
touched by every thread that ever locks.

## Compile-time knobs

All optional; the defaults are what the benchmarks and the documented semantics
assume.

- `RSM_VERSION`, `RSM_VERSION_MAJOR`, `RSM_VERSION_MINOR`, `RSM_VERSION_PATCH` - the
  header's version, for consumers that pull it via FetchContent and can only see the
  file. Kept in sync with `project(VERSION)` in `CMakeLists.txt`.
- `RSM_SHARED_SLOT_COUNT` (default 256) - per-thread cap on distinct mutexes tracked
  for shared recursion. One slot is 16 bytes of thread-local storage, so the default
  costs 4 KB per thread that ever locks. Lower it (64 -> 1 KB) on thread-heavy or
  embedded targets; raise it if one thread really holds more than 256 distinct shared
  locks at once.

  IMPORTANT: this value is part of the class definition - it sizes the slot table.
  Every translation unit in the program must use the same value. Setting it
  per-target or per-file is an ODR violation (IFNDR), not a supported layout: the
  linker may merge one definition and silently give the other TUs a table of the
  wrong size.

  COST: the shared path looks the mutex up in that table linearly, so
  `lock_shared()`/`unlock_shared()` get slower as a thread holds more distinct shared
  locks. Measured (MSVC 19.51, x64, uncontended, per lock+unlock):

  | held | 1 | 8 | 32 | 64 | 128 | 250 |
  |---|---:|---:|---:|---:|---:|---:|
  | shared | 6.9 | 9.8 | 23.8 | 42.6 | 80.9 | 152.9 ns |

  The exclusive path is constant (4.6 ns, [platform-notes.md](platform-notes.md) §1) -
  it never scans unless a try_lock was refused. Holding a handful of shared locks
  costs nothing worth measuring; holding a hundred is a design smell (shard the
  locks, or take one at a time) and this table is the reason.

  CONSIDERED AND REJECTED, measured (MinGW-GCC 13.2 / MSVC 19.5x, 32-thread host;
  A/A build-to-build noise 0.03 / 0.11 ns per lock+unlock pair):

  - collapsing the two `slotTable()` reads in `findActiveSlot()` into one: 35.07 vs
    35.35 ns - inside the noise, so the refactor buys nothing.
  - dropping the `used == 0` fast path in `lock()` so `try_lock()` always runs first:
    equal uncontended (23.4 ns), 1.2-1.8x worse with four contending writers
    (28/54/35 -> 50/62/51 ns/op), because the contention path gains a `try_lock` that
    is guaranteed to fail.

- `RSM_NO_DEBUG_ASSERT` - disables the debug-only checks (destruction while locked,
  and the `sharedDepthValue() == 0` assertion after the `try_lock()` fast path).
- `RSM_BACKEND_SRWLOCK` / `RSM_BACKEND_STD` - backend selection; see below.
- `RSM_NO_THREAD_MIGRATION_NOTICE` - silences the C++20 coroutine-mode notice.
- `RSM_ENABLE_TEST_HOOKS` - test-only one-shot failure injection for the shared slow
  path (`fail_next_shared_acquire`). Fires after the slot lookup but BEFORE the
  underlying lock is taken, so a thrown error can never strand a shared slot. Tests
  must use this instead of replacing the global allocator.

## Pointer stability

`findActiveSlot()` returns a pointer into the calling thread's TLS table. The pointer
is only used in the calling thread before any blocking call; the `SharedSlotTable&`
obtained from `slotTable()` is held across the blocking `mtx_.lock_shared()` call.
This is safe only because a blocked call suspends the whole thread: nothing can mutate
this table while it is blocked, and no other thread can ever touch it. Any change
allowing table mutation between `findActiveSlot()` and the last use of its pointer
(callbacks, coroutines resuming on this thread, moving state out of TLS) breaks this
silently - it must not be stored in a member or handed to another thread (R12).

## Cross-module TLS domain

The slot table lives in every module that includes this header. A mutex whose
`lock_shared`/`unlock_shared` sequence crosses a DLL/EXE boundary must stay within
one module's TLS domain; if that cannot be guaranteed, host the TLS state in a
single exported module.

Violating this is NOT merely a stranded slot: the second module's `lock_shared()`
finds no slot and calls the backend's `lock_shared()` again on a thread that already
owns it in shared mode, which is undefined behaviour per `[thread.sharedmutex]`. On
SRWLOCK and on reader-preferring glibc/musl rwlocks it silently "works" (that is why
it is dangerous); with a writer waiting it can deadlock the calling thread.
[`examples/cross_module_hazard/`](../examples/cross_module_hazard/) reproduces this
with a real DLL/.so.

## Backend requirement

Every `lock()`/`try_lock()`/`lock_shared()`/`try_lock_shared()` this class issues
assumes the backend keeps two promises:

1. `try_lock()` grants exclusive ownership to at most one thread, and a reader is
   never inside while a writer is.
2. `try_lock()` is refused while the calling thread already holds the same mutex
   shared. `lock()` reads that refusal as "this might be an upgrade attempt"; a
   backend that granted it anyway would let one thread hold the mutex both ways.

SRWLOCK and the pthread rwlocks refuse; a custom backend must too.
[`tests/backend_contract.cpp`](../tests/backend_contract.cpp) checks both promises on
the current toolchain; run it before trusting a new compiler or standard library.

MinGW-w64 GCC 13.2 (libstdc++ over winpthreads) violates both: two threads can both
"acquire" the write lock under a try_lock storm, and a reader can be inside while a
writer is. This class then throws spurious `system_error` from `unlock()` (or
corrupts the accounting) through no fault of its own. `RSM_BACKEND_SRWLOCK` is the
answer and is selected automatically on MinGW. `platform-notes.md` §3 has the measured
defect.

## Backend selection and the MinGW default

`RSM_BACKEND_SRWLOCK` replaces `std::shared_mutex` with the 8-byte Win32 SRWLOCK
wrapper `rsm::detail::SrwLockBackend`, exposed as
`RecursiveSharedMutex::backend_type`. It requires Windows Vista or later and has no
effect on other platforms.

- On MSVC this is a no-op in practice (`std::shared_mutex` there already is SRWLOCK),
  so it only matters for code that wants the guarantee explicit.
- On MinGW-w64 it is the default: libstdc++'s `std::shared_mutex` there is built on
  winpthreads, whose rwlock lets two threads hold the exclusive lock at the same time
  and is ~11x slower than a native SRWLOCK. A default that is unsound is not a
  default worth keeping. Define `RSM_BACKEND_STD` to keep `std::shared_mutex` anyway
  (e.g. to reproduce the defect, or when linking against a toolchain whose
  `std::shared_mutex` is sound). `RSM_BACKEND_AUTO_SELECTED` reports that the choice
  was automatic.

SRWLOCK is non-recursive in exclusive mode, which is fine here: the class intercepts
every recursion before touching the backend, so it never re-enters it. MinGW pulls in
`<windows.h>` through this backend; `platform-notes.md` §6 has the measured cost.

## Thread-binding constraint (R1)

This component is bound to OS native threads; all shared-recursion accounting lives
in per-thread TLS.

FORBIDDEN wherever a task may resume on a different physical thread: thread-migrating
coroutines, work-stealing pools (TBB etc.), user-mode fibers with migration.

SAFE: stackful coroutines/fibers that always resume on the acquiring thread; C++20
coroutines when the executor guarantees same-thread resume.

Violation consequence: `unlock_shared()` from a foreign thread throws
`operation_not_permitted` and strands the slot (writer starvation); an exception
escaping a destructor terminates the process - it is NOT heap corruption (do not
conflate with the emutls defect noted below).

The header emits an informational `#pragma message` when coroutine language mode is
enabled (`__cpp_impl_coroutine >= 201902L`). Enabling coroutine mode is not misuse by
itself; same-thread resume is legitimate. Opt out with
`RSM_NO_THREAD_MIGRATION_NOTICE`.

## TLS and the MinGW emutls defect

Do NOT add any design that frees heap memory inside a `thread_local` destructor. On
MinGW-w64 GCC 13.2 (UCRT/posix, emutls) that corrupts the heap on the
`LdrShutdownThread` path (verified with gdb: SIGSEGV inside `RtlFreeHeap` during
thread-exit TLS destructors). This is why the slot table is constant-initialized POD
with no destructor and no heap allocation.

## Escape valve (rejected)

A `release_shared_unchecked()` that skips TLS accounting is intentionally NOT
provided. It would leave the owner's slot at `{key, depth=1}`; any later RAII
unwinding on the owner would then release the underlying lock a second time - unowned
release = UB / heap corruption. It may only ever be used when the owner is guaranteed
to never touch the mutex again. Recovery for stranded slots is "homed unlock" - see
[migration.md](migration.md).

## Exceptions

Exceptions are required: misuse (wrong-thread unlock, shared->exclusive upgrade) and
slot-table exhaustion are reported with `std::system_error`. With exceptions disabled
the header stops at a single `#error`. `cl.exe`, `g++` and `clang++` enable exceptions
by default; **`clang-cl` does not**, so pass `/EHsc`. The CMake target adds `/EHsc`
for MSVC-simulating compilers.

## Where the contract is checked

- [`tests/test_recursive_shared_mutex.cpp`](../tests/test_recursive_shared_mutex.cpp) -
  fixed suite (reentrancy, errors, try paths, slot cap, failure injection).
- [`tests/backend_contract.cpp`](../tests/backend_contract.cpp) - the two backend
  promises on the current toolchain.
- [`tests/mutual_exclusion.cpp`](../tests/mutual_exclusion.cpp) - library-level mutual
  exclusion.
- [`tests/model_check.cpp`](../tests/model_check.cpp) - the documented contract
  against a shadow model over random sequences.
- [`tests/test_instrumented_write_lock.cpp`](../tests/test_instrumented_write_lock.cpp) -
  the optional write-path metrics guard.
- `AGENTS.md` R9, R10 and R12 - the review rules that keep these invariants
  intact.
