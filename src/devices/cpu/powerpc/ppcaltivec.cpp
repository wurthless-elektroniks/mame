// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ppcaltivec.cpp

    The AltiVec instructions, as an extension to the PowerPC recompiler.

****************************************************************************

    UML has no vector registers.  The vector registers live in memory as two
    64-bit halves in host byte order, the half with elements 0-7 first, so
    integer registers can work on 64 bits of a vector at a time.

    - Instructions that need no more than a handful of UML opcodes that way are
      generated inline: loads and stores, logic, splats and some others.
    - The rest calls a C++ function that decodes the instruction word passed in
      param0.  Most of them are simple loops over the elements, which the
      compiler can turn into host vector instructions.

    The floating-point instructions don't use FPSCR.  They always round to
    nearest and raise no FPU exceptions.  In Java mode (VSCR[NJ] = 0), the 7400
    leaves most denormals to an AltiVec assist exception; see tables 7-7 and
    7-11 of the MPC7410/MPC7400 Reference Manual.

    TODO:
    * When the counts in vB differ, VSL and VSR shift each word by the count in
      its last byte on a 7400, but it isn't known where the bits that are
      carried between words come from.  The result is undefined, and this uses
      the count in the last byte of the vector for everything.

***************************************************************************/

#include "emu.h"
#include "ppc.h"

#include "ppcaltivec_ops.h"
#include "ppccom.h"
#include "ppcest.h"
#include "ppcfe.h"

#include "cpu/drcuml.h"
#include "cpu/drcumlsh.h"

#include "util/endianness.h"

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>
#include <type_traits>


class ppc_device::altivec : public ppc_device::extension
{
public:
	altivec(ppc_device &ppc) : m_ppc(ppc) { }

	virtual bool describe(opcode_desc &desc) const override;
	virtual bool generate(drcuml_block &block, compiler_state &compiler, opcode_desc const &desc) override;

private:
	using state = internal_ppc_state;
	using vreg = vector_register;
	using handler = void (*)(state &);

	// convert between a PowerPC element number and the index in the host's arrays
	static constexpr unsigned WX(unsigned i) { return i ^ NATIVE_ENDIAN_VALUE_LE_BE(1, 0); }
	static constexpr unsigned HX(unsigned i) { return i ^ NATIVE_ENDIAN_VALUE_LE_BE(3, 0); }
	static constexpr unsigned BX(unsigned i) { return i ^ NATIVE_ENDIAN_VALUE_LE_BE(7, 0); }

	static constexpr u32 F32_SIGN  = 0x8000'0000;
	static constexpr u32 F32_INF   = 0x7f80'0000;
	static constexpr u32 F32_QNAN  = 0x7fc0'0000;
	static constexpr u32 F32_QUIET = 0x0040'0000;

	static constexpr bool is_nan(u32 x)    { return (x & ~F32_SIGN) > F32_INF; }
	static constexpr bool is_denorm(u32 x) { return !(x & F32_INF) && (x & ~F32_SIGN); }
	static constexpr u32 flush(u32 x)      { return (x & F32_INF) ? x : (x & F32_SIGN); }

	// a vector as an array of elements
	template <typename T> static auto &elements(vreg &v)
	{
		if constexpr (std::is_same_v<T, u8>)        return v.b;
		else if constexpr (std::is_same_v<T, s8>)   return v.sb;
		else if constexpr (std::is_same_v<T, u16>)  return v.h;
		else if constexpr (std::is_same_v<T, s16>)  return v.sh;
		else if constexpr (std::is_same_v<T, u32>)  return v.w;
		else                                        return v.sw;
	}
	template <typename T> static auto const &elements(vreg const &v) { return elements<T>(const_cast<vreg &>(v)); }

	template <typename T> static T saturate(s64 value, bool &saturated)
	{
		s64 const clamped = std::clamp<s64>(value, std::numeric_limits<T>::min(), std::numeric_limits<T>::max());
		saturated |= clamped != value;
		return T(clamped);
	}

	// Ways to call an operation.  The result is only stored once it is complete, as
	// vD can be a source as well.
	template <typename F> static void vectors(state &core, F &&func);
	template <typename T, typename F> static void lanes(state &core, F &&func);
	template <typename T, typename F> static void lanes_sat(state &core, F &&func);
	template <typename T, typename F> static void compare(state &core, F &&func);
	template <typename F> static void compare_fp(state &core, F &&func);
	template <typename F> static void fp(state &core, F &&func);

	// operations on whole vectors
	template <typename T, typename Wide, unsigned Odd> static void multiply(state &core);
	template <typename From, typename To> static void pack(state &core);
	template <typename From, typename To, bool Low> static void unpack(state &core);
	template <typename T, bool Low> static void merge(state &core);
	template <typename T, typename U, bool Saturate> static void sum_products(state &core);
	template <typename T, typename Sum> static void sum_across_quarter(state &core);
	template <typename T> static void convert_to_int(state &core);
	template <typename T> static void convert_to_float(state &core);
	template <bool Low> static void unpack_pixel(state &core);

	// operations on floats
	static u32 fp_add(u32 a, u32 b, bool nj, bool &assist);
	static u32 fp_madd(u32 a, u32 c, u32 b, bool nj, bool &assist);
	template <typename F> static u32 fp_round(u32 b, bool nj, bool &assist, F &&func);
	static int fp_order(u32 a, u32 b);

	static handler find_handler(u32 op);
	static bool can_assist(u32 op);

	uml::parameter gpr(unsigned n) const { return m_ppc.m_regmap[n]; }
	uml::parameter gpr_or_zero(unsigned n) const { return n ? m_ppc.m_regmap[n] : uml::parameter(0); }
	uml::parameter vr64(unsigned n, unsigned half) const { return uml::mem(&m_ppc.m_core->vr[n].d[half]); }
	uml::parameter vr32(unsigned n, unsigned word) const { return uml::mem(&m_ppc.m_core->vr[n].w[WX(word)]); }

	void generate_load(drcuml_block &block, u32 op);
	void generate_store(drcuml_block &block, u32 op);
	void generate_element_index(drcuml_block &block, unsigned size);
	bool generate_inline(drcuml_block &block, u32 op);

	ppc_device &m_ppc;
};


std::unique_ptr<ppc_device::extension> ppc_device::make_altivec_extension()
{
	return std::make_unique<altivec>(*this);
}



/***************************************************************************
    FRONT-END
***************************************************************************/

