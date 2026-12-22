// license:BSD-3-Clause
// copyright-holders:<author>
/*
    ATI RAGE II family 3D engine (mach64 GT-B: RAGE II, RAGE II+DVD, RAGE IIC)

    Everything here was measured on a RAGE II+DVD (1002:4755 rev 9A) and a PCI RAGE IIC (1002:4756
    rev 7A) with the pcipoke harness, pixel by pixel against images read back from the cards.  The
    rules, with the runs behind each one, are written up in the yosemite-slop notes repository,
    atirage/rage2dvd-hardware.md.  pcipoke's tools/rage2_render.c is the same rules as a standalone
    program, which reproduces the cards' surfaces byte for byte.

    How the chip draws
    ------------------
    There is no set-up engine.  The driver cuts each triangle into trapezoids with a flat top and
    bottom and programs the 2D engine's Bresenham walker for two edges: the lead edge (DST_BRES_*) and
    the trailing edge (TRAIL_BRES_*).  A write of DST_BRES_LNTH with DRAW_TRAP set starts it; the same
    write without DRAW_TRAP draws a line from DST_Y_X instead (the Mac OS driver's points and lines).

    Everything a pixel gets is a linear interpolator stepped as the walker steps (colours, alpha, Z)
    or a second-order one (the texture coordinates S and T, which the driver fits to the perspective
    curve).  An interpolator adds its X increment for every step in X and its Y increment for every
    row, whether or not the pixel is drawn: the walker visits every pixel of every row, including ones
    outside the scissor, and takes time for each.

    Each row is drawn from the lead edge towards the trailing edge, TRAP_FILL_DIR deciding which way.
    When the edges have crossed the row still runs from the lead until X (13 bits, wrapping) reaches
    the trail: that is how the chip draws "everything but [trail, lead)".

    Each pixel then goes through:
      - the scissor (13-bit signed X, 15-bit signed Y), the only thing that clips; a pixel's address
        is base + (y * pitch + x) * bytes with x and y signed, so pixels left of 0 land at the end of
        the row above
      - the Z test (Z_CNTL), 16-bit Z from the clamped interpolator
      - texturing (SCALE_3D_FCN 2): the mip level from the largest of four S/T steps, point sampled
        or bilinear, TEX_BLEND_FCN 1 and 3 between two levels, then TEX_LIGHT_FCN (replace,
        modulate, decal) with the shaded colour; the alpha mask kills pixels by one bit of the texel,
        colour compare by its colour
      - alpha blending with the destination, or fog (the same blend with DP_FRGD_CLR as the
        destination)
      - dithering to 15 or 16 bits: an ordered 4 x 8 rank table, or "error diffusion", which is a
        4-bit carry per channel that runs on through everything drawn
      - colour compare with the destination or with the pixel to be written, if set to one of those
      - DP_MIX and the write mask; 3D gives 0 for the alpha bit or byte of the destination, always

    The products in the blender, the filter and the light functions aren't exact multiplies: see
    product() and between().

    The front-end scaler
    --------------------
    With SCALE_3D_FCN 1 a rectangle is a stretched copy: SCALE_OFF, SCALE_WIDTH x SCALE_HEIGHT, walked
    by two accumulators with 16 fraction bits, filtered between four source pixels in sixteenths unless
    SCALE_PIX_REP is set.  A scaled pixel then takes the same way as a drawn one, from the alpha mask
    and the Z test to DP_MIX.  See scaled_pixel() and scale().

    Threads
    -------
    The walkers run on the emulation thread, as the registers are written: per row they cost little,
    and the registers the chip leaves behind (DST_X/DST_Y, the edge errors, the interpolators) are
    needed at once.  Each row becomes a span (where it starts, how many pixels, and every
    interpolator's value at its first pixel) and poly.h draws the spans' pixels.

    The diffusion carry is the one thing that doesn't parallelise: a span's first pixel needs the
    carry left by every pixel walked before it.  poly.h keeps the work of each 32-row bucket in order
    on one thread at a time, so in the exact mode every span is given a scanline inside bucket 0: all
    of it is then drawn in walk order, by one worker thread at a time, off the emulation thread.  In
    the fast mode spans go to the buckets of their real rows, all threads draw, and the carry starts
    from 0 at each span instead.  Pixels that overlap stay in order either way, since a pixel's row
    decides its bucket.

    Not here
    --------
    The 3D RAGE (mach64 GT) and the Rage Pro family (set-up engine) aren't measured.  Also not: the
    dither at a 32 bpp destination (the Mac driver turns it off there), where V comes from for CL8 without DAC_CNTL bit 11, and two things the cards do now
    and then that aren't worth emulating: the carry slips by one at an odd pixel, and the RAGE II+DVD
    misreads one bit of a bilinear texel fetch about once in 160.
*/

#include "emu.h"
#include "atirage_render.h"

#include "multibyte.h"

#include <algorithm>
#include <bit>


