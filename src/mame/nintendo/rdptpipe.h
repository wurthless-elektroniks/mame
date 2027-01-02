// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
/******************************************************************************


    SGI/Nintendo Reality Display Texture Fetch Unit (TF)
    -------------------

    by Ryan Holtz
    based on initial C code by Ville Linde
    contains additional improvements from angrylion, Ziggy, Gonetz and Orkin


******************************************************************************/

#ifndef MAME_NINTENDO_RDPTPIPE_H
#define MAME_NINTENDO_RDPTPIPE_H

#pragma once

#include "n64types.h"

class n64_texture_pipe_t
{
public:
	// S and T after the division by W, as tc_div gives them: 17 bits and the overflow flags
	struct texcoord
	{
		int32_t s, t;
	};

	struct lod_result
	{
		int32_t fraction;       // nine bits
		uint32_t tile[2];       // for TEXEL0 and TEXEL1
	};

	n64_texture_pipe_t(n64_rdp &rdp) : m_rdp(rdp) { }

	void                init_internal_state();

	// The texture unit's result for a pixel, nine bits for each channel.  lerp: filter, otherwise convert from YUV.
	// prev: with convert_one in the second cycle, the first one's result
	void                cycle(color_t& out, const color_t* prev, const texcoord& st, uint32_t tilenum, bool lerp, const rdp_poly_state& object) const;

	// the four 16-bit pixels of a step in copy mode
	void                copy(uint16_t (&out)[4], int32_t s, int32_t t, uint32_t tilenum, const rdp_poly_state& object) const;

	texcoord            divide(int32_t s, int32_t t, int32_t w, const rdp_poly_state& object) const;

	// how far S or T moves from a pixel to another, in 1/32 of a texel, if that is more than distance
	static int32_t      lod_distance(int32_t distance, const texcoord& from, const texcoord& to);
	static lod_result   lod_choose(int32_t distance, uint32_t prim_tile, const rdp_poly_state& object);

private:
	// where a coordinate leads to
	struct place
	{
		int32_t number;         // the texel's
		int32_t frac;           // in 1/32
		int32_t step;           // to its neighbour
	};

	static int32_t      shift(int32_t coord, const n64_tile_axis_t& axis);
	static place        find(int32_t coord, const n64_tile_axis_t& axis);
	static int32_t      mask_copy(int32_t number, const n64_tile_axis_t& axis);

	static uint8_t      nibble(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask);
	static uint8_t      byte(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask);
	static uint16_t     word(const uint8_t* tmem, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t mask);

	void                fetch(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t) const;
	void                fetch_yuv(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t, int32_t across) const;
	void                fetch_tlut(color_t& out, const rdp_poly_state& object, const n64_tile_t& tile, int32_t s, int32_t t, uint32_t copy) const;
	void                cycle_general(color_t& out, const color_t* prev, const place& ps, const place& pt, const n64_tile_t& tile, bool lerp, const rdp_poly_state& object) const;
	static void         convert(color_t& out, int32_t u, int32_t v, int32_t y, const rdp_poly_state& object);

	n64_rdp&            m_rdp;

	color_t             m_expand_16to32_table[0x10000];
	uint16_t            m_lod_lookup[0x80000];
};

#endif // MAME_NINTENDO_RDPTPIPE_H