bool ppc_device::altivec::describe(opcode_desc &desc) const
{
	using namespace ppc_altivec_ops;

	u32 const op = desc.opptr;
	opcode const *const info = find(op);
	if (!info)
		return false;

	switch (info->format)
	{
		case COMPARE:
			if (BIT(op, 10))
				desc.set_cr_modified(6);
			[[fallthrough]];
		case VD_VA_VB:
		case VD_VA_VB_SH:
			desc.set_vr_used(G_RA(op));
			desc.set_vr_used(G_RB(op));
			desc.set_vr_modified(G_RD(op));
			break;

		case VD_VA_VB_VC:
		case VD_VA_VC_VB:
			desc.set_vr_used(G_RA(op));
			desc.set_vr_used(G_RB(op));
			desc.set_vr_used(G_REGC(op));
			desc.set_vr_modified(G_RD(op));
			break;

		case VD_VB:
		case VD_VB_UIMM:
			desc.set_vr_used(G_RB(op));
			desc.set_vr_modified(G_RD(op));
			break;

		case VD_SIMM:
			desc.set_vr_modified(G_RD(op));
			break;

		case VD:
			desc.set_vscr_used();
			desc.set_vr_modified(G_RD(op));
			break;

		case VB:
			desc.set_vr_used(G_RB(op));
			desc.set_vscr_modified();
			break;

		case VD_RA_RB:
			desc.set_gpr_used_or_zero(G_RA(op));
			desc.set_gpr_used(G_RB(op));
			desc.set_vr_modified(G_RD(op));
			break;

		case LOAD:
			desc.set_gpr_used_or_zero(G_RA(op));
			desc.set_gpr_used(G_RB(op));
			desc.set_vr_modified(G_RD(op));
			desc.set_reads_memory();
			break;

		case STORE:
			desc.set_gpr_used_or_zero(G_RA(op));
			desc.set_gpr_used(G_RB(op));
			desc.set_vr_used(G_RS(op));
			desc.set_writes_memory();
			break;

		case STREAM:
			desc.set_gpr_used(G_RA(op));
			desc.set_gpr_used(G_RB(op));
			break;

		case STREAM_STOP:
			break;
	}

	if (info->saturates)
	{
		desc.set_vscr_used();
		desc.set_vscr_modified();
	}
	if (can_assist(op))
		desc.set_vscr_used();
	return true;
}



/***************************************************************************
    CODE GENERATION
***************************************************************************/

bool ppc_device::altivec::generate(drcuml_block &block, compiler_state &compiler, opcode_desc const &desc)
{
	using namespace ppc_altivec_ops;

	u32 const op = desc.opptr;
	opcode const *const info = find(op);
	if (!info)
		return false;

	// The data stream instructions are only hints for the caches.  They are the only
	// ones that work without MSR[VEC].
	if ((info->format == STREAM) || (info->format == STREAM_STOP))
		return true;

	// Mac OS uses this exception to switch the vector registers when they are first
	// needed.  Only MTMSR can clear MSR[VEC] without leaving the sequence.
	if (!compiler.checkedvec)
	{
		UML_TEST(block, uml::mem(&m_ppc.m_core->msr), MSROEA_VEC);                  // test    [msr],MSROEA_VEC
		UML_EXHc(block, COND_Z, *m_ppc.m_exception[EXCEPTION_NOVEC], 0);            // exh     novec,0,z
		if (!m_ppc.debugger_enabled())
			compiler.checkedvec = true;
	}

	if (info->format == LOAD)
	{
		generate_load(block, op);
	}
	else if (info->format == STORE)
	{
		generate_store(block, op);
	}
	else if (!generate_inline(block, op))
	{
		UML_MOV(block, uml::mem(&m_ppc.m_core->param0), op);                        // mov     [param0],op
		UML_CALLC(block, find_handler(op), m_ppc.m_core);                           // callc   handler,core
		if (can_assist(op))
		{
			UML_TEST(block, uml::mem(&m_ppc.m_core->param1), ~0);                   // test    [param1],~0
			UML_EXHc(block, COND_NZ, *m_ppc.m_exception[EXCEPTION_VECASSIST], 0);   // exh     vecassist,0,nz
		}
	}
	return true;
}


/*-------------------------------------------------
    generate_element_index - compute the host's
    index of the element that LVE*X and STVE*X
    use.  I4 = effective address, I2 = result
-------------------------------------------------*/

void ppc_device::altivec::generate_element_index(drcuml_block &block, unsigned size)
{
	unsigned const last = (16 / size) - 1;
	unsigned swizzle = (size == 1) ? BX(0) : (size == 2) ? HX(0) : WX(0);
	if (m_ppc.m_core->mode & MODE_LITTLE_ENDIAN)
		swizzle ^= last;

	UML_SHR(block, I2, I4, std::countr_zero(size));                                 // shr     i2,i4,log2(size)
	UML_AND(block, I2, I2, last);                                                   // and     i2,i2,last
	UML_XOR(block, I2, I2, swizzle);                                                // xor     i2,i2,swizzle
}


/*-------------------------------------------------
    generate_load - LVX, LVXL, LVEBX, LVEHX, LVEWX

    The memory accessors use I0-I3, so I4 keeps the
    address.  It is always aligned, which leaves no
    alignment exceptions, and also means that only
    the first access can fault.
-------------------------------------------------*/

void ppc_device::altivec::generate_load(drcuml_block &block, u32 op)
{
	u32 const mode = m_ppc.m_core->mode;
	unsigned const vd = G_RD(op);

	UML_ADD(block, I4, gpr_or_zero(G_RA(op)), gpr(G_RB(op)));                       // add     i4,ra,rb
	switch (G_XO(op))
	{
		case 0x067: // LVX
		case 0x167: // LVXL
		{
			// the halves swap places in little-endian mode
			unsigned const first = (mode & MODE_LITTLE_ENDIAN) ? 1 : 0;
			UML_AND(block, I4, I4, ~15);                                            // and     i4,i4,~15
			UML_MOV(block, I0, I4);                                                 // mov     i0,i4
			UML_CALLH(block, *m_ppc.m_read64[mode]);                                // callh   read64
			UML_DMOV(block, vr64(vd, first), I0);                                   // dmov    vd.first,i0
			UML_ADD(block, I0, I4, 8);                                              // add     i0,i4,8
			UML_CALLH(block, *m_ppc.m_read64[mode]);                                // callh   read64
			UML_DMOV(block, vr64(vd, first ^ 1), I0);                               // dmov    vd.second,i0
			return;
		}

		case 0x007: // LVEBX
			UML_MOV(block, I0, I4);                                                 // mov     i0,i4
			UML_CALLH(block, *m_ppc.m_read8[mode]);                                 // callh   read8
			generate_element_index(block, 1);
			break;

		case 0x027: // LVEHX
			UML_AND(block, I0, I4, ~1);                                             // and     i0,i4,~1
			UML_CALLH(block, *m_ppc.m_read16[mode]);                                // callh   read16
			generate_element_index(block, 2);
			break;

		case 0x047: // LVEWX
			UML_AND(block, I0, I4, ~3);                                             // and     i0,i4,~3
			UML_CALLH(block, *m_ppc.m_read32[mode]);                                // callh   read32
			generate_element_index(block, 4);
			break;
	}

	// The other elements are undefined; the 7400 clears them.
	UML_DMOV(block, vr64(vd, 0), 0);                                                // dmov    vd.0,0
	UML_DMOV(block, vr64(vd, 1), 0);                                                // dmov    vd.1,0
	void *const base = &m_ppc.m_core->vr[vd];
	switch (G_XO(op))
	{
		case 0x007: UML_STORE(block, base, I2, I0, SIZE_BYTE, SCALE_x1); break;     // store   vd,i2,i0,byte
		case 0x027: UML_STORE(block, base, I2, I0, SIZE_WORD, SCALE_x2); break;     // store   vd,i2,i0,word
		case 0x047: UML_STORE(block, base, I2, I0, SIZE_DWORD, SCALE_x4); break;    // store   vd,i2,i0,dword
	}
}


/*-------------------------------------------------
    generate_store - STVX, STVXL, STVEBX, STVEHX,
    STVEWX
-------------------------------------------------*/

