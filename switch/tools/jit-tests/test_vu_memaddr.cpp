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

	struct VuMemState
	{
		State base;
		alignas(16) std::uint8_t mem[16384];
	} vuState = {};

	for (size_t i = 0; i < sizeof(vuState.mem); ++i)
		vuState.mem[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xffu);

	// Verify direct [x4, #byteOffset] addressing across VU1's full 16 KB span,
	// including LDRH above the 8190-byte 16-bit scaled immediate limit.
	const auto highQword = VuMemoryAddress::constantOffset(true, 0x3ff, 0, 0).value();   // 16368
	const auto highLaneW = VuMemoryAddress::constantOffset(true, 0x3ff, 0, 12).value();  // 16380
	const auto lowHalfW  = VuMemoryAddress::constantOffset(true, 0x1ff, 0, 12).value();  // 8188

	const u32 ywQword = *VuMemoryAddress::constantOffset(true, 0x3fe, 0, 0); // 16352
	Jit memOps([=] {
		armAsm->Add(a64::x4, RSTATE_CPU, offsetof(VuMemState, mem));
		armAsm->Ldr(a64::q0, a64::MemOperand(a64::x4, highQword));
		armAsm->Ldr(a64::s1, a64::MemOperand(a64::x4, highLaneW));
		armAsm->Ldrh(a64::w0, a64::MemOperand(a64::x4, lowHalfW));
		armAsm->Ldrh(a64::w1, a64::MemOperand(a64::x4, highLaneW));
		armAsm->Str(a64::w2, a64::MemOperand(a64::x4, highLaneW));
		armAsm->Ldrh(a64::w3, a64::MemOperand(a64::x4, highLaneW));

		// Masked .yw store sequence (Y at +4, W at +12, preserving X and Z):
		armAsm->Add(a64::x16, a64::x4, ywQword + 4);
		armAsm->St1(a64::q2.V4S(), 1, a64::MemOperand(a64::x16));
		armAsm->Add(a64::x16, a64::x16, 8);
		armAsm->St1(a64::q2.V4S(), 3, a64::MemOperand(a64::x16));
		armAsm->Ldr(a64::q3, a64::MemOperand(a64::x4, ywQword));
	});

	u32 origYw[4] = {};
	std::memcpy(origYw, vuState.mem + ywQword, 16);

	Io memIo = {};
	memIo.win[2] = 0x1234beefu;
	memIo.vin[2][0] = 0x11111111u;
	memIo.vin[2][1] = 0x22222222u;
	memIo.vin[2][2] = 0x33333333u;
	memIo.vin[2][3] = 0x44444444u;
	memOps.run(memIo, vuState.base);

	u32 expQ[4] = {};
	u32 expS = 0;
	std::uint16_t expLowH = 0, expHighH = 0;
	std::memcpy(expQ, vuState.mem + highQword, 16);
	std::memcpy(&expLowH, vuState.mem + lowHalfW, 2);
	// Recompute original bytes at highLaneW from formula:
	const std::uint8_t b0 = static_cast<std::uint8_t>((highLaneW * 131u + 17u) & 0xffu);
	const std::uint8_t b1 = static_cast<std::uint8_t>(((highLaneW + 1) * 131u + 17u) & 0xffu);
	const std::uint8_t b2 = static_cast<std::uint8_t>(((highLaneW + 2) * 131u + 17u) & 0xffu);
	const std::uint8_t b3 = static_cast<std::uint8_t>(((highLaneW + 3) * 131u + 17u) & 0xffu);
	expS = static_cast<u32>(b0) | (static_cast<u32>(b1) << 8) | (static_cast<u32>(b2) << 16) | (static_cast<u32>(b3) << 24);
	expHighH = static_cast<std::uint16_t>(b0 | (b1 << 8));

	if (memIo.vout[0][0] != expQ[0] || memIo.vout[0][1] != expQ[1] || memIo.vout[0][2] != expQ[2] ||
		memIo.vout[0][3] != expS || memIo.vout[1][0] != expS || memIo.wout[0] != expLowH ||
		memIo.wout[1] != expHighH || memIo.wout[3] != 0xbeefu ||
		memIo.vout[3][0] != origYw[0] || memIo.vout[3][1] != 0x22222222u ||
		memIo.vout[3][2] != origYw[2] || memIo.vout[3][3] != 0x44444444u)
	{
		std::printf("Direct [x4, #offset] load/store mismatch!\n");
		return 1;
	}

	return 0;
}
