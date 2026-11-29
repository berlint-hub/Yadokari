// Soundness of EE/IOP direct-mapped JIT jump caches (eeJumpCache[512], iopJumpCache[256]) and
// IOP EnterRecompiledCode (armBeginStackFrame(false) / armEndStackFrame(false) + RSTATE_CPU init).
//
// Runs natively under switch/tools/jit-tests/run.sh (aarch64 + qemu-aarch64), or on x86_64 host via VIXL's
// AArch64 Simulator when compiled with -DVIXL_INCLUDE_SIMULATOR_AARCH64.

#include "vixl/aarch64/macro-assembler-aarch64.h"
#include "vixl/aarch64/disasm-aarch64.h"
#ifdef VIXL_INCLUDE_SIMULATOR_AARCH64
#include "vixl/aarch64/simulator-aarch64.h"
#endif

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef __aarch64__
#include <sys/mman.h>
#endif
#include <vector>

namespace a64 = vixl::aarch64;
using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s64 = int64_t;
using uptr = uintptr_t;

// Exact register mapping from pcsx2/arm64/VixlHelpers.h.
#define EAX a64::w0
#define RAX a64::x0
#define ECX a64::w1
#define RCX a64::x1
#define EDX a64::w2
#define RDX a64::x2
#define EBX a64::w3
#define RBX a64::x3
#define REX a64::x4
#define RSTATE_x26 a64::x26
#define RSTATE_CPU a64::x27
#define RSTATE_x29 a64::x29

#define ARM_FIELD_OFFSET(type, field) \
	(static_cast<size_t>(reinterpret_cast<uintptr_t>(&reinterpret_cast<type*>(0)->field)))

namespace
{
	constexpr size_t EE_CACHE_BITS = 9;
	constexpr size_t EE_CACHE_ENTRIES = 1u << EE_CACHE_BITS;
	constexpr size_t IOP_CACHE_BITS = 8;
	constexpr size_t IOP_CACHE_ENTRIES = 1u << IOP_CACHE_BITS;

	struct alignas(16) JitJumpCacheEntry
	{
		u64 guest_pc;
		uptr host_target;
	};
	static_assert(sizeof(JitJumpCacheEntry) == 16);

	static constexpr size_t EeJumpCacheIndex(u32 pc)
	{
		return ((pc >> 2) ^ (pc >> (2 + EE_CACHE_BITS))) & (EE_CACHE_ENTRIES - 1);
	}

	static constexpr size_t IopJumpCacheIndex(u32 pc)
	{
		return ((pc >> 2) ^ (pc >> (2 + IOP_CACHE_BITS))) & (IOP_CACHE_ENTRIES - 1);
	}

	// Mirrors cpuRegistersPack layout constraints: 4 KB-aligned base and 4 KB-aligned jump caches.
	struct alignas(4096) MockCpuPack
	{
		u8 pad_before_ee[0x1230];
		u32 ee_pc = 0;
		u32 iop_pc = 0;
		u64 visited_tag = 0;
		u32 jit_compile_hits = 0;
		alignas(4096) JitJumpCacheEntry eeJumpCache[EE_CACHE_ENTRIES];
		alignas(4096) JitJumpCacheEntry iopJumpCache[IOP_CACHE_ENTRIES];
	};

	alignas(4096) MockCpuPack g_pack;
	uptr g_ee_page0[0x4000];
	uptr g_ee_page1[0x4000];
	uptr g_ee_lut[0x10000];
	uptr g_iop_page0[0x4000];
	uptr g_iop_lut[0x10000];
	u8 g_iop_ram[64] = {};

	void ResetCaches()
	{
		for (auto& e : g_pack.eeJumpCache)
		{
			e.guest_pc = ~0ULL;
			e.host_target = 0;
		}
		for (auto& e : g_pack.iopJumpCache)
		{
			e.guest_pc = ~0ULL;
			e.host_target = 0;
		}
	}

