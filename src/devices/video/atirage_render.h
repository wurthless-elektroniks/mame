// license:BSD-3-Clause
// copyright-holders:<author>
/*
    ATI RAGE II family 3D engine (mach64 GT-B: RAGE II, RAGE II+DVD, RAGE IIC)

    The register-level rules are measured on a RAGE II+DVD (1002:4755) and a PCI RAGE IIC (1002:4756):
    see yosemite-slop atirage/rage2dvd-hardware.md.  Trapezoids and lines are walked as the engine walks
    them, one span per row, on the emulation thread; the pixels of each span are drawn by poly.h.
*/

#ifndef MAME_VIDEO_ATIRAGE_RENDER_H
#define MAME_VIDEO_ATIRAGE_RENDER_H

#pragma once

#include "video/poly.h"

#include <array>


// everything a primitive's pixels depend on, taken when the primitive starts
struct atirage_3d_state
{
	u32 scale_3d_cntl;          // SCALE_3D_CNTL
	u32 z_cntl;                 // Z_CNTL
	u32 write_mask;             // DP_WRITE_MASK
	u32 fog_colour;             // DP_FRGD_CLR
	u32 dst_base, z_base;       // byte addresses
	s32 dst_pitch, z_pitch;     // pixels
	s32 sc_left, sc_right, sc_top, sc_bottom;
	u8 dst_code, texel_code;    // DP_PIX_WIDTH 3:0 and 31:28
	bool dst_swapped, z_swapped;    // 16- and 32-bit values kept big-endian
	bool rage_iic;              // blend source factors 6 and 7 act as 4 and 5

	// the dither carry: one running carry for everything drawn, or a fresh one for each span
	bool running_carry;
	bool carry_each_pixel;      // DITHER_INIT on a line: the carry restarts at every pixel
	bool carry_each_span;       // DITHER_INIT on a trapezoid: at every span

	// textures
	u8 log2_width, log2_height, log2_max;
	std::array<u32, 16> tex_offset;     // TEX_0_OFF..TEX_10_OFF: the level of 2^k texels (and what follows them)
	u32 const *palette;         // CL8: the DAC's 256 entries, 0x00RRGGBB
	bool cl8_indexed;           // DAC_CNTL bit 11; without it every texel draws one entry
	u8 cl8_entry;

	// what a span adds at every pixel along it
	std::array<s32, 4> colour_step; // red, green, blue, alpha
	s32 z_step;
	s32 s_x2, t_x2;             // to the first-order X steps
	s32 s_down_step, t_down_step;   // to the steps down the rows, for the mip level

	u8 *vram;
	u32 vram_mask;              // the address decode: a power of two
	u32 vram_size;
};


// where a span starts: the first pixel walked and the walkers' values there
struct atirage_span
{
	s32 x, y;
	s32 dir;                    // 1 right, -1 left: X wraps at 13 bits
	s32 count;                  // pixels walked, scissored ones included
	std::array<s32, 4> colour;
	s32 z;
	s32 s, s_x, s_down;
	s32 t, t_x, t_down;
};


class atirage_renderer : public poly_manager<float, atirage_3d_state, 0, POLY_FLAG_NO_CLIPPING>
{
public:
	// swapped_surfaces: colour buffers of the formats MAME's 2D engine keeps big-endian (ARGB1555,
	// ARGB8888), and the Z buffer next to them, are kept the same way; texels are always in the
	// card's order
	atirage_renderer(running_machine &machine, u8 *vram, u32 vram_size, u32 const *palette, bool rage_iic, bool swapped_surfaces);

	void register_save(device_t &device) ATTR_COLD;

	// call when an entry of the DAC palette changes
	void palette_changed() { m_palette_dirty = true; }

	// DST_BRES_LNTH written with SCALE_3D_FCN 2 or 3: draws a trapezoid (DRAW_TRAP set) or a line,
	// and leaves the registers as the engine does.  regs is register block 0, dword-indexed.
	// Returns the engine clocks the primitive takes.
	u64 draw(u32 *regs, u32 length, u32 dac_cntl, u8 dac_mask, bool exact_carry);

private:
	static constexpr int CHUNK = 32;

	void set_up(atirage_3d_state &state, u32 const *regs, u32 dac_cntl, u8 dac_mask, bool exact_carry);
	u64 trapezoid(u32 *regs, atirage_3d_state &state, u32 length);
	u64 line(u32 *regs, atirage_3d_state &state, u32 length);

	void add_span(atirage_span const &span, s32 ydir);
	void flush_spans();

	void render_span(s32 scanline, extent_t const &extent, atirage_3d_state const &state, int threadid);

	u8 *const m_vram;
	u32 const m_vram_size;
	u32 const m_vram_mask;
	u32 const *const m_dac_palette;
	bool const m_rage_iic;
	bool const m_swapped_surfaces;

	s32 m_trail_x;              // DST_BRES_LNTH 28:16: kept until a write with bit 31 loads another
	bool m_exact;               // the mode of the work queued since the last wait
	std::array<s32, 3> m_carry; // the running dither carry, used only by the thread that draws bucket 0

	bool m_palette_dirty;
	u32 const *m_palette;       // the last snapshot of the DAC palette
	poly_array<std::array<u32, 256>, 0> m_palettes;
	poly_array<atirage_span, 0> m_spans;

	// spans waiting to go to poly.h, consecutive in walk order
	std::array<extent_t, CHUNK> m_chunk;
	int m_chunk_count;
	s32 m_chunk_y, m_chunk_ydir;
	bool m_chunk_exact;
};

#endif // MAME_VIDEO_ATIRAGE_RENDER_H
