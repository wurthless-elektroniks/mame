// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ppcest.cpp

    The estimate instructions of the PowerPC 7400, bit for bit.

***************************************************************************/

#include "emu.h"
#include "ppcest.h"

#include "ppccom.h"

#include <algorithm>
#include <bit>


namespace {

struct segment { u32 base, slope; };

// 1/x for x in [1, 2) in 32 segments.  The base is the 24-bit significand of the
// result, and the slope is per 1/16384 of x.  Gekko's fres has the same table, but
// takes one more bit of x.
constexpr segment recip[32] =
{
	{ 0xfff800, 0x3e1 }, { 0xf83800, 0x3a7 }, { 0xf0ea00, 0x371 }, { 0xea0800, 0x340 },
	{ 0xe38800, 0x313 }, { 0xdd6200, 0x2ea }, { 0xd79000, 0x2c4 }, { 0xd20800, 0x2a0 },
	{ 0xccc800, 0x27f }, { 0xc7ca00, 0x261 }, { 0xc30800, 0x245 }, { 0xbe8000, 0x22a },
	{ 0xba2c00, 0x212 }, { 0xb60800, 0x1fb }, { 0xb21400, 0x1e5 }, { 0xae4a00, 0x1d1 },
	{ 0xaaa800, 0x1be }, { 0xa72c00, 0x1ac }, { 0xa3d600, 0x19b }, { 0xa09e00, 0x18b },
	{ 0x9d8800, 0x17c }, { 0x9a9000, 0x16e }, { 0x97ae00, 0x15b }, { 0x94f800, 0x15b },
	{ 0x924400, 0x143 }, { 0x8fbe00, 0x143 }, { 0x8d3800, 0x12d }, { 0x8ade00, 0x12d },
	{ 0x888400, 0x11a }, { 0x865000, 0x11a }, { 0x841c00, 0x108 }, { 0x820c00, 0x106 }
};

// 1/sqrt(x), first for x in [2, 4) and then for [1, 2), in 16 segments each, with
// two more fraction bits than the result.  Gekko's frsqrte has the same table.
constexpr segment rsqrt[32] =
{
	{ 0x2d3f400, 0x568 }, { 0x2be5c00, 0x4f3 }, { 0x2aa9400, 0x48d }, { 0x2986000, 0x435 },
	{ 0x2879000, 0x3e7 }, { 0x277f800, 0x3a2 }, { 0x2697000, 0x365 }, { 0x25be000, 0x32e },
	{ 0x24f2800, 0x2fc }, { 0x2433800, 0x2d0 }, { 0x237f800, 0x2a8 }, { 0x22d5c00, 0x283 },
	{ 0x2235000, 0x261 }, { 0x219cc00, 0x243 }, { 0x210c400, 0x226 }, { 0x2082c00, 0x20b },
	{ 0x3ffd000, 0x7a4 }, { 0x3e14800, 0x700 }, { 0x3c55000, 0x670 }, { 0x3ab9000, 0x5f2 },
	{ 0x393c800, 0x584 }, { 0x37db800, 0x524 }, { 0x3693000, 0x4cc }, { 0x3560000, 0x47e },
	{ 0x3440800, 0x43a }, { 0x3332800, 0x3fa }, { 0x3234000, 0x3c2 }, { 0x3143800, 0x38e },
	{ 0x3060800, 0x35e }, { 0x2f89000, 0x332 }, { 0x2ebc800, 0x30a }, { 0x2dfa000, 0x2e6 }
};

// log2(x) for x in [1, 2), at every 1/32, in units of 1/64
constexpr u8 log2_base[32] =
{
	 0,  3,  6,  8, 11, 13, 16, 18, 20, 22, 24, 26, 28, 30, 32, 34,
	36, 38, 40, 42, 44, 46, 48, 50, 52, 53, 54, 56, 58, 60, 61, 62
};

// 2^x - 1 for x in [0, 1), at every 1/32, in units of 1/64
constexpr u8 exp2_base[32] =
{
	 0,  1,  2,  3,  4,  6,  8, 10, 12, 14, 16, 18, 20, 22, 24, 26,
	28, 30, 32, 34, 36, 38, 40, 42, 44, 46, 49, 51, 54, 56, 59, 61
};

// the upper 7 fraction bits of 1/sqrt(x) for x in [2, 4) and then [1, 2)
constexpr u8 frsqrte_table[32] =
{
	0x32, 0x2d, 0x28, 0x24, 0x20, 0x1c, 0x19, 0x15, 0x12, 0x0f, 0x0d, 0x0a, 0x08, 0x05, 0x03, 0x01,
	0x7c, 0x75, 0x6e, 0x68, 0x62, 0x5d, 0x58, 0x53, 0x4f, 0x4b, 0x47, 0x43, 0x40, 0x3d, 0x39, 0x36
};


constexpr u32 F32_SIGN  = 0x8000'0000;
constexpr u32 F32_INF   = 0x7f80'0000;
constexpr u32 F32_QNAN  = 0x7fc0'0000;
constexpr u32 F32_QUIET = 0x0040'0000;
constexpr u32 F32_ONE   = 0x3f80'0000;

constexpr u64 F64_SIGN       = 0x8000'0000'0000'0000;
constexpr u64 F64_INF        = 0x7ff0'0000'0000'0000;
constexpr u64 F64_QNAN       = 0x7ff8'0000'0000'0000;
constexpr u64 F64_QUIET      = 0x0008'0000'0000'0000;
constexpr u64 F64_HIDDEN     = 0x0010'0000'0000'0000;
constexpr u64 F64_MAX_SINGLE = 0x47ef'ffff'e000'0000;

constexpr u32 FPSCR_FR = 0x0004'0000;
constexpr u32 FPSCR_FI = 0x0002'0000;
constexpr u32 FPSCR_NI = 0x0000'0004;


constexpr bool is_nan(u32 x)    { return (x & ~F32_SIGN) > F32_INF; }
constexpr bool is_denorm(u32 x) { return !(x & F32_INF) && (x & ~F32_SIGN); }
constexpr bool is_small(u32 x)  { return !(x & F32_INF); }                      // zero or denormal

// Splits a double into a 53-bit significand and a biased exponent, which is 0 or
// less for denormals.
u64 split(u64 x, int &exp)
{
	u64 m = x & (F64_HIDDEN - 1);
	exp = BIT(x, 52, 11);
	if (exp)
		return m | F64_HIDDEN;
	for (exp = 1; !(m & F64_HIDDEN); exp--)
		m <<= 1;
	return m;
}

// FPRF for a result, where numbers below 2^min_exp count as denormal
constexpr u32 fprf(u64 r, int min_exp)
{
	bool const neg = BIT(r, 63);
	u64 const mag = r & ~F64_SIGN;

	if (mag > F64_INF)
		return FPRF_QUIET_NAN;
	else if (mag == F64_INF)
		return neg ? FPRF_NEG_INF : FPRF_POS_INF;
	else if (!mag)
		return neg ? FPRF_NEG_ZERO : FPRF_POS_ZERO;
	else if (int(BIT(r, 52, 11)) < (min_exp + 1023))
		return neg ? FPRF_NEG_DENORM : FPRF_POS_DENORM;
	else
		return neg ? FPRF_NEG_NORMAL : FPRF_POS_NORMAL;
}

// sets FR, FI and exception bits, and works out FX, VX and FEX
void raise(u32 &fpscr, u32 flags)
{
	u32 const old = fpscr;

	fpscr = (fpscr & ~(FPSCR_FR | FPSCR_FI | FPSCR_VX | FPSCR_FEX)) | flags;
	if (fpscr & ~old & ((FPSCR_X_MASK & ~FPSCR_VX) | FPSCR_VX_ANY))
		fpscr |= FPSCR_FX;
	if (fpscr & FPSCR_VX_ANY)
		fpscr |= FPSCR_VX;
	if ((fpscr >> 22) & fpscr & FPSCR_ENABLE_MASK)      // the enables are in the same order as the exceptions
		fpscr |= FPSCR_FEX;
}

// Rounds sig * 2^(e - 11) to single precision in the usual way, where sig has 12
// bits, the top one set.  Only denormals can be inexact.
u64 round_single(u64 sign, u32 sig, int e, u32 fpscr, u32 &flags)
{
	int const rn = fpscr & 3;

	if (e > 127)
	{
		if (fpscr & FPSCR_OE)
		{
			flags = FPSCR_OX;
			e -= 192;
		}
		else
		{
			flags = FPSCR_OX | FPSCR_XX | FPSCR_FI;
			return sign | (((rn == 1) || (rn == (sign ? 2 : 3))) ? F64_MAX_SINGLE : F64_INF);
		}
	}
	else if (e < -126)
	{
		if (fpscr & FPSCR_UE)
		{
			flags = FPSCR_UX;
			e += 192;
		}
		else if (fpscr & FPSCR_NI)
		{
			flags = FPSCR_UX | FPSCR_XX | FPSCR_FI;
			return sign;
		}
		else if (e < (-149 + 11))
		{
			// the last bit that counts is 2^-149; past 13, all of it is below half a unit
			int const shift = std::min(-149 + 11 - e, 13);
			u32 const rest = sig & ((1U << shift) - 1);
			u32 const half = 1U << (shift - 1);
			bool up;
			sig >>= shift;
			switch (rn)
			{
				case 0:  up = (rest > half) || ((rest == half) && (sig & 1)); break;
				case 1:  up = false; break;
				case 2:  up = rest && !sign; break;
				default: up = rest && sign; break;
			}
			if (rest)
				flags = FPSCR_UX | FPSCR_XX | FPSCR_FI | (up ? FPSCR_FR : 0);
			if (up)
				sig++;
			if (!sig)
				return sign;
			for (e = -149 + 11; !BIT(sig, 11); e--)
				sig <<= 1;
		}
	}
	return sign | (u64(e + 1023) << 52) | (u64(sig & 0x7ff) << 41);
}

} // anonymous namespace


