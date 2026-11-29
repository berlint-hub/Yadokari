// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "HorizonCores.h"

#include "common/Console.h"
#include "common/Horizon/Horizon.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <new>
#include <pthread.h>
#include <thread>
#include <utility>

extern "C" int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);
extern "C" Result __real_threadCreate(
	Thread* t, ThreadFunc entry, void* arg, void* stack_mem, size_t stack_sz, int prio, int cpuid);
extern "C" Result __real_svcSetThreadCoreMask(Handle handle, s32 preferred_core, u32 affinity_mask);
extern "C" Result __real_threadClose(Thread* t);

namespace HorizonCores
{
namespace
{
	struct TrackedThread
	{
		void* native_pthread = nullptr;
		Handle kernel_handle = 0;
		EmuThreadRole role = EmuThreadRole::Helper;
		bool dedicated_emu = false;
	};

	struct ScopedLibnxMutex
	{
		Mutex* m;
		explicit ScopedLibnxMutex(Mutex& mtx) : m(&mtx) { mutexLock(m); }
		~ScopedLibnxMutex() { mutexUnlock(m); }
		ScopedLibnxMutex(const ScopedLibnxMutex&) = delete;
		ScopedLibnxMutex& operator=(const ScopedLibnxMutex&) = delete;
	};

	// Zero-initialized in .bss so __wrap_threadCreate / __wrap_threadClose remain safe
	// even during C++ static constructors before main() or static destructors at exit().
	constexpr size_t MAX_TRACKED_THREADS = 256;
	Mutex s_threads_mutex = 0;
	TrackedThread s_tracked_threads[MAX_TRACKED_THREADS] = {};
	size_t s_tracked_count = 0;
	u64 s_exited_helper_cpu_us = 0;

	std::atomic<bool> s_initialized{false};
	u64 s_allowed_mask = 0x7;
	std::atomic<u64> s_effective_allowed_mask{0x7};
	std::atomic<u32> s_helper_mask{0};
	std::atomic<int> s_helper_preferred_core{-1};
	std::atomic<bool> s_use_four_cores{true};

	// Core 3 background I/O worker queue
	std::mutex s_bg_mutex;
	std::condition_variable s_bg_work_cv;
	std::condition_variable s_bg_done_cv;
	std::deque<std::function<void()>> s_bg_queue;
	u64 s_bg_submitted_seq = 0;
	u64 s_bg_completed_seq = 0;
	bool s_bg_running = false;
	bool s_bg_stop = false;
	std::thread s_bg_thread;

