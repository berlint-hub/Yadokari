// EE BLTZ/BGEZ placeholder branches use TBZ/TBNZ on the full 64-bit GPR sign bit.
#include "EEBranchEmit.h"
#include "harness.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>

static State g_state{};

enum class SourceKind
{
	Register,
	Xmm,
	Memory,
};

static std::unique_ptr<Jit> Build(bool optimized, bool ltz, SourceKind source, int filler_nops = 0)
{
	return std::make_unique<Jit>([=] {
		// recSetBranchL branches to its placeholder on the inverse of the EE branch condition.
		const bool branch_if_negative = !ltz;
		a64::Label matched, done;
		const auto emitBranch = [&](const a64::Register& value) {
			if (optimized)
				EEBranchEmit::EmitSignBitBranch(*armAsm, value, branch_if_negative, &matched);
			else
			{
				armAsm->Cmp(value, 0);
				armAsm->B(&matched, branch_if_negative ? a64::Condition::lt : a64::Condition::ge);
			}
		};

		if (source == SourceKind::Memory)
		{
			// Match armLoad64's X4 scratch destination and emit the branch directly from it.
			armAsm->Ldr(a64::x4, a64::MemOperand(a64::x28, offsetof(Io, win)));
			emitBranch(a64::x4);
		}
		else
		{
			armAsm->Ldr(a64::x9, a64::MemOperand(a64::x28, offsetof(Io, win)));
			if (source == SourceKind::Xmm)
			{
				// Match the production XMM-held EE GPR path, which moves its D value to an X register.
				armAsm->Fmov(a64::d0, a64::x9);
				armAsm->Fmov(a64::x9, a64::d0);
			}
			emitBranch(a64::x9);
		}

		for (int i = 0; i < filler_nops; ++i)
			armAsm->Nop();

		armAsm->Mov(a64::w2, 0);
		armAsm->B(&done);
		armAsm->Bind(&matched);
		armAsm->Mov(a64::w2, 1);
		armAsm->Bind(&done);
	});
}

static bool Verify(bool ltz, SourceKind source, u64 value,
	const Jit& baseline, const Jit& optimized)
{
	const bool negative = (value >> 63) != 0;
	const u32 expected = static_cast<u32>(ltz ? !negative : negative);

	Io io{};
	io.win[0] = static_cast<u32>(value);
	io.win[1] = static_cast<u32>(value >> 32);
	optimized.run(io, g_state);
	if (io.wout[2] != expected)
	{
		std::printf("Optimized placeholder branch mismatch: ltz=%d source=%d value=%016llx got=%u expected=%u\n",
			ltz, static_cast<int>(source), static_cast<unsigned long long>(value), io.wout[2], expected);
		return false;
	}

	io = {};
	io.win[0] = static_cast<u32>(value);
	io.win[1] = static_cast<u32>(value >> 32);
	baseline.run(io, g_state);
	if (io.wout[2] != expected)
	{
		std::printf("Baseline placeholder branch mismatch: ltz=%d source=%d value=%016llx got=%u expected=%u\n",
			ltz, static_cast<int>(source), static_cast<unsigned long long>(value), io.wout[2], expected);
		return false;
	}

	return true;
}

int main()
{
	const std::array<u64, 12> edge_values = {
		0,
		1,
		0x7fffffffffffffffULL,
		0x8000000000000000ULL,
		0x8000000000000001ULL,
		0xffffffffffffffffULL,
		0xffffffff00000000ULL,
		0x0000000080000000ULL,
		0x0000000100000000ULL,
		0xffffffffffff0000ULL,
		0x00000000ffffffffULL,
		0xaaaaaaaa55555555ULL,
	};
	constexpr int random_cases = 100000;
	constexpr int near_range_nops = 8000;
	const std::array<SourceKind, 3> sources = {SourceKind::Register, SourceKind::Xmm, SourceKind::Memory};

	for (bool ltz : {false, true})
	{
		for (SourceKind source : sources)
		{
			auto baseline = Build(false, ltz, source);
			auto optimized = Build(true, ltz, source);
			if (baseline->insns != optimized->insns + 1)
			{
				std::printf("Sign branch did not save one instruction: ltz=%d source=%d baseline=%zu optimized=%zu\n",
					ltz, static_cast<int>(source), baseline->insns, optimized->insns);
				return 1;
			}

			for (u64 value : edge_values)
				if (!Verify(ltz, source, value, *baseline, *optimized))
					return 1;

			std::mt19937_64 rng((ltz ? 0xB17B17ULL : 0xB17B16ULL) + static_cast<unsigned>(source));
			for (int i = 0; i < random_cases; ++i)
			{
				if (!Verify(ltz, source, rng(), *baseline, *optimized))
					return 1;
			}
		}
	}

	// One EE delay-slot instruction cannot approach this code size; stress a local
	// target at roughly 32 KiB to catch accidental use beyond TBZ/TBNZ's range.
	for (bool ltz : {false, true})
	{
		auto nearRange = Build(true, ltz, SourceKind::Register, near_range_nops);
		for (u64 value : edge_values)
		{
			Io io{};
			io.win[0] = static_cast<u32>(value);
			io.win[1] = static_cast<u32>(value >> 32);
			nearRange->run(io, g_state);
			const bool negative = (value >> 63) != 0;
			const u32 expected = static_cast<u32>(ltz ? !negative : negative);
			if (io.wout[2] != expected)
			{
				std::printf("Near-range branch mismatch: ltz=%d value=%016llx got=%u expected=%u\n",
					ltz, static_cast<unsigned long long>(value), io.wout[2], expected);
				return 1;
			}
		}
	}

	std::printf("EE placeholder branches matched 600000 random 64-bit values plus edge cases across register, XMM, and memory-load sources; near-range labels verified; TBZ/TBNZ saves one instruction\n");
	return 0;
}
