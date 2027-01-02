// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
/******************************************************************************


    SGI/Nintendo Reality Display Texture Fetch Unit (TF)
    -------------------

    by Ryan Holtz
    based on initial C code by Ville Linde
    contains additional improvements from angrylion, Ziggy, Gonetz and Orkin


******************************************************************************/

#include "emu.h"
#include "rdptpipe.h"
#include "n64.h"
#include "n64_v.h"
#include "video/rgbutil.h"

#include <algorithm>

void n64_texture_pipe_t::init_internal_state()
{
	for(int32_t i = 0; i < 0x10000; i++)
	{
		m_expand_16to32_table[i] = color_t((i & 1) ? 0xff : 0x00, m_rdp.m_replicated_rgba[(i >> 11) & 0x1f], m_rdp.m_replicated_rgba[(i >>  6) & 0x1f], m_rdp.m_replicated_rgba[(i >>  1) & 0x1f]);
	}

	for(uint32_t i = 0; i < 0x80000; i++)
	{
		if (i & 0x40000)
		{
			m_lod_lookup[i] = 0x7fff;
		}
		else if (i & 0x20000)
		{
			m_lod_lookup[i] = 0x8000;
		}
		else
		{
			if ((i & 0x18000) == 0x8000)
			{
				m_lod_lookup[i] = 0x7fff;
			}
			else if ((i & 0x18000) == 0x10000)
			{
				m_lod_lookup[i] = 0x8000;
			}
			else
			{
				m_lod_lookup[i] = i & 0xffff;
			}
		}
	}
}

/*****************************************************************************/

////////////////////////
// COORDINATES
////////////////////////

n64_texture_pipe_t::texcoord n64_texture_pipe_t::divide(int32_t s, int32_t t, int32_t w, const rdp_poly_state& object) const
{
	texcoord result;
	if (object.m_other_modes.persp_tex_en)
	{
		m_rdp.tc_div(s >> 16, t >> 16, w >> 16, &result.s, &result.t);
	}
	else
	{
		m_rdp.tc_div_no_perspective(s >> 16, t >> 16, w >> 16, &result.s, &result.t);
	}
	return result;
}

// The tile's shift.  To the left, the result keeps 16 bits with a sign
inline int32_t n64_texture_pipe_t::shift(int32_t coord, const n64_tile_axis_t& axis)
{
	return (axis.shift < 11) ? (int16_t(coord) >> axis.shift) : int16_t(coord << (16 - axis.shift));
}

inline n64_texture_pipe_t::place n64_texture_pipe_t::find(int32_t coord, const n64_tile_axis_t& axis)
{
	coord = shift(coord, axis);
	const bool beyond = (coord >> 3) >= axis.hi;
	coord -= axis.lo << 3;

	place result{ coord >> 5, coord & 0x1f, 1 };
	if (axis.clamp)
	{
		if (beyond)
		{
			result.number = ((axis.hi >> 2) - (axis.lo >> 2)) & 0x3ff;
			result.frac = 0;
		}
		else if (coord < 0)
		{
			result.number = 0;
			result.frac = 0;
		}
	}
	if (axis.mask)
	{
		const int32_t last = (1 << axis.mask) - 1;
		if (axis.mirror)
		{
			// the texel is repeated where the direction changes
			const int32_t back = BIT(result.number, axis.mask);
			result.number = (result.number ^ -back) & last;
			result.step = (((result.number - back) & last) == last) ? 0 : (1 - (back << 1));
		}
		else
		{
			result.number &= last;
			if (result.number == last)
			{
				result.step = -last;
			}
		}
	}
	result.number &= 0x3ff;
	return result;
}

/*****************************************************************************/

////////////////////////
// LEVEL OF DETAIL
////////////////////////

