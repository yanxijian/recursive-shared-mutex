#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <shared_mutex>
#include <system_error>
#include <thread>

// C++17 header-only recursive shared_mutex.
//
// The long-form contract - state model, compile-time knobs, measurements, the
// rejected designs and why - lives in docs/contracts.md. The summary below is
// what a reader or editor of this file must not miss:
//
//   STATE. Exclusive recursion is counted on the instance (owner_,
//     exclusive_count_, under_exclusive_); shared recursion is counted in a
//     per-thread table of POD slots keyed by the mutex address. Active slots
//     stay dense in [0, used) with depth > 0 and are recycled on unlock to
//     zero. The table is constant-initialized thread_local: no heap, no
//     thread_local destructor.
//   NEVER RE-ENTER THE BACKEND (R10). Every recursion is intercepted before
//     the backend is touched; the same thread using the underlying lock twice
//     is undefined behaviour per [thread.sharedmutex].
//   TLS TABLE. Only its own thread mutates the table, and a blocked
//     mtx_.lock_shared() suspends that thread, so the slotTable() reference
//     held across the call is safe. Anything that could mutate the table in
//     between (callbacks, coroutines resuming on this thread, state moved out
//     of TLS) breaks that silently - see docs/contracts.md, Pointer stability.
//   NO HEAP IN TLS DESTRUCTORS. Freeing heap memory from a thread_local
//     destructor corrupts the heap on thread exit under MinGW-w64 GCC 13.2
//     (emutls). Keep the slot table POD.
//   BACKEND. The backend must keep mutual exclusion and must refuse try_lock()
//     while the calling thread already holds the mutex shared; lock() reads
//     that refusal as an upgrade attempt. tests/backend_contract.cpp checks
//     both. MinGW over winpthreads honours neither, so MinGW defaults to the
//     native SRWLOCK backend (RSM_BACKEND_STD opts out).
//   EXCEPTIONS are required: misuse and slot-table exhaustion throw
//     std::system_error (a mismatched unlock reached from an RAII destructor
//     therefore terminates). clang-cl needs /EHsc.
//   THREAD-BINDING CONSTRAINT (R1). All shared-recursion accounting is bound
//     to OS native threads: a task that resumes on another physical thread
//     strands its slot and starves writers. docs/contracts.md lists what is
//     forbidden and what is safe.
//   CROSS-MODULE. Each module has its own TLS slot table. A mutex's
//     lock_shared/unlock_shared sequence must stay inside one module's TLS
//     domain; crossing a DLL/EXE boundary is undefined behaviour, not just a
//     stranded slot. examples/cross_module_hazard/ reproduces it.
//   ESCAPE VALVE: intentionally not provided (it would allow a double release
//     of the backend lock; see docs/contracts.md and docs/migration.md).
//   KNOBS: RSM_SHARED_SLOT_COUNT (default 256; program-wide - ODR), RSM_VERSION*,
//     RSM_NO_DEBUG_ASSERT, RSM_BACKEND_SRWLOCK, RSM_BACKEND_STD,
//     RSM_NO_THREAD_MIGRATION_NOTICE. Full table in docs/contracts.md.
#define RSM_VERSION_MAJOR 0
#define RSM_VERSION_MINOR 4
#define RSM_VERSION_PATCH 1
#define RSM_VERSION (RSM_VERSION_MAJOR * 10000 + RSM_VERSION_MINOR * 100 + RSM_VERSION_PATCH)

#ifndef RSM_SHARED_SLOT_COUNT
#define RSM_SHARED_SLOT_COUNT 256
#endif

// Compile-time notice (R1): informational only - enabling coroutine language
//   mode is not misuse by itself; same-thread resume is legitimate. Opt out
//   with RSM_NO_THREAD_MIGRATION_NOTICE.
#if defined(__cpp_impl_coroutine) && __cpp_impl_coroutine >= 201902L && !defined(RSM_NO_THREAD_MIGRATION_NOTICE)
#pragma message("RecursiveSharedMutex is bound to OS threads: a task that "                                                                \
                "resumes on a different physical thread will strand its "                                                                  \
                "shared slot and starve writers. Same-thread resume is "                                                                   \
                "safe. See the THREAD-BINDING CONSTRAINT above.")
#endif

