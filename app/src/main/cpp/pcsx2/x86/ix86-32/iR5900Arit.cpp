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
* Register arithmetic                                    *
* Format:  OP rd, rs, rt                                 *
*********************************************************/

// TODO: overflow checks

#ifndef ARITHMETIC_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(ADD, _Rd_);
REC_FUNC_DEL(ADDU, _Rd_);
REC_FUNC_DEL(DADD, _Rd_);
REC_FUNC_DEL(DADDU, _Rd_);
REC_FUNC_DEL(SUB, _Rd_);
REC_FUNC_DEL(SUBU, _Rd_);
REC_FUNC_DEL(DSUB, _Rd_);
REC_FUNC_DEL(DSUBU, _Rd_);
REC_FUNC_DEL(AND, _Rd_);
REC_FUNC_DEL(OR, _Rd_);
REC_FUNC_DEL(XOR, _Rd_);
REC_FUNC_DEL(NOR, _Rd_);
REC_FUNC_DEL(SLT, _Rd_);
REC_FUNC_DEL(SLTU, _Rd_);

#else

static void recMoveStoD(int info)
{
	if (info & PROCESS_EE_S) {
//        xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
        armAsm->Mov(a64::WRegister(EEREC_D), a64::WRegister(EEREC_S));
    }
	else {
//        xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[_Rs_].UL[0]]);
        armLoad(a64::WRegister(EEREC_D), PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
    }
}

static void recMoveStoD64(int info)
{
	if (info & PROCESS_EE_S) {
//        xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
        armAsm->Mov(a64::XRegister(EEREC_D), a64::XRegister(EEREC_S));
    }
	else {
//        xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[_Rs_].UD[0]]);
        armLoad(a64::XRegister(EEREC_D), PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
    }
}

static void recMoveTtoD(int info)
{
	if (info & PROCESS_EE_T) {
//        xMOV(xRegister32(EEREC_D), xRegister32(EEREC_T));
        armAsm->Mov(a64::WRegister(EEREC_D), a64::WRegister(EEREC_T));
    }
	else {
//        xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[_Rt_].UL[0]]);
        armLoad(a64::WRegister(EEREC_D), PTR_CPU(cpuRegs.GPR.r[_Rt_].UL[0]));
    }
}

static void recMoveTtoD64(int info)
{
	if (info & PROCESS_EE_T) {
//        xMOV(xRegister64(EEREC_D), xRegister64(EEREC_T));
        armAsm->Mov(a64::XRegister(EEREC_D), a64::XRegister(EEREC_T));
    }
	else {
//        xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[_Rt_].UD[0]]);
        armLoad(a64::XRegister(EEREC_D), PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
    }
}

//// ADD
static void recADD_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = s64(s32(g_cpuConstRegs[_Rs_].UL[0] + g_cpuConstRegs[_Rt_].UL[0]));
}

// s is constant
static void recADD_consts(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s32 cval = g_cpuConstRegs[_Rs_].SL[0];
	const a64::XRegister dst64(EEREC_D);
	if (cval == 0)
	{
		if (info & PROCESS_EE_T)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_T));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rt_].SL[0]));
		return;
	}
	const a64::WRegister dst32(EEREC_D);
	const a64::Register src32 = (info & PROCESS_EE_T) ? a64::Register(a64::WRegister(EEREC_T)) : armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UL[0]));
	armAsm->Add(dst32, src32, cval);
	armAsm->Sxtw(dst64, dst32);
}

// t is constant
static void recADD_constt(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s32 cval = g_cpuConstRegs[_Rt_].SL[0];
	const a64::XRegister dst64(EEREC_D);
	if (cval == 0)
	{
		if (info & PROCESS_EE_S)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_S));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rs_].SL[0]));
		return;
	}
	const a64::WRegister dst32(EEREC_D);
	const a64::Register src32 = (info & PROCESS_EE_S) ? a64::Register(a64::WRegister(EEREC_S)) : armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
	armAsm->Add(dst32, src32, cval);
	armAsm->Sxtw(dst64, dst32);
}

