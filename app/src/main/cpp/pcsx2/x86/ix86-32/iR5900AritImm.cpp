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
* Arithmetic with immediate operand                      *
* Format:  OP rt, rs, immediate                          *
*********************************************************/

#ifndef ARITHMETICIMM_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(ADDI, _Rt_);
REC_FUNC_DEL(ADDIU, _Rt_);
REC_FUNC_DEL(DADDI, _Rt_);
REC_FUNC_DEL(DADDIU, _Rt_);
REC_FUNC_DEL(ANDI, _Rt_);
REC_FUNC_DEL(ORI, _Rt_);
REC_FUNC_DEL(XORI, _Rt_);

REC_FUNC_DEL(SLTI, _Rt_);
REC_FUNC_DEL(SLTIU, _Rt_);

#else

static void recMoveStoT(int info)
{
	if (info & PROCESS_EE_S) {
//        xMOV(xRegister32(EEREC_T), xRegister32(EEREC_S));
        armAsm->Mov(a64::WRegister(EEREC_T), a64::WRegister(EEREC_S));
    }
	else {
//        xMOV(xRegister32(EEREC_T), ptr32[&cpuRegs.GPR.r[_Rs_].UL[0]]);
        armLoad(a64::WRegister(EEREC_T), PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
    }
}

static void recMoveStoT64(int info)
{
	if (info & PROCESS_EE_S) {
//        xMOV(xRegister64(EEREC_T), xRegister64(EEREC_S));
        armAsm->Mov(a64::XRegister(EEREC_T), a64::XRegister(EEREC_S));
    }
	else {
//        xMOV(xRegister64(EEREC_T), ptr64[&cpuRegs.GPR.r[_Rs_].UD[0]]);
        armLoad(a64::XRegister(EEREC_T), PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
    }
}

//// ADDI
static void recADDI_const(void)
{
	g_cpuConstRegs[_Rt_].SD[0] = s64(s32(g_cpuConstRegs[_Rs_].UL[0] + u32(s32(_Imm_))));
}

static void recADDI_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));
	const a64::XRegister dst64(EEREC_T);
	if (_Imm_ == 0)
	{
		if (info & PROCESS_EE_S)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_S));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rs_].SL[0]));
		return;
	}

	const a64::WRegister dst32(EEREC_T);
	const a64::Register src32 = (info & PROCESS_EE_S) ? a64::Register(a64::WRegister(EEREC_S)) : armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
	armAsm->Add(dst32, src32, _Imm_);
	armAsm->Sxtw(dst64, dst32);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ADDI, XMMINFO_WRITET | XMMINFO_READS);

////////////////////////////////////////////////////
void recADDIU()
{
	recADDI();
}

////////////////////////////////////////////////////
static void recDADDI_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] + u64(s64(_Imm_));
}

static void recDADDI_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));
	if (_Imm_ == 0)
	{
		recMoveStoT64(info);
		return;
	}
	const a64::Register src64 = (info & PROCESS_EE_S) ? a64::Register(a64::XRegister(EEREC_S)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
	armAsm->Add(a64::XRegister(EEREC_T), src64, _Imm_);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, DADDI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

//// DADDIU
void recDADDIU()
{
	recDADDI();
}

//// SLTIU
static void recSLTIU_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] < (u64)(_Imm_);
}

static void recSLTIU_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	if (info & PROCESS_EE_S)
		armAsm->Cmp(a64::XRegister(EEREC_S), _Imm_);
	else
		armAsm->Cmp(armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0])), _Imm_);

	armAsm->Cset(a64::WRegister(EEREC_T), a64::Condition::cc);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, SLTIU, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP | XMMINFO_NORENAME);

//// SLTI
static void recSLTI_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].SD[0] < (s64)(_Imm_);
}

static void recSLTI_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	if (info & PROCESS_EE_S)
		armAsm->Cmp(a64::XRegister(EEREC_S), _Imm_);
	else
		armAsm->Cmp(armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0])), _Imm_);

	armAsm->Cset(a64::WRegister(EEREC_T), a64::Condition::lt);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, SLTI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP | XMMINFO_NORENAME);

//// ANDI
static void recANDI_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] & (u64)_ImmU_; // Zero-extended Immediate
}

namespace
{
enum class LogicalOp
{
	AND,
	OR,
	XOR
};
} // namespace

static void recLogicalOpI(int info, LogicalOp op)
{
	if (_ImmU_ != 0)
	{
		const a64::XRegister dst64(EEREC_T);
		const a64::Register src64 = (info & PROCESS_EE_S) ? a64::Register(a64::XRegister(EEREC_S)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));

		switch (op)
		{
			case LogicalOp::AND:
				armAsm->And(dst64, src64, _ImmU_);
				break;
			case LogicalOp::OR:
				armAsm->Orr(dst64, src64, _ImmU_);
				break;
			case LogicalOp::XOR:
				armAsm->Eor(dst64, src64, _ImmU_);
				break;
		}
	}
	else
	{
		if (op == LogicalOp::AND)
			armAsm->Mov(a64::WRegister(EEREC_T), 0);
		else
			recMoveStoT64(info);
	}
}

static void recANDI_(int info)
{
	recLogicalOpI(info, LogicalOp::AND);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ANDI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

////////////////////////////////////////////////////
static void recORI_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] | (u64)_ImmU_; // Zero-extended Immediate
}

static void recORI_(int info)
{
	recLogicalOpI(info, LogicalOp::OR);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ORI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

////////////////////////////////////////////////////
static void recXORI_const()
{
	g_cpuConstRegs[_Rt_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] ^ (u64)_ImmU_; // Zero-extended Immediate
}

static void recXORI_(int info)
{
	recLogicalOpI(info, LogicalOp::XOR);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, XORI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
