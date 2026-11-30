// SPDX-FileCopyrightText: 2002-2025 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

#if !defined(__ANDROID__) && !defined(__SWITCH__)
using namespace x86Emitter;
#endif

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Shift arithmetic with constant shift                   *
* Format:  OP rd, rt, sa                                 *
*********************************************************/
#ifndef SHIFT_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(SLL, _Rd_);
REC_FUNC_DEL(SRL, _Rd_);
REC_FUNC_DEL(SRA, _Rd_);
REC_FUNC_DEL(DSLL, _Rd_);
REC_FUNC_DEL(DSRL, _Rd_);
REC_FUNC_DEL(DSRA, _Rd_);
REC_FUNC_DEL(DSLL32, _Rd_);
REC_FUNC_DEL(DSRL32, _Rd_);
REC_FUNC_DEL(DSRA32, _Rd_);

REC_FUNC_DEL(SLLV, _Rd_);
REC_FUNC_DEL(SRLV, _Rd_);
REC_FUNC_DEL(SRAV, _Rd_);
REC_FUNC_DEL(DSLLV, _Rd_);
REC_FUNC_DEL(DSRLV, _Rd_);
REC_FUNC_DEL(DSRAV, _Rd_);

#else

static a64::Register getShiftSrcT32(int info)
{
	if (info & PROCESS_EE_T)
		return a64::WRegister(EEREC_T);
	return armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UL[0]));
}

static a64::Register getShiftSrcT64(int info)
{
	if (info & PROCESS_EE_T)
		return a64::XRegister(EEREC_T);
	return armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
}

static a64::Register getShiftSrcS32(int info)
{
	if (info & PROCESS_EE_S)
		return a64::WRegister(EEREC_S);
	return armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
}

static a64::Register getShiftSrcS64(int info)
{
	if (info & PROCESS_EE_S)
		return a64::XRegister(EEREC_S);
	return armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
}

//// SLL
static void recSLL_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].UL[0] << _Sa_);
}

static void recSLLs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister dst64(EEREC_D);
	if (sa == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_T));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].SL[0]));
		return;
	}

	const a64::XRegister src64(getShiftSrcT32(info).GetCode());
	armAsm->Sbfiz(dst64, src64, sa, 32 - sa);
}

static void recSLL_(int info)
{
	recSLLs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, SLL, XMMINFO_WRITED | XMMINFO_READT);

//// SRL
static void recSRL_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].UL[0] >> _Sa_);
}

static void recSRLs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	if (sa == 0)
	{
		const a64::XRegister dst64(EEREC_D);
		if (info & PROCESS_EE_T)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_T));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].SL[0]));
		return;
	}

	// For sa in [1, 31], bit 31 of the shifted 32-bit value is guaranteed 0, so 32-bit LSR's
	// implicit zero-extension into Xd matches sign-extension without a trailing SXTW.
	armAsm->Lsr(a64::WRegister(EEREC_D), getShiftSrcT32(info), sa);
}

static void recSRL_(int info)
{
	recSRLs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, SRL, XMMINFO_WRITED | XMMINFO_READT);

//// SRA
static void recSRA_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].SL[0] >> _Sa_);
}

static void recSRAs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister dst64(EEREC_D);
	if (sa == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_T));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].SL[0]));
		return;
	}

	const a64::XRegister src64(getShiftSrcT32(info).GetCode());
	armAsm->Sbfx(dst64, src64, sa, 32 - sa);
}

static void recSRA_(int info)
{
	recSRAs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, SRA, XMMINFO_WRITED | XMMINFO_READT);

////////////////////////////////////////////////////
static void recDSLL_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] << _Sa_);
}

static void recDSLLs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister dst64(EEREC_D);
	if (sa == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Mov(dst64, a64::XRegister(EEREC_T));
		else
			armLoad(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
		return;
	}
	armAsm->Lsl(dst64, getShiftSrcT64(info), sa);
}

static void recDSLL_(int info)
{
	recDSLLs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSLL, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

////////////////////////////////////////////////////
static void recDSRL_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] >> _Sa_);
}

static void recDSRLs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister dst64(EEREC_D);
	if (sa == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Mov(dst64, a64::XRegister(EEREC_T));
		else
			armLoad(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
		return;
	}
	armAsm->Lsr(dst64, getShiftSrcT64(info), sa);
}