// nothing is constant
static void recADD_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::WRegister reg32(EEREC_D);

	if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		armAsm->Add(reg32, a64::WRegister(EEREC_S), a64::WRegister(EEREC_T));
	else if (info & PROCESS_EE_S)
		armAsm->Add(reg32, a64::WRegister(EEREC_S), armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	else if (info & PROCESS_EE_T)
		armAsm->Add(reg32, a64::WRegister(EEREC_T), armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0])));
	else
	{
		armLoad(reg32, PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
		armAsm->Add(reg32, reg32, armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	}

	armAsm->Sxtw(a64::XRegister(EEREC_D), reg32);
}

EERECOMPILE_CODERC0(ADD, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

//// ADDU
void recADDU(void)
{
	recADD();
}

//// DADD
void recDADD_const(void)
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] + g_cpuConstRegs[_Rt_].UD[0];
}

// s is constant
static void recDADD_consts(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s64 cval = g_cpuConstRegs[_Rs_].SD[0];
	if (cval == 0)
	{
		recMoveTtoD64(info);
		return;
	}
	const a64::Register src64 = (info & PROCESS_EE_T) ? a64::Register(a64::XRegister(EEREC_T)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0]));
	armAsm->Add(a64::XRegister(EEREC_D), src64, cval);
}

// t is constant
static void recDADD_constt(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s64 cval = g_cpuConstRegs[_Rt_].SD[0];
	if (cval == 0)
	{
		recMoveStoD64(info);
		return;
	}
	const a64::Register src64 = (info & PROCESS_EE_S) ? a64::Register(a64::XRegister(EEREC_S)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
	armAsm->Add(a64::XRegister(EEREC_D), src64, cval);
}

// nothing is constant
static void recDADD_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::XRegister reg64(EEREC_D);

	if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		armAsm->Add(reg64, a64::XRegister(EEREC_S), a64::XRegister(EEREC_T));
	else if (info & PROCESS_EE_S)
		armAsm->Add(reg64, a64::XRegister(EEREC_S), armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	else if (info & PROCESS_EE_T)
		armAsm->Add(reg64, a64::XRegister(EEREC_T), armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0])));
	else
	{
		armLoad(reg64, PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
		armAsm->Add(reg64, reg64, armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	}
}

EERECOMPILE_CODERC0(DADD, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT | XMMINFO_64BITOP);

//// DADDU
void recDADDU(void)
{
	recDADD();
}

//// SUB

static void recSUB_const()
{
	g_cpuConstRegs[_Rd_].SD[0] = s64(s32(g_cpuConstRegs[_Rs_].UL[0] - g_cpuConstRegs[_Rt_].UL[0]));
}

static void recSUB_consts(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s32 sval = g_cpuConstRegs[_Rs_].SL[0];
	const a64::WRegister dst32(EEREC_D);
	const a64::Register src32 = (info & PROCESS_EE_T) ? a64::Register(a64::WRegister(EEREC_T)) : armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].SL[0]));
	if (sval == 0)
	{
		armAsm->Neg(dst32, src32);
	}
	else
	{
		// Note: if T was loaded into EAX via armLoad, use ECX for sval so src32 isn't overwritten.
		const a64::Register stmp = src32.Is(EAX) ? ECX : EAX;
		armAsm->Mov(stmp, sval);
		armAsm->Sub(dst32, stmp, src32);
	}

	armAsm->Sxtw(a64::XRegister(EEREC_D), dst32);
}

static void recSUB_constt(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s32 tval = g_cpuConstRegs[_Rt_].SL[0];
	const a64::XRegister dst64(EEREC_D);
	if (tval == 0)
	{
		if (info & PROCESS_EE_S)
			armAsm->Sxtw(dst64, a64::WRegister(EEREC_S));
		else
			armLoadsw(dst64, PTR_CPU(cpuRegs.GPR.r[_Rs_].SL[0]));
		return;
	}

	const a64::WRegister dst32(EEREC_D);
	const a64::Register src32 = (info & PROCESS_EE_S) ? a64::Register(a64::WRegister(EEREC_S)) : armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
	armAsm->Sub(dst32, src32, tval);
	armAsm->Sxtw(dst64, dst32);
}

static void recSUB_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const a64::WRegister reg32(EEREC_D);

	if (_Rs_ == _Rt_)
	{
		armAsm->Mov(reg32, 0);
		return;
	}

	if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		armAsm->Sub(reg32, a64::WRegister(EEREC_S), a64::WRegister(EEREC_T));
	else if (info & PROCESS_EE_S)
		armAsm->Sub(reg32, a64::WRegister(EEREC_S), armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UL[0])));
	else if (info & PROCESS_EE_T)
		armAsm->Sub(reg32, armLoad(PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0])), a64::WRegister(EEREC_T));
	else
	{
		armLoad(reg32, PTR_CPU(cpuRegs.GPR.r[_Rs_].UL[0]));
		armAsm->Sub(reg32, reg32, armLoad(PTR_CPU(cpuRegs.GPR.r[_Rt_].UL[0])));
	}
	armAsm->Sxtw(a64::XRegister(EEREC_D), reg32);
}