void ppc_device::altivec::generate_store(drcuml_block &block, u32 op)
{
	u32 const mode = m_ppc.m_core->mode;
	unsigned const vs = G_RS(op);
	void *const base = &m_ppc.m_core->vr[vs];

	UML_ADD(block, I4, gpr_or_zero(G_RA(op)), gpr(G_RB(op)));                       // add     i4,ra,rb
	switch (G_XO(op))
	{
		case 0x0e7: // STVX
		case 0x1e7: // STVXL
		{
			unsigned const first = (mode & MODE_LITTLE_ENDIAN) ? 1 : 0;
			UML_AND(block, I4, I4, ~15);                                            // and     i4,i4,~15
			UML_MOV(block, I0, I4);                                                 // mov     i0,i4
			UML_DMOV(block, I1, vr64(vs, first));                                   // dmov    i1,vs.first
			UML_CALLH(block, *m_ppc.m_write64[mode]);                               // callh   write64
			UML_ADD(block, I0, I4, 8);                                              // add     i0,i4,8
			UML_DMOV(block, I1, vr64(vs, first ^ 1));                               // dmov    i1,vs.second
			UML_CALLH(block, *m_ppc.m_write64[mode]);                               // callh   write64
			break;
		}

		case 0x087: // STVEBX
			generate_element_index(block, 1);
			UML_LOAD(block, I1, base, I2, SIZE_BYTE, SCALE_x1);                     // load    i1,vs,i2,byte
			UML_MOV(block, I0, I4);                                                 // mov     i0,i4
			UML_CALLH(block, *m_ppc.m_write8[mode]);                                // callh   write8
			break;

		case 0x0a7: // STVEHX
			generate_element_index(block, 2);
			UML_LOAD(block, I1, base, I2, SIZE_WORD, SCALE_x2);                     // load    i1,vs,i2,word
			UML_AND(block, I0, I4, ~1);                                             // and     i0,i4,~1
			UML_CALLH(block, *m_ppc.m_write16[mode]);                               // callh   write16
			break;

		case 0x0c7: // STVEWX
			generate_element_index(block, 4);
			UML_LOAD(block, I1, base, I2, SIZE_DWORD, SCALE_x4);                    // load    i1,vs,i2,dword
			UML_AND(block, I0, I4, ~3);                                             // and     i0,i4,~3
			UML_CALLH(block, *m_ppc.m_write32[mode]);                               // callh   write32
			break;
	}
}


/*-------------------------------------------------
    generate_inline - instructions that are short
    enough in UML not to need a call.  Returns
    false for all others.

    Mind that vD can be the same as any source: a
    half (or word) may only be written once nothing
    needs the old contents any more.
-------------------------------------------------*/