int32_t n64_texture_pipe_t::lod_distance(int32_t distance, const texcoord& from, const texcoord& to)
{
	// what doesn't fit or has a W of 0 or less is far away
	if ((from.s | from.t | to.s | to.t) & 0x60000)
	{
		return 0x4000;
	}

	const int32_t step_s = SIGN17(to.s & 0x1ffff) - SIGN17(from.s & 0x1ffff);
	const int32_t step_t = SIGN17(to.t & 0x1ffff) - SIGN17(from.t & 0x1ffff);
	distance = std::max({ distance, (step_s < 0) ? ~step_s : step_s, (step_t < 0) ? ~step_t : step_t });
	return std::min(distance, 0x4000);
}

n64_texture_pipe_t::lod_result n64_texture_pipe_t::lod_choose(int32_t distance, uint32_t prim_tile, const rdp_poly_state& object)
{
	const other_modes_t& modes = object.m_other_modes;
	const int32_t max_level = object.m_misc_state.m_max_level;
	const bool far = distance >= 0x4000;
	const bool magnify = distance < 32;

	int32_t level = 0;
	for (uint32_t texels = (distance >> 5) & 0xff; texels > 1; texels >>= 1)
	{
		level++;
	}
	const bool distant = (distance >= 0x2000) || (level >= max_level);

	lod_result result;
	if (far)
	{
		result.fraction = 0xff;
	}
	else if (!modes.sharpen_tex_en && !modes.detail_tex_en)
	{
		result.fraction = distant ? 0xff : magnify ? 0 : (((distance << 3) >> level) & 0xff);
	}
	else if (magnify)
	{
		// sharpen makes it negative
		result.fraction = (std::max<int32_t>(distance, object.m_misc_state.m_min_level) << 3) | (modes.sharpen_tex_en ? 0x100 : 0);
	}
	else
	{
		result.fraction = ((distance << 3) >> level) & 0xff;
	}

	if (!modes.tex_lod_en)
	{
		result.tile[0] = prim_tile;
		result.tile[1] = (prim_tile + 1) & 7;
		return result;
	}

	if (distant)
	{
		level = max_level;
	}
	if (modes.detail_tex_en) // Beetle Adventure Racing, World Driver Championship (ingame_, NFL Blitz 2001, Pilotwings
	{
		result.tile[0] = (prim_tile + level + (magnify ? 0 : 1)) & 7;
		result.tile[1] = (prim_tile + level + ((distant || magnify) ? 1 : 2)) & 7;
	}
	else
	{
		// both the same: World Driver Championship, Stunt Race 64, Beetle Adventure Racing
		const bool same = distant || (magnify && !modes.sharpen_tex_en);
		result.tile[0] = (prim_tile + level) & 7;
		result.tile[1] = (prim_tile + level + (same ? 0 : 1)) & 7;
	}
	return result;
}

/*****************************************************************************/

////////////////////////
// TEXTURE MEMORY
////////////////////////

// In odd lines, the two halves of each 64 bits are swapped

inline uint8_t n64_texture_pipe_t::nibble(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask)
{
	const uint32_t address = (((((tile.line * t + tile.tmem) << 4) + s) >> 1) ^ ((t & 1) << 2)) & mask;
	const uint8_t data = tmem[address ^ BYTE_ADDR_XOR];
	return (s & 1) ? (data & 0xf) : (data >> 4);
}

inline uint8_t n64_texture_pipe_t::byte(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask)
{
	const uint32_t address = ((((tile.line * t + tile.tmem) << 3) + s) ^ ((t & 1) << 2)) & mask;
	return tmem[address ^ BYTE_ADDR_XOR];
}

inline uint16_t n64_texture_pipe_t::word(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask)
{
	const uint32_t address = ((((tile.line * t + tile.tmem) << 2) + s) ^ ((t & 1) << 1)) & mask;
	return reinterpret_cast<const uint16_t*>(tmem)[address ^ WORD_ADDR_XOR];
}