EERECOMPILE_CODERC0(SUB, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

//// SUBU
void recSUBU(void)
{
	recSUB();
}

//// DSUB
static void recDSUB_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] - g_cpuConstRegs[_Rt_].UD[0];
}

static void recDSUB_consts(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s64 sval = g_cpuConstRegs[_Rs_].SD[0];
	const a64::XRegister dst64(EEREC_D);
	const a64::Register src64 = (info & PROCESS_EE_T) ? a64::Register(a64::XRegister(EEREC_T)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].SD[0]));
	if (sval == 0)
	{
		armAsm->Neg(dst64, src64);
		return;
	}
	const a64::Register stmp = src64.Is(RAX) ? RCX : RAX;
	armAsm->Mov(stmp, sval);
	armAsm->Sub(dst64, stmp, src64);
}

static void recDSUB_constt(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s64 tval = g_cpuConstRegs[_Rt_].SD[0];
	if (tval == 0)
	{
		recMoveStoD64(info);
		return;
	}
	const a64::Register src64 = (info & PROCESS_EE_S) ? a64::Register(a64::XRegister(EEREC_S)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
	armAsm->Sub(a64::XRegister(EEREC_D), src64, tval);
}

static void recDSUB_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	if (_Rs_ == _Rt_)
	{
		armAsm->Mov(a64::WRegister(EEREC_D), 0);
		return;
	}

	const a64::XRegister reg64(EEREC_D);
	if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		armAsm->Sub(reg64, a64::XRegister(EEREC_S), a64::XRegister(EEREC_T));
	else if (info & PROCESS_EE_S)
		armAsm->Sub(reg64, a64::XRegister(EEREC_S), armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	else if (info & PROCESS_EE_T)
		armAsm->Sub(reg64, armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0])), a64::XRegister(EEREC_T));
	else
	{
		armLoad(reg64, PTR_CPU(cpuRegs.GPR.r[_Rs_].UD[0]));
		armAsm->Sub(reg64, reg64, armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));
	}
}

EERECOMPILE_CODERC0(DSUB, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// DSUBU
void recDSUBU(void)
{
	recDSUB();
}

namespace
{
enum class LogicalOp
{
	AND,
	OR,
	XOR,
	NOR,
    BAD
};
} // namespace

static void recLogicalOp_constv(LogicalOp op, int info, int creg, u32 vreg, int regv)
{
	pxAssert(!(info & PROCESS_EE_XMM));

//	xImpl_G1Logic bad{};
//	const xImpl_G1Logic& xOP = op == LogicalOp::AND ? xAND : op == LogicalOp::OR ? xOR :
//														 op == LogicalOp::XOR    ? xXOR :
//														 op == LogicalOp::NOR    ? xOR :
//                                                                                   bad;
    const LogicalOp xOP = op == LogicalOp::AND ? LogicalOp::AND : op == LogicalOp::OR ? LogicalOp::OR :
                                                                  op == LogicalOp::XOR    ? LogicalOp::XOR :
                                                                  op == LogicalOp::NOR    ? LogicalOp::OR :
                                                                  LogicalOp::BAD;
	s64 fixedInput, fixedOutput, identityInput;
	bool hasFixed = true;
	switch (op)
	{
		case LogicalOp::AND:
			fixedInput = 0;
			fixedOutput = 0;
			identityInput = -1;
			break;
		case LogicalOp::OR:
			fixedInput = -1;
			fixedOutput = -1;
			identityInput = 0;
			break;
		case LogicalOp::XOR:
			hasFixed = false;
			identityInput = 0;
			break;
		case LogicalOp::NOR:
			fixedInput = -1;
			fixedOutput = 0;
			identityInput = 0;
			break;
		default:
			pxAssert(0);
	}

	GPR_reg64 cval = g_cpuConstRegs[creg];

    auto reg64 = a64::XRegister(EEREC_D);

	if (hasFixed && cval.SD[0] == fixedInput)
	{
		armAsm->Mov(reg64, fixedOutput);
	}
	else
	{
		const a64::Register src64 = (regv >= 0) ? a64::Register(a64::XRegister(regv)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[vreg].UD[0]));
		if (cval.SD[0] == identityInput)
		{
			if (op == LogicalOp::NOR)
				armAsm->Mvn(reg64, src64);
			else if (!reg64.Is(src64))
				armAsm->Mov(reg64, src64);
		}
		else
		{
			switch (xOP)
			{
				case LogicalOp::AND:
					armAsm->And(reg64, src64, cval.UD[0]);
					break;
				case LogicalOp::NOR:
				case LogicalOp::OR:
					armAsm->Orr(reg64, src64, cval.UD[0]);
					break;
				case LogicalOp::XOR:
					armAsm->Eor(reg64, src64, cval.UD[0]);
					break;
				case LogicalOp::BAD:
					break;
			}
			if (op == LogicalOp::NOR)
				armAsm->Mvn(reg64, reg64);
		}
	}
}