bool ppc_device::altivec::generate_inline(drcuml_block &block, u32 op)
{
	using namespace uml;

	unsigned const vd = G_RD(op);
	unsigned const va = G_RA(op);
	unsigned const vb = G_RB(op);

	auto const halves = [] (auto &&func) { for (unsigned i = 0; i < 2; i++) func(i); };
	auto const words = [] (auto &&func) { for (unsigned i = 0; i < 4; i++) func(i); };
	auto const splat = [this, &block, vd] (u64 value)
			{
				UML_DMOV(block, vr64(vd, 0), value);                                // dmov    vd.0,value
				UML_DMOV(block, vr64(vd, 1), value);                                // dmov    vd.1,value
			};
	auto const splat_element = [this, &block, vd, vb] (unsigned index, uml::operand_size size, uml::memory_scale scale, u64 ones)
			{
				UML_DLOAD(block, I0, &m_ppc.m_core->vr[vb], index, size, scale);    // dload   i0,vb,index
				UML_DMULULW(block, I0, I0, ones);                                   // dmululw i0,i0,ones
				UML_DMOV(block, vr64(vd, 0), I0);                                   // dmov    vd.0,i0
				UML_DMOV(block, vr64(vd, 1), I0);                                   // dmov    vd.1,i0
			};

	if ((op >> 26) == 0x1f)
	{
		UML_ADD(block, I0, gpr_or_zero(va), gpr(vb));                               // add     i0,ra,rb
		UML_DAND(block, I0, I0, 15);                                                // dand    i0,i0,15
		UML_DMULULW(block, I0, I0, 0x0101'0101'0101'0101);                          // dmululw i0,i0,0x0101010101010101
		switch (G_XO(op))
		{
			case 0x006: // LVSL
				UML_DADD(block, vr64(vd, 0), I0, 0x0001'0203'0405'0607);            // dadd    vd.0,i0,0x0001020304050607
				UML_DADD(block, vr64(vd, 1), I0, 0x0809'0a0b'0c0d'0e0f);            // dadd    vd.1,i0,0x08090a0b0c0d0e0f
				return true;

			case 0x026: // LVSR
				UML_DSUB(block, vr64(vd, 0), 0x1011'1213'1415'1617, I0);            // dsub    vd.0,0x1011121314151617,i0
				UML_DSUB(block, vr64(vd, 1), 0x1819'1a1b'1c1d'1e1f, I0);            // dsub    vd.1,0x18191a1b1c1d1e1f,i0
				return true;
		}
		return false;
	}

	if (BIT(op, 5))
	{
		unsigned const vc = G_REGC(op);
		switch (BIT(op, 0, 6))
		{
			case 0x02a: // VSEL
				halves([&] (unsigned i)
						{
							UML_DXOR(block, I0, vr64(va, i), vr64(vb, i));          // dxor    i0,va,vb
							UML_DAND(block, I0, I0, vr64(vc, i));                   // dand    i0,i0,vc
							UML_DXOR(block, vr64(vd, i), I0, vr64(va, i));          // dxor    vd,i0,va
						});
				return true;

			case 0x02c: // VSLDOI
			{
				uml::parameter const source[4] = { vr64(va, 0), vr64(va, 1), vr64(vb, 0), vr64(vb, 1) };
				unsigned const first = BIT(op, 9);
				unsigned const shift = BIT(op, 6, 3) * 8;
				if (!shift)
				{
					UML_DMOV(block, I0, source[first]);                             // dmov    i0,first
					UML_DMOV(block, I2, source[first + 1]);                         // dmov    i2,second
				}
				else
				{
					UML_DSHL(block, I0, source[first], shift);                      // dshl    i0,first,shift
					UML_DSHR(block, I1, source[first + 1], 64 - shift);             // dshr    i1,second,64-shift
					UML_DOR(block, I0, I0, I1);                                     // dor     i0,i0,i1
					UML_DSHL(block, I2, source[first + 1], shift);                  // dshl    i2,second,shift
					UML_DSHR(block, I1, source[first + 2], 64 - shift);             // dshr    i1,third,64-shift
					UML_DOR(block, I2, I2, I1);                                     // dor     i2,i2,i1
				}
				UML_DMOV(block, vr64(vd, 0), I0);                                   // dmov    vd.0,i0
				UML_DMOV(block, vr64(vd, 1), I2);                                   // dmov    vd.1,i2
				return true;
			}
		}
		return false;
	}

	switch (BIT(op, 0, 11))
	{
		case 0x404: // VAND
			halves([&] (unsigned i) { UML_DAND(block, vr64(vd, i), vr64(va, i), vr64(vb, i)); });   // dand    vd,va,vb
			return true;

		case 0x444: // VANDC
			halves([&] (unsigned i)
					{
						UML_DXOR(block, I0, vr64(vb, i), ~u64(0));                  // dxor    i0,vb,~0
						UML_DAND(block, vr64(vd, i), vr64(va, i), I0);              // dand    vd,va,i0
					});
			return true;

		case 0x484: // VOR
			if (va == vb)
				halves([&] (unsigned i) { UML_DMOV(block, vr64(vd, i), vr64(va, i)); });            // dmov    vd,va
			else
				halves([&] (unsigned i) { UML_DOR(block, vr64(vd, i), vr64(va, i), vr64(vb, i)); });    // dor     vd,va,vb
			return true;

		case 0x4c4: // VXOR
			if (va == vb)
				splat(0);
			else
				halves([&] (unsigned i) { UML_DXOR(block, vr64(vd, i), vr64(va, i), vr64(vb, i)); });   // dxor    vd,va,vb
			return true;

		case 0x504: // VNOR
			halves([&] (unsigned i)
					{
						UML_DOR(block, I0, vr64(va, i), vr64(vb, i));               // dor     i0,va,vb
						UML_DXOR(block, vr64(vd, i), I0, ~u64(0));                  // dxor    vd,i0,~0
					});
			return true;

		case 0x080: // VADDUWM
			words([&] (unsigned i) { UML_ADD(block, vr32(vd, i), vr32(va, i), vr32(vb, i)); });     // add     vd,va,vb
			return true;

		case 0x480: // VSUBUWM
			words([&] (unsigned i) { UML_SUB(block, vr32(vd, i), vr32(va, i), vr32(vb, i)); });     // sub     vd,va,vb
			return true;

		case 0x08c: // VMRGHW
		case 0x18c: // VMRGLW
		{
			unsigned const first = BIT(op, 8) ? 2 : 0;
			UML_MOV(block, I0, vr32(va, first));                                    // mov     i0,va.first
			UML_MOV(block, I1, vr32(vb, first));                                    // mov     i1,vb.first
			UML_MOV(block, I2, vr32(va, first + 1));                                // mov     i2,va.second
			UML_MOV(block, I3, vr32(vb, first + 1));                                // mov     i3,vb.second
			UML_MOV(block, vr32(vd, 0), I0);                                        // mov     vd.w0,i0
			UML_MOV(block, vr32(vd, 1), I1);                                        // mov     vd.w1,i1
			UML_MOV(block, vr32(vd, 2), I2);                                        // mov     vd.w2,i2
			UML_MOV(block, vr32(vd, 3), I3);                                        // mov     vd.w3,i3
			return true;
		}

		case 0x20c: // VSPLTB
			splat_element(BX(va & 15), SIZE_BYTE, SCALE_x1, 0x0101'0101'0101'0101);
			return true;

		case 0x24c: // VSPLTH
			splat_element(HX(va & 7), SIZE_WORD, SCALE_x2, 0x0001'0001'0001'0001);
			return true;

		case 0x28c: // VSPLTW
			splat_element(WX(va & 3), SIZE_DWORD, SCALE_x4, 0x0000'0001'0000'0001);
			return true;

		case 0x30c: // VSPLTISB
			splat(u8(util::sext(va, 5)) * 0x0101'0101'0101'0101U);
			return true;

		case 0x34c: // VSPLTISH
			splat(u16(util::sext(va, 5)) * 0x0001'0001'0001'0001U);
			return true;

		case 0x38c: // VSPLTISW
			splat(u32(util::sext(va, 5)) * 0x0000'0001'0000'0001U);
			return true;

		case 0x604: // MFVSCR
			UML_DMOV(block, vr64(vd, 0), 0);                                        // dmov    vd.0,0
			UML_MOV(block, vr32(vd, 2), 0);                                         // mov     vd.w2,0
			UML_MOV(block, vr32(vd, 3), uml::mem(&m_ppc.m_core->vscr));             // mov     vd.w3,[vscr]
			return true;

		case 0x644: // MTVSCR
			// the reserved bits aren't implemented
			UML_AND(block, uml::mem(&m_ppc.m_core->vscr), vr32(vb, 3), VSCR_NJ | VSCR_SAT);     // and     [vscr],vb.w3,VSCR_NJ | VSCR_SAT
			return true;
	}
	return false;
}



/***************************************************************************
    CALLING THE OPERATIONS
***************************************************************************/

// func(vd, va, vb, vc) works on whole vectors, and may return true if anything
// saturated
template <typename F>
inline void ppc_device::altivec::vectors(state &core, F &&func)
{
	u32 const op = core.param0;
	vreg result;
	if constexpr (std::is_void_v<decltype(func(result, core.vr[0], core.vr[0], core.vr[0]))>)
		func(result, core.vr[G_RA(op)], core.vr[G_RB(op)], core.vr[G_REGC(op)]);
	else if (func(result, core.vr[G_RA(op)], core.vr[G_RB(op)], core.vr[G_REGC(op)]))
		core.vscr |= VSCR_SAT;
	core.vr[G_RD(op)] = result;
}

// func(a, b) works on one element of vA and vB
template <typename T, typename F>
inline void ppc_device::altivec::lanes(state &core, F &&func)
{
	vectors(core, [&func] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				for (unsigned i = 0; i < std::size(elements<T>(d)); i++)
					elements<T>(d)[i] = func(elements<T>(a)[i], elements<T>(b)[i]);
			});
}

// the same, but the result is saturated
template <typename T, typename F>
inline void ppc_device::altivec::lanes_sat(state &core, F &&func)
{
	vectors(core, [&func] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				bool saturated = false;
				for (unsigned i = 0; i < std::size(elements<T>(d)); i++)
					elements<T>(d)[i] = saturate<T>(func(s64(elements<T>(a)[i]), s64(elements<T>(b)[i])), saturated);
				return saturated;
			});
}

// func(a, b) returns a bool, which becomes a mask.  The record form sets CR6 to
// whether all or none of them are true.
template <typename T, typename F>
inline void ppc_device::altivec::compare(state &core, F &&func)
{
	u32 const op = core.param0;
	lanes<T>(core, [&func] (T a, T b) { return func(a, b) ? T(~T(0)) : T(0); });
	if (BIT(op, 10))
	{
		vreg const &d = core.vr[G_RD(op)];
		core.cr[6] = (!~(d.d[0] & d.d[1]) ? 8 : 0) | (!(d.d[0] | d.d[1]) ? 2 : 0);
	}
}

template <typename F>
inline void ppc_device::altivec::compare_fp(state &core, F &&func)
{
	// These don't need an assist: denormals are compared as such in Java mode.
	if (core.vscr & VSCR_NJ)
		compare<u32>(core, [&func] (u32 a, u32 b) { return !is_nan(a) && !is_nan(b) && func(fp_order(flush(a), flush(b))); });
	else
		compare<u32>(core, [&func] (u32 a, u32 b) { return !is_nan(a) && !is_nan(b) && func(fp_order(a, b)); });
}

// func(a, b, c, nj, assist) works on one float of vA, vB and vC.  If any of them
// needs an assist, param1 is set, and vD doesn't change.
template <typename F>
inline void ppc_device::altivec::fp(state &core, F &&func)
{
	u32 const op = core.param0;
	vreg const &a = core.vr[G_RA(op)];
	vreg const &b = core.vr[G_RB(op)];
	vreg const &c = core.vr[G_REGC(op)];
	bool const nj = core.vscr & VSCR_NJ;
	bool assist = false;
	vreg result;
	auto const run = [&] ()
			{
				for (unsigned i = 0; i < 4; i++)
					result.w[i] = func(a.w[i], b.w[i], c.w[i], nj, assist);
			};

	// the host uses the rounding mode from FPSCR, but AltiVec doesn't
	if (core.fpscr & 3)
	{
		std::fenv_t env;
		std::fegetenv(&env);
		std::fesetround(FE_TONEAREST);
		run();
		std::fesetenv(&env);
	}
	else
	{
		run();
	}

	core.param1 = assist;
	if (!assist)
		core.vr[G_RD(op)] = result;
}



/***************************************************************************
    OPERATIONS ON WHOLE VECTORS
***************************************************************************/

// VMULE*, VMULO*
template <typename T, typename Wide, unsigned Odd>
void ppc_device::altivec::multiply(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				// the odd element is in the lower half of the wide one, whatever the byte order
				constexpr unsigned offset = NATIVE_ENDIAN_VALUE_LE_BE(Odd ^ 1, Odd);
				for (unsigned i = 0; i < std::size(elements<Wide>(d)); i++)
					elements<Wide>(d)[i] = Wide(elements<T>(a)[(i * 2) + offset]) * Wide(elements<T>(b)[(i * 2) + offset]);
			});
}

// VPK*
template <typename From, typename To>
void ppc_device::altivec::pack(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				bool saturated = false;
				constexpr unsigned count = 16 / sizeof(From);
				auto const from = [] (unsigned i) { return (sizeof(From) == 2) ? HX(i) : WX(i); };
				auto const to = [] (unsigned i) { return (sizeof(To) == 1) ? BX(i) : HX(i); };
				for (unsigned i = 0; i < count; i++)
				{
					elements<To>(d)[to(i)] = saturate<To>(elements<From>(a)[from(i)], saturated);
					elements<To>(d)[to(i + count)] = saturate<To>(elements<From>(b)[from(i)], saturated);
				}
				return saturated;
			});
}

// VUPK*SB, VUPK*SH
template <typename From, typename To, bool Low>
void ppc_device::altivec::unpack(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				constexpr unsigned count = 16 / sizeof(To);
				for (unsigned i = 0; i < count; i++)
				{
					unsigned const from = i + (Low ? count : 0);
					elements<To>(d)[(sizeof(To) == 2) ? HX(i) : WX(i)] = elements<From>(b)[(sizeof(From) == 1) ? BX(from) : HX(from)];
				}
			});
}

// VUPK*PX
template <bool Low>
void ppc_device::altivec::unpack_pixel(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				for (unsigned i = 0; i < 4; i++)
				{
					u16 const pix = b.h[HX(i + (Low ? 4 : 0))];
					d.w[WX(i)] = (BIT(pix, 15) ? 0xff00'0000 : 0) | (BIT(pix, 10, 5) << 16) | (BIT(pix, 5, 5) << 8) | BIT(pix, 0, 5);
				}
			});
}

// VMRG*
template <typename T, bool Low>
void ppc_device::altivec::merge(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				constexpr unsigned count = 8 / sizeof(T);
				auto const index = [] (unsigned i) { return (sizeof(T) == 1) ? BX(i) : HX(i); };
				for (unsigned i = 0; i < count; i++)
				{
					unsigned const from = index(i + (Low ? count : 0));
					elements<T>(d)[index(i * 2)] = elements<T>(a)[from];
					elements<T>(d)[index((i * 2) + 1)] = elements<T>(b)[from];
				}
			});
}