// Every format works in every size.  Only RGBA takes 32 bits for a 32-bit texel, the others read 16
void n64_texture_pipe_t::fetch(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t) const
{
	const uint8_t* const tmem = object.m_tmem;
	switch (tile.size)
	{
		case PIXEL_SIZE_4BIT:
		{
			const uint8_t c = nibble(tmem, tile, s, t, 0xfff);
			if (tile.format == FORMAT_IA)
			{
				const uint8_t i = ((c & 0xe) << 4) | ((c & 0xe) << 1) | (c >> 2);
				out.set((c & 1) * 0xff, i, i, i);
			}
			else
			{
				out.set_all((tile.format == FORMAT_CI) ? ((tile.palette << 4) | c) : (c * 0x11));
			}
			break;
		}

		case PIXEL_SIZE_8BIT:
		{
			const uint8_t c = byte(tmem, tile, s, t, 0xfff);
			if (tile.format == FORMAT_IA)
			{
				const uint8_t i = (c >> 4) * 0x11;
				out.set((c & 0xf) * 0x11, i, i, i);
			}
			else
			{
				out.set_all(c);
			}
			break;
		}

		default:
			if (tile.format == FORMAT_RGBA)
			{
				if (tile.size == PIXEL_SIZE_32BIT)
				{
					const uint16_t rg = word(tmem, tile, s, t, 0x3ff);
					const uint16_t ba = word(tmem + 0x800, tile, s, t, 0x3ff);
					out.set(ba & 0xff, rg >> 8, rg & 0xff, ba >> 8);
				}
				else
				{
					out.set(m_expand_16to32_table[word(tmem, tile, s, t, 0x7ff)]);
				}
			}
			else
			{
				const uint16_t c = word(tmem, tile, s, t, 0x7ff);
				if ((tile.format == FORMAT_IA) && (tile.size == PIXEL_SIZE_16BIT))
				{
					out.set(c & 0xff, c >> 8, c >> 8, c >> 8);
				}
				else
				{
					out.set(c & 0xff, c >> 8, c & 0xff, c >> 8);
				}
			}
			break;
	}
}

// U and V are red and green, with a sign; Y is blue and alpha.  across: how much further to the side U and V are than s
void n64_texture_pipe_t::fetch_yuv(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t, int32_t across) const
{
	const uint8_t* const tmem = object.m_tmem;
	if (tile.size < PIXEL_SIZE_16BIT)
	{
		uint8_t c = byte(tmem, tile, s + across, t, 0x7ff);
		if (tile.size == PIXEL_SIZE_4BIT)
		{
			c = (c >> 4) * 0x11;
		}
		out.set(c, c - 0x80, c - 0x80, c);
		return;
	}

	const uint16_t* const words = reinterpret_cast<const uint16_t*>(tmem);
	const uint32_t line = (tile.line * t + tile.tmem) << 3;
	const uint32_t swap = (t & 1) << 1;
	const uint16_t uv = words[((((line + s + across) >> 1) ^ swap) & 0x3ff) ^ WORD_ADDR_XOR];
	const uint8_t y = byte(tmem + 0x800, tile, s, t, 0x7ff);
	uint8_t a = y;
	if ((tile.size == PIXEL_SIZE_32BIT) && !(s & 1))
	{
		const uint16_t pair = words[(0x400 | ((((line + s) >> 1) ^ swap) & 0x3ff)) ^ WORD_ADDR_XOR];
		a = ((pair >> 8) & 0xf) | (pair & 0xf0);
	}
	out.set(a, (uv >> 8) - 0x80, (uv & 0xff) - 0x80, y);
}

// With a palette, texels come from the lower half only.  TMEM holds each colour four times, and each of the four texels
// takes a copy of its own.
void n64_texture_pipe_t::fetch_tlut(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t copy) const
{
	const uint8_t* const tmem = object.m_tmem;
	uint32_t index;
	if (tile.format == FORMAT_YUV)
	{
		index = byte(tmem, tile, s, t, 0x7ff);
		if (tile.size == PIXEL_SIZE_4BIT)
		{
			index = (tile.palette << 4) | (index >> 4);
		}
	}
	else
	{
		switch (tile.size)
		{
			case PIXEL_SIZE_4BIT: index = (tile.palette << 4) | nibble(tmem, tile, s, t, 0x7ff); break;
			case PIXEL_SIZE_8BIT: index = byte(tmem, tile, s, t, 0x7ff); break;
			default:              index = word(tmem, tile, s, t, 0x3ff) >> 8; break;
		}
	}

	const uint16_t c = reinterpret_cast<const uint16_t*>(tmem)[(0x400 | (index << 2) | copy) ^ WORD_ADDR_XOR];
	if (object.m_other_modes.tlut_type)
	{
		out.set(c & 0xff, c >> 8, c >> 8, c >> 8);
	}
	else
	{
		out.set(m_expand_16to32_table[c]);
	}
}