// EXCEPTIONS REQUIRED: misuse and slot-table exhaustion are reported with
//   std::system_error, so this header cannot compile with exceptions disabled.
//   clang-cl disables them by default and some MSVC project templates do too;
//   fail with one clear message instead of "cannot use 'throw' with exceptions
//   disabled" at every call site. Pass /EHsc (MSVC, clang-cl) or -fexceptions.
#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#error "rsm::RecursiveSharedMutex requires C++ exceptions: pass /EHsc (MSVC, clang-cl) or -fexceptions"
#endif

// BACKEND DEFAULT ON MinGW: libstdc++'s std::shared_mutex over winpthreads is
//   neither mutually exclusive nor fast (~11x slower than a native SRWLOCK).
//   MinGW therefore selects the native SRWLOCK backend automatically. Define
//   RSM_BACKEND_STD to keep std::shared_mutex anyway. See docs/contracts.md
//   and docs/platform-notes.md section 3.
#if defined(__MINGW32__) && !defined(RSM_BACKEND_SRWLOCK) && !defined(RSM_BACKEND_STD)
#define RSM_BACKEND_SRWLOCK 1
#define RSM_BACKEND_AUTO_SELECTED 1
#endif

// BACKEND SELECTION: RSM_BACKEND_SRWLOCK replaces std::shared_mutex with an
//   8-byte Win32 SRWLOCK wrapper (Windows Vista or later). SRWLOCK is not
//   recursive in exclusive mode, which is fine here: the class intercepts every
//   recursion before touching the backend. On MSVC this changes nothing in
//   effect (std::shared_mutex already is SRWLOCK). See docs/contracts.md.
#if defined(RSM_BACKEND_SRWLOCK)
#if !defined(_WIN32)
#error "RSM_BACKEND_SRWLOCK is only supported on Windows"
#endif
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rsm
{

	namespace detail
	{

#if defined(RSM_BACKEND_SRWLOCK)
		// Minimal SharedMutex surface over SRWLOCK. No timed operations, no
		// recursion; exactly what RecursiveSharedMutex needs.
		class SrwLockBackend
		{
		public:
			SrwLockBackend() = default;
			SrwLockBackend(const SrwLockBackend&) = delete;
			SrwLockBackend& operator=(const SrwLockBackend&) = delete;

			void lock() noexcept
			{
				AcquireSRWLockExclusive(&lock_);
			}
			bool try_lock() noexcept
			{
				return TryAcquireSRWLockExclusive(&lock_) != 0;
			}
			void unlock() noexcept
			{
				ReleaseSRWLockExclusive(&lock_);
			}

			void lock_shared() noexcept
			{
				AcquireSRWLockShared(&lock_);
			}
			bool try_lock_shared() noexcept
			{
				return TryAcquireSRWLockShared(&lock_) != 0;
			}
			void unlock_shared() noexcept
			{
				ReleaseSRWLockShared(&lock_);
			}

		private:
			SRWLOCK lock_ = SRWLOCK_INIT;
		};

		using backend_type = SrwLockBackend;
#else
		using backend_type = std::shared_mutex;
#endif

	} // namespace detail

	class RecursiveSharedMutex
	{
		// The owner token is read and written on every lock/unlock. Where the platform
		// implements std::atomic<std::thread::id> with a lock, this mutex would take
		// that hidden lock inside its own hot path - slow, and a nasty thing to debug.
		// Every supported toolchain is lock-free here (MSVC x64/x86: 4-byte id, MinGW:
		// 8-byte id); fail loudly rather than silently degrade.
		static_assert(std::atomic<std::thread::id>::is_always_lock_free,
		              "rsm::RecursiveSharedMutex requires a lock-free atomic<std::thread::id>");

	public:
		// The underlying backend: std::shared_mutex, or detail::SrwLockBackend
		// when RSM_BACKEND_SRWLOCK is defined. Exposed so tests (and callers
		// who need `sizeof`) can see which one is in use.
		using backend_type = detail::backend_type;

		// Per-thread cap on distinct mutexes tracked for shared recursion.
		// Slots are recycled as soon as a shared lock depth drops to zero,
		// so the working set is the number of *currently held* shared locks,
		// not the number of mutexes ever touched. Override with
		// RSM_SHARED_SLOT_COUNT (see docs/contracts.md).
		// On exhaustion lock_shared() throws resource_unavailable_try_again,
		// while try_lock_shared() returns false (try_* must not throw).
		//
		// COST: the shared path looks the mutex up in that table linearly, so
		// lock_shared()/unlock_shared() get slower as a thread holds more distinct
		// shared locks. Measured (MSVC 19.51, x64, uncontended, per lock+unlock):
		//     held:      1      8     32     64    128    250
		//     shared:  6.9    9.8   23.8   42.6   80.9  152.9 ns
		// The exclusive path is constant (4.6 ns, docs/platform-notes.md §1) - it
		// never scans unless a try_lock was refused. Holding a handful of shared
		// locks costs nothing worth measuring; holding a hundred is a design smell
		// (shard the locks, or take one at a time) and this table is the reason.
		//
		// CONSIDERED AND REJECTED, measured (MinGW-GCC 13.2 / MSVC 19.5x, 32-thread
		// host; A/A build-to-build noise 0.03 / 0.11 ns per lock+unlock pair):
		//   - collapsing the two slotTable() reads in findActiveSlot() into one:
		//     35.07 vs 35.35 ns -- inside the noise, so the refactor buys nothing.
		//   - dropping the `used == 0` fast path in lock() so try_lock() always
		//     runs first: equal uncontended (23.4 ns), 1.2-1.8x worse with four
		//     contending writers (28/54/35 -> 50/62/51 ns/op), because the
		//     contention path gains a try_lock that is guaranteed to fail.
		static constexpr std::size_t kSharedSlotCount = RSM_SHARED_SLOT_COUNT;
		// A zero cap is not "no shared locks": it is a zero-length array (a GNU
		// extension, rejected by MSVC) and every lock_shared() would throw. The
		// upper end is the caller's business - the table costs 16 B per slot of
		// TLS per thread - so only the invalid direction is rejected here.
		static_assert(kSharedSlotCount > 0, "RSM_SHARED_SLOT_COUNT must be at least 1");

#ifdef RSM_ENABLE_TEST_HOOKS
		// Test-only: one-shot failure injection for the shared slow path.
		// Fires after the slot lookup but BEFORE the underlying lock is
		// taken, so a thrown error can never strand a shared slot. Tests
		// must use this instead of replacing the global allocator.
		inline static std::atomic<unsigned> fail_next_shared_acquire{0};
#endif

		RecursiveSharedMutex() = default;

		~RecursiveSharedMutex()
		{
#if !defined(NDEBUG) && !defined(RSM_NO_DEBUG_ASSERT)
			// Destroying a locked mutex is undefined behaviour. Catch the
			// exclusive case here instead of letting the stale `owner_` poison a
			// later mutex at the same address. (A shared lock held by another
			// thread leaves no trace on this instance, so it cannot be caught.)
			assert(owner_.load(std::memory_order_relaxed) == std::thread::id{});
			assert(exclusive_count_ == 0);
			assert(under_exclusive_ == 0);
#endif
			// Never destroy a mutex this thread still holds shared: the backend lock
			// is never released, and the next mutex constructed at this address
			// inherits a held lock. Catch it here; a shared lock held by ANOTHER
			// thread leaves no trace on this instance (it lives in that thread's
			// table), so that case cannot be diagnosed from here.
			// With NDEBUG or RSM_NO_DEBUG_ASSERT the cleanup below runs silently:
			// it is damage control for UB, not permission to destroy a locked mutex.
			SharedDepthSlot* slot = findActiveSlot();
#if !defined(NDEBUG) && !defined(RSM_NO_DEBUG_ASSERT)
			assert(slot == nullptr);
#endif
			if (slot != nullptr)
			{
				SharedSlotTable& table = slotTable();
				*slot = table.slots[table.used - 1];
				--table.used;
			}
		}

		RecursiveSharedMutex(const RecursiveSharedMutex&) = delete;
		RecursiveSharedMutex& operator=(const RecursiveSharedMutex&) = delete;
		RecursiveSharedMutex(RecursiveSharedMutex&&) = delete;
		RecursiveSharedMutex& operator=(RecursiveSharedMutex&&) = delete;

		// True only when the calling thread owns the mutex exclusively. Unlike
		// `!try_lock()`, this is also false for a thread that holds the mutex
		// shared - which is what the migration guide's "exclusive core" assertion
		// needs, and what `try_lock()` cannot tell apart.
		//
		// The two-step check is MinGW-only on purpose: std::this_thread::get_id()
		// is a pthread_self() call there, so it is skipped when no exclusive owner
		// exists. Measured on the shared lock/unlock pair: -26% on MinGW-GCC 13.2,
		// unchanged on MSVC (7.29 -> 7.40 ns, inside the 0.11 ns A/A noise). The
		// unconditional form measured 11% *slower* on MSVC, hence the #if.
		bool is_held_exclusive() const noexcept
		{
#if defined(__MINGW32__)
			const std::thread::id owner = owner_.load(std::memory_order_relaxed);
			return owner != std::thread::id{} && owner == std::this_thread::get_id();
#else
			return owner_.load(std::memory_order_relaxed) == std::this_thread::get_id();
#endif
		}

		void lock()
		{
			const std::thread::id self = std::this_thread::get_id();
			if (owner_.load(std::memory_order_relaxed) == self)
			{
				++exclusive_count_;
				return;
			}
			// The upgrade guard ("this thread must not already hold a shared lock on
			// this mutex") needs a lookup in the per-thread slot table, which is
			// linear in the number of shared locks this thread holds. Keep it off the
			// common path twice over:
			//   - no shared locks at all -> nothing to look for, take the backend
			//     directly, exactly the cost of before;
			//   - some shared lock elsewhere -> try the backend first. If it grants
			//     the lock, this thread cannot be holding a shared lock on THIS mutex,
			//     because SRWLOCK and pthread_rwlock both refuse that. Only a refused
			//     try_lock needs the scan, to tell "upgrade attempt" (throw) from
			//     "someone else holds it" (block).
			if (slotTable().used == 0)
			{
				mtx_.lock();
				owner_.store(self, std::memory_order_relaxed);
				exclusive_count_ = 1;
				return;
			}
			if (mtx_.try_lock())
			{
				assert(sharedDepthValue() == 0);
				owner_.store(self, std::memory_order_relaxed);
				exclusive_count_ = 1;
				return;
			}
			if (sharedDepthValue() > 0)
			{
				throw std::system_error(std::make_error_code(std::errc::resource_deadlock_would_occur),
				                        "RecursiveSharedMutex: cannot upgrade shared lock to exclusive");
			}
			mtx_.lock();
			owner_.store(self, std::memory_order_relaxed);
			exclusive_count_ = 1;
		}

		bool try_lock()
		{
			const std::thread::id self = std::this_thread::get_id();
			if (owner_.load(std::memory_order_relaxed) == self)
			{
				++exclusive_count_;
				return true;
			}
			if (sharedDepthValue() > 0)
			{
				return false;
			}
			if (!mtx_.try_lock())
			{
				return false;
			}
			owner_.store(self, std::memory_order_relaxed);
			exclusive_count_ = 1;
			return true;
		}

		void unlock()
		{
			const std::thread::id self = std::this_thread::get_id();
			if (owner_.load(std::memory_order_relaxed) != self || exclusive_count_ <= 0)
			{
				throw std::system_error(std::make_error_code(std::errc::operation_not_permitted),
				                        "RecursiveSharedMutex::unlock without exclusive ownership");
			}
			if (exclusive_count_ > 1)
			{
				--exclusive_count_;
				return;
			}
			if (under_exclusive_ != 0)
			{
				throw std::system_error(std::make_error_code(std::errc::operation_not_permitted),
				                        "RecursiveSharedMutex::unlock while shared_lock still nested under unique_lock");
			}
			exclusive_count_ = 0;
			owner_.store(std::thread::id(), std::memory_order_relaxed);
			mtx_.unlock();
		}

		void lock_shared()
		{
			if (is_held_exclusive())
			{
				++under_exclusive_;
				return;
			}

			SharedDepthSlot* slot = findActiveSlot();
			if (slot != nullptr)
			{
				++slot->depth; // an active slot always has depth > 0
				return;
			}
			SharedSlotTable& table = slotTable();
			if (table.used >= kSharedSlotCount)
			{
				// Fail BEFORE touching the underlying lock so the error can
				// never strand a shared slot.
				throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
				                        "RecursiveSharedMutex: per-thread shared slot table exhausted");
			}

#ifdef RSM_ENABLE_TEST_HOOKS
			injectSharedAcquireFailure();
#endif
			// The TLS table cannot change while this thread is blocked (see docs/contracts.md).
			mtx_.lock_shared();
			table.slots[table.used].key = this;
			table.slots[table.used].depth = 1;
			++table.used;
		}

		bool try_lock_shared()
		{
			if (is_held_exclusive())
			{
				++under_exclusive_;
				return true;
			}

			SharedDepthSlot* slot = findActiveSlot();
			if (slot != nullptr)
			{
				++slot->depth;
				return true;
			}
			SharedSlotTable& table = slotTable();
			if (table.used >= kSharedSlotCount)
			{
				// SharedLockable requires try_lock_shared() to throw nothing: report
				// the exhausted table as "could not acquire" and let the caller fall
				// back to lock_shared(), which does throw with resource_unavailable.
				return false;
			}

#ifdef RSM_ENABLE_TEST_HOOKS
			injectSharedAcquireFailure();
#endif
			if (!mtx_.try_lock_shared())
			{
				return false;
			}
			table.slots[table.used].key = this;
			table.slots[table.used].depth = 1;
			++table.used;
			return true;
		}

		void unlock_shared()
		{
			if (is_held_exclusive() && under_exclusive_ > 0)
			{
				--under_exclusive_;
				return;
			}

			SharedDepthSlot* slot = findActiveSlot();
			if (slot == nullptr || slot->depth <= 0)
			{
				throw std::system_error(std::make_error_code(std::errc::operation_not_permitted),
				                        "RecursiveSharedMutex::unlock_shared without shared ownership");
			}
			if (slot->depth > 1)
			{
				--slot->depth;
				return;
			}
			// Recycle: keep active slots dense in [0, used).
			SharedSlotTable& table = slotTable();
			*slot = table.slots[table.used - 1];
			--table.used;
			mtx_.unlock_shared();
		}

	private:
		struct SharedDepthSlot
		{
			const RecursiveSharedMutex* key; // nullptr = free slot
			int depth;
		};

		// Constant-initialized POD table, no destructor (see header INVARIANT
		// and NOTE); active slots are dense in [0, used).
		struct SharedSlotTable
		{
			SharedDepthSlot slots[kSharedSlotCount] = {};
			std::size_t used = 0;
		};

		static SharedSlotTable& slotTable()
		{
			thread_local SharedSlotTable table;
			return table;
		}

#ifdef RSM_ENABLE_TEST_HOOKS
		static void injectSharedAcquireFailure()
		{
			if (fail_next_shared_acquire.exchange(0, std::memory_order_acq_rel) != 0)
			{
				throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
				                        "RecursiveSharedMutex: injected shared-acquire failure");
			}
		}