// VMSUM*: T and U are the elements of vA and vB
template <typename T, typename U, bool Saturate>
void ppc_device::altivec::sum_products(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				using Sum = std::conditional_t<std::is_signed_v<T>, s32, u32>;
				constexpr unsigned count = 4 / sizeof(T);
				bool saturated = false;
				for (unsigned i = 0; i < 4; i++)
				{
					s64 sum = elements<Sum>(c)[i];
					for (unsigned j = 0; j < count; j++)
						sum += s64(elements<T>(a)[(i * count) + j]) * s64(elements<U>(b)[(i * count) + j]);
					if constexpr (Saturate)
						elements<Sum>(d)[i] = saturate<Sum>(sum, saturated);
					else
						elements<Sum>(d)[i] = Sum(sum);
				}
				return saturated;
			});
}

// VSUM4*
template <typename T, typename Sum>
void ppc_device::altivec::sum_across_quarter(state &core)
{
	vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
			{
				constexpr unsigned count = 4 / sizeof(T);
				bool saturated = false;
				for (unsigned i = 0; i < 4; i++)
				{
					s64 sum = elements<Sum>(b)[i];
					for (unsigned j = 0; j < count; j++)
						sum += elements<T>(a)[(i * count) + j];
					elements<Sum>(d)[i] = saturate<Sum>(sum, saturated);
				}
				return saturated;
			});
}

// VCTUXS, VCTSXS
template <typename T>
void ppc_device::altivec::convert_to_int(state &core)
{
	double const scale = 1ULL << G_RA(core.param0);
	bool saturated = false;
	fp(core, [scale, &saturated] (u32 a, u32 b, u32 c, bool nj, bool &assist) -> u32
			{
				if (is_nan(b))
					return 0;
				if (is_denorm(b))
				{
					assist |= !nj;
					return 0;
				}
				double const value = double(std::bit_cast<float>(b)) * scale;
				double const clamped = std::clamp(value, double(std::numeric_limits<T>::min()), double(std::numeric_limits<T>::max()));
				T const result = T(clamped);
				saturated |= (clamped != value) && (double(result) != std::trunc(value));
				return result;
			});
	if (saturated && !core.param1)
		core.vscr |= VSCR_SAT;
}

// VCFUX, VCFSX
template <typename T>
void ppc_device::altivec::convert_to_float(state &core)
{
	float const scale = 1.0F / float(1ULL << G_RA(core.param0));
	fp(core, [scale] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return std::bit_cast<u32>(float(T(b)) * scale); });
}



/***************************************************************************
    OPERATIONS ON FLOATS
***************************************************************************/

// a + b.  A NaN operand is the result, and the first one if there are several.
inline u32 ppc_device::altivec::fp_add(u32 a, u32 b, bool nj, bool &assist)
{
	if (is_nan(a))
		return a | F32_QUIET;
	if (is_nan(b))
		return b | F32_QUIET;
	if (nj)
	{
		a = flush(a);
		b = flush(b);
	}
	else if (is_denorm(a) || is_denorm(b))
	{
		assist = true;
		return 0;
	}

	u32 const result = std::bit_cast<u32>(std::bit_cast<float>(a) + std::bit_cast<float>(b));
	if (is_nan(result))
		return F32_QNAN;                // infinity - infinity
	if (is_denorm(result))
	{
		assist |= !nj;
		return result & F32_SIGN;
	}
	return result;
}

// a * c + b with a single rounding
inline u32 ppc_device::altivec::fp_madd(u32 a, u32 c, u32 b, bool nj, bool &assist)
{
	if (is_nan(a))
		return a | F32_QUIET;
	if (is_nan(b))
		return b | F32_QUIET;
	if (is_nan(c))
		return c | F32_QUIET;
	if (nj)
	{
		a = flush(a);
		b = flush(b);
		c = flush(c);
	}
	else if (is_denorm(a) || is_denorm(b) || is_denorm(c))
	{
		assist = true;
		return 0;
	}

	// The product of two floats is exact as a double, but the sum may not be, and
	// rounding that to a float would be a second rounding.  Making an inexact sum
	// odd, towards the true value, gets the right float.
	double const product = double(std::bit_cast<float>(a)) * double(std::bit_cast<float>(c));
	double const addend = std::bit_cast<float>(b);
	double sum = product + addend;
	if (std::isnan(sum))
		return F32_QNAN;                // infinity * 0 or infinity - infinity
	if (std::isfinite(sum))
	{
		double const part = sum - product;
		double const error = (product - (sum - part)) + (addend - part);
		if (error != 0.0)
		{
			u64 bits = std::bit_cast<u64>(sum);
			if (!BIT(bits, 0))
				bits += ((error > 0.0) == (sum > 0.0)) ? 1 : -1;
			sum = std::bit_cast<double>(bits);
		}

		// the 7400 looks for underflow before rounding
		if ((sum != 0.0) && (std::fabs(sum) < 0x1p-126))
		{
			assist |= !nj;
			return std::signbit(sum) ? F32_SIGN : 0;
		}
	}
	return std::bit_cast<u32>(float(sum));
}

