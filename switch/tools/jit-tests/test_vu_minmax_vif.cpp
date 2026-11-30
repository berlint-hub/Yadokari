// Verifies exact integer-domain PS2 VU/FPU MAX/MINI (4-insn general + 1-insn VF00 fast-path)
// and ARM64 newVif paired V4-32 LDP/STP + srcIndirect/dstIndirect rebasing + MaskRow/MaskCol LDP.
#include "harness.h"
#include <array>
#include <random>
#include <vector>

using s32 = int32_t;
static State g_state;

// Exact reference implementation from pcsx2/VUops.cpp and pcsx2/FPU.cpp.
static u32 ref_fp_max(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0)
		? std::min<s32>(a, b)
		: std::max<s32>(a, b);
}

static u32 ref_fp_min(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0)
		? std::max<s32>(a, b)
		: std::min<s32>(a, b);
}

static bool TestVuAndFpuMinMax()
{
	// q0 = MIN_MAX_PS(q0, q1, max), q2 = MIN_MAX_PS(q0_orig, q1, min)
	// s3 = MIN_MAX_SS(s0_orig, s1, max), s4 = MIN_MAX_SS(s0_orig, s1, min)
	// q5 = VF00 fast-path Smax(q0_orig, +1.0f), q6 = VF00 fast-path Smin(q0_orig, +1.0f)
	// q7 = VF00 fast-path Smax(0.0f, q1),       q1 = VF00 fast-path Smin(0.0f, q1)
	Jit j([&] {
		// Save original q0 in q20:
		armAsm->Mov(a64::q20.V16B(), a64::q0.V16B());

		// General 4-insn vector MAX (q0, q1 -> q0):
		armAsm->Smax(a64::q30.V4S(), a64::q20.V4S(), a64::q1.V4S());
		armAsm->Smin(a64::q31.V4S(), a64::q20.V4S(), a64::q1.V4S());
		armAsm->Cmlt(a64::q0.V4S(), a64::q30.V4S(), 0);
		armAsm->Bsl(a64::q0.V16B(), a64::q31.V16B(), a64::q30.V16B());

		// General 4-insn vector MINI (q20, q1 -> q2):
		armAsm->Smax(a64::q30.V4S(), a64::q20.V4S(), a64::q1.V4S());
		armAsm->Smin(a64::q31.V4S(), a64::q20.V4S(), a64::q1.V4S());
		armAsm->Cmlt(a64::q2.V4S(), a64::q30.V4S(), 0);
		armAsm->Bsl(a64::q2.V16B(), a64::q30.V16B(), a64::q31.V16B());

		// Scalar 4-insn .2S/.8B MAX (s20, s1 -> s3, preserving upper lanes of q3 in MIN_MAX_SS via Ins or zeroing in FPU):
		armAsm->Smax(a64::q30.V2S(), a64::q20.V2S(), a64::q1.V2S());
		armAsm->Smin(a64::q31.V2S(), a64::q20.V2S(), a64::q1.V2S());
		armAsm->Cmlt(a64::q29.V2S(), a64::q30.V2S(), 0);
		armAsm->Bsl(a64::q29.V8B(), a64::q31.V8B(), a64::q30.V8B());
		armAsm->Ins(a64::q3.V4S(), 0, a64::q29.V4S(), 0);

		// Scalar FPU recMINMAX .2S/.8B MINI (s20, s1 -> q4):
		armAsm->Smax(a64::q29.V2S(), a64::q20.V2S(), a64::q1.V2S());
		armAsm->Smin(a64::q30.V2S(), a64::q20.V2S(), a64::q1.V2S());
		armAsm->Cmlt(a64::q4.V2S(), a64::q29.V2S(), 0);
		armAsm->Bsl(a64::q4.V8B(), a64::q29.V8B(), a64::q30.V8B());

		// VF00.w (1.0f) broadcast + 1-insn Smax/Smin:
		armAsm->Fmov(a64::q30.V4S(), 1.0f);
		armAsm->Smax(a64::q5.V4S(), a64::q20.V4S(), a64::q30.V4S());
		armAsm->Smin(a64::q6.V4S(), a64::q20.V4S(), a64::q30.V4S());

		// VF00.xyz (0.0f) broadcast + 1-insn Smax/Smin:
		armAsm->Movi(a64::q30.V4S(), 0);
		armAsm->Smax(a64::q7.V4S(), a64::q30.V4S(), a64::q1.V4S());
		armAsm->Smin(a64::q1.V4S(), a64::q30.V4S(), a64::q1.V4S());
	});

	const std::array<u32, 20> edges = {
		0x00000000u, 0x80000000u, // +0.0, -0.0
		0x00000001u, 0x80000001u, // smallest denormals
		0x007fffffu, 0x807fffffu, // largest denormals
		0x00800000u, 0x80800000u, // smallest normals
		0x3f800000u, 0xbf800000u, // +1.0, -1.0
		0x40000000u, 0xc0000000u, // +2.0, -2.0
		0x7f7fffffu, 0xff7fffffu, // +FLT_MAX, -FLT_MAX
		0x7f800000u, 0xff800000u, // PS2 exp=255 (IEEE +-Inf)
		0x7fc00000u, 0xffc00000u, // PS2 exp=255 (IEEE +-QNaN)
		0x7fffffffu, 0xffffffffu, // max positive / max negative PS2 floats
	};

	auto runAndVerify = [&](const u32 a[4], const u32 b[4]) -> bool {
		Io io = {};
		for (int l = 0; l < 4; ++l)
		{
			io.vin[0][l] = a[l];
			io.vin[1][l] = b[l];
			io.vin[3][l] = 0xfeed0000u | l;
		}
		j.run(io, g_state);

		for (int l = 0; l < 4; ++l)
		{
			const u32 expMax = ref_fp_max(a[l], b[l]);
			const u32 expMin = ref_fp_min(a[l], b[l]);
			if (io.vout[0][l] != expMax || io.vout[2][l] != expMin)
			{
				std::printf("Vector MIN/MAX mismatch a=%08x b=%08x lane=%d: max=%08x/%08x min=%08x/%08x\n",
					a[l], b[l], l, io.vout[0][l], expMax, io.vout[2][l], expMin);
				return false;
			}
			const u32 expMax1 = ref_fp_max(a[l], 0x3f800000u);
			const u32 expMin1 = ref_fp_min(a[l], 0x3f800000u);
			const u32 expMax0 = ref_fp_max(0x00000000u, b[l]);
			const u32 expMin0 = ref_fp_min(0x00000000u, b[l]);
			if (io.vout[5][l] != expMax1 || io.vout[6][l] != expMin1 ||
				io.vout[7][l] != expMax0 || io.vout[1][l] != expMin0)
			{
				std::printf("VF00 fast-path mismatch a=%08x b=%08x lane=%d\n", a[l], b[l], l);
				return false;
			}
		}

		// Check scalar lane 0 and preserved upper lanes of q3:
		if (io.vout[3][0] != ref_fp_max(a[0], b[0]) ||
			io.vout[3][1] != io.vin[3][1] || io.vout[3][2] != io.vin[3][2] || io.vout[3][3] != io.vin[3][3] ||
			io.vout[4][0] != ref_fp_min(a[0], b[0]))
		{
			std::printf("Scalar MIN/MAX mismatch a=%08x b=%08x\n", a[0], b[0]);
			return false;
		}
		return true;
	};

	// Exhaustive 20x20 edge pairs packed 4 at a time:
	for (size_t i = 0; i < edges.size(); ++i)
	{
		for (size_t k = 0; k < edges.size(); k += 4)
		{
			const u32 a[4] = {edges[i], edges[i], edges[i], edges[i]};
			const u32 b[4] = {edges[k], edges[k + 1], edges[k + 2], edges[k + 3]};
			if (!runAndVerify(a, b) || !runAndVerify(b, a))
				return false;
		}
	}

	std::mt19937 rng(0x9a77u);
	for (int iter = 0; iter < 50000; ++iter)
	{
		u32 a[4], b[4];
		for (int l = 0; l < 4; ++l)
		{
			a[l] = (rng() & 3) ? rng() : edges[rng() % edges.size()];
			b[l] = (rng() & 3) ? rng() : edges[rng() % edges.size()];
		}
		if (!runAndVerify(a, b))
			return false;
	}

	std::printf("VU/FPU exact SMAX/SMIN + VF00 fast-path verified across %zu edge pairs and 200000 random lanes\n",
		edges.size() * edges.size() * 2);
	return true;
}

