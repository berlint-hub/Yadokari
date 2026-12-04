// EE BEQ/BNE comparisons against a block-constant zero use CBZ/CBNZ instead of CMP+B.
#include "EEBranchEmit.h"
#include "harness.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>

static State g_state{};

static std::unique_ptr<Jit> build(bool optimized, bool branch_if_equal, u64 compare)
{
	return std::make_unique<Jit>([=] {
		// win[0..1] contain a full 64-bit GPR value, including nonzero upper halves.
		armAsm->Ldr(a64::x9, a64::MemOperand(a64::x28, offsetof(Io, win)));

		a64::Label taken, done;
		bool emitted = false;
		if (optimized)
			emitted = EEBranchEmit::TryEmitZeroCompareBranch(*armAsm, a64::x9, compare, branch_if_equal, &taken);

		if (!emitted)
		{
			armAsm->Cmp(a64::x9, compare);
			armAsm->B(&taken, branch_if_equal ? a64::Condition::eq : a64::Condition::ne);
		}

		armAsm->Mov(a64::w2, 0);
		armAsm->B(&done);
		armAsm->Bind(&taken);
		armAsm->Mov(a64::w2, 1);
		armAsm->Bind(&done);
	});
}

static bool verify(bool branch_if_equal, u64 compare, u64 value,
	const Jit& baseline, const Jit& optimized)
{
	Io io{};
	io.win[0] = static_cast<u32>(value);
	io.win[1] = static_cast<u32>(value >> 32);
	optimized.run(io, g_state);

	const bool expected = branch_if_equal ? value == compare : value != compare;
	if (io.wout[2] != static_cast<u32>(expected))
	{
		std::printf("Optimized branch mismatch: equal=%d compare=%016llx value=%016llx got=%u expected=%u\n",
			branch_if_equal, static_cast<unsigned long long>(compare), static_cast<unsigned long long>(value),
			io.wout[2], static_cast<unsigned>(expected));
		return false;
	}

	io = {};
	io.win[0] = static_cast<u32>(value);
	io.win[1] = static_cast<u32>(value >> 32);
	baseline.run(io, g_state);
	if (io.wout[2] != static_cast<u32>(expected))
	{
		std::printf("Baseline branch mismatch: equal=%d compare=%016llx value=%016llx got=%u expected=%u\n",
			branch_if_equal, static_cast<unsigned long long>(compare), static_cast<unsigned long long>(value),
			io.wout[2], static_cast<unsigned>(expected));
		return false;
	}

	return true;
}

int main()
{
	constexpr u64 zero = 0;
	constexpr u64 nonzero = 1;
	constexpr int random_cases = 100000;
	const std::array<u64, 12> edge_values = {
		0,
		1,
		2,
		0xffffffffULL,
		0x100000000ULL,
		0x100000001ULL,
		0x7fffffffffffffffULL,
		0x8000000000000000ULL,
		0xffffffff00000000ULL,
		0xffffffffffffffffULL,
		0x0000000100000000ULL,
		0x0000000080000000ULL,
	};

	for (bool branch_if_equal : {false, true})
	{
		auto baseline_zero = build(false, branch_if_equal, zero);
		auto optimized_zero = build(true, branch_if_equal, zero);
		if (baseline_zero->insns != optimized_zero->insns + 1)
		{
			std::printf("Zero branch did not save exactly one instruction: baseline=%zu optimized=%zu\n",
				baseline_zero->insns, optimized_zero->insns);
			return 1;
		}

		auto baseline_nonzero = build(false, branch_if_equal, nonzero);
		auto fallback_nonzero = build(true, branch_if_equal, nonzero);
		if (baseline_nonzero->insns != fallback_nonzero->insns)
		{
			std::printf("Nonzero compare unexpectedly changed code size: baseline=%zu fallback=%zu\n",
				baseline_nonzero->insns, fallback_nonzero->insns);
			return 1;
		}

		for (u64 value : edge_values)
		{
			if (!verify(branch_if_equal, zero, value, *baseline_zero, *optimized_zero) ||
				!verify(branch_if_equal, nonzero, value, *baseline_nonzero, *fallback_nonzero))
				return 1;
		}

		std::mt19937_64 rng(branch_if_equal ? 0xBEEFULL : 0xBEE0ULL);
		for (int i = 0; i < random_cases; i++)
		{
			const u64 value = rng();
			if (!verify(branch_if_equal, zero, value, *baseline_zero, *optimized_zero) ||
				!verify(branch_if_equal, nonzero, value, *baseline_nonzero, *fallback_nonzero))
				return 1;
		}
	}

	std::printf("BEQ/BNE zero-constant branches matched 200000 random 64-bit values plus edge cases; CBZ/CBNZ saves one instruction\n");
	return 0;
}
