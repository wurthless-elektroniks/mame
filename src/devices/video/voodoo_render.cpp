// license:BSD-3-Clause
// copyright-holders:Aaron Giles
/***************************************************************************

    voodoo_render.cpp

    3dfx Voodoo Graphics SST-1/2 emulator.

***************************************************************************/

#include "emu.h"
#include "voodoo.h"

#include "endianness.h"

#include <bit>


namespace voodoo {

static constexpr bool LOG_RASTERIZERS = false;

struct static_rasterizer_info
{
	voodoo_renderer::rasterizer_mfp mfp;
	rasterizer_params params;
};

extern static_rasterizer_info s_predef_raster_table[];


// fast dither lookup
std::unique_ptr<u8[]> dither_helper::s_dither4_lookup;
std::unique_ptr<u8[]> dither_helper::s_dither2_lookup;
std::unique_ptr<u8[]> dither_helper::s_nodither_lookup;

u8 const dither_helper::s_dither_matrix_4x4[16] =
{
	 0,  8,  2, 10,
	12,  4, 14,  6,
	 3, 11,  1,  9,
	15,  7, 13,  5
};
// Using this matrix allows iteagle video memory tests to pass
u8 const dither_helper::s_dither_matrix_2x2[16] =
{
	 8, 10,  8, 10,
	11,  9, 11,  9,
	 8, 10,  8, 10,
	11,  9, 11,  9
};

static const rectangle global_cliprect(-4096, 4095, -4096, 4095);



//**************************************************************************
//  STATIC HELPERS
//**************************************************************************

//-------------------------------------------------
//  compute_wfloat - compute the pseudo-floating
//  point version of the iterated W value
//-------------------------------------------------

inline s32 ATTR_FORCE_INLINE compute_wfloat(s64 iterw)
{
	int exp = std::countl_zero(u64(iterw)) - 16;
	if (exp < 0)
		return 0x0000;
	if (exp >= 16)
		return 0xffff;
	return ((exp << 12) | ((iterw >> (35 - exp)) ^ 0x1fff)) + 1;
}


//-------------------------------------------------
//  clamped_argb - clamp the incoming ARGB color
//  according to the clamping settings, or do the
//  fake pseudo-clamp described in the Voodoo
//  manual
//-------------------------------------------------

inline rgbaint_t ATTR_FORCE_INLINE clamped_argb(const rgbaint_t &iterargb, reg_fbz_colorpath const fbzcp)
{
	rgbaint_t result(iterargb);
	result.shr_imm(20);

	// clamped case is easy
	if (fbzcp.rgbzw_clamp() != 0)
	{
		result.clamp_to_uint8();
		return result;
	}

	// for each component:
	//    result = val & 0xfff;
	//    if (result == 0xfff) result = 0;
	//    if (result == 0x100) result = 0xff;

	// check against 0xfff and force to 0
	rgbaint_t temp1(result);
	rgbaint_t temp2(result);
	temp1.cmpeq_imm(0xfff);
	temp2.cmpeq_imm(0x100);
	result.andnot_reg(temp1);
	result.or_reg(temp2);
	result.and_imm(0xff);
	return result;
}


//-------------------------------------------------
//  clamped_z - clamp the Z value according to the
//  clamping settings, or do the fake pseudo-clamp
//  described in the Voodoo manual
//-------------------------------------------------

inline s32 ATTR_FORCE_INLINE clamped_z(s32 iterz, reg_fbz_colorpath const fbzcp)
{
	// clamped case is easy
	if (fbzcp.rgbzw_clamp() != 0)
		return std::clamp(iterz >> 12, 0, 0xffff);

	// non-clamped case has specific behaviors
	u32 result = u32(iterz) >> 12;
	if (result == 0xfffff)
		return 0;
	if (result == 0x10000)
		return 0xffff;
	return result & 0xffff;
}


//-------------------------------------------------
//  clamped_w - clamp the W value according to the
//  clamping settings, or do the fake pseudo-clamp
//  described in the Voodoo manual
//-------------------------------------------------

inline s32 ATTR_FORCE_INLINE clamped_w(s64 iterw, reg_fbz_colorpath const fbzcp)
{
	// clamped case is easy
	if (fbzcp.rgbzw_clamp() != 0)
		return std::clamp(s32(iterw >> 48), 0, 0xff);

	// non-clamped case has specific behaviors
	u32 result = u64(iterw) >> 48;
	if (result == 0xffff)
		return 0;
	if (result == 0x100)
		return 0xff;
	return result & 0xff;
}


//-------------------------------------------------
//  fast_log2 - computes the log2 of a double-
//  precision value as a 24.8 value; if the double
//  was converted from a fixed-point integer, the
//  number of fractional bits should be specified
//  by fracbits
//-------------------------------------------------

// fast_log2's fractional log2 of the top 7 mantissa bits (PUML blocks read it as a region)
static u8 const s_fast_log2_table[128] =
{
	  0,   2,   5,   8,  11,  14,  16,  19,  22,  25,  27,  30,  33,  35,  38,  40,
	 43,  46,  48,  51,  53,  56,  58,  61,  63,  65,  68,  70,  73,  75,  77,  80,
	 82,  84,  87,  89,  91,  93,  96,  98, 100, 102, 104, 106, 109, 111, 113, 115,
	117, 119, 121, 123, 125, 127, 129, 132, 134, 136, 138, 140, 141, 143, 145, 147,
	149, 151, 153, 155, 157, 159, 161, 162, 164, 166, 168, 170, 172, 173, 175, 177,
	179, 181, 182, 184, 186, 188, 189, 191, 193, 194, 196, 198, 200, 201, 203, 205,
	206, 208, 209, 211, 213, 214, 216, 218, 219, 221, 222, 224, 225, 227, 229, 230,
	232, 233, 235, 236, 238, 239, 241, 242, 244, 245, 247, 248, 250, 251, 253, 254
};

inline s32 ATTR_FORCE_INLINE fast_log2(double value, int fracbits = 0)
{
	// negative values return 0
	if (UNEXPECTED(value < 0))
		return 0;

	// convert the value to a raw integer
	union { double d; u64 i; } temp;
	temp.d = value;

	// we only care about the 11-bit exponent and top 7 bits of mantissa
	// (sign is already assured to be 0)
	u32 ival = temp.i >> 45;

	// extract exponent, unbias, and adjust for fixed-point fraction
	s32 exp = (ival >> 7) - 1023 - fracbits;

	// use top 7 bits of mantissa to look up fractional log, and combine
	// the integral and fractional parts
	return (exp << 8) | s_fast_log2_table[ival & 127];
}



//-------------------------------------------------
//  compute_lodbase - compute the base LOD value
//-------------------------------------------------

inline s32 ATTR_FORCE_INLINE compute_lodbase(s64 dsdx, s64 dsdy, s64 dtdx, s64 dtdy)
{
	// compute (ds^2 + dt^2) in both X and Y; note that these values are
	// each .32, so the square is a .64 fixed point value
	double fdsdx = double(dsdx);
	double fdsdy = double(dsdy);
	double fdtdx = double(dtdx);
	double fdtdy = double(dtdy);
	double texdx = fdsdx * fdsdx + fdtdx * fdtdx;
	double texdy = fdsdy * fdsdy + fdtdy * fdtdy;

	// pick whichever is larger
	double maxval = std::max(texdx, texdy);

	// use our fast reciprocal/log on this value; 64 to indicate how many
	// bits of fractional resolution in the source, and divide by 2 because
	// we really want the log of the square root
	return fast_log2(maxval, 64) / 2;
}


//-------------------------------------------------
//  compute_perspective_lod - EXPERIMENT: exact
//  per-pixel LOD for perspective-correct texturing
//-------------------------------------------------

// The iterated S and T are S/W and T/W, so the texture coordinate is
// s = S/q with q = 1/W, and its true screen-space gradient is
//   ds/dx = (dS/dx - s * dq/dx) / q
// compute_lodbase() plus the log2(q) correction in fetch_texel() only
// keeps the first term; the dropped term is zero when q is constant (a
// surface facing the viewer) and grows with |s| on surfaces seen at an
// angle.  Neither the SST-1 nor the Voodoo2 spec gives the hardware's
// equation, so this is for comparison, not a claim about the chip.
static constexpr bool EXACT_PERSPECTIVE_LOD = true;

inline s32 compute_perspective_lod(double iters, double itert, double iterw, s64 dsdx, s64 dsdy, s64 dtdx, s64 dtdy, s64 dwdx, s64 dwdy)
{
	// returns the LOD in the same 8.8 format as compute_lodbase(), already
	// including the 1/W term, so the caller must not subtract log2(q) again
	double const s = iters / iterw;
	double const t = itert / iterw;
	double const sx = (double(dsdx) - s * double(dwdx)) / iterw;
	double const tx = (double(dtdx) - t * double(dwdx)) / iterw;
	double const sy = (double(dsdy) - s * double(dwdy)) / iterw;
	double const ty = (double(dtdy) - t * double(dwdy)) / iterw;
	double const maxval = std::max(sx * sx + tx * tx, sy * sy + ty * ty);
	if (!(maxval > 0.0))
		return -(1 << 16); // no texture change at all: clamps to lodmin
	return fast_log2(maxval) / 2;
}



//**************************************************************************
//  RASTERIZER PARAMS
//**************************************************************************

//-------------------------------------------------
//  operator== - compare all values
//-------------------------------------------------

bool rasterizer_params::operator==(rasterizer_params const &rhs) const
{
	return (m_generic == rhs.m_generic &&
			m_fbzcp == rhs.m_fbzcp &&
			m_fbzmode == rhs.m_fbzmode &&
			m_alphamode == rhs.m_alphamode &&
			m_fogmode == rhs.m_fogmode &&
			m_texmode0 == rhs.m_texmode0 &&
			m_texmode1 == rhs.m_texmode1);
}


//-------------------------------------------------
//  compute - compute the normalized rasterizer
//  parameters based on the current register state
//-------------------------------------------------

void rasterizer_params::compute(voodoo_regs &regs, voodoo_regs *tmu0regs, voodoo_regs *tmu1regs)
{
	// these values are normalized to ignore irrelevant bits
	m_generic = 0;
	m_fbzcp = regs.fbz_colorpath().normalize();
	m_fbzmode = regs.fbz_mode().normalize();
	m_alphamode = regs.alpha_mode().normalize();
	m_fogmode = regs.fog_mode().normalize();
	m_texmode0 = reg_texture_mode::NONE;
	m_texmode1 = reg_texture_mode::NONE;
	if (!regs.fbi_init3().disable_tmus())
	{
		if (tmu0regs != nullptr && tmu0regs->texture_lod().lod_min() <= 32)
		{
			m_texmode0 = tmu0regs->texture_mode().normalize();
			m_generic |= GENERIC_TEX0;
			if (tmu0regs->trexinit_send_tmu_config())
				m_texmode0 |= reg_texture_mode::TMU_CONFIG_MASK;
		}
		if (tmu1regs != nullptr && tmu1regs->texture_lod().lod_min() <= 32)
		{
			m_texmode1 = tmu1regs->texture_mode().normalize();
			m_generic |= GENERIC_TEX1;
		}
	}
	compute_equations();
}


//-------------------------------------------------
//  compute_equations - compute equations based
//  on the captured state
//-------------------------------------------------

void rasterizer_params::compute_equations()
{
	// start with the color equation
	m_color_equation = color_equation::from_fbzcp(m_fbzcp);

	// if it doesn't consume any texels, zap the textures; we're done
	if (!m_color_equation.uses_any(color_source::texel0))
	{
		m_texmode0 = m_texmode1 = reg_texture_mode::NONE;
		m_generic = 0;
		return;
	}

	// check the TMU1 equation
	if (m_generic & GENERIC_TEX1)
	{
		m_tex1_equation = color_equation::from_texmode(m_texmode1, color_source::texel1, color_source::zero);

		// if it's identity, mark it and clear out the equation mask
		if (m_tex1_equation.is_identity(color_source::texel1))
		{
			m_generic |= GENERIC_TEX1_IDENTITY;
			m_texmode1 &= ~reg_texture_mode::EQUATION_MASK;
		}
	}

	// check the TMU0 equation
	if (m_generic & GENERIC_TEX0)
	{
		m_tex0_equation = color_equation::from_texmode(m_texmode0, color_source::texel0, (m_generic & GENERIC_TEX1) ? color_source::texel1 : color_source::zero);

		// special case the send configuration
		if (!(m_texmode0 & reg_texture_mode::TMU_CONFIG_MASK))
		{
			if (m_tex0_equation.is_identity(color_source::texel0))
			{
				// if identity returning ourself, the downstream TMU doesn't matter
				m_generic = (m_generic & ~(GENERIC_TEX1 | GENERIC_TEX1_IDENTITY)) | GENERIC_TEX0_IDENTITY;
				m_texmode0 &= ~reg_texture_mode::EQUATION_MASK;
				m_texmode1 = reg_texture_mode::NONE;
			}
			else if (m_tex0_equation.is_identity(color_source::texel1))
			{
				// if identity returning the downstream value, we're just a passthrough and we don't matter
				m_generic &= ~GENERIC_TEX0;
				m_texmode0 = reg_texture_mode::NONE;
			}
		}
	}
}


//-------------------------------------------------
//  hash - return a hash of the current values
//-------------------------------------------------

u32 rasterizer_params::hash() const
{
	using std::rotl;
	return m_generic ^
			rotl<u32>(m_alphamode, 0) ^
			rotl<u32>(m_fbzmode, 6) ^
			rotl<u32>(m_fbzcp, 12) ^
			rotl<u32>(m_fogmode, 18) ^
			rotl<u32>(m_texmode0, 24) ^
			rotl<u32>(m_texmode1, 30);
}



//**************************************************************************
//  DITHER HELPER
//**************************************************************************

//-------------------------------------------------
//  init_static - initialize static tables
//-------------------------------------------------

void dither_helper::init_static()
{
	// create static dithering tables
	s_dither4_lookup = std::make_unique<u8[]>(256*4*4*2);
	s_dither2_lookup = std::make_unique<u8[]>(256*4*4*2);
	s_nodither_lookup = std::make_unique<u8[]>(256*4*2);
	for (int val = 0; val < 256*4*4*2; val++)
	{
		int color = (val >> 0) & 0xff;
		int g = (val >> 8) & 1;
		int x = (val >> 9) & 3;
		int y = (val >> 11) & 3;

		if (!g)
		{
			s_dither4_lookup[val] = dither_rb(color, s_dither_matrix_4x4[y * 4 + x]);
			s_dither2_lookup[val] = dither_rb(color, s_dither_matrix_2x2[y * 4 + x]);
		}
		else
		{
			s_dither4_lookup[val] = dither_g(color, s_dither_matrix_4x4[y * 4 + x]);
			s_dither2_lookup[val] = dither_g(color, s_dither_matrix_2x2[y * 4 + x]);
		}
	}
	for (int val = 0; val < 256*4*2; val++)
	{
		int color = (val >> 0) & 0xff;
		int g = (val >> 8) & 1;

		if (!g)
			s_nodither_lookup[val] = color >> 3;
		else
			s_nodither_lookup[val] = color >> 2;
	}
}


//**************************************************************************
//  COLOR SOURCE
//**************************************************************************

//-------------------------------------------------
//  simplify - simplify the individual values
//-------------------------------------------------

void color_source::simplify()
{
	// convert inverted zero to one
	if (m_rgb == (ZERO | FLAG_INVERTED))
		m_rgb = ONE;
	if (m_alpha == (ZERO | FLAG_INVERTED))
		m_alpha = ONE;
}


//-------------------------------------------------
//  string - return a string version of the
//  components
//-------------------------------------------------

std::string color_source::as_string() const
{
	static char const * const s_names[] =
	{
		"zero",
		"one",
		"color0",
		"color1",
		"iterargb",
		"clampz",
		"clipw",
		"",
		"texel0",
		"texel1",
		"detailfactor",
		"lodfrac",
		"color/iterargb via texel0 alpha"
	};
	static char const * const s_flags[] =
	{
		"",
		".alphaexpanded",
		".inverted",
		".alphaexpanded.inverted",
	};
	std::string result;

	// determine global tags
	char const *tag = "";
	if (is_constant())
		tag = "[const]";
	else if (is_constant_or_iterated())
		tag = "[iter]";

	// simplest case: RGB and alpha are the same and non-ambiguous
	if (m_alpha == m_rgb || (is_uniform_alpha() && (alpha_base() == DETAIL_FACTOR || alpha_base() == LOD_FRACTION)))
		return string_format("{ %s%s }%s", s_names[alpha_base()], s_flags[alpha_flags()], tag);

	// slightly less simple: RGB and alpha are both smeared alpha values
	if (is_uniform_alpha())
		return string_format("{ %s.alpha%s }%s", s_names[alpha_base()], s_flags[alpha_flags()], tag);

	// full complexity case
	char const *tag_alpha = "";
	char const *tag_rgb = "";
	if (tag[0] == 0)
	{
		if (is_alpha_constant())
			tag_alpha = "[const]";
		else if (is_alpha_constant_or_iterated())
			tag_alpha = "[iter]";
		if (is_rgb_constant())
			tag_rgb = "[const]";
		else if (is_rgb_constant_or_iterated())
			tag_rgb = "[iter]";
	}
	return string_format("{ %s%s%s, %s%s%s }%s", s_names[alpha_base()], s_flags[alpha_flags()], tag_alpha, s_names[rgb_base()], s_flags[rgb_flags()], tag_rgb, tag);
}

// constant values
color_source const color_source::zero(color_source::ZERO, color_source::ZERO);
color_source const color_source::one(color_source::ONE, color_source::ONE);
color_source const color_source::iterated_argb(color_source::ITERATED_ARGB, color_source::ITERATED_ARGB);
color_source const color_source::color0(color_source::COLOR0, color_source::COLOR0);
color_source const color_source::color1(color_source::COLOR1, color_source::COLOR1);
color_source const color_source::texel0(color_source::TEXEL0, color_source::TEXEL0);
color_source const color_source::texel1(color_source::TEXEL1, color_source::TEXEL1);


//**************************************************************************
//  COLOR EQUATION
//**************************************************************************

//-------------------------------------------------
//  simplify - simplify an equation for optimal
//  SIMD operations
//-------------------------------------------------

void color_equation::simplify()
{
	// simplify each internally
	m_color.simplify();
	m_subtract.simplify();
	m_multiply.simplify();
	m_add.simplify();

	// if subtract is zero, we can maybe swap things between color and multiply to
	// make things neater
	if (m_subtract.is_zero())
	{
		bool swap = false;

		// if both are split types and swapping will line one up, do it for sure
		if (!m_color.is_uniform() && !m_multiply.is_uniform())
			if (m_multiply.alpha_base() == m_color.rgb_base() || m_multiply.rgb_base() == m_color.alpha_base())
				swap = true;

		// if neither is a constant/iterated and swapping will make one of them into
		// a constant/iterated, do it
		if (!m_color.is_constant_or_iterated() && !m_multiply.is_constant_or_iterated())
			if (m_color.is_rgb_constant_or_iterated() != m_color.is_alpha_constant_or_iterated() && m_multiply.is_rgb_constant_or_iterated() != m_multiply.is_alpha_constant_or_iterated())
				swap = true;

		// do the swap
		if (swap)
		{
			auto temp = m_color.rgb();
			m_color.set_rgb(m_multiply.rgb());
			m_multiply.set_rgb(temp);
		}

		// always prefer the multiply to be constant
		if (m_color.is_constant_or_iterated() && !m_multiply.is_constant_or_iterated())
		{
			color_source temp = m_color;
			m_color = m_multiply;
			m_multiply = temp;
		}

		// if we're just combining rgb/alpha with constant 0/1, consolidate
		if (m_multiply.alpha() == color_source::ONE && m_multiply.is_rgb_zero() && m_add.is_alpha_zero())
		{
			m_add.set_alpha(m_color.alpha());
			m_multiply = color_source::zero;
		}
		if (m_multiply.is_alpha_zero() && m_multiply.is_rgb_one() && m_add.is_rgb_zero())
		{
			m_add.set_rgb(m_color.rgb());
			m_multiply = color_source::zero;
		}

		if (!m_add.is_zero() && !m_multiply.is_zero())
		{
			// if the multiply is RGB and the add is alpha, combine
			if (m_multiply.is_alpha_zero() && m_add.is_rgb_zero())
			{
				if (m_multiply.rgb_base() == m_add.alpha_base())
				{
					m_multiply.set_alpha(m_add.alpha());
					m_add.set_alpha(color_source::ZERO);
					m_color.set_alpha(color_source::ONE);
				}
				else
				{
					m_color.set_alpha(m_add.alpha());
					m_add.set_alpha(color_source::ZERO);
					m_multiply.set_alpha(color_source::ONE);
				}
			}

			// if the multiply is alpha and the add is RGB, combine
			if (m_multiply.is_rgb_zero() && m_add.is_alpha_zero())
			{
				if (m_multiply.alpha() == m_add.rgb())
				{
					m_multiply.set_rgb(m_add.rgb());
					m_add.set_rgb(color_source::ZERO);
					m_color.set_rgb(color_source::ONE);
				}
				else
				{
					m_color.set_rgb(m_add.rgb());
					m_add.set_rgb(color_source::ZERO);
					m_multiply.set_rgb(color_source::ONE);
				}
			}
		}
	}

	// if the alpha multiply is zero, it doesn't matter what the color/subtract alpha is
	if (m_multiply.is_alpha_zero())
	{
		m_color.set_alpha(m_color.rgb());
		m_subtract.set_alpha(m_subtract.rgb());
	}
	if (m_multiply.is_rgb_zero())
	{
		m_color.set_rgb(m_color.alpha());
		m_subtract.set_rgb(m_subtract.alpha());
	}

	// if color is zero and subtract is zero, that means the multiply is irrelevant
	if (m_color.is_zero() && m_subtract.is_zero())
		m_multiply = color_source::zero;
}


//-------------------------------------------------
//  as_string - return a string version of the
//  equation
//-------------------------------------------------

std::string color_equation::as_string() const
{
	// attempt to simplify
	// blend factor of zero ignores earlier stuff
	if (m_multiply.is_zero())
		return m_add.as_string();

	// blend multiply of one is an add
	if (m_multiply.is_one())
	{
		std::string result = m_color.as_string();
		if (!m_subtract.is_zero())
		{
			result += " - ";
			result += m_subtract.as_string();
		}
		if (!m_add.is_zero())
		{
			result += " + ";
			result += m_add.as_string();
		}
		return result;
	}

	// otherwise a proper blend
	std::string result;
	if (!m_subtract.is_zero())
		result += "(";
	result += m_color.as_string();
	if (!m_subtract.is_zero())
	{
		result += " - ";
		result += m_subtract.as_string();
		result += ")";
	}
	result += " * ";
	result += m_multiply.as_string();
	if (!m_add.is_zero())
	{
		result += " + ";
		result += m_add.as_string();
	}
	return result;
}


//-------------------------------------------------
//  from_fbzcp - compute the color equation based
//  on the fbs colorpath
//-------------------------------------------------

color_equation color_equation::from_fbzcp(reg_fbz_colorpath const fbzcp)
{
	// determine other color
	color_source other_color;
	switch (fbzcp.cc_rgbselect())
	{
		case 0: other_color.set_rgb(color_source::iterated_argb.rgb()); break;
		case 1: other_color.set_rgb(color_source::texel0.rgb()); break;
		case 2: other_color.set_rgb(color_source::color1.rgb()); break;
	}
	switch (fbzcp.cc_aselect())
	{
		case 0: other_color.set_alpha(color_source::iterated_argb.alpha()); break;
		case 1: other_color.set_alpha(color_source::texel0.alpha()); break;
		case 2: other_color.set_alpha(color_source::color1.alpha()); break;
	}

	// determine local color
	color_source local_color;
	if (fbzcp.cc_localselect_override() == 0)
		local_color.set_rgb((fbzcp.cc_localselect() == 0) ? color_source::iterated_argb.rgb() : color_source::color0.rgb());
	else
		local_color.set_rgb(color_source::COLOR0_OR_ITERATED_VIA_TEXEL_ALPHA);
	switch (fbzcp.cca_localselect())
	{
		case 0: local_color.set_alpha(color_source::iterated_argb.alpha()); break;
		case 1: local_color.set_alpha(color_source::color0.alpha()); break;
		case 2: local_color.set_alpha(color_source::CLAMPZ); break;
		case 3: local_color.set_alpha(color_source::CLAMPW); break;
	}

	// select blend color
	color_equation equation;
	if (!fbzcp.cc_zero_other())
		equation.color().set_rgb(other_color.rgb());
	if (!fbzcp.cca_zero_other())
		equation.color().set_alpha(other_color.alpha());

	// determine subtraction color
	if (fbzcp.cc_sub_clocal())
		equation.subtract().set_rgb(local_color.rgb());
	if (fbzcp.cca_sub_clocal())
		equation.subtract().set_alpha(local_color.alpha());

	// determine blend factor
	switch (fbzcp.cc_mselect())
	{
		case 1: equation.multiply().set_rgb(local_color.rgb()); break;
		case 2: equation.multiply().set_rgb_from_alpha(other_color.alpha()); break;
		case 3: equation.multiply().set_rgb_from_alpha(local_color.alpha()); break;
		case 4: equation.multiply().set_rgb_from_alpha(color_source::texel0.alpha()); break;
		case 5: /*if (type >= VOODOO_2)*/ equation.multiply().set_rgb(color_source::texel0.rgb()); break;
	}
	switch (fbzcp.cca_mselect())
	{
		case 1:
		case 3: equation.multiply().set_alpha(local_color.alpha()); break;
		case 2: equation.multiply().set_alpha(other_color.alpha()); break;
		case 4: equation.multiply().set_alpha(color_source::texel0.alpha()); break;
	}
	if (!fbzcp.cc_reverse_blend()) equation.multiply().invert_rgb();
	if (!fbzcp.cca_reverse_blend()) equation.multiply().invert_alpha();

	// determine add color
	switch (fbzcp.cc_add_aclocal())
	{
		case 1: equation.add().set_rgb(local_color.rgb()); break;
		case 2: equation.add().set_rgb_from_alpha(local_color.alpha()); break;
	}
	if (fbzcp.cca_add_aclocal())
		equation.add().set_alpha(local_color.alpha());

	equation.simplify();
	return equation;
}


//-------------------------------------------------
//  from_texmode - compute the color equation based
//  on the fbs colorpath
//-------------------------------------------------

color_equation color_equation::from_texmode(reg_texture_mode const texmode, color_source texel_color, color_source input_color)
{
	color_source other_color = input_color;
	color_source local_color = texel_color;
	color_equation equation;

	if (!texmode.tc_zero_other())
		equation.color().set_rgb(other_color.rgb());
	if (!texmode.tca_zero_other())
		equation.color().set_alpha(other_color.alpha());

	if (texmode.tc_sub_clocal())
		equation.subtract().set_rgb(local_color.rgb());
	if (texmode.tca_sub_clocal())
		equation.subtract().set_alpha(local_color.alpha());

	switch (texmode.tc_mselect())
	{
		case 1: equation.multiply().set_rgb(local_color.rgb()); break;
		case 2: equation.multiply().set_rgb_from_alpha(other_color.alpha()); break;
		case 3: equation.multiply().set_rgb_from_alpha(local_color.alpha()); break;
		case 4: equation.multiply().set_rgb_from_alpha(color_source::DETAIL_FACTOR); break;
		case 5: equation.multiply().set_rgb_from_alpha(color_source::LOD_FRACTION); break;
	}
	switch (texmode.tca_mselect())
	{
		case 1:
		case 3: equation.multiply().set_alpha(local_color.alpha()); break;
		case 2: equation.multiply().set_alpha(other_color.alpha()); break;
		case 4: equation.multiply().set_alpha(color_source::DETAIL_FACTOR); break;
		case 5: equation.multiply().set_alpha(color_source::LOD_FRACTION); break;
	}
	if (!texmode.tc_reverse_blend()) equation.multiply().invert_rgb();
	if (!texmode.tca_reverse_blend()) equation.multiply().invert_alpha();

	switch (texmode.tc_add_aclocal())
	{
		case 1: equation.add().set_rgb(local_color.rgb()); break;
		case 2: equation.add().set_rgb_from_alpha(local_color.alpha()); break;
	}
	if (texmode.tca_add_aclocal())
		equation.add().set_alpha(local_color.alpha());

	equation.simplify();
	return equation;
}



//**************************************************************************
//  RASTER TEXTURE
//**************************************************************************

//-------------------------------------------------
//  recompute - recompute state based on parameters
//-------------------------------------------------

void rasterizer_texture::recompute(voodoo_regs const &regs, u8 *ram, u32 mask, rgb_t const *lookup, u32 addrmask, u8 addrshift)
{
	m_ram = ram;
	m_mask = mask;
	m_lookup = lookup;

	// extract LOD parameters
	auto const texlod = regs.texture_lod();
	m_lodmin = texlod.lod_min() << 6;
	m_lodmax = std::min<u32>(texlod.lod_max(), 32) << 6;
	m_lodbias = s8(texlod.lod_bias() << 2) << 4;

	// determine which LODs are present
	m_lodmask = 0x1ff;
	if (texlod.lod_tsplit())
		m_lodmask = texlod.lod_odd() ? 0x0aa : 0x155;

	// determine base texture width/height
	m_wmask = m_hmask = 0xff;
	if (texlod.lod_s_is_wider())
		m_hmask >>= texlod.lod_aspect();
	else
		m_wmask >>= texlod.lod_aspect();

	// determine the bpp of the texture
	auto const texmode = regs.texture_mode();
	int bppscale = texmode.format() >> 3;

	// start with the base of LOD 0
	u32 base = regs.texture_baseaddr();
	if (addrshift == 0 && BIT(base, 0) != 0)
		fatalerror("Unsupported tiled texture in Voodoo device");

	// offset of each LOD from the start of the mipmap chain: the sum of the sizes
	// of the LODs present before it (the small LODs take at least 4 texels)
	u32 lodstart[9];
	u32 offset = 0;
	for (int lod = 0; lod <= 8; lod++)
	{
		lodstart[lod] = offset;
		if (BIT(m_lodmask, lod))
		{
			u32 size = ((m_wmask >> lod) + 1) * ((m_hmask >> lod) + 1);
			if (lod >= 3 && size < 4) size = 4;
			offset += size << bppscale;
		}
	}

	// LODs 1, 2 and 3-8 have their own base register in multibase mode, but the
	// hardware still adds the LOD's offset within the chain: Glide's
	// _grTexCalcBaseAddress subtracts it when it computes the base registers.
	// This is why konami/viper.cpp games appear to set negative base addresses
	// (e.g. 0xff0000, 0xffc000, 0xfff000 ...).
	// Several Voodoo 2 games leave the upper bits of TLOD == 0xff, meaning we think
	// they want multitex mode when they really don't -- disable for now
	// Enable for Voodoo 3 or Viper breaks - VL.
	// Add check for upper nibble not equal to zero to fix funkball -- TG
	u32 lodbase[9];
	for (int lod = 0; lod <= 8; lod++)
		lodbase[lod] = base;
	if (texlod.tmultibaseaddr() && texlod.magic() == 0)
	{
		lodbase[1] = regs.texture_baseaddr_1();
		lodbase[2] = regs.texture_baseaddr_2();
		for (int lod = 3; lod <= 8; lod++)
			lodbase[lod] = regs.texture_baseaddr_3_8();
	}
	for (int lod = 0; lod <= 8; lod++)
		m_lodoffset[lod] = (((lodbase[lod] & addrmask) << addrshift) + lodstart[lod]) & mask;

	// compute the detail parameters
	auto const texdetail = regs.texture_detail();
	m_detailmax = texdetail.detail_max();
	m_detailbias = s8(texdetail.detail_bias() << 2) << 6;
	m_detailscale = texdetail.detail_scale();
}


//-------------------------------------------------
//  lookup_single_texel - look up the texel at the
//  given S,T coordinate based on the format and
//  return a decoded RGB value
//-------------------------------------------------

inline rgb_t rasterizer_texture::lookup_single_texel(u32 format, u32 texbase, s32 s, s32 t)
{
	if (format < 8)
		return m_lookup[*(u8 *)&m_ram[(texbase + t + s) & m_mask]];
	else if (format >= 10 && format <= 12)
		return m_lookup[*(u16 *)&m_ram[(texbase + 2*(t + s)) & m_mask]];
	else
	{
		u32 texel = *(u16 *)&m_ram[(texbase + 2*(t + s)) & m_mask];
		return (m_lookup[texel & 0xff] & 0xffffff) | ((texel & 0xff00) << 16);
	}
}


//-------------------------------------------------
//  fetch_texel - fetch the texel value based on
//  the S,T coordinates and LOD
//-------------------------------------------------

inline rgbaint_t ATTR_FORCE_INLINE rasterizer_texture::fetch_texel(reg_texture_mode const texmode, dither_helper const &dither, s32 x, double iters, double itert, double iterw, s32 &lod, u8 bilinear_mask, bool lod_has_w)
{
	// determine the S/T/LOD values for this texture; iterated S/T are
	// in 32.32 format and we want final S/T in 24.8 format
	s32 s, t;
	if (texmode.enable_perspective())
	{
		// iterws is also 32.32, so division would leave no fractional bits;
		// the 256 factor is there to produce 8 bits of fraction
		double recip = 256.0 / iterw;
		s = s32(iters * recip);
		t = s32(itert * recip);

		// compute the log2 of the non-reciprocal W value; negating it gives
		// the log2 of the reciprocal, so we subtract instead of add it
		if (!lod_has_w)
			lod -= fast_log2(iterw, 32);
	}
	else
	{
		// scale the .32 values down to .8 values as doubles to avoid 64-bit
		// integers
		s = s32(iters * (1.0 / (1 << 24)));
		t = s32(itert * (1.0 / (1 << 24)));
	}

	// clamp S/T if the iterated W is negative
	if (texmode.clamp_neg_w() && iterw < 0)
		s = t = 0;

	// clamp the LOD after applying bias and dither
	lod += m_lodbias;
	if (texmode.enable_lod_dither())
		lod += dither.raw_4x4(x) << 4;
	// Apply the upper clamp last so reversed register limits also stay bounded.
	lod = std::min<s32>(std::max<s32>(lod, m_lodmin), m_lodmax);

	// now the LOD is in range; if we don't own this LOD, take the next one
	s32 ilod = lod >> 8;
	ilod += (~m_lodmask >> ilod) & 1;
	// There is no level 9: retain the last available level for split textures.
	ilod = std::min<s32>(ilod, (m_lodmask & 0x100) ? 8 : 7);

	// fetch the texture base
	u32 texbase = m_lodoffset[ilod];

	// compute the maximum s and t values at this LOD
	s32 smax = m_wmask >> ilod;
	s32 tmax = m_hmask >> ilod;

	// determine whether we are point-sampled or bilinear
	rgbaint_t result;
	if ((lod == m_lodmin && !texmode.magnification_filter()) || (lod != m_lodmin && !texmode.minification_filter()))
	{
		// incorporate the fraction shift into ilod
		ilod += 8;
		s >>= ilod;
		t >>= ilod;

		// clamp/wrap S/T if necessary
		if (texmode.clamp_s())
			s = std::clamp(s, 0, smax);
		if (texmode.clamp_t())
			t = std::clamp(t, 0, tmax);
		s &= smax;
		t &= tmax;
		t *= smax + 1;

		// fetch texel data
		result.set(lookup_single_texel(texmode.format(), texbase, s, t));
	}
	else
	{
		// adjust S/T for the LOD and strip off all but the low 8 bits of the fraction
		s >>= ilod;
		t >>= ilod;

		// also subtract 1/2 texel so that (0.5,0.5) = a full (0,0) texel
		s -= 0x80;
		t -= 0x80;

		// extract the fractions
		u32 sfrac = s & bilinear_mask;
		u32 tfrac = t & bilinear_mask;

		// now toss the rest
		s >>= 8;
		t >>= 8;
		s32 s1 = s + 1;
		s32 t1 = t + 1;

		// clamp/wrap S/T if necessary
		if (texmode.clamp_s())
		{
			if (s < 0)
				s = s1 = 0;
			else if (s >= smax)
				s = s1 = smax;
		}
		s &= smax;
		s1 &= smax;

		if (texmode.clamp_t())
		{
			if (t < 0)
				t = t1 = 0;
			else if (t >= tmax)
				t = t1 = tmax;
		}
		t &= tmax;
		t1 &= tmax;
		t *= smax + 1;
		t1 *= smax + 1;

		// fetch texel data
		u32 texel0 = lookup_single_texel(texmode.format(), texbase, s, t);
		u32 texel1 = lookup_single_texel(texmode.format(), texbase, s1, t);
		u32 texel2 = lookup_single_texel(texmode.format(), texbase, s, t1);
		u32 texel3 = lookup_single_texel(texmode.format(), texbase, s1, t1);
		result.bilinear_filter_rgbaint(texel0, texel1, texel2, texel3, sfrac, tfrac);
	}
	return result;
}


//-------------------------------------------------
//  combine_texture - color combine unit for
//  texture pixels
//-------------------------------------------------

inline rgbaint_t ATTR_FORCE_INLINE rasterizer_texture::combine_texture(reg_texture_mode const texmode, rgbaint_t const &c_local, rgbaint_t const &c_other, s32 lod)
{
	// select zero/other for RGB
	rgbaint_t blend_color;
	if (texmode.tc_zero_other())
		blend_color.zero();
	else
		blend_color.set(c_other);

	// select zero/other for alpha
	if (texmode.tca_zero_other())
		blend_color.zero_alpha();
	else
		blend_color.merge_alpha16(c_other);

	// subtract local color
	if (texmode.tc_sub_clocal() || texmode.tca_sub_clocal())
	{
		rgbaint_t sub_val;

		// potentially subtract c_local
		if (!texmode.tc_sub_clocal())
			sub_val.zero();
		else
			sub_val.set(c_local);

		if (!texmode.tca_sub_clocal())
			sub_val.zero_alpha();
		else
			sub_val.merge_alpha16(c_local);

		blend_color.sub(sub_val);
	}

	// blend RGB
	rgbaint_t blend_factor;
	switch (texmode.tc_mselect())
	{
		default:    // reserved
		case 0:     // zero
			blend_factor.zero();
			break;

		case 1:     // c_local
			blend_factor.set(c_local);
			break;

		case 2:     // a_other
			blend_factor.set(c_other.select_alpha32());
			break;

		case 3:     // a_local
			blend_factor.set(c_local.select_alpha32());
			break;

		case 4:     // LOD (detail factor)
			if (m_detailbias <= lod)
				blend_factor.zero();
			else
			{
				u8 tmp;
				tmp = (((m_detailbias - lod) << m_detailscale) >> 8);
				if (tmp > m_detailmax)
					tmp = m_detailmax;
				blend_factor.set_all(tmp);
			}
			break;

		case 5:     // LOD fraction
			blend_factor.set_all(lod & 0xff);
			break;
	}

	// blend alpha
	switch (texmode.tca_mselect())
	{
		default:    // reserved
		case 0:     // zero
			blend_factor.zero_alpha();
			break;

		case 1:     // c_local
			blend_factor.merge_alpha16(c_local);
			break;

		case 2:     // a_other
			blend_factor.merge_alpha16(c_other);
			break;

		case 3:     // a_local
			blend_factor.merge_alpha16(c_local);
			break;

		case 4:     // LOD (detail factor)
			if (m_detailbias <= lod)
				blend_factor.zero_alpha();
			else
			{
				u8 tmp;
				tmp = (((m_detailbias - lod) << m_detailscale) >> 8);
				if (tmp > m_detailmax)
					tmp = m_detailmax;
				blend_factor.set_a16(tmp);
			}
			break;

		case 5:     // LOD fraction
			blend_factor.set_a16(lod & 0xff);
			break;
	}

	// reverse the RGB blend
	if (!texmode.tc_reverse_blend())
		blend_factor.xor_imm_rgba(0, 0xff, 0xff, 0xff);

	// reverse the alpha blend
	if (!texmode.tca_reverse_blend())
		blend_factor.xor_imm_rgba(0xff, 0, 0, 0);

	blend_factor.add_imm(1);

	// add clocal or alocal to RGB
	rgbaint_t add_val;
	switch (texmode.tc_add_aclocal())
	{
		case 3:     // reserved
		case 0:     // nothing
			add_val.zero();
			break;

		case 1:     // add c_local
			add_val.set(c_local);
			break;

		case 2:     // add_alocal
			add_val.set(c_local.select_alpha32());
			break;
	}

	// add clocal or alocal to alpha
	if (!texmode.tca_add_aclocal())
		add_val.zero_alpha();
	else
		add_val.merge_alpha16(c_local);

	// scale add and clamp
	blend_color.scale_add_and_clamp(blend_factor, add_val);

	// invert
	if (texmode.tc_invert_output())
		blend_color.xor_imm_rgba(0, 0xff, 0xff, 0xff);
	if (texmode.tca_invert_output())
		blend_color.xor_imm_rgba(0xff, 0, 0, 0);
	return blend_color;
}



//**************************************************************************
//  RASTERIZER NCC TEXELS
//**************************************************************************

//-------------------------------------------------
//  recompute - constructor
//-------------------------------------------------

void rasterizer_palette::compute_ncc(u32 const *regs)
{
	// generate all 256 possibilities
	u8 const *ybase = reinterpret_cast<u8 const *>(regs);
	for (int index = 0; index < 256; index++)
	{
		// start with the intensity
		s32 y = ybase[BYTE4_XOR_LE(BIT(index, 4, 4))];

		// look up the I/Q values
		s32 i = regs[4 + BIT(index, 2, 2)];
		s32 q = regs[8 + BIT(index, 0, 2)];

		// add the coloring
		s32 r = std::clamp(y + util::sext(i >> 18, 9) + util::sext(q >> 18, 9), 0, 255);
		s32 g = std::clamp(y + util::sext(i >>  9, 9) + util::sext(q >>  9, 9), 0, 255);
		s32 b = std::clamp(y + util::sext(i      , 9) + util::sext(q      , 9), 0, 255);

		// fill in the table
		m_texel[index] = rgb_t(0xff, r, g, b);
	}
}



//**************************************************************************
//  VOODOO RENDERER
//**************************************************************************

//-------------------------------------------------
//  voodoo_renderer - constructor
//-------------------------------------------------

voodoo_renderer::voodoo_renderer(running_machine &machine, u16 tmu_config, const rgb_t *rgb565, voodoo_regs &fbi_regs, voodoo_regs *tmu0_regs, voodoo_regs *tmu1_regs) :
	poly_manager(machine),
	m_bilinear_mask(0xf0),
	m_tmu_config(tmu_config),
	m_rowpixels(0),
	m_yorigin(0),
	m_fbi_reg(fbi_regs),
	m_tmu0_reg(tmu0_regs),
	m_tmu1_reg(tmu1_regs),
	m_rgb565(rgb565),
	m_fogdelta_mask(0xff),
	m_thread_stats(WORK_MAX_THREADS)
{
	// empty the hash table
	std::fill(std::begin(m_raster_hash), std::end(m_raster_hash), nullptr);

	// register our arrays
	register_poly_array(m_textures);
	register_poly_array(m_palettes);

	// add all predefined rasterizers
	for (static_rasterizer_info const *info = s_predef_raster_table; info->params.generic() != 0xffffffff; info++)
		add_rasterizer(info->params, info->mfp, false);

	// create entries for the generic rasterizers as well
	rasterizer_params dummy_params;
	for (int index = 0; index < std::size(m_generic_rasterizer); index++)
		m_generic_rasterizer[index] = add_rasterizer(dummy_params, generic_rasterizer(index), true);
}


//-------------------------------------------------
//  register_save - register for saving states
//-------------------------------------------------

void voodoo_renderer::register_save(save_proxy &save)
{
	save.save_item(NAME(m_rowpixels));
	save.save_item(NAME(m_yorigin));
	save.save_item(NAME(m_fogblend));
	save.save_item(NAME(m_fogdelta));
}


//-------------------------------------------------
//  alloc_poly - allocate a new poly_data object
//  and compute the raster parameters
//-------------------------------------------------

poly_data &voodoo_renderer::alloc_poly()
{
	// allocate poly data and compute the rasterization parameters
	poly_data &poly = object_data().next();
	poly.raster.compute(m_fbi_reg, m_tmu0_reg, m_tmu1_reg);
	return poly;
}


//-------------------------------------------------
//  enqueue_fastfill - enqueue a fastfill operation
//  using a custom renderer
//-------------------------------------------------

u32 voodoo_renderer::enqueue_fastfill(poly_data &poly)
{
	// if we're not clearing anything, take no time
	auto const fbzmode = poly.raster.fbzmode();
	if (!fbzmode.rgb_buffer_mask() && !fbzmode.aux_buffer_mask())
		return 0;

	// generate a dither pattern if clearing the RGB buffer
	if (fbzmode.rgb_buffer_mask())
	{
		for (int y = 0; y < 4; y++)
		{
			dither_helper dither(y, fbzmode);
			for (int x = 0; x < 4; x++)
				poly.dither[y * 4 + x] = dither.pixel(x, poly.color1);
		}
	}

	// create a block of 64 identical extents
	vertex_t v1(poly.clipleft, poly.cliptop);
	vertex_t v2(poly.clipright, poly.clipbottom);
	poly.puml = nullptr;
	poly.puml_serial = 0;
	return render_tile<0>(global_cliprect, render_delegate(&voodoo_renderer::rasterizer_fastfill, this), v1, v2);
}


//-------------------------------------------------
//  enqueue_triangle - enqueue a triangle
//-------------------------------------------------

u32 voodoo_renderer::enqueue_triangle(poly_data &poly, vertex_t const *vert)
{
	// compute the hash of the raster parameters
	u32 fullhash = poly.raster.hash();
	u32 hash = fullhash % RASTER_HASH_SIZE;

	// find the appropriate hash entry
	rasterizer_info *prev = nullptr;
	rasterizer_info *info;
	for (info = m_raster_hash[hash]; info != nullptr; prev = info, info = info->next)
		if (info->fullhash == fullhash && info->params == poly.raster)
		{
			// got it, move us to the head of the list
			if (prev != nullptr)
			{
				prev->next = info->next;
				info->next = m_raster_hash[hash];
				m_raster_hash[hash] = info;
			}
			break;
		}

	// determine the index of the generic rasterizer
	if (info == nullptr)
	{
		// add a new one if we're logging usage
		if (LOG_RASTERIZERS)
			info = add_rasterizer(poly.raster, generic_rasterizer(poly.raster.generic()), true);
		else if (m_puml)
		{
			// with PUML, each generic state gets an entry of its own, so its
			// block is looked up once rather than for every triangle
			info = add_rasterizer(poly.raster, generic_rasterizer(poly.raster.generic()), true);
			info->next = m_raster_hash[hash];
			m_raster_hash[hash] = info;
			puml_log_new_state(*info);
		}
		else
			info = m_generic_rasterizer[poly.raster.generic()];
	}

	// set the info and render the triangle; generic states go through PUML
	// when there's a block for them, the specialised C++ rasterizers keep theirs
	info->polys++;
	poly.info = info;
	poly.puml = nullptr;
	if (info->is_generic && m_puml)
	{
		puml_drain_log();
		if (!info->puml_looked_up)
		{
			info->puml = puml_block(poly.raster);
			info->puml_looked_up = true;
		}
		poly.puml = info->puml;
	}
	poly.puml_serial = poly.puml ? ++m_puml_serial : 0;
	return render_triangle<0>(global_cliprect, poly.puml ? m_puml_callback : poly.info->callback, vert[0], vert[1], vert[2]);
}


//-------------------------------------------------
//  stipple_test - test against the stipple
//  pattern; the enable flag is not checked here,
//  so must be checked by the caller
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::stipple_test(thread_stats_block &threadstats, reg_fbz_mode const fbzmode, s32 x, s32 scry, u32 &stipple)
{
	// rotate mode
	if (fbzmode.stipple_pattern() == 0)
	{
		stipple = std::rotr(stipple, 1);
		if (s32(stipple) >= 0)
		{
			threadstats.stipple_count++;
			return false;
		}
	}

	// pattern mode
	else
	{
		int stipple_index = ((scry & 3) << 3) | (~x & 7);
		if (BIT(stipple, stipple_index) == 0)
		{
			threadstats.stipple_count++;
			return false;
		}
	}
	return true;
}


//-------------------------------------------------
//  compute_depthval - compute the value for depth
//  according to the configured flags
//-------------------------------------------------

inline s32 ATTR_FORCE_INLINE voodoo_renderer::compute_depthval(poly_data const &poly, reg_fbz_mode const fbzmode, reg_fbz_colorpath const fbzcp, s32 wfloat, s32 iterz)
{
	s32 result;
	if (fbzmode.wbuffer_select())
	{
		if (!fbzmode.depth_float_select())
			result = wfloat;
		else if ((iterz & 0xf0000000) != 0)
			result = 0x0000;
		else if ((iterz & 0x0ffff000) == 0)
			result = 0xffff;
		else
		{
			int const exp = std::countl_zero(u32(iterz)) - 4;
			return ((exp << 12) | ((iterz >> (15 - exp)) ^ 0x1fff)) + 1;
		}
	}
	else
		result = clamped_z(iterz, fbzcp);

	if (fbzmode.enable_depth_bias())
		result = std::clamp(result + s16(poly.zacolor), 0, 0xffff);

	return result;
}


//-------------------------------------------------
//  depth_test - perform depth testing; the enable
//  flag is not checked here, so must be checked by
//  the caller
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::depth_test(thread_stats_block &threadstats, reg_fbz_mode const fbzmode, s32 depthdest, s32 depthsource)
{
	// test against the depth buffer
	switch (fbzmode.depth_function())
	{
		case 0:     // depthOP = never
			threadstats.zfunc_fail++;
			return false;

		case 1:     // depthOP = less than
			if (depthsource >= depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 2:     // depthOP = equal
			if (depthsource != depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 3:     // depthOP = less than or equal
			if (depthsource > depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 4:     // depthOP = greater than
			if (depthsource <= depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 5:     // depthOP = not equal
			if (depthsource == depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 6:     // depthOP = greater than or equal
			if (depthsource < depthdest)
			{
				threadstats.zfunc_fail++;
				return false;
			}
			break;

		case 7:     // depthOP = always
			break;
	}
	return true;
}


//-------------------------------------------------
//  combine_color - core color combining logic
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::combine_color(rgbaint_t &color, thread_stats_block &threadstats, poly_data const &poly, reg_fbz_colorpath const fbzcp, reg_fbz_mode const fbzmode, rgbaint_t texel, s32 iterz, s64 iterw, rgb_t chromakey)
{
	// compute c_other
	rgbaint_t c_other;
	switch (fbzcp.cc_rgbselect())
	{
		case 0:     // iterated RGB
			c_other.set(color);
			break;

		case 1:     // texture RGB
			c_other.set(texel);
			break;

		case 2:     // color1 RGB
			c_other.set(poly.color1);
			break;

		default:    // reserved - voodoo3 LFB RGB
			c_other.zero();
			break;
	}

	// handle chroma key
	if (fbzmode.enable_chromakey())
		if (!chroma_key_test(threadstats, c_other, chromakey, poly.chromarange))
			return false;

	// compute a_other
	switch (fbzcp.cc_aselect())
	{
		case 0:     // iterated alpha
			c_other.merge_alpha16(color);
			break;

		case 1:     // texture alpha
			c_other.merge_alpha16(texel);
			break;

		case 2:     // color1 alpha
			c_other.set_a16(poly.color1.a());
			break;

		default:    // reserved - voodoo3  LFB Alpha
			c_other.zero_alpha();
			break;
	}

	// handle alpha mask
	if (fbzmode.enable_alpha_mask())
		if (!alpha_mask_test(threadstats, c_other.get_a()))
			return false;

	// compute c_local
	rgbaint_t c_local;
	if (fbzcp.cc_localselect_override() == 0)
	{
		if (fbzcp.cc_localselect() == 0)    // iterated RGB
			c_local.set(color);
		else                                // color0 RGB
			c_local.set(poly.color0);
	}
	else
	{
		if (!(texel.get_a() & 0x80))        // iterated RGB
			c_local.set(color);
		else                                // color0 RGB
			c_local.set(poly.color0);
	}

	// compute a_local
	switch (fbzcp.cca_localselect())
	{
		default:
		case 0:     // iterated alpha
			c_local.merge_alpha16(color);
			break;

		case 1:     // color0 alpha
			c_local.set_a16(poly.color0.a());
			break;

		case 2:     // clamped iterated Z[27:20]
			c_local.set_a16(u8(clamped_z(iterz, fbzcp) >> 8));
			break;

		case 3:     // clamped iterated W[39:32] (Voodoo 2 only)
			c_local.set_a16(u8(clamped_w(iterw, fbzcp)));
			break;
	}

	// select zero or c_other
	rgbaint_t blend_color;
	if (fbzcp.cc_zero_other())
		blend_color.zero();
	else
		blend_color.set(c_other);

	// select zero or a_other
	if (fbzcp.cca_zero_other())
		blend_color.zero_alpha();
	else
		blend_color.merge_alpha16(c_other);

	// subtract a/c_local
	if (fbzcp.cc_sub_clocal() || fbzcp.cca_sub_clocal())
	{
		rgbaint_t sub_val;

		if (!fbzcp.cc_sub_clocal())
			sub_val.zero();
		else
			sub_val.set(c_local);

		if (!fbzcp.cca_sub_clocal())
			sub_val.zero_alpha();
		else
			sub_val.merge_alpha16(c_local);

		blend_color.sub(sub_val);
	}

	// blend RGB
	rgbaint_t blend_factor;
	switch (fbzcp.cc_mselect())
	{
		default:    // reserved
		case 0:     // 0
			blend_factor.zero();
			break;

		case 1:     // c_local
			blend_factor.set(c_local);
			break;

		case 2:     // a_other
			blend_factor.set(c_other.select_alpha32());
			break;

		case 3:     // a_local
			blend_factor.set(c_local.select_alpha32());
			break;

		case 4:     // texture alpha
			blend_factor.set(texel.select_alpha32());
			break;

		case 5:     // texture RGB (Voodoo 2 only)
			blend_factor.set(texel);
			break;
	}

	// blend alpha
	switch (fbzcp.cca_mselect())
	{
		default:    // reserved
		case 0:     // 0
			blend_factor.zero_alpha();
			break;

		case 1:     // a_local
		case 3:     // a_local
			blend_factor.merge_alpha16(c_local);
			break;

		case 2:     // a_other
			blend_factor.merge_alpha16(c_other);
			break;

		case 4:     // texture alpha
			blend_factor.merge_alpha16(texel);
			break;
	}

	// reverse the RGB blend
	if (!fbzcp.cc_reverse_blend())
		blend_factor.xor_imm_rgba(0, 0xff, 0xff, 0xff);

	// reverse the alpha blend
	if (!fbzcp.cca_reverse_blend())
		blend_factor.xor_imm_rgba(0xff, 0, 0, 0);

	// add clocal or alocal to RGB
	rgbaint_t add_val;
	switch (fbzcp.cc_add_aclocal())
	{
		case 3:     // reserved
		case 0:     // nothing
			add_val.zero();
			break;

		case 1:     // add c_local
			add_val.set(c_local);
			break;

		case 2:     // add_alocal
			add_val.set(c_local.select_alpha32());
			break;
	}

	// add clocal or alocal to alpha
	if (!fbzcp.cca_add_aclocal())
		add_val.zero_alpha();
	else
		add_val.merge_alpha16(c_local);

	// add and clamp
	blend_factor.add_imm(1);
	blend_color.scale_add_and_clamp(blend_factor, add_val);

	// invert
	if (fbzcp.cca_invert_output())
		blend_color.xor_imm_rgba(0xff, 0, 0, 0);
	if (fbzcp.cc_invert_output())
		blend_color.xor_imm_rgba(0, 0xff, 0xff, 0xff);

	color.set(blend_color);
	return true;
}


//-------------------------------------------------
//  alpha_mask_test - perform alpha mask testing;
//  the enable flag is not checked here, so must
//  be checked by the caller
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::alpha_mask_test(thread_stats_block &threadstats, u32 alpha)
{
	if ((alpha & 1) == 0)
	{
		threadstats.afunc_fail++;
		return false;
	}
	return true;
}


//-------------------------------------------------
//  alpha_test - perform alpha testing; the enable
//  flag is not checked here, so must be checked
//  by the caller
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::alpha_test(thread_stats_block &threadstats, reg_alpha_mode const alphamode, u32 alpha, u32 alpharef)
{
	switch (alphamode.alphafunction())
	{
		case 0:     // alphaOP = never
			threadstats.afunc_fail++;
			return false;

		case 1:     // alphaOP = less than
			if (alpha >= alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 2:     // alphaOP = equal
			if (alpha != alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 3:     // alphaOP = less than or equal
			if (alpha > alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 4:     // alphaOP = greater than
			if (alpha <= alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 5:     // alphaOP = not equal
			if (alpha == alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 6:     // alphaOP = greater than or equal
			if (alpha < alpharef)
			{
				threadstats.afunc_fail++;
				return false;
			}
			break;

		case 7:     // alphaOP = always
			break;
	}
	return true;
}


//-------------------------------------------------
//  chroma_key_test - perform chroma key testing;
//  the enable flag is not checked here, so must
//  be checked by the caller
//-------------------------------------------------

inline bool ATTR_FORCE_INLINE voodoo_renderer::chroma_key_test(thread_stats_block &threadstats, rgbaint_t const &colorin, rgb_t chromakey, reg_chroma_range const chromarange)
{
	rgb_t color = colorin.to_rgba();

	// non-range version
	if (!chromarange.enable())
	{
		if (((color ^ chromakey) & 0xffffff) == 0)
		{
			threadstats.chroma_fail++;
			return false;
		}
	}

	// tricky range version
	else
	{
		s32 low, high, test;
		int results;

		// check blue
		low = chromakey.b();
		high = chromarange.blue();
		test = color.b();
		results = (test >= low && test <= high);
		results ^= chromarange.blue_exclusive();
		results <<= 1;

		// check green
		low = chromakey.g();
		high = chromarange.green();
		test = color.g();
		results |= (test >= low && test <= high);
		results ^= chromarange.green_exclusive();
		results <<= 1;

		// check red
		low = chromakey.r();
		high = chromarange.red();
		test = color.r();
		results |= (test >= low && test <= high);
		results ^= chromarange.red_exclusive();

		// final result
		if (chromarange.union_mode())
		{
			if (results != 0)
			{
				threadstats.chroma_fail++;
				return false;
			}
		}
		else
		{
			if (results == 7)
			{
				threadstats.chroma_fail++;
				return false;
			}
		}
	}
	return true;
}


//-------------------------------------------------
//  apply_fogging - perform fogging; the enable
//  flag is not checked here, so must be checked by
//  the caller
//-------------------------------------------------

inline void ATTR_FORCE_INLINE voodoo_renderer::apply_fogging(rgbaint_t &color, rgb_t fogcolor, u32 depthbias, reg_fbz_mode const fbzmode, reg_fog_mode const fogmode, reg_fbz_colorpath const fbzcp, s32 x, dither_helper const &dither, s32 wfloat, s32 iterz, s64 iterw, rgbaint_t const &iterargb)
{
	// constant fog bypasses everything else
	rgbaint_t fog_color_local(fogcolor);
	if (fogmode.fog_constant())
	{
		// if fog_mult is 0, we add this to the original color
		if (fogmode.fog_mult() == 0)
		{
			fog_color_local.add(color);
			fog_color_local.clamp_to_uint8();
		}
	}

	// non-constant fog comes from several sources
	else
	{
		s32 fogblend = 0;

		// if fog_add is zero, we start with the fog color
		if (fogmode.fog_add())
			fog_color_local.zero();

		// if fog_mult is zero, we subtract the incoming color
		// Need to check this, manual states 9 bits
		if (!fogmode.fog_mult())
			fog_color_local.sub(color);

		// fog blending mode
		switch (fogmode.fog_zalpha())
		{
			case 0:     // fog table
			{
				s32 fog_depth = wfloat;

				// add the bias for fog selection
				if (fbzmode.enable_depth_bias())
					fog_depth = std::clamp(fog_depth + s16(depthbias), 0, 0xffff);

				// perform the multiply against lower 8 bits of wfloat
				s32 delta = m_fogdelta[fog_depth >> 10];
				s32 deltaval = (delta & m_fogdelta_mask) * ((fog_depth >> 2) & 0xff);

				// fog zones allow for negating this value
				if (fogmode.fog_zones() && (delta & 2))
					deltaval = -deltaval;
				deltaval >>= 6;

				// apply dither
				if (fogmode.fog_dither())
					deltaval += dither.raw_4x4(x);
				deltaval >>= 4;

				// add to the blending factor
				fogblend = m_fogblend[fog_depth >> 10] + deltaval;
				break;
			}

			case 1:     // iterated A
				fogblend = iterargb.get_a();
				break;

			case 2:     // iterated Z
				fogblend = clamped_z(iterz, fbzcp) >> 8;
				break;

			case 3:     // iterated W - Voodoo 2 only
				fogblend = clamped_w(iterw, fbzcp);
				break;
		}

		// perform the blend
		fogblend++;

		// if fog_mult is 0, we add this to the original color
		fog_color_local.scale_imm_and_clamp(s16(fogblend));
		if (fogmode.fog_mult() == 0)
		{
			fog_color_local.add(color);
			fog_color_local.clamp_to_uint8();
		}
	}

	fog_color_local.merge_alpha16(color);
	color.set(fog_color_local);
}


//-------------------------------------------------
//  alpha_blend - perform alpha blending; the
//  enable flag is not checked here, so must be
//  checked by the caller
//-------------------------------------------------

inline void ATTR_FORCE_INLINE voodoo_renderer::alpha_blend(rgbaint_t &color, reg_fbz_mode const fbzmode, reg_alpha_mode const alphamode, s32 x, dither_helper const &dither, int dpix, u16 *depth, rgbaint_t const &prefog)
{
	// extract destination pixel
	rgbaint_t dst_color(m_rgb565[dpix]);
	int da = 0xff;
	if (fbzmode.enable_alpha_planes())
		dst_color.set_a16(da = depth[x]);

	// apply dither subtraction
	if (fbzmode.alpha_dither_subtract())
	{
		int dith = dither.subtract(x);
		dst_color.add_imm_rgba(0, dith, dith >> 1, dith);
	}

	// compute source portion
	int sa = color.get_a();
	int ta;
	rgbaint_t src_scale;
	switch (alphamode.srcrgbblend())
	{
		default:    // reserved
		case 0:     // AZERO
			src_scale.zero();
			break;

		case 1:     // ASRC_ALPHA
			ta = sa + 1;
			src_scale.set_all(ta);
			break;

		case 2:     // A_COLOR
			src_scale = dst_color;
			src_scale.add_imm(1);
			break;

		case 3:     // ADST_ALPHA
			ta = da + 1;
			src_scale.set_all(ta);
			break;

		case 4:     // AONE
			src_scale.set_all(256);
			break;

		case 5:     // AOMSRC_ALPHA
			ta = 0x100 - sa;
			src_scale.set_all(ta);
			break;

		case 6:     // AOM_COLOR
			src_scale.set_all(0x100);
			src_scale.sub(dst_color);
			break;

		case 7:     // AOMDST_ALPHA
			ta = 0x100 - da;
			src_scale.set_all(ta);
			break;

		case 15:    // ASATURATE
			ta = 0x100 - da;
			if (sa < ta)
				ta = sa;
			ta++;
			src_scale.set_all(ta);
			break;
	}

	// set src_scale alpha
	int src_alpha_scale = (alphamode.srcalphablend() == 4) ? 256 : 0;
	src_scale.set_a16(src_alpha_scale);

	// add in dest portion
	rgbaint_t dst_scale;
	switch (alphamode.dstrgbblend())
	{
		default:    // reserved
		case 0:     // AZERO
			dst_scale.zero();
			break;

		case 1:     // ASRC_ALPHA
			ta = sa + 1;
			dst_scale.set_all(ta);
			break;

		case 2:     // A_COLOR
			dst_scale.set(color);
			dst_scale.add_imm(1);
			break;

		case 3:     // ADST_ALPHA
			ta = da + 1;
			dst_scale.set_all(ta);
			break;

		case 4:     // AONE
			dst_scale.set_all(256);
			break;

		case 5:     // AOMSRC_ALPHA
			ta = 0x100 - sa;
			dst_scale.set_all(ta);
			break;

		case 6:     // AOM_COLOR
			dst_scale.set_all(0x100);
			dst_scale.sub(color);
			break;

		case 7:     // AOMDST_ALPHA
			ta = 0x100 - da;
			dst_scale.set_all(ta);
			break;

		case 15:    // A_COLORBEFOREFOG
			dst_scale.set(prefog);
			dst_scale.add_imm(1);
			break;
	}

	// set dst_scale alpha
	int dest_alpha_scale = (alphamode.dstalphablend() == 4) ? 256 : 0;
	dst_scale.set_a16(dest_alpha_scale);

	// main blend
	color.scale2_add_and_clamp(src_scale, dst_color, dst_scale);
}


//-------------------------------------------------
//  write_pixel - write the pixel to the
//  destination buffer, and the depth to the depth
//  buffer
//-------------------------------------------------

inline void ATTR_FORCE_INLINE voodoo_renderer::write_pixel(thread_stats_block &threadstats, reg_fbz_mode const fbzmode, dither_helper const &dither, u16 *destbase, u16 *depthbase, s32 x, rgbaint_t const &color, s32 depthval)
{
	// write to framebuffer
	if (fbzmode.rgb_buffer_mask())
		destbase[x] = dither.pixel(x, color);

	// write to aux buffer
	if (fbzmode.aux_buffer_mask())
	{
		if (fbzmode.enable_alpha_planes() == 0)
			depthbase[x] = depthval;
		else
			depthbase[x] = color.get_a();
	}

	// track pixel writes to the frame buffer regardless of mask
	threadstats.pixels_out++;
}


//-------------------------------------------------
//  pixel_pipeline - run a pixel through the
//  pipeline
//-------------------------------------------------

void voodoo_renderer::pixel_pipeline(thread_stats_block &threadstats, u16 *dest, u16 *depth, s32 x, s32 scry, rgb_t src_color, u16 sz)
{
	threadstats.pixels_in++;

	// apply clipping
	auto const fbzmode = m_fbi_reg.fbz_mode();
	if (fbzmode.enable_clipping())
	{
		if (x < m_fbi_reg.clip_left() || x >= m_fbi_reg.clip_right() || scry < m_fbi_reg.clip_top() || scry >= m_fbi_reg.clip_bottom())
		{
			threadstats.clip_fail++;
			return;
		}
	}

	// handle stippling
	if (fbzmode.enable_stipple())
	{
		u32 stipple = m_fbi_reg.stipple();
		if (!stipple_test(threadstats, fbzmode, x, scry, stipple))
			return;
	}

	// Depth testing value for lfb pipeline writes is directly from write data, no biasing is used
	s32 depthval = u32(sz);

	// Perform depth testing
	if (fbzmode.enable_depthbuf() && !depth_test(threadstats, fbzmode, depth[x], (fbzmode.depth_source_compare() == 0) ? depthval : u16(m_fbi_reg.za_color())))
		return;

	// use the RGBA we stashed above
	rgbaint_t color(src_color);

	// handle chroma key
	if (fbzmode.enable_chromakey() && !chroma_key_test(threadstats, color, m_fbi_reg.chroma_key().argb(), m_fbi_reg.chroma_range()))
		return;

	// handle alpha mask
	if (fbzmode.enable_alpha_mask() && !alpha_mask_test(threadstats, color.get_a()))
		return;

	// handle alpha test
	auto const alphamode = m_fbi_reg.alpha_mode();
	if (alphamode.alphatest() && !alpha_test(threadstats, alphamode, color.get_a(), alphamode.alpharef()))
		return;

	// perform fogging
	auto const fogmode = m_fbi_reg.fog_mode();
	dither_helper dither(scry, fbzmode, fogmode);
	rgbaint_t prefog(color);
	if (fogmode.enable_fog())
	{
		s32 iterz = sz << 12;
		s64 iterw = m_fbi_reg.lfb_mode().write_w_select() ? u32(m_fbi_reg.za_color() << 16) : u32(sz << 16);
		apply_fogging(color, m_fbi_reg.fog_color().argb(), m_fbi_reg.za_color(), fbzmode, fogmode, m_fbi_reg.fbz_colorpath(), x, dither, depthval, iterz, iterw, rgbaint_t(0));
	}

	// wait for any outstanding work to finish
	wait("pixel_pipeline");

	// perform alpha blending
	if (alphamode.alphablend())
		alpha_blend(color, fbzmode, alphamode, x, dither, dest[x], depth, prefog);

	// pixel pipeline part 2 handles final output
	write_pixel(threadstats, fbzmode, dither, dest, depth, x, color, depthval);
}


//-------------------------------------------------
//  rasterizer - core scanline rasterizer
//-------------------------------------------------

template<u32 GenericFlags, u32 FbzCp, u32 FbzMode, u32 AlphaMode, u32 FogMode, u32 TexMode0, u32 TexMode1>
void voodoo_renderer::rasterizer(s32 y, const voodoo_renderer::extent_t &extent, const poly_data &poly, int threadid)
{
	thread_stats_block &threadstats = m_thread_stats[threadid];
	reg_texture_mode const texmode0(TexMode0, (GenericFlags & rasterizer_params::GENERIC_TEX0) ? poly.raster.texmode0() : 0);
	reg_texture_mode const texmode1(TexMode1, (GenericFlags & rasterizer_params::GENERIC_TEX1) ? poly.raster.texmode1() : 0);
	reg_fbz_colorpath const fbzcp(FbzCp, poly.raster.fbzcp());
	reg_alpha_mode const alphamode(AlphaMode, poly.raster.alphamode());
	reg_fbz_mode const fbzmode(FbzMode, poly.raster.fbzmode());
	reg_fog_mode const fogmode(FogMode, poly.raster.fogmode());
	double iters0, itert0, iterw0, iters1, itert1, iterw1;
	double deltas0, deltat0, deltaw0, deltas1, deltat1, deltaw1;
	u32 stipple = poly.stipple;

	// determine the screen Y
	s32 scry = y;
	if (fbzmode.y_origin())
		scry = m_yorigin - y;

	// pre-increment the pixels_in unconditionally
	s32 startx = extent.startx;
	s32 stopx = extent.stopx;
	threadstats.pixels_in += stopx - startx;

	// apply clipping
	if (fbzmode.enable_clipping())
	{
		// Y clipping buys us the whole scanline
		if (scry < poly.cliptop || scry >= poly.clipbottom)
		{
			threadstats.clip_fail += stopx - startx;
			return;
		}

		// X clipping
		s32 tempclip = poly.clipright;

		// check for start outsize of clipping boundary
		if (startx >= tempclip)
		{
			threadstats.clip_fail += stopx - startx;
			return;
		}

		// clip the right side
		if (stopx > tempclip)
		{
			threadstats.clip_fail += stopx - tempclip;
			stopx = tempclip;
		}

		// clip the left side
		tempclip = poly.clipleft;
		if (startx < tempclip)
		{
			threadstats.clip_fail += tempclip - startx;
			startx = tempclip;
		}
	}

	// get pointers to the target buffer and depth buffer
	u16 *dest = poly.destbase + scry * m_rowpixels;
	u16 *depth = poly.depthbase + scry * m_rowpixels;

	// compute the starting parameters
	s32 dx = startx - (poly.ax >> 4);
	s32 dy = y - (poly.ay >> 4);
	s32 iterr = (poly.startr + dy * poly.drdy + dx * poly.drdx) << 8;
	s32 iterg = (poly.startg + dy * poly.dgdy + dx * poly.dgdx) << 8;
	s32 iterb = (poly.startb + dy * poly.dbdy + dx * poly.dbdx) << 8;
	s32 itera = (poly.starta + dy * poly.dady + dx * poly.dadx) << 8;

	rgbaint_t iterargb, iterargb_delta;
	iterargb.set(itera, iterr, iterg, iterb);
	iterargb_delta.set(poly.dadx, poly.drdx, poly.dgdx, poly.dbdx);
	iterargb_delta.shl_imm(8);
	s32 iterz = poly.startz + dy * poly.dzdy + dx * poly.dzdx;
	s64 iterw = (poly.startw + dy * poly.dwdy + dx * poly.dwdx) << 16;
	s64 iterw_delta = poly.dwdx << 16;
	s32 lodbase0 = 0;
	if (GenericFlags & rasterizer_params::GENERIC_TEX0)
	{
		deltas0 = double(poly.ds0dx);
		deltat0 = double(poly.dt0dx);
		deltaw0 = double(poly.dw0dx);
		iters0 = double(poly.starts0 + dy * poly.ds0dy + dx * poly.ds0dx);
		itert0 = double(poly.startt0 + dy * poly.dt0dy + dx * poly.dt0dx);
		iterw0 = double(poly.startw0 + dy * poly.dw0dy + dx * poly.dw0dx);
		lodbase0 = compute_lodbase(poly.ds0dx, poly.ds0dy, poly.dt0dx, poly.dt0dy);
	}
	s32 lodbase1 = 0;
	if (GenericFlags & rasterizer_params::GENERIC_TEX1)
	{
		deltas1 = double(poly.ds1dx);
		deltat1 = double(poly.dt1dx);
		deltaw1 = double(poly.dw1dx);
		iters1 = double(poly.starts1 + dy * poly.ds1dy + dx * poly.ds1dx);
		itert1 = double(poly.startt1 + dy * poly.dt1dy + dx * poly.dt1dx);
		iterw1 = double(poly.startw1 + dy * poly.dw1dy + dx * poly.dw1dx);
		lodbase1 = compute_lodbase(poly.ds1dx, poly.ds1dy, poly.dt1dx, poly.dt1dy);
	}
	poly.info->scanlines++;

	// loop in X
	dither_helper dither(scry, fbzmode, fogmode);
	for (s32 x = startx; x < stopx; x++)
	{
		do
		{
			// handle stippling
			if (fbzmode.enable_stipple() && !stipple_test(threadstats, fbzmode, x, scry, stipple))
				break;

			// compute "floating point" W value (used for depth and fog)
			s32 wfloat = compute_wfloat(iterw);

			// compute depth value (W or Z) for this pixel
			s32 depthval = compute_depthval(poly, fbzmode, fbzcp, wfloat, iterz);

			// depth testing
			if (fbzmode.enable_depthbuf() && !depth_test(threadstats, fbzmode, depth[x], (fbzmode.depth_source_compare() == 0) ? depthval : u16(poly.zacolor)))
				break;

			// run the texture pipeline on TMU1 to produce a value in texel
			rgbaint_t texel(0);
			if (GenericFlags & rasterizer_params::GENERIC_TEX1)
			{
				s32 lod1 = lodbase1;
				bool const exact1 = EXACT_PERSPECTIVE_LOD && texmode1.enable_perspective() && iterw1 > 0.0;
				if (exact1)
					lod1 = compute_perspective_lod(iters1, itert1, iterw1, poly.ds1dx, poly.ds1dy, poly.dt1dx, poly.dt1dy, poly.dw1dx, poly.dw1dy);
				rgbaint_t texel_t1 = poly.tex1->fetch_texel(texmode1, dither, x, iters1, itert1, iterw1, lod1, m_bilinear_mask, exact1);
				if (GenericFlags & rasterizer_params::GENERIC_TEX1_IDENTITY)
					texel = texel_t1;
				else
					texel = poly.tex1->combine_texture(texmode1, texel_t1, texel, lod1);
			}

			// run the texture pipeline on TMU0 to produce a final result in texel
			if (GenericFlags & rasterizer_params::GENERIC_TEX0)
			{
				// the seq_8_downld flag is repurposed in the rasterizer to indicate
				// we should send the configuration byte
				if (!texmode0.seq_8_downld())
				{
					s32 lod0 = lodbase0;
					bool const exact0 = EXACT_PERSPECTIVE_LOD && texmode0.enable_perspective() && iterw0 > 0.0;
					if (exact0)
						lod0 = compute_perspective_lod(iters0, itert0, iterw0, poly.ds0dx, poly.ds0dy, poly.dt0dx, poly.dt0dy, poly.dw0dx, poly.dw0dy);
					rgbaint_t texel_t0 = poly.tex0->fetch_texel(texmode0, dither, x, iters0, itert0, iterw0, lod0, m_bilinear_mask, exact0);
					if (GenericFlags & rasterizer_params::GENERIC_TEX0_IDENTITY)
						texel = texel_t0;
					else
						texel = poly.tex0->combine_texture(texmode0, texel_t0, texel, lod0);
				}
				else
					texel.set(m_tmu_config);
			}

			// colorpath pipeline selects source colors and does blending
			rgbaint_t color = clamped_argb(iterargb, fbzcp);
			if (!combine_color(color, threadstats, poly, fbzcp, fbzmode, texel, iterz, iterw, poly.chromakey))
				break;

			// handle alpha test
			if (alphamode.alphatest() && !alpha_test(threadstats, alphamode, color.get_a(), poly.alpharef))
				break;

			// perform fogging
			rgbaint_t prefog(color);
			if (fogmode.enable_fog())
				apply_fogging(color, poly.fogcolor, poly.zacolor, fbzmode, fogmode, fbzcp, x, dither, wfloat, iterz, iterw, iterargb);

			// perform alpha blending
			if (alphamode.alphablend())
				alpha_blend(color, fbzmode, alphamode, x, dither, dest[x], depth, prefog);

			// store the pixel and depth value
			write_pixel(threadstats, fbzmode, dither, dest, depth, x, color, depthval);
		} while (0);

		// update the iterated parameters
		iterargb += iterargb_delta;
		iterz += poly.dzdx;
		iterw += iterw_delta;
		if (GenericFlags & rasterizer_params::GENERIC_TEX0)
		{
			iters0 += deltas0;
			itert0 += deltat0;
			iterw0 += deltaw0;
		}
		if (GenericFlags & rasterizer_params::GENERIC_TEX1)
		{
			iters1 += deltas1;
			itert1 += deltat1;
			iterw1 += deltaw1;
		}
	}
}


//-------------------------------------------------
//  rasterizer_fastfill - custom scanline
//  rasterizer for fastfill operations
//-------------------------------------------------

void voodoo_renderer::rasterizer_fastfill(s32 y, const voodoo_renderer::extent_t &extent, const poly_data &poly, int threadid)
{
	thread_stats_block &threadstats = m_thread_stats[threadid];
	auto const fbzmode = poly.raster.fbzmode();
	s32 startx = extent.startx;
	s32 stopx = extent.stopx;
	int x;

	// determine the screen Y
	s32 scry = y;
	if (fbzmode.y_origin())
		scry = m_yorigin - y;

	// fill this RGB row
	if (fbzmode.rgb_buffer_mask())
	{
		const u16 *ditherow = &poly.dither[(y & 3) * 4];
		u64 expanded = *(u64 *)ditherow;
		u16 *dest = poly.destbase + scry * m_rowpixels;

		for (x = startx; x < stopx && (x & 3) != 0; x++)
			dest[x] = ditherow[x & 3];
		for ( ; x < (stopx & ~3); x += 4)
			*(u64 *)&dest[x] = expanded;
		for ( ; x < stopx; x++)
			dest[x] = ditherow[x & 3];
		threadstats.pixels_out += stopx - startx;
	}

	// fill this dest buffer row
	if (fbzmode.aux_buffer_mask() && poly.depthbase != nullptr)
	{
		u16 depth = poly.zacolor;
		u64 expanded = (u64(depth) << 48) | (u64(depth) << 32) | (u64(depth) << 16) | u64(depth);
		u16 *dest = poly.depthbase + scry * m_rowpixels;

		for (x = startx; x < stopx && (x & 3) != 0; x++)
			dest[x] = depth;
		for ( ; x < (stopx & ~3); x += 4)
			*(u64 *)&dest[x] = expanded;
		for ( ; x < stopx; x++)
			dest[x] = depth;
	}
}


//-------------------------------------------------
//  generic_rasterizer - return a pointer to a
//  generic rasterizer based on a texture enable
//  mask
//-------------------------------------------------

voodoo_renderer::rasterizer_mfp voodoo_renderer::generic_rasterizer(u8 texmask)
{
	switch (texmask & 15)
	{
	default:
	case 0:
		return &voodoo_renderer::rasterizer<0, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::NONE>;
	case 1:
		return &voodoo_renderer::rasterizer<1, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::NONE>;
	case 2:
		return &voodoo_renderer::rasterizer<2, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::DECODE_LIVE>;
	case 3:
		return &voodoo_renderer::rasterizer<3, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE>;
	case 4:
		return &voodoo_renderer::rasterizer<4, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::NONE>;
	case 5:
		return &voodoo_renderer::rasterizer<5, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::NONE>;
	case 6:
		return &voodoo_renderer::rasterizer<6, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::DECODE_LIVE>;
	case 7:
		return &voodoo_renderer::rasterizer<7, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE>;
	case 8:
		return &voodoo_renderer::rasterizer<8, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::NONE>;
	case 9:
		return &voodoo_renderer::rasterizer<9, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::NONE>;
	case 10:
		return &voodoo_renderer::rasterizer<10, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::DECODE_LIVE>;
	case 11:
		return &voodoo_renderer::rasterizer<11, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE>;
	case 12:
		return &voodoo_renderer::rasterizer<12, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::NONE>;
	case 13:
		return &voodoo_renderer::rasterizer<13, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::NONE>;
	case 14:
		return &voodoo_renderer::rasterizer<14, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::NONE, reg_texture_mode::DECODE_LIVE>;
	case 15:
		return &voodoo_renderer::rasterizer<15, reg_fbz_colorpath::DECODE_LIVE, reg_fbz_mode::DECODE_LIVE, reg_alpha_mode::DECODE_LIVE, reg_fog_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE, reg_texture_mode::DECODE_LIVE>;
	}
}


//-------------------------------------------------
//  add_rasterizer - add a rasterizer to our
//  hash table
//-------------------------------------------------

rasterizer_info *voodoo_renderer::add_rasterizer(rasterizer_params const &params, rasterizer_mfp rasterizer, bool is_generic)
{
	rasterizer_info &info = m_rasterizer_list.emplace_back();

	// fill in the data
	info.next = nullptr;
	info.callback = voodoo_renderer::render_delegate(rasterizer, this);
	info.display = 0;
	info.is_generic = is_generic;
	info.scanlines = 0;
	info.polys = 0;
	info.fullhash = params.hash();
	info.params = params;
	info.puml = nullptr;
	info.puml_looked_up = false;

	// hook us into the hash table
	u32 hash = info.fullhash % RASTER_HASH_SIZE;
	if (!is_generic || LOG_RASTERIZERS)
	{
		info.next = m_raster_hash[hash];
		m_raster_hash[hash] = &info;
	}

	if (LOG_RASTERIZERS && params.fbzcp().raw() != 0)
	{
		osd_printf_info("Adding rasterizer : gen=%02X cp=%08X am=%08X fog=%08X fbz=%08X tm0=%08X tm1=%08X (hash=%d)\n",
				params.generic(), params.fbzcp().raw(), params.alphamode().raw(), params.fogmode().raw(), params.fbzmode().raw(),
				params.texmode0().raw(), params.texmode1().raw(), hash);

		// explicitly recompute the equations since static rasterizers don't have them
		rasterizer_params computed(params);
		computed.compute_equations();
		osd_printf_info("   Color: %s\n", computed.colorpath_equation().as_string().c_str());
		if (computed.generic() & rasterizer_params::GENERIC_TEX0)
		{
			if (computed.generic() & rasterizer_params::GENERIC_TEX0_IDENTITY)
				osd_printf_info("    Tex0: Identity\n");
			else
				osd_printf_info("    Tex0: %s\n", computed.tex0_equation().as_string().c_str());
		}
		if (computed.generic() & rasterizer_params::GENERIC_TEX1)
		{
			if (computed.generic() & rasterizer_params::GENERIC_TEX1_IDENTITY)
				osd_printf_info("    Tex1: Identity\n");
			else
				osd_printf_info("    Tex1: %s\n", computed.tex1_equation().as_string().c_str());
		}
	}
	return &info;
}


//-------------------------------------------------
//  dump_rasterizer_stats - dump statistics on
//  the current rasterizer usage patterns
//-------------------------------------------------

void voodoo_renderer::dump_rasterizer_stats()
{
	if (!LOG_RASTERIZERS)
		return;

	static u8 display_index;
	rasterizer_info *cur, *best;
	int hash;

	osd_printf_info("----\n");
	display_index++;

	// loop until we've displayed everything
	while (1)
	{
		best = nullptr;

		// find the highest entry
		for (hash = 0; hash < RASTER_HASH_SIZE; hash++)
			for (cur = m_raster_hash[hash]; cur != nullptr; cur = cur->next)
				if (cur->display != display_index && (best == nullptr || cur->scanlines > best->scanlines))
					best = cur;

		// if we're done, we're done
		if (best == nullptr || best->scanlines == 0)
			break;

		// print it
		osd_printf_info("%s RASTERIZER( 0x%02X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X ) // %8d %10d\n",
			best->is_generic ? "   " : "// ",
			best->params.generic(),
			best->params.fbzcp().raw(),
			best->params.alphamode().raw(),
			best->params.fogmode().raw(),
			best->params.fbzmode().raw(),
			best->params.texmode0().raw(),
			best->params.texmode1().raw(),
			best->polys,
			best->scanlines);

		// reset
		best->display = display_index;
	}
}


//**************************************************************************
//  GAME-SPECIFIC RASTERIZERS
//**************************************************************************

#define RASTERIZER(generic, fbzcp, alpha, fog, fbz, tex0, tex1) \
	{ &voodoo_renderer::rasterizer<generic, fbzcp, fbz, alpha, fog, tex0, tex1>, rasterizer_params(generic, fbzcp, alpha, fog, fbz, tex0, tex1) },

static_rasterizer_info s_predef_raster_table[] =
{
	// wg3dh
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x000000DF, 0xFFFFFFFF ) //  3286099   20381549
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x0000009F, 0xFFFFFFFF ) //  2489030   17200373
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x0000001F, 0xFFFFFFFF ) //  3014599   13488668
//  RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //   698012   11525474
//  RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x00000ADF, 0xFFFFFFFF ) //   119292    6768046
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x0000081F, 0xFFFFFFFF ) //   218912    6316948
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x0000089F, 0xFFFFFFFF ) //   176840    6033269
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x0000005F, 0xFFFFFFFF ) //   272493    1528924
	RASTERIZER( 0x05, 0x00480035, 0x00045119, 0x00000000, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //    11590    1026235

	// mace
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  6375980   96752762
	RASTERIZER( 0x05, 0x00602401, 0x00045119, 0x00000000, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //   877666   12853963
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //   537316   12467938
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //   674113   11249705
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0xFFFFFFFF ) //   371317    9571618
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000008F, 0xFFFFFFFF ) //   682233    9124733
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x000000CF, 0xFFFFFFFF ) //   498471    8420845
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //    90032    5376303
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0379, 0x0000080F, 0xFFFFFFFF ) //   107465    5176593
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x00000ADF, 0xFFFFFFFF ) //    13184    5007304

	// sfrush
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000001F ) //  1355672   19357520
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000001F, 0xFFFFFFFF ) //  1297788   14089416
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000081F ) //   607380   12402671
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x00000000, 0x0000001F ) //   665621   10647858
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000001, 0x000B0779, 0x000000DF, 0xFFFFFFFF ) //   714734   10358977
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x0000001F, 0xFFFFFFFF ) //   708263    9010666
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x00000000, 0x0000081F ) //   187026    4932870
	RASTERIZER( 0x0A, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0xFFFFFFFF, 0x000000DF ) //    45383    4310253
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000081F, 0xFFFFFFFF ) //   308972    3302296
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0379, 0x0000001F, 0xFFFFFFFF ) //   285502    2946170
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x082708DF, 0x0000001F ) //   443667    2634580
//  RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //   112446    2477427
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x0000081F, 0xFFFFFFFF ) //   195197    2339499
	RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x082708DF, 0x0000001F ) //   365543    2303916

	// sfrushrk