	void EmitBeginStackFrame(a64::MacroAssembler& masm, bool save_fpr)
	{
		const int frame_size = save_fpr ? 176 : 112;
		masm.Sub(a64::sp, a64::sp, frame_size);
		masm.Stp(a64::x19, a64::x20, a64::MemOperand(a64::sp, 16));
		masm.Stp(a64::x21, a64::x22, a64::MemOperand(a64::sp, 32));
		masm.Stp(a64::x23, a64::x24, a64::MemOperand(a64::sp, 48));
		masm.Stp(a64::x25, a64::x26, a64::MemOperand(a64::sp, 64));
		masm.Stp(a64::x27, a64::x28, a64::MemOperand(a64::sp, 80));
		masm.Stp(a64::x29, a64::x30, a64::MemOperand(a64::sp, 96));
		if (save_fpr)
		{
			masm.Stp(a64::d8, a64::d9, a64::MemOperand(a64::sp, 112));
			masm.Stp(a64::d10, a64::d11, a64::MemOperand(a64::sp, 128));
			masm.Stp(a64::d12, a64::d13, a64::MemOperand(a64::sp, 144));
			masm.Stp(a64::d14, a64::d15, a64::MemOperand(a64::sp, 160));
		}
	}

	void EmitEndStackFrame(a64::MacroAssembler& masm, bool save_fpr)
	{
		const int frame_size = save_fpr ? 176 : 112;
		if (save_fpr)
		{
			masm.Ldp(a64::d8, a64::d9, a64::MemOperand(a64::sp, 112));
			masm.Ldp(a64::d10, a64::d11, a64::MemOperand(a64::sp, 128));
			masm.Ldp(a64::d12, a64::d13, a64::MemOperand(a64::sp, 144));
			masm.Ldp(a64::d14, a64::d15, a64::MemOperand(a64::sp, 160));
		}
		masm.Ldp(a64::x19, a64::x20, a64::MemOperand(a64::sp, 16));
		masm.Ldp(a64::x21, a64::x22, a64::MemOperand(a64::sp, 32));
		masm.Ldp(a64::x23, a64::x24, a64::MemOperand(a64::sp, 48));
		masm.Ldp(a64::x25, a64::x26, a64::MemOperand(a64::sp, 64));
		masm.Ldp(a64::x27, a64::x28, a64::MemOperand(a64::sp, 80));
		masm.Ldp(a64::x29, a64::x30, a64::MemOperand(a64::sp, 96));
		masm.Add(a64::sp, a64::sp, frame_size);
		masm.Ret();
	}

