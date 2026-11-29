// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Horizon/HorizonSystemInfo.h"

#include "common/Horizon/Horizon.h" // libnx, with its u128/s128 renamed

#include <atomic>
#include <cstdio>
#include <mutex>

namespace HorizonSystemInfo
{
	namespace
	{
		std::once_flag s_name_once;
		char s_name[64];

		std::mutex s_clock_mutex;
		bool s_clock_opened = false; // tried to open the clock service
		bool s_clock_ok = false;
		bool s_clock_use_pcv = false; // pcv before 8.0.0, clkrst after
		ClkrstSession s_clock_session = {};
		std::atomic<u64> s_clock_last_tick{0};
		std::atomic<u32> s_cached_clock_mhz{0};
		std::atomic<bool> s_clock_polled_once{false};

		void BuildName()
		{
			const char* soc = "NVIDIA Tegra X1";
			const char* model = nullptr;
			if (R_SUCCEEDED(setsysInitialize()))
			{
				SetSysProductModel product = SetSysProductModel_Invalid;
				if (R_SUCCEEDED(setsysGetProductModel(&product)))
				{
					switch (product)
					{
						case SetSysProductModel_Nx:     model = "Erista"; break;
						case SetSysProductModel_Copper: model = "Erista, Copper"; break;
						case SetSysProductModel_Iowa:   soc = "NVIDIA Tegra X1+"; model = "Mariko"; break;
						case SetSysProductModel_Hoag:   soc = "NVIDIA Tegra X1+"; model = "Mariko, Lite"; break;
						case SetSysProductModel_Calcio: soc = "NVIDIA Tegra X1+"; model = "Mariko, Calcio"; break;
						case SetSysProductModel_Aula:   soc = "NVIDIA Tegra X1+"; model = "Mariko, OLED"; break;
						default: break;
					}
				}
				setsysExit();
			}
			if (model)
				std::snprintf(s_name, sizeof(s_name), "%s (%s)", soc, model);
			else
				std::snprintf(s_name, sizeof(s_name), "%s", soc);
		}

		// With s_clock_mutex held.
		void OpenClock()
		{
			s_clock_opened = true;
			if (hosversionAtLeast(8, 0, 0))
			{
				if (R_FAILED(clkrstInitialize()))
					return;
				if (R_FAILED(clkrstOpenSession(&s_clock_session, PcvModuleId_CpuBus, 3)))
				{
					clkrstExit();
					return;
				}
				s_clock_ok = true;
			}
			else
			{
				if (R_FAILED(pcvInitialize()))
					return;
				s_clock_use_pcv = true;
				s_clock_ok = true;
			}
		}
	} // namespace

	const char* GetCPUName()
	{
		std::call_once(s_name_once, BuildName);
		return s_name;
	}

	void PollCPUClockOnHelperThread()
	{
		const u64 now = armGetSystemTick();
		const u64 prev_tick = s_clock_last_tick.load(std::memory_order_relaxed);
		if (prev_tick != 0 && armTicksToNs(now - prev_tick) < 250000000ull)
			return;

		std::lock_guard lock(s_clock_mutex);
		const u64 locked_prev = s_clock_last_tick.load(std::memory_order_relaxed);
		if (locked_prev != 0 && armTicksToNs(now - locked_prev) < 250000000ull)
			return;
		s_clock_last_tick.store(now, std::memory_order_relaxed);

		if (!s_clock_opened)
			OpenClock();
		if (!s_clock_ok)
		{
			s_cached_clock_mhz.store(0, std::memory_order_relaxed);
			s_clock_polled_once.store(true, std::memory_order_release);
			return;
		}

		u32 hz = 0;
		const Result rc = s_clock_use_pcv ? pcvGetClockRate(PcvModule_CpuBus, &hz) : clkrstGetClockRate(&s_clock_session, &hz);
		const u32 mhz = R_SUCCEEDED(rc) ? (hz + 500000) / 1000000 : 0;
		s_cached_clock_mhz.store(mhz, std::memory_order_relaxed);
		s_clock_polled_once.store(true, std::memory_order_release);
	}

	u32 GetCPUClockMHz()
	{
		if (!s_clock_polled_once.load(std::memory_order_acquire)) [[unlikely]]
			PollCPUClockOnHelperThread();
		return s_cached_clock_mhz.load(std::memory_order_relaxed);
	}

	void Shutdown()
	{
		std::lock_guard lock(s_clock_mutex);
		if (s_clock_ok)
		{
			if (s_clock_use_pcv)
			{
				pcvExit();
			}
			else
			{
				clkrstCloseSession(&s_clock_session);
				clkrstExit();
			}
		}
		s_clock_ok = false;
		s_cached_clock_mhz.store(0, std::memory_order_relaxed);
		s_clock_polled_once.store(true, std::memory_order_release);
		// Leave s_clock_opened set: nothing reopens the service after this.
	}
} // namespace HorizonSystemInfo