//  RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x00000000, 0x0000001F ) //  1419527   23908786
//  RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x0000001F, 0xFFFFFFFF ) //   963906   14481970
	RASTERIZER( 0x0A, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0xFFFFFFFF, 0x0000001F ) //   174421   10184608
//  RASTERIZER( 0x0B, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x00000000, 0x0000081F ) //   384547    7885615
//  RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000001, 0x000B0779, 0x000000DF, 0xFFFFFFFF ) //   244858    4208409
	RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //   206798    3960712
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000001, 0x000B0779, 0x000008DF, 0xFFFFFFFF ) //   153642    3621111
//  RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000001F, 0xFFFFFFFF ) //   108089    3590760
//  RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0x0000081F, 0xFFFFFFFF ) //   219585    2909829
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000001, 0x000B0379, 0x0000001F, 0xFFFFFFFF ) //   187042    2805524
	RASTERIZER( 0x0A, 0x00600C09, 0x00045119, 0x00000001, 0x000B0779, 0xFFFFFFFF, 0x000000DF ) //    25554    2515514

	// calspeed
	RASTERIZER( 0x05, 0x01022819, 0x00000009, 0x00000001, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //  4701502   50735847
	RASTERIZER( 0x05, 0x01022819, 0x00000009, 0x00000001, 0x000B073B, 0x0000000F, 0xFFFFFFFF ) //  1634191   24047354
	RASTERIZER( 0x05, 0x00002815, 0x00045119, 0x00000001, 0x000B0739, 0x0000080F, 0xFFFFFFFF ) //   742857   14056518
	RASTERIZER( 0x05, 0x00002815, 0x00045119, 0x00000001, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //  1299926   12893822
	RASTERIZER( 0x05, 0x00002815, 0x00045119, 0x00000001, 0x000B07F9, 0x0000080F, 0xFFFFFFFF ) //   543774   11318818
	RASTERIZER( 0x05, 0x00002815, 0x00045119, 0x00000001, 0x000B07F9, 0x0000000F, 0xFFFFFFFF ) //    40320    5118555
	RASTERIZER( 0x05, 0x01022C19, 0x00000009, 0x00000001, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //   227824    3146670
	RASTERIZER( 0x05, 0x01022C19, 0x00000009, 0x00000001, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    35644    2681027
	RASTERIZER( 0x00, 0x0102001A, 0x00045119, 0x00000001, 0x000A0321, 0xFFFFFFFF, 0xFFFFFFFF ) //    24976    2363490
	RASTERIZER( 0x05, 0x00602819, 0x00045119, 0x00000001, 0x000B07F9, 0x0000080F, 0xFFFFFFFF ) //    28316    2004570

	// vaportrx
	RASTERIZER( 0x05, 0x00482405, 0x00000000, 0x00000000, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //  1446198   21480806
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0739, 0x000000CF, 0xFFFFFFFF ) //  1707856    9876920
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B07F9, 0x000000C9, 0xFFFFFFFF ) //   739894    9863144
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0339, 0x00000ACF, 0xFFFFFFFF ) //   460944    9848421
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B07F9, 0x00000ACF, 0xFFFFFFFF ) //   219658    4982710
	RASTERIZER( 0x05, 0x00482405, 0x00000009, 0x00000000, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //   268313    4748332
	RASTERIZER( 0x05, 0x00482435, 0x00000000, 0x00000000, 0x000B0739, 0x0000000F, 0xFFFFFFFF ) //   283627    3457853
	RASTERIZER( 0x05, 0x00482435, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //    34206    2494986
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x00000000, 0x000B0339, 0x0000000F, 0xFFFFFFFF ) //   153391    2048929

	// blitz
	RASTERIZER( 0x05, 0x00002C35, 0x00515119, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //  5465143   29568854
	RASTERIZER( 0x05, 0x00002C35, 0x00515110, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //   671263   19501211
	RASTERIZER( 0x05, 0x00000035, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   239790   17412073
	RASTERIZER( 0x05, 0x01422439, 0x00000000, 0x00000000, 0x000B073B, 0x000000C9, 0xFFFFFFFF ) //  1174048   13394869
	RASTERIZER( 0x05, 0x00002C35, 0x00515119, 0x00000000, 0x000B0799, 0x00000A0F, 0xFFFFFFFF ) //   781255    6391702
	RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //    47802    3412779
	RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //    79490    3088491
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    15232    2566323
	RASTERIZER( 0x05, 0x00002C35, 0x00515119, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //   177716    2320638
	RASTERIZER( 0x05, 0x00006136, 0x00515119, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    18686    1741744

	// blitz99
	RASTERIZER( 0x05, 0x00000035, 0x00000009, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //  5757356   35675229
//  RASTERIZER( 0x05, 0x00000035, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   270977   16139833
//  RASTERIZER( 0x05, 0x00002C35, 0x64515119, 0x00000000, 0x000B0799, 0x00000A0F, 0xFFFFFFFF ) //   869068    7819874
//  RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //    57874    5309214
//  RASTERIZER( 0x05, 0x01422439, 0x00000000, 0x00000000, 0x000B073B, 0x000000C9, 0xFFFFFFFF ) //   380688    4597915
//  RASTERIZER( 0x05, 0x00006136, 0x40515119, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    18141    2099641
//  RASTERIZER( 0x05, 0x00002C35, 0x40515119, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //    92655    1928223
//  RASTERIZER( 0x05, 0x00002C35, 0x40515119, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //   131380    1908198
//  RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //    86764    1760469
	RASTERIZER( 0x05, 0x00000035, 0x00000009, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //   189197    1504639

	// blitz2k
//  RASTERIZER( 0x05, 0x00000035, 0x00000009, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //  5486749   33668808
//  RASTERIZER( 0x05, 0x00000035, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   275360   15899691
//  RASTERIZER( 0x05, 0x00002C35, 0x00515119, 0x00000000, 0x000B0799, 0x00000A0F, 0xFFFFFFFF ) //   801050    7476260
//  RASTERIZER( 0x05, 0x01422439, 0x00000000, 0x00000000, 0x000B073B, 0x000000C9, 0xFFFFFFFF ) //   461364    5981963
//  RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //    93786    5079967
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000000, 0x000B073B, 0x00000ACF, 0xFFFFFFFF ) //    16252    2943314
	RASTERIZER( 0x05, 0x00002C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   200589    2563939
//  RASTERIZER( 0x05, 0x00006136, 0x00515119, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    18221    2335412
//  RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //    90486    2212467

	// carnevil
	RASTERIZER( 0x05, 0x00002425, 0x00045119, 0x00000000, 0x00030679, 0x00000A0F, 0xFFFFFFFF ) //   420627    4298755
	RASTERIZER( 0x05, 0x00002435, 0x00045119, 0x00000000, 0x000302F9, 0x0000080F, 0xFFFFFFFF ) //   112660    2916676
	RASTERIZER( 0x05, 0x00002435, 0x00045119, 0x00000000, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //    36468     735846
	RASTERIZER( 0x05, 0x00000035, 0x08045119, 0x00000000, 0x000306F9, 0x00000AC9, 0xFFFFFFFF ) //     6996     212717
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x00000000, 0x00030679, 0x00000A0F, 0xFFFFFFFF ) //      754     190433

	// hyprdriv
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000001, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //   146568   18142019
	RASTERIZER( 0x05, 0x01422C19, 0x00000000, 0x00000001, 0x000B073B, 0x00000A0F, 0xFFFFFFFF ) //   771521   12744098
	RASTERIZER( 0x05, 0x00582435, 0x00515110, 0x00000001, 0x000B0739, 0x00000AC9, 0xFFFFFFFF ) //   997666   12173827
	RASTERIZER( 0x00, 0x0142612A, 0x00000000, 0x00000001, 0x000B0739, 0xFFFFFFFF, 0xFFFFFFFF ) //  2064812   11818083
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000001, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    67518    8476957
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000001, 0x000B073B, 0x00000A0F, 0xFFFFFFFF ) //  3404038    8059738
	RASTERIZER( 0x00, 0x0142611A, 0x00045110, 0x00000001, 0x000B0739, 0xFFFFFFFF, 0xFFFFFFFF ) //   797160    3625519
	RASTERIZER( 0x05, 0x01422429, 0x00000000, 0x00000001, 0x000B073B, 0x00000A1F, 0xFFFFFFFF ) //   154937    3337816
	RASTERIZER( 0x05, 0x00582C35, 0x00515110, 0x00000001, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //    19770    2887063
	RASTERIZER( 0x05, 0x01420039, 0x00000000, 0x00000001, 0x000B073B, 0x0000000F, 0xFFFFFFFF ) //   392772    2654749
	RASTERIZER( 0x05, 0x01422429, 0x00000000, 0x00000001, 0x000B073B, 0x0000001F, 0xFFFFFFFF ) //   101694    2333476
	RASTERIZER( 0x05, 0x00580035, 0x00000000, 0x00000001, 0x000B073B, 0x00000A1F, 0xFFFFFFFF ) //   152748    2258208
	RASTERIZER( 0x05, 0x00580035, 0x00000000, 0x00000001, 0x000B073B, 0x0000001F, 0xFFFFFFFF ) //   164822    2100196

	// gauntleg
	RASTERIZER( 0x0B, 0x00600039, 0x00045119, 0x00000000, 0x000B0779, 0x0C22400F, 0x00000ACF ) //  1846512   77235960
	RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  1733863   14067084
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x0000004F, 0xFFFFFFFF ) //  1517970   13213493
//  RASTERIZER( 0x05, 0x00600C09, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  2449825   12337057
	RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000000F ) //   193539   10327282
	RASTERIZER( 0x0B, 0x00600039, 0x00045119, 0x00000000, 0x000B0779, 0x0C22480F, 0x00000ACF ) //   173388    5900312
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000004F ) //   272048    5557244
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x00000A4F ) //    38452    4404158
	RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000080F ) //    93156    4365283
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x00000A4F, 0xFFFFFFFF ) //    51416    3857019
	RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //   220103    2783489

	// gauntdl
	RASTERIZER( 0x0B, 0x0060743A, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22400F, 0x00000ACF ) //  4613022  100488623
	RASTERIZER( 0x0B, 0x0060743A, 0x00045110, 0x000000C1, 0x000B0779, 0x0C22400F, 0x00000ACF ) //  2989550   50643553
	RASTERIZER( 0x0B, 0x0060743A, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22480F, 0x00000ACF ) //   741940   22885885
	RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  2843876   16209403
	RASTERIZER( 0x0B, 0x0060743A, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22488F, 0x00000ACF ) //   349018   11700233
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x000000C1, 0x000B0779, 0x000000CF, 0xFFFFFFFF ) //   798144    7819799
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x000000C1, 0x000B0779, 0x00000009, 0x000008CF ) //   217622    7362228
	RASTERIZER( 0x0B, 0x00602439, 0x00044110, 0x00000000, 0x000B0379, 0x00000009, 0x0000000F ) //   111605    6859677
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x000000C1, 0x000B0779, 0x00000009, 0x00000ACF ) //    42994    6006533
	RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //  1174759    5414174
	RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x00000009, 0x0000000F ) //  1358847    5366960
	RASTERIZER( 0x05, 0x00602C19, 0x00045110, 0x000000C1, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  1317912    5103516

	// warfa
	RASTERIZER( 0x0B, 0x00602439, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22400F, 0x00000ACF ) //  5549270   83260187
//  RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  2450037   34142048
	RASTERIZER( 0x0B, 0x00602419, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22400F, 0x00000A0F ) //  1406309   22020895
	RASTERIZER( 0x05, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  3121611   13535796
	RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x00000000, 0x0000000F ) //  3821464   12671381
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x104008CF, 0x000008CF ) //  1045140   10170316
	RASTERIZER( 0x0B, 0x00602439, 0x00044119, 0x000000C1, 0x000B0779, 0x0582480F, 0x0000080F ) //    43674    7349020
