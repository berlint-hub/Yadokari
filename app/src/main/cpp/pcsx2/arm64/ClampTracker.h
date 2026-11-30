// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Tracks which host vector registers hold a value that is already clamped to [-FLT_MAX, FLT_MAX] in every lane,
// by reading the A64 instructions that were actually emitted. microVU uses it to skip a clamp of a register
// that nothing has written since it was clamped, or a range-preserving MOV/DUP/INS/AND/BIC/FABS/FNEG transform
// (or a self-EOR that produces zero): with
// "extra" VU clamping about a third of the clamps in GT4's VU1 code were of that kind.
//
// Everything is conservative: an instruction that may write a vector register clears it, and unconditional
// control flow clears everything (code after it is only reached through a label, which microVU treats as a
// barrier anyway, or it is data such as a literal pool).

#pragma once

#include <cstdint>

namespace ClampTracker
{
	// Bit r of the mask: v<r> is known to be clamped in every lane. Returns the mask after `insn`.
	inline uint32_t Apply(uint32_t insn, uint32_t mask)
	{
		// B, BL
		if ((insn & 0x7C000000u) == 0x14000000u)
			return 0;
		// BR, BLR, RET and the other unconditional branch (register) forms
		if ((insn & 0xFE000000u) == 0xD6000000u)
			return 0;
		// SVC, HVC, SMC, BRK, HLT, DCPS
		if ((insn & 0xFF000000u) == 0xD4000000u)
			return 0;

		const uint32_t rd = insn & 31;

		// Data processing (immediate) and data processing (register) only write general registers.
		if ((insn & 0x1C000000u) == 0x10000000u || (insn & 0x0E000000u) == 0x0A000000u)
			return mask;

		// Conditional branches, system instructions (MRS writes a general register; MSR FPCR does not change
		// register contents), hints, barriers.
		if ((insn & 0x1C000000u) == 0x14000000u)
			return mask;

		// Loads and stores (scalar, pair, literal, and LD1-LD4/ST1-ST4 structures).
		if ((insn & 0x0A000000u) == 0x08000000u)
		{
			// V == 0: general-purpose register loads, stores, atomics, and prefetches never write V registers.
			if ((insn & 0x04000000u) == 0)
				return mask;

			// NEON multi/single structure load/store (LD1-LD4 / ST1-ST4).
			if ((insn & 0x3E000000u) == 0x0C000000u)
			{
				if ((insn & 0x00400000u) == 0) // ST1-ST4
					return mask;
				uint32_t clear = 0;
				for (uint32_t i = 0; i < 4; i++)
					clear |= 1u << ((rd + i) & 31);
				return mask & ~clear;
			}

			// Scalar/vector pair load/store (LDP/STP/LDNP/STNP).
			if ((insn & 0x3A000000u) == 0x28000000u)
			{
				if ((insn & 0x00400000u) == 0) // STP/STNP
					return mask;
				const uint32_t rt2 = (insn >> 10) & 31;
				return mask & ~((1u << rd) | (1u << rt2));
			}

			// Literal load (LDR S/D/Q literal).
			if ((insn & 0x3F000000u) == 0x1C000000u)
				return mask & ~(1u << rd);

			// Single register LDR/STR (immediate, register, pre/post-index, unscaled): bit 22 is L (1 = LDR, 0 = STR).
			if ((insn & 0x3A000000u) == 0x38000000u)
				return (insn & 0x00400000u) ? (mask & ~(1u << rd)) : mask;

			// Conservative fallback for any unrecognised encoding in the load/store space.
			uint32_t clear = 1u << ((insn >> 10) & 31);
			for (uint32_t i = 0; i < 4; i++)
				clear |= 1u << ((rd + i) & 31);
			return mask & ~clear;
		}

		// SIMD and floating point data processing.
		if ((insn & 0x0E000000u) == 0x0E000000u)
		{
			const uint32_t rn = (insn >> 5) & 31;
			const uint32_t rm = (insn >> 16) & 31;

			// Scalar FP compares (FCMP/FCMPE/FCCMP/FCCMPE) write NZCV only, never a vector register.
			if ((insn & 0x5F203C00u) == 0x1E202000u || (insn & 0x5F200C00u) == 0x1E200400u)
				return mask;

			// Scalar FP <-> GPR conversions/moves (FMOV Wd, Sn; FCVTZS Wd, Sn; etc.):
			// opcode[2:0] in {2, 3, 7} (SCVTF, UCVTF, FMOV Vd, Wn/Xn) writes Vd; all others write a GPR.
			if ((insn & 0x5F20FC00u) == 0x1E200000u)
			{
				const uint32_t opc = (insn >> 16) & 7;
				if (opc != 2 && opc != 3 && opc != 7)
					return mask;
				return mask & ~(1u << rd);
			}

			// UMOV / SMOV write a GPR, never a vector register.
			if ((insn & 0xBFE0EC00u) == 0x0E002C00u)
				return mask;

			// MOV Vd.<8B|16B>, Vn (ORR Vd, Vn, Vn): a copy (the 8B form zeroes the upper half).
			if ((insn & 0xBFE0FC00u) == 0x0EA01C00u && rm == rn)
				return (mask & (1u << rn)) ? (mask | (1u << rd)) : (mask & ~(1u << rd));

			// DUP Vd.<2S|4S|2D>, Vn.<S|D>[i]: 32-bit/64-bit element broadcast (64-bit form zeroes the upper half).
			// Byte/halfword DUP is intentionally excluded because replicating part of a finite float can form NaN.
			const uint32_t copy_imm5 = (insn >> 16) & 31;
			if ((insn & 0xBFE0FC00u) == 0x0E000400u && copy_imm5 != 0 && (copy_imm5 & 3) == 0)
				return (mask & (1u << rn)) ? (mask | (1u << rd)) : (mask & ~(1u << rd));

			// INS Vd.<4S|2D>[i], Vn.<4S|2D>[j]: if both vectors were clamped, replacing a 32-bit or 64-bit
			// lane preserves the range (and non-denormal property under FZ) of every lane.
			if ((insn & 0xFFE08400u) == 0x6E000400u && copy_imm5 != 0 && (copy_imm5 & 3) == 0)
				return ((mask & (1u << rn)) && (mask & (1u << rd))) ? mask : (mask & ~(1u << rd));

			// EXT Vd.<8B|16B>, Vn.<8B|16B>, Vm.<8B|16B>, #imm4 at a 4-byte boundary copies whole FP32 lanes.
			if ((insn & 0xBFE08400u) == 0x2E000000u)
			{
				const uint32_t imm4 = (insn >> 11) & 15;
				if ((imm4 & 3) == 0)
				{
					const bool ok = (mask & (1u << rn)) && (imm4 == 0 || (mask & (1u << rm)));
					return ok ? (mask | (1u << rd)) : (mask & ~(1u << rd));
				}
			}

			// REV64 Vd.<2S|4S>, Vn.<2S|4S>: swaps adjacent 32-bit float lanes.
			if ((insn & 0xBFFFFC00u) == 0x0EA00800u)
				return (mask & (1u << rn)) ? (mask | (1u << rd)) : (mask & ~(1u << rd));

			// UZP1/UZP2/TRN1/TRN2/ZIP1/ZIP2 on .2S/.4S/.2D permute whole 32-bit/64-bit lanes.
			if ((insn & 0xBF208C00u) == 0x0E000800u)
			{
				const uint32_t size = (insn >> 22) & 3;
				const uint32_t perm_op = (insn >> 12) & 7;
				if (size >= 2 && (perm_op & 3) != 0)
					return ((mask & (1u << rn)) && (mask & (1u << rm))) ? (mask | (1u << rd)) : (mask & ~(1u << rd));
			}

			// EOR Vd, Vn, Vn is all zero, which is clamped irrespective of the input.
			const uint32_t logical_op = insn & 0xBFE0FC00u;
			if (logical_op == 0x2E201C00u && rn == rm)
				return mask | (1u << rd);

			// BIC Vd.<2S|4S>, #0x80, LSL #24 clears only the FP32 sign bit in each lane, preserving
			// finite range and never creating a denormal from a normal input when FPCR.FZ is set.
			if ((insn & 0xBFFFFFE0u) == 0x2F047400u)
				return mask & (1u << rd) ? mask : (mask & ~(1u << rd));

			// MOVI Vd.<T>, #0 writes +0.0f to every lane.
			if ((insn & 0x9FF80400u) == 0x0F000400u && (insn & 0x000703E0u) == 0)
			{
				const uint32_t op = (insn >> 29) & 1;
				const uint32_t cmode = (insn >> 12) & 15;
				if ((op == 0 && (cmode & 1) == 0 && cmode != 14) || (op == 0 && cmode == 14) || (op == 1 && cmode == 14))
					return mask | (1u << rd);
			}

			// FMOV Vd.<2S|4S>, #imm8 (op=0, cmode=1111, o2=0): every encodable FP32 immediate is a normal
			// finite float in [-31.0f, -0.125f] U [0.125f, 31.0f] (.2S zeroes the upper 64 bits).
			if ((insn & 0xBFF8FC00u) == 0x0F00F400u)
				return mask | (1u << rd);

			// SMAX/SMIN Vd.<2S|4S>, Vn.<2S|4S>, Vm.<2S|4S>: each 32-bit lane is copied unchanged from Vn or Vm
			// (.2S zeroes the upper 64 bits), preserving finite non-denormal FP32 values when both inputs are clamped.
			if ((insn & 0xBFE0F400u) == 0x0EA06400u)
				return ((mask & (1u << rn)) && (mask & (1u << rm))) ? (mask | (1u << rd)) : (mask & ~(1u << rd));

			// FABS/FNEG Vd.<2S|4S>, Vn.<2S|4S>: these preserve finite values in
			// [-FLT_MAX, FLT_MAX]. Restrict to FP32 so half/double operations are not
			// mistaken for range-preserving transforms of the VU's single-precision values.
			const uint32_t fp_misc = insn & 0xBF3FFC00u;
			if ((insn & 0x00400000u) == 0 &&
				(fp_misc == 0x0E20F800u || fp_misc == 0x2E20F800u))
				return (mask & (1u << rn)) ? (mask | (1u << rd)) : (mask & ~(1u << rd));

			return mask & ~(1u << rd);
		}

		// Anything not recognised above (reserved/unallocated space, SVE): know nothing.
		return 0;
	}
} // namespace ClampTracker