namespace {

// register block 0, dword indices
enum : u32
{
	DST_X           = 0x104 >> 2,
	DST_Y           = 0x108 >> 2,
	DST_WIDTH       = 0x110 >> 2,
	DST_HEIGHT      = 0x114 >> 2,
	DST_OFF_PITCH   = 0x100 >> 2,
	DST_BRES_LNTH   = 0x120 >> 2,
	DST_BRES_ERR    = 0x124 >> 2,
	DST_BRES_INC    = 0x128 >> 2,
	DST_BRES_DEC    = 0x12c >> 2,
	DST_CNTL        = 0x130 >> 2,
	TRAIL_BRES_ERR  = 0x138 >> 2,
	TRAIL_BRES_INC  = 0x13c >> 2,
	TRAIL_BRES_DEC  = 0x140 >> 2,
	Z_OFF_PITCH     = 0x148 >> 2,
	Z_CNTL          = 0x14c >> 2,
	TEX_0_OFF       = 0x1c0 >> 2,
	SCALE_WIDTH     = 0x1dc >> 2,   // the same register as TEX_7_OFF
	SCALE_HEIGHT    = 0x1e0 >> 2,   // the same register as TEX_8_OFF
	SCALE_VACC      = 0x1f8 >> 2,
	SCALE_3D_CNTL   = 0x1fc >> 2,
	SCALE_PITCH     = 0x1ec >> 2,   // the same register as S_Y_INC
	SC_LEFT         = 0x2a0 >> 2,
	SC_RIGHT        = 0x2a4 >> 2,
	SC_TOP          = 0x2ac >> 2,
	SC_BOTTOM       = 0x2b0 >> 2,
	DP_FRGD_CLR     = 0x2c4 >> 2,
	DP_WRITE_MSK    = 0x2c8 >> 2,
	DP_PIX_WIDTH    = 0x2d0 >> 2,
	DP_MIX          = 0x2d4 >> 2,
	CLR_CMP_CLR     = 0x300 >> 2,
	CLR_CMP_MASK    = 0x304 >> 2,
	CLR_CMP_CNTL    = 0x308 >> 2,
	S_X_INC2        = 0x340 >> 2,   // then S_Y_INC2, S_XY_INC2, S_XINC_START, S_Y_INC, S_START
	T_X_INC2        = 0x358 >> 2,   // the same for T
	TEX_SIZE_PITCH  = 0x370 >> 2,
	RED_X_INC       = 0x3c0 >> 2,   // then _Y_INC and _START, and the same for green and blue
	RED_START       = 0x3c8 >> 2,
	GREEN_X_INC     = 0x3cc >> 2,
	BLUE_X_INC      = 0x3d8 >> 2,
	BLUE_START      = 0x3e0 >> 2,
	Z_X_INC         = 0x3e4 >> 2,
	Z_Y_INC         = 0x3e8 >> 2,
	Z_START         = 0x3ec >> 2,
	ALPHA_X_INC     = 0x3f0 >> 2
};

// offsets within an S or T register set
constexpr u32 ST_X_INC2 = 0;
constexpr u32 ST_Y_INC2 = 1;
constexpr u32 ST_XY_INC2 = 2;
constexpr u32 ST_XINC_START = 3;
constexpr u32 ST_Y_INC = 4;
constexpr u32 ST_START = 5;

// pixel and texel formats (DP_PIX_WIDTH)
enum : u8
{
	CL8 = 2,
	ARGB1555 = 3,
	RGB565 = 4,
	ARGB8888 = 6,
	RGB332 = 7,                     // the scaler's source
	YUV422 = 11,                    // the scaler's source: U, Y0, V, Y1
	YUV422_ROW = 12,                // the same, but the source's first row is drawn all the time
	ARGB4444 = 15
};

// SCALE_3D_CNTL
constexpr int SCALE_PIX_EXPAND  = 0;        // 5 and 6 bit channels are widened by repeating their top bits
constexpr u32 SCALE_DITHER      = 1U << 1;  // ordered dither instead of diffusion
constexpr u32 DITHER_EN         = 1U << 2;
constexpr u32 DITHER_INIT       = 1U << 3;  // with DITHER_EN: the carry restarts at every span (every pixel of a line)
constexpr int SCALE_3D_FCN      = 6;        // 7:6: 1 scaler, 2 texture, 3 shade
constexpr int SCALE_PIX_REP     = 8;        // the scaler: no filter
constexpr int NEAREST_TEX_VIS   = 9;        // colour compare looks at the nearest texel only, not at all that are filtered
constexpr int SCALE_SIGNED_UV   = 10;       // the scaler: U and V are signed
constexpr int ALPHA_FOG_EN      = 11;       // 12:11: 1 alpha blend, 2 fog
constexpr int ALPHA_BLND_SRC    = 16;       // 18:16
constexpr int ALPHA_BLND_DST    = 19;       // 21:19
constexpr int TEX_LIGHT_FCN     = 22;       // 23:22: 0 replace, 1 modulate, 2 decal, 3 modulate by alpha
constexpr int MIP_MAP_DISABLE   = 24;
constexpr int BILINEAR_TEX_EN   = 25;
constexpr int TEX_BLEND_FCN     = 26;       // 27:26: 0 nearest level, 1 two levels point sampled, 2 nearest level filtered, 3 two levels filtered
constexpr int TEX_AMASK_AEN     = 28;       // the texel's alpha bit kills the pixel
constexpr int TEX_AMASK_OFF     = 29;       // ...unless this is set as well
constexpr int TEX_MAP_AEN       = 30;       // the texel has an alpha

// DST_CNTL
constexpr int DST_X_DIR         = 0;
constexpr int DST_Y_DIR         = 1;
constexpr int DST_Y_MAJOR       = 2;
constexpr int DST_LAST_PEL      = 5;
constexpr int DST_BRES_SIGN     = 11;       // an error of exactly 0 doesn't step
constexpr int TRAIL_X_DIR       = 13;
constexpr int TRAP_FILL_DIR     = 14;
constexpr int TRAIL_BRES_SIGN   = 15;

constexpr u32 LOAD_TRAIL        = 1U << 31; // in DST_BRES_LNTH: a trapezoid loads TRAIL_X from 28:16
constexpr u32 LINE_DIS          = 1U << 31; // the same bit for a line: draw nothing
constexpr u32 DRAW_TRAP         = 1U << 15;

constexpr s32 sext(u32 value, int bits) { return util::sext(value, bits); }

// two's complement sums, wrapping like the hardware's adders
constexpr s32 add(s32 a, s32 b) { return s32(u32(a) + u32(b)); }
constexpr s32 add(s32 a, s32 b, s32 c) { return s32(u32(a) + u32(b) + u32(c)); }

constexpr s64 magnitude(s32 v) { return (v < 0) ? -s64(v) : s64(v); }

constexpr int bytes_per_pixel(u8 code) { return ((code == CL8) || (code == RGB332)) ? 1 : (code == ARGB8888) ? 4 : 2; }

// MAME's 2D engine and CRTC keep ARGB1555 and ARGB8888 surfaces big-endian in VRAM, as the Mac's CPU
// writes them (there is no byte-swapping aperture).  Textures don't come that way: the driver uploads
// them as host data, whose dwords reach the card little-endian through the PCI bridge, so texels are
// read in the card's own order.
constexpr bool swapped_code(u8 code) { return (code == ARGB1555) || (code == ARGB8888); }

constexpr int top(int v) { return std::min(v, 255); }

// x times f / 255, near enough, as the blender, the light functions and the fog work it out
constexpr int product(int x, int f)
{
	f++;
	return ((x * (f >> 4) >> 3) + (x * (f & 15) >> 7)) >> 1;
}

// p and q weighted n - f and f of n (8 for the bilinear filter, 16 between two levels): each
// product keeps one bit below the units and their sum is rounded
constexpr int between(int p, int q, int f, int n)
{
	int const shift = (n == 8) ? 2 : 3;
	return ((p * (n - f) >> shift) + (q * f >> shift) + 1) >> 1;
}

// the 8 bits a colour or alpha interpolator gives a pixel: 9 integer bits (24:16) clamped, so
// that past 255 draws 255 (up to 0x17f) and below 0 draws 0
constexpr int component(s32 c)
{
	int const v = (c >> 16) & 511;
	return (v >= 0x180) ? 0 : top(v);
}

// a field of a texel or pixel widened to 8 bits by repeating its top bits
constexpr int widen(int v, int bits) { return (v << (8 - bits)) | (v >> (2 * bits - 8)); }

// the ordered dither's rank for X & 3 across and Y & 7 down
constexpr u8 RANK[8][4] =
{
	{ 15,  7, 13,  5 }, {  3, 11,  1,  9 }, { 12,  4, 14,  6 }, {  0,  8,  2, 10 },
	{ 13,  5, 15,  7 }, {  1,  9,  3, 11 }, { 14,  6, 12,  4 }, {  2, 10,  0,  8 }
};

constexpr rectangle NO_CLIP(0, 0, 0, 0);    // poly.h's clipping is off: the walker scissors each pixel


//**************************************************************************
//  VRAM
//**************************************************************************

u32 peek(atirage_3d_state const &state, u32 address, int bytes, bool swapped)
{
	address &= state.vram_mask;
	if ((address + bytes) > state.vram_size)
		return 0;

	u8 const *const p = &state.vram[address];
	switch (bytes)
	{
	case 1:     return p[0];
	case 2:     return swapped ? get_u16be(p) : get_u16le(p);
	default:    return swapped ? get_u32be(p) : get_u32le(p);
	}
}

void poke(atirage_3d_state const &state, u32 address, int bytes, bool swapped, u32 value)
{
	address &= state.vram_mask;
	if ((address + bytes) > state.vram_size)
		return;

	u8 *const p = &state.vram[address];
	switch (bytes)
	{
	case 1:     p[0] = value; break;
	case 2:     swapped ? put_u16be(p, value) : put_u16le(p, value); break;
	default:    swapped ? put_u32be(p, value) : put_u32le(p, value); break;
	}
}

// no clamping to the surface: x and y are signed and the address wraps through VRAM
constexpr u32 pixel_address(u32 base, s32 pitch, s32 x, s32 y, int bytes)
{
	return base + u32(((y * pitch) + x) * bytes);
}

constexpr bool scissored(atirage_3d_state const &state, s32 x, s32 y)
{
	return (x < state.sc_left) || (x > state.sc_right) || (y < state.sc_top) || (y > state.sc_bottom);
}


//**************************************************************************
//  TEXTURES
//**************************************************************************

/*
    The row pitch of a mip level, and the mask on its coordinates, come from a 4-bit exponent e =
    log2(side) - level.  For 0 to 10 the pitch is 2^e and the mask 2^e - 1.  Past the last level of a
    non-square map's short side e goes negative, 15 or 14 in 4 bits, and the decoder, built for 0 to
    10 only, asserts several shifts at once: as if lines 0-7 decoded the low 3 bits (except for e 8 to
    10), line 8 bit 3 alone, line 9 bits 3 and 0, line 10 bits 3 and 1, and the row number were ORed
    in at every line that fires.  So 15 gives shifts 7, 9 and 10 (rows 1, 2 and 3 at texels 1664, 3328
    and 3968) and 14 gives 6 and 10.  The coordinate mask follows the lowest shift.
*/
constexpr int row_shifts(int e)
{
	int const b3 = BIT(e, 3), b2 = BIT(e, 2), b1 = BIT(e, 1), b0 = BIT(e, 0);
	int lines = 0;
	if (!b3 || b2)
		lines |= 1 << (e & 7);
	if (b3 && !b1 && !b0)
		lines |= 1 << 8;
	if (b3 && b0)
		lines |= 1 << 9;
	if (b3 && b1)
		lines |= 1 << 10;
	return lines;
}

constexpr u32 row_offset(int v, int lines)
{
	u32 offset = 0;
	for (int k = 0; k <= 10; k++)
		if (BIT(lines, k))
			offset |= u32(v) << k;
	return offset;
}

constexpr int coordinate_mask(int lines)
{
	int k = 0;
	while (!BIT(lines, k))
		k++;
	return util::make_bitmask<int>(k);
}

// colour and alpha of a pixel in c[0..3] (red, green, blue, alpha); returns the bit the alpha mask
// looks at: the lowest bit of the alpha
int unpack(atirage_3d_state const &state, u32 t, int *c)
{
	u8 code = state.texel_code;
	if (code == CL8)
	{
		t = state.palette[state.cl8_indexed ? t : state.cl8_entry] | 0xff000000;
		code = ARGB8888;
	}

	switch (code)
	{
	case ARGB8888:
		c[0] = BIT(t, 16, 8);
		c[1] = BIT(t, 8, 8);
		c[2] = BIT(t, 0, 8);
		c[3] = BIT(t, 24, 8);
		return BIT(t, 24);

	case ARGB4444:
		c[0] = BIT(t, 8, 4) * 17;
		c[1] = BIT(t, 4, 4) * 17;
		c[2] = BIT(t, 0, 4) * 17;
		c[3] = BIT(t, 12, 4) * 17;
		return BIT(t, 12);

	case RGB565:
		c[0] = widen(BIT(t, 11, 5), 5);
		c[1] = widen(BIT(t, 5, 6), 6);
		c[2] = widen(BIT(t, 0, 5), 5);
		c[3] = 255;
		return 1;

	case RGB332:
		c[0] = (BIT(t, 5, 3) * 0x49) >> 1;
		c[1] = (BIT(t, 2, 3) * 0x49) >> 1;
		c[2] = BIT(t, 0, 2) * 0x55;
		c[3] = 255;
		return 1;

	default:
		c[0] = widen(BIT(t, 10, 5), 5);
		c[1] = widen(BIT(t, 5, 5), 5);
		c[2] = widen(BIT(t, 0, 5), 5);
		c[3] = BIT(t, 15) ? 255 : 0;
		return BIT(t, 15);
	}
}

// Does colour compare drop a pixel for this texel?  Its colour counts widened to 8 bits a channel (CL8's
// is the palette's) and its alpha as 255, whatever the texel has.  Function 2, "never" everywhere else,
// is "always" here.
bool texel_keyed(atirage_3d_state const &state, int const *c)
{
	if (state.key_source != ATIRAGE_KEY_TEXEL)
		return false;
	u32 const value = 0xff000000 | (c[0] << 16) | (c[1] << 8) | c[2];
	return (state.key_function == 2) || atirage_key(state.key_function, value, state.key_colour, state.key_mask);
}

// colour and alpha in c[0..3], the mask's bit in c[4], and in c[5] whether colour compare drops it
void texel(atirage_3d_state const &state, int level, int u, int v, int *c)
{
	int const across = row_shifts((state.log2_width - level) & 15);
	int const down = row_shifts((state.log2_height - level) & 15);
	int const bytes = bytes_per_pixel(state.texel_code);
	u &= coordinate_mask(across);
	v &= coordinate_mask(down);

	// the level of 2^k texels is at TEX_k_OFF
	u32 const index = row_offset(v, across) | u32(u);
	u32 t = peek(state, (state.tex_offset[state.log2_max - level] & 0x7fffff) + (index * bytes), bytes, false);

	c[4] = unpack(state, t, c);
	c[5] = texel_keyed(state, c);
}

// The whole map is 2^26 in S and in T whatever its size, and only the low 26 bits count: the
// coordinates wrap.
void nearest(atirage_3d_state const &state, int level, s32 s, s32 t, int *c)
{
	int const shift = 26 - (state.log2_max - level);
	texel(state, level, (s & 0x3ffffff) >> shift, (t & 0x3ffffff) >> shift, c);
}

// Four texels from half a texel back, weighted by eighths, down first and then across.  Alpha isn't
// filtered: alpha and the mask's bit are the nearest texel's.  Colour compare drops the pixel for the
// nearest texel with NEAREST_TEX_VIS, else for any of the four.  The neighbours come from the
// coordinate before it's masked, so half a texel back from 0 is -1, which past a map's short side
// reads far outside it (see row_shifts()).
void bilinear(atirage_3d_state const &state, int level, s32 s, s32 t, int *c)
{
	int const shift = 26 - (state.log2_max - level);
	int a[6], b[6], d[6], e[6], near[6];
	nearest(state, level, s, t, near);

	s = (s & 0x3ffffff) - (1 << (shift - 1));
	t = (t & 0x3ffffff) - (1 << (shift - 1));
	int const u = s >> shift, v = t >> shift;
	int const across = (s >> (shift - 3)) & 7, down = (t >> (shift - 3)) & 7;
	texel(state, level, u, v, a);
	texel(state, level, u + 1, v, b);
	texel(state, level, u, v + 1, d);
	texel(state, level, u + 1, v + 1, e);
	for (int k = 0; k < 3; k++)
		c[k] = between(between(a[k], d[k], down, 8), between(b[k], e[k], down, 8), across, 8);
	c[3] = near[3];
	c[4] = near[4];
	c[5] = BIT(state.scale_3d_cntl, NEAREST_TEX_VIS) ? near[5] : (a[5] | b[5] | d[5] | e[5]);
}

/*
    The texel at S, T: colour and alpha in c[0..3], the mask's bit in c[4], colour compare's verdict in
    c[5].  step is the largest of
    the four steps, S and T, to the next pixel and to the next row; it picks the mip level.  Returns
    false for a pixel that isn't written.  weight_alpha gets TEX_BLEND_FCN 3's weight, which takes
    the place of the alpha, or -1.
*/
bool sample(atirage_3d_state const &state, s32 s, s32 t, s64 step, int *c, int &weight_alpha)
{
	u32 const cntl = state.scale_3d_cntl;
	s64 const one = s64(1) << (26 - state.log2_max);       // a level-0 texel
	int const function = BIT(cntl, TEX_BLEND_FCN, 2);
	bool const linear = BIT(cntl, BILINEAR_TEX_EN);
	int const levels = BIT(cntl, MIP_MAP_DISABLE) ? 0 : state.log2_max;
	weight_alpha = -1;

	if (step < one)
	{
		// Magnified.  TEX_BLEND_FCN 2 and 3 filter as if BILINEAR_TEX_EN were set but without it
		// write nothing: the pixel still moves the dither carry, with the filtered colour.
		if (linear || (function >= 2))
			bilinear(state, 0, s, t, c);
		else
			nearest(state, 0, s, t, c);
		if (function == 3)
			weight_alpha = 0;
		return linear || (function < 2);
	}

	int level = 0;
	if ((function == 0) || (function == 2))
	{
		// one level: L from 9/8 of 2^(L - 1) texels a pixel on (level 1 from 1.125, 2 from 2.25...)
		while ((level < levels) && ((8 * step) >= ((9 * one) << level)))
			level++;
		if (function)
			bilinear(state, level, s, t, c);
		else
			nearest(state, level, s, t, c);
		return true;
	}

	// Between two levels: L, from 2^L texels a pixel on, and L + 1, whose weight in sixteenths goes
	// by eighths of the octave: 2k - 1 for the k-th eighth, none in the first.
	while ((level < levels) && (step >= ((2 * one) << level)))
		level++;
	int const eighth = (level < levels) ? int((8 * (step - (one << level))) / (one << level)) : 0;
	int const weight = eighth ? ((2 * eighth) - 1) : 0;

	if (function == 1)
	{
		// both levels point sampled; alpha and the mask come from level L + 1 once it counts
		nearest(state, level, s, t, c);
		if (weight)
		{
			int next[6];
			nearest(state, level + 1, s, t, next);
			for (int k = 0; k < 3; k++)
				c[k] = between(c[k], next[k], weight, 16);
			c[3] = next[3];
			c[4] = next[4];
		}
		return true;
	}

	// TEX_BLEND_FCN 3 draws level L filtered and hands the weight on as the alpha: the driver's
	// trilinear draws each triangle twice and blends the passes by it
	bilinear(state, level, s, t, c);
	weight_alpha = (256 - (16 * weight)) & 255;
	return true;
}


//**************************************************************************
//  ONE PIXEL
//**************************************************************************

// a blend factor (ALPHA_BLND_SRC/DST); other is the other side's colour
int blend_factor(atirage_3d_state const &state, int code, int other, int alpha, bool source)
{
	// on the RAGE IIC the source's codes 6 and 7 are 4 and 5
	if (state.rage_iic && source && (code > 5))
		code -= 2;

	switch (code)
	{
	case 0:     return 0;
	case 1:     return 255;
	case 2:     return other;
	case 3:     return 255 - other;
	case 4:     return alpha;
	case 5:     return 255 - alpha;
	case 6:     return alpha | other;
	default:    return 255 - (alpha & other);
	}
}

/*
    One channel quantized to 5 or 6 bits.  v is scaled to M = 2v - (v >> 4) + (v >> 7) sixteenths of
    a level (4v - (v >> 4) + (v >> 6) for 6 bits; ARGB1555 green one less where v has bit 3 set and
    bit 6 clear), and the rank or the carry added; the level is the sum's top bits, the carry its low
    4.  The carry moves whether or not the pixel is written, and even with dithering off.
*/
int quantize(atirage_3d_state const &state, s32 *carry, int v, int k, int bits, s32 x, s32 y)
{
	u32 const cntl = state.scale_3d_cntl;
	bool const six = bits == 6;
	int scaled = six ? ((4 * v) - (v >> 4) + (v >> 6)) : ((2 * v) - (v >> 4) + (v >> 7));
	if (!six && (k == 1))
		scaled -= BIT(v, 3) & BIT(~v, 6);

	if (!(cntl & DITHER_EN))
	{
		carry[k] = (carry[k] + (six ? ((4 * v) + (v >> 6)) : ((2 * v) + (v >> 7)))) & 15;
		return v >> (8 - bits);
	}

	int const rank = RANK[y & 7][x & 3];
	int const sum = scaled + ((cntl & SCALE_DITHER) ? rank : carry[k]);
	carry[k] = (cntl & SCALE_DITHER) ? rank : (sum & 15);
	int const level = sum >> 4;
	return (level >> bits) ? util::make_bitmask<int>(bits) : level;
}

// 16 bits of Z from 28:12 of the interpolator, clamped
constexpr s32 clamped_z(s32 z)
{
	z = (z >> 12) & 0x1ffff;
	return (z >= 0x18000) ? 0 : std::min<s32>(z, 0xffff);
}

// inside the scissor, and past the Z test
bool visible(atirage_3d_state const &state, s32 x, s32 y, s32 z)
{
	if (scissored(state, x, y))
		return false;
	if (!BIT(state.z_cntl, 0))
		return true;

	s32 const old = peek(state, pixel_address(state.z_base, state.z_pitch, x, y, 2), 2, state.z_swapped);
	switch (BIT(state.z_cntl, 4, 3))
	{
	case 0:     return false;
	case 1:     return z < old;
	case 2:     return z <= old;
	case 3:     return z == old;
	case 4:     return z >= old;
	case 5:     return z > old;
	case 6:     return z != old;
	default:    return true;
	}
}

// The end of every pixel: blending or fog, the dither, colour compare unless it's the texel's, DP_MIX and
// the write mask.  A pixel that isn't drawn still moves the dither carry.
void output(atirage_3d_state const &state, s32 *carry, s32 x, s32 y, int *c, int alpha, s32 z, bool drawn)
{
	u32 const cntl = state.scale_3d_cntl;
	u8 const code = state.dst_code;
	int const bytes = bytes_per_pixel(code);
	int const green = (code == RGB565) ? 6 : 5;

	u32 const at = pixel_address(state.dst_base, state.dst_pitch, x, y, bytes);
	u32 const old = peek(state, at, bytes, state.dst_swapped);
	int const blend = BIT(cntl, ALPHA_FOG_EN, 2);
	if (blend)
	{
		// the destination's colour (ARGB1555 and RGB565 widened), or the fog colour
		u32 const under = (blend == 2) ? state.fog_colour : old;
		int d[3] = { int(BIT(under, 16, 8)), int(BIT(under, 8, 8)), int(BIT(under, 0, 8)) };
		if ((blend == 1) && (code != ARGB8888))
		{
			d[0] = widen(BIT(old, 5 + green, 5), 5);
			d[1] = widen(BIT(old, 5, green), green);
			d[2] = widen(BIT(old, 0, 5), 5);
		}
		int const fs = BIT(cntl, ALPHA_BLND_SRC, 3), fd = BIT(cntl, ALPHA_BLND_DST, 3);
		for (int k = 0; k < 3; k++)
			c[k] = top(product(c[k], blend_factor(state, fs, d[k], alpha, true)) + product(d[k], blend_factor(state, fd, c[k], alpha, false)));
	}

	// the alpha bit or byte is written 0
	u32 out;
	if (code == ARGB8888)
	{
		out = (c[0] << 16) | (c[1] << 8) | c[2];
	}
	else
	{
		int const r = quantize(state, carry, c[0], 0, 5, x, y);
		int const g = quantize(state, carry, c[1], 1, green, x, y);
		int const b = quantize(state, carry, c[2], 2, 5, x, y);
		out = (r << (5 + green)) | (g << 5) | b;
	}

	// colour compare takes the destination, or the pixel before DP_MIX, in the surface's own format
	if (state.key_function && (state.key_source != ATIRAGE_KEY_TEXEL))
	{
		u32 const mask = state.key_mask & ((bytes == 4) ? ~u32(0) : 0xffff);
		if (atirage_key(state.key_function, (state.key_source == ATIRAGE_KEY_DST) ? old : out, state.key_colour, mask))
			drawn = false;
	}

	if (drawn)
	{
		if (state.mix != 7)
			out = atirage_mix(state.mix, out, old);
		poke(state, at, bytes, state.dst_swapped, (old & ~state.write_mask) | (out & state.write_mask));
		if (BIT(state.z_cntl, 8))
			poke(state, pixel_address(state.z_base, state.z_pitch, x, y, 2), 2, state.z_swapped, z);
	}
}

void pixel(atirage_3d_state const &state, s32 *carry, s32 x, s32 y, s32 const *colour, s32 z, s32 s, s32 t, s64 step)
{
	u32 const cntl = state.scale_3d_cntl;
	z = clamped_z(z);
	bool drawn = visible(state, x, y, z);

	int shade[4];
	for (int k = 0; k < 4; k++)
		shade[k] = component(colour[k]);
	int c[3] = { shade[0], shade[1], shade[2] };
	int alpha = shade[3];

	if (BIT(cntl, SCALE_3D_FCN, 2) == 2)
	{
		bool const map_alpha = BIT(cntl, TEX_MAP_AEN);
		bool const masking = BIT(cntl, TEX_AMASK_AEN);
		int const light = BIT(cntl, TEX_LIGHT_FCN, 2);
		int tx[6], weight_alpha;
		if (!sample(state, s, t, step, tx, weight_alpha) || tx[5])
			drawn = false;
		else if (map_alpha && masking && !BIT(cntl, TEX_AMASK_OFF) && !tx[4])
			drawn = false;

		// The alpha the blender and light functions 0, 1 and 3 get: with the mask on, the texel's
		// alpha is only the mask and they get the shaded alpha; with TEX_BLEND_FCN 3 the weight,
		// whatever else is set.  Decal weighs by the texel's own alpha under TEX_MAP_AEN, and by the
		// shaded alpha (or under TEX_BLEND_FCN 3 by the weight) without it.
		int const ta = tx[3];
		int const a = (weight_alpha >= 0) ? weight_alpha : (map_alpha && !masking) ? ta : alpha;
		int const decal = (weight_alpha >= 0) ? a : alpha;
		for (int k = 0; k < 3; k++)
		{
			switch (light)
			{
			case 0: c[k] = tx[k]; break;
			case 1: c[k] = product(tx[k], shade[k]); break;
			case 2: c[k] = map_alpha ? top(product(tx[k], ta) + product(shade[k], 255 - ta)) : product(tx[k], decal); break;
			case 3: c[k] = product(tx[k], a); break;
			}
		}
		if ((light != 2) || (weight_alpha >= 0))
			alpha = a;
	}

	output(state, carry, x, y, c, alpha, z, drawn);
}

// One of the scaler's two accumulators: a source pixel and a signed 21-bit remainder, 16 of its bits the
// fraction.  The remainder starts as the start; while it isn't negative its whole pixels go to the source
// pixel.  So a start below 0 repeats the first pixel until it has caught up, and an increment of 16 or
// more, negative half the time, stops every now and then.
struct source_walk
{
	s32 at, rest;