//  RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x00000000, 0x000B0779, 0x00000000, 0x0000000F ) //   864570    6795448
	RASTERIZER( 0x0B, 0x00602C19, 0x00045119, 0x000000C1, 0x000B0779, 0x00000000, 0x0000080F ) //   531132    6584618
	RASTERIZER( 0x0B, 0x00602439, 0x00045119, 0x000000C1, 0x000B0779, 0x0C22480F, 0x00000ACF ) //   169887    6529727
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x000000C1, 0x000B0779, 0x10400ACF, 0x000008CF ) //   420204    5602132
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x000000C1, 0x000B0779, 0x104000CF, 0x000008CF ) //   306432    4918886

	//
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  5627690   79723246
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x00000A0F, 0xFFFFFFFF ) //   250480   17957361
	RASTERIZER( 0x0B, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x0000000F, 0x0000000F ) //  4264955   17065131
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0xFFFFFFFF ) //   789463   11602094
	RASTERIZER( 0x0B, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0x000008CF ) //   452695   11374291
	RASTERIZER( 0x0B, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0x0000080F ) //  2219901   10964372
	RASTERIZER( 0x0B, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0x0000000F ) //  2985476   10576909
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0xFFFFFFFF ) //   430488    6729680
	RASTERIZER( 0x0B, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x000008CF, 0x000008CF ) //   317486    5192722
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //   551185    3395443
	RASTERIZER( 0x0B, 0x00602409, 0x00045119, 0x00000000, 0x000B0779, 0x0000088F, 0x0000080F ) //   276296    3024329

	// nbashowt
	RASTERIZER( 0x05, 0x00002C35, 0x00045119, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) // 12589303   89992094
	RASTERIZER( 0x05, 0x00002435, 0x00045119, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   528689   41431369
	RASTERIZER( 0x05, 0x00002C35, 0x00045119, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //  4346462   21676464
	RASTERIZER( 0x05, 0x00002C35, 0x00044110, 0x00000000, 0x000A0321, 0x00000A0F, 0xFFFFFFFF ) //  1311258   15990693
	RASTERIZER( 0x05, 0x00582435, 0x00045110, 0x00000000, 0x000B0739, 0x00000AC9, 0xFFFFFFFF ) //   498752    8603534
//  RASTERIZER( 0x05, 0x00000035, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   262625    8248367
	RASTERIZER( 0x05, 0x00582C35, 0x00045110, 0x00000000, 0x000B0739, 0x00000ACF, 0xFFFFFFFF ) //   146310    7881711
	RASTERIZER( 0x05, 0x01424039, 0x00045110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   353983    6698613
	RASTERIZER( 0x05, 0x01422439, 0x00044119, 0x00000000, 0x000A0321, 0x00000A0F, 0xFFFFFFFF ) //   105456    5867982

	// sf2049
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x0000000F, 0xFFFFFFFF ) //  4535144   87108835
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x000000C1, 0x000B0379, 0x000008CF, 0xFFFFFFFF ) //  3460768   36622999
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x000000C1, 0x000B0379, 0x000000CF, 0xFFFFFFFF ) //  1167220   12527933
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x000008CF, 0xFFFFFFFF ) //   294802   12127575
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x0000088F, 0xFFFFFFFF ) //   192929   11588013
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x0000080F, 0xFFFFFFFF ) //   322059   10421128
	RASTERIZER( 0x03, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x0A452A0F, 0x0E47200F ) //  1449341    8868943
	RASTERIZER( 0x05, 0x00482435, 0x00045117, 0x000000C1, 0x000B0339, 0x0000000F, 0xFFFFFFFF ) //   874920    7250149
	RASTERIZER( 0x05, 0x00482435, 0x00045119, 0x000000C1, 0x000B0339, 0x0000000F, 0xFFFFFFFF ) //   874920    6973439
	RASTERIZER( 0x05, 0x00602401, 0x00045119, 0x000000C1, 0x00030279, 0x00000A0F, 0xFFFFFFFF ) //   453774    6485154
	RASTERIZER( 0x05, 0x00602409, 0x00045119, 0x000000C1, 0x000B0779, 0x00000A0F, 0xFFFFFFFF ) //   220733    5697617
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x000000C1, 0x000B0379, 0x0000000F, 0xFFFFFFFF ) //   348786    4416017

	// cartfury
	RASTERIZER( 0x05, 0x00000035, 0x00045119, 0x000000C1, 0x00030F39, 0x00000A0F, 0xFFFFFFFF ) //  3719502   47429534
	RASTERIZER( 0x05, 0x00420039, 0x00000000, 0x000000C1, 0x00030F39, 0x0000000F, 0xFFFFFFFF ) //  4821876   25433268
	RASTERIZER( 0x05, 0x0142A409, 0x00000000, 0x000000C1, 0x00030F3B, 0x00000ACF, 0xFFFFFFFF ) //  1704143   16287730
	RASTERIZER( 0x05, 0x00580035, 0x00045119, 0x000000C1, 0x00030B39, 0x00000A0F, 0xFFFFFFFF ) //   576134   13181152
	RASTERIZER( 0x05, 0x0142A409, 0x00000000, 0x00000000, 0x00030B39, 0x00000A0F, 0xFFFFFFFF ) //  2447036   13056499
	RASTERIZER( 0x05, 0x00420039, 0x00000000, 0x00000000, 0x00030F39, 0x00000A0F, 0xFFFFFFFF ) //  1597651   11909086
	RASTERIZER( 0x05, 0x00422439, 0x00000000, 0x000000C1, 0x00030F3B, 0x00000A0F, 0xFFFFFFFF ) //  1100912   11879195
	RASTERIZER( 0x05, 0x00420039, 0x00000000, 0x00000000, 0x00030F3B, 0x00000A0F, 0xFFFFFFFF ) //  1714391   11199323
	RASTERIZER( 0x05, 0x00582435, 0x00045110, 0x00000000, 0x00030BF9, 0x000000C9, 0xFFFFFFFF ) //   975518   11030280

	// gradius4
	RASTERIZER( 0x05, 0x00000005, 0x00005119, 0x00000000, 0x00030BFB, 0x00000AC7, 0xFFFFFFFF ) //  1261361   78858051
	RASTERIZER( 0x05, 0x0000303A, 0x00004119, 0x00000000, 0x00030BFB, 0x000000C7, 0xFFFFFFFF ) //   398143   72518712
	RASTERIZER( 0x05, 0x00000005, 0x00005119, 0x00000000, 0x00030F7B, 0x00000A87, 0xFFFFFFFF ) //  1716273   15992169
	RASTERIZER( 0x05, 0x00000005, 0x00005119, 0x00000000, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   812651   15723260
	RASTERIZER( 0x05, 0x00582435, 0x00005119, 0x00000000, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   595637   13777035
	RASTERIZER( 0x05, 0x00000015, 0x00005119, 0x00000000, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   675880   12288373
	RASTERIZER( 0x00, 0x02422E12, 0x00005119, 0x00000000, 0x00030F7B, 0xFFFFFFFF, 0xFFFFFFFF ) //   404825   10544497
	RASTERIZER( 0x05, 0x00000005, 0x00005119, 0x00000000, 0x00030FFB, 0x00000AC7, 0xFFFFFFFF ) //   444690    6872107
	RASTERIZER( 0x00, 0x02420002, 0x00000009, 0x00000000, 0x00030F7B, 0xFFFFFFFF, 0xFFFFFFFF ) //  5455064    5726069
	RASTERIZER( 0x05, 0x00580021, 0x00005119, 0x00000000, 0x00030FFB, 0x00000AC7, 0xFFFFFFFF ) //   242000    5057019

	// nbapbp
	RASTERIZER( 0x05, 0x00426E19, 0x00000000, 0x00000001, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //  2926955   28637513
	RASTERIZER( 0x05, 0x00424219, 0x00000000, 0x00000001, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   607076   17008880
	RASTERIZER( 0x05, 0x00422809, 0x00004610, 0x00000001, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   562460   12415476
	RASTERIZER( 0x05, 0x02004219, 0x00000000, 0x00000001, 0x00030F7B, 0x00000AC1, 0xFFFFFFFF ) //    79809    7045963
	RASTERIZER( 0x05, 0x02004219, 0x00000000, 0x00000001, 0x00030B7B, 0x00000AC7, 0xFFFFFFFF ) //    94254    6047743
	RASTERIZER( 0x05, 0x00006E19, 0x00000000, 0x00000001, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   352375    4465810
	RASTERIZER( 0x05, 0x00422A19, 0x00004610, 0x00000001, 0x00030BFB, 0x00000AC7, 0xFFFFFFFF ) //    58835    3500582
	RASTERIZER( 0x05, 0x00004219, 0x00000000, 0x00000001, 0x00030F7B, 0x00000AC7, 0xFFFFFFFF ) //   176291    2268659
	RASTERIZER( 0x05, 0x00424219, 0x00000000, 0x00000001, 0x00030B7B, 0x00000AC7, 0xFFFFFFFF ) //    13304    2250402

	// virtpool
	RASTERIZER( 0x05, 0x00002421, 0x00000000, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   494481   13370166
	RASTERIZER( 0x05, 0x00002421, 0x00000000, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    45923    3905828
	RASTERIZER( 0x05, 0x00002425, 0x00445110, 0x00000000, 0x000B07F9, 0x00000A0F, 0xFFFFFFFF ) //    57946    3043998
	RASTERIZER( 0x05, 0x00482405, 0x00045110, 0x00000000, 0x000B0739, 0x00000A0F, 0xFFFFFFFF ) //   235221     962382
	RASTERIZER( 0x05, 0x00002421, 0x00000000, 0x00000000, 0x000B0739, 0x00000A09, 0xFFFFFFFF ) //    12297     930523

	// gtfore01
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x000000C1, 0x00010F79, 0x00000ACD, 0xFFFFFFFF ) //   807566   29151846
	RASTERIZER( 0x0B, 0x00002425, 0x00045119, 0x000000C1, 0x00010F79, 0x0C224A0D, 0x00000A0D ) //  2116043   18259224
	RASTERIZER( 0x0B, 0x00002429, 0x00000000, 0x000000C1, 0x00010FF9, 0x00000A09, 0x00000A0F ) //    43784    3594532
	RASTERIZER( 0x0B, 0x00002425, 0x00045110, 0x000000C1, 0x00010FF9, 0x00000ACD, 0x00000ACD ) //    14899    1391390

	// gtfore02
	RASTERIZER( 0x0B, 0x00002425, 0x00045119, 0x000000C1, 0x00010F79, 0x0C224A0D, 0x00000ACD ) //   776841   12879143

	// gtfore06
	RASTERIZER( 0x05, 0x00482405, 0x00045119, 0x000000C1, 0x00010FF9, 0x00000ACD, 0xFFFFFFFF ) //    51144    2582597

	// thrild2
	RASTERIZER( 0x05, 0x11022401, 0x00000000, 0x00000000, 0x0002172B, 0x00000A07, 0xFFFFFFFF ) //    43623    3739836
	RASTERIZER( 0x05, 0x11022401, 0x00045110, 0x00000000, 0x0002132B, 0x00000006, 0xFFFFFFFF ) //   137454    3092083
	RASTERIZER( 0x0B, 0x10482405, 0x00000009, 0x00000000, 0x0002173B, 0x00000007, 0x00000007 ) //   106440    2033850
	RASTERIZER( 0x05, 0x10482405, 0x00000009, 0x00000041, 0x0002173B, 0x00000007, 0xFFFFFFFF ) //   228278    1996644
	RASTERIZER( 0x05, 0x10484104, 0x00041219, 0x00000000, 0x0002133B, 0x00000007, 0xFFFFFFFF ) //    25228    1613916
	RASTERIZER( 0x05, 0x10482405, 0x00000009, 0x00000000, 0x0002173B, 0x00000007, 0xFFFFFFFF ) //   123461    1559194
	RASTERIZER( 0x05, 0x11022401, 0x00000000, 0x00000000, 0x0002176B, 0x00000A07, 0xFFFFFFFF ) //    15736    1527114
	RASTERIZER( 0x0B, 0x10482405, 0x00045110, 0x00000000, 0x0002132B, 0x000000C0, 0x000000C0 ) //    78532    1212047
	RASTERIZER( 0x05, 0x10482405, 0x00045119, 0x00000041, 0x0002173B, 0x00000A07, 0xFFFFFFFF ) //   186677    1144757
	RASTERIZER( 0x05, 0x10482405, 0x00000009, 0x00000041, 0x0002173B, 0x00000A07, 0xFFFFFFFF ) //    91440     821512
	RASTERIZER( 0x0B, 0x10484104, 0x00044110, 0x00000000, 0x0002132B, 0x00000007, 0x00000007 ) //     2216     775639
	RASTERIZER( 0x05, 0x10482405, 0x00045110, 0x00000000, 0x0002132B, 0x00000A06, 0xFFFFFFFF ) //    11290     773450
	RASTERIZER( 0x05, 0x11022401, 0x00000009, 0x00000041, 0x0002173B, 0x00000A07, 0xFFFFFFFF ) //    78451     721321
	RASTERIZER( 0x05, 0x10482405, 0x00045119, 0x00000041, 0x0002177B, 0x00000A07, 0xFFFFFFFF ) //    97071     662807
	RASTERIZER( 0x0B, 0x10482405, 0x00000009, 0x00000041, 0x0002173B, 0x00000007, 0x00000007 ) //    51124     567994
	RASTERIZER( 0x0B, 0x10482405, 0x00045119, 0x00000041, 0x0002173B, 0x00000A07, 0x00000A07 ) //    40823     424190
	RASTERIZER( 0x05, 0x11022401, 0x00045110, 0x00000000, 0x00021369, 0x00000AC7, 0xFFFFFFFF ) //     2160     403271
	RASTERIZER( 0x05, 0x10484104, 0x00041219, 0x00000000, 0x0002137B, 0x00000007, 0xFFFFFFFF ) //     6000     388697
	RASTERIZER( 0x05, 0x10484104, 0x00045119, 0x00000041, 0x0002133B, 0x00000007, 0xFFFFFFFF ) //     8500     293600
	RASTERIZER( 0x05, 0x11022401, 0x00045110, 0x00000000, 0x0002136B, 0x00000006, 0xFFFFFFFF ) //     9282     256411
	RASTERIZER( 0x05, 0x11022401, 0x00000009, 0x00000000, 0x0000172B, 0x00000A07, 0xFFFFFFFF ) //     6864     154727
	// thrild2, Europe demo (later in attract mode; counts from 400 seconds)
	RASTERIZER( 0x05, 0x11022401, 0x00000009, 0x00000000, 0x0002172B, 0x00000A07, 0xFFFFFFFF ) //     9975     848093
	RASTERIZER( 0x0B, 0x11022401, 0x00046410, 0x00000000, 0x0002133B, 0x00000AC7, 0x00000AC7 ) //     2351     259407
	// thrild2, races only (not drawn in attract mode)
	RASTERIZER( 0x0B, 0x11022401, 0x00046410, 0x00000000, 0x0002137B, 0x00000AC7, 0x00000AC7 )
	RASTERIZER( 0x05, 0x11022401, 0x00000009, 0x00000000, 0x0002176B, 0x00000A07, 0xFFFFFFFF )
	RASTERIZER( 0x0B, 0x10484104, 0x00044110, 0x00000000, 0x0002136B, 0x00000007, 0x00000007 )
	RASTERIZER( 0x05, 0x10482405, 0x00045110, 0x00000000, 0x0002136B, 0x00000A06, 0xFFFFFFFF )

	// gticlub2, gticlub2ea
	RASTERIZER( 0x05, 0x10482405, 0x00045119, 0x00000041, 0x0002173B, 0x00000AC7, 0xFFFFFFFF ) //   327396    2888432
	RASTERIZER( 0x00, 0x11024100, 0x00045119, 0x00000000, 0x0002132B, 0xFFFFFFFF, 0xFFFFFFFF ) //    99000    2261306
	RASTERIZER( 0x05, 0x11022401, 0x0000000F, 0x00000000, 0x0002176B, 0x00000A87, 0xFFFFFFFF ) //    15134    2119223
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000AC7, 0x00000AC7 ) //   136017    1743133
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000A87, 0x00000A87 ) //    40753    1560607
	RASTERIZER( 0x05, 0x10482405, 0x0004411F, 0x00000041, 0x00021359, 0x00000A07, 0xFFFFFFFF ) //   300470    1332777
	RASTERIZER( 0x05, 0x10484104, 0x0004511F, 0x00000000, 0x0002136B, 0x00000006, 0xFFFFFFFF ) //    38826    1207631
	RASTERIZER( 0x0B, 0x10482405, 0x00045119, 0x00000000, 0x0002132B, 0x000000C0, 0x000000C0 ) //    79100    1147303
	RASTERIZER( 0x0B, 0x10482405, 0x0004511F, 0x00000041, 0x0002137B, 0x00000AC7, 0x00000AC7 ) //    69621    1046847
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x000000C7, 0x000000C7 ) //    43722     997641
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000087, 0xFFFFFFFF ) //    73937     941386
	RASTERIZER( 0x05, 0x10482405, 0x00045119, 0x00000000, 0x0002173B, 0x00000AC7, 0xFFFFFFFF ) //    28710     757819
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x000000C7, 0xFFFFFFFF ) //    53087     694671
	RASTERIZER( 0x0B, 0x10482405, 0x0004511F, 0x00000000, 0x0002136B, 0x000000C0, 0x000000C0 ) //    42600     656556
	RASTERIZER( 0x05, 0x10482405, 0x0004511F, 0x00000041, 0x0002137B, 0x00000AC7, 0xFFFFFFFF ) //    40175     633138
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000AC7, 0xFFFFFFFF ) //   140908     601976
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000087, 0x00000087 ) //    34664     570298
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000007, 0x00000007 ) //    25354     551426
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000A87, 0xFFFFFFFF ) //    29986     521680
	RASTERIZER( 0x05, 0x10482405, 0x0004411F, 0x00000000, 0x0002137B, 0x00000A07, 0xFFFFFFFF ) //     2016     475589
	RASTERIZER( 0x0B, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000047, 0x00000047 ) //    29937     465507
	RASTERIZER( 0x0B, 0x10482405, 0x00045119, 0x00000041, 0x0002173B, 0x00000AC7, 0x00000AC7 ) //    36691     456257
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000047, 0xFFFFFFFF ) //    34409     420871
	RASTERIZER( 0x05, 0x10482405, 0x0004411F, 0x00000000, 0x0002175B, 0x00000A07, 0xFFFFFFFF ) //    15805     382883
	RASTERIZER( 0x05, 0x10482405, 0x0004411F, 0x00000041, 0x0002137B, 0x00000A07, 0xFFFFFFFF ) //     1476     348811
	RASTERIZER( 0x0B, 0x10482405, 0x00045119, 0x00000041, 0x0002173B, 0x00000A87, 0x00000A87 ) //    44850     326533
	RASTERIZER( 0x05, 0x11022401, 0x0000000F, 0x00000000, 0x0002176B, 0x00000AC7, 0xFFFFFFFF ) //     3184     318208
	RASTERIZER( 0x05, 0x10482405, 0x0004421F, 0x00000041, 0x000213FB, 0x00000AC7, 0xFFFFFFFF ) //      791     245665
	RASTERIZER( 0x05, 0x10482405, 0x00045119, 0x00000000, 0x0002132B, 0x00000A06, 0xFFFFFFFF ) //     1458     194946
	RASTERIZER( 0x05, 0x11022401, 0x00045119, 0x00000041, 0x0002173B, 0x00000007, 0xFFFFFFFF ) //     8065      43186
	RASTERIZER( 0x05, 0x10482405, 0x0004511F, 0x00000000, 0x0002136B, 0x00000A06, 0xFFFFFFFF ) //     1420      33500
	// gticlub2, races only (not drawn in attract mode)
	RASTERIZER( 0x05, 0x10484104, 0x0004511F, 0x00000000, 0x0002136B, 0x000000C6, 0xFFFFFFFF )

	// Mac OS games running under Glide (Unreal, etc)
	RASTERIZER( 0x0B, 0x00002435, 0x00000410, 0x00000000, 0x00010F79, 0x0482400F, 0x00000A0F ) //  2278831  102367479
	RASTERIZER( 0x05, 0x00002425, 0x00000410, 0x00000000, 0x00010F79, 0x0000000F, 0xFFFFFFFF ) //   989992   14377870
	RASTERIZER( 0x0B, 0x00002435, 0x00006410, 0x00000000, 0x00010F79, 0x00000A0F, 0x00000A0F ) //   195202   11404043
	RASTERIZER( 0x05, 0x00002435, 0x00005119, 0x00000000, 0x00010F79, 0x00000A09, 0xFFFFFFFF ) //   275410    4429834
	RASTERIZER( 0x05, 0x00002435, 0x00000410, 0x00000000, 0x00010F79, 0x00000009, 0xFFFFFFFF ) //    98360    2832351
	RASTERIZER( 0x0B, 0x00002435, 0x00006410, 0x00000000, 0x00010B79, 0x0482400F, 0x00000A0F ) //    25400    2503752
	RASTERIZER( 0x05, 0x00002435, 0x00006410, 0x00000000, 0x00010B79, 0x0000000F, 0xFFFFFFFF ) //    48163    1851137
	RASTERIZER( 0x05, 0x00002435, 0x00006410, 0x00000000, 0x00010B79, 0x00000009, 0xFFFFFFFF ) //   178196    1650181
	RASTERIZER( 0x0B, 0x00002435, 0x00005119, 0x00000000, 0x00010F79, 0x04824A0F, 0x00000A0F ) //    26366    1230963
	RASTERIZER( 0x05, 0x00002435, 0x00000410, 0x00000000, 0x00010F79, 0x0000000F, 0xFFFFFFFF ) //    20590    1211166
	RASTERIZER( 0x05, 0x00002425, 0x00005119, 0x00000000, 0x00010F79, 0x00000A0F, 0xFFFFFFFF ) //   132383     923422
	RASTERIZER( 0x05, 0x00006126, 0x00006410, 0x00000000, 0x00010F79, 0x0000000F, 0xFFFFFFFF ) //   162446     620155
	RASTERIZER( 0x00, 0x0142613A, 0x00001410, 0x00000000, 0x00010BF9, 0xFFFFFFFF, 0xFFFFFFFF ) //      524     231866
	RASTERIZER( 0x05, 0x00006126, 0x00006410, 0x00000000, 0x00010F79, 0x00000A0F, 0xFFFFFFFF ) //    26377     148093
	RASTERIZER( 0x0B, 0x00002435, 0x00006410, 0x00000000, 0x00010F79, 0x0482400F, 0x00000A0F ) //     1592     106145
	RASTERIZER( 0x05, 0x00000035, 0x00005119, 0x00000000, 0x00010F79, 0x00000A0F, 0xFFFFFFFF ) //     2692      73063
	RASTERIZER( 0x05, 0x00002435, 0x00002210, 0x00000000, 0x00010F59, 0x00000A0F, 0xFFFFFFFF ) //     2692      72583
	RASTERIZER( 0x05, 0x00002435, 0x00006410, 0x00000000, 0x00010F59, 0x00000A0F, 0xFFFFFFFF ) //     2692      68044
	RASTERIZER( 0x05, 0x00002425, 0x00006410, 0x00000000, 0x00010B79, 0x0000000F, 0xFFFFFFFF ) //     8085      56323
	RASTERIZER( 0x00, 0x00000002, 0x00000000, 0x00000000, 0x00000300, 0xFFFFFFFF, 0xFFFFFFFF ) //      512      18432
	RASTERIZER( 0x0B, 0x00002439, 0x00000410, 0x00000000, 0x00010F79, 0x0482400F, 0x00000A0F ) //      250       9843
	RASTERIZER( 0x0B, 0x00002435, 0x00000410, 0x00000000, 0x00010F79, 0x04824009, 0x00000A0F ) //      867       6445
	RASTERIZER( 0x0B, 0x00002439, 0x00006410, 0x00000000, 0x00010F79, 0x00000A0F, 0x00000A0F ) //      130       4567
	RASTERIZER( 0x03, 0x00000001, 0x00000000, 0x00000000, 0x00000002, 0x00000000, 0x04041000 ) //       16       1911
	RASTERIZER( 0x03, 0x00000001, 0x00000000, 0x00000000, 0x00000002, 0x04041000, 0x04041000 ) //       16       1902
	RASTERIZER( 0x0B, 0x00002439, 0x00006410, 0x00000000, 0x00010B79, 0x0482400F, 0x00000A0F ) //        4        986
	RASTERIZER( 0x03, 0x00000001, 0x00000000, 0x00000000, 0x00000300, 0x80000800, 0x00000800 ) //        4        144
	RASTERIZER( 0x05, 0x01422439, 0x00000410, 0x00000000, 0x00010F79, 0x00000009, 0xFFFFFFFF ) //        2         64
	RASTERIZER( 0x05, 0x00000001, 0x00000000, 0x00000000, 0x00000200, 0x00000A00, 0xFFFFFFFF ) //        4         16
	RASTERIZER( 0x0B, 0x00000001, 0x00000000, 0x00000000, 0x00000200, 0x00000000, 0x00000A00 ) //        4         16

	{ nullptr, rasterizer_params(0xffffffff) }
};