static void recDSRL_(int info)
{
	recDSRLs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRL, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

//// DSRA
static void recDSRA_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (u64)(g_cpuConstRegs[_Rt_].SD[0] >> _Sa_);
}

static void recDSRAs_(int info, int sa)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister dst64(EEREC_D);
	if (sa == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Mov(dst64, a64::XRegister(EEREC_T));
		else
			armLoad(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
		return;
	}
	armAsm->Asr(dst64, getShiftSrcT64(info), sa);
}

static void recDSRA_(int info)
{
	recDSRAs_(info, _Sa_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRA, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

///// DSLL32
static void recDSLL32_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] << (_Sa_ + 32));
}

static void recDSLL32_(int info)
{
	recDSLLs_(info, _Sa_ + 32);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSLL32, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

//// DSRL32
static void recDSRL32_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] >> (_Sa_ + 32));
}

static void recDSRL32_(int info)
{
	recDSRLs_(info, _Sa_ + 32);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRL32, XMMINFO_WRITED | XMMINFO_READT);

//// DSRA32
static void recDSRA32_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (u64)(g_cpuConstRegs[_Rt_].SD[0] >> (_Sa_ + 32));
}

static void recDSRA32_(int info)
{
	recDSRAs_(info, _Sa_ + 32);
}

EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRA32, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

/*********************************************************
* Shift arithmetic with variant register shift           *
* Format:  OP rd, rt, rs                                 *
*********************************************************/

namespace
{
    enum class LogicalShift
    {
        xSHL,
        xSHR,
        xSAR
    };
} // namespace

static void recShiftV_constt(int info, const LogicalShift shift)
{
	pxAssert(_Rs_ != 0);

	const a64::Register sreg = getShiftSrcS32(info);
	const a64::Register reg32 = a64::WRegister(EEREC_D);
	const a64::Register ctmp = sreg.Is(reg32) ? EAX : reg32;

	armAsm->Mov(ctmp, g_cpuConstRegs[_Rt_].UL[0]);
	switch (shift)
	{
		case LogicalShift::xSHL:
			armAsm->Lsl(reg32, ctmp, sreg);
			break;
		case LogicalShift::xSHR:
			armAsm->Lsr(reg32, ctmp, sreg);
			break;
		case LogicalShift::xSAR:
			armAsm->Asr(reg32, ctmp, sreg);
			break;
	}
	armAsm->Sxtw(a64::XRegister(EEREC_D), reg32);
}

static void recShiftV(int info, const LogicalShift shift)
{
	pxAssert(_Rs_ != 0);

	// Note: getShiftSrcS32 and getShiftSrcT32 cannot both use RAX because armLoad uses RAX, so if both S and T
	// are in memory, load S directly into ECX before loading T into EAX.
	a64::Register sreg_safe = ECX;
	if (!(info & PROCESS_EE_S) && !(info & PROCESS_EE_T))
		armLoad(ECX, PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
	else
		sreg_safe = getShiftSrcS32(info);
	const a64::Register treg = getShiftSrcT32(info);
	const a64::Register reg32 = a64::WRegister(EEREC_D);

	switch (shift)
	{
		case LogicalShift::xSHL:
			armAsm->Lsl(reg32, treg, sreg_safe);
			break;
		case LogicalShift::xSHR:
			armAsm->Lsr(reg32, treg, sreg_safe);
			break;
		case LogicalShift::xSAR:
			armAsm->Asr(reg32, treg, sreg_safe);
			break;
	}
	armAsm->Sxtw(a64::XRegister(EEREC_D), reg32);
}

static void recDShiftV_constt(int info, const LogicalShift shift)
{
	pxAssert(_Rs_ != 0);

	const a64::Register sreg = getShiftSrcS64(info);
	const a64::Register reg64 = a64::XRegister(EEREC_D);
	const a64::Register ctmp = sreg.Is(reg64) ? RAX : reg64;

	armAsm->Mov(ctmp, g_cpuConstRegs[_Rt_].SD[0]);
	switch (shift)
	{
		case LogicalShift::xSHL:
			armAsm->Lsl(reg64, ctmp, sreg);
			break;
		case LogicalShift::xSHR:
			armAsm->Lsr(reg64, ctmp, sreg);
			break;
		case LogicalShift::xSAR:
			armAsm->Asr(reg64, ctmp, sreg);
			break;
	}
}

static void recDShiftV(int info, const LogicalShift shift)
{
	pxAssert(_Rs_ != 0);

	a64::Register sreg_safe = RCX;
	if (!(info & PROCESS_EE_S) && !(info & PROCESS_EE_T))
		armLoad(RCX, PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
	else
		sreg_safe = getShiftSrcS64(info);
	const a64::Register treg = getShiftSrcT64(info);
	const a64::Register reg64 = a64::XRegister(EEREC_D);

	switch (shift)
	{
		case LogicalShift::xSHL:
			armAsm->Lsl(reg64, treg, sreg_safe);
			break;
		case LogicalShift::xSHR:
			armAsm->Lsr(reg64, treg, sreg_safe);
			break;
		case LogicalShift::xSAR:
			armAsm->Asr(reg64, treg, sreg_safe);
			break;
	}
}

//// SLLV
static void recSLLV_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].UL[0] << (g_cpuConstRegs[_Rs_].UL[0] & 0x1f));
}