/*****************************************************************************/

////////////////////////
// FILTER
////////////////////////

void n64_texture_pipe_t::convert(color_t& out, int32_t u, int32_t v, int32_t y, const rdp_poly_state& object)
{
	const int32_t* const k = object.m_convert;
	out.set(y,
			y + ((k[0] * v + 0x80) >> 8),
			y + ((k[1] * u + k[2] * v + 0x80) >> 8),
			y + ((k[3] * u + 0x80) >> 8));
	out.and_imm(0x1ff);
}

void n64_texture_pipe_t::cycle(color_t& out, const color_t* prev, const texcoord& st, uint32_t tilenum, bool lerp, const rdp_poly_state& object) const
{
	const other_modes_t& modes = object.m_other_modes;
	const n64_tile_t& tile = object.m_tiles[tilenum];

	place s = find(m_lod_lookup[st.s & 0x7ffff], tile.s);
	place t = find(m_lod_lookup[st.t & 0x7ffff], tile.t);

	// only eight bits of T reach TMEM.  The line below can be line 256, but the way back to the first one has to fit.
	if (t.step < -1)
	{
		t.step = -(t.number & 0xff);
	}
	t.number &= 0xff;

	const bool center = modes.mid_texel && (t.frac == 0x10);
	if (prev || !lerp || center || (tile.format == FORMAT_YUV))
	{
		cycle_general(out, prev, s, t, tile, lerp, object);
		return;
	}

	if (!modes.sample_type && !modes.en_tlut)
	{
		fetch(out, object, tile, s.number, t.number);
		return;
	}

	// Three texels: the two beside the one at S and T, and either that or the one across from it
	const bool upper = (s.frac + t.frac) >= 0x20;
	rgbaint_t base, across, down;
	if (modes.en_tlut)
	{
		const int32_t step_s = modes.sample_type ? s.step : 0;
		const int32_t step_t = modes.sample_type ? t.step : 0;
		if (upper)
		{
			fetch_tlut(base, object, tile, s.number + step_s, t.number + step_t, 0);
			fetch_tlut(down, object, tile, s.number + step_s, t.number, 2);
			fetch_tlut(across, object, tile, s.number, t.number + step_t, 1);
		}
		else
		{
			fetch_tlut(base, object, tile, s.number, t.number, 0);
			fetch_tlut(across, object, tile, s.number + step_s, t.number, 1);
			fetch_tlut(down, object, tile, s.number, t.number + step_t, 2);
		}
	}
	else if (upper)
	{
		fetch(base, object, tile, s.number + s.step, t.number + t.step);
		fetch(down, object, tile, s.number + s.step, t.number);
		fetch(across, object, tile, s.number, t.number + t.step);
	}
	else
	{
		fetch(base, object, tile, s.number, t.number);
		fetch(across, object, tile, s.number + s.step, t.number);
		fetch(down, object, tile, s.number, t.number + t.step);
	}

	across.sub(base);
	across.mul_imm(upper ? (0x20 - s.frac) : s.frac);
	down.sub(base);
	down.mul_imm(upper ? (0x20 - t.frac) : t.frac);
	out.set(across);
	out.add(down);
	out.add_imm(0x10);
	out.sra_imm(5);
	out.add(base);
}

