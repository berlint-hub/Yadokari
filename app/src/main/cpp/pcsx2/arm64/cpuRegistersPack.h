//
// Created by k2154 on 2025-07-30.
//

#ifndef PCSX2_CPUREGISTERSPACK_H
#define PCSX2_CPUREGISTERSPACK_H

#include "Config.h"
#include "R5900Def.h"
#include "R3000ADef.h"
#include "VUDef.h"
#include "vtlbDef.h"
#include "ShuffleLanes.h"

struct JitJumpCacheEntry
{
    u64 guest_pc;
    uptr host_target;
};

static constexpr u32 EE_JUMP_CACHE_BITS = 9;
static constexpr u32 EE_JUMP_CACHE_ENTRIES = 1u << EE_JUMP_CACHE_BITS;
static constexpr u32 IOP_JUMP_CACHE_BITS = 8;
static constexpr u32 IOP_JUMP_CACHE_ENTRIES = 1u << IOP_JUMP_CACHE_BITS;

static __fi constexpr u32 EeJumpCacheIndex(u32 pc)
{
    return ((pc >> 2) ^ (pc >> (2 + EE_JUMP_CACHE_BITS))) & (EE_JUMP_CACHE_ENTRIES - 1);
}

static __fi constexpr u32 IopJumpCacheIndex(u32 pc)
{
    return ((pc >> 2) ^ (pc >> (2 + IOP_JUMP_CACHE_BITS))) & (IOP_JUMP_CACHE_ENTRIES - 1);
}

struct cpuRegistersPack
{
    alignas(16) cpuRegisters cpuRegs{};
    alignas(16) fpuRegisters fpuRegs{};
    alignas(16) psxRegisters psxRegs{};
    alignas(16) VIFregisters vifRegs[2]{};
    alignas(16) VURegs vuRegs[2];
    alignas(16) ShuffleLanes shuffle;
    alignas(16) Pcsx2Config::CpuOptions Cpu;
    alignas(16) mVU_SSE4 mVUss4;
    alignas(32) mVU_Globals mVUglob;
    alignas(64) vtlb_private::MapData vtlbdata;
    alignas(4096) JitJumpCacheEntry eeJumpCache[EE_JUMP_CACHE_ENTRIES]{};
    alignas(4096) JitJumpCacheEntry iopJumpCache[IOP_JUMP_CACHE_ENTRIES]{};
};
alignas(4096) extern cpuRegistersPack g_cpuRegistersPack;
////
static cpuRegisters& cpuRegs = g_cpuRegistersPack.cpuRegs;
static fpuRegisters& fpuRegs = g_cpuRegistersPack.fpuRegs;
static psxRegisters& psxRegs = g_cpuRegistersPack.psxRegs;
static VURegs& VU0 = g_cpuRegistersPack.vuRegs[0];
static VURegs& VU1 = g_cpuRegistersPack.vuRegs[1];

#endif //PCSX2_CPUREGISTERSPACK_H