/***************************************************************************
    PUML PIXEL PIPELINE (Voodoo 1/2)

    Triangle scanlines are shaded by PUML blocks, one per normalized
    rasterizer_params (the same key the C++ rasterizers are chosen by),
    compiled on the emulation thread when a triangle is queued and run by
    the render threads over each clipped scanline.  The block does what
    rasterizer() does, in the same order and with the same integer and
    double arithmetic, so the framebuffer, the aux buffer and the
    statistics are identical byte for byte, bugs included.  That includes
    the texture units: fetch_texel and combine_texture (exact LOD, LOD
    dither, point and bilinear sampling, every texel format's lookup) are
    generated for the TMUs' texture modes, with combine_texture's rgbaint_t
    arithmetic in I4 vector lanes.  Only triangles on the generic
    rasterizers get blocks: states in the predefined table keep their
    specialised C++ rasterizers.  Fastfills, LFB writes (pixel_pipeline)
    and Banshee/Voodoo 3 stay on the C++ path.

    Execution notes:
      - the integer iterators are recomputed from k = x - startx on every
        pixel: start + k * delta wraps exactly like the C++ accumulation
      - the texture iterators are doubles accumulated as the C++ does, one
        addition per pixel before anything can drop the pixel; texels are
        only fetched for pixels that pass the stipple and depth tests (the
        texture units have no side effects, so this changes only the work)
      - s32(double) conversions of the texture coordinates are FTOI.s32,
        which saturates as arm64 does; where the C++ conversion gives
        0x80000000 for coordinates beyond 32 bits instead (x86-64), a
        VOODOO_PUML_VERIFY build reports those pixels, a host-defined
        difference like CBILERP's rounding (see puml.h)
      - the stipple rotation is rotr(stipple, k + 1), as repeated rotr(1)
      - every pixel of a span either fails exactly one test or is written,
        so pixels_out is worked out after the block from the fail counts
      - a chroma test on a colour that is constant along the span (color1,
        zero, or the texel when nothing is textured) is done once, in C++

    Code generation: every mode bit is a constant while the block is
    generated, so selects, zero factors and identity scales fold away;
    colour is computed one channel at a time from combine to the dithered
    write, values are reference counted and registers reused, and the
    per-scanline colours arrive unpacked, so a pixel keeps few values live.

    Regions: DEST (the scanline's colour row), SCAN (per-scanline values,
    constant offsets), DEPTH (the aux row), DITHER (the dither_helper
    lookup row), STATS (this thread's thread_stats_block), RGB565 (the
    5-6-5 expansion table), FOG (fogblend, then fogdelta at +64), TMU (a
    puml_tmu per TMU: texture state and gradients), TEX0RAM/TEX1RAM (texture
    memory, masked as each TMU masks it), TEX0LUT/TEX1LUT (each TMU's texel
    lookup table) and LOG2 (fast_log2's table).  The arm64 backend keeps
    the four regions a block uses most in host registers.

    GPGPU: not used.  Scanlines are independent, so fill-heavy scenes could
    in principle go to a compute device, but every pixel updates counters
    the emulated CPU reads back, LFB reads and the CMDFIFO need the
    framebuffer on the CPU, and the renderer is synchronised on status
    reads, so only whole-frame batching could pay off.
***************************************************************************/

