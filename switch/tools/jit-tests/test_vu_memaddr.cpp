// Compares compile-time VU memory offsets with the existing dynamic ARM64 address path.
#include "harness.h"
#include "VuMemoryAddress.h"
#include <array>
#include <initializer_list>
#include <random>

static State g_state;

static Jit MakeDynamicAddressJit(bool vu1)
{
	return Jit([=] {
		armAsm->Add(a64::w8, a64::w0, a64::w1);
		if (vu1)
		{
			armAsm->Ubfiz(a64::w0, a64::w8, 4, 10);
			armAsm->Add(a64::w0, a64::w0, a64::w2);
		}
		else
		{
			a64::Label sharedWindow, done;
			armAsm->Tbnz(a64::w8, 10, &sharedWindow);
			armAsm->Ubfiz(a64::w0, a64::w8, 4, 8);
			armAsm->Add(a64::w0, a64::w0, a64::w2);
			armAsm->B(&done);
			armAsm->Bind(&sharedWindow);
			armAsm->Mov(a64::w0, 0xffffffffu);
			armAsm->Bind(&done);
		}
	});
}

int main()
{
	const std::array<u32, 8> bases = {0, 1, 0xff, 0x100, 0x3ff, 0x400, 0x43f, 0xffff};
	const std::array<std::int32_t, 9> immediates = {-1024, -1023, -1, 0, 1, 0x3ff, 0x400, 1023, 1024};
	const std::array<u32, 4> lanes = {0, 4, 8, 12};
	Jit vu0 = MakeDynamicAddressJit(false);
	Jit vu1 = MakeDynamicAddressJit(true);
	std::mt19937 rng(0x51a7u);

	auto check = [&](u32 vi, std::int32_t immediate, u32 lane) {
		for (bool isVU1 : {false, true})
		{
			Io io = {};
			io.win[0] = vi;
			io.win[1] = static_cast<u32>(immediate);
			io.win[2] = lane;
			(isVU1 ? vu1 : vu0).run(io, g_state);
			const u32 dynamic = io.wout[0];
			const auto constant = VuMemoryAddress::constantOffset(isVU1, static_cast<std::uint16_t>(vi), immediate, lane);
			if (constant ? dynamic != *constant : (isVU1 || dynamic != 0xffffffffu))
			{
				std::printf("Mismatch (VU%d, VI=%04x, imm=%d, lane=%u): dynamic=%08x constant=%s%08x\n",
					isVU1 ? 1 : 0, vi, immediate, lane, dynamic,
					constant ? "" : "invalid/", constant.value_or(0));
				return false;
			}
		}
		return true;
	};

	for (u32 vi : bases)
		for (std::int32_t immediate : immediates)
			for (u32 lane : lanes)
				if (!check(vi, immediate, lane))
					return 1;

	for (u32 i = 0; i < 100000; ++i)
	{
		const u32 vi = rng() & 0xffffu;
		const std::int32_t immediate = static_cast<std::int32_t>(rng() % 2049) - 1024;
		const u32 lane = lanes[rng() % lanes.size()];
		if (!check(vi, immediate, lane))
			return 1;
	}

	std::printf("VU constant address offsets matched dynamic ARM64 paths for %zu boundary and 200000 random cases\n",
		bases.size() * immediates.size() * lanes.size() * 2);
	return 0;
}