// VRFI*
template <typename F>
inline u32 ppc_device::altivec::fp_round(u32 b, bool nj, bool &assist, F &&func)
{
	if (is_nan(b))
		return b | F32_QUIET;
	if (is_denorm(b))
	{
		assist |= !nj;
		return b & F32_SIGN;
	}
	return std::bit_cast<u32>(float(func(std::bit_cast<float>(b))));
}

// less than, equal to or greater than 0, as a is to b; neither may be a NaN
inline int ppc_device::altivec::fp_order(u32 a, u32 b)
{
	s32 const x = (a & F32_SIGN) ? -s32(a & ~F32_SIGN) : s32(a);
	s32 const y = (b & F32_SIGN) ? -s32(b & ~F32_SIGN) : s32(b);
	return (x > y) - (x < y);
}



/***************************************************************************
    INSTRUCTION TABLE
***************************************************************************/

/*-------------------------------------------------
    can_assist - whether an instruction can raise
    the AltiVec assist exception
-------------------------------------------------*/

bool ppc_device::altivec::can_assist(u32 op)
{
	if ((op >> 26) != 0x04)
		return false;
	if (BIT(op, 5))
		return BIT(op, 1, 5) == 0x17;   // VMADDFP, VNMSUBFP

	switch (BIT(op, 0, 11))
	{
		case 0x00a: case 0x04a:                         // VADDFP, VSUBFP
		case 0x10a: case 0x14a: case 0x18a: case 0x1ca: // VREFP, VRSQRTEFP, VEXPTEFP, VLOGEFP
		case 0x20a: case 0x24a: case 0x28a: case 0x2ca: // VRFIN, VRFIZ, VRFIP, VRFIM
		case 0x38a: case 0x3ca:                         // VCTUXS, VCTSXS
			return true;
	}
	return false;
}


/*-------------------------------------------------
    find_handler - return the function for an
    instruction that isn't generated inline
-------------------------------------------------*/