	u64 QueryThreadCpuTimeUs(Handle handle)
	{
		if (handle == 0 || handle == INVALID_HANDLE)
			return 0;

		u64 ticks = 0;
		if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, handle, TickCountInfo_Total)) &&
			R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, handle, TickCountInfo_Total)))
		{
			return 0;
		}
		return armTicksToNs(ticks) / 1000;
	}

	int CountAllowedCores(u64 mask)
	{
		int n = 0;
		for (int c = 0; c < 4; ++c)
		{
			if (mask & (1ull << c))
				++n;
		}
		return n;
	}

	void EnsureInitializedLocked()
	{
		if (s_initialized.load(std::memory_order_relaxed))
			return;

		u64 allowed = 0;
		if (R_FAILED(svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || allowed == 0)
			allowed = 0x7;
		s_allowed_mask = allowed;

		const CoreMaskPlan plan = ComputeCoreMaskPlan(allowed, s_use_four_cores.load(std::memory_order_relaxed));
		s_effective_allowed_mask.store(plan.effective_allowed_mask, std::memory_order_release);
		s_helper_mask.store(plan.helper_mask, std::memory_order_release);
		s_helper_preferred_core.store(plan.helper_preferred_core, std::memory_order_release);
		s_initialized.store(true, std::memory_order_release);
	}

	CoreMaskPlan GetCurrentPlanFast()
	{
		if (!s_initialized.load(std::memory_order_acquire))
		{
			ScopedLibnxMutex lock(s_threads_mutex);
			EnsureInitializedLocked();
		}
		return {
			s_effective_allowed_mask.load(std::memory_order_acquire),
			s_helper_mask.load(std::memory_order_acquire),
			s_helper_preferred_core.load(std::memory_order_acquire),
		};
	}

	TrackedThread* FindByPthreadLocked(void* native_pthread)
	{
		if (!native_pthread)
			return nullptr;
		for (size_t i = 0; i < s_tracked_count; ++i)
		{
			if (s_tracked_threads[i].native_pthread == native_pthread)
				return &s_tracked_threads[i];
		}
		return nullptr;
	}

	TrackedThread* FindByHandleLocked(Handle kernel_handle)
	{
		if (kernel_handle == 0 || kernel_handle == INVALID_HANDLE)
			return nullptr;
		for (size_t i = 0; i < s_tracked_count; ++i)
		{
			if (s_tracked_threads[i].kernel_handle == kernel_handle)
				return &s_tracked_threads[i];
		}
		return nullptr;
	}

	TrackedThread* UpsertThreadLocked(void* native_pthread, Handle kernel_handle)
	{
		if (TrackedThread* by_handle = FindByHandleLocked(kernel_handle))
		{
			if (native_pthread)
				by_handle->native_pthread = native_pthread;
			return by_handle;
		}
		if (TrackedThread* by_pthread = FindByPthreadLocked(native_pthread))
		{
			if (kernel_handle != 0 && kernel_handle != INVALID_HANDLE)
				by_pthread->kernel_handle = kernel_handle;
			return by_pthread;
		}
		if (s_tracked_count >= MAX_TRACKED_THREADS)
			return nullptr;

		TrackedThread& slot = s_tracked_threads[s_tracked_count++];
		slot.native_pthread = native_pthread;
		slot.kernel_handle = kernel_handle;
		slot.role = EmuThreadRole::Helper;
		slot.dedicated_emu = false;
		return &slot;
	}

	void EraseSlotLocked(size_t idx)
	{
		if (idx >= s_tracked_count)
			return;
		if (!s_tracked_threads[idx].dedicated_emu && s_tracked_threads[idx].kernel_handle != 0)
			s_exited_helper_cpu_us += QueryThreadCpuTimeUs(s_tracked_threads[idx].kernel_handle);

		s_tracked_threads[idx] = s_tracked_threads[s_tracked_count - 1];
		s_tracked_threads[s_tracked_count - 1] = {};
		--s_tracked_count;
	}

	void BackgroundWorkerMain()
	{
		// Keep background SD flushes at lowest application priority on Core 3 so
		// HorizonAudioStream (0x2A), input_thread (0x2B), and CDVD (0x30) preempt instantly.
		svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B);

		std::unique_lock<std::mutex> lock(s_bg_mutex);
		for (;;)
		{
			s_bg_work_cv.wait(lock, [] { return !s_bg_queue.empty() || s_bg_stop; });
			if (s_bg_queue.empty())
			{
				if (s_bg_stop)
					break;
				continue;
			}

			std::function<void()> task = std::move(s_bg_queue.front());
			s_bg_queue.pop_front();
			lock.unlock();

			if (task)
				task();

			lock.lock();
			++s_bg_completed_seq;
			if (s_bg_completed_seq >= s_bg_submitted_seq)
				s_bg_done_cv.notify_all();
		}
	}
} // namespace

void Initialize()
{
	ScopedLibnxMutex lock(s_threads_mutex);
	EnsureInitializedLocked();

	// Register the main (EE / CPU) thread immediately as dedicated on Core 0 so external
	// svcSetThreadCoreMask calls can never misclassify CUR_THREAD_HANDLE on the main thread.
	TrackedThread* const main_slot = UpsertThreadLocked((void*)pthread_self(), threadGetCurHandle());
	if (main_slot)
	{
		main_slot->role = EmuThreadRole::CPU;
		main_slot->dedicated_emu = true;
	}
}

std::uint64_t GetAllowedCoreMask()
{
	GetCurrentPlanFast();
	return s_allowed_mask;
}

std::uint64_t GetEffectiveAllowedCoreMask()
{
	return GetCurrentPlanFast().effective_allowed_mask;
}

std::uint32_t GetHelperCoreMask()
{
	return GetCurrentPlanFast().helper_mask;
}

int GetHelperCoreIndex()
{
	return GetCurrentPlanFast().helper_preferred_core;
}