namespace {

// Debugging switches, also settable from the build (-DVOODOO_PUML=0 and so on):
// VOODOO_PUML=0 draws everything with the C++ rasterizers; VOODOO_PUML_VERIFY=1
// runs every scanline through both, keeps the C++ result and logs the first
// mismatches (pixels, aux values or statistics).  VOODOO_PUML_LOG_STATES=1
// logs each state that misses s_predef_raster_table (and so needs a block)
// when it first appears, and at exit lists them by scanlines drawn, written
// as s_predef_raster_table entries; all of it goes to error.log (-log).
#ifndef VOODOO_PUML
#define VOODOO_PUML 1
#endif
#ifndef VOODOO_PUML_VERIFY
#define VOODOO_PUML_VERIFY 0
#endif
#ifndef VOODOO_PUML_LOG_STATES
#define VOODOO_PUML_LOG_STATES 1
#endif
constexpr bool PUML_ENABLE = VOODOO_PUML;
constexpr bool PUML_VERIFY = VOODOO_PUML_VERIFY;
constexpr bool PUML_LOG_STATES = VOODOO_PUML_LOG_STATES;
constexpr u32 PUML_VERIFY_LOG_LIMIT = 32;

enum : int
{
	PRGN_DEST = 0, PRGN_SCAN, PRGN_DEPTH, PRGN_DITHER, PRGN_STATS, PRGN_RGB565, PRGN_FOG,
	PRGN_TMU, PRGN_TEX0RAM, PRGN_TEX0LUT, PRGN_TEX1RAM, PRGN_TEX1LUT, PRGN_LOG2
};

// One TMU's texture state as the block reads it (rasterizer_texture's fields,
// widened to 32 bits) and the gradients compute_perspective_lod takes.  The
// TMU region holds two, so lodoffset can be indexed by the level.
struct puml_tmu
{
	u32 lodoffset[16];                      // the nine levels' offsets
	s32 lodmin, lodmax, lodbias, lodmask;
	s32 wmask, hmask;
	s32 detailmax, detailbias, detailscale;
	u32 unused;
	double dsdx, dsdy, dtdx, dtdy, dwdx, dwdy;
	u8 pad[256 - 152];
};
static_assert(sizeof(puml_tmu) == 256, "puml_tmu is indexed as 256 bytes");

// bytes of a texel lookup table: 16-bit indices for formats 10-12, else 8-bit
inline u32 puml_lut_bytes(reg_texture_mode const texmode)
{
	u32 const format = texmode.format();
	return (format >= 10 && format <= 12) ? 0x40000 : 0x400;
}



} // anonymous namespace


// per-scanline values the block reads (constant offsets); colours come
// unpacked into A, R, G, B lanes so the block doesn't unpack them per pixel
struct voodoo_renderer::puml_scan
{
	s64 iterw, dwdx;                        // << 16, as rasterizer() has them
	double tex[6];                          // starting S, T, W for TMU0 and TMU1
	double dtex[6];                         // their X deltas
	s32 iter[4], diter[4];                  // A, R, G, B << 8, and their X deltas
	s32 iterz, dzdx;
	s32 lodbase0, lodbase1;
	u32 stipple, stipple_row;               // poly.stipple, (scry & 3) << 3
	s32 color0[4], color1[4], fogcolor[4];  // A, R, G, B
	u32 chromakey24;                        // chromakey & 0xffffff
	u32 chroma_const;                       // 1: the chroma test fails a colour that's constant along the span
	s32 key[4], range_hi[4];                // chromakey and chromarange limits per lane (R, G, B used)
	u32 range_excl[4];                      // chromarange exclusive bits per lane
	u32 range_union, range_enable;
	s32 zbias;                              // s16(zacolor)
	u32 zsource;                            // u16(zacolor)
	u32 alpharef;
	u32 fogdelta_mask;
	u32 dither_raw;                         // raw_4x4(x) for x & 3, one byte each
	u32 dither_sub;                         // subtract(x) for x & 3, one byte each
	u32 bilinear_mask;                      // m_bilinear_mask
	u32 tmu_config;                         // m_tmu_config, the texel for TMU0's seq_8_downld
};

// One per render thread: what puml_scanline works out from the triangle alone
// (its puml_scan values that don't depend on the row, the texture units'
// state and the regions), kept for the next scanline of the same triangle.
// poly.h hands a thread up to 32 consecutive rows of a triangle in a row,
// so most scanlines find their triangle here.
struct voodoo_renderer::puml_tri_cache
{
	u64 serial = 0;                         // poly_data::puml_serial, 0 for none
	puml_scan scan;
	puml_tmu tmu[2];
	puml::ctx pc;
	// dithering depends on the row only through y & 3
	u32 dither_raw[4], dither_sub[4];
	u8 const *dither_lut[4];
};

void voodoo_renderer::puml_init_caches()
{
	m_puml_cache = std::make_unique<puml_tri_cache[]>(WORK_MAX_THREADS);
}


voodoo_renderer::~voodoo_renderer()
{
	// no block may be running when the code goes away
	if (m_puml)
		wait("PUML shutdown");
	m_puml.reset();
}


// The statistics and the verify findings, logged from device_stop: the
// machine closes error.log after stopping the devices and before
// destroying them, so the destructor is too late to log anything.
void voodoo_renderer::puml_log_statistics()
{
	if (!m_puml)
		return;
	wait("PUML statistics");
	puml_drain_log();
	m_puml->log_statistics();
	if (PUML_VERIFY && m_puml_mismatches)
		m_puml->log(util::string_format("PUML verify: %u mismatching scanlines\n", m_puml_mismatches.load()));

	// the states that missed s_predef_raster_table, busiest first
	if (PUML_LOG_STATES)
	{
		std::vector<rasterizer_info const *> states;
		for (rasterizer_info const *bucket : m_raster_hash)
			for (rasterizer_info const *info = bucket; info != nullptr; info = info->next)
				if (info->is_generic)
					states.push_back(info);
		std::sort(states.begin(), states.end(), [] (rasterizer_info const *a, rasterizer_info const *b)
		{
			return (a->scanlines != b->scanlines) ? (a->scanlines > b->scanlines) : (a->polys > b->polys);
		});
		m_puml->log(util::string_format("PUML: %u states missed s_predef_raster_table, by scanlines (comments: polys, scanlines):\n", u32(states.size())));
		for (rasterizer_info const *info : states)
			m_puml->log("\t" + puml_state_line(*info, true) + ((info->puml_looked_up && !info->puml) ? "  (no PUML block)\n" : "\n"));
	}
}


// a state as an s_predef_raster_table entry, as dump_rasterizer_stats writes it
std::string voodoo_renderer::puml_state_line(rasterizer_info const &info, bool counts) const
{
	rasterizer_params const &p = info.params;
	std::string line = util::string_format("RASTERIZER( 0x%02X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X )",
			p.generic(), p.fbzcp().raw(), p.alphamode().raw(), p.fogmode().raw(), p.fbzmode().raw(), p.texmode0().raw(), p.texmode1().raw());
	if (counts)
		line += util::string_format(" // %8d %10d", info.polys, info.scanlines);
	return line;
}


// a state that missed s_predef_raster_table, seen for the first time
void voodoo_renderer::puml_log_new_state(rasterizer_info const &info)
{
	if (PUML_LOG_STATES)
		m_puml->log("PUML: new state " + puml_state_line(info, false) + "\n");
}


void voodoo_renderer::puml_init(puml::config &&cfg)
{
	if (!PUML_ENABLE)
		return;
	// the blocks see the two fog tables as one region
	if (m_fogdelta != m_fogblend + 64)
		return;
	m_puml = std::make_unique<puml::jit>(cfg);
	m_puml_refused.clear();
	m_puml_mismatches = 0;
	m_puml_callback = render_delegate(&voodoo_renderer::rasterizer_puml, this);
	puml_init_caches();
}


// The modes the generated code depends on: the normalized rasterizer
// parameters.  Colours, references, the stipple, chroma range, fog table
// and dither tables are read at run time.
std::string voodoo_renderer::puml_key(rasterizer_params const &params) const
{
	std::string key;
	auto put = [&key] (u32 v) { key.append(reinterpret_cast<const char *>(&v), sizeof(v)); };
	put(params.generic());
	put(params.fbzcp().raw());
	put(params.alphamode().raw());
	put(params.fogmode().raw());
	put(params.fbzmode().raw());
	put(params.texmode0().raw());
	put(params.texmode1().raw());
	return key;
}


puml::compiled const *voodoo_renderer::puml_block(rasterizer_params const &params)
{
	if (!m_puml)
		return nullptr;
	puml_drain_log();

	std::string const key = puml_key(params);
	if (puml::compiled const *code = m_puml->find(key))
		return code;
	if (m_puml_refused.count(key))
		return nullptr;

	// a full cache is flushed once nothing that might use it is rendering
	if (m_puml->full())
	{
		wait("PUML flush");
		m_puml->flush();
		m_puml_refused.clear();
		puml_forget_blocks();
	}

	puml::block b;
	b.name = util::string_format("voodoo_%u", u32(m_puml->statistics().compiled + m_puml->statistics().refused));
	puml::compiled const *code = puml_generate(params, b) ? m_puml->add(key, std::move(b)) : nullptr;
	if (!code)
		m_puml_refused.insert(key);
	return code;
}


// a cache flush frees every block: the rasterizer entries look theirs up again
void voodoo_renderer::puml_forget_blocks()
{
	for (rasterizer_info &info : m_rasterizer_list)
	{
		info.puml = nullptr;
		info.puml_looked_up = false;
	}
}


void voodoo_renderer::puml_drain_log()
{
	if (!PUML_VERIFY)
		return;
	std::vector<std::string> lines;
	{
		std::lock_guard<std::mutex> lock(m_puml_log_lock);
		lines.swap(m_puml_log);
	}
	for (std::string const &line : lines)
		m_puml->log(line);
}