	source_walk(s32 start) : at(0), rest(start) { carry(); }

	void step(s32 increment)
	{
		rest = sext(rest + increment, 21);
		carry();
	}

	s32 position() const { return (at << 16) | std::max(rest, 0); }

private:
	void carry()
	{
		if (rest >= 0)
		{
			at = std::min(at + (rest >> 16), 0x1fff);   // past any source: its last pixel repeats
			rest &= 0xffff;
		}
	}
};

/*
    A pixel of the front-end scaler.  across and down are the position in the source with 16 fraction
    bits; past its edges the source's outermost pixels repeat.

    Filtered, the four pixels are weighted by the top 4 fraction bits, down first and then across, each
    step rounded like the blend between two mip levels.  The alpha mask takes its bit from the source
    pixel closest to the position, and so does colour compare with NEAREST_TEX_VIS; without it any of the
    four drops the pixel (the upper two if the weight down is 0).  The alpha for the blender is odd: it's
    the next source pixel's, one to the right, and when filtering also one down unless the weight down is 0.
*/
void scaled_pixel(atirage_3d_state const &state, s32 *carry, s32 x, s32 y, int alpha, s32 z, s32 across, s32 down)
{
	u32 const cntl = state.scale_3d_cntl;
	bool const filter = !BIT(cntl, SCALE_PIX_REP);
	bool const map_alpha = BIT(cntl, TEX_MAP_AEN);
	bool const masking = BIT(cntl, TEX_AMASK_AEN);
	int const bytes = bytes_per_pixel(state.texel_code);
	int const u = across >> 16, v = down >> 16;
	int const fu = BIT(across, 12, 4), fv = BIT(down, 12, 4);

	// colour and alpha in c[0..3], the mask's bit in c[4]
	auto const fetch =
			[&state, bytes] (int u, int v, int *c)
			{
				u = std::clamp(u, 0, state.src_width - 1);
				v = std::clamp(v, 0, state.src_height - 1);
				u32 const p = peek(state, pixel_address(state.src_base, state.src_pitch, u, v, bytes), bytes, state.src_swapped);
				c[4] = unpack(state, p, c);
				if (!BIT(state.scale_3d_cntl, SCALE_PIX_EXPAND))
				{
					int const kept = ((state.texel_code == ARGB8888) || (state.texel_code == CL8)) ? 0xff : (state.texel_code == RGB332) ? 0xe0 : (state.texel_code == ARGB4444) ? 0xf0 : 0xf8;
					c[0] &= kept;
					c[1] &= (state.texel_code == RGB565) ? 0xfc : kept;
					c[2] &= (state.texel_code == RGB332) ? 0xc0 : kept;
				}
				c[5] = texel_keyed(state, c);
			};

	int c[6], right[6];
	fetch(u, v, c);
	int mask = c[4], keyed = c[5];
	if (filter)
	{
		int below[6], diagonal[6];
		fetch(u + 1, v, right);
		fetch(u, v + 1, below);
		fetch(u + 1, v + 1, diagonal);
		int const *const closest = BIT(down, 15) ? (BIT(across, 15) ? diagonal : below) : (BIT(across, 15) ? right : c);
		mask = closest[4];
		keyed = BIT(cntl, NEAREST_TEX_VIS) ? closest[5] : (c[5] | right[5] | (fv ? (below[5] | diagonal[5]) : 0));
		if (map_alpha && !masking)
			alpha = (fv ? diagonal : right)[3];
		for (int k = 0; k < 3; k++)
			c[k] = between(between(c[k], below[k], fv, 16), between(right[k], diagonal[k], fv, 16), fu, 16);
	}
	else if (map_alpha && !masking)
	{
		fetch(u + 1, v, right);
		alpha = right[3];
	}

	bool drawn = visible(state, x, y, z) && !keyed;
	if (map_alpha && masking && !BIT(cntl, TEX_AMASK_OFF) && !mask)
		drawn = false;
	output(state, carry, x, y, c, alpha, z, drawn);
}

// The chroma of a YUV source: a shift register of two pairs of U and V, and the fraction between them.
// Whenever the accumulator (BLUE_START, BLUE_X_INC) reaches a new pair, the second pair moves up and the
// one after the luma's is loaded behind it.  So the accumulator only gives the fraction and the pace,
// not the place.  Whole pairs in the start are shifts at the first pixels, one each, in which a new pair
// reached at the same time gets lost.  Two pairs in one step put the luma's own pair in front, three and
// more the one before it.
// TODO: with three and more the second pair is a guess
struct chroma_walk
{
	s32 pair, next;             // the two pairs' places across the source

