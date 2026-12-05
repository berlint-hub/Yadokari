// SPDX-FileCopyrightText: 2026 ARMSX2-NX contributors
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "vixl/aarch64/macro-assembler-aarch64.h"

#include <cstdint>

namespace EEBranchEmit
{
// Emit a one-instruction 64-bit zero test when comparing against a known zero.
// The caller supplies an X register and decides whether equality branches to target.
inline bool TryEmitZeroCompareBranch(vixl::aarch64::MacroAssembler& masm,
	const vixl::aarch64::Register& value, std::uint64_t compare, bool branch_if_equal,
	vixl::aarch64::Label* target)
{
	if (compare != 0)
		return false;

	if (branch_if_equal)
		masm.Cbz(value, target);
	else
		masm.Cbnz(value, target);

	return true;
}

// TBZ/TBNZ have a +/-32 KiB branch range. Use only for a nearby target; the EE
// sign-branch recompiler targets the local alternate delay-slot path.
inline void EmitSignBitBranch(vixl::aarch64::MacroAssembler& masm,
	const vixl::aarch64::Register& value, bool branch_if_negative,
	vixl::aarch64::Label* target)
{
	if (branch_if_negative)
		masm.Tbnz(value, 63, target);
	else
		masm.Tbz(value, 63, target);
}
} // namespace EEBranchEmit