// One scanline through the block: the scanline setup of rasterizer(),
// unchanged, then the block over the clipped span.
void voodoo_renderer::puml_scanline(s32 y, const extent_t &extent, const poly_data &poly, int threadid)
{
	thread_stats_block &threadstats = m_thread_stats[threadid];
	reg_fbz_mode const fbzmode = poly.raster.fbzmode();
	reg_fog_mode const fogmode = poly.raster.fogmode();
	u32 const generic = poly.raster.generic();

	// determine the screen Y
	s32 scry = y;
	if (fbzmode.y_origin())
		scry = m_yorigin - y;

	// pre-increment the pixels_in unconditionally
	s32 startx = extent.startx;
	s32 stopx = extent.stopx;
	threadstats.pixels_in += stopx - startx;

	// apply clipping
	if (fbzmode.enable_clipping())
	{
		// Y clipping buys us the whole scanline
		if (scry < poly.cliptop || scry >= poly.clipbottom)
		{
			threadstats.clip_fail += stopx - startx;
			return;
		}

		// X clipping
		s32 tempclip = poly.clipright;

		// check for start outsize of clipping boundary
		if (startx >= tempclip)
		{
			threadstats.clip_fail += stopx - startx;
			return;
		}

		// clip the right side
		if (stopx > tempclip)
		{
			threadstats.clip_fail += stopx - tempclip;
			stopx = tempclip;
		}

		// clip the left side
		tempclip = poly.clipleft;
		if (startx < tempclip)
		{
			threadstats.clip_fail += tempclip - startx;
			startx = tempclip;
		}
	}

	// get pointers to the target buffer and depth buffer
	u16 *dest = poly.destbase + scry * m_rowpixels;
	u16 *depth = poly.depthbase + scry * m_rowpixels;

	// the triangle's setup, unless this thread has it from an earlier scanline
	puml_tri_cache local;
	puml_tri_cache &tc = m_puml_cache ? m_puml_cache[threadid] : local;
	puml_scan &scan = tc.scan;
	puml::ctx &pc = tc.pc;
	if (!poly.puml_serial || (tc.serial != poly.puml_serial))
	{
		tc.serial = poly.puml_serial;
		scan.diter[0] = poly.dadx << 8;
		scan.diter[1] = poly.drdx << 8;
		scan.diter[2] = poly.dgdx << 8;
		scan.diter[3] = poly.dbdx << 8;
		scan.dzdx = poly.dzdx;
		scan.dwdx = poly.dwdx << 16;
		scan.lodbase0 = scan.lodbase1 = 0;
		std::fill(std::begin(scan.tex), std::end(scan.tex), 0.0);
		std::fill(std::begin(scan.dtex), std::end(scan.dtex), 0.0);
		if (generic & rasterizer_params::GENERIC_TEX0)
		{
			scan.dtex[0] = double(poly.ds0dx);
			scan.dtex[1] = double(poly.dt0dx);
			scan.dtex[2] = double(poly.dw0dx);
			scan.lodbase0 = compute_lodbase(poly.ds0dx, poly.ds0dy, poly.dt0dx, poly.dt0dy);
		}
		if (generic & rasterizer_params::GENERIC_TEX1)
		{
			scan.dtex[3] = double(poly.ds1dx);
			scan.dtex[4] = double(poly.dt1dx);
			scan.dtex[5] = double(poly.dw1dx);
			scan.lodbase1 = compute_lodbase(poly.ds1dx, poly.ds1dy, poly.dt1dx, poly.dt1dy);
		}

		scan.stipple = poly.stipple;
		auto lanes = [] (s32 *dst, rgb_t c) { dst[0] = c.a(); dst[1] = c.r(); dst[2] = c.g(); dst[3] = c.b(); };
		lanes(scan.color0, poly.color0);
		lanes(scan.color1, poly.color1);
		lanes(scan.fogcolor, poly.fogcolor);
		reg_chroma_range const range(poly.chromarange);
		scan.chromakey24 = poly.chromakey & 0xffffff;
		lanes(scan.key, poly.chromakey);
		scan.range_hi[0] = 0;
		scan.range_hi[1] = range.red();
		scan.range_hi[2] = range.green();
		scan.range_hi[3] = range.blue();
		scan.range_excl[0] = 0;
		scan.range_excl[1] = range.red_exclusive();
		scan.range_excl[2] = range.green_exclusive();
		scan.range_excl[3] = range.blue_exclusive();
		scan.range_union = range.union_mode();
		scan.range_enable = range.enable();
		scan.chroma_const = 0;
		reg_fbz_colorpath const fbzcp = poly.raster.fbzcp();
		bool const untextured = !(generic & (rasterizer_params::GENERIC_TEX0 | rasterizer_params::GENERIC_TEX1));
		if (fbzmode.enable_chromakey() && ((fbzcp.cc_rgbselect() >= 2) || ((fbzcp.cc_rgbselect() == 1) && untextured)))
		{
			// c_other RGB is color1, or zero (reserved, or the texel when there's
			// no texturing): one test for the whole span
			thread_stats_block scratch;
			rgbaint_t c_other;
			if (fbzcp.cc_rgbselect() == 2)
				c_other.set(poly.color1);
			else
				c_other.zero();
			scan.chroma_const = chroma_key_test(scratch, c_other, poly.chromakey, range) ? 0 : 1;
		}
		scan.zbias = s16(poly.zacolor);
		scan.zsource = u16(poly.zacolor);
		scan.alpharef = poly.alpharef;
		scan.fogdelta_mask = m_fogdelta_mask;
		scan.bilinear_mask = m_bilinear_mask;
		scan.tmu_config = m_tmu_config;

		pc = puml::ctx{};
		pc.mask[PRGN_DEST] = 0x1ffff;
		pc.base[PRGN_SCAN] = reinterpret_cast<u8 *>(&scan);
		pc.mask[PRGN_DEPTH] = 0x1ffff;
		pc.mask[PRGN_DITHER] = 0x7ff;
		pc.base[PRGN_STATS] = reinterpret_cast<u8 *>(&threadstats);
		pc.base[PRGN_RGB565] = const_cast<u8 *>(reinterpret_cast<u8 const *>(m_rgb565));
		pc.mask[PRGN_RGB565] = 0x3ffff;
		pc.base[PRGN_FOG] = m_fogblend;            // m_fogdelta follows at +64 (checked in puml_init)
		pc.mask[PRGN_FOG] = 0x7f;
		pc.thread = u32(threadid);
		for (int row = 0; row < 4; row++)
		{
			dither_helper const dither(row, fbzmode, fogmode);
			tc.dither_raw[row] = tc.dither_sub[row] = 0;
			for (int n = 0; n < 4; n++)
			{
				tc.dither_raw[row] |= (dither.raw_4x4(n) & 0xff) << (8 * n);
				tc.dither_sub[row] |= (dither.subtract(n) & 0xff) << (8 * n);
			}
			tc.dither_lut[row] = dither.lookup();
		}

		// the texture units' state: rasterizer_texture's fields and the gradients
		if (generic & (rasterizer_params::GENERIC_TEX0 | rasterizer_params::GENERIC_TEX1))
		{
			auto setup = [&] (int t, rasterizer_texture const &tex, reg_texture_mode const texmode, s64 dsdx, s64 dsdy, s64 dtdx, s64 dtdy, s64 dwdx, s64 dwdy)
			{
				puml_tmu &p = tc.tmu[t];
				std::fill(std::begin(p.lodoffset), std::end(p.lodoffset), 0);
				std::copy(std::begin(tex.m_lodoffset), std::end(tex.m_lodoffset), std::begin(p.lodoffset));
				p.lodmin = tex.m_lodmin;
				p.lodmax = tex.m_lodmax;
				p.lodbias = tex.m_lodbias;
				p.lodmask = tex.m_lodmask;
				p.wmask = tex.m_wmask;
				p.hmask = tex.m_hmask;
				p.detailmax = tex.m_detailmax;
				p.detailbias = tex.m_detailbias;
				p.detailscale = tex.m_detailscale;
				p.dsdx = double(dsdx); p.dsdy = double(dsdy);
				p.dtdx = double(dtdx); p.dtdy = double(dtdy);
				p.dwdx = double(dwdx); p.dwdy = double(dwdy);
				int const ram = t ? PRGN_TEX1RAM : PRGN_TEX0RAM, lut = t ? PRGN_TEX1LUT : PRGN_TEX0LUT;
				pc.base[ram] = tex.m_ram;
				pc.mask[ram] = tex.m_mask;
				pc.base[lut] = const_cast<u8 *>(reinterpret_cast<u8 const *>(tex.m_lookup));
				pc.mask[lut] = puml_lut_bytes(texmode) - 1;
			};
			if (generic & rasterizer_params::GENERIC_TEX0)
				setup(0, *poly.tex0, poly.raster.texmode0(), poly.ds0dx, poly.ds0dy, poly.dt0dx, poly.dt0dy, poly.dw0dx, poly.dw0dy);
			if (generic & rasterizer_params::GENERIC_TEX1)
				setup(1, *poly.tex1, poly.raster.texmode1(), poly.ds1dx, poly.ds1dy, poly.dt1dx, poly.dt1dy, poly.dw1dx, poly.dw1dy);
			pc.base[PRGN_TMU] = reinterpret_cast<u8 *>(tc.tmu);
			pc.mask[PRGN_TMU] = sizeof(tc.tmu) - 1;
			pc.base[PRGN_LOG2] = const_cast<u8 *>(s_fast_log2_table);
			pc.mask[PRGN_LOG2] = sizeof(s_fast_log2_table) - 1;
		}
	}

	// this row's starting parameters
	s32 dx = startx - (poly.ax >> 4);
	s32 dy = y - (poly.ay >> 4);
	scan.iter[0] = (poly.starta + dy * poly.dady + dx * poly.dadx) << 8;
	scan.iter[1] = (poly.startr + dy * poly.drdy + dx * poly.drdx) << 8;
	scan.iter[2] = (poly.startg + dy * poly.dgdy + dx * poly.dgdx) << 8;
	scan.iter[3] = (poly.startb + dy * poly.dbdy + dx * poly.dbdx) << 8;
	scan.iterz = poly.startz + dy * poly.dzdy + dx * poly.dzdx;
	scan.iterw = (poly.startw + dy * poly.dwdy + dx * poly.dwdx) << 16;
	if (generic & rasterizer_params::GENERIC_TEX0)
	{
		scan.tex[0] = double(poly.starts0 + dy * poly.ds0dy + dx * poly.ds0dx);
		scan.tex[1] = double(poly.startt0 + dy * poly.dt0dy + dx * poly.dt0dx);
		scan.tex[2] = double(poly.startw0 + dy * poly.dw0dy + dx * poly.dw0dx);
	}
	if (generic & rasterizer_params::GENERIC_TEX1)
	{
		scan.tex[3] = double(poly.starts1 + dy * poly.ds1dy + dx * poly.ds1dx);
		scan.tex[4] = double(poly.startt1 + dy * poly.dt1dy + dx * poly.dt1dx);
		scan.tex[5] = double(poly.startw1 + dy * poly.dw1dy + dx * poly.dw1dx);
	}
	poly.info->scanlines++;

	scan.stipple_row = (scry & 3) << 3;
	scan.dither_raw = tc.dither_raw[scry & 3];
	scan.dither_sub = tc.dither_sub[scry & 3];

	pc.base[PRGN_DEST] = reinterpret_cast<u8 *>(dest);
	pc.base[PRGN_DEPTH] = reinterpret_cast<u8 *>(depth);
	pc.base[PRGN_DITHER] = const_cast<u8 *>(tc.dither_lut[scry & 3]);
	pc.x0 = startx;
	pc.x1 = stopx;
	pc.y = scry;

	// every pixel of the span either fails one test or is written, so the
	// block doesn't count pixels_out
	auto fails = [&threadstats] () { return u32(threadstats.stipple_count) + u32(threadstats.zfunc_fail) + u32(threadstats.chroma_fail) + u32(threadstats.afunc_fail); };
	u32 const fails0 = fails();

	puml::frame pf;
	poly.puml->run(pc, pf);

	threadstats.pixels_out = s32(u32(threadstats.pixels_out) + u32(std::max(stopx - startx, 0)) - (fails() - fails0));
}


// the render callback for triangles with a PUML block
void voodoo_renderer::rasterizer_puml(s32 y, const extent_t &extent, const poly_data &poly, int threadid)
{
	if (!PUML_VERIFY)
	{
		puml_scanline(y, extent, poly, threadid);
		return;
	}

	// verification: both paths over the same scanline, keeping the C++ result
	reg_fbz_mode const fbzmode = poly.raster.fbzmode();
	s32 const scry = fbzmode.y_origin() ? (m_yorigin - y) : y;
	s32 const x0 = extent.startx, count = std::max<s32>(extent.stopx - extent.startx, 0);
	u16 *const dest = poly.destbase + scry * m_rowpixels + x0;
	u16 *const depth = poly.depthbase + scry * m_rowpixels + x0;
	thread_stats_block &stats = m_thread_stats[threadid];

	std::vector<u16> dest_before(dest, dest + count), depth_before(depth, depth + count);
	thread_stats_block const stats_before = stats;

	puml_scanline(y, extent, poly, threadid);
	std::vector<u16> dest_jit(dest, dest + count), depth_jit(depth, depth + count);
	thread_stats_block const stats_jit = stats;

	std::copy(depth_before.begin(), depth_before.end(), depth);
	std::copy(dest_before.begin(), dest_before.end(), dest);
	stats = stats_before;
	poly.info->callback(y, extent, poly, threadid);

	bool const stats_ok = (stats.pixels_in == stats_jit.pixels_in) && (stats.pixels_out == stats_jit.pixels_out)
			&& (stats.chroma_fail == stats_jit.chroma_fail) && (stats.zfunc_fail == stats_jit.zfunc_fail)
			&& (stats.afunc_fail == stats_jit.afunc_fail) && (stats.clip_fail == stats_jit.clip_fail)
			&& (stats.stipple_count == stats_jit.stipple_count);
	for (s32 n = 0; n <= count; n++)
	{
		bool const last = n == count;
		if (!last && (dest[n] == dest_jit[n]) && (depth[n] == depth_jit[n]))
			continue;
		if (last && stats_ok)
			break;
		u32 const seen = m_puml_mismatches.fetch_add(1, std::memory_order_relaxed);
		if (seen < PUML_VERIFY_LOG_LIMIT)
		{
			std::string text = last
					? util::string_format("PUML verify: %s statistics mismatch on row %d (in %d/%d out %d/%d chroma %d/%d z %d/%d alpha %d/%d clip %d/%d stipple %d/%d, PUML/C++)\n",
						poly.puml->backend_name, scry, stats_jit.pixels_in, stats.pixels_in, stats_jit.pixels_out, stats.pixels_out,
						stats_jit.chroma_fail, stats.chroma_fail, stats_jit.zfunc_fail, stats.zfunc_fail, stats_jit.afunc_fail, stats.afunc_fail,
						stats_jit.clip_fail, stats.clip_fail, stats_jit.stipple_count, stats.stipple_count)
					: util::string_format("PUML verify: %s mismatch at %d,%d: colour %04x/%04x aux %04x/%04x (PUML/C++)\n",
						poly.puml->backend_name, x0 + n, scry, dest_jit[n], dest[n], depth_jit[n], depth[n]);
			std::lock_guard<std::mutex> lock(m_puml_log_lock);
			m_puml_log.push_back(std::move(text));
		}
		break;
	}
}


namespace {

// A value the generator tracks: a constant, folded at generation time, or a
// reference-counted I register.  Operations consume their operands (keep()
// one to use it again) and reuse an operand's register when nothing else
// holds it, so few registers are live at once (the arm64 backend keeps 14 I
// registers in host registers; the rest live in the frame).
// a value: a constant, or an I register; lo and hi bound it as an s32 (the
// whole range when nothing is known), so clamps that can't change it fold away
struct pval { bool k = true; s32 c = 0; int r = -1; s64 lo = INT32_MIN, hi = INT32_MAX; };

class pemit
{
public:
	pemit(puml::builder &g) : g(g) { }

	puml::builder &g;
	int refs[puml::REG_I] = { };
	bool reserved[puml::REG_I] = { };
	bool pused[puml::REG_P] = { };
	bool overflow = false;

	static pval k(s32 v) { pval r; r.k = true; r.c = v; r.lo = r.hi = v; return r; }

	// v with the range [lo, hi], or the whole s32 range if that doesn't fit an s32
	static pval ranged(pval v, s64 lo, s64 hi)
	{
		if ((lo < INT32_MIN) || (hi > INT32_MAX) || (lo > hi))
			lo = INT32_MIN, hi = INT32_MAX;
		v.lo = lo;
		v.hi = hi;
		return v;
	}
	static bool full(pval const &v) { return (v.lo == INT32_MIN) && (v.hi == INT32_MAX); }

	// the range of a op b, computed from the operands' ranges (s32 arithmetic)
	static std::pair<s64, s64> range_of(puml::op o, pval const &a, pval const &b)
	{
		using puml::op;
		s64 const lo = INT32_MIN, hi = INT32_MAX;
		auto bits = [] (s64 v) { return (v <= 0) ? s64(0) : s64((u64(1) << (64 - std::countl_zero(u64(v)))) - 1); };
		switch (o)
		{
		case op::ADD: return { a.lo + b.lo, a.hi + b.hi };
		case op::SUB: return { a.lo - b.hi, a.hi - b.lo };
		case op::MUL:
		{
			if (full(a) || full(b))
				return { lo, hi };
			s64 const c[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi };
			return { *std::min_element(c, c + 4), *std::max_element(c, c + 4) };
		}
		case op::AND:
			if ((a.lo >= 0) && (b.lo >= 0)) return { 0, std::min(a.hi, b.hi) };
			if (b.lo >= 0) return { 0, b.hi };
			if (a.lo >= 0) return { 0, a.hi };
			return { lo, hi };
		case op::OR:
		case op::XOR:
			if ((a.lo >= 0) && (b.lo >= 0)) return { 0, bits(std::max(a.hi, b.hi)) };
			return { lo, hi };
		case op::SHL:
			if ((b.lo == b.hi) && (b.lo >= 0) && (b.lo < 31) && !full(a)) return { a.lo * (s64(1) << b.lo), a.hi * (s64(1) << b.lo) };
			return { lo, hi };
		case op::SHR:
			if ((b.lo == b.hi) && (b.lo > 0) && (b.lo < 32)) return (a.lo >= 0) ? std::pair<s64, s64>{ a.lo >> b.lo, a.hi >> b.lo } : std::pair<s64, s64>{ 0, s64(0xffffffffU >> b.lo) };
			if ((b.lo == b.hi) && (b.lo == 0)) return { a.lo, a.hi };
			if (a.lo >= 0) return { 0, a.hi };
			return { lo, hi };
		case op::SAR:
			if ((b.lo == b.hi) && (b.lo >= 0) && (b.lo < 32)) return { a.lo >> b.lo, a.hi >> b.lo };
			if (a.lo >= 0) return { 0, a.hi };
			return { std::min<s64>(a.lo, 0), std::max<s64>(a.hi, 0) };
		case op::MINS: return { std::min(a.lo, b.lo), std::min(a.hi, b.hi) };
		case op::MAXS: return { std::max(a.lo, b.lo), std::max(a.hi, b.hi) };
		default: return { lo, hi };
		}
	}
	pval keep(pval const &v) { if (!v.k) refs[v.r]++; return v; }
	void drop(pval const &v) { if (!v.k && refs[v.r] > 0) refs[v.r]--; }

	int alloc()
	{
		for (int n = 0; n < puml::REG_I; n++)
			if (!refs[n] && !reserved[n])
			{
				refs[n] = 1;
				return n;
			}
		overflow = true;
		return puml::REG_I - 1;
	}
	pval fresh() { pval v; v.k = false; v.r = alloc(); return v; }
	pval adopt(int r) { reserved[r] = false; refs[r] = 1; pval v; v.k = false; v.r = r; return v; }

	int pred()
	{
		for (int n = 0; n < puml::REG_P; n++)
			if (!pused[n]) { pused[n] = true; return n; }
		overflow = true;
		return puml::REG_P - 1;
	}
	void pfree(int p) { pused[p] = false; }

	int reg(pval &v)
	{
		if (v.k)
		{
			int const r = alloc();
			g.ldi(r, u32(v.c));
			v.k = false;
			v.r = r;
		}
		return v.r;
	}
	static puml::opnd src(pval const &v) { return v.k ? puml::opnd::imm(u32(v.c)) : puml::opnd::i(v.r); }

	static s32 fold(puml::op o, s32 a, s32 b)
	{
		using puml::op;
		u32 const ua = u32(a), ub = u32(b);
		switch (o)
		{
		case op::ADD: return s32(ua + ub);
		case op::SUB: return s32(ua - ub);
		case op::MUL: return s32(ua * ub);
		case op::AND: return s32(ua & ub);
		case op::OR:  return s32(ua | ub);
		case op::XOR: return s32(ua ^ ub);
		case op::SHL: return s32(ua << (ub & 31));
		case op::SHR: return s32(ua >> (ub & 31));
		case op::SAR: return a >> (ub & 31);
		case op::MINS: return std::min(a, b);
		case op::MAXS: return std::max(a, b);
		default: return 0;
		}
	}

	pval op2(puml::op o, pval a, pval b)
	{
		using puml::op;
		if (a.k && b.k)
			return k(fold(o, a.c, b.c));
		// operations the operands' ranges make no-ops
		if ((o == op::MINS) && (a.hi <= b.lo)) { drop(b); return a; }
		if ((o == op::MINS) && (b.hi <= a.lo)) { drop(a); return b; }
		if ((o == op::MAXS) && (a.lo >= b.hi)) { drop(b); return a; }
		if ((o == op::MAXS) && (b.lo >= a.hi)) { drop(a); return b; }
		if ((o == op::AND) && b.k && (b.c >= 0) && !(u32(b.c) & (u32(b.c) + 1)) && (a.lo >= 0) && (a.hi <= b.c)) return a;
		if ((o == op::AND) && a.k && (a.c >= 0) && !(u32(a.c) & (u32(a.c) + 1)) && (b.lo >= 0) && (b.hi <= a.c)) return b;
		auto const rr = range_of(o, a, b);
		bool const comm = (o == op::ADD) || (o == op::MUL) || (o == op::AND) || (o == op::OR) || (o == op::XOR) || (o == op::MINS) || (o == op::MAXS);
		if (a.k && comm)
			std::swap(a, b);
		if (b.k)
		{
			switch (o)
			{
			case op::ADD: case op::SUB: case op::OR: case op::XOR:
				if (b.c == 0) return a;
				break;
			case op::SHL: case op::SHR: case op::SAR:
				if ((b.c & 31) == 0) return a;
				break;
			case op::MUL:
				if (b.c == 1) return a;
				if (b.c == 0) { drop(a); return k(0); }
				if ((b.c > 0) && !(b.c & (b.c - 1)))
					return op2(op::SHL, a, k(std::countr_zero(u32(b.c))));
				break;
			case op::AND:
				if (b.c == -1) return a;
				if (b.c == 0) { drop(a); return k(0); }
				break;
			default:
				break;
			}
		}
		int const ra = reg(a);
		int d;
		if (refs[ra] == 1)
			d = ra;
		else if (!b.k && (b.r != ra) && (refs[b.r] == 1))
			d = b.r;
		else
			d = alloc();
		g.alu(o, d, ra, src(b));
		if (d != ra) drop(a);
		if (!b.k && (d != b.r)) drop(b);
		pval r; r.k = false; r.r = d;
		return ranged(r, rr.first, rr.second);
	}
	pval add(pval a, pval b) { return op2(puml::op::ADD, a, b); }
	pval sub(pval a, pval b) { return op2(puml::op::SUB, a, b); }
	pval mul(pval a, pval b) { return op2(puml::op::MUL, a, b); }
	pval band(pval a, s32 m) { return op2(puml::op::AND, a, k(m)); }
	pval bxor(pval a, s32 m) { return op2(puml::op::XOR, a, k(m)); }
	pval bor(pval a, pval b) { return op2(puml::op::OR, a, b); }
	pval shl(pval a, int n) { return op2(puml::op::SHL, a, k(n)); }
	pval shr(pval a, int n) { return op2(puml::op::SHR, a, k(n)); }
	pval sar(pval a, int n) { return op2(puml::op::SAR, a, k(n)); }
	pval mins(pval a, pval b) { return op2(puml::op::MINS, a, b); }

	// std::clamp<s32>(v, lo, hi)
	pval clamp(pval v, s32 lo, s32 hi) { return op2(puml::op::MINS, op2(puml::op::MAXS, v, k(lo)), k(hi)); }

	// (v * f) >> 8 for a colour-sized v (|v| < 2^23, so v * 256 >> 8 is v)
	pval scale8(pval v, pval f)
	{
		if (f.k && (f.c == 256))
			return v;
		return sar(mul(v, f), 8);
	}

	pval sel(int p, pval a, pval b)
	{
		if (a.k && b.k && (a.c == b.c))
			return a;
		int d;
		if (!a.k && refs[a.r] == 1) d = a.r;
		else if (!b.k && refs[b.r] == 1) d = b.r;
		else d = alloc();
		s64 const lo = std::min(a.lo, b.lo), hi = std::max(a.hi, b.hi);
		g.sel(d, p, src(a), src(b));
		if (!a.k && d != a.r) drop(a);
		if (!b.k && d != b.r) drop(b);
		pval r; r.k = false; r.r = d;
		return ranged(r, lo, hi);
	}

	// predicate from a comparison (operands consumed)
	int cmp(puml::cond c, pval a, pval b)
	{
		if (a.k && !b.k)
		{
			// constant on the right: swap the operands and the condition
			static puml::cond const swapped[] = { puml::C_EQ, puml::C_NE, puml::C_GTU, puml::C_GEU, puml::C_LTU, puml::C_LEU, puml::C_GT, puml::C_GE, puml::C_LT, puml::C_LE };
			std::swap(a, b);
			c = swapped[c];
		}
		int const p = pred();
		int const ra = reg(a);
		g.cmp(c, p, ra, src(b));
		drop(a);
		drop(b);
		return p;
	}
	int tst(pval a, u32 m)
	{
		int const p = pred();
		int const ra = reg(a);
		g.tst(p, ra, puml::opnd::imm(m));
		drop(a);
		return p;
	}