	chroma_walk(s32 start, s32 luma) : pair(0), next(1), pending(std::max(start >> 16, 0)), rest(start)
	{
		if (rest >= 0)
			rest &= 0xffff;
		shift(luma);
	}

	// luma is the luma's position at the pixel stepped to
	void step(s32 increment, s32 luma)
	{
		rest = sext(rest + increment, 21);
		shift(luma);
	}

	int fraction() const { return BIT(std::max(rest, 0), 12, 4); }

private:
	s32 pending, rest;

	void shift(s32 luma)
	{
		s32 const whole = std::max(rest, 0) >> 16;
		if (whole)
			rest &= 0xffff;
		if (whole || pending)
		{
			s32 const own = luma >> 17;
			pair = (whole > 2) ? (own - 1) : (whole == 2) ? own : next;
			next = own + 1;
		}
		if (pending)
			pending--;
	}
};

/*
    The same for a YUV 4:2:2 source, in which two pixels share a U and a V.  Luma and chroma are filtered
    apart, as they are in the source, and the result is converted: 9/8 of the luma above 16, and the chroma
    times 25/8 (V to red), 25/64 and 13/16 (U and V off green) and 2 (U to blue), each product rounded down.

    Colour compare takes the source as it is, U, Y and V in the place of red, green and blue, with the
    chroma's second pair for the pixels on the right.  The alpha, 0 or 255, and the mask's bit are bit 0 of
    the pair's second luma, for both its pixels; but bit 4 of it for an odd pixel of the row below.  The
    closest pixel is on the right only if luma and chroma are both half way or more.
*/
void scaled_yuv_pixel(atirage_3d_state const &state, s32 *carry, s32 x, s32 y, int alpha, s32 z, s32 across, s32 down, chroma_walk const &chroma)
{
	u32 const cntl = state.scale_3d_cntl;
	bool const filter = !BIT(cntl, SCALE_PIX_REP);
	bool const map_alpha = BIT(cntl, TEX_MAP_AEN);
	bool const masking = BIT(cntl, TEX_AMASK_AEN);
	if (state.texel_code == YUV422_ROW)
		down = 0;
	int const u = across >> 16, v = down >> 16;
	int const fu = BIT(across, 12, 4), fv = BIT(down, 12, 4);

	// a byte of a pair: 0 U, 1 the first luma, 2 V, 3 the second luma
	auto const fetch =
			[&state] (int pair, int v, int byte)
			{
				pair = std::clamp(pair, 0, (state.src_width - 1) >> 1);
				v = std::clamp(v, 0, state.src_height - 1);
				return int(peek(state, state.src_base + u32((v * state.src_pitch * 2) + (pair * 4) + byte), 1, false));
			};
	auto const luma =
			[&state, &fetch] (int u, int v)
			{
				u = std::clamp(u, 0, state.src_width - 1);
				return fetch(u >> 1, v, 1 + ((u & 1) * 2));
			};
	auto const filtered_chroma =
			[&fetch, &chroma, filter, v, fv] (int byte)
			{
				if (!filter)
					return fetch(chroma.pair, v, byte);
				return between(
						between(fetch(chroma.pair, v, byte), fetch(chroma.pair, v + 1, byte), fv, 16),
						between(fetch(chroma.next, v, byte), fetch(chroma.next, v + 1, byte), fv, 16),
						chroma.fraction(), 16);
			};
	// of the four source pixels, i to the right and j down; without a weight down there's no row below
	int const row_below = (filter && fv) ? 1 : 0;
	auto const keyed =
			[&state, &fetch, &luma, &chroma, u, v] (int i, int j)
			{
				int const pair = i ? chroma.next : chroma.pair;
				int const c[3] = { fetch(pair, v + j, 0), luma(u + i, v + j), fetch(pair, v + j, 2) };
				return texel_keyed(state, c);
			};
	auto const opaque =
			[&state, &fetch, u, v] (int i, int j)
			{
				int const at = std::min(u + i, state.src_width - 1);
				return BIT(fetch(at >> 1, v + j, 3), (j && BIT(at, 0)) ? 4 : 0) != 0;
			};

	int yy = luma(u, v);
	if (filter)
		yy = between(between(yy, luma(u, v + 1), fv, 16), between(luma(u + 1, v), luma(u + 1, v + 1), fv, 16), fu, 16);

	int const flip = BIT(cntl, SCALE_SIGNED_UV) ? 0x80 : 0;
	int const cy = (9 * (std::clamp(yy, 16, 235) - 16)) >> 3;
	int const cb = std::clamp(filtered_chroma(0) ^ flip, 16, 240) - 128;
	int const cr = std::clamp(filtered_chroma(2) ^ flip, 16, 240) - 128;
	int c[3] =
	{
		std::clamp(cy + ((25 * cr) >> 3), 0, 255),
		std::clamp(cy - ((25 * cb) >> 6) - ((13 * cr) >> 4), 0, 255),
		std::clamp(cy + (2 * cb), 0, 255)
	};

	bool drawn = visible(state, x, y, z);
	int const near_u = filter ? (BIT(across, 15) & BIT(chroma.fraction(), 3)) : 0, near_v = filter ? BIT(down, 15) : 0;
	if (state.key_source == ATIRAGE_KEY_TEXEL)
	{
		if (!filter || BIT(cntl, NEAREST_TEX_VIS))
			drawn = drawn && !keyed(near_u, near_v);
		else
			drawn = drawn && !keyed(0, 0) && !keyed(1, 0) && !keyed(0, row_below) && !keyed(1, row_below);
	}
	if (map_alpha && masking)
	{
		if (!BIT(cntl, TEX_AMASK_OFF) && !opaque(near_u, near_v))
			drawn = false;
	}
	else if (map_alpha)
	{
		// the next source pixel's, as with other sources
		alpha = opaque(1, row_below) ? 255 : 0;
	}
	output(state, carry, x, y, c, alpha, z, drawn);
}


//**************************************************************************
//  WALKERS
//**************************************************************************

/*
    S and T, second order.  At every step along a span S adds its first-order X step and the X step
    adds X_INC2; at every row S adds the Y step, the Y step adds Y_INC2 and the row's X step adds
    XY_INC2.  The first-order steps are added without their low 5 bits, every time; the second-order
    terms keep all of theirs, so the low bits build up in the steps and are dropped only where they
    are added.
*/
constexpr s32 whole(s32 v) { return v & ~31; }

struct st_walk
{
	s32 at, x, y, x2, y2, xy;

