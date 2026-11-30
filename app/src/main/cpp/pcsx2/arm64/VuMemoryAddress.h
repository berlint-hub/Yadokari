// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
#pragma once

#include <cstdint>
#include <optional>

namespace VuMemoryAddress
{
// Returns the byte offset into VU memory for an address known at compile time.
// VU0 addresses in the shared VU1 register window need the dynamic wait/translation path.
constexpr std::optional<std::uint32_t> constantOffset(bool vu1, std::uint16_t vi, std::int32_t immediate,
	std::uint32_t laneOffset)
{
	const std::uint32_t address = static_cast<std::uint32_t>(vi) + static_cast<std::uint32_t>(immediate);
	if (vu1)
		return ((address & 0x3ffu) << 4) + laneOffset;

	if (address & 0x400u)
		return std::nullopt;

	return ((address & 0xffu) << 4) + laneOffset;
}

struct VfPairAnchor
{
	std::int64_t anchorDisp;
	std::int32_t addCost;
};

// Chooses a base displacement from RSTATE_CPU so every adjacent Q-register pair (VF[k], VF[k+1])
// for k in [1, 30] has a signed 7-bit scaled LDP/STP immediate in [-1024, +1008].
constexpr VfPairAnchor computeVfPairAnchor(std::int64_t vf0Offset)
{
	if ((vf0Offset & 15) == 0 && vf0Offset >= -1040 && vf0Offset <= 528)
		return {0, 0};

	if (vf0Offset >= 0 && vf0Offset <= 4095)
		return {vf0Offset, 1};

	if ((vf0Offset & 15) == 0 && vf0Offset > 4095)
	{
		const std::int64_t low4k = vf0Offset & ~0xfffLL;
		if (low4k <= (4095LL << 12) && (vf0Offset - low4k) <= 528)
			return {low4k, 1};

		const std::int64_t high4k = (vf0Offset + 0xfffLL) & ~0xfffLL;
		if (high4k <= (4095LL << 12) && (vf0Offset - high4k) >= -1040)
			return {high4k, 1};
	}

	return {vf0Offset, 2};
}
} // namespace VuMemoryAddress