	pval ld(int region, pval addr, u32 offset, puml::msize sz)
	{
		pval r;
		r.k = false;
		if (addr.k)
		{
			r.r = alloc();
			g.ld(r.r, region, -1, offset + u32(addr.c), sz);
		}
		else
		{
			r.r = (refs[addr.r] == 1) ? addr.r : alloc();
			g.ld(r.r, region, addr.r, offset, sz);
			if (r.r != addr.r) drop(addr);
		}
		switch (sz)
		{
		case puml::SZ_U8:  return ranged(r, 0, 0xff);
		case puml::SZ_S8:  return ranged(r, -0x80, 0x7f);
		case puml::SZ_U16: return ranged(r, 0, 0xffff);
		case puml::SZ_S16: return ranged(r, -0x8000, 0x7fff);
		default:           return r;
		}
	}
	void st(int region, pval addr, u32 offset, pval v, puml::msize sz)
	{
		int const rv = reg(v);
		if (addr.k)
			g.st(region, -1, offset + u32(addr.c), rv, sz);
		else
			g.st(region, addr.r, offset, rv, sz);
		drop(addr);
		drop(v);
	}
};


// ---- texture units ---------------------------------------------------------
// fetch_texel and combine_texture for one TMU, generated for its texture mode.
// Every step mirrors the C++ in rasterizer_texture, in the same order and with
// the same integer and double arithmetic; the texel comes out as I4 lanes
// (A, R, G, B), as rgbaint_t holds it.

struct tmu_gen
{
	reg_texture_mode texmode = reg_texture_mode(0);     // constant: the block is generated for it
	int index;                      // 0 or 1: the TMU's puml_tmu slot in the TMU region
	int ram, lut;                   // its texture RAM and lookup table regions
	u32 lodbase;                    // offsets in the scanline region
	u32 dither_raw;
	u32 bilinear_mask;
	int s, t, w;                    // F64 registers: S, T, W at this pixel
	int x;                          // I register: X
	// F64 registers loaded once per span, or -1 to load where used:
	int grad[6] = { -1, -1, -1, -1, -1, -1 };  // dsdx, dtdx, dsdy, dtdy, dwdx, dwdy
	int fzero = -1;                 // 0.0
	int fscale = -1;                // 256.0 with perspective, else 1 / 2^24
};

// the puml_tmu gradients in tmu_gen::grad order
static size_t const s_tmu_grad[6] = { offsetof(puml_tmu, dsdx), offsetof(puml_tmu, dtdx), offsetof(puml_tmu, dsdy), offsetof(puml_tmu, dtdy), offsetof(puml_tmu, dwdx), offsetof(puml_tmu, dwdy) };

inline u32 tmu_off(tmu_gen const &tg, size_t member) { return u32(tg.index * sizeof(puml_tmu) + member); }

inline void ifree(pemit &e, int r) { e.refs[r] = 0; }

// four consecutive free I registers, for CBILERP
inline int ialloc4(pemit &e)
{
	for (int n = 0; n + 3 < puml::REG_I; n++)
		if (!e.refs[n] && !e.refs[n + 1] && !e.refs[n + 2] && !e.refs[n + 3] && !e.reserved[n] && !e.reserved[n + 1] && !e.reserved[n + 2] && !e.reserved[n + 3])
		{
			for (int k = 0; k < 4; k++)
				e.refs[n + k] = 1;
			return n;
		}
	e.overflow = true;
	return puml::REG_I - 4;
}

// dst = fast_log2(value, fracbits): BITCAST, shifts and the same 128-byte table
void gen_fast_log2(puml::builder &g, pemit &e, int dst, int value, int fracbits)
{
	using puml::op;
	using puml::type;
	int const ival = e.alloc(), frac = e.alloc();
	g.emit(op::BITCAST, type::I64, puml::opnd::i(ival), puml::opnd::f(value));
	g.alui(op::SHR, ival, ival, 45, type::I64);                   // top 7 mantissa bits and the exponent
	g.alui(op::AND, frac, ival, 127);
	g.ld(frac, PRGN_LOG2, frac, 0, puml::SZ_U8);
	g.alui(op::SHR, ival, ival, 7);
	g.alui(op::SUB, ival, ival, u32(1023 + fracbits));
	g.alui(op::SHL, ival, ival, 8);
	g.alu(op::OR, dst, ival, puml::opnd::i(frac));
	ifree(e, ival);
	ifree(e, frac);

	// negative values give 0
	puml::builder::regmark const m = g.mark();
	int const zero = g.alloc_f();
	g.fldi64(zero, 0.0);
	int const p = e.pred();
	g.fcmp(puml::C_LT, p, value, zero, type::F64);
	g.sel(dst, p, puml::opnd::imm(0), puml::opnd::i(dst));
	e.pfree(p);
	g.release(m);
}

// r = r / 2 as s32 division (rounding toward zero)
void gen_div2(puml::builder &g, pemit &e, int r)
{
	using puml::op;
	int const t = e.alloc();
	g.alui(op::SHR, t, r, 31);
	g.alu(op::ADD, r, r, puml::opnd::i(t));
	g.alui(op::SAR, r, r, 1);
	ifree(e, t);
}

// dst = compute_perspective_lod(S, T, W, the TMU's gradients)
void gen_perspective_lod(puml::builder &g, pemit &e, tmu_gen const &tg, int dst)
{
	using puml::op;
	using puml::type;
	type const D = type::F64;
	puml::builder::regmark const m = g.mark();
	// a gradient: its span register, or a load
	auto grad = [&] (int n) {
		if (tg.grad[n] >= 0)
			return tg.grad[n];
		int const r = g.alloc_f();
		g.fld(r, PRGN_TMU, -1, tmu_off(tg, s_tmu_grad[n]), D);
		return r;
	};
	int const s = g.alloc_f(), t = g.alloc_f(), tmp = g.alloc_f();
	g.fop(op::FDIV, s, tg.s, tg.w, D);                            // s = iters / iterw
	g.fop(op::FDIV, t, tg.t, tg.w, D);                            // t = itert / iterw
	auto deriv = [&] (int num, int coord, int wgrad) {            // (num - coord * wgrad) / iterw
		int const n = grad(num), wg = grad(wgrad);
		int const r = (tg.grad[num] >= 0) ? g.alloc_f() : n;
		g.fop(op::FMUL, tmp, coord, wg, D);
		g.fop(op::FSUB, r, n, tmp, D);
		g.fop(op::FDIV, r, r, tg.w, D);
		return r;
	};
	int const sx = deriv(0, s, 4);
	int const tx = deriv(1, t, 4);
	int const sy = deriv(2, s, 5);
	int const ty = deriv(3, t, 5);
	g.fop(op::FMUL, sx, sx, sx, D);
	g.fop(op::FMUL, tmp, tx, tx, D);
	g.fop(op::FADD, sx, sx, tmp, D);                              // sx * sx + tx * tx
	g.fop(op::FMUL, sy, sy, sy, D);
	g.fop(op::FMUL, tmp, ty, ty, D);
	g.fop(op::FADD, sy, sy, tmp, D);                              // sy * sy + ty * ty
	g.fop(op::FMAX, sx, sx, sy, D);                               // std::max
	gen_fast_log2(g, e, dst, sx, 0);
	gen_div2(g, e, dst);
	// !(maxval > 0): no texture change at all
	int zero = tg.fzero;
	if (zero < 0)
	{
		zero = tmp;
		g.fldi64(zero, 0.0);
	}
	int const p = e.pred();
	g.fcmp(puml::C_GT, p, sx, zero, D);
	g.sel(dst, p, puml::opnd::i(dst), puml::opnd::imm(u32(-(1 << 16))));
	e.pfree(p);
	g.release(m);
}

// dst = lookup_single_texel(format, texbase, s, t), the format being a constant
void gen_lookup(puml::builder &g, pemit &e, tmu_gen const &tg, int dst, int texbase, int s, int t)
{
	using puml::op;
	u32 const format = tg.texmode.format();
	int const a = e.alloc();
	if (format < 8)
	{
		g.alu(op::ADD, a, texbase, puml::opnd::i(t));
		g.alu(op::ADD, a, a, puml::opnd::i(s));
		g.ld(a, tg.ram, a, 0, puml::SZ_U8);
		g.alui(op::SHL, a, a, 2);
		g.ld(dst, tg.lut, a, 0, puml::SZ_U32);
	}
	else
	{
		g.alu(op::ADD, a, t, puml::opnd::i(s));
		g.alui(op::SHL, a, a, 1);
		g.alu(op::ADD, a, a, puml::opnd::i(texbase));
		g.ld(a, tg.ram, a, 0, puml::SZ_U16);
		if (format >= 10 && format <= 12)
		{
			g.alui(op::SHL, a, a, 2);
			g.ld(dst, tg.lut, a, 0, puml::SZ_U32);
		}
		else
		{
			// (lookup[texel & 0xff] & 0xffffff) | ((texel & 0xff00) << 16)
			int const lo = e.alloc();
			g.alui(op::AND, lo, a, 0xff);
			g.alui(op::SHL, lo, lo, 2);
			g.ld(lo, tg.lut, lo, 0, puml::SZ_U32);
			g.alui(op::AND, lo, lo, 0xffffff);
			g.alui(op::AND, a, a, 0xff00);
			g.alui(op::SHL, a, a, 16);
			g.alu(op::OR, dst, lo, puml::opnd::i(a));
			ifree(e, lo);
		}
	}
	ifree(e, a);
}

// fetch_texel: the texel's lanes into the V register vres; lod holds the
// starting LOD (lodbase, or the exact perspective LOD's input) and ends up
// holding fetch_texel's final LOD, which combine_texture takes
void gen_fetch_texel(puml::builder &g, pemit &e, tmu_gen const &tg, int lod, int vres)
{
	using puml::op;
	using puml::type;
	using puml::opnd;
	type const D = type::F64;
	reg_texture_mode const tm = tg.texmode;
	auto ld_tmu = [&] (int dst, size_t member) { g.ld(dst, PRGN_TMU, -1, tmu_off(tg, member), puml::SZ_U32); };

	// S and T in 24.8; the LOD's log2(1/W) term
	int const S = e.alloc(), T = e.alloc();
	{
		puml::builder::regmark const m = g.mark();
		int k = g.alloc_f();
		int const v = g.alloc_f();
		if (tm.enable_perspective())
		{
			if (tg.fscale >= 0)
				g.fop(op::FDIV, k, tg.fscale, tg.w, D);           // recip = 256.0 / iterw
			else
			{
				g.fldi64(k, 256.0);
				g.fop(op::FDIV, k, k, tg.w, D);
			}
			g.fop(op::FMUL, v, tg.s, k, D);
			g.ftoi(S, v, puml::CV_S32, D);
			g.fop(op::FMUL, v, tg.t, k, D);
			g.ftoi(T, v, puml::CV_S32, D);
			g.release(m);

			// exact LOD for W > 0 (EXACT_PERSPECTIVE_LOD), else lodbase - log2(W)
			auto lod_minus_log2w = [&] () {
				int const l = e.alloc();
				gen_fast_log2(g, e, l, tg.w, 32);
				g.alu(op::SUB, lod, lod, opnd::i(l));
				ifree(e, l);
			};
			if (EXACT_PERSPECTIVE_LOD)
			{
				puml::builder::regmark const m2 = g.mark();
				int zero = tg.fzero;
				if (zero < 0)
				{
					zero = g.alloc_f();
					g.fldi64(zero, 0.0);
				}
				int const p = e.pred();
				g.fcmp(puml::C_GT, p, tg.w, zero, D);
				g.release(m2);
				g.if_(p);
				gen_perspective_lod(g, e, tg, lod);
				g.else_();
				lod_minus_log2w();
				g.endif();
				e.pfree(p);
			}
			else
				lod_minus_log2w();
		}
		else
		{
			if (tg.fscale >= 0)
				k = tg.fscale;
			else
				g.fldi64(k, 1.0 / (1 << 24));
			g.fop(op::FMUL, v, tg.s, k, D);
			g.ftoi(S, v, puml::CV_S32, D);
			g.fop(op::FMUL, v, tg.t, k, D);
			g.ftoi(T, v, puml::CV_S32, D);
			g.release(m);
		}
	}

	// clamp S/T if the iterated W is negative
	if (tm.clamp_neg_w())
	{
		puml::builder::regmark const m = g.mark();
		int zero = tg.fzero;
		if (zero < 0)
		{
			zero = g.alloc_f();
			g.fldi64(zero, 0.0);
		}
		int const p = e.pred();
		g.fcmp(puml::C_LT, p, tg.w, zero, D);
		g.sel(S, p, opnd::imm(0), opnd::i(S));
		g.sel(T, p, opnd::imm(0), opnd::i(T));
		e.pfree(p);
		g.release(m);
	}

	// bias, dither, then the clamp (the upper limit last)
	int const tmp = e.alloc(), lodmin = e.alloc();
	ld_tmu(tmp, offsetof(puml_tmu, lodbias));
	g.alu(op::ADD, lod, lod, opnd::i(tmp));
	if (tm.enable_lod_dither())
	{
		// raw_4x4(x) << 4: byte x & 3 of the scanline's raw dither row
		int const sh = e.alloc();
		g.ld(tmp, PRGN_SCAN, -1, tg.dither_raw, puml::SZ_U32);
		g.alui(op::AND, sh, tg.x, 3);
		g.alui(op::SHL, sh, sh, 3);
		g.alu(op::SHR, tmp, tmp, opnd::i(sh));
		g.alui(op::AND, tmp, tmp, 0xff);
		g.alui(op::SHL, tmp, tmp, 4);
		g.alu(op::ADD, lod, lod, opnd::i(tmp));
		ifree(e, sh);
	}
	ld_tmu(lodmin, offsetof(puml_tmu, lodmin));
	g.alu(op::MAXS, lod, lod, opnd::i(lodmin));
	ld_tmu(tmp, offsetof(puml_tmu, lodmax));
	g.alu(op::MINS, lod, lod, opnd::i(tmp));

	// the level: the next one if this one isn't present, never past the last
	int const ilod = e.alloc(), lodmask = e.alloc();
	g.alui(op::SAR, ilod, lod, 8);
	ld_tmu(lodmask, offsetof(puml_tmu, lodmask));
	g.alui(op::XOR, tmp, lodmask, 0xffffffff);
	g.alu(op::SAR, tmp, tmp, opnd::i(ilod));
	g.alui(op::AND, tmp, tmp, 1);
	g.alu(op::ADD, ilod, ilod, opnd::i(tmp));
	g.alui(op::SHR, tmp, lodmask, 8);
	g.alui(op::AND, tmp, tmp, 1);
	g.alui(op::ADD, tmp, tmp, 7);
	g.alu(op::MINS, ilod, ilod, opnd::i(tmp));
	ifree(e, lodmask);

	int const texbase = e.alloc(), smax = e.alloc(), tmax = e.alloc();
	g.alui(op::SHL, tmp, ilod, 2);
	g.ld(texbase, PRGN_TMU, tmp, tmu_off(tg, offsetof(puml_tmu, lodoffset)), puml::SZ_U32);
	ld_tmu(smax, offsetof(puml_tmu, wmask));
	g.alu(op::SHR, smax, smax, opnd::i(ilod));
	ld_tmu(tmax, offsetof(puml_tmu, hmask));
	g.alu(op::SHR, tmax, tmax, opnd::i(ilod));

	auto point = [&] () {
		g.alui(op::ADD, tmp, ilod, 8);
		g.alu(op::SAR, S, S, opnd::i(tmp));
		g.alu(op::SAR, T, T, opnd::i(tmp));
		if (tm.clamp_s())
		{
			g.alui(op::MAXS, S, S, 0);
			g.alu(op::MINS, S, S, opnd::i(smax));
		}
		if (tm.clamp_t())
		{
			g.alui(op::MAXS, T, T, 0);
			g.alu(op::MINS, T, T, opnd::i(tmax));
		}
		g.alu(op::AND, S, S, opnd::i(smax));
		g.alu(op::AND, T, T, opnd::i(tmax));
		g.alui(op::ADD, tmp, smax, 1);
		g.alu(op::MUL, T, T, opnd::i(tmp));
		int const texel = e.alloc();
		gen_lookup(g, e, tg, texel, texbase, S, T);
		g.cunpack(vres, texel);
		ifree(e, texel);
	};
	auto bilinear = [&] () {
		int const sfrac = e.alloc(), tfrac = e.alloc(), S1 = e.alloc(), T1 = e.alloc();
		g.alu(op::SAR, S, S, opnd::i(ilod));
		g.alu(op::SAR, T, T, opnd::i(ilod));
		g.alui(op::SUB, S, S, 0x80);                              // the half texel
		g.alui(op::SUB, T, T, 0x80);
		g.ld(tmp, PRGN_SCAN, -1, tg.bilinear_mask, puml::SZ_U32);
		g.alu(op::AND, sfrac, S, opnd::i(tmp));
		g.alu(op::AND, tfrac, T, opnd::i(tmp));
		g.alui(op::SAR, S, S, 8);
		g.alui(op::SAR, T, T, 8);
		g.alui(op::ADD, S1, S, 1);
		g.alui(op::ADD, T1, T, 1);
		auto clamp_pair = [&] (int c, int c1, int cmax) {
			// if (c < 0) c = c1 = 0; else if (c >= cmax) c = c1 = cmax;
			int const pl = e.pred(), pg = e.pred();
			g.cmp(puml::C_LT, pl, c, opnd::imm(0));
			g.cmp(puml::C_GE, pg, c, opnd::i(cmax));
			g.sel(c1, pg, opnd::i(cmax), opnd::i(c1));
			g.sel(c, pg, opnd::i(cmax), opnd::i(c));
			g.sel(c1, pl, opnd::imm(0), opnd::i(c1));
			g.sel(c, pl, opnd::imm(0), opnd::i(c));
			e.pfree(pl);
			e.pfree(pg);
		};
		if (tm.clamp_s())
			clamp_pair(S, S1, smax);
		g.alu(op::AND, S, S, opnd::i(smax));
		g.alu(op::AND, S1, S1, opnd::i(smax));
		if (tm.clamp_t())
			clamp_pair(T, T1, tmax);
		g.alu(op::AND, T, T, opnd::i(tmax));
		g.alu(op::AND, T1, T1, opnd::i(tmax));
		g.alui(op::ADD, tmp, smax, 1);
		g.alu(op::MUL, T, T, opnd::i(tmp));
		g.alu(op::MUL, T1, T1, opnd::i(tmp));
		int const c = ialloc4(e);
		gen_lookup(g, e, tg, c + 0, texbase, S, T);
		gen_lookup(g, e, tg, c + 1, texbase, S1, T);
		gen_lookup(g, e, tg, c + 2, texbase, S, T1);
		gen_lookup(g, e, tg, c + 3, texbase, S1, T1);
		// bilinear_filter_rgbaint: its lanes never exceed 255, so they are CBILERP's bytes
		g.emit(op::CBILERP, type::I32, opnd::i(c), opnd::i(c), opnd::i(sfrac), opnd::i(tfrac));
		g.cunpack(vres, c);
		for (int n = 0; n < 4; n++)
			ifree(e, c + n);
		ifree(e, sfrac); ifree(e, tfrac); ifree(e, S1); ifree(e, T1);
	};

	// point-sampled or bilinear: (lod == lodmin && !mag) || (lod != lodmin && !min)
	bool const point_at_min = !tm.magnification_filter(), point_elsewhere = !tm.minification_filter();
	if (point_at_min == point_elsewhere)
	{
		if (point_at_min) point(); else bilinear();
	}
	else
	{
		int const p = e.pred();
		g.cmp(point_at_min ? puml::C_EQ : puml::C_NE, p, lod, opnd::i(lodmin));
		g.if_(p);
		point();
		g.else_();
		bilinear();
		g.endif();
		e.pfree(p);
	}
	for (int r : { S, T, tmp, lodmin, ilod, texbase, smax, tmax })
		ifree(e, r);
}

// combine_texture(texmode, c_local, c_other, lod): a new V register.  other < 0 is zero.
int gen_combine_texture(puml::builder &g, pemit &e, tmu_gen const &tg, int local, int other, int lod)
{
	using puml::op;
	using puml::opnd;
	reg_texture_mode const tm = tg.texmode;
	auto ld_tmu = [&] (int dst, size_t member) { g.ld(dst, PRGN_TMU, -1, tmu_off(tg, member), puml::SZ_U32); };
	int const B = g.alloc_v(), F = g.alloc_v(), A = g.alloc_v(), M = g.alloc_v();

	// select zero/other for RGB and alpha
	bool const rgb_other = !tm.tc_zero_other(), a_other = !tm.tca_zero_other();
	if ((other < 0) || (!rgb_other && !a_other))
		g.vldi(B, 0);
	else if (rgb_other && a_other)
		g.vmov(B, other);
	else
	{
		g.vldi(M, a_other ? -1 : 0, rgb_other ? -1 : 0, rgb_other ? -1 : 0, rgb_other ? -1 : 0);
		g.vop(op::AND, B, other, opnd::v(M));
	}

	// subtract the local colour
	if (tm.tc_sub_clocal() || tm.tca_sub_clocal())
	{
		if (tm.tc_sub_clocal() && tm.tca_sub_clocal())
			g.vop(op::SUB, B, B, opnd::v(local));
		else
		{
			s16 const ka = tm.tca_sub_clocal() ? -1 : 0, kc = tm.tc_sub_clocal() ? -1 : 0;
			g.vldi(M, ka, kc, kc, kc);
			g.vop(op::AND, M, local, opnd::v(M));
			g.vop(op::SUB, B, B, opnd::v(M));
		}
	}

	// the detail factor and the LOD fraction, where the blend factor takes them
	int const tmp = e.alloc();
	int detail = -1, lodfrac = -1;
	if ((tm.tc_mselect() == 4) || (tm.tca_mselect() == 4))
	{
		// (detailbias <= lod) ? 0 : min(u8(((detailbias - lod) << detailscale) >> 8), detailmax), as a u8
		detail = e.alloc();
		ld_tmu(detail, offsetof(puml_tmu, detailbias));
		int const p = e.pred();
		g.cmp(puml::C_LE, p, detail, opnd::i(lod));
		g.alu(op::SUB, detail, detail, opnd::i(lod));
		ld_tmu(tmp, offsetof(puml_tmu, detailscale));
		g.alu(op::SHL, detail, detail, opnd::i(tmp));
		g.alui(op::SAR, detail, detail, 8);
		g.alui(op::AND, detail, detail, 0xff);
		ld_tmu(tmp, offsetof(puml_tmu, detailmax));
		g.alu(op::MINS, detail, detail, opnd::i(tmp));
		g.alui(op::AND, detail, detail, 0xff);
		g.sel(detail, p, opnd::imm(0), opnd::i(detail));
		e.pfree(p);
	}
	if ((tm.tc_mselect() == 5) || (tm.tca_mselect() == 5))
	{
		lodfrac = e.alloc();
		g.alui(op::AND, lodfrac, lod, 0xff);
	}

	// the blend factor: RGB lanes, then the alpha lane
	switch (tm.tc_mselect())
	{
	case 1: g.vmov(F, local); break;
	case 2: if (other < 0) g.vldi(F, 0); else g.vsplat_lane(F, other, 0); break;
	case 3: g.vsplat_lane(F, local, 0); break;
	case 4: g.vsplat(F, detail); break;
	case 5: g.vsplat(F, lodfrac); break;
	default: g.vldi(F, 0); break;
	}
	switch (tm.tca_mselect())
	{
	case 1: case 3: g.vextract(tmp, local, 0); break;
	case 2: if (other < 0) g.ldi(tmp, 0); else g.vextract(tmp, other, 0); break;
	case 4: g.mov(tmp, detail); break;
	case 5: g.mov(tmp, lodfrac); break;
	default: g.ldi(tmp, 0); break;
	}
	g.vinsert(F, 0, tmp);
	if (detail >= 0) ifree(e, detail);
	if (lodfrac >= 0) ifree(e, lodfrac);

	// reverse the blends, then add 1
	s16 const xa = tm.tca_reverse_blend() ? 0 : 0xff, xc = tm.tc_reverse_blend() ? 0 : 0xff;
	if (xa || xc)
	{
		g.vldi(M, xa, xc, xc, xc);
		g.vop(op::XOR, F, F, opnd::v(M));
	}
	g.vop(op::ADD, F, F, opnd::imm(1));

	// add c_local or a_local to RGB, a_local to alpha
	switch (tm.tc_add_aclocal())
	{
	case 1: g.vmov(A, local); break;
	case 2: g.vsplat_lane(A, local, 0); break;
	default: g.vldi(A, 0); break;
	}
	if (tm.tca_add_aclocal())
		g.vextract(tmp, local, 0);
	else
		g.ldi(tmp, 0);
	g.vinsert(A, 0, tmp);
	ifree(e, tmp);

	// scale_add_and_clamp
	g.vop(op::MUL, B, B, opnd::v(F));
	g.vop(op::SAR, B, B, opnd::imm(8));
	g.vop(op::ADD, B, B, opnd::v(A));
	g.vop(op::MAXS, B, B, opnd::imm(0));
	g.vop(op::MINS, B, B, opnd::imm(255));

	// invert
	s16 const ia = tm.tca_invert_output() ? 0xff : 0, ic = tm.tc_invert_output() ? 0xff : 0;
	if (ia || ic)
	{
		g.vldi(M, ia, ic, ic, ic);
		g.vop(op::XOR, B, B, opnd::v(M));
	}
	return B;
}

} // anonymous namespace


