// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
/******************************************************************************


    SGI/Nintendo Reality Display Processor Blend Unit (BL)
    -------------------

    by Ryan Holtz
    based on initial C code by Ville Linde
    contains additional improvements from angrylion, Ziggy, Gonetz and Orkin


******************************************************************************/

#ifndef MAME_NINTENDO_RDPBLEND_H
#define MAME_NINTENDO_RDPBLEND_H

#pragma once

#include "n64types.h"

class n64_blender_t
{
public:
	n64_blender_t();

	// what the image gives to a cycle
	struct memory_input
	{
		color_t color;
		uint32_t cvg;           // 0-7
		int32_t shift_a;        // how far the weights move apart, by the difference in delta Z
		int32_t shift_b;
	};

	// pixel: the combiner's colour and alpha, or in the second of two cycles the first one's colour and the combiner's alpha
	void first_cycle(color_t& out, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata, const other_modes_t& modes) const;
	void last_cycle(color_t& out, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata, const other_modes_t& modes) const;

	// dither: one number for each of red, green and blue, 0-7
	void dither(color_t& color, const color_t& dither) const;

private:
	struct weights { int32_t a, b; };

	static const color_t& color_input(int32_t select, const color_t& pixel, const memory_input& memory, const rdp_span_aux& userdata);
	static weights get_weights(int32_t select_a, int32_t select_b, const color_t& pixel, const memory_input& memory, int32_t shade_alpha, const rdp_span_aux& userdata);
	static void sum(color_t& out, const color_t& p, const color_t& m, const weights& w);

	uint8_t m_color_dither[256 * 8];
	uint8_t m_divider[16][0x800];
};

#endif // MAME_NINTENDO_RDPBLEND_H