	void EmitInlineEeDispatcher(a64::MacroAssembler& masm, const u8* code_base, const u8* miss_target)
	{
		const size_t cacheOffset = ARM_FIELD_OFFSET(MockCpuPack, eeJumpCache);
		assert((cacheOffset & 0xfff) == 0 && cacheOffset <= 0xfff000);

		masm.Ldr(EAX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, ee_pc)));
		masm.Add(RDX, RSTATE_CPU, cacheOffset);
		masm.Eor(ECX, EAX, a64::Operand(EAX, a64::LSR, EE_CACHE_BITS));
		masm.And(RCX, RCX, (EE_CACHE_ENTRIES - 1) << 2);
		masm.Add(RCX, RDX, a64::Operand(RCX, a64::LSL, 2));
		masm.Ldp(RDX, RBX, a64::MemOperand(RCX));
		masm.Cmp(RDX, RAX);

		const u8* cur = code_base + masm.GetCursorOffset();
		const s64 missDisp = (miss_target - cur) >> 2;
		if (a64::Instruction::IsValidImmPCOffset(a64::CondBranchType, missDisp))
		{
			a64::SingleEmissionCheckScope guard(&masm);
			masm.b(missDisp, a64::Condition::ne);
			masm.Br(RBX);
		}
		else
		{
			a64::Label cacheMiss;
			masm.B(&cacheMiss, a64::Condition::ne);
			masm.Br(RBX);
			masm.Bind(&cacheMiss);
			const u8* jmpCur = code_base + masm.GetCursorOffset();
			const s64 jmpDisp = (miss_target - jmpCur) >> 2;
			assert(a64::Instruction::IsValidImmPCOffset(a64::UncondBranchType, jmpDisp));
			a64::SingleEmissionCheckScope guard(&masm);
			masm.b(jmpDisp);
		}
	}

	void EmitInlineIopDispatcher(a64::MacroAssembler& masm, const u8* code_base, const u8* miss_target)
	{
		const size_t cacheOffset = ARM_FIELD_OFFSET(MockCpuPack, iopJumpCache);
		assert((cacheOffset & 0xfff) == 0 && cacheOffset <= 0xfff000);

		masm.Ldr(EAX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, iop_pc)));
		masm.Add(RDX, RSTATE_CPU, cacheOffset);
		masm.Eor(ECX, EAX, a64::Operand(EAX, a64::LSR, IOP_CACHE_BITS));
		masm.And(RCX, RCX, (IOP_CACHE_ENTRIES - 1) << 2);
		masm.Add(RCX, RDX, a64::Operand(RCX, a64::LSL, 2));
		masm.Ldp(RDX, RBX, a64::MemOperand(RCX));
		masm.Cmp(RDX, RAX);

		const u8* cur = code_base + masm.GetCursorOffset();
		const s64 missDisp = (miss_target - cur) >> 2;
		if (a64::Instruction::IsValidImmPCOffset(a64::CondBranchType, missDisp))
		{
			a64::SingleEmissionCheckScope guard(&masm);
			masm.b(missDisp, a64::Condition::ne);
			masm.Br(RBX);
		}
		else
		{
			a64::Label cacheMiss;
			masm.B(&cacheMiss, a64::Condition::ne);
			masm.Br(RBX);
			masm.Bind(&cacheMiss);
			const u8* jmpCur = code_base + masm.GetCursorOffset();
			const s64 jmpDisp = (miss_target - jmpCur) >> 2;
			assert(a64::Instruction::IsValidImmPCOffset(a64::UncondBranchType, jmpDisp));
			a64::SingleEmissionCheckScope guard(&masm);
			masm.b(jmpDisp);
		}
	}

	struct CodeSlab
	{
		u8* ptr = nullptr;
		size_t cap = 0;

		explicit CodeSlab(size_t bytes) : cap(bytes)
		{
#ifdef __aarch64__
			ptr = static_cast<u8*>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
			assert(ptr != MAP_FAILED);
#else
			ptr = static_cast<u8*>(std::aligned_alloc(4096, cap));
			assert(ptr != nullptr);
#endif
			std::memset(ptr, 0, cap);
		}

		void MakeExecutable(size_t used)
		{
#ifdef __aarch64__
			mprotect(ptr, cap, PROT_READ | PROT_EXEC);
			__builtin___clear_cache(reinterpret_cast<char*>(ptr), reinterpret_cast<char*>(ptr + used));
#else
			(void)used;
#endif
		}

		~CodeSlab()
		{
#ifdef __aarch64__
			munmap(ptr, cap);
#else
			std::free(ptr);
#endif
		}
	};

	void CallVoidFn(const u8* entry)
	{
#ifdef VIXL_INCLUDE_SIMULATOR_AARCH64
		a64::Decoder decoder;
		a64::Simulator sim(&decoder);
		// Seed callee-saved GPRs and FPRs with non-trivial sentinels so we verify ABI preservation!
		const u64 gpr_sentinel[10] = {
			0x1111111122222222ULL, 0x3333333344444444ULL, 0x5555555566666666ULL, 0x7777777788888888ULL,
			0x99999999aaaaaaaaULL, 0xbbbbbbbbccccccccULL, 0xddddddddeeeeeeeeULL, 0xf0f0f0f00f0f0f0fULL,
			0x123456789abcdef0ULL, 0x0fedcba987654321ULL,
		};
		for (int i = 0; i < 10; ++i)
			sim.WriteXRegister(19 + i, gpr_sentinel[i]);
		const u64 fp_before = sim.ReadXRegister(29);
		const u64 sp_before = sim.ReadXRegister(31, a64::Reg31IsStackPointer);
		sim.RunFrom<void>(reinterpret_cast<const a64::Instruction*>(entry));
		for (int i = 0; i < 10; ++i)
			assert(sim.ReadXRegister(19 + i) == gpr_sentinel[i]);
		assert(sim.ReadXRegister(29) == fp_before);
		assert(sim.ReadXRegister(31, a64::Reg31IsStackPointer) == sp_before);
#elif defined(__aarch64__)
		reinterpret_cast<void (*)()>(const_cast<u8*>(entry))();
#else
#error Build with aarch64 compiler or -DVIXL_INCLUDE_SIMULATOR_AARCH64
#endif
	}
} // namespace

