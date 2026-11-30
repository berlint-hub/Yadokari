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
} // namespace VuMemoryAddress