ppc_device::altivec::handler ppc_device::altivec::find_handler(u32 op)
{
	if (BIT(op, 5))
	{
		switch (BIT(op, 0, 6))
		{
			case 0x20: // VMHADDSHS
				return [] (state &core)
						{
							vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
									{
										bool saturated = false;
										for (unsigned i = 0; i < 8; i++)
											d.sh[i] = saturate<s16>(((s32(a.sh[i]) * b.sh[i]) >> 15) + c.sh[i], saturated);
										return saturated;
									});
						};

			case 0x21: // VMHRADDSHS
				return [] (state &core)
						{
							vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
									{
										bool saturated = false;
										for (unsigned i = 0; i < 8; i++)
											d.sh[i] = saturate<s16>((((s32(a.sh[i]) * b.sh[i]) + 0x4000) >> 15) + c.sh[i], saturated);
										return saturated;
									});
						};

			case 0x22: // VMLADDUHM
				return [] (state &core)
						{
							vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
									{
										for (unsigned i = 0; i < 8; i++)
											d.h[i] = (u32(a.h[i]) * b.h[i]) + c.h[i];
									});
						};

			case 0x24: return &sum_products<u8, u8, false>;     // VMSUMUBM
			case 0x25: return &sum_products<s8, u8, false>;     // VMSUMMBM
			case 0x26: return &sum_products<u16, u16, false>;   // VMSUMUHM
			case 0x27: return &sum_products<u16, u16, true>;    // VMSUMUHS
			case 0x28: return &sum_products<s16, s16, false>;   // VMSUMSHM
			case 0x29: return &sum_products<s16, s16, true>;    // VMSUMSHS

			case 0x2b: // VPERM
				return [] (state &core)
						{
							vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
									{
										vreg const source[2] = { a, b };
										u8 const *const table = &source[0].b[0];
										for (unsigned i = 0; i < 16; i++)
											d.b[i] = table[BX(c.b[i] & 31)];
									});
						};

			case 0x2e: // VMADDFP
				return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_madd(a, c, b, nj, assist); }); };

			case 0x2f: // VNMSUBFP
				return [] (state &core)
						{
							// -(a * c - b); a NaN keeps its sign
							fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist)
									{
										u32 const result = fp_madd(a, c, is_nan(b) ? b : (b ^ F32_SIGN), nj, assist);
										return is_nan(result) ? result : (result ^ F32_SIGN);
									});
						};
		}
	}

	// bit 10 is the record bit of the compares
	switch (BIT(op, 0, (BIT(op, 0, 6) == 0x06) ? 10 : 11))
	{
		// integer add and subtract
		case 0x000: return [] (state &core) { lanes<u8>(core, [] (u32 a, u32 b) { return a + b; }); };          // VADDUBM
		case 0x040: return [] (state &core) { lanes<u16>(core, [] (u32 a, u32 b) { return a + b; }); };         // VADDUHM
		case 0x400: return [] (state &core) { lanes<u8>(core, [] (u32 a, u32 b) { return a - b; }); };          // VSUBUBM
		case 0x440: return [] (state &core) { lanes<u16>(core, [] (u32 a, u32 b) { return a - b; }); };         // VSUBUHM
		case 0x200: return [] (state &core) { lanes_sat<u8>(core, [] (s64 a, s64 b) { return a + b; }); };      // VADDUBS
		case 0x240: return [] (state &core) { lanes_sat<u16>(core, [] (s64 a, s64 b) { return a + b; }); };     // VADDUHS
		case 0x280: return [] (state &core) { lanes_sat<u32>(core, [] (s64 a, s64 b) { return a + b; }); };     // VADDUWS
		case 0x300: return [] (state &core) { lanes_sat<s8>(core, [] (s64 a, s64 b) { return a + b; }); };      // VADDSBS
		case 0x340: return [] (state &core) { lanes_sat<s16>(core, [] (s64 a, s64 b) { return a + b; }); };     // VADDSHS
		case 0x380: return [] (state &core) { lanes_sat<s32>(core, [] (s64 a, s64 b) { return a + b; }); };     // VADDSWS
		case 0x600: return [] (state &core) { lanes_sat<u8>(core, [] (s64 a, s64 b) { return a - b; }); };      // VSUBUBS
		case 0x640: return [] (state &core) { lanes_sat<u16>(core, [] (s64 a, s64 b) { return a - b; }); };     // VSUBUHS
		case 0x680: return [] (state &core) { lanes_sat<u32>(core, [] (s64 a, s64 b) { return a - b; }); };     // VSUBUWS
		case 0x700: return [] (state &core) { lanes_sat<s8>(core, [] (s64 a, s64 b) { return a - b; }); };      // VSUBSBS
		case 0x740: return [] (state &core) { lanes_sat<s16>(core, [] (s64 a, s64 b) { return a - b; }); };     // VSUBSHS
		case 0x780: return [] (state &core) { lanes_sat<s32>(core, [] (s64 a, s64 b) { return a - b; }); };     // VSUBSWS
		case 0x180: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return (a > ~b) ? 1 : 0; }); };  // VADDCUW
		case 0x580: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return (a >= b) ? 1 : 0; }); };  // VSUBCUW

		// average, maximum, minimum
		case 0x402: return [] (state &core) { lanes<u8>(core, [] (u32 a, u32 b) { return (a + b + 1) >> 1; }); };   // VAVGUB
		case 0x442: return [] (state &core) { lanes<u16>(core, [] (u32 a, u32 b) { return (a + b + 1) >> 1; }); };  // VAVGUH
		case 0x482: return [] (state &core) { lanes<u32>(core, [] (u64 a, u64 b) { return (a + b + 1) >> 1; }); };  // VAVGUW
		case 0x502: return [] (state &core) { lanes<s8>(core, [] (s32 a, s32 b) { return (a + b + 1) >> 1; }); };   // VAVGSB
		case 0x542: return [] (state &core) { lanes<s16>(core, [] (s32 a, s32 b) { return (a + b + 1) >> 1; }); };  // VAVGSH
		case 0x582: return [] (state &core) { lanes<s32>(core, [] (s64 a, s64 b) { return (a + b + 1) >> 1; }); };  // VAVGSW
		case 0x002: return [] (state &core) { lanes<u8>(core, [] (u8 a, u8 b) { return std::max(a, b); }); };       // VMAXUB
		case 0x042: return [] (state &core) { lanes<u16>(core, [] (u16 a, u16 b) { return std::max(a, b); }); };    // VMAXUH
		case 0x082: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return std::max(a, b); }); };    // VMAXUW
		case 0x102: return [] (state &core) { lanes<s8>(core, [] (s8 a, s8 b) { return std::max(a, b); }); };       // VMAXSB
		case 0x142: return [] (state &core) { lanes<s16>(core, [] (s16 a, s16 b) { return std::max(a, b); }); };    // VMAXSH
		case 0x182: return [] (state &core) { lanes<s32>(core, [] (s32 a, s32 b) { return std::max(a, b); }); };    // VMAXSW
		case 0x202: return [] (state &core) { lanes<u8>(core, [] (u8 a, u8 b) { return std::min(a, b); }); };       // VMINUB
		case 0x242: return [] (state &core) { lanes<u16>(core, [] (u16 a, u16 b) { return std::min(a, b); }); };    // VMINUH
		case 0x282: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return std::min(a, b); }); };    // VMINUW
		case 0x302: return [] (state &core) { lanes<s8>(core, [] (s8 a, s8 b) { return std::min(a, b); }); };       // VMINSB
		case 0x342: return [] (state &core) { lanes<s16>(core, [] (s16 a, s16 b) { return std::min(a, b); }); };    // VMINSH
		case 0x382: return [] (state &core) { lanes<s32>(core, [] (s32 a, s32 b) { return std::min(a, b); }); };    // VMINSW

		// multiply and sum across
		case 0x008: return &multiply<u8, u16, 1>;           // VMULOUB
		case 0x048: return &multiply<u16, u32, 1>;          // VMULOUH
		case 0x108: return &multiply<s8, s16, 1>;           // VMULOSB
		case 0x148: return &multiply<s16, s32, 1>;          // VMULOSH
		case 0x208: return &multiply<u8, u16, 0>;           // VMULEUB
		case 0x248: return &multiply<u16, u32, 0>;          // VMULEUH
		case 0x308: return &multiply<s8, s16, 0>;           // VMULESB
		case 0x348: return &multiply<s16, s32, 0>;          // VMULESH
		case 0x608: return &sum_across_quarter<u8, u32>;    // VSUM4UBS
		case 0x708: return &sum_across_quarter<s8, s32>;    // VSUM4SBS
		case 0x648: return &sum_across_quarter<s16, s32>;   // VSUM4SHS

		case 0x688: // VSUM2SWS
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									bool saturated = false;
									for (unsigned i = 0; i < 4; i += 2)
									{
										d.sw[WX(i)] = 0;
										d.sw[WX(i + 1)] = saturate<s32>(s64(a.sw[i]) + a.sw[i + 1] + b.sw[WX(i + 1)], saturated);
									}
									return saturated;
								});
					};

		case 0x788: // VSUMSWS
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									bool saturated = false;
									d.d[0] = d.d[1] = 0;
									d.sw[WX(3)] = saturate<s32>(s64(a.sw[0]) + a.sw[1] + a.sw[2] + a.sw[3] + b.sw[WX(3)], saturated);
									return saturated;
								});
					};

		// rotate and shift
		case 0x004: return [] (state &core) { lanes<u8>(core, [] (u8 a, u8 b) { return u8((a << (b & 7)) | (a >> (-b & 7))); }); };             // VRLB
		case 0x044: return [] (state &core) { lanes<u16>(core, [] (u16 a, u16 b) { return u16((a << (b & 15)) | (a >> (-b & 15))); }); };       // VRLH
		case 0x084: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return u32((a << (b & 31)) | (a >> (-b & 31))); }); };       // VRLW
		case 0x104: return [] (state &core) { lanes<u8>(core, [] (u32 a, u32 b) { return a << (b & 7); }); };       // VSLB
		case 0x144: return [] (state &core) { lanes<u16>(core, [] (u32 a, u32 b) { return a << (b & 15); }); };     // VSLH
		case 0x184: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return a << (b & 31); }); };     // VSLW
		case 0x204: return [] (state &core) { lanes<u8>(core, [] (u32 a, u32 b) { return a >> (b & 7); }); };       // VSRB
		case 0x244: return [] (state &core) { lanes<u16>(core, [] (u32 a, u32 b) { return a >> (b & 15); }); };     // VSRH
		case 0x284: return [] (state &core) { lanes<u32>(core, [] (u32 a, u32 b) { return a >> (b & 31); }); };     // VSRW
		case 0x304: return [] (state &core) { lanes<s8>(core, [] (s32 a, s32 b) { return a >> (b & 7); }); };       // VSRAB
		case 0x344: return [] (state &core) { lanes<s16>(core, [] (s32 a, s32 b) { return a >> (b & 15); }); };     // VSRAH
		case 0x384: return [] (state &core) { lanes<s32>(core, [] (s32 a, s32 b) { return a >> (b & 31); }); };     // VSRAW

		case 0x1c4: // VSL
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									unsigned const shift = b.b[BX(15)] & 7;
									d.d[0] = (a.d[0] << shift) | ((a.d[1] >> 1) >> (63 - shift));
									d.d[1] = a.d[1] << shift;
								});
					};

		case 0x2c4: // VSR
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									unsigned const shift = b.b[BX(15)] & 7;
									d.d[1] = (a.d[1] >> shift) | ((a.d[0] << 1) << (63 - shift));
									d.d[0] = a.d[0] >> shift;
								});
					};

		case 0x40c: // VSLO
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									unsigned const count = BIT(b.b[BX(15)], 3, 4);
									for (unsigned i = 0; i < 16; i++)
										d.b[BX(i)] = ((i + count) < 16) ? a.b[BX(i + count)] : 0;
								});
					};

		case 0x44c: // VSRO
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									unsigned const count = BIT(b.b[BX(15)], 3, 4);
									for (unsigned i = 0; i < 16; i++)
										d.b[BX(i)] = (i >= count) ? a.b[BX(i - count)] : 0;
								});
					};

		// merge, pack and unpack
		case 0x00c: return &merge<u8, false>;               // VMRGHB
		case 0x04c: return &merge<u16, false>;              // VMRGHH
		case 0x10c: return &merge<u8, true>;                // VMRGLB
		case 0x14c: return &merge<u16, true>;               // VMRGLH
		case 0x08e: return &pack<u16, u8>;                  // VPKUHUS
		case 0x0ce: return &pack<u32, u16>;                 // VPKUWUS
		case 0x10e: return &pack<s16, u8>;                  // VPKSHUS
		case 0x14e: return &pack<s32, u16>;                 // VPKSWUS
		case 0x18e: return &pack<s16, s8>;                  // VPKSHSS
		case 0x1ce: return &pack<s32, s16>;                 // VPKSWSS
		case 0x20e: return &unpack<s8, s16, false>;         // VUPKHSB
		case 0x24e: return &unpack<s16, s32, false>;        // VUPKHSH
		case 0x28e: return &unpack<s8, s16, true>;          // VUPKLSB
		case 0x2ce: return &unpack<s16, s32, true>;         // VUPKLSH
		case 0x34e: return &unpack_pixel<false>;            // VUPKHPX
		case 0x3ce: return &unpack_pixel<true>;             // VUPKLPX

		case 0x00e: // VPKUHUM
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									for (unsigned i = 0; i < 8; i++)
									{
										d.b[BX(i)] = a.h[HX(i)];
										d.b[BX(i + 8)] = b.h[HX(i)];
									}
								});
					};

		case 0x04e: // VPKUWUM
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									for (unsigned i = 0; i < 4; i++)
									{
										d.h[HX(i)] = a.w[WX(i)];
										d.h[HX(i + 4)] = b.w[WX(i)];
									}
								});
					};

		case 0x30e: // VPKPX
			return [] (state &core)
					{
						vectors(core, [] (vreg &d, vreg const &a, vreg const &b, vreg const &c)
								{
									auto const convert = [] (u32 x) { return (BIT(x, 24) << 15) | (BIT(x, 19, 5) << 10) | (BIT(x, 11, 5) << 5) | BIT(x, 3, 5); };
									for (unsigned i = 0; i < 4; i++)
									{
										d.h[HX(i)] = convert(a.w[WX(i)]);
										d.h[HX(i + 4)] = convert(b.w[WX(i)]);
									}
								});
					};

		// compare
		case 0x006: return [] (state &core) { compare<u8>(core, [] (u8 a, u8 b) { return a == b; }); };         // VCMPEQUB
		case 0x046: return [] (state &core) { compare<u16>(core, [] (u16 a, u16 b) { return a == b; }); };      // VCMPEQUH
		case 0x086: return [] (state &core) { compare<u32>(core, [] (u32 a, u32 b) { return a == b; }); };      // VCMPEQUW
		case 0x206: return [] (state &core) { compare<u8>(core, [] (u8 a, u8 b) { return a > b; }); };          // VCMPGTUB
		case 0x246: return [] (state &core) { compare<u16>(core, [] (u16 a, u16 b) { return a > b; }); };       // VCMPGTUH
		case 0x286: return [] (state &core) { compare<u32>(core, [] (u32 a, u32 b) { return a > b; }); };       // VCMPGTUW
		case 0x306: return [] (state &core) { compare<s8>(core, [] (s8 a, s8 b) { return a > b; }); };          // VCMPGTSB
		case 0x346: return [] (state &core) { compare<s16>(core, [] (s16 a, s16 b) { return a > b; }); };       // VCMPGTSH
		case 0x386: return [] (state &core) { compare<s32>(core, [] (s32 a, s32 b) { return a > b; }); };       // VCMPGTSW
		case 0x0c6: return [] (state &core) { compare_fp(core, [] (int order) { return order == 0; }); };       // VCMPEQFP
		case 0x1c6: return [] (state &core) { compare_fp(core, [] (int order) { return order >= 0; }); };       // VCMPGEFP
		case 0x2c6: return [] (state &core) { compare_fp(core, [] (int order) { return order > 0; }); };        // VCMPGTFP

		case 0x3c6: // VCMPBFP
			return [] (state &core)
					{
						u32 const op = core.param0;
						bool const nj = core.vscr & VSCR_NJ;
						lanes<u32>(core, [nj] (u32 a, u32 b) -> u32
								{
									if (is_nan(a) || is_nan(b))
										return 0xc000'0000;
									if (nj)
									{
										a = flush(a);
										b = flush(b);
									}
									return ((fp_order(a, b) > 0) ? 0x8000'0000 : 0) | ((fp_order(a, b ^ F32_SIGN) < 0) ? 0x4000'0000 : 0);
								});
						if (BIT(op, 10))
						{
							vreg const &d = core.vr[G_RD(op)];
							core.cr[6] = !(d.d[0] | d.d[1]) ? 2 : 0;
						}
					};

		// floating point
		case 0x00a: // VADDFP
			return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_add(a, b, nj, assist); }); };

		case 0x04a: // VSUBFP
			return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_add(a, is_nan(b) ? b : (b ^ F32_SIGN), nj, assist); }); };

		case 0x40a: // VMAXFP
		case 0x44a: // VMINFP
			return [] (state &core)
					{
						// for zeros, the sign counts
						bool const minimum = BIT(core.param0, 6);
						bool const nj = core.vscr & VSCR_NJ;
						lanes<u32>(core, [minimum, nj] (u32 a, u32 b) -> u32
								{
									if (is_nan(a))
										return a | F32_QUIET;
									if (is_nan(b))
										return b | F32_QUIET;
									if (nj)
									{
										a = flush(a);
										b = flush(b);
									}
									int const order = fp_order(a, b);
									bool const greater = order ? (order > 0) : !(a & F32_SIGN);
									return (greater != minimum) ? a : b;
								});
					};

		case 0x10a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return ppc7400_estimate::vrefp(b, nj, assist); }); };      // VREFP
		case 0x14a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return ppc7400_estimate::vrsqrtefp(b, nj, assist); }); };  // VRSQRTEFP
		case 0x18a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return ppc7400_estimate::vexptefp(b, nj, assist); }); };   // VEXPTEFP
		case 0x1ca: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return ppc7400_estimate::vlogefp(b, nj, assist); }); };    // VLOGEFP

		case 0x20a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_round(b, nj, assist, [] (float x) { return std::nearbyint(x); }); }); };  // VRFIN
		case 0x24a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_round(b, nj, assist, [] (float x) { return std::trunc(x); }); }); };      // VRFIZ
		case 0x28a: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_round(b, nj, assist, [] (float x) { return std::ceil(x); }); }); };       // VRFIP
		case 0x2ca: return [] (state &core) { fp(core, [] (u32 a, u32 b, u32 c, bool nj, bool &assist) { return fp_round(b, nj, assist, [] (float x) { return std::floor(x); }); }); };      // VRFIM

		case 0x30a: return &convert_to_float<u32>;          // VCFUX
		case 0x34a: return &convert_to_float<s32>;          // VCFSX
		case 0x38a: return &convert_to_int<u32>;            // VCTUXS
		case 0x3ca: return &convert_to_int<s32>;            // VCTSXS
	}

	throw emu_fatalerror("ppc_device::altivec: no handler for opcode %08X\n", op);
}