bool HasFourthCoreAccess()
{
	return CountAllowedCores(GetAllowedCoreMask()) >= 4;
}

bool IsFourCoreModeEnabled()
{
	return s_use_four_cores.load(std::memory_order_acquire);
}

bool IsFourCoreModeActive()
{
	return IsFourCoreModeEnabled() && HasFourthCoreAccess();
}

bool SetFourCoreModeEnabled(bool enabled)
{
	ScopedLibnxMutex lock(s_threads_mutex);
	EnsureInitializedLocked();

	s_use_four_cores.store(enabled, std::memory_order_release);
	const CoreMaskPlan plan = ComputeCoreMaskPlan(s_allowed_mask, enabled);

	const u64 prev_eff = s_effective_allowed_mask.exchange(plan.effective_allowed_mask, std::memory_order_acq_rel);
	const u32 prev_helper = s_helper_mask.exchange(plan.helper_mask, std::memory_order_acq_rel);
	s_helper_preferred_core.store(plan.helper_preferred_core, std::memory_order_release);

	if (prev_eff == plan.effective_allowed_mask && prev_helper == plan.helper_mask)
		return false;

	if (plan.helper_mask != 0 && plan.helper_preferred_core >= 0)
	{
		u32 migrated = 0;
		for (size_t i = 0; i < s_tracked_count; ++i)
		{
			const TrackedThread& t = s_tracked_threads[i];
			if (t.dedicated_emu || t.kernel_handle == 0)
				continue;
			if (R_SUCCEEDED(__real_svcSetThreadCoreMask(t.kernel_handle, plan.helper_preferred_core, plan.helper_mask)))
				++migrated;
		}
		INFO_LOG("HorizonCores: {}-core mode (allowed=0x{:x}, effective=0x{:x}, audio/helpers -> core {} mask 0x{:x}, migrated {} live threads)",
			(enabled && HasFourthCoreAccess()) ? 4 : 3, s_allowed_mask, plan.effective_allowed_mask,
			plan.helper_preferred_core, plan.helper_mask, migrated);
	}

	return true;
}

void SetThreadRole(void* native_pthread, EmuThreadRole role)
{
	if (!native_pthread)
		return;

	ScopedLibnxMutex lock(s_threads_mutex);
	EnsureInitializedLocked();
	const Handle handle = (native_pthread == (void*)pthread_self()) ? threadGetCurHandle() : 0;
	if (TrackedThread* const slot = UpsertThreadLocked(native_pthread, handle))
		slot->role = role;
}

EmuThreadRole GetThreadRole(void* native_pthread)
{
	if (!native_pthread)
		return EmuThreadRole::Helper;

	ScopedLibnxMutex lock(s_threads_mutex);
	if (const TrackedThread* const slot = FindByPthreadLocked(native_pthread))
		return slot->role;
	return EmuThreadRole::Helper;
}

void SetDedicatedEmuThread(void* native_pthread, bool dedicated)
{
	if (!native_pthread)
		return;

	ScopedLibnxMutex lock(s_threads_mutex);
	EnsureInitializedLocked();

	const Handle cur_if_self = (native_pthread == (void*)pthread_self()) ? threadGetCurHandle() : 0;
	TrackedThread* const slot = UpsertThreadLocked(native_pthread, cur_if_self);
	if (!slot)
		return;

	slot->dedicated_emu = dedicated;
	if (!dedicated && slot->kernel_handle != 0)
	{
		const u32 mask = s_helper_mask.load(std::memory_order_relaxed);
		const int pref = s_helper_preferred_core.load(std::memory_order_relaxed);
		if (mask != 0 && pref >= 0)
			__real_svcSetThreadCoreMask(slot->kernel_handle, pref, mask);
	}
}

std::uint32_t SetDedicatedThreadCoreMask(std::uint32_t kernel_handle, int preferred_core, std::uint32_t affinity_mask)
{
	return __real_svcSetThreadCoreMask(kernel_handle, preferred_core, affinity_mask);
}

std::uint64_t GetHelperThreadsCPUTimeUs()
{
	ScopedLibnxMutex lock(s_threads_mutex);
	u64 total = s_exited_helper_cpu_us;
	for (size_t i = 0; i < s_tracked_count; ++i)
	{
		const TrackedThread& t = s_tracked_threads[i];
		if (!t.dedicated_emu && t.kernel_handle != 0)
			total += QueryThreadCpuTimeUs(t.kernel_handle);
	}
	return total;
}

