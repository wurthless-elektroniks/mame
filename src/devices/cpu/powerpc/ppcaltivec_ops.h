// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ppcaltivec_ops.h

    The AltiVec instructions, for the recompiler and the disassembler.

***************************************************************************/
#ifndef MAME_CPU_POWERPC_PPCALTIVEC_OPS_H
#define MAME_CPU_POWERPC_PPCALTIVEC_OPS_H

#pragma once


namespace ppc_altivec_ops {

enum form : u8
{
	// primary opcode 4
	VD_VA_VB,
	VD_VB,
	VD_VA_VB_VC,
	VD_VA_VC_VB,        // same fields, but the assembler syntax has the addend last
	VD_VA_VB_SH,
	VD_VB_UIMM,
	VD_SIMM,
	COMPARE,            // vD,vA,vB with a record bit
	VD,
	VB,

	// primary opcode 31
	VD_RA_RB,
	LOAD,
	STORE,
	STREAM,             // dst, dstt, dstst, dststt
	STREAM_STOP         // dss, dssall
};

struct opcode
{
	char const *name;
	u8          primary;
	u16         xo;
	form        format;
	bool        saturates;      // can set VSCR[SAT]
};

inline constexpr opcode table[] =
{
	// integer add and subtract
	{ "vaddubm",      4, 0x000, VD_VA_VB,     false },
	{ "vadduhm",      4, 0x040, VD_VA_VB,     false },
	{ "vadduwm",      4, 0x080, VD_VA_VB,     false },
	{ "vaddubs",      4, 0x200, VD_VA_VB,     true  },
	{ "vadduhs",      4, 0x240, VD_VA_VB,     true  },
	{ "vadduws",      4, 0x280, VD_VA_VB,     true  },
	{ "vaddsbs",      4, 0x300, VD_VA_VB,     true  },
	{ "vaddshs",      4, 0x340, VD_VA_VB,     true  },
	{ "vaddsws",      4, 0x380, VD_VA_VB,     true  },
	{ "vaddcuw",      4, 0x180, VD_VA_VB,     false },
	{ "vsububm",      4, 0x400, VD_VA_VB,     false },
	{ "vsubuhm",      4, 0x440, VD_VA_VB,     false },
	{ "vsubuwm",      4, 0x480, VD_VA_VB,     false },
	{ "vsububs",      4, 0x600, VD_VA_VB,     true  },
	{ "vsubuhs",      4, 0x640, VD_VA_VB,     true  },
	{ "vsubuws",      4, 0x680, VD_VA_VB,     true  },
	{ "vsubsbs",      4, 0x700, VD_VA_VB,     true  },
	{ "vsubshs",      4, 0x740, VD_VA_VB,     true  },
	{ "vsubsws",      4, 0x780, VD_VA_VB,     true  },
	{ "vsubcuw",      4, 0x580, VD_VA_VB,     false },

	// average, maximum, minimum
	{ "vavgub",       4, 0x402, VD_VA_VB,     false },
	{ "vavguh",       4, 0x442, VD_VA_VB,     false },
	{ "vavguw",       4, 0x482, VD_VA_VB,     false },
	{ "vavgsb",       4, 0x502, VD_VA_VB,     false },
	{ "vavgsh",       4, 0x542, VD_VA_VB,     false },
	{ "vavgsw",       4, 0x582, VD_VA_VB,     false },
	{ "vmaxub",       4, 0x002, VD_VA_VB,     false },
	{ "vmaxuh",       4, 0x042, VD_VA_VB,     false },
	{ "vmaxuw",       4, 0x082, VD_VA_VB,     false },
	{ "vmaxsb",       4, 0x102, VD_VA_VB,     false },
	{ "vmaxsh",       4, 0x142, VD_VA_VB,     false },
	{ "vmaxsw",       4, 0x182, VD_VA_VB,     false },
	{ "vminub",       4, 0x202, VD_VA_VB,     false },
	{ "vminuh",       4, 0x242, VD_VA_VB,     false },
	{ "vminuw",       4, 0x282, VD_VA_VB,     false },
	{ "vminsb",       4, 0x302, VD_VA_VB,     false },
	{ "vminsh",       4, 0x342, VD_VA_VB,     false },
	{ "vminsw",       4, 0x382, VD_VA_VB,     false },

	// multiply and sum across
	{ "vmuloub",      4, 0x008, VD_VA_VB,     false },
	{ "vmulouh",      4, 0x048, VD_VA_VB,     false },
	{ "vmulosb",      4, 0x108, VD_VA_VB,     false },
	{ "vmulosh",      4, 0x148, VD_VA_VB,     false },
	{ "vmuleub",      4, 0x208, VD_VA_VB,     false },
	{ "vmuleuh",      4, 0x248, VD_VA_VB,     false },
	{ "vmulesb",      4, 0x308, VD_VA_VB,     false },
	{ "vmulesh",      4, 0x348, VD_VA_VB,     false },
	{ "vmhaddshs",    4, 0x020, VD_VA_VB_VC,  true  },
	{ "vmhraddshs",   4, 0x021, VD_VA_VB_VC,  true  },
	{ "vmladduhm",    4, 0x022, VD_VA_VB_VC,  false },
	{ "vmsumubm",     4, 0x024, VD_VA_VB_VC,  false },
	{ "vmsummbm",     4, 0x025, VD_VA_VB_VC,  false },
	{ "vmsumuhm",     4, 0x026, VD_VA_VB_VC,  false },
	{ "vmsumuhs",     4, 0x027, VD_VA_VB_VC,  true  },
	{ "vmsumshm",     4, 0x028, VD_VA_VB_VC,  false },
	{ "vmsumshs",     4, 0x029, VD_VA_VB_VC,  true  },
	{ "vsum4ubs",     4, 0x608, VD_VA_VB,     true  },
	{ "vsum4sbs",     4, 0x708, VD_VA_VB,     true  },
	{ "vsum4shs",     4, 0x648, VD_VA_VB,     true  },
	{ "vsum2sws",     4, 0x688, VD_VA_VB,     true  },
	{ "vsumsws",      4, 0x788, VD_VA_VB,     true  },

	// logical, rotate, shift
	{ "vand",         4, 0x404, VD_VA_VB,     false },
	{ "vandc",        4, 0x444, VD_VA_VB,     false },
	{ "vor",          4, 0x484, VD_VA_VB,     false },
	{ "vxor",         4, 0x4c4, VD_VA_VB,     false },
	{ "vnor",         4, 0x504, VD_VA_VB,     false },
	{ "vrlb",         4, 0x004, VD_VA_VB,     false },
	{ "vrlh",         4, 0x044, VD_VA_VB,     false },
	{ "vrlw",         4, 0x084, VD_VA_VB,     false },
	{ "vslb",         4, 0x104, VD_VA_VB,     false },
	{ "vslh",         4, 0x144, VD_VA_VB,     false },
	{ "vslw",         4, 0x184, VD_VA_VB,     false },
	{ "vsrb",         4, 0x204, VD_VA_VB,     false },
	{ "vsrh",         4, 0x244, VD_VA_VB,     false },
	{ "vsrw",         4, 0x284, VD_VA_VB,     false },
	{ "vsrab",        4, 0x304, VD_VA_VB,     false },
	{ "vsrah",        4, 0x344, VD_VA_VB,     false },
	{ "vsraw",        4, 0x384, VD_VA_VB,     false },
	{ "vsl",          4, 0x1c4, VD_VA_VB,     false },
	{ "vsr",          4, 0x2c4, VD_VA_VB,     false },
	{ "vslo",         4, 0x40c, VD_VA_VB,     false },
	{ "vsro",         4, 0x44c, VD_VA_VB,     false },
	{ "vsldoi",       4, 0x02c, VD_VA_VB_SH,  false },

	// permute and format
	{ "vperm",        4, 0x02b, VD_VA_VB_VC,  false },
	{ "vsel",         4, 0x02a, VD_VA_VB_VC,  false },
	{ "vmrghb",       4, 0x00c, VD_VA_VB,     false },
	{ "vmrghh",       4, 0x04c, VD_VA_VB,     false },
	{ "vmrghw",       4, 0x08c, VD_VA_VB,     false },
	{ "vmrglb",       4, 0x10c, VD_VA_VB,     false },
	{ "vmrglh",       4, 0x14c, VD_VA_VB,     false },
	{ "vmrglw",       4, 0x18c, VD_VA_VB,     false },
	{ "vpkuhum",      4, 0x00e, VD_VA_VB,     false },
	{ "vpkuwum",      4, 0x04e, VD_VA_VB,     false },
	{ "vpkuhus",      4, 0x08e, VD_VA_VB,     true  },
	{ "vpkuwus",      4, 0x0ce, VD_VA_VB,     true  },
	{ "vpkshus",      4, 0x10e, VD_VA_VB,     true  },
	{ "vpkswus",      4, 0x14e, VD_VA_VB,     true  },
	{ "vpkshss",      4, 0x18e, VD_VA_VB,     true  },
	{ "vpkswss",      4, 0x1ce, VD_VA_VB,     true  },
	{ "vpkpx",        4, 0x30e, VD_VA_VB,     false },
	{ "vupkhsb",      4, 0x20e, VD_VB,        false },
	{ "vupkhsh",      4, 0x24e, VD_VB,        false },
	{ "vupkhpx",      4, 0x34e, VD_VB,        false },
	{ "vupklsb",      4, 0x28e, VD_VB,        false },
	{ "vupklsh",      4, 0x2ce, VD_VB,        false },
	{ "vupklpx",      4, 0x3ce, VD_VB,        false },
	{ "vspltb",       4, 0x20c, VD_VB_UIMM,   false },
	{ "vsplth",       4, 0x24c, VD_VB_UIMM,   false },
	{ "vspltw",       4, 0x28c, VD_VB_UIMM,   false },
	{ "vspltisb",     4, 0x30c, VD_SIMM,      false },
	{ "vspltish",     4, 0x34c, VD_SIMM,      false },
	{ "vspltisw",     4, 0x38c, VD_SIMM,      false },

	// integer compare
	{ "vcmpequb",     4, 0x006, COMPARE,      false },
	{ "vcmpequh",     4, 0x046, COMPARE,      false },
	{ "vcmpequw",     4, 0x086, COMPARE,      false },
	{ "vcmpgtub",     4, 0x206, COMPARE,      false },
	{ "vcmpgtuh",     4, 0x246, COMPARE,      false },
	{ "vcmpgtuw",     4, 0x286, COMPARE,      false },
	{ "vcmpgtsb",     4, 0x306, COMPARE,      false },
	{ "vcmpgtsh",     4, 0x346, COMPARE,      false },
	{ "vcmpgtsw",     4, 0x386, COMPARE,      false },

	// floating point
	{ "vaddfp",       4, 0x00a, VD_VA_VB,     false },
	{ "vsubfp",       4, 0x04a, VD_VA_VB,     false },
	{ "vmaxfp",       4, 0x40a, VD_VA_VB,     false },
	{ "vminfp",       4, 0x44a, VD_VA_VB,     false },
	{ "vmaddfp",      4, 0x02e, VD_VA_VC_VB,  false },
	{ "vnmsubfp",     4, 0x02f, VD_VA_VC_VB,  false },
	{ "vcmpeqfp",     4, 0x0c6, COMPARE,      false },
	{ "vcmpgefp",     4, 0x1c6, COMPARE,      false },
	{ "vcmpgtfp",     4, 0x2c6, COMPARE,      false },
	{ "vcmpbfp",      4, 0x3c6, COMPARE,      false },
	{ "vrfin",        4, 0x20a, VD_VB,        false },
	{ "vrfiz",        4, 0x24a, VD_VB,        false },
	{ "vrfip",        4, 0x28a, VD_VB,        false },
	{ "vrfim",        4, 0x2ca, VD_VB,        false },
	{ "vrefp",        4, 0x10a, VD_VB,        false },
	{ "vrsqrtefp",    4, 0x14a, VD_VB,        false },
	{ "vexptefp",     4, 0x18a, VD_VB,        false },
	{ "vlogefp",      4, 0x1ca, VD_VB,        false },
	{ "vcfux",        4, 0x30a, VD_VB_UIMM,   false },
	{ "vcfsx",        4, 0x34a, VD_VB_UIMM,   false },
	{ "vctuxs",       4, 0x38a, VD_VB_UIMM,   true  },
	{ "vctsxs",       4, 0x3ca, VD_VB_UIMM,   true  },

	// status and control
	{ "mfvscr",       4, 0x604, VD,           false },
	{ "mtvscr",       4, 0x644, VB,           false },

	// memory
	{ "lvsl",        31, 0x006, VD_RA_RB,     false },
	{ "lvsr",        31, 0x026, VD_RA_RB,     false },
	{ "lvebx",       31, 0x007, LOAD,         false },
	{ "lvehx",       31, 0x027, LOAD,         false },
	{ "lvewx",       31, 0x047, LOAD,         false },
	{ "lvx",         31, 0x067, LOAD,         false },
	{ "lvxl",        31, 0x167, LOAD,         false },
	{ "stvebx",      31, 0x087, STORE,        false },
	{ "stvehx",      31, 0x0a7, STORE,        false },
	{ "stvewx",      31, 0x0c7, STORE,        false },
	{ "stvx",        31, 0x0e7, STORE,        false },
	{ "stvxl",       31, 0x1e7, STORE,        false },
	{ "dst",         31, 0x156, STREAM,       false },
	{ "dstst",       31, 0x176, STREAM,       false },
	{ "dss",         31, 0x336, STREAM_STOP,  false },
};

// The extended opcode is 6 bits long if its top bit is set, and otherwise 11, or 10
// for the compares, which have the record bit in between.
inline opcode const *find(u32 op)
{
	u32 const primary = op >> 26;
	if (primary == 4)
	{
		u32 const xo = BIT(op, 5) ? BIT(op, 0, 6) : BIT(op, 0, 11);
		for (opcode const &entry : table)
		{
			if ((entry.primary == 4) && (entry.xo == ((entry.format == COMPARE) ? BIT(op, 0, 10) : xo)))
				return &entry;
		}
	}
	else if ((primary == 31) && !BIT(op, 0))
	{
		for (opcode const &entry : table)
		{
			if ((entry.primary == 31) && (entry.xo == BIT(op, 1, 10)))
				return &entry;
		}
	}
	return nullptr;
}

} // namespace ppc_altivec_ops

#endif // MAME_CPU_POWERPC_PPCALTIVEC_OPS_H