static void recLogicalOp(LogicalOp op, int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const LogicalOp xOP = op == LogicalOp::AND ? LogicalOp::AND : op == LogicalOp::OR  ? LogicalOp::OR :
	                                                              op == LogicalOp::XOR ? LogicalOp::XOR :
	                                                              op == LogicalOp::NOR ? LogicalOp::OR :
	                                                                                     LogicalOp::BAD;

	u32 rs = _Rs_, rt = _Rt_;
	int regs = (info & PROCESS_EE_S) ? EEREC_S : -1, regt = (info & PROCESS_EE_T) ? EEREC_T : -1;
	if (regs < 0 && regt >= 0)
	{
		std::swap(rs, rt);
		std::swap(regs, regt);
	}

	const a64::XRegister reg64(EEREC_D);
	if (rs == rt)
	{
		if (op == LogicalOp::XOR)
		{
			armAsm->Mov(a64::WRegister(EEREC_D), 0);
			return;
		}
		const a64::Register src64 = (regs >= 0) ? a64::Register(a64::XRegister(regs)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[rs].UD[0]));
		if (op == LogicalOp::NOR)
			armAsm->Mvn(reg64, src64);
		else if (!reg64.Is(src64))
			armAsm->Mov(reg64, src64);
		return;
	}

	a64::Register src_s = a64::NoReg;
	if (regs >= 0)
	{
		src_s = a64::XRegister(regs);
	}
	else
	{
		// Both operands are in memory; load rs directly into reg64 so armLoad64(rt) can safely use RAX.
		armLoad(reg64, PTR_CPU(cpuRegs.GPR.r[rs].UD[0]));
		src_s = reg64;
	}
	const a64::Register src_t = (regt >= 0) ? a64::Register(a64::XRegister(regt)) : armLoad64(PTR_CPU(cpuRegs.GPR.r[rt].UD[0]));

	switch (xOP)
	{
		case LogicalOp::AND:
			armAsm->And(reg64, src_s, src_t);
			break;
		case LogicalOp::NOR:
		case LogicalOp::OR:
			armAsm->Orr(reg64, src_s, src_t);
			break;
		case LogicalOp::XOR:
			armAsm->Eor(reg64, src_s, src_t);
			break;
		case LogicalOp::BAD:
			break;
	}

	if (op == LogicalOp::NOR)
		armAsm->Mvn(reg64, reg64);
}

//// AND
static void recAND_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] & g_cpuConstRegs[_Rt_].UD[0];
}

static void recAND_consts(int info)
{
	recLogicalOp_constv(LogicalOp::AND, info, _Rs_, _Rt_, (info & PROCESS_EE_T) ? EEREC_T : -1);
}

static void recAND_constt(int info)
{
	recLogicalOp_constv(LogicalOp::AND, info, _Rt_, _Rs_, (info & PROCESS_EE_S) ? EEREC_S : -1);
}

static void recAND_(int info)
{
	recLogicalOp(LogicalOp::AND, info);
}

EERECOMPILE_CODERC0(AND, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// OR
static void recOR_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] | g_cpuConstRegs[_Rt_].UD[0];
}

static void recOR_consts(int info)
{
	recLogicalOp_constv(LogicalOp::OR, info, _Rs_, _Rt_, (info & PROCESS_EE_T) ? EEREC_T : -1);
}