int main()
{
	ResetCaches();

	// Map guest segments:
	//   EE 0x0000_0000 (physical) and 0x8000_0000 (KSEG0 alias) -> g_ee_page0
	//   EE 0x0001_0000 and 0x8001_0000 -> g_ee_page1
	//   IOP 0x0000_0000 and 0x8000_0000 -> g_iop_page0
	// PCSX2's recLUT / psxRecLUT entries are pre-biased by -(uptr(seg) << 17) so that
	// Ldr(RBX, MemOperand(RDX, RBX, LSL, 3)) with RBX = (pc >> 2) indexes slot ((pc & 0xffff) >> 2).
	const auto setBiasedLut = [](uptr* lut, u32 seg, uptr* page) {
		lut[seg] = reinterpret_cast<uptr>(page) - (static_cast<uptr>(seg) << 17);
	};
	setBiasedLut(g_ee_lut, 0x0000, g_ee_page0);
	setBiasedLut(g_ee_lut, 0x8000, g_ee_page0);
	setBiasedLut(g_ee_lut, 0x8010, g_ee_page1);
	setBiasedLut(g_iop_lut, 0x0000, g_iop_page0);
	setBiasedLut(g_iop_lut, 0x8000, g_iop_page0);

	// 4 MB slab so we test BOTH near (< 1 MB, single b.ne) AND far (> 2 MB, local b.ne + unconditional b)
	// inline dispatchers!
	constexpr size_t SLAB_SIZE = 4 * 1024 * 1024;
	CodeSlab slab(SLAB_SIZE);
	a64::MacroAssembler masm(slab.ptr, SLAB_SIZE);

	a64::Label eeExitLabel;
	a64::Label iopExitLabel;

	// 1. EE JITCompile stub: increments jit_compile_hits, writes tag 0xC04911E0, exits EE.
	const u8* eeJitCompile = slab.ptr + masm.GetCursorOffset();
	masm.Ldr(ECX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, jit_compile_hits)));
	masm.Add(ECX, ECX, 1);
	masm.Str(ECX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, jit_compile_hits)));
	masm.Mov(RAX, 0xC04911E0ULL);
	masm.Str(RAX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, visited_tag)));
	masm.B(&eeExitLabel);

	// 2. EE DispatcherRegMiss (literal sequence from iR5900.cpp).
	const u8* eeDispatcherMiss = slab.ptr + masm.GetCursorOffset();
	masm.Lsr(EDX, EAX, 16);
	masm.Ldr(RDX, a64::MemOperand(RSTATE_x29, RDX, a64::LSL, 3));
	masm.Lsr(EBX, EAX, 2);
	masm.Ldr(RBX, a64::MemOperand(RDX, RBX, a64::LSL, 3));
	masm.Mov(REX, reinterpret_cast<uptr>(eeJitCompile));
	masm.Cmp(RBX, REX);
	{
		a64::Label skipCache;
		masm.B(&skipCache, a64::Condition::eq);
		masm.Stp(RAX, RBX, a64::MemOperand(RCX));
		masm.Bind(&skipCache);
	}
	masm.Br(RBX);

	// 3. EE compiled target blocks: Block A (0x1111A001), Block B (0x2222B002), Block Zero (0x33330000).
	const auto emitTagBlock = [&](u64 tag, a64::Label& exitLbl) -> const u8* {
		const u8* addr = slab.ptr + masm.GetCursorOffset();
		masm.Mov(RAX, tag);
		masm.Str(RAX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, visited_tag)));
		masm.B(&exitLbl);
		return addr;
	};
	const u8* eeBlockA = emitTagBlock(0x1111A001ULL, eeExitLabel);
	const u8* eeBlockB = emitTagBlock(0x2222B002ULL, eeExitLabel);
	const u8* eeBlockZero = emitTagBlock(0x33330000ULL, eeExitLabel);

	// 4. EE EnterNear (tests < 1 MB single b.ne inline dispatcher).
	const u8* eeEnterNear = slab.ptr + masm.GetCursorOffset();
	EmitBeginStackFrame(masm, true);
	masm.Mov(RSTATE_CPU, reinterpret_cast<uptr>(&g_pack));
	masm.Mov(RSTATE_x29, reinterpret_cast<uptr>(g_ee_lut));
	EmitInlineEeDispatcher(masm, slab.ptr, eeDispatcherMiss);
	masm.Bind(&eeExitLabel);
	EmitEndStackFrame(masm, true);

	// 5. IOP JITCompile stub + iopDispatcherRegMiss + iopDispatcherReg + iopEnterRecompiledCode
	//    (literal sequence from iR3000A.cpp: armBeginStackFrame(false), RSTATE_CPU init, armEndStackFrame(false)).
	const u8* iopJitCompile = slab.ptr + masm.GetCursorOffset();
	masm.Ldr(ECX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, jit_compile_hits)));
	masm.Add(ECX, ECX, 1);
	masm.Str(ECX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, jit_compile_hits)));
	masm.Mov(RAX, 0x109C0491ULL);
	masm.Str(RAX, a64::MemOperand(RSTATE_CPU, ARM_FIELD_OFFSET(MockCpuPack, visited_tag)));
	masm.B(&iopExitLabel);

	const u8* iopDispatcherMiss = slab.ptr + masm.GetCursorOffset();
	masm.Lsr(EDX, EAX, 16);
	masm.Ldr(RDX, a64::MemOperand(RSTATE_x29, RDX, a64::LSL, 3));
	masm.Lsr(EBX, EAX, 2);
	masm.Ldr(RBX, a64::MemOperand(RDX, RBX, a64::LSL, 3));
	masm.Mov(REX, reinterpret_cast<uptr>(iopJitCompile));
	masm.Cmp(RBX, REX);
	{
		a64::Label skipCache;
		masm.B(&skipCache, a64::Condition::eq);
		masm.Stp(RAX, RBX, a64::MemOperand(RCX));
		masm.Bind(&skipCache);
	}
	masm.Br(RBX);

	const u8* iopBlockA = emitTagBlock(0x55AA109AULL, iopExitLabel);
	const u8* iopBlockB = emitTagBlock(0x55AA109BULL, iopExitLabel);

	const u8* iopDispatcherReg = slab.ptr + masm.GetCursorOffset();
	EmitInlineIopDispatcher(masm, slab.ptr, iopDispatcherMiss);

	const u8* iopEnter = slab.ptr + masm.GetCursorOffset();
	EmitBeginStackFrame(masm, false);
	// Clobber RSTATE_CPU check: iopEnterRecompiledCode MUST initialize RSTATE_CPU itself!
	masm.Mov(RSTATE_CPU, reinterpret_cast<uptr>(&g_pack));
	masm.Mov(RSTATE_x26, reinterpret_cast<uptr>(g_iop_ram));
	masm.Mov(RSTATE_x29, reinterpret_cast<uptr>(g_iop_lut));
	{
		const u8* cur = slab.ptr + masm.GetCursorOffset();
		const s64 disp = (iopDispatcherReg - cur) >> 2;
		a64::SingleEmissionCheckScope guard(&masm);
		masm.b(disp);
	}
	masm.Bind(&iopExitLabel);
	EmitEndStackFrame(masm, false);

	// 6. Advance cursor > 2 MB away from eeDispatcherMiss to exercise the > 1 MB ConditionalBranch
	//    out-of-range path (local B.ne cacheMiss + unconditional B DispatcherRegMiss)!
	const ptrdiff_t far_offset = 2 * 1024 * 1024 + 256;
	assert(masm.GetCursorOffset() < far_offset);
	while (masm.GetCursorOffset() < far_offset)
		masm.Nop();

	a64::Label eeFarExit;
	const u8* eeBlockFar = emitTagBlock(0xFA4FA400ULL, eeFarExit);
	const u8* eeEnterFar = slab.ptr + masm.GetCursorOffset();
	EmitBeginStackFrame(masm, true);
	masm.Mov(RSTATE_CPU, reinterpret_cast<uptr>(&g_pack));
	masm.Mov(RSTATE_x29, reinterpret_cast<uptr>(g_ee_lut));
	EmitInlineEeDispatcher(masm, slab.ptr, eeDispatcherMiss);
	masm.Bind(&eeFarExit);
	EmitEndStackFrame(masm, true);

	masm.FinalizeCode();
	slab.MakeExecutable(masm.GetSizeOfCodeGenerated());

	// Initialize LUTs to JITCompile stubs by default.
	for (auto& slot : g_ee_page0)
		slot = reinterpret_cast<uptr>(eeJitCompile);
	for (auto& slot : g_ee_page1)
		slot = reinterpret_cast<uptr>(eeJitCompile);
	for (auto& slot : g_iop_page0)
		slot = reinterpret_cast<uptr>(iopJitCompile);

	// --- Test A: Reset sentinel (~0ULL) must NOT false-hit when guest PC == 0! ---
	g_ee_page0[0] = reinterpret_cast<uptr>(eeBlockZero);
	g_pack.ee_pc = 0x00000000u;
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0x33330000ULL);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(0)].guest_pc == 0ULL);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(0)].host_target == reinterpret_cast<uptr>(eeBlockZero));

	// --- Test B: Uncompiled JITCompile stub must NOT be cached in eeJumpCache! ---
	const u32 uncompiled_pc = 0x80001040u;
	g_pack.ee_pc = uncompiled_pc;
	g_pack.visited_tag = 0;
	g_pack.jit_compile_hits = 0;
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0xC04911E0ULL);
	assert(g_pack.jit_compile_hits == 1);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(uncompiled_pc)].guest_pc == ~0ULL);

	// Now "compile" 0x80001040 -> eeBlockA: first call populates cache via miss, second call hits L1 cache
	// EVEN IF we poison recLUT afterwards (proving the second call took the fast inline hit path!).
	g_ee_page0[(uncompiled_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeBlockA);
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0x1111A001ULL);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(uncompiled_pc)].guest_pc == uncompiled_pc);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(uncompiled_pc)].host_target == reinterpret_cast<uptr>(eeBlockA));

	g_ee_page0[(uncompiled_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeJitCompile); // poison LUT
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0x1111A001ULL); // proved inline cache hit!
	assert(g_pack.jit_compile_hits == 1);
	g_ee_page0[(uncompiled_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeBlockA); // restore LUT

	// --- Test C: Virtual alias invalidation (recClear at physical 0x00001040 invalidates 0x80001040)! ---
	const u32 phys_alias = uncompiled_pc & 0x1fffffffu; // 0x00001040
	assert(EeJumpCacheIndex(phys_alias) == EeJumpCacheIndex(uncompiled_pc));
	g_pack.eeJumpCache[EeJumpCacheIndex(phys_alias)] = {~0ULL, 0};
	g_ee_page0[(uncompiled_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeBlockB);
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0x2222B002ULL); // did NOT jump to stale eeBlockA!

	// --- Test D: Hash collision between two distinct PCs mapping to the same slot ---
	// Flipping bit 20 (0x80101040 vs 0x80001040) leaves bits 2..19 identical -> exact same EeJumpCacheIndex!
	const u32 exact_colliding_pc = uncompiled_pc ^ (1u << 20); // 0x80101040
	assert(EeJumpCacheIndex(exact_colliding_pc) == EeJumpCacheIndex(uncompiled_pc));
	g_ee_page1[(exact_colliding_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeBlockA);
	g_pack.ee_pc = exact_colliding_pc;
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterNear);
	assert(g_pack.visited_tag == 0x1111A001ULL);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(exact_colliding_pc)].guest_pc == exact_colliding_pc);

	// --- Test E: Far (> 2 MB) inline EE dispatcher (tests cacheMiss label + unconditional B) ---
	const u32 far_pc = 0x80002080u;
	g_ee_page0[(far_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeBlockFar);
	g_pack.ee_pc = far_pc;
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterFar); // miss (> 2 MB branch to eeDispatcherMiss -> populates cache -> jumps to eeBlockFar)
	assert(g_pack.visited_tag == 0xFA4FA400ULL);
	assert(g_pack.eeJumpCache[EeJumpCacheIndex(far_pc)].guest_pc == far_pc);

	g_ee_page0[(far_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(eeJitCompile); // poison LUT
	g_pack.visited_tag = 0;
	CallVoidFn(eeEnterFar); // hit in far dispatcher!
	assert(g_pack.visited_tag == 0xFA4FA400ULL);

	// --- Test F: IOP EnterRecompiledCode (armBeginStackFrame(false)) + iopJumpCache ---
	const u32 iop_pc = 0x80000820u;
	g_pack.iop_pc = iop_pc;
	g_pack.visited_tag = 0;
	g_pack.jit_compile_hits = 0;
	CallVoidFn(iopEnter); // uncompiled -> iopJitCompile, NOT cached
	assert(g_pack.visited_tag == 0x109C0491ULL);
	assert(g_pack.jit_compile_hits == 1);
	assert(g_pack.iopJumpCache[IopJumpCacheIndex(iop_pc)].guest_pc == ~0ULL);

	g_iop_page0[(iop_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(iopBlockA);
	CallVoidFn(iopEnter); // miss -> populates iopJumpCache -> runs iopBlockA
	assert(g_pack.visited_tag == 0x55AA109AULL);
	assert(g_pack.iopJumpCache[IopJumpCacheIndex(iop_pc)].guest_pc == iop_pc);

	g_iop_page0[(iop_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(iopJitCompile); // poison LUT
	g_pack.visited_tag = 0;
	CallVoidFn(iopEnter); // inline iopJumpCache hit!
	assert(g_pack.visited_tag == 0x55AA109AULL);
	assert(g_pack.jit_compile_hits == 1);

	// IOP physical alias invalidation (0x00000820 invalidates 0x80000820).
	const u32 iop_phys = iop_pc & 0x1fffffu;
	assert(IopJumpCacheIndex(iop_phys) == IopJumpCacheIndex(iop_pc));
	g_pack.iopJumpCache[IopJumpCacheIndex(iop_phys)] = {~0ULL, 0};
	g_iop_page0[(iop_pc & 0xffffu) >> 2] = reinterpret_cast<uptr>(iopBlockB);
	g_pack.visited_tag = 0;
	CallVoidFn(iopEnter);
	assert(g_pack.visited_tag == 0x55AA109BULL);

	std::printf("ok: EE/IOP jump caches (near + >2MB far, alias invalidation, JITCompile guard) + IOP frame ABI\n");
	return 0;
}