// Generates the block for one set of rasterizer parameters.  Every stage
// mirrors the C++ function named in its comment, and only uses operations
// whose results are defined exactly, so every backend matches the C++ path.
// Mode-dependent values are constants at generation time; colour runs one
// channel at a time through combine, fog, blend and the dithered write.
bool voodoo_renderer::puml_generate(rasterizer_params const &params, puml::block &b) const
{
	using puml::opnd;
	using puml::op;
	using puml::type;
	puml::builder g(b);
	pemit e(g);

	u32 const generic = params.generic();
	reg_fbz_colorpath const fbzcp = params.fbzcp();
	reg_alpha_mode const alphamode = params.alphamode();
	reg_fbz_mode const fbzmode = params.fbzmode();
	reg_fog_mode const fogmode = params.fogmode();
	bool const tex0 = generic & rasterizer_params::GENERIC_TEX0;
	bool const tex1 = generic & rasterizer_params::GENERIC_TEX1;
	bool const textured = tex0 || tex1;
	bool const clamp = fbzcp.rgbzw_clamp() != 0;
	bool const fog = fogmode.enable_fog();
	bool const blend = alphamode.alphablend();
	bool const rgbwrite = fbzmode.rgb_buffer_mask();
	bool const auxwrite = fbzmode.aux_buffer_mask();
	bool const planes = fbzmode.enable_alpha_planes();

	// hot regions first: the arm64 backend keeps regions 0-3 in host registers
	g.region(PRGN_DEST, "dest", 0x20000, true);
	g.region(PRGN_SCAN, "scan", sizeof(puml_scan), false);
	g.region(PRGN_DEPTH, "depth", 0x20000, true);
	g.region(PRGN_DITHER, "dither", 0x800, true);
	g.region(PRGN_STATS, "stats", sizeof(thread_stats_block), false);
	g.region(PRGN_RGB565, "rgb565", 0x40000, true);
	g.region(PRGN_FOG, "fog", 0x80, true);              // fogblend, then fogdelta at +64
	if (textured)
	{
		g.region(PRGN_TMU, "tmu", 2 * sizeof(puml_tmu), true);
		g.region(PRGN_LOG2, "log2", sizeof(s_fast_log2_table), true);
		if (tex0)
		{
			g.region(PRGN_TEX0RAM, "tex0ram", 0x1000000, true);
			g.region(PRGN_TEX0LUT, "tex0lut", puml_lut_bytes(params.texmode0()), true);
		}
		if (tex1)
		{
			g.region(PRGN_TEX1RAM, "tex1ram", 0x1000000, true);
			g.region(PRGN_TEX1LUT, "tex1lut", puml_lut_bytes(params.texmode1()), true);
		}
		for (int t = 0; t < 2; t++)
		{
			static char const *const names[2][16] =
			{
				{ "tmu0.lodoffset", "tmu0.lodmin", "tmu0.lodmax", "tmu0.lodbias", "tmu0.lodmask", "tmu0.wmask", "tmu0.hmask", "tmu0.detailmax", "tmu0.detailbias", "tmu0.detailscale", "tmu0.dsdx", "tmu0.dsdy", "tmu0.dtdx", "tmu0.dtdy", "tmu0.dwdx", "tmu0.dwdy" },
				{ "tmu1.lodoffset", "tmu1.lodmin", "tmu1.lodmax", "tmu1.lodbias", "tmu1.lodmask", "tmu1.wmask", "tmu1.hmask", "tmu1.detailmax", "tmu1.detailbias", "tmu1.detailscale", "tmu1.dsdx", "tmu1.dsdy", "tmu1.dtdx", "tmu1.dtdy", "tmu1.dwdx", "tmu1.dwdy" }
			};
			static size_t const offs[16] = { offsetof(puml_tmu, lodoffset), offsetof(puml_tmu, lodmin), offsetof(puml_tmu, lodmax), offsetof(puml_tmu, lodbias), offsetof(puml_tmu, lodmask),
				offsetof(puml_tmu, wmask), offsetof(puml_tmu, hmask), offsetof(puml_tmu, detailmax), offsetof(puml_tmu, detailbias), offsetof(puml_tmu, detailscale),
				offsetof(puml_tmu, dsdx), offsetof(puml_tmu, dsdy), offsetof(puml_tmu, dtdx), offsetof(puml_tmu, dtdy), offsetof(puml_tmu, dwdx), offsetof(puml_tmu, dwdy) };
			for (int n = 0; n < 16; n++)
				g.symbol(PRGN_TMU, u32(t * sizeof(puml_tmu) + offs[n]), n ? ((n < 10) ? 4 : 8) : 64, names[t][n]);
		}
	}
#define PUML_SYM(f) g.symbol(PRGN_SCAN, offsetof(puml_scan, f), sizeof(puml_scan::f), #f)
	PUML_SYM(iterw); PUML_SYM(dwdx); PUML_SYM(tex); PUML_SYM(dtex); PUML_SYM(iter); PUML_SYM(diter); PUML_SYM(iterz); PUML_SYM(dzdx);
	PUML_SYM(stipple); PUML_SYM(stipple_row); PUML_SYM(color0); PUML_SYM(color1); PUML_SYM(fogcolor); PUML_SYM(chromakey24); PUML_SYM(chroma_const);
	PUML_SYM(key); PUML_SYM(range_hi); PUML_SYM(range_excl); PUML_SYM(range_union); PUML_SYM(range_enable);
	PUML_SYM(zbias); PUML_SYM(zsource); PUML_SYM(alpharef); PUML_SYM(fogdelta_mask); PUML_SYM(dither_raw); PUML_SYM(dither_sub);
	PUML_SYM(lodbase0); PUML_SYM(lodbase1); PUML_SYM(bilinear_mask); PUML_SYM(tmu_config);
#undef PUML_SYM
	g.symbol(PRGN_STATS, offsetof(thread_stats_block, stipple_count), 4, "stipple_count");
	g.symbol(PRGN_STATS, offsetof(thread_stats_block, zfunc_fail), 4, "zfunc_fail");
	g.symbol(PRGN_STATS, offsetof(thread_stats_block, chroma_fail), 4, "chroma_fail");
	g.symbol(PRGN_STATS, offsetof(thread_stats_block, afunc_fail), 4, "afunc_fail");

	auto k = [] (s32 v) { return pemit::k(v); };
	auto scan = [&e] (size_t off) { return e.ld(PRGN_SCAN, pemit::k(0), u32(off), puml::SZ_U32); };
	// byte-valued scanline fields (colour lanes, key and range limits, alpharef): their low byte, so their range is known
	auto scanb = [&e] (size_t off) { return e.ld(PRGN_SCAN, pemit::k(0), u32(off), puml::SZ_U8); };
#define SCANF(f) offsetof(puml_scan, f)

	// a failing test: count it, then drop the pixel
	auto fail = [&] (int p, size_t stat) {
		g.killif(p, PRGN_STATS, u32(stat));
		e.pfree(p);
	};

	// ---- span prologue -----------------------------------------------------
	pval const K = e.fresh();          // k = x - startx, permanent
	pval const X = e.fresh();          // x, permanent
	g.ldi(K.r, 0xffffffff);

	// the texture iterators: S, T and W of each TMU, doubles accumulated as the C++ does
	bool const tmu_on[2] = { tex0, tex1 };
	int texacc[2][3] = { }, texcur[2][3] = { };
	for (int t = 0; t < 2; t++)
		if (tmu_on[t])
			for (int c = 0; c < 3; c++)
			{
				texacc[t][c] = g.alloc_f();
				texcur[t][c] = g.alloc_f();
				g.fld(texacc[t][c], PRGN_SCAN, -1, u32(SCANF(tex) + 8 * (3 * t + c)), type::F64);
			}

	// values that are constant along the span, loaded once when one TMU is
	// in use (two TMUs need their F registers for the per-pixel work): the
	// texture iterators' X deltas, the perspective LOD's gradients, 0.0 and
	// the S/T scale
	int texdelta[2][3] = { }, texgrad[2][6], texscale[2] = { -1, -1 }, fzero = -1;
	for (auto &row : texgrad)
		for (int &r : row)
			r = -1;
	bool const hoist = tex0 != tex1;
	if (hoist)
	{
		fzero = g.alloc_f();
		g.fldi64(fzero, 0.0);
	}
	for (int t = 0; t < 2; t++)
		if (hoist && tmu_on[t])
		{
			reg_texture_mode const tm(t ? params.texmode1() : params.texmode0());
			for (int c = 0; c < 3; c++)
			{
				texdelta[t][c] = g.alloc_f();
				g.fld(texdelta[t][c], PRGN_SCAN, -1, u32(SCANF(dtex) + 8 * (3 * t + c)), type::F64);
			}
			texscale[t] = g.alloc_f();
			g.fldi64(texscale[t], tm.enable_perspective() ? 256.0 : (1.0 / (1 << 24)));
			if (EXACT_PERSPECTIVE_LOD && tm.enable_perspective())
				for (int n = 0; n < 6; n++)
				{
					texgrad[t][n] = g.alloc_f();
					g.fld(texgrad[t][n], PRGN_TMU, -1, u32(t * sizeof(puml_tmu) + s_tmu_grad[n]), type::F64);
				}
		}

	// chroma range on or off is the same for the whole span: the per-pixel
	// range test runs only under this predicate
	bool const chroma_const = (fbzcp.cc_rgbselect() >= 2) || ((fbzcp.cc_rgbselect() == 1) && !textured);
	int const prange = (fbzmode.enable_chromakey() && !chroma_const) ? e.tst(scan(SCANF(range_enable)), 1) : -1;

	g.pixel();

	// ---- per pixel: what has to advance even for dropped pixels -----------
	g.alui(op::ADD, K.r, K.r, 1);
	g.input(X.r, puml::IN_X);
	if (textured)
	{
		int const d = hoist ? -1 : g.alloc_f();
		for (int t = 0; t < 2; t++)
			if (tmu_on[t])
				for (int c = 0; c < 3; c++)
				{
					g.fmov(texcur[t][c], texacc[t][c], type::F64);
					int delta = texdelta[t][c];
					if (!hoist)
					{
						delta = d;
						g.fld(d, PRGN_SCAN, -1, u32(SCANF(dtex) + 8 * (3 * t + c)), type::F64);
					}
					g.fop(op::FADD, texacc[t][c], texacc[t][c], delta, type::F64);
				}
	}
	g.order();

	// integer iterators at this pixel: start + k * delta (exactly k additions)
	auto iter32 = [&] (size_t start, size_t delta) { return e.add(scan(start), e.mul(scan(delta), e.keep(K))); };
	auto iterw = [&] () {
		pval w = e.ld(PRGN_SCAN, k(0), u32(SCANF(iterw)), puml::SZ_U64);
		pval d = e.ld(PRGN_SCAN, k(0), u32(SCANF(dwdx)), puml::SZ_U64);
		g.alu(op::MUL, d.r, d.r, opnd::i(K.r), type::I64);          // K is a non-negative I32, already zero-extended
		g.alu(op::ADD, w.r, w.r, opnd::i(d.r), type::I64);
		e.drop(d);
		return w;
	};
	auto iterz = [&] () { return iter32(SCANF(iterz), SCANF(dzdx)); };

	// clamped_z
	auto clamped_z = [&] (pval z) {
		if (clamp)
			return e.clamp(e.sar(z, 12), 0, 0xffff);
		pval v = e.shr(z, 12);
		int const p0 = e.cmp(puml::C_EQ, e.keep(v), k(0xfffff));
		int const p1 = e.cmp(puml::C_EQ, e.keep(v), k(0x10000));
		v = e.band(v, 0xffff);
		v = e.sel(p1, k(0xffff), v);
		v = e.sel(p0, k(0), v);
		e.pfree(p0); e.pfree(p1);
		return v;
	};

	// clamped_w (w holds the I64 iterator)
	auto clamped_w = [&] (pval w) {
		int const r = e.reg(w);
		if (clamp)
		{
			g.alui(op::SAR, r, r, 48, type::I64);
			return e.clamp(w, 0, 0xff);                 // I32 operations see s32(iterw >> 48)
		}
		g.alui(op::SHR, r, r, 48, type::I64);
		int const p0 = e.cmp(puml::C_EQ, e.keep(w), k(0xffff));
		int const p1 = e.cmp(puml::C_EQ, e.keep(w), k(0x100));
		pval v = e.band(w, 0xff);
		v = e.sel(p1, k(0xff), v);
		v = e.sel(p0, k(0), v);
		e.pfree(p0); e.pfree(p1);
		return v;
	};

	// compute_wfloat (w holds the I64 iterator)
	auto wfloat = [&] (pval w) {
		pval ex = e.fresh();
		g.emit(op::CLZ, type::I64, opnd::i(ex.r), opnd::i(w.r));
		ex = e.sub(ex, k(16));
		pval sh = e.sub(k(35), e.keep(ex));
		g.alu(op::SAR, w.r, w.r, opnd::i(sh.r), type::I64);
		e.drop(sh);
		g.alui(op::XOR, w.r, w.r, 0x1fff, type::I64);
		pval v = e.add(e.bor(w, e.shl(e.keep(ex), 12)), k(1));
		int const plt = e.cmp(puml::C_LT, e.keep(ex), k(0));
		int const pge = e.cmp(puml::C_GE, ex, k(16));
		v = e.sel(pge, k(0xffff), v);
		v = e.sel(plt, k(0), v);
		e.pfree(plt); e.pfree(pge);
		return v;
	};

	// ---- stipple_test ------------------------------------------------------
	if (fbzmode.enable_stipple())
	{
		g.comment("stipple");
		pval s = scan(SCANF(stipple));
		int p;
		if (fbzmode.stipple_pattern() == 0)
		{
			// rotr(stipple, k + 1): one rotate per pixel so far
			pval n = e.band(e.add(e.keep(K), k(1)), 31);
			pval left = e.op2(op::SHL, e.keep(s), e.sub(k(32), e.keep(n)));
			s = e.bor(e.op2(op::SHR, s, n), left);
			p = e.cmp(puml::C_GE, s, k(0));
		}
		else
		{
			pval idx = e.bor(e.band(e.bxor(e.keep(X), -1), 7), scan(SCANF(stipple_row)));
			int const q = e.tst(e.op2(op::SHR, s, idx), 1);
			p = e.pred();
			g.pnot(p, q);
			e.pfree(q);
		}
		fail(p, offsetof(thread_stats_block, stipple_count));
	}

	// ---- compute_wfloat and compute_depthval ---------------------------------
	bool const need_wfloat = (fbzmode.wbuffer_select() && !fbzmode.depth_float_select()
				&& ((fbzmode.enable_depthbuf() && (fbzmode.depth_function() != 0) && (fbzmode.depth_function() != 7) && (fbzmode.depth_source_compare() == 0)) || (auxwrite && !planes)))
			|| (fog && !fogmode.fog_constant() && (fogmode.fog_zalpha() == 0));
	bool const depth_compares = fbzmode.enable_depthbuf() && (fbzmode.depth_function() != 0) && (fbzmode.depth_function() != 7);
	bool const need_depthval = (depth_compares && (fbzmode.depth_source_compare() == 0))
			|| (auxwrite && !planes);
	pval WF, DV;
	if (need_wfloat)
	{
		g.comment("wfloat");
		WF = wfloat(iterw());
	}
	if (need_depthval)
	{
		g.comment("depthval");
		if (fbzmode.wbuffer_select() && fbzmode.depth_float_select())
		{
			// the float path returns without the depth bias
			pval z = iterz();
			pval ex = e.fresh();
			g.emit(op::CLZ, type::I32, opnd::i(ex.r), opnd::i(z.r));
			ex = e.sub(ex, k(4));
			pval v = e.op2(op::SAR, e.keep(z), e.sub(k(15), e.keep(ex)));
			v = e.add(e.bor(e.bxor(v, 0x1fff), e.shl(ex, 12)), k(1));
			int const p0 = e.tst(e.keep(z), 0xf0000000);           // -> 0x0000
			int const q = e.tst(z, 0x0ffff000);
			int const p1 = e.pred();                               // -> 0xffff
			g.pnot(p1, q);
			e.pfree(q);
			pval other = e.sel(p0, k(0), k(0xffff));
			if (fbzmode.enable_depth_bias())
				other = e.clamp(e.add(other, scan(SCANF(zbias))), 0, 0xffff);
			int const either = e.pred();
			g.pop(op::POR, either, p0, p1);
			DV = e.sel(either, other, v);
			e.pfree(p0); e.pfree(p1); e.pfree(either);
		}
		else
		{
			DV = fbzmode.wbuffer_select() ? e.keep(WF) : clamped_z(iterz());
			if (fbzmode.enable_depth_bias())
				DV = e.clamp(e.add(DV, scan(SCANF(zbias))), 0, 0xffff);
		}
	}

	// ---- depth_test --------------------------------------------------------
	pval XB = e.shl(e.keep(X), 1);     // byte offset of the pixel in the rows
	if (fbzmode.enable_depthbuf())
	{
		g.comment("depth test");
		// fail conditions for depthOP 1-6: <, ==, <=, >, !=, >=
		static puml::cond const failcond[8] = { puml::C_EQ, puml::C_GE, puml::C_NE, puml::C_GT, puml::C_LE, puml::C_EQ, puml::C_LT, puml::C_EQ };
		u32 const func = fbzmode.depth_function();
		if (func != 7)
		{
			pval dst = e.ld(PRGN_DEPTH, e.keep(XB), 0, puml::SZ_U16);
			int p;
			if (func == 0)
				p = e.cmp(puml::C_EQ, e.keep(dst), dst);
			else
			{
				pval src = (fbzmode.depth_source_compare() == 0) ? e.keep(DV) : scan(SCANF(zsource));
				p = e.cmp(failcond[func], src, dst);
			}
			fail(p, offsetof(thread_stats_block, zfunc_fail));
		}
	}

	if (need_depthval && !(auxwrite && !planes))
		e.drop(DV);
	bool const fog_uses_wf = fog && !fogmode.fog_constant() && (fogmode.fog_zalpha() == 0);
	if (need_wfloat && !fog_uses_wf)
		e.drop(WF);

	// ---- texture units ------------------------------------------------------
	// TMU1, then TMU0 with TMU1's result as c_other, as rasterizer() does;
	// the texel's lanes are all 0-255 (texels, clamped combines, the config)
	pval T[4];
	if (textured)
	{
		puml::builder::regmark const vmark = g.mark();
		reg_texture_mode const texmode0(tex0 ? params.texmode0() : reg_texture_mode(0));
		reg_texture_mode const texmode1(tex1 ? params.texmode1() : reg_texture_mode(0));
		auto unit = [&] (int t, reg_texture_mode const texmode) {
			tmu_gen tg;
			tg.texmode = texmode;
			tg.index = t;
			tg.ram = t ? PRGN_TEX1RAM : PRGN_TEX0RAM;
			tg.lut = t ? PRGN_TEX1LUT : PRGN_TEX0LUT;
			tg.lodbase = u32(t ? SCANF(lodbase1) : SCANF(lodbase0));
			tg.dither_raw = u32(SCANF(dither_raw));
			tg.bilinear_mask = u32(SCANF(bilinear_mask));
			tg.s = texcur[t][0];
			tg.t = texcur[t][1];
			tg.w = texcur[t][2];
			tg.x = X.r;
			for (int n = 0; n < 6; n++)
				tg.grad[n] = texgrad[t][n];
			tg.fzero = fzero;
			tg.fscale = texscale[t];
			return tg;
		};
		int texel = -1;                // a V register; -1 is zero
		int const lod = e.alloc();
		if (tex1)
		{
			g.comment("tmu1: fetch_texel, combine_texture");
			tmu_gen const tg = unit(1, texmode1);
			g.ld(lod, PRGN_SCAN, -1, tg.lodbase, puml::SZ_U32);
			int const t1 = g.alloc_v();
			gen_fetch_texel(g, e, tg, lod, t1);
			texel = (generic & rasterizer_params::GENERIC_TEX1_IDENTITY) ? t1 : gen_combine_texture(g, e, tg, t1, -1, lod);
		}
		if (tex0)
		{
			if (!texmode0.seq_8_downld())
			{
				g.comment("tmu0: fetch_texel, combine_texture");
				tmu_gen const tg = unit(0, texmode0);
				g.ld(lod, PRGN_SCAN, -1, tg.lodbase, puml::SZ_U32);
				int const t0 = g.alloc_v();
				gen_fetch_texel(g, e, tg, lod, t0);
				texel = (generic & rasterizer_params::GENERIC_TEX0_IDENTITY) ? t0 : gen_combine_texture(g, e, tg, t0, texel, lod);
			}
			else
			{
				// TMU0 sends its configuration instead of a texel
				g.comment("tmu0: configuration");
				texel = g.alloc_v();
				g.ld(lod, PRGN_SCAN, -1, u32(SCANF(tmu_config)), puml::SZ_U32);
				g.cunpack(texel, lod);
			}
		}
		ifree(e, lod);
		for (int n = 0; n < 4; n++)
		{
			if (texel < 0)
				T[n] = k(0);
			else
			{
				// lanes are 0-255: unpacked bytes, or combine_texture's clamped result
				T[n] = pemit::ranged(e.fresh(), 0, 0xff);
				g.vextract(T[n].r, texel, n);
			}
		}
		g.release(vmark);
	}
	else
		for (int n = 0; n < 4; n++)
			T[n] = k(0);

	// ---- clamped_argb, one lane at a time, cached ----------------------------
	pval lane_cache[4];
	bool cached[4] = { false, false, false, false };
	auto iterated = [&] (int n) {
		if (!cached[n])
		{
			pval v = e.shr(iter32(SCANF(iter) + 4 * n, SCANF(diter) + 4 * n), 20);
			if (clamp)
				v = e.op2(op::MINS, v, k(0xff));            // v >= 0 after the logical shift
			else
			{
				int const p0 = e.cmp(puml::C_EQ, e.keep(v), k(0xfff));
				int const p1 = e.cmp(puml::C_EQ, e.keep(v), k(0x100));
				v = e.band(v, 0xff);
				v = e.sel(p0, k(0), v);
				v = e.sel(p1, k(0xff), v);
				e.pfree(p0); e.pfree(p1);
			}
			lane_cache[n] = v;
			cached[n] = true;
		}
		return e.keep(lane_cache[n]);
	};
	auto uncache = [&] (int n) { if (cached[n]) { e.drop(lane_cache[n]); cached[n] = false; } };

	// c_other RGB for lane n (1-3)
	auto other_rgb = [&] (int n) {
		switch (fbzcp.cc_rgbselect())
		{
		case 0: return iterated(n);
		case 1: return e.keep(T[n]);
		case 2: return scanb(SCANF(color1) + 4 * n);
		default: return k(0);
		}
	};

	// ---- chroma_key_test ---------------------------------------------------
	pval O[4];
	bool have_o = false;
	if (fbzmode.enable_chromakey() && chroma_const)
	{
		g.comment("chroma key (span constant)");
		fail(e.tst(scan(SCANF(chroma_const)), 1), offsetof(thread_stats_block, chroma_fail));
	}
	else if (fbzmode.enable_chromakey())
	{
		g.comment("chroma key");
		for (int n = 1; n < 4; n++)
			O[n] = other_rgb(n);
		have_o = true;

		// the colour as to_rgba() sees it (texels are masked; the other sources are 0-255)
		pval CM[4];
		for (int n = 1; n < 4; n++)
			CM[n] = (fbzcp.cc_rgbselect() == 1) ? e.band(e.keep(O[n]), 0xff) : e.keep(O[n]);

		// non-range: the colour equals the key
		pval rgb = e.bor(e.bor(e.shl(e.keep(CM[1]), 16), e.shl(e.keep(CM[2]), 8)), e.keep(CM[3]));
		int const pkey = e.cmp(puml::C_EQ, rgb, scan(SCANF(chromakey24)));

		// range (only while the span has it on): results built as chroma_key_test does, blue first
		int const pne = e.pred();
		g.if_(prange);
		{
			pval res = k(0);
			for (int n = 3; n >= 1; n--)
			{
				int const pl = e.cmp(puml::C_GE, e.keep(CM[n]), scanb(SCANF(key) + 4 * n));
				int const ph = e.cmp(puml::C_LE, CM[n], scanb(SCANF(range_hi) + 4 * n));
				g.pop(op::PAND, pl, pl, ph);
				e.pfree(ph);
				pval in = e.fresh();
				g.cset(in.r, pl);
				e.pfree(pl);
				if (n != 3)
					res = e.shl(res, 1);
				res = e.bor(res, in);
				res = e.op2(op::XOR, res, scan(SCANF(range_excl) + 4 * n));
			}
			int const pany = e.cmp(puml::C_NE, e.keep(res), k(0));
			int const pall = e.cmp(puml::C_EQ, res, k(7));
			int const pun = e.tst(scan(SCANF(range_union)), 1);
			g.emit(op::SEL, type::P, opnd::p(pne), opnd::p(pun), opnd::p(pany), opnd::p(pall));
			e.pfree(pany); e.pfree(pall); e.pfree(pun);
		}
		g.else_();
		g.pop(op::POR, pne, pkey, pkey);
		g.endif();
		e.pfree(pkey);
		fail(pne, offsetof(thread_stats_block, chroma_fail));
	}

	// ---- the alpha lane of combine_color -----------------------------------
	// a_other, a_local and the texel alpha also feed the RGB lanes' blend factors
	bool const need_alpha = alphamode.alphatest() || blend || (auxwrite && planes);
	bool const need_ao = fbzmode.enable_alpha_mask()
			|| (need_alpha && (!fbzcp.cca_zero_other() || (fbzcp.cca_mselect() == 2)))
			|| (rgbwrite && (fbzcp.cc_mselect() == 2));
	bool const need_al = (need_alpha && (fbzcp.cca_sub_clocal() || (fbzcp.cca_mselect() == 1) || (fbzcp.cca_mselect() == 3) || fbzcp.cca_add_aclocal()))
			|| (rgbwrite && ((fbzcp.cc_mselect() == 3) || (fbzcp.cc_add_aclocal() == 2)));
	pval AO = k(0), AL = k(0);
	if (need_ao)
		switch (fbzcp.cc_aselect())
		{
		case 0: AO = iterated(0); break;
		case 1: AO = e.keep(T[0]); break;
		case 2: AO = scanb(SCANF(color1) + 0); break;
		default: AO = k(0); break;
		}

	// alpha_mask_test
	if (fbzmode.enable_alpha_mask())
	{
		int const q = e.tst(e.keep(AO), 1);
		int const p = e.pred();
		g.pnot(p, q);
		e.pfree(q);
		fail(p, offsetof(thread_stats_block, afunc_fail));
	}

	if (need_al)
		switch (fbzcp.cca_localselect())
		{
		default:
		case 0: AL = iterated(0); break;
		case 1: AL = scanb(SCANF(color0) + 0); break;
		case 2: AL = e.band(e.shr(clamped_z(iterz()), 8), 0xff); break;
		case 3: AL = e.band(clamped_w(iterw()), 0xff); break;
		}
	uncache(0);

	pval A;
	if (need_alpha)
	{
		pval bc = fbzcp.cca_zero_other() ? k(0) : e.keep(AO);
		if (fbzcp.cca_sub_clocal())
			bc = e.sub(bc, e.keep(AL));
		pval f;
		switch (fbzcp.cca_mselect())
		{
		default:
		case 0: f = k(0); break;
		case 1:
		case 3: f = e.keep(AL); break;
		case 2: f = e.keep(AO); break;
		case 4: f = e.keep(T[0]); break;
		}
		if (!fbzcp.cca_reverse_blend())
			f = e.bxor(f, 0xff);
		f = e.add(f, k(1));
		pval addv = fbzcp.cca_add_aclocal() ? e.keep(AL) : k(0);
		A = e.clamp(e.add(e.scale8(bc, f), addv), 0, 0xff);
		if (fbzcp.cca_invert_output())
			A = e.bxor(A, 0xff);
	}

	// ---- alpha_test --------------------------------------------------------
	if (alphamode.alphatest())
	{
		g.comment("alpha test");
		// fail conditions for alphaOP 1-6, unsigned
		static puml::cond const failcond[8] = { puml::C_EQ, puml::C_GEU, puml::C_NE, puml::C_GTU, puml::C_LEU, puml::C_EQ, puml::C_LTU, puml::C_EQ };
		u32 const func = alphamode.alphafunction();
		if (func != 7)
		{
			int const p = (func == 0) ? e.cmp(puml::C_EQ, e.keep(A), e.keep(A)) : e.cmp(failcond[func], e.keep(A), scanb(SCANF(alpharef)));
			fail(p, offsetof(thread_stats_block, afunc_fail));
		}
	}

	// ---- per-pixel fog blend factor (apply_fogging) ---------------------------
	pval FB;           // s16(fogblend + 1)
	if (fog && !fogmode.fog_constant())
	{
		g.comment("fog factor");
		pval fb;
		switch (fogmode.fog_zalpha())
		{
		case 0:
		{
			pval fd = e.keep(WF);
			if (fbzmode.enable_depth_bias())
				fd = e.clamp(e.add(fd, scan(SCANF(zbias))), 0, 0xffff);
			pval idx = e.shr(e.keep(fd), 10);
			pval delta = e.ld(PRGN_FOG, e.keep(idx), 64, puml::SZ_U8);
			pval dv = e.mul(e.op2(op::AND, e.keep(delta), scan(SCANF(fogdelta_mask))), e.band(e.shr(fd, 2), 0xff));
			if (fogmode.fog_zones())
			{
				int const p = e.tst(e.keep(delta), 2);
				pval neg = e.sub(k(0), e.keep(dv));
				dv = e.sel(p, neg, dv);
				e.pfree(p);
			}
			e.drop(delta);
			dv = e.sar(dv, 6);
			if (fogmode.fog_dither())
				dv = e.add(dv, e.band(e.op2(op::SHR, scan(SCANF(dither_raw)), e.shl(e.band(e.keep(X), 3), 3)), 0xff));
			dv = e.sar(dv, 4);
			fb = e.add(e.ld(PRGN_FOG, idx, 0, puml::SZ_U8), dv);
			break;
		}
		case 1:     // iterated A: get_a() of the raw iterator, as the C++ does
			fb = e.band(iter32(SCANF(iter), SCANF(diter)), 0xff);
			break;
		case 2:
			fb = e.sar(clamped_z(iterz()), 8);
			break;
		default:
			fb = clamped_w(iterw());
			break;
		}
		if (fog_uses_wf)
			e.drop(WF);
		FB = e.add(fb, k(1));
		int const r = e.reg(FB);
		g.emit(op::SEXT, type::I32, opnd::i(r), opnd::i(r), opnd(), opnd(), 16);
	}

	// ---- alpha_blend inputs ------------------------------------------------
	pval ENTRY, DA, DITH, SA;
	if (blend)
	{
		g.comment("blend inputs");
		ENTRY = e.ld(PRGN_RGB565, e.shl(e.ld(PRGN_DEST, e.keep(XB), 0, puml::SZ_U16), 2), 0, puml::SZ_U32);
		DA = planes ? e.ld(PRGN_DEPTH, e.keep(XB), 0, puml::SZ_U16) : k(0xff);
		if (fbzmode.alpha_dither_subtract())
			DITH = e.band(e.op2(op::SHR, scan(SCANF(dither_sub)), e.shl(e.band(e.keep(X), 3), 3)), 0xff);
		else
			DITH = k(0);
		SA = e.keep(A);
	}

	// one alpha_blend scale factor for a lane; other is the colour it pairs with
	auto blend_scale = [&] (u32 mode, pval &dstcol, pval &color, pval *prefog, bool is_src) {
		switch (mode)
		{
		default:
		case 0: return k(0);
		case 1: return e.add(e.keep(SA), k(1));
		case 2: return e.add(e.keep(is_src ? dstcol : color), k(1));
		case 3: return e.add(e.keep(DA), k(1));
		case 4: return k(256);
		case 5: return e.sub(k(0x100), e.keep(SA));
		case 6: return e.sub(k(0x100), e.keep(is_src ? dstcol : color));
		case 7: return e.sub(k(0x100), e.keep(DA));
		case 15:
			if (is_src)
				return e.add(e.mins(e.keep(SA), e.sub(k(0x100), e.keep(DA))), k(1));       // ASATURATE
			return e.add(*prefog, k(1));                                                        // A_COLORBEFOREFOG
		}
	};

	// ---- RGB lanes: combine_color, apply_fogging, alpha_blend, dithered write --
	pval PIX = k(0);
	pval DROW;
	int poverride = -1;
	if (rgbwrite)
	{
		DROW = e.shl(e.band(e.keep(X), 3), 9);
		bool const need_l = fbzcp.cc_sub_clocal() || (fbzcp.cc_mselect() == 1) || (fbzcp.cc_add_aclocal() == 1);
		if (fbzcp.cc_localselect_override() && need_l)
			poverride = e.tst(e.keep(T[0]), 0x80);
	}
	// the blend factor, when it's the same for the three lanes
	bool const shared_factor = (fbzcp.cc_mselect() != 1) && (fbzcp.cc_mselect() != 5);
	pval FS = k(0);
	if (rgbwrite && shared_factor)
	{
		switch (fbzcp.cc_mselect())
		{
		default:
		case 0: FS = k(0); break;
		case 2: FS = e.keep(AO); break;
		case 3: FS = e.keep(AL); break;
		case 4: FS = e.keep(T[0]); break;
		}
		if (!fbzcp.cc_reverse_blend())
			FS = e.bxor(FS, 0xff);
		FS = e.add(FS, k(1));
	}
	for (int n = 1; rgbwrite && (n < 4); n++)
	{
		g.comment(std::string("lane ") + "ARGB"[n]);
		bool const need_l = fbzcp.cc_sub_clocal() || (fbzcp.cc_mselect() == 1) || (fbzcp.cc_add_aclocal() == 1);
		pval o = have_o ? O[n] : fbzcp.cc_zero_other() ? k(0) : other_rgb(n);
		pval l = k(0);
		if (need_l)
		{
			if (!fbzcp.cc_localselect_override())
				l = fbzcp.cc_localselect() ? scanb(SCANF(color0) + 4 * n) : iterated(n);
			else
			{
				pval c0 = scanb(SCANF(color0) + 4 * n);
				l = e.sel(poverride, c0, iterated(n));
			}
		}
		uncache(n);

		pval bc = fbzcp.cc_zero_other() ? (e.drop(o), k(0)) : o;
		if (fbzcp.cc_sub_clocal())
			bc = e.sub(bc, e.keep(l));
		pval f;
		if (shared_factor)
			f = e.keep(FS);
		else
		{
			f = (fbzcp.cc_mselect() == 1) ? e.keep(l) : e.keep(T[n]);
			if (!fbzcp.cc_reverse_blend())
				f = e.bxor(f, 0xff);
			f = e.add(f, k(1));
		}
		pval addv;
		switch (fbzcp.cc_add_aclocal())
		{
		case 1: addv = e.keep(l); break;
		case 2: addv = e.keep(AL); break;
		default: addv = k(0); break;
		}
		e.drop(l);
		e.drop(T[n]);
		T[n] = k(0);
		pval c = e.clamp(e.add(e.scale8(bc, f), addv), 0, 0xff);
		if (fbzcp.cc_invert_output())
			c = e.bxor(c, 0xff);

		// apply_fogging
		pval prefog;
		bool const need_prefog = blend && (alphamode.dstrgbblend() == 15);
		if (need_prefog)
			prefog = e.keep(c);
		if (fog)
		{
			pval fc = scanb(SCANF(fogcolor) + 4 * n);
			if (!fogmode.fog_constant())
			{
				if (fogmode.fog_add())
				{
					e.drop(fc);
					fc = k(0);
				}
				if (!fogmode.fog_mult())
					fc = e.sub(fc, e.keep(c));
				fc = e.clamp(e.sar(e.mul(fc, e.keep(FB)), 8), 0, 0xff);
			}
			if (fogmode.fog_mult() == 0)
				c = e.clamp(e.add(fc, c), 0, 0xff);
			else
			{
				e.drop(c);
				c = fc;
			}
		}

		// alpha_blend
		if (blend)
		{
			pval d = (n == 1) ? e.band(e.shr(e.keep(ENTRY), 16), 0xff) : (n == 2) ? e.band(e.shr(e.keep(ENTRY), 8), 0xff) : e.band(e.keep(ENTRY), 0xff);
			d = e.add(d, (n == 2) ? e.shr(e.keep(DITH), 1) : e.keep(DITH));
			pval s = blend_scale(alphamode.srcrgbblend(), d, c, nullptr, true);
			pval ds = blend_scale(alphamode.dstrgbblend(), d, c, &prefog, false);
			if ((ds.k && ds.c == 0) || (d.k && d.c == 0))
			{
				e.drop(ds);
				e.drop(d);
				c = e.clamp(e.scale8(c, s), 0, 0xff);
			}
			else if ((s.k && s.c == 0) || (c.k && c.c == 0))
			{
				e.drop(s);
				e.drop(c);
				c = e.clamp(e.scale8(d, ds), 0, 0xff);
			}
			else
				c = e.clamp(e.sar(e.add(e.mul(c, s), e.mul(d, ds)), 8), 0, 0xff);
		}
		else if (need_prefog)
			e.drop(prefog);

		// write_pixel: this lane of dither.pixel()
		pval t = e.ld(PRGN_DITHER, e.add(c, e.keep(DROW)), (n == 2) ? 256 : 0, puml::SZ_U8);
		PIX = e.bor(PIX, e.shl(t, (n == 1) ? 11 : (n == 2) ? 5 : 0));
	}
	for (int n = 1; n < 4; n++)
		if (have_o && !rgbwrite)
			e.drop(O[n]);
	if (poverride >= 0)
		e.pfree(poverride);
	for (int n = 0; n < 4; n++)
		e.drop(T[n]);
	e.drop(FS);
	e.drop(AO);
	e.drop(AL);

	// ---- write_pixel -------------------------------------------------------
	g.comment("write");
	if (rgbwrite)
		e.st(PRGN_DEST, e.keep(XB), 0, PIX, puml::SZ_U16);
	if (auxwrite)
	{
		if (!planes)
			e.st(PRGN_DEPTH, e.keep(XB), 0, e.keep(DV), puml::SZ_U16);
		else
		{
			// the alpha lane of alpha_blend (fog leaves alpha alone)
			pval a = e.keep(A);
			if (blend)
			{
				pval da = e.keep(DA);
				s32 const ss = (alphamode.srcalphablend() == 4) ? 256 : 0;
				s32 const ds = (alphamode.dstalphablend() == 4) ? 256 : 0;
				a = e.clamp(e.sar(e.add(e.mul(a, k(ss)), e.mul(da, k(ds))), 8), 0, 0xff);
			}
			e.st(PRGN_DEPTH, e.keep(XB), 0, a, puml::SZ_U16);
		}
	}
#undef SCANF

	return !e.overflow && !g.overflow();
}

} // namespace voodoo
