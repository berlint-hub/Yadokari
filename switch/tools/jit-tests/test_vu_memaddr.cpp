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

	// Verify computeVfPairAnchor across VU0 (4416 -> 0 ADDs), VU1 (5824 -> 1 ADD), and edge offsets.
	static_assert(VuMemoryAddress::computeVfPairAnchor(528).addCost == 0);
	static_assert(VuMemoryAddress::computeVfPairAnchor(4416).addCost != 0 || 4416 + 30 * 16 <= 1008);
	for (std::int64_t vf0Off : {0LL, 512LL, 528LL, 4416LL, 5824LL, 65536LL, 100000LL})
	{
		const auto anchor = VuMemoryAddress::computeVfPairAnchor(vf0Off);
		const std::int64_t relVf0 = vf0Off - anchor.anchorDisp;
		if ((anchor.anchorDisp == 0) != (anchor.addCost == 0))
		{
			std::printf("Bad addCost for vf0Off=%lld\n", static_cast<long long>(vf0Off));
			return 1;
		}
		for (int vf = 1; vf <= 30; ++vf)
		{
			const std::int64_t disp = relVf0 + vf * 16;
			if ((disp & 15) != 0 || disp < -1024 || disp > 1008)
			{
				std::printf("Out-of-range paired VF disp=%lld for vf0Off=%lld vf=%d\n",
					static_cast<long long>(disp), static_cast<long long>(vf0Off), vf);
				return 1;
			}
		}
	}

	// Verify paired STP + LDP execution on VIXL Simulator at VU1's exact VF[0] offset (5824).
	{
		alignas(16) std::uint8_t rawPack[8192] = {};
		constexpr std::int64_t vf0Off = 5824;
		const auto anchor = VuMemoryAddress::computeVfPairAnchor(vf0Off);
		const std::int64_t relVf0 = vf0Off - anchor.anchorDisp;

		Jit pairStore([=] {
			armAsm->Add(a64::x16, RSTATE_CPU, anchor.anchorDisp);
			armAsm->Stp(a64::q0, a64::q1, a64::MemOperand(a64::x16, relVf0 + 1 * 16));
			armAsm->Stp(a64::q2, a64::q3, a64::MemOperand(a64::x16, relVf0 + 30 * 16));
		});
		Io stIo = {};
		for (int r = 0; r < 4; ++r)
			for (int l = 0; l < 4; ++l)
				stIo.vin[r][l] = 0xa0000000u | (r << 8) | l;
		pairStore.run(stIo, *reinterpret_cast<State*>(rawPack));

		Jit pairLoad([=] {
			armAsm->Add(a64::x16, RSTATE_CPU, anchor.anchorDisp);
			armAsm->Ldp(a64::q4, a64::q5, a64::MemOperand(a64::x16, relVf0 + 1 * 16));
			armAsm->Ldp(a64::q6, a64::q7, a64::MemOperand(a64::x16, relVf0 + 30 * 16));
		});
		Io ldIo = {};
		pairLoad.run(ldIo, *reinterpret_cast<State*>(rawPack));
		for (int r = 0; r < 4; ++r)
		{
			for (int l = 0; l < 4; ++l)
			{
				if (ldIo.vout[4 + r][l] != stIo.vin[r][l])
				{
					std::printf("Paired VF LDP/STP mismatch at r=%d l=%d: got=%08x exp=%08x\n",
						r, l, ldIo.vout[4 + r][l], stIo.vin[r][l]);
					return 1;
				}
			}
		}
	}

	// Verify indexed [base, index] mVUloadRegIndexed / mVUsaveRegIndexed across all 15 xyzw masks (1..15).
	for (int xyzw = 1; xyzw <= 15; ++xyzw)
	{
		constexpr u32 idxByteOffset = 0x2bc0u;
		Jit indexedOp([=] {
			armAsm->Add(a64::x4, RSTATE_CPU, offsetof(VuMemState, mem));
			// Exact mVUloadRegIndexed(q0, x4, x0, xyzw):
			if (xyzw != 4 && xyzw != 2 && xyzw != 1)
			{
				if (xyzw == 8)
					armAsm->Ldr(a64::q0.S(), a64::MemOperand(a64::x4, a64::x0));
				else
					armAsm->Ldr(a64::q0.Q(), a64::MemOperand(a64::x4, a64::x0));
			}
			else
			{
				armAsm->Add(a64::x4, a64::x4, a64::x0);
				const s64 laneOff = (xyzw == 4) ? 4 : ((xyzw == 2) ? 8 : 12);
				armAsm->Ldr(a64::q0.S(), a64::MemOperand(a64::x4, laneOff));
			}

			// Exact mVUsaveRegIndexed(q1, x5, x1, xyzw, /*modXYZW=*/true) (save to [x5, x1]):
			armAsm->Add(a64::x5, RSTATE_CPU, offsetof(VuMemState, mem));
			switch (xyzw)
			{
				case 15: armAsm->Str(a64::q1.Q(), a64::MemOperand(a64::x5, a64::x1)); break;
				case 12: armAsm->Str(a64::q1.D(), a64::MemOperand(a64::x5, a64::x1)); break;
				case 8:  armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5, a64::x1)); break;
				default:
					armAsm->Add(a64::x5, a64::x5, a64::x1);
					switch (xyzw)
					{
						case 5:
							armAsm->Add(a64::x16, a64::x5, 4);
							armAsm->St1(a64::q1.V4S(), 1, a64::MemOperand(a64::x16));
							armAsm->Add(a64::x16, a64::x16, 8);
							armAsm->St1(a64::q1.V4S(), 3, a64::MemOperand(a64::x16));
							break;
						case 6:
							armAsm->Add(a64::x16, a64::x5, 4);
							armAsm->St1(a64::q1.V4S(), 1, a64::MemOperand(a64::x16, 4, a64::PostIndex));
							armAsm->St1(a64::q1.V4S(), 2, a64::MemOperand(a64::x16));
							break;
						case 7:
							armAsm->Add(a64::x16, a64::x5, 4);
							armAsm->St1(a64::q1.V4S(), 1, a64::MemOperand(a64::x16, 4, a64::PostIndex));
							armAsm->St1(a64::q1.V2D(), 1, a64::MemOperand(a64::x16));
							break;
						case 9:
							armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5));
							armAsm->Add(a64::x16, a64::x5, 12);
							armAsm->St1(a64::q1.V4S(), 3, a64::MemOperand(a64::x16));
							break;
						case 10:
							armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5));
							armAsm->Add(a64::x16, a64::x5, 8);
							armAsm->St1(a64::q1.V4S(), 2, a64::MemOperand(a64::x16));
							break;
						case 11:
							armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5));
							armAsm->Add(a64::x16, a64::x5, 8);
							armAsm->St1(a64::q1.V2D(), 1, a64::MemOperand(a64::x16));
							break;
						case 13:
							armAsm->Str(a64::q1.D(), a64::MemOperand(a64::x5));
							armAsm->Add(a64::x16, a64::x5, 12);
							armAsm->St1(a64::q1.V4S(), 3, a64::MemOperand(a64::x16));
							break;
						case 14:
							armAsm->Str(a64::q1.D(), a64::MemOperand(a64::x5));
							armAsm->Add(a64::x16, a64::x5, 8);
							armAsm->St1(a64::q1.V4S(), 2, a64::MemOperand(a64::x16));
							break;
						case 4: armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5, 4)); break;
						case 2: armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5, 8)); break;
						case 1: armAsm->Str(a64::q1.S(), a64::MemOperand(a64::x5, 12)); break;
						case 3:
							armAsm->Add(a64::x16, a64::x5, 8);
							armAsm->St1(a64::q1.V2D(), 1, a64::MemOperand(a64::x16));
							break;
					}
					break;
			}
			armAsm->Add(a64::x5, RSTATE_CPU, offsetof(VuMemState, mem));
			armAsm->Ldr(a64::q2.Q(), a64::MemOperand(a64::x5, a64::x1));
		});

		const u32 saveOff = 0x1800u + static_cast<u32>(xyzw) * 16u;
		u32 srcWords[4] = {}, dstBefore[4] = {};
		std::memcpy(srcWords, vuState.mem + idxByteOffset, 16);
		std::memcpy(dstBefore, vuState.mem + saveOff, 16);

		Io idxIo = {};
		idxIo.win[0] = idxByteOffset;
		idxIo.win[1] = saveOff;
		const bool singleScalar = (xyzw == 8 || xyzw == 4 || xyzw == 2 || xyzw == 1);
		const int scalarIdx = (xyzw == 8) ? 0 : ((xyzw == 4) ? 1 : ((xyzw == 2) ? 2 : 3));
		for (int l = 0; l < 4; ++l)
		{
			idxIo.vin[0][l] = 0xdead0000u | l;
			// When modXYZW == true and singleScalar, microVU allocReg places the selected lane in lane 0 (S):
			idxIo.vin[1][l] = singleScalar ? (0xcafe1000u | scalarIdx) : (0xcafe1000u | l);
		}
		indexedOp.run(idxIo, vuState.base);

		for (int l = 0; l < 4; ++l)
		{
			const u32 expLoad = singleScalar ? ((l == 0) ? srcWords[scalarIdx] : 0u) : srcWords[l];
			const bool sel = (xyzw & (1 << (3 - l))) != 0;
			const u32 expSave = sel ? (0xcafe1000u | l) : dstBefore[l];
			if (idxIo.vout[0][l] != expLoad || idxIo.vout[2][l] != expSave)
			{
				std::printf("Indexed load/save mismatch for xyzw=%d lane=%d: load=%08x/%08x save=%08x/%08x\n",
					xyzw, l, idxIo.vout[0][l], expLoad, idxIo.vout[2][l], expSave);
				return 1;
			}
		}
	}

	std::printf("Paired VF anchor/LDP/STP and indexed VU load/save verified across all 15 xyzw masks\n");
	return 0;
}