#endif

		// Returns the active slot tracked for this mutex, or nullptr when the
		// mutex has no slot on this thread. Free capacity is slots[used].
		SharedDepthSlot* findActiveSlot() const
		{
			SharedDepthSlot* table = slotTable().slots;
			const std::size_t used = slotTable().used;
			for (std::size_t i = 0; i < used; ++i)
			{
				if (table[i].key == this)
				{
					return &table[i];
				}
			}
			return nullptr;
		}

		int sharedDepthValue() const
		{
			const SharedDepthSlot* slot = findActiveSlot();
			return slot != nullptr ? slot->depth : 0;
		}

		backend_type mtx_;
		std::atomic<std::thread::id> owner_{};
		int exclusive_count_ = 0;
		int under_exclusive_ = 0;
	};

	// Cache-line-aligned variant, for mutexes that sit next to each other (a
	// sharded array or vector). The default instance is 24 bytes, so ~2.6 of them
	// share a 64-byte line and the shards false-share the owner/counter updates.
	// Measured with 8 shards and 16 threads (0/15/50 % writes): 2.0x-2.4x the
	// throughput of the plain type on both MSVC and MinGW.
	//
	// It is a separate type rather than the default because it costs 64 bytes per
	// instance - worth it for a fixed set of shards, wasteful when a mutex is
	// embedded in a per-object struct.
	//
	//   std::vector<rsm::CacheAlignedRecursiveSharedMutex> shards(8);
	//
	struct alignas(64) CacheAlignedRecursiveSharedMutex : RecursiveSharedMutex
	{
	};

} // namespace rsm
