// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <cstdint>

namespace HorizonCores
{
	struct CoreMaskPlan
	{
		std::uint64_t effective_allowed_mask;
		std::uint32_t helper_mask;
		int helper_preferred_core;
	};

	// Pure helper (exposed for host unit tests as well):
	// Given the process's kernel-granted core mask (e.g. 0xF for cores 0-3 or 0x7 for cores 0-2)
	// and whether 4-core mode is enabled:
	// - When use_four_cores is true and >= 4 cores are granted (0xF):
	//     Core 0 = EE/IOP, Core 1 = VU1, Core 2 = GS (all 3 completely isolated),
	//     Core 3 (0x8) = Audio + all secondary/background threads exclusively.
	// - When use_four_cores is false (3-core mode) or only 3 cores are granted (0x7):
	//     Limits effective_allowed_mask to the first 3 cores (0x7) and places helper/audio
	//     threads on the 3rd core (0x4, Core 2), leaving Core 3 untouched.
	constexpr CoreMaskPlan ComputeCoreMaskPlan(std::uint64_t allowed_mask, bool use_four_cores)
	{
		if (allowed_mask == 0)
			allowed_mask = 0x7;

		int cores[4] = {-1, -1, -1, -1};
		int count = 0;
		for (int c = 0; c < 4; ++c)
		{
			if (allowed_mask & (1ull << c))
				cores[count++] = c;
		}

		if (count >= 4 && use_four_cores)
		{
			const std::uint32_t helper = 1u << cores[3];
			return {allowed_mask, helper, cores[3]};
		}

		if (count >= 3)
		{
			const std::uint64_t eff = (1ull << cores[0]) | (1ull << cores[1]) | (1ull << cores[2]);
			const std::uint32_t helper = 1u << cores[2];
			return {eff, helper, cores[2]};
		}

		if (count == 2)
		{
			const std::uint64_t eff = (1ull << cores[0]) | (1ull << cores[1]);
			const std::uint32_t helper = 1u << cores[1];
			return {eff, helper, cores[1]};
		}

		return {allowed_mask, 0u, (count == 1) ? cores[0] : -1};
	}

#ifdef __SWITCH__
	// Call first thing in main(), before any thread is created.
	void Initialize();

	// Raw kernel-granted core mask (InfoType_CoreMask), e.g. 0x7 or 0xF.
	std::uint64_t GetAllowedCoreMask();

	// Effective allowed core mask respecting the 4-core mode setting (0xF vs 0x7).
	std::uint64_t GetEffectiveAllowedCoreMask();

	// Core mask helper and audio threads are pinned to (0x8 in 4-core mode, 0x4 in 3-core mode).
	std::uint32_t GetHelperCoreMask();

	// Preferred core index for helper and audio threads (3 in 4-core mode, 2 in 3-core mode).
	int GetHelperCoreIndex();

	// True when the launcher NPDM grants at least 4 CPU cores (e.g. Title Override / 4-core forwarder).
	bool HasFourthCoreAccess();

	// Current setting state ([Horizon] UseFourCores).
	bool IsFourCoreModeEnabled();

	// True when both UseFourCores is enabled and the process has access to Core 3.
	bool IsFourCoreModeActive();

	// Updates the 4-core mode setting and live-migrates all active audio/helper threads
	// (without disturbing dedicated EE/VU1/GS threads). Returns true if effective masks changed.
	bool SetFourCoreModeEnabled(bool enabled);

	// Marks/unmarks a pthread as a dedicated emulation thread (EE/VU1/GS) so live helper
	// re-pinning and auxiliary CPU usage accounting exclude it.
	void SetDedicatedEmuThread(void* native_pthread, bool dedicated);

	// Cumulative CPU time in microseconds across all non-emu helper & audio threads.
	std::uint64_t GetHelperThreadsCPUTimeUs();
#endif
} // namespace HorizonCores