void PostBackgroundTask(std::function<void()> task)
{
	if (!task)
		return;

	bool need_start = false;
	{
		std::lock_guard<std::mutex> lock(s_bg_mutex);
		if (s_bg_stop)
		{
			// Shutdown already in progress; execute synchronously rather than dropping I/O.
			task();
			return;
		}
		if (!s_bg_running)
		{
			s_bg_running = true;
			need_start = true;
		}
		++s_bg_submitted_seq;
		s_bg_queue.push_back(std::move(task));
	}

	if (need_start)
		s_bg_thread = std::thread(&BackgroundWorkerMain);

	s_bg_work_cv.notify_one();
}

void FlushBackgroundTasks()
{
	std::unique_lock<std::mutex> lock(s_bg_mutex);
	if (!s_bg_running || s_bg_completed_seq >= s_bg_submitted_seq)
		return;

	const u64 target = s_bg_submitted_seq;
	s_bg_done_cv.wait(lock, [target] { return s_bg_completed_seq >= target; });
}

void ShutdownBackgroundWorker()
{
	std::thread worker;
	{
		std::lock_guard<std::mutex> lock(s_bg_mutex);
		if (!s_bg_running)
			return;
		s_bg_stop = true;
		worker = std::move(s_bg_thread);
	}
	s_bg_work_cv.notify_all();
	if (worker.joinable())
		worker.join();

	{
		std::lock_guard<std::mutex> lock(s_bg_mutex);
		s_bg_running = false;
		s_bg_stop = false;
	}
}

namespace Internal
{
	void RegisterRawThreadOnCreate(Handle kernel_handle)
	{
		if (kernel_handle == 0 || kernel_handle == INVALID_HANDLE)
			return;

		ScopedLibnxMutex lock(s_threads_mutex);
		EnsureInitializedLocked();
		UpsertThreadLocked(nullptr, kernel_handle);
	}

	void RegisterHelperThreadOnStart(void* self_pthread, Handle cur_handle)
	{
		ScopedLibnxMutex lock(s_threads_mutex);
		EnsureInitializedLocked();
		const u32 mask = s_helper_mask.load(std::memory_order_relaxed);
		const int pref = s_helper_preferred_core.load(std::memory_order_relaxed);

		TrackedThread* const slot = UpsertThreadLocked(self_pthread, cur_handle);
		const bool already_dedicated = slot ? slot->dedicated_emu : false;

		if (!already_dedicated && mask != 0 && pref >= 0)
			__real_svcSetThreadCoreMask(CUR_THREAD_HANDLE, pref, mask);
	}

	void UnregisterHelperThreadOnExit(void* self_pthread)
	{
		if (!self_pthread)
			return;

		ScopedLibnxMutex lock(s_threads_mutex);
		for (size_t i = 0; i < s_tracked_count; ++i)
		{
			if (s_tracked_threads[i].native_pthread == self_pthread)
			{
				EraseSlotLocked(i);
				return;
			}
		}
	}

	void UnregisterRawThreadOnClose(Handle kernel_handle)
	{
		if (kernel_handle == 0 || kernel_handle == INVALID_HANDLE)
			return;

		ScopedLibnxMutex lock(s_threads_mutex);
		for (size_t i = 0; i < s_tracked_count; ++i)
		{
			if (s_tracked_threads[i].kernel_handle == kernel_handle)
			{
				EraseSlotLocked(i);
				return;
			}
		}
	}

	bool IsDedicatedHandle(Handle handle)
	{
		const Handle resolved = (handle == CUR_THREAD_HANDLE) ? threadGetCurHandle() : handle;
		if (resolved == 0 || resolved == INVALID_HANDLE)
			return false;

		ScopedLibnxMutex lock(s_threads_mutex);
		if (const TrackedThread* const slot = FindByHandleLocked(resolved))
			return slot->dedicated_emu;
		return false;
	}
} // namespace Internal
} // namespace HorizonCores