static bool TestVifPairedAndRebasedUnpack()
{
	struct VifBufState
	{
		State base;
		alignas(16) std::uint8_t srcRaw[4096 + 16]; // +4 byte misalignment test for V4-32 VIF payload
		alignas(16) std::uint8_t dstV4[4096];
		alignas(16) std::uint8_t dstV3[4096];
		alignas(16) u32 maskRowCol[2][4]; // MaskRow followed immediately by MaskCol
	} vs = {};

	for (size_t i = 0; i < sizeof(vs.srcRaw); ++i)
		vs.srcRaw[i] = static_cast<std::uint8_t>((i * 73u + 29u) & 0xffu);
	for (int l = 0; l < 4; ++l)
	{
		vs.maskRowCol[0][l] = 0x100u + l;
		vs.maskRowCol[1][l] = 0x200u + l;
	}

	// 1. Paired V4-32 unpack of 256 vectors (4 KB) from 4-byte aligned (non-16B aligned) src +4:
	ptrdiff_t v4Bytes = 0;
	Jit vifV4([&] {
		armAsm->Add(a64::x0, RSTATE_CPU, offsetof(VifBufState, dstV4));
		armAsm->Add(a64::x1, RSTATE_CPU, offsetof(VifBufState, srcRaw) + 4);
		const ptrdiff_t t0 = armAsm->GetCursorOffset();
		a64::MemOperand dst(a64::x0);
		a64::MemOperand src(a64::x1);
		for (int vNum = 256; vNum > 0; vNum -= 2)
		{
			if (src.GetOffset() >= 992)
			{
				armAsm->Add(a64::x1, a64::x1, src.GetOffset());
				src = a64::MemOperand(a64::x1);
			}
			if (dst.GetOffset() >= 992)
			{
				armAsm->Add(a64::x0, a64::x0, dst.GetOffset());
				dst = a64::MemOperand(a64::x0);
			}
			armAsm->Ldp(a64::q0, a64::q1, src);
			armAsm->Stp(a64::q0, a64::q1, dst);
			src = a64::MemOperand(a64::x1, src.GetOffset() + 32);
			dst = a64::MemOperand(a64::x0, dst.GetOffset() + 32);
		}
		v4Bytes = armAsm->GetCursorOffset() - t0;
	});

	Io io = {};
	vifV4.run(io, vs.base);
	if (std::memcmp(vs.dstV4, vs.srcRaw + 4, 4096) != 0)
	{
		std::printf("Paired V4-32 unpack mismatch!\n");
		return false;
	}
	// 128 LDP + 128 STP + 4 src ADDs + 4 dst ADDs = 264 insns (1056 bytes), zero veneers:
	if (v4Bytes != 264 * 4)
	{
		std::printf("Unexpected paired V4-32 code size: %td bytes (expected %d)\n", v4Bytes, 264 * 4);
		return false;
	}

	// 2. V3-32 unpack of 256 vectors (vift = 12) with srcIndirect rebase at >= 240:
	ptrdiff_t v3Bytes = 0;
	Jit vifV3([&] {
		armAsm->Add(a64::x0, RSTATE_CPU, offsetof(VifBufState, dstV3));
		armAsm->Add(a64::x1, RSTATE_CPU, offsetof(VifBufState, srcRaw));
		const ptrdiff_t t0 = armAsm->GetCursorOffset();
		a64::MemOperand dst(a64::x0);
		a64::MemOperand src(a64::x1);
		for (int i = 0; i < 256; ++i)
		{
			if (src.GetOffset() >= 240)
			{
				armAsm->Add(a64::x1, a64::x1, src.GetOffset());
				src = a64::MemOperand(a64::x1);
			}
			armAsm->Ldr(a64::q0, src);
			armAsm->Ins(a64::q0.V4S(), 3, a64::wzr);
			armAsm->Str(a64::q0, dst);
			src = a64::MemOperand(a64::x1, src.GetOffset() + 12);
			dst = a64::MemOperand(a64::x0, dst.GetOffset() + 16);
		}
		v3Bytes = armAsm->GetCursorOffset() - t0;
	});

	vifV3.run(io, vs.base);
	for (int i = 0; i < 256; ++i)
	{
		u32 got[4] = {}, exp[4] = {};
		std::memcpy(got, vs.dstV3 + i * 16, 16);
		std::memcpy(exp, vs.srcRaw + i * 12, 12);
		exp[3] = 0;
		if (std::memcmp(got, exp, 16) != 0)
		{
			std::printf("Rebased V3-32 unpack mismatch at vec %d!\n", i);
			return false;
		}
	}
	// 256 * 3 insns + 12 rebase ADDs = 780 insns (saves 222 scratch ADDs vs un-rebased 1002 insns):
	if (v3Bytes != 780 * 4)
	{
		std::printf("Unexpected rebased V3-32 code size: %td bytes (expected %d)\n", v3Bytes, 780 * 4);
		return false;
	}

	// 3. Paired MaskRow/MaskCol LDP + cached x2 writeBackRow:
	Jit maskPair([&] {
		armAsm->Add(a64::x2, RSTATE_CPU, offsetof(VifBufState, maskRowCol));
		armAsm->Ldp(a64::q6, a64::q2, a64::MemOperand(a64::x2));
		armAsm->Add(a64::q6.V4S(), a64::q6.V4S(), a64::q2.V4S());
		armAsm->Str(a64::q6, a64::MemOperand(a64::x2));
	});
	maskPair.run(io, vs.base);
	for (int l = 0; l < 4; ++l)
	{
		if (vs.maskRowCol[0][l] != (0x100u + l) + (0x200u + l))
		{
			std::printf("Paired MaskRow/MaskCol + writeBackRow mismatch at lane %d!\n", l);
			return false;
		}
	}

	std::printf("newVif paired V4-32 (%td B), rebased V3-32 (%td B), and MaskRow/MaskCol LDP verified\n",
		v4Bytes, v3Bytes);
	return true;
}

int main()
{
	if (!TestVuAndFpuMinMax())
		return 1;
	if (!TestVifPairedAndRebasedUnpack())
		return 1;
	return 0;
}
