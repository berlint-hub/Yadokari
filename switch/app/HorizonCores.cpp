// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "HorizonCores.h"

#include "common/Console.h"
#include "common/Horizon/Horizon.h"

#include <atomic>
#include <mutex>
#include <new>
#include <pthread.h>
#include <vector>

namespace HorizonCores
{
namespace
{
	struct TrackedThread
	{
		void* native_pthread = nullptr;
		Handle kernel_handle = 0;
		bool dedicated_emu = false;
	};

	u64 s_allowed_mask = 0x7;
	std::atomic<u64> s_effective_allowed_mask{0x7};
	std::atomic<u32> s_helper_mask{0};
	std::atomic<int> s_helper_preferred_core{-1};
	std::atomic<bool> s_use_four_cores{true};

	std::mutex s_threads_mutex;
	std::vector<TrackedThread> s_tracked_threads;
	u64 s_exited_helper_cpu_us = 0;

	u64 QueryThreadCpuTimeUs(Handle handle)
	{
		if (handle == 0)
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
} // namespace

void Initialize()
{
	u64 allowed = 0;
	if (R_FAILED(svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || allowed == 0)
		allowed = 0x7;
	s_allowed_mask = allowed;

	const CoreMaskPlan plan = ComputeCoreMaskPlan(allowed, true);
	s_use_four_cores.store(true, std::memory_order_relaxed);
	s_effective_allowed_mask.store(plan.effective_allowed_mask, std::memory_order_release);
	s_helper_mask.store(plan.helper_mask, std::memory_order_release);
	s_helper_preferred_core.store(plan.helper_preferred_core, std::memory_order_release);
}

std::uint64_t GetAllowedCoreMask()
{
	return s_allowed_mask;
}

std::uint64_t GetEffectiveAllowedCoreMask()
{
	return s_effective_allowed_mask.load(std::memory_order_acquire);
}

std::uint32_t GetHelperCoreMask()
{
	return s_helper_mask.load(std::memory_order_acquire);
}

int GetHelperCoreIndex()
{
	return s_helper_preferred_core.load(std::memory_order_acquire);
}

bool HasFourthCoreAccess()
{
	return CountAllowedCores(s_allowed_mask) >= 4;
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
	std::lock_guard<std::mutex> lock(s_threads_mutex);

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
		for (const TrackedThread& t : s_tracked_threads)
		{
			if (t.dedicated_emu || t.kernel_handle == 0)
				continue;
			if (R_SUCCEEDED(svcSetThreadCoreMask(t.kernel_handle, plan.helper_preferred_core, plan.helper_mask)))
				++migrated;
		}
		INFO_LOG("HorizonCores: {}-core mode (allowed=0x{:x}, effective=0x{:x}, audio/helpers -> core {} mask 0x{:x}, migrated {} live threads)",
			(enabled && HasFourthCoreAccess()) ? 4 : 3, s_allowed_mask, plan.effective_allowed_mask,
			plan.helper_preferred_core, plan.helper_mask, migrated);
	}

	return true;
}

void SetDedicatedEmuThread(void* native_pthread, bool dedicated)
{
	if (!native_pthread)
		return;

	std::lock_guard<std::mutex> lock(s_threads_mutex);
	for (TrackedThread& t : s_tracked_threads)
	{
		if (t.native_pthread == native_pthread)
		{
			t.dedicated_emu = dedicated;
			// When unpinning a secondary thread that is no longer dedicated, restore helper placement if appropriate.
			return;
		}
	}

	// Main CPU thread wasn't created via __wrap_pthread_create; record it if needed.
	if (dedicated && native_pthread == (void*)pthread_self())
		s_tracked_threads.push_back({native_pthread, threadGetCurHandle(), true});
}

std::uint64_t GetHelperThreadsCPUTimeUs()
{
	std::lock_guard<std::mutex> lock(s_threads_mutex);
	u64 total = s_exited_helper_cpu_us;
	for (const TrackedThread& t : s_tracked_threads)
	{
		if (!t.dedicated_emu && t.kernel_handle != 0)
			total += QueryThreadCpuTimeUs(t.kernel_handle);
	}
	return total;
}

namespace Internal
{
	void RegisterHelperThreadOnStart(void* self_pthread, Handle cur_handle)
	{
		std::lock_guard<std::mutex> lock(s_threads_mutex);
		const u32 mask = s_helper_mask.load(std::memory_order_relaxed);
		const int pref = s_helper_preferred_core.load(std::memory_order_relaxed);

		bool already_dedicated = false;
		bool found = false;
		for (TrackedThread& t : s_tracked_threads)
		{
			if (t.native_pthread == self_pthread)
			{
				t.kernel_handle = cur_handle;
				already_dedicated = t.dedicated_emu;
				found = true;
				break;
			}
		}
		if (!found)
			s_tracked_threads.push_back({self_pthread, cur_handle, false});

		if (!already_dedicated && mask != 0 && pref >= 0)
			svcSetThreadCoreMask(CUR_THREAD_HANDLE, pref, mask);
	}

	void UnregisterHelperThreadOnExit(void* self_pthread)
	{
		std::lock_guard<std::mutex> lock(s_threads_mutex);
		for (auto it = s_tracked_threads.begin(); it != s_tracked_threads.end(); ++it)
		{
			if (it->native_pthread == self_pthread)
			{
				if (!it->dedicated_emu && it->kernel_handle != 0)
					s_exited_helper_cpu_us += QueryThreadCpuTimeUs(it->kernel_handle);
				s_tracked_threads.erase(it);
				return;
			}
		}
	}
} // namespace Internal
} // namespace HorizonCores

//------------------------------------------------------------------------------------------------
// pthread_create is wrapped at link time (-Wl,--wrap=pthread_create, see CMakeLists.txt) so this covers
// std::thread, PCSX2's Threading::Thread and threads created inside static libraries (Mesa/NXVK,
// libusbhsfs, curl, audio, async logger).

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

extern "C" int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);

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