namespace ppc7400_estimate {

u32 vrefp(u32 x, bool nj, bool &assist)
{
	u32 const sign = x & F32_SIGN;

	if (is_nan(x))
		return x | F32_QUIET;
	if ((x & ~F32_SIGN) == F32_INF)
		return sign;
	if (is_small(x))
	{
		if (!nj && is_denorm(x))
			assist = true;
		return sign | F32_INF;
	}

	// not the denormal that the table would give
	if ((x & ~F32_SIGN) == 0x7e80'0000)
		return sign | 0x0080'0000;

	int const e = 253 - BIT(x, 23, 8);
	if (e <= 0)
	{
		if (!nj)
			assist = true;
		return sign;
	}
	segment const &s = recip[BIT(x, 18, 5)];
	return sign | (u32(e) << 23) | ((s.base - (s.slope * BIT(x, 9, 9))) & 0x007f'ffff);
}

u32 vrsqrtefp(u32 x, bool nj, bool &assist)
{
	if (is_nan(x))
		return x | F32_QUIET;
	if (is_small(x))
	{
		if (!nj && is_denorm(x))
			assist = true;
		return (x & F32_SIGN) | F32_INF;
	}
	if (x & F32_SIGN)
		return F32_QNAN;
	if (x == F32_INF)
		return 0;

	// round the two extra bits off to nearest even
	int const e = BIT(x, 23, 8);
	segment const &s = rsqrt[(BIT(e, 0) << 4) | BIT(x, 19, 4)];
	u32 const v = s.base - (s.slope * BIT(x, 9, 10));
	return (u32((380 - e - BIT(e, 0)) / 2) << 23) | (((v + 1 + BIT(v, 2)) >> 2) & 0x007f'ffff);
}

u32 vlogefp(u32 x, bool nj, bool &assist)
{
	if (is_nan(x))
		return x | F32_QUIET;
	if (is_small(x))
	{
		if (!nj && is_denorm(x))
			assist = true;
		return F32_SIGN | F32_INF;
	}
	if (x & F32_SIGN)
		return F32_QNAN;
	if (x == F32_INF)
		return x;

	// fixed point with 12 fraction bits; the slope is 1, or 1/2 in some segments
	u32 const i = BIT(x, 18, 5);
	u32 t = BIT(x, 11, 7);
	if ((i == 24) || (i == 25) || (i == 29) || (i == 30))
		t >>= 1;
	s32 const v = ((int(BIT(x, 23, 8)) - 127) * 4096) + (log2_base[i] * 64) + t;

	// this always fits a float exactly
	if (!v)
		return 0;
	u32 const mag = (v < 0) ? -v : v;
	int const shift = std::countl_zero(mag) - 8;
	return ((v < 0) ? F32_SIGN : 0) | (u32(127 + 11 - shift) << 23) | ((mag << shift) & 0x007f'ffff);
}

u32 vexptefp(u32 x, bool nj, bool &assist)
{
	if (is_nan(x))
		return x | F32_QUIET;
	if (is_small(x))
		return F32_ONE;

	bool const neg = x & F32_SIGN;
	int const exp = BIT(x, 23, 8);
	if (exp >= (127 + 8))                               // 256 and up, infinity
	{
		if (neg && !nj && (exp != 255))
			assist = true;
		return neg ? 0 : F32_INF;
	}

	// Truncate to 15 fraction bits, negate if necessary, and then round down to
	// 12.  The offset of 512 keeps it positive.
	u32 v = (exp < (127 - 15)) ? 0 : (((x & 0x007f'ffff) | 0x0080'0000) >> (127 + 8 - exp));
	v = ((512U << 15) + (neg ? -v : v)) >> 3;
	int const e = int(v >> 12) - 512 + 127;
	if (e >= 255)
		return F32_INF;
	if (e <= 0)
	{
		if (!nj)
			assist = true;
		return 0;
	}

	// the slope is 1, or 1/2 up to 1/8; the last segment has a step in it
	u32 const f = v & 4095;
	u32 const i = f >> 7;
	u32 t = f & 127;
	if (i < 4)
		t >>= 1;
	else if (f >= 4032)
		t += 64;
	return (u32(e) << 23) | (((exp2_base[i] * 64) + t) << 11);
}


void fres(u64 &frd, u64 frb, u32 &fpscr)
{
	// the exact reciprocal, truncated to 12 significant bits and then rounded to single
	u64 const sign = frb & F64_SIGN;
	u64 const mag = frb & ~F64_SIGN;
	u32 flags = 0;
	u64 r;

	if (mag > F64_INF)
	{
		if (!(frb & F64_QUIET))
			flags = FPSCR_VXSNAN;
		r = (frb | F64_QUIET) & ~u64(0x1fff'ffff);
	}
	else if (mag == F64_INF)
	{
		r = sign;
	}
	else if (!mag)
	{
		flags = FPSCR_ZX;
		r = sign | F64_INF;
	}
	else
	{
		int e;
		u64 const m = split(frb, e);
		if (m == F64_HIDDEN)
			r = round_single(sign, 0x800, 1023 - e, fpscr, flags);
		else    // 2^64 / m has 12 bits here, and m never divides 2^64
			r = round_single(sign, u32(~u64(0) / m), 1022 - e, fpscr, flags);
	}

	raise(fpscr, flags);
	if (((flags & FPSCR_VXSNAN) && (fpscr & FPSCR_VE)) || ((flags & FPSCR_ZX) && (fpscr & FPSCR_ZE)))
		return;

	// with UE set, the exponent of a tiny result was moved up instead
	fpscr = (fpscr & ~FPRF_MASK) | fprf(r, (flags == FPSCR_UX) ? -1022 : -126);
	frd = r;
}

void frsqrte(u64 &frd, u64 frb, u32 &fpscr)
{
	u64 const mag = frb & ~F64_SIGN;
	u32 flags = 0;
	u64 r;

	if (mag > F64_INF)
	{
		if (!(frb & F64_QUIET))
			flags = FPSCR_VXSNAN;
		r = frb | F64_QUIET;
	}
	else if (!mag)
	{
		flags = FPSCR_ZX;
		r = frb | F64_INF;
	}
	else if (frb & F64_SIGN)
	{
		flags = FPSCR_VXSQRT;
		r = F64_QNAN;
	}
	else if (frb == F64_INF)
	{
		r = 0;
	}
	else
	{
		int e;
		u64 const m = split(frb, e);
		int const odd = e & 1;
		r = (u64((3068 - e - odd) / 2) << 52) | (u64(frsqrte_table[(odd << 4) | BIT(m, 48, 4)]) << 45);
	}

	raise(fpscr, flags);
	if (((flags & (FPSCR_VXSNAN | FPSCR_VXSQRT)) && (fpscr & FPSCR_VE)) || ((flags & FPSCR_ZX) && (fpscr & FPSCR_ZE)))
		return;

	fpscr = (fpscr & ~FPRF_MASK) | fprf(r, -1022);
	frd = r;
}

} // namespace ppc7400_estimate
