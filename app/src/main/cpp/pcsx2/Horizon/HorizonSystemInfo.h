// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Host CPU information on the Switch, where cpuinfo cannot identify the processor.

#pragma once

#include "common/Pcsx2Types.h"

namespace HorizonSystemInfo
{
	/// e.g. "NVIDIA Tegra X1+ (Mariko, OLED)". Never empty.
	const char* GetCPUName();

	/// CPU cores of the SoC that run applications (the four Cortex-A57).
	static constexpr u32 CPU_CORES = 4;

	/// Current CPU clock in MHz, or 0 if it cannot be read. Lock-free read of the cached value refreshed on Core 3.
	u32 GetCPUClockMHz();

	/// Polls clkrst/pcv at most every 250 ms from a Core 3 helper thread so GS/EE cores never block on IPC.
	void PollCPUClockOnHelperThread();

	/// Closes the clock service session. Called once before the process exits.
	void Shutdown();
} // namespace HorizonSystemInfo