	st_walk(u32 const *regs, u32 base)
		: at(sext(regs[base + ST_START] & ~31U, 26))
		, x(sext(regs[base + ST_XINC_START], 28))
		, y(sext(regs[base + ST_Y_INC], 28))
		, x2(sext(regs[base + ST_X_INC2], 27))
		, y2(sext(regs[base + ST_Y_INC2], 27))
		, xy(sext(regs[base + ST_XY_INC2], 27))
	{
	}

	void next_row() { at = add(at, whole(y)); y = add(y, y2); x = add(x, xy); }
	void next_column() { at = add(at, whole(x)); x = add(x, x2); y = add(y, xy); }

	void store(u32 *regs, u32 base) const
	{
		regs[base + ST_START] = at & 0x3ffffff;
		regs[base + ST_XINC_START] = x & 0xfffffff;
		regs[base + ST_Y_INC] = y & 0xfffffff;
	}
};

// colours, alpha and Z: planes stepped as the walker steps; the colour registers keep bits 24:4
struct planes
{
	std::array<s32, 4> c, x, y;
	s32 z, zx, zy;

	planes(u32 const *regs)
		: z(sext(regs[Z_START], 29))
		, zx(sext(regs[Z_X_INC], 29))
		, zy(sext(regs[Z_Y_INC], 29))
	{
		for (int k = 0; k < 4; k++)
		{
			u32 const base = (k < 3) ? (RED_X_INC + (3 * k)) : ALPHA_X_INC;
			x[k] = sext(regs[base + 0] & ~15U, 25);
			y[k] = sext(regs[base + 1] & ~15U, 25);
			c[k] = sext(regs[base + 2] & ~15U, 25);
		}
	}