// What is rare: YUV, whose U and V have a grid of half the width, the middle of four texels, and convert_one
void n64_texture_pipe_t::cycle_general(color_t& out, const color_t* prev, const place& ps, const place& pt, const n64_tile_t& tile, bool lerp, const rdp_poly_state& object) const
{
	const other_modes_t& modes = object.m_other_modes;
	const bool yuv = tile.format == FORMAT_YUV;

	rgbaint_t before;
	if (prev)
	{
		before.set(*prev);
		before.sign_extend(0x100, ~0x1ff);
	}

	if (!modes.sample_type && !modes.en_tlut)
	{
		if (!prev)
		{
			if (yuv)
			{
				fetch_yuv(before, object, tile, ps.number, pt.number, 0);
			}
			else
			{
				fetch(before, object, tile, ps.number, pt.number);
			}
		}
		if (!lerp)
		{
			convert(out, before.get_r32(), before.get_g32(), before.get_b32(), object);
		}
		else
		{
			if (prev)
			{
				out.set_all(before.get_b32());
			}
			else
			{
				out.set(before);
			}
			out.and_imm(0x1ff);
		}
		return;
	}

	// [0]: for U and V, or red and green.  [1]: for Y, or blue and alpha
	const int32_t frac_s[2] = { yuv ? ((ps.frac >> 1) | ((ps.number & 1) << 4)) : ps.frac, ps.frac };
	const bool upper[2] = { (frac_s[0] + pt.frac) >= 0x20, (frac_s[1] + pt.frac) >= 0x20 };

	color_t texel[4];
	for (int n = 0; n < 4; n++)
	{
		if (modes.en_tlut)
		{
			int32_t s = ps.number, t = pt.number;
			if (modes.sample_type)
			{
				s += BIT(n, 0) ? (yuv ? (ps.step * 2) : ps.step) : 0;
				t += BIT(n, 1) ? pt.step : 0;
			}
			fetch_tlut(texel[n], object, tile, s, t, upper[0] ? (n ^ 3) : n);
		}
		else
		{
			const int32_t s = ps.number + (BIT(n, 0) ? ps.step : 0);
			const int32_t t = pt.number + (BIT(n, 1) ? pt.step : 0);
			if (yuv)
			{
				fetch_yuv(texel[n], object, tile, s, t, BIT(n, 0) ? ps.step : 0);
			}
			else
			{
				fetch(texel[n], object, tile, s, t);
			}
		}
	}

	// Y comes from the other end if only one half of TMEM is used for both and they are in different triangles
	if ((upper[0] != upper[1]) && (modes.en_tlut || (tile.size < PIXEL_SIZE_16BIT)))
	{
		for (int n = 0; n < 2; n++)
		{
			const color_t first(texel[n]), second(texel[n ^ 3]);
			texel[n].set(second.get_a32(), first.get_r32(), first.get_g32(), second.get_b32());
			texel[n ^ 3].set(first.get_a32(), second.get_r32(), second.get_g32(), first.get_b32());
		}
	}

	if (!lerp)
	{
		if (prev)
		{
			convert(out, before.get_r32(), before.get_g32(), before.get_b32(), object);
		}
		else
		{
			const color_t& uv = texel[upper[0] ? 3 : 0];
			convert(out, uv.get_r32(), uv.get_g32(), texel[upper[1] ? 3 : 0].get_b32(), object);
		}
		return;
	}

	auto const filter = [&] (int half, s32 (rgbaint_t::*channel)() const) -> int32_t
	{
		const int32_t t0 = (texel[0].*channel)(), t1 = (texel[1].*channel)(), t2 = (texel[2].*channel)(), t3 = (texel[3].*channel)();
		const int32_t x = frac_s[half], y = pt.frac;
		if (modes.mid_texel && (x == 0x10) && (y == 0x10))
		{
			if (prev)
			{
				return before.get_b32() + ((before.get_r32() * (t2 - t3) + before.get_g32() * (t1 - t3) + ((~t3 + t0) * 0x40) + 0xc0) >> 8);
			}
			return (t0 + t1 + t2 + t3 + 2) >> 2;
		}
		const int32_t base = upper[half] ? t3 : t0;
		const int32_t across = (upper[half] ? t2 : t1) - base;
		const int32_t down = (upper[half] ? t1 : t2) - base;
		if (prev)
		{
			return before.get_b32() + ((before.get_r32() * across + before.get_g32() * down + 0x80) >> 8);
		}
		return base + (((upper[half] ? (0x20 - x) : x) * across + (upper[half] ? (0x20 - y) : y) * down + 0x10) >> 5);
	};
	out.set(filter(1, &rgbaint_t::get_a32), filter(0, &rgbaint_t::get_r32), filter(0, &rgbaint_t::get_g32), filter(1, &rgbaint_t::get_b32));
	out.and_imm(0x1ff);
}