static void recSLLV_consts(int info)
{
	recSLLs_(info, g_cpuConstRegs[_Rs_].UL[0] & 0x1f);
}

static void recSLLV_constt(int info)
{
	recShiftV_constt(info, LogicalShift::xSHL);
}

static void recSLLV_(int info)
{
	recShiftV(info, LogicalShift::xSHL);
}

EERECOMPILE_CODERC0(SLLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

//// SRLV
static void recSRLV_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].UL[0] >> (g_cpuConstRegs[_Rs_].UL[0] & 0x1f));
}

static void recSRLV_consts(int info)
{
	recSRLs_(info, g_cpuConstRegs[_Rs_].UL[0] & 0x1f);
}

static void recSRLV_constt(int info)
{
	recShiftV_constt(info, LogicalShift::xSHR);
}

static void recSRLV_(int info)
{
	recShiftV(info, LogicalShift::xSHR);
}

EERECOMPILE_CODERC0(SRLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

//// SRAV
static void recSRAV_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s32)(g_cpuConstRegs[_Rt_].SL[0] >> (g_cpuConstRegs[_Rs_].UL[0] & 0x1f));
}

static void recSRAV_consts(int info)
{
	recSRAs_(info, g_cpuConstRegs[_Rs_].UL[0] & 0x1f);
}

static void recSRAV_constt(int info)
{
	recShiftV_constt(info, LogicalShift::xSAR);
}

static void recSRAV_(int info)
{
	recShiftV(info, LogicalShift::xSAR);
}

EERECOMPILE_CODERC0(SRAV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

//// DSLLV
static void recDSLLV_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] << (g_cpuConstRegs[_Rs_].UL[0] & 0x3f));
}

static void recDSLLV_consts(int info)
{
	int sa = g_cpuConstRegs[_Rs_].UL[0] & 0x3f;
	recDSLLs_(info, sa);
}

static void recDSLLV_constt(int info)
{
	recDShiftV_constt(info, LogicalShift::xSHL);
}

static void recDSLLV_(int info)
{
	recDShiftV(info, LogicalShift::xSHL);
}

EERECOMPILE_CODERC0(DSLLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// DSRLV
static void recDSRLV_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = (u64)(g_cpuConstRegs[_Rt_].UD[0] >> (g_cpuConstRegs[_Rs_].UL[0] & 0x3f));
}

static void recDSRLV_consts(int info)
{
	int sa = g_cpuConstRegs[_Rs_].UL[0] & 0x3f;
	recDSRLs_(info, sa);
}

static void recDSRLV_constt(int info)
{
	recDShiftV_constt(info, LogicalShift::xSHR);
}

static void recDSRLV_(int info)
{
	recDShiftV(info, LogicalShift::xSHR);
}

EERECOMPILE_CODERC0(DSRLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// DSRAV
static void recDSRAV_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = (s64)(g_cpuConstRegs[_Rt_].SD[0] >> (g_cpuConstRegs[_Rs_].UL[0] & 0x3f));
}

static void recDSRAV_consts(int info)
{
	int sa = g_cpuConstRegs[_Rs_].UL[0] & 0x3f;
	recDSRAs_(info, sa);
}

static void recDSRAV_constt(int info)
{
	recDShiftV_constt(info, LogicalShift::xSAR);
}

static void recDSRAV_(int info)
{
	recDShiftV(info, LogicalShift::xSAR);
}

EERECOMPILE_CODERC0(DSRAV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