	void step(s32 across, s32 down)
	{
		for (int k = 0; k < 4; k++)
			c[k] = add(c[k], across * x[k], down * y[k]);
		z = add(z, across * zx, down * zy);
	}
};

// the edges' errors are 18 bits and the sums wrap: the driver's out-of-range terms count on it
struct edge
{
	s32 error, inc, dec;
	bool sign;

	edge(u32 const *regs, u32 base, bool sign_bit)
		: error(sext(regs[base + 0], 18))
		, inc(sext(regs[base + 1], 18))
		, dec(sext(regs[base + 2], 18))
		, sign(sign_bit)
	{
	}

	// does the edge step (again) in this row?  (A DEC of 0 would step for ever.)
	bool steps()
	{
		if (!dec || !((error > 0) || ((error == 0) && !sign)))
			return false;
		error = sext(error + dec, 18);
		return true;
	}
};

// write back what a primitive leaves in the registers
void finish(u32 *regs, s32 x, s32 y, s32 error, planes const &p)
{
	regs[DST_X] = x & 0x1fff;
	regs[DST_Y] = y & 0x7fff;
	regs[DST_BRES_ERR] = error & 0x3ffff;
	regs[Z_START] = p.z & 0x1fffffff;
	for (int k = 0; k < 4; k++)
		regs[((k < 3) ? (RED_X_INC + (3 * k)) : ALPHA_X_INC) + 2] = p.c[k] & 0x1ffffff;
}

/*
    Engine clocks, from the simplified table in rage2dvd-hardware.md, "Time a pixel, by mode": a
    cost for every pixel walked, scissored or not, and one for every row, with a floor.  It gives
    the Mac driver's textured modes to about 12%; textures read down their columns, minified without
    mip maps, or blended at 32 bpp take longer on the card.
*/
struct costs
{
	u32 pixel, row, row_floor;

	costs(atirage_3d_state const &state)
	{
		u32 const cntl = state.scale_3d_cntl;
		bool const z_on = state.z_cntl & 0x101;
		if (BIT(cntl, SCALE_3D_FCN, 2) != 2)
		{
			pixel = z_on ? 2 : 1;
			row = z_on ? 15 : 3;
			row_floor = z_on ? 25 : 8;
		}
		else
		{
			bool const filtered = BIT(cntl, BILINEAR_TEX_EN) || BIT(cntl, TEX_BLEND_FCN, 2);
			pixel = (filtered ? 6 : 3) + BIT(state.z_cntl, 8) + ((BIT(cntl, ALPHA_FOG_EN, 2) == 1) ? 1 : 0);
			row = 15;
			row_floor = 33;
		}
	}

	u64 row_clocks(s32 pixels) const { return std::max<u64>(row_floor, row + (u64(pixel) * pixels)); }
};

} // anonymous namespace


//**************************************************************************
//  RENDERER
//**************************************************************************

atirage_renderer::atirage_renderer(running_machine &machine, u8 *vram, u32 vram_size, u32 const *palette, bool rage_iic, bool swapped_surfaces)
	: poly_manager(machine)
	, m_vram(vram)
	, m_vram_size(vram_size)
	, m_vram_mask(std::bit_ceil(vram_size) - 1)
	, m_dac_palette(palette)
	, m_rage_iic(rage_iic)
	, m_swapped_surfaces(swapped_surfaces)
	, m_trail_x(0)
	, m_exact(true)
	, m_carry{ 0, 0, 0 }
	, m_palette_dirty(true)
	, m_palette(nullptr)
	, m_chunk_count(0)
	, m_chunk_y(0)
	, m_chunk_ydir(1)
	, m_chunk_exact(true)
{
	register_poly_array(m_palettes);
	register_poly_array(m_spans);
}

void atirage_renderer::register_save(device_t &device)
{
	device.save_item(NAME(m_trail_x));
	device.save_item(NAME(m_carry));
}

void atirage_renderer::set_up(atirage_3d_state &state, u32 const *regs, u32 dac_cntl, u8 dac_mask, bool exact_carry)
{
	u32 const cntl = regs[SCALE_3D_CNTL];
	state.scale_3d_cntl = cntl;
	state.z_cntl = regs[Z_CNTL];
	state.write_mask = regs[DP_WRITE_MSK];
	state.fog_colour = regs[DP_FRGD_CLR];

	// offsets are in 64-bit words, pitches in 8-pixel units
	state.dst_base = BIT(regs[DST_OFF_PITCH], 0, 20) * 8;
	state.dst_pitch = BIT(regs[DST_OFF_PITCH], 22, 10) * 8;
	state.z_base = BIT(regs[Z_OFF_PITCH], 0, 20) * 8;
	state.z_pitch = BIT(regs[Z_OFF_PITCH], 22, 10) * 8;
	state.sc_left = sext(regs[SC_LEFT], 13);
	state.sc_right = sext(regs[SC_RIGHT], 13);
	state.sc_top = sext(regs[SC_TOP], 15);
	state.sc_bottom = sext(regs[SC_BOTTOM], 15);

	state.dst_code = BIT(regs[DP_PIX_WIDTH], 0, 4);
	state.texel_code = BIT(regs[DP_PIX_WIDTH], 28, 4);
	state.dst_swapped = m_swapped_surfaces && swapped_code(state.dst_code);
	state.z_swapped = m_swapped_surfaces && (state.dst_code != RGB565);
	state.rage_iic = m_rage_iic;

	state.running_carry = exact_carry;
	state.carry_each_pixel = false;
	state.carry_each_span = (cntl & (DITHER_EN | DITHER_INIT)) == (DITHER_EN | DITHER_INIT);

	state.log2_width = BIT(regs[TEX_SIZE_PITCH], 0, 4);
	state.log2_max = BIT(regs[TEX_SIZE_PITCH], 4, 4);
	state.log2_height = BIT(regs[TEX_SIZE_PITCH], 8, 4);
	// TEX_k_OFF for k up to 15: past TEX_10_OFF a big map reads the registers that follow
	for (int k = 0; k < 16; k++)
		state.tex_offset[k] = regs[TEX_0_OFF + k];

	// CL8 texels index the DAC's palette, the screen's, while DAC_CNTL bit 11 is set.  Without it
	// every texel draws entry DAC_MASK AND V, where V differs from boot to boot on the II+DVD and is 0
	// on the IIC.
	// TODO: where V comes from
	state.cl8_indexed = BIT(dac_cntl, 11);
	state.cl8_entry = dac_mask & 0;
	state.palette = nullptr;
	if ((BIT(cntl, SCALE_3D_FCN, 2) != 3) && (state.texel_code == CL8))
	{
		// a snapshot for the threads, taken again whenever the palette has changed (the arrays
		// are emptied by every wait)
		if (m_palette_dirty || !m_palettes.count())
		{
			std::array<u32, 256> &snapshot = m_palettes.next();
			std::copy_n(m_dac_palette, 256, snapshot.begin());
			m_palette = snapshot.data();
			m_palette_dirty = false;
		}
		state.palette = m_palette;
	}

	state.mix = BIT(regs[DP_MIX], 16, 5);

	// source 3 never drops anything, nor does the texel in a shaded draw
	state.key_function = BIT(regs[CLR_CMP_CNTL], 0, 3);
	state.key_source = BIT(regs[CLR_CMP_CNTL], 24, 2);
	if (state.key_source > ATIRAGE_KEY_TEXEL)
		state.key_function = 0;
	state.key_colour = regs[CLR_CMP_CLR];
	state.key_mask = regs[CLR_CMP_MASK];

	// The scaler's source, in the offset and pitch registers of the textures.  It is a surface, such as a
	// back buffer, so its bytes are in the order of the other surfaces, not in a texture's.
	state.src_swapped = m_swapped_surfaces && swapped_code(state.texel_code);
	state.src_base = state.tex_offset[0] & 0x7fffff;
	state.src_pitch = BIT(regs[SCALE_PITCH], 0, 13);
	state.src_width = BIT(regs[SCALE_WIDTH], 0, 13);
	state.src_height = std::max<s32>(BIT(regs[SCALE_HEIGHT], 0, 13), 1);
	state.chroma = sext(regs[BLUE_START] & ~15U, 21);
	state.chroma_step = sext(regs[BLUE_X_INC] & ~15U, 21);

	state.vram = m_vram;
	state.vram_mask = m_vram_mask;
	state.vram_size = m_vram_size;
}