/*****************************************************************************/

////////////////////////
// COPY MODE
////////////////////////

inline int32_t n64_texture_pipe_t::mask_copy(int32_t number, const n64_tile_axis_t& axis)
{
	if (!axis.mask)
	{
		return number;
	}
	if (axis.mirror && BIT(number, axis.mask))
	{
		number = ~number;
	}
	return number & ((1 << axis.mask) - 1);
}

void n64_texture_pipe_t::copy(uint16_t (&out)[4], int32_t s, int32_t t, uint32_t tilenum, const rdp_poly_state& object) const
{
	const n64_tile_t& tile = object.m_tiles[tilenum];
	const bool tlut = object.m_other_modes.en_tlut;
	const uint16_t* const words = reinterpret_cast<const uint16_t*>(object.m_tmem);

	// no clamping here
	const int32_t column = (shift(s, tile.s) - (tile.s.lo << 3)) >> 5;
	const int32_t line = mask_copy((shift(t, tile.t) - (tile.t.lo << 3)) >> 5, tile.t) & 0xff;

	int32_t columns[4];
	for (int i = 0; i < 4; i++)
	{
		columns[i] = mask_copy(column + i, tile.s);
	}
	if (tile.s.mask == 1)
	{
		columns[3] = columns[2] + ((tile.s.mirror && BIT(column + 2, 1)) ? -1 : 1);
	}

	// texels are found in units of four bits
	const uint32_t start = (((tile.line * line) & 0x1ff) + tile.tmem) << 4;
	const int size_shift = std::min(tile.size, 2);
	uint16_t data[4];
	uint8_t texels[4];
	for (int i = 0; i < 4; i++)
	{
		const uint32_t address = ((start + (columns[i] << size_shift)) & (tlut ? 0xfff : 0x1fff)) ^ ((line & 1) << 3);
		data[i] = words[(address >> 2) ^ WORD_ADDR_XOR];
		const uint8_t four = (data[i] >> (12 - ((address & 3) << 2))) & 0xf;
		const uint8_t eight = data[i] >> (8 - ((address & 2) << 2));
		if (tile.size != PIXEL_SIZE_4BIT)
		{
			texels[i] = (!tlut && (tile.format == FORMAT_IA) && (tile.size == PIXEL_SIZE_8BIT)) ? ((eight >> 4) * 0x11) : eight;
		}
		else if (tlut || (tile.format == FORMAT_CI))
		{
			texels[i] = (tile.palette << 4) | four;
		}
		else if (tile.format == FORMAT_IA)
		{
			texels[i] = ((four & 0xe) << 4) | ((four & 0xe) << 1) | (four >> 2);
		}
		else
		{
			texels[i] = four * 0x11;
		}
	}

	if (tlut)
	{
		for (int i = 0; i < 4; i++)
		{
			out[i] = words[(0x400 | (texels[i] << 2) | i) ^ WORD_ADDR_XOR];
		}
	}
	else if (tile.size == PIXEL_SIZE_16BIT)
	{
		std::copy_n(data, 4, out);
	}
	else
	{
		out[0] = (texels[0] << 8) | texels[1];
		out[1] = (texels[2] << 8) | texels[3];
		out[2] = data[2];
		out[3] = data[3];
	}
}