static void recOR_constt(int info)
{
	recLogicalOp_constv(LogicalOp::OR, info, _Rt_, _Rs_, (info & PROCESS_EE_S) ? EEREC_S : -1);
}

static void recOR_(int info)
{
	recLogicalOp(LogicalOp::OR, info);
}

EERECOMPILE_CODERC0(OR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// XOR
static void recXOR_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] ^ g_cpuConstRegs[_Rt_].UD[0];
}

static void recXOR_consts(int info)
{
	recLogicalOp_constv(LogicalOp::XOR, info, _Rs_, _Rt_, (info & PROCESS_EE_T) ? EEREC_T : -1);
}

static void recXOR_constt(int info)
{
	recLogicalOp_constv(LogicalOp::XOR, info, _Rt_, _Rs_, (info & PROCESS_EE_S) ? EEREC_S : -1);
}

static void recXOR_(int info)
{
	recLogicalOp(LogicalOp::XOR, info);
}

EERECOMPILE_CODERC0(XOR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// NOR
static void recNOR_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = ~(g_cpuConstRegs[_Rs_].UD[0] | g_cpuConstRegs[_Rt_].UD[0]);
}

static void recNOR_consts(int info)
{
	recLogicalOp_constv(LogicalOp::NOR, info, _Rs_, _Rt_, (info & PROCESS_EE_T) ? EEREC_T : -1);
}

static void recNOR_constt(int info)
{
	recLogicalOp_constv(LogicalOp::NOR, info, _Rt_, _Rs_, (info & PROCESS_EE_S) ? EEREC_S : -1);
}

static void recNOR_(int info)
{
	recLogicalOp(LogicalOp::NOR, info);
}

EERECOMPILE_CODERC0(NOR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

//// SLT - test with silent hill, lemans
static void recSLT_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].SD[0] < g_cpuConstRegs[_Rt_].SD[0];
}

static void recSLTs_const(int info, int sign, int st)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	const s64 cval = g_cpuConstRegs[st ? _Rt_ : _Rs_].SD[0];
	const a64::Condition SET = st ? (sign ? a64::Condition::lt : a64::Condition::cc) : (sign ? a64::Condition::gt : a64::Condition::hi);
	const int regs = st ? ((info & PROCESS_EE_S) ? EEREC_S : -1) : ((info & PROCESS_EE_T) ? EEREC_T : -1);

	if (regs >= 0)
		armAsm->Cmp(a64::XRegister(regs), cval);
	else
		armAsm->Cmp(armLoad64(PTR_CPU(cpuRegs.GPR.r[st ? _Rs_ : _Rt_].UD[0])), cval);

	armAsm->Cset(a64::WRegister(EEREC_D), SET);
}

static void recSLTs_(int info, int sign)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	if (_Rs_ == _Rt_)
	{
		armAsm->Mov(a64::WRegister(EEREC_D), 0);
		return;
	}

	const a64::Condition SET = sign ? a64::Condition::lt : a64::Condition::cc;
	const int regs = (info & PROCESS_EE_S) ? EEREC_S : _allocX86reg(X86TYPE_GPR, _Rs_, MODE_READ);

	if (info & PROCESS_EE_T)
		armAsm->Cmp(a64::XRegister(regs), a64::XRegister(EEREC_T));
	else
		armAsm->Cmp(a64::XRegister(regs), armLoad64(PTR_CPU(cpuRegs.GPR.r[_Rt_].UD[0])));

	armAsm->Cset(a64::WRegister(EEREC_D), SET);
}

static void recSLT_consts(int info)
{
	recSLTs_const(info, 1, 0);
}

static void recSLT_constt(int info)
{
	recSLTs_const(info, 1, 1);
}

static void recSLT_(int info)
{
	recSLTs_(info, 1);
}

EERECOMPILE_CODERC0(SLT, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_NORENAME);

// SLTU - test with silent hill, lemans
static void recSLTU_const()
{
	g_cpuConstRegs[_Rd_].UD[0] = g_cpuConstRegs[_Rs_].UD[0] < g_cpuConstRegs[_Rt_].UD[0];
}

static void recSLTU_consts(int info)
{
	recSLTs_const(info, 0, 0);
}

static void recSLTU_constt(int info)
{
	recSLTs_const(info, 0, 1);
}

static void recSLTU_(int info)
{
	recSLTs_(info, 0);
}

EERECOMPILE_CODERC0(SLTU, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_NORENAME);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