atirage_3d_state &atirage_renderer::start(char const *reason, bool wait_first, bool exact_carry)
{
	// work already queued for the other mode would be drawn out of order with what follows
	if (wait_first || (exact_carry != m_exact))
		wait(reason);
	m_exact = exact_carry;
	return object_data().next();
}

u64 atirage_renderer::draw(u32 *regs, u32 length, u32 dac_cntl, u8 dac_mask, bool exact_carry)
{
	atirage_3d_state &state = start("atirage carry mode", false, exact_carry);
	set_up(state, regs, dac_cntl, dac_mask, exact_carry);
	return (length & DRAW_TRAP) ? trapezoid(regs, state, length) : line(regs, state, length);
}

/*
    A trapezoid of LNTH 14:0 rows from DST_Y_X.  Before the first row, and after each row (the last
    included), each edge adds INC and then steps while its error is above 0 (0 included without its
    BRES_SIGN), adding DEC each step; before the first row INC isn't added.  Each lead step moves the
    row's start and every interpolator by one X step; each row adds the Y steps.
*/
u64 atirage_renderer::trapezoid(u32 *regs, atirage_3d_state &state, u32 length)
{
	u32 const dc = regs[DST_CNTL];
	s32 x = sext(regs[DST_X], 13);
	s32 y = sext(regs[DST_Y], 15);
	s32 const rows = BIT(length, 0, 15);
	s32 const right = BIT(dc, DST_X_DIR) ? 1 : -1;
	s32 const down = BIT(dc, DST_Y_DIR) ? 1 : -1;
	s32 const trail_right = BIT(dc, TRAIL_X_DIR) ? 1 : -1;
	s32 const fill = BIT(dc, TRAP_FILL_DIR) ? 1 : -1;
	edge lead(regs, DST_BRES_ERR, BIT(dc, DST_BRES_SIGN));
	edge trail(regs, TRAIL_BRES_ERR, BIT(dc, TRAIL_BRES_SIGN));
	planes p(regs);
	st_walk s(regs, S_X_INC2), t(regs, T_X_INC2);
	if (length & LOAD_TRAIL)
		m_trail_x = sext(BIT(length, 16, 13), 13);

	// The span runs the way the lead steps (and the increments count): along 1, else -1.  Along the
	// span the colours and Z step by their X increments that way.  The step down the rows, which
	// counts for the mip level, follows the span too, by XY_INC2 without its low 7 bits.
	s32 const along = fill * right;
	for (int k = 0; k < 4; k++)
		state.colour_step[k] = along * p.x[k];
	state.z_step = along * p.zx;
	state.s_x2 = s.x2;
	state.t_x2 = t.x2;
	state.s_down_step = along * (s.xy & ~127);
	state.t_down_step = along * (t.xy & ~127);

	// spans that can't touch the dither carry or the surface needn't go to poly.h
	bool const walk_all = state.running_carry && (state.dst_code != ARGB8888);

	costs const cost(state);
	u64 clocks = 0;
	for (int row = -1; ; )
	{
		bool const due = row >= 0;
		if (due)
		{
			y = sext(y + down, 15);
			lead.error = sext(lead.error + lead.inc, 18);
			trail.error = sext(trail.error + trail.inc, 18);
			p.step(0, 1);
		}

		// S and T take the row's step after the lead's, or before them if the span runs the other
		// way: with the low bits dropped at every addition, the order shows
		if (due && (along < 0))
		{
			s.next_row();
			t.next_row();
		}
		while (lead.steps())
		{
			x = add(x, right);
			p.step(1, 0);
			s.next_column();
			t.next_column();
		}
		if (due && (along > 0))
		{
			s.next_row();
			t.next_row();
		}
		while (trail.steps())
			m_trail_x = add(m_trail_x, trail_right);
		if (++row == rows)
			break;

		// from the lead to the trail; crossed edges go right round the 13 bits of X
		u32 const distance = u32(m_trail_x) - u32(x);
		s32 width = sext((fill > 0) ? distance : -distance, 14);
		if (width < 0)
			width &= 8191;
		clocks += cost.row_clocks(width);

		bool const visible = (width > 0) && (y >= state.sc_top) && (y <= state.sc_bottom);
		if (visible || (walk_all && (width || state.carry_each_span)))
		{
			atirage_span &span = m_spans.next();
			span.x = x;
			span.y = y;
			span.dir = fill;
			span.count = width;
			span.colour = p.c;
			span.z = p.z;

			// A span that runs against the increments starts with X_INC2 + NOT XINC: the step back
			// is a NOT without the +1, so it comes out 1 less.  Its step down the rows starts one
			// term in.
			span.s = s.at;
			span.t = t.at;
			span.s_x = (along < 0) ? add(s.x2, ~s.x) : s.x;
			span.t_x = (along < 0) ? add(t.x2, ~t.x) : t.x;
			span.s_down = (along < 0) ? add(s.y, state.s_down_step) : s.y;
			span.t_down = (along < 0) ? add(t.y, state.t_down_step) : t.y;
			add_span(span, down);
		}
	}
	flush_spans();

	// DST_X, DST_BRES_ERR and the interpolators at the lead edge, DST_Y the row after the last;
	// DST_BRES_LNTH reads back TRAIL_X and the row count
	finish(regs, x, y, lead.error, p);
	regs[TRAIL_BRES_ERR] = trail.error & 0x3ffff;
	regs[DST_BRES_LNTH] = ((m_trail_x & 0x7fff) << 16) | rows;
	if (BIT(state.scale_3d_cntl, SCALE_3D_FCN, 2) == 2)
	{
		s.store(regs, S_X_INC2);
		t.store(regs, T_X_INC2);
		regs[SCALE_PITCH] = regs[S_X_INC2 + ST_Y_INC];
	}
	return clocks;
}

/*
    A line of LNTH 14:0 pixels (one fewer with DST_LAST_PEL clear) from DST_Y_X.  The 3D engine adds
    INC before the first pixel; after a pixel with the error above 0 (0 included without
    DST_BRES_SIGN) it steps both axes and adds DEC, then INC (or DEC again if the error is still
    above 0, or 0 without DST_BRES_SIGN), else it steps the major axis and adds INC.  Every interpolator adds its X step at every
    step in X and its Y step at every step in Y.  The pixels between two steps in Y go to poly.h as
    one span.
*/
u64 atirage_renderer::line(u32 *regs, atirage_3d_state &state, u32 length)
{
	if (length & LINE_DIS)
		return 0;

	u32 const dc = regs[DST_CNTL];
	s32 x = sext(regs[DST_X], 13);
	s32 y = sext(regs[DST_Y], 15);
	s32 const count = BIT(length, 0, 15);
	s32 const right = BIT(dc, DST_X_DIR) ? 1 : -1;
	s32 const down = BIT(dc, DST_Y_DIR) ? 1 : -1;
	bool const steep = BIT(dc, DST_Y_MAJOR);
	bool const last = BIT(dc, DST_LAST_PEL);
	bool const at_zero = !BIT(dc, DST_BRES_SIGN);
	s32 const inc = sext(regs[DST_BRES_INC], 18);
	s32 const dec = sext(regs[DST_BRES_DEC], 18);
	s32 error = sext(regs[DST_BRES_ERR] + inc, 18);
	planes p(regs);
	st_walk s(regs, S_X_INC2), t(regs, T_X_INC2);

	for (int k = 0; k < 4; k++)
		state.colour_step[k] = p.x[k];
	state.z_step = p.zx;
	state.s_x2 = s.x2;
	state.t_x2 = t.x2;
	state.s_down_step = s.xy;
	state.t_down_step = t.xy;
	state.carry_each_pixel = state.carry_each_span;
	state.carry_each_span = false;

	atirage_span *run = nullptr;
	bool across_only = false;           // the last step was in X alone: the run goes on
	for (int i = 0; i < count; i++)
	{
		if ((i < (count - 1)) || last)
		{
			if (run && across_only)
			{
				run->count++;
			}
			else
			{
				run = &m_spans.next();
				run->x = x;
				run->y = y;
				run->dir = right;
				run->count = 1;
				run->colour = p.c;
				run->z = p.z;
				run->s = s.at;
				run->s_x = s.x;
				run->s_down = s.y;
				run->t = t.at;
				run->t_x = t.x;
				run->t_down = t.y;
				add_span(*run, down);
			}
		}
		else if (state.running_carry && state.carry_each_pixel)
		{
			// the pixel left out still restarts the carry
			atirage_span &span = m_spans.next();
			span = atirage_span{ x, y, right, 0, p.c, p.z, s.at, s.x, s.y, t.at, t.x, t.y };
			add_span(span, down);
		}
		if (i == (count - 1))
			break;

		auto const steps = [at_zero] (s32 e) { return (e > 0) || ((e == 0) && at_zero); };
		bool const minor = steps(error);
		error = sext(error + (minor ? dec : inc), 18);
		if (minor)
			error = sext(error + (steps(error) ? dec : inc), 18);
		if (minor || !steep)
		{
			x = sext(x + right, 13);
			p.step(1, 0);
			s.next_column();
			t.next_column();
		}
		if (minor || steep)
		{
			y = sext(y + down, 15);
			p.step(0, 1);
			s.next_row();
			t.next_row();
		}
		across_only = !minor && !steep;
	}
	flush_spans();

	// DST_X/DST_Y, the error and the interpolators stay at the last pixel, drawn or not
	finish(regs, x, y, error, p);
	if (BIT(state.scale_3d_cntl, SCALE_3D_FCN, 2) == 2)
	{
		s.store(regs, S_X_INC2);
		t.store(regs, T_X_INC2);
		regs[SCALE_PITCH] = regs[S_X_INC2 + ST_Y_INC];
	}

	costs const cost(state);
	return u64(cost.pixel) * count;
}

