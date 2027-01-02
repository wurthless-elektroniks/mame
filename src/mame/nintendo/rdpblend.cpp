// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
/******************************************************************************


    SGI/Nintendo Reality Display Processor Blend Unit (BL)
    -------------------

    by Ryan Holtz
    based on initial C code by Ville Linde
    contains additional improvements from angrylion, Ziggy, Gonetz and Orkin


******************************************************************************/

#include "emu.h"
#include "n64.h"
#include "n64_v.h"

#include <algorithm>

n64_blender_t::n64_blender_t()
{
	for (int value = 0; value < 256; value++)
	{
		for (int dither = 0; dither < 8; dither++)
		{
			m_color_dither[(value << 3) | dither] = ((value & 7) > dither) ? std::min((value & 0xf8) + 8, 255) : value;
		}
	}

	// The divider makes one bit of the result at a time and never undoes a step that went too far.  It keeps only three
	// bits of the rest, so most results for divisors above 8 are wrong.
	for (int divisor = 0; divisor < 16; divisor++)
	{
		for (int number = 0; number < 0x800; number++)
		{
			int rest = (number >> 8) - divisor;
			int result = 0;
			bool positive = false;
			for (int bit = 7; bit >= 0; bit--)
			{
				rest = ((rest & 7) << 1) + BIT(number, bit) + (positive ? (16 - divisor) : divisor);
				positive = rest >= 16;
				result = (result << 1) | (positive ? 1 : 0);
			}
			m_divider[divisor][number] = result;
		}
	}
}

const color_t& n64_blender_t::color_input(int32_t select, const color_t& pixel, const memory_input& memory, const rdp_span_aux& userdata)
{
	switch (select)
	{
		case 0:  return pixel;
		case 1:  return memory.color;
		case 2:  return userdata.m_blend_color;
		default: return userdata.m_fog_color;
	}
}

n64_blender_t::weights n64_blender_t::get_weights(int32_t select_a, int32_t select_b, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata)
{
	int32_t a = 0;
	switch (select_a)
	{
		case 0: a = pixel.get_a32(); break;
		case 1: a = userdata.m_fog_color.get_a32(); break;
		case 2: a = shade_alpha; break;
	}

	switch (select_b)
	{
		case 0:  return { a >> 3, (0xff - a) >> 3 };
		case 1:  return { ((a >> 3) >> memory.shift_a) & ~3, (int32_t(memory.cvg << 2) >> memory.shift_b) | 3 };
		case 2:  return { a >> 3, 0x1f };
		default: return { a >> 3, 0 };
	}
}

void n64_blender_t::sum(color_t& out, const color_t& p, const color_t& m, const weights& w)
{
	rgbaint_t other(m);
	other.mul_imm(w.b + 1);
	out.set(p);
	out.mul_imm(w.a);
	out.add(other);
}

void n64_blender_t::first_cycle(color_t& out, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata, const other_modes_t& modes) const
{
	const color_t& p = color_input(modes.blend_m1a_0, pixel, memory, userdata);
	const color_t& m = color_input(modes.blend_m2a_0, pixel, memory, userdata);
	sum(out, p, m, get_weights(modes.blend_m1b_0, modes.blend_m2b_0, pixel, memory, shade_alpha, userdata));

	// this one never divides, whatever force_blend says
	out.shr_imm(5);
	out.and_imm(0xff);
	out.set_a(pixel.get_a32());
}

void n64_blender_t::last_cycle(color_t& out, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata, const other_modes_t& modes) const
{
	const bool second = modes.cycle_type == CYCLE_TYPE_2;
	const int32_t select_a = second ? modes.blend_m1b_1 : modes.blend_m1b_0;
	const int32_t select_b = second ? modes.blend_m2b_1 : modes.blend_m2b_0;
	const color_t& p = color_input(second ? modes.blend_m1a_1 : modes.blend_m1a_0, pixel, memory, userdata);
	const color_t& m = color_input(second ? modes.blend_m2a_1 : modes.blend_m2a_0, pixel, memory, userdata);

	if (modes.color_on_cvg && !userdata.m_pre_wrap)
	{
		out.set(m);
		return;
	}
	if (!userdata.m_blend_enable || ((select_a == 0) && (select_b == 0) && (pixel.get_a32() >= 0xff)))
	{
		out.set(p);
		return;
	}

	const weights w = get_weights(select_a, select_b, pixel, memory, shade_alpha, userdata);
	sum(out, p, m, w);
	if (modes.force_blend)
	{
		out.shr_imm(5);
		out.and_imm(0xff);
	}
	else
	{
		const uint8_t* const divide = m_divider[((w.a >> 2) + (w.b >> 2) + 1) & 0xf];
		out.shr_imm(2);
		out.and_imm(0x7ff);
		out.set(0, divide[out.get_r32()], divide[out.get_g32()], divide[out.get_b32()]);
	}
}

void n64_blender_t::dither(color_t& color, const color_t& dither) const
{
	color.set(0,
			m_color_dither[((color.get_r32() & 0xff) << 3) | dither.get_r32()],
			m_color_dither[((color.get_g32() & 0xff) << 3) | dither.get_g32()],
			m_color_dither[((color.get_b32() & 0xff) << 3) | dither.get_b32()]);
}