//------------------------------------------------------------------------------------------------
// Linker-level interception (-Wl,--wrap=pthread_create,--wrap=threadCreate,--wrap=svcSetThreadCoreMask,--wrap=threadClose):
// 1. __wrap_threadCreate overrides cpuid before svcCreateThread so EVERY auxiliary thread — whether
//    created via std::thread, pthread_create, C11 thrd_create (Mesa/NXVK), or raw libnx threadCreate
//    (libusbhsfs) — is born directly on Core 3 (mask 0x8) without ever waking on Core 0 (EE).
// 2. __wrap_svcSetThreadCoreMask blocks external libraries (libnx newlib.c, libusbhsfs, Mesa/NVK)
//    from resetting non-dedicated threads back to (-1, 0xF) across Cores 0-2.
// 3. __wrap_pthread_create + __wrap_threadClose track pthreads and raw libnx Thread handles cleanly
//    for live 4-core/3-core migration and Core 3 OSD utilization accounting.

namespace
{
	struct HelperThreadStart
	{
		void* (*start)(void*);
		void* arg;
	};

	struct HelperThreadScopeGuard
	{
		void* self_pthread;
		~HelperThreadScopeGuard()
		{
			HorizonCores::Internal::UnregisterHelperThreadOnExit(self_pthread);
		}
	};

	void* HelperThreadEntry(void* param)
	{
		const HelperThreadStart info = *static_cast<HelperThreadStart*>(param);
		delete static_cast<HelperThreadStart*>(param);

		void* const self = (void*)pthread_self();
		HorizonCores::Internal::RegisterHelperThreadOnStart(self, threadGetCurHandle());
		HelperThreadScopeGuard guard{self};

		return info.start(info.arg);
	}
} // namespace

extern "C" Result __wrap_threadCreate(
	Thread* t, ThreadFunc entry, void* arg, void* stack_mem, size_t stack_sz, int prio, int cpuid)
{
	const HorizonCores::CoreMaskPlan plan = {
		HorizonCores::GetEffectiveAllowedCoreMask(),
		HorizonCores::GetHelperCoreMask(),
		HorizonCores::GetHelperCoreIndex(),
	};
	const int clamped_cpuid = HorizonCores::ClampHelperCreateCpuId(cpuid, plan);

	Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, clamped_cpuid);
	if (R_FAILED(rc) && clamped_cpuid != cpuid)
	{
		// Defensive fallback if the kernel ever rejects clamped_cpuid under an unusual NPDM.
		rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
	}

	if (R_SUCCEEDED(rc) && t != nullptr && t->handle != 0 && t->handle != INVALID_HANDLE)
	{
		if (plan.helper_mask != 0 && plan.helper_preferred_core >= 0)
			__real_svcSetThreadCoreMask(t->handle, plan.helper_preferred_core, plan.helper_mask);
		HorizonCores::Internal::RegisterRawThreadOnCreate(t->handle);
	}

	return rc;
}

extern "C" Result __wrap_svcSetThreadCoreMask(Handle handle, s32 preferred_core, u32 affinity_mask)
{
	const HorizonCores::CoreMaskPlan plan = {
		HorizonCores::GetEffectiveAllowedCoreMask(),
		HorizonCores::GetHelperCoreMask(),
		HorizonCores::GetHelperCoreIndex(),
	};
	const bool dedicated = HorizonCores::Internal::IsDedicatedHandle(handle);
	const HorizonCores::CoreMaskClampResult clamped =
		HorizonCores::ClampThreadCoreMask(dedicated, preferred_core, affinity_mask, plan);
	return __real_svcSetThreadCoreMask(handle, clamped.preferred_core, clamped.affinity_mask);
}

extern "C" Result __wrap_threadClose(Thread* t)
{
	if (t != nullptr && t->handle != 0 && t->handle != INVALID_HANDLE)
		HorizonCores::Internal::UnregisterRawThreadOnClose(t->handle);
	return __real_threadClose(t);
}

extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg)
{
	HelperThreadStart* const info = new (std::nothrow) HelperThreadStart{start, arg};
	if (!info)
		return __real_pthread_create(thread, attr, start, arg);

	const int result = __real_pthread_create(thread, attr, &HelperThreadEntry, info);
	if (result != 0)
		delete info;
	return result;
}