/*
    The front-end scaler.  The accumulators start at RED_START across (again for every row) and SCALE_VACC
    down, and step by SCALE_X_INC and SCALE_Y_INC: see source_walk.  The low 4 bits of all four are
    dropped.  The first pixel drawn gets the start whatever DST_X_DIR and DST_Y_DIR say, so a rectangle
    drawn backwards is a mirror image.  The chroma of a YUV source has a walk of its own: see chroma_walk.

    Alpha and Z add their X increment at every pixel of a row and their Y increment at every row, whichever
    way the rectangle is drawn.

    DST_X, DST_Y and RED_START stay as written.  SCALE_VACC moves, but it doesn't end up at the next row:
    it keeps the last row's fraction, and 1 above that if the last step reached a new source row.  A draw
    that doesn't write it again starts from there.
*/
u64 atirage_renderer::scale(u32 *regs, u32 dac_cntl, u8 dac_mask, bool exact_carry)
{
	// The source may still be waiting to be drawn.  In the exact mode everything is drawn in order, but
	// in the fast mode only within a bucket, and the source's rows aren't the destination's.
	atirage_3d_state &state = start("front-end scaler", !exact_carry, exact_carry);
	set_up(state, regs, dac_cntl, dac_mask, exact_carry);

	s32 const width = BIT(regs[DST_WIDTH], 0, 13);
	s32 const height = BIT(regs[DST_HEIGHT], 0, 15);
	if (!width || !height || !state.src_width)      // TODO: without a source the chip draws something else
		return 0;

	u32 const dc = regs[DST_CNTL];
	s32 const x = sext(regs[DST_X], 13);
	s32 y = sext(regs[DST_Y], 15);
	s32 const down = BIT(dc, DST_Y_DIR) ? 1 : -1;

	s32 const across = sext(regs[RED_START] & ~15U, 21), across_step = sext(regs[RED_X_INC] & ~15U, 21);
	s32 const row_step = sext(regs[GREEN_X_INC] & ~15U, 21);
	source_walk row(sext(regs[SCALE_VACC] & ~15U, 21));

	planes p(regs);
	state.colour_step = p.x;
	state.z_step = p.zx;
	bool const walk_all = state.running_carry && (state.dst_code != ARGB8888);
	for (s32 j = 0; j < height; j++)
	{
		if (j)
		{
			if (j == (height - 1))
			{
				s32 const left = row.rest + row_step;
				regs[SCALE_VACC] = ((std::min(left >> 16, 1) << 16) | (left & 0xffff)) & 0x1fffff0;
			}
			row.step(row_step);
			p.step(0, 1);
		}
		if (walk_all || ((y >= state.sc_top) && (y <= state.sc_bottom)))
		{
			atirage_span &span = m_spans.next();
			span = atirage_span{ x, y, BIT(dc, DST_X_DIR) ? 1 : -1, width, p.c, p.z, across, across_step, 0, row.position(), 0, 0 };
			add_span(span, down);
		}
		y = sext(y + down, 15);
	}
	flush_spans();

	// nothing may draw into the source before the scaler has read it, either
	if (!exact_carry)
		wait("front-end scaler");

	// About 1.1 clocks a pixel and 0.6 for every source pixel read (again for every row), twice that at
	// 32 bpp.  Within 10% of both cards at 16 bpp for a picture filtered to its own size or doubled; the
	// IIC is up to a quarter faster than this unfiltered or at 32 bpp.
	// TODO: narrow rectangles weren't timed
	s32 const read = std::min<s64>((s64(width) * std::max(across_step, 0)) >> 16, state.src_width);
	u64 const tenths = u64((11 * width) + (6 * read)) * ((state.dst_code == ARGB8888) ? 2 : 1);
	return (tenths * height) / 10;
}

/*
    Spans go to poly.h in chunks of up to 32, consecutive in walk order, and each chunk belongs to
    the primitive last allocated.  In the exact mode the chunk's spans get scanlines 0 to 31, all in
    poly.h's first bucket, which keeps its work in order; in the fast mode they get their real rows.
*/
void atirage_renderer::add_span(atirage_span const &span, s32 ydir)
{
	if (m_chunk_count)
	{
		bool const fits = (m_chunk_count < CHUNK)
				&& (m_exact || (span.y == (m_chunk_y + (m_chunk_ydir * m_chunk_count))));
		if (!fits)
			flush_spans();
	}
	if (!m_chunk_count)
	{
		m_chunk_y = span.y;
		m_chunk_ydir = ydir;
		m_chunk_exact = m_exact;
	}

	extent_t &extent = m_chunk[m_chunk_count++];
	extent.startx = 0;
	extent.stopx = std::min<s32>(span.count, 0x7fff);   // for poly.h's pixel count only
	extent.userdata = const_cast<atirage_span *>(&span);
}

void atirage_renderer::flush_spans()
{
	if (!m_chunk_count)
		return;

	render_delegate const callback(&atirage_renderer::render_span, this);
	if (m_chunk_exact)
	{
		render_extents<0>(NO_CLIP, callback, 0, m_chunk_count, &m_chunk[0]);
	}
	else if (m_chunk_ydir > 0)
	{
		render_extents<0>(NO_CLIP, callback, m_chunk_y, m_chunk_count, &m_chunk[0]);
	}
	else
	{
		// poly.h takes the rows top down
		std::array<extent_t, CHUNK> reversed;
		std::reverse_copy(m_chunk.begin(), m_chunk.begin() + m_chunk_count, reversed.begin());
		render_extents<0>(NO_CLIP, callback, m_chunk_y - (m_chunk_count - 1), m_chunk_count, &reversed[0]);
	}
	m_chunk_count = 0;
}

void atirage_renderer::render_span(s32, extent_t const &extent, atirage_3d_state const &state, int)
{
	atirage_span const &span = *static_cast<atirage_span const *>(extent.userdata);

	std::array<s32, 3> fresh = { 0, 0, 0 };
	s32 *const carry = state.running_carry ? m_carry.data() : fresh.data();
	if (state.carry_each_span || (state.carry_each_pixel && !span.count))
		std::fill_n(carry, 3, 0);

	// a pixel outside the scissor only matters for what it adds to the running carry
	bool const walk_all = state.running_carry && (state.dst_code != ARGB8888);

	if (BIT(state.scale_3d_cntl, SCALE_3D_FCN, 2) == 1)
	{
		bool const yuv = (state.texel_code == YUV422) || (state.texel_code == YUV422_ROW);
		s32 alpha = span.colour[3], z = span.z;
		source_walk across(span.s);
		chroma_walk chroma(state.chroma, across.position());
		for (s32 i = 0; i < span.count; i++)
		{
			s32 const x = sext(u32(span.x) + u32(span.dir * i), 13);
			if (walk_all || !scissored(state, x, span.y))
			{
				if (yuv)
					scaled_yuv_pixel(state, carry, x, span.y, component(alpha), clamped_z(z), across.position(), span.t, chroma);
				else
					scaled_pixel(state, carry, x, span.y, component(alpha), clamped_z(z), across.position(), span.t);
			}
			across.step(span.s_x);
			chroma.step(state.chroma_step, across.position());
			alpha = add(alpha, state.colour_step[3]);
			z = add(z, state.z_step);
		}
		return;
	}

	std::array<s32, 4> colour = span.colour;
	s32 z = span.z;
	s32 s = span.s, s_x = span.s_x, s_down = span.s_down;
	s32 t = span.t, t_x = span.t_x, t_down = span.t_down;
	for (s32 i = 0; i < span.count; i++)
	{
		s32 const x = sext(u32(span.x) + u32(span.dir * i), 13);
		if (state.carry_each_pixel)
			std::fill_n(carry, 3, 0);
		if (walk_all || !scissored(state, x, span.y))
		{
			s64 const step = std::max({ magnitude(s_x), magnitude(t_x), magnitude(s_down), magnitude(t_down) });
			pixel(state, carry, x, span.y, colour.data(), z, s, t, step);
		}

		for (int k = 0; k < 4; k++)
			colour[k] = add(colour[k], state.colour_step[k]);
		z = add(z, state.z_step);
		s = add(s, whole(s_x));
		s_x = add(s_x, state.s_x2);
		s_down = add(s_down, state.s_down_step);
		t = add(t, whole(t_x));
		t_x = add(t_x, state.t_x2);
		t_down = add(t_down, state.t_down_step);
	}
}
