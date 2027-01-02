// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
/******************************************************************************


    SGI/Nintendo Reality Display Processor
    -------------------

    by Ryan Holtz
    based on initial C code by Ville Linde
    contains additional improvements from angrylion, Ziggy, Gonetz and Orkin


*******************************************************************************

STATUS:

Much behavior needs verification against real hardware.  Many edge cases must
be verified on real hardware as well.

TODO:

- Further re-work class structure to avoid dependencies

*******************************************************************************/

#include "emu.h"
#include "n64.h"

#include "rdpblend.h"
#include "rdptpipe.h"

#include "screen.h"

#include <algorithm>
#include <bit>
#include <sstream>
#include <vector>

#define LOG_RDP_EXECUTION       0
#define DRAW_FRAME_COUNTER      0

static FILE* rdp_exec;

bool n64_rdp::rdp_range_check(uint32_t addr)
{
	if(m_misc_state.m_fb_size == 0) return false;

	int32_t fbcount = ((m_misc_state.m_fb_width * ((m_scissor.m_yl + 3) >> 2)) << (m_misc_state.m_fb_size - 1)) * 3;
	int32_t fbaddr = m_misc_state.m_fb_address & 0x007fffff;
	if ((addr >= fbaddr) && (addr < (fbaddr + fbcount)))
	{
		return false;
	}

	int32_t zbcount = m_misc_state.m_fb_width * ((m_scissor.m_yl + 3) >> 2) * 2;
	int32_t zbaddr = m_misc_state.m_zb_address & 0x007fffff;
	if ((addr >= zbaddr) && (addr < (zbaddr + zbcount)))
	{
		return false;
	}

	printf("Check failed: %08x vs. %08x-%08x, %08x-%08x (%d, %d)\n", addr, fbaddr, fbaddr + fbcount, zbaddr, zbaddr + zbcount, m_misc_state.m_fb_width, m_scissor.m_yl);
	fflush(stdout);
	return true;
}

/*****************************************************************************/

// The functions in this file should be moved into the parent Processor class.
#include "rdpfiltr.ipp"

// The combiner's alpha and the coverage change each other.  key_alpha: chroma key's, if that is on
int32_t n64_rdp::get_alpha_cvg(int32_t comb_alpha, int32_t adith, const int32_t* key_alpha, uint32_t& cvg, const other_modes_t& modes)
{
	if (comb_alpha == 0xff)
	{
		comb_alpha = 0x100;
	}

	const int32_t product = (comb_alpha * int32_t(cvg)) + 4;
	const int32_t from_cvg = modes.cvg_times_alpha ? (product >> 3) : int32_t(cvg << 5);
	if (modes.cvg_times_alpha)
	{
		cvg = (product >> 8) & 0xf;
	}
	if (modes.alpha_cvg_select)
	{
		return std::min(from_cvg, 0xff);
	}
	return key_alpha ? *key_alpha : std::min(comb_alpha + adith, 0xff);
}

/*****************************************************************************/

void n64_state::video_start()
{
	m_rdp = std::make_unique<n64_rdp>(*this, m_rdram, m_rsp_dmem);

	m_rdp->init_internal_state();
	m_rdp->set_n64_periphs(m_rcp_periphs);
	m_rcp_periphs->set_rdp(*m_rdp);

	m_rdp->m_aux_buf = make_unique_clear<uint8_t[]>(EXTENT_AUX_COUNT);

	if (LOG_RDP_EXECUTION)
	{
		rdp_exec = fopen("rdp_execute.txt", "wt");
	}

	m_screen->register_screen_bitmap(m_interlace_bitmap[0]);
	m_screen->register_screen_bitmap(m_interlace_bitmap[1]);
}

uint32_t n64_state::screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	//uint16_t* frame_buffer = (uint16_t*)&rdram[(m_rcp_periphs->vi_origin & 0xffffff) >> 2];
	//uint8_t* cvg_buffer = &m_rdp.m_hidden_bits[((m_rcp_periphs->vi_origin & 0xffffff) >> 2) >> 1];
	//int32_t vibuffering = ((m_rcp_periphs->vi_control & 2) && fsaa && divot);

	//vibuffering = 0; // Disabled for now

	/*
	if (vibuffering && ((m_rcp_periphs->vi_control & 3) == 2))
	{
	    if (frame_buffer)
	    {
	        for (j=0; j < vres; j++)
	        {
	            for (i=0; i < hres; i++)
	            {
	                uint16_t pix;
	                pix = frame_buffer[pixels ^ WORD_ADDR_XOR];
	                curpixel_cvg = ((pix & 1) << 2) | (cvg_buffer[pixels ^ BYTE_ADDR_XOR] & 3); // Reuse of this variable
	                if (curpixel_cvg < 7 && i > 1 && j > 1 && i < (hres - 2) && j < (vres - 2) && fsaa)
	                {
	                    newc = video_filter16(&frame_buffer[pixels ^ WORD_ADDR_XOR], &cvg_buffer[pixels ^ BYTE_ADDR_XOR], m_rcp_periphs->vi_width);
	                    ViBuffer[i][j] = newc;
	                }
	                else
	                {
	                    newc.i.r = ((pix >> 8) & 0xf8) | (pix >> 13);
	                    newc.i.g = ((pix >> 3) & 0xf8) | ((pix >>  8) & 0x07);
	                    newc.i.b = ((pix << 2) & 0xf8) | ((pix >>  3) & 0x07);
	                    ViBuffer[i][j] = newc;
	                }
	                pixels++;
	            }
	            pixels += invisiblewidth;
	        }
	    }
	}
	*/

	m_rdp->mark_frame();

	if (m_rcp_periphs->vi_blank)
	{
		bitmap.fill(0, screen.visible_area());
		return 0;
	}

	if (m_rcp_periphs->is_interlace_mode())
	{
		m_rcp_periphs->video_update(m_interlace_bitmap[m_rcp_periphs->get_current_field()]);
		for (int y = cliprect.min_y; y <= cliprect.max_y; y++)
		{
			const u8 line_field = y & 1;
			const u16 y_field_line = y >> 1;
			for (int x = cliprect.min_x; x <= cliprect.max_x; x++)
			{
				bitmap.pix(y, x) = m_interlace_bitmap[line_field].pix(y_field_line, x);
			}
		}
	}
	else
		m_rcp_periphs->video_update(bitmap);

	return 0;
}

void n64_state::screen_vblank(int state)
{
	if (state)
		m_rcp_periphs->field_update();
}

void n64_periphs::field_update()
{
	/* Interlace */
	if (vi_control & 0x40)
		field ^= 1;
	else
		field = 0;
}

void n64_periphs::video_update(bitmap_rgb32 &bitmap)
{
	const uint32_t type = vi_control & 3;
	if ((type != PIXEL_SIZE_16BIT) && (type != PIXEL_SIZE_32BIT))
	{
		return;
	}

#if DRAW_FRAME_COUNTER
	static uint32_t frame_num = 0;
	static const uint8_t s_numbers[10][9] = {
		{ 0x00, 0x3c, 0x66, 0x6e, 0x7e, 0x76, 0x66, 0x3c, 0x00 },
		{ 0x00, 0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7e, 0x00 },
		{ 0x00, 0x3c, 0x66, 0x06, 0x3c, 0x60, 0x60, 0x7e, 0x00 },
		{ 0x00, 0x3c, 0x66, 0x06, 0x0c, 0x06, 0x66, 0x3c, 0x00 },
		{ 0x00, 0x66, 0x66, 0x66, 0x7e, 0x06, 0x06, 0x06, 0x00 },
		{ 0x00, 0x7e, 0x60, 0x60, 0x7c, 0x06, 0x66, 0x3c, 0x00 },
		{ 0x00, 0x3c, 0x66, 0x60, 0x7c, 0x66, 0x66, 0x3c, 0x00 },
		{ 0x00, 0x7e, 0x66, 0x06, 0x0c, 0x18, 0x18, 0x18, 0x00 },
		{ 0x00, 0x3c, 0x66, 0x66, 0x3c, 0x66, 0x66, 0x3c, 0x00 },
		{ 0x00, 0x3c, 0x66, 0x66, 0x3e, 0x06, 0x66, 0x3c, 0x00 }
	};

	if (type == PIXEL_SIZE_16BIT)
	{
		uint16_t* frame_buffer = (uint16_t*)&m_rdram[(vi_origin & 0xffffff) >> 2];
		uint32_t digits[4] = { (frame_num / 1000) % 10, (frame_num / 100) % 10, (frame_num / 10) % 10, frame_num % 10 };

		for (int32_t d = 0; d < 4; d++)
		{
			for (int32_t y = 0; y < 9; y++)
			{
				const uint8_t *pixdata = s_numbers[digits[d]];
				for (int32_t x = 0; x < 8; x++)
				{
					frame_buffer[((y + 16) * vi_width + d * 8 + x + 16) ^ WORD_ADDR_XOR] = BIT(pixdata[y], 7 - x) ? 0x0000 : 0xffff;
				}
			}
		}
		frame_num++;
	}
#endif

	// What can be seen, in pixels and lines of the screen
	const int32_t hwindow = BIT(vi_hstart, 0, 10) - int32_t(BIT(vi_hstart, 16, 10));
	const int32_t hdiff = std::min<int32_t>(hwindow - VI_BLANK_LEFT - VI_BLANK_RIGHT, bitmap.width());
	const int32_t vdiff = std::min<int32_t>((BIT(vi_vstart, 0, 10) >> 1) - int32_t(BIT(vi_vstart, 16, 10) >> 1), bitmap.height());
	if ((hdiff <= 0) || (vdiff <= 0))
	{
		return;
	}

	// Where that is in the picture, 2.10 fixed-point
	const uint32_t xscale = BIT(vi_xscale, 0, 12), xoffset = BIT(vi_xscale, 16, 12) + (VI_BLANK_LEFT * xscale);
	const uint32_t yscale = BIT(vi_yscale, 0, 12), yoffset = BIT(vi_yscale, 16, 12);
	const bool resample = (BIT(vi_control, 8, 2) != 3) && BIT(m_video_config->read(), 0);

	// Two lines of the picture, with one pixel more than the last column starts at
	const uint32_t width = ((xoffset + ((hdiff - 1) * xscale)) >> 10) + 2;
	std::vector<rgb_t> upper(width), lower(width);
	int32_t upper_line = -1, lower_line = -1;

	auto const mix = [] (rgb_t a, rgb_t b, uint32_t fraction)
	{
		auto const channel = [fraction] (uint32_t from, uint32_t to) { return uint8_t(((from * (0x400 - fraction)) + (to * fraction) + 0x200) >> 10); };
		return rgb_t(channel(a.r(), b.r()), channel(a.g(), b.g()), channel(a.b(), b.b()));
	};

	for (int32_t y = 0; y < vdiff; y++)
	{
		const uint32_t v = yoffset + (y * yscale);
		const int32_t line = v >> 10;
		const uint32_t v_fraction = resample ? (v & 0x3ff) : 0;
		if (line != upper_line)
		{
			if (line == lower_line)
			{
				upper.swap(lower);
				lower_line = -1;
			}
			else
			{
				video_line(&upper[0], line, width);
			}
			upper_line = line;
		}
		if (v_fraction && (lower_line != (line + 1)))
		{
			lower_line = line + 1;
			video_line(&lower[0], lower_line, width);
		}

		uint32_t *const d = &bitmap.pix(y);
		uint32_t u = xoffset;
		for (int32_t x = 0; x < hdiff; x++, u += xscale)
		{
			const uint32_t column = u >> 10;
			const uint32_t u_fraction = resample ? (u & 0x3ff) : 0;
			rgb_t left = upper[column], right = upper[column + 1];
			if (v_fraction)
			{
				left = mix(left, lower[column], v_fraction);
				right = mix(right, lower[column + 1], v_fraction);
			}
			d[x] = u_fraction ? mix(left, right, u_fraction) : left;
		}
	}
}

// Reads a line of the picture.  TODO: antialiasing, the divot filter and gamma
void n64_periphs::video_line(rgb_t *dest, int32_t line, uint32_t width) const
{
	if ((vi_control & 3) == PIXEL_SIZE_32BIT)
	{
		const uint32_t start = (vi_origin >> 2) + (line * vi_width);
		for (uint32_t x = 0; x < width; x++)
		{
			dest[x] = rgb_t(m_rdram[(start + x) & 0x1fffff] >> 8);
		}
		return;
	}

	const uint16_t *const rdram16 = reinterpret_cast<const uint16_t *>(&m_rdram[0]);
	auto const pixel = [rdram16] (uint32_t address) { return rdram16[(address & 0x3fffff) ^ WORD_ADDR_XOR]; };
	auto const compare = [] (uint16_t other, uint16_t own) { return int32_t(other > own) - int32_t(other < own); };

	const bool dither_filter = BIT(vi_control, 16) && BIT(m_video_config->read(), 0);
	const uint32_t start = (vi_origin >> 1) + (line * vi_width);
	for (uint32_t x = 0; x < width; x++)
	{
		const uint32_t address = start + x;
		const uint16_t pix = pixel(address);
		int32_t r = BIT(pix, 11, 5) << 3;
		int32_t g = BIT(pix, 6, 5) << 3;
		int32_t b = BIT(pix, 1, 5) << 3;

		// The dither filter takes back most of the RDP's ordered dither, where a pixel has full coverage: a channel gets 1/8
		// of a step more for each of the eight neighbours that is brighter, and 1/8 less for each that is darker.
		if (dither_filter && BIT(pix, 0) && ((m_rdp->read_halfword(address & 0x3fffff) & 3) == 3))
		{
			for (uint32_t above : { address - vi_width, address, address + vi_width })
			{
				for (uint32_t neighbour = above - 1; neighbour != (above + 2); neighbour++)
				{
					const uint16_t other = pixel(neighbour);
					r += compare(BIT(other, 11, 5), BIT(pix, 11, 5));
					g += compare(BIT(other, 6, 5), BIT(pix, 6, 5));
					b += compare(BIT(other, 1, 5), BIT(pix, 1, 5));
				}
			}
		}

		// 0 to 0xf8 becomes 0 to 0xff
		dest[x] = rgb_t(r + (r >> 5), g + (g >> 5), b + (b >> 5));
	}
}

/*****************************************************************************/

void n64_rdp::tc_div_no_perspective(int32_t ss, int32_t st, int32_t sw, int32_t* sss, int32_t* sst)
{
	*sss = (SIGN16(ss)) & 0x1ffff;
	*sst = (SIGN16(st)) & 0x1ffff;
}

void n64_rdp::tc_div(int32_t ss, int32_t st, int32_t sw, int32_t* sss, int32_t* sst)
{
	int32_t w_carry = 0;
	if ((sw & 0x8000) || !(sw & 0x7fff))
	{
		w_carry = 1;
	}

	sw &= 0x7fff;

	int32_t shift;
	for (shift = 1; shift <= 14 && !((sw << shift) & 0x8000); shift++);
	shift -= 1;

	int32_t normout = (sw << shift) & 0x3fff;
	int32_t wnorm = (normout & 0xff) << 2;
	normout >>= 8;

	int32_t temppoint = m_norm_point_rom[normout];
	int32_t tempslope = m_norm_slope_rom[normout];

	int32_t tlu_rcp = ((-(tempslope * wnorm)) >> 10) + temppoint;

	int32_t sprod = SIGN16(ss) * tlu_rcp;
	int32_t tprod = SIGN16(st) * tlu_rcp;
	int32_t tempmask = ((1 << (shift + 1)) - 1) << (29 - shift);
	int32_t shift_value = 13 - shift;

	int32_t outofbounds_s = sprod & tempmask;
	int32_t outofbounds_t = tprod & tempmask;
	if (shift == 0xe)
	{
		*sss = sprod << 1;
		*sst = tprod << 1;
	}
	else
	{
		*sss = sprod = (sprod >> shift_value);
		*sst = tprod = (tprod >> shift_value);
	}
	//compute clamp flags
	int32_t under_s = 0;
	int32_t under_t = 0;
	int32_t over_s = 0;
	int32_t over_t = 0;

	if (outofbounds_s != tempmask && outofbounds_s != 0)
	{
		if (sprod & (1 << 29))
		{
			under_s = 1;
		}
		else
		{
			over_s = 1;
		}
	}

	if (outofbounds_t != tempmask && outofbounds_t != 0)
	{
		if (tprod & (1 << 29))
		{
			under_t = 1;
		}
		else
		{
			over_t = 1;
		}
	}

	over_s |= w_carry;
	over_t |= w_carry;

	*sss = (*sss & 0x1ffff) | (over_s << 18) | (under_s << 17);
	*sst = (*sst & 0x1ffff) | (over_t << 18) | (under_t << 17);
}

// (A - B) * C + D, of which nine bits are kept.  0x180-0x1ff are negative as A, B and D; C has an ordinary sign.
void n64_rdp::combine(int cycle, color_t& out, rdp_span_aux* userdata, rdp_key_t* key)
{
	const color_inputs_t& inputs = userdata->m_color_inputs;
	rgbaint_t a(*inputs.combiner_rgbsub_a[cycle]);
	rgbaint_t b(*inputs.combiner_rgbsub_b[cycle]);
	rgbaint_t c(*inputs.combiner_rgbmul[cycle]);
	rgbaint_t d(*inputs.combiner_rgbadd[cycle]);

	if (inputs.combiner_rgbmul_alpha[cycle])
	{
		c.set_all(c.get_a32());
	}
	if (key)
	{
		key->m_color.set(a);
		key->m_color.and_imm(0x1ff);
	}

	a.merge_alpha(*inputs.combiner_alphasub_a[cycle]);
	b.merge_alpha(*inputs.combiner_alphasub_b[cycle]);
	c.merge_alpha(*inputs.combiner_alphamul[cycle]);
	d.merge_alpha(*inputs.combiner_alphaadd[cycle]);

	a.sign_extend(0x180, 0xfffffe00);
	b.sign_extend(0x180, 0xfffffe00);
	c.sign_extend(0x100, 0xfffffe00);
	d.sign_extend(0x180, 0xfffffe00);

	d.shl_imm(8);
	a.sub(b);
	a.mul(c);
	a.add(d);
	a.add_imm(0x0080);

	if (key)
	{
		// How far the sum is from zero, in the channel where that leaves the least
		auto const distance = [] (int32_t sum)
		{
			sum = SIGN17(sum);
			return (sum <= 0) ? -sum : ((sum & 0xf) == 8) ? (sum - 16) : sum;
		};
		const color_t& width = userdata->m_key_width;
		key->m_alpha = std::clamp(std::min({
				(width.get_r32() << 4) - distance(a.get_r32()),
				(width.get_g32() << 4) - distance(a.get_g32()),
				(width.get_b32() << 4) - distance(a.get_b32()) }), 0, 0xff);
	}

	a.sra_imm(8);
	out.set(a);
	out.and_imm(0x1ff);
}

void n64_rdp::set_suba_input_rgb(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0xf)
	{
		case 0:     *input = &userdata->m_combined_color; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &m_one; break;
		case 7:     *input = &userdata->m_noise_color; break;
		case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15:
		{
					*input = &m_zero; break;
		}
	}
}

void n64_rdp::set_subb_input_rgb(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0xf)
	{
		case 0:     *input = &userdata->m_combined_color; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &userdata->m_key_center; break;
		case 7:     *input = &userdata->m_k4; break;
		case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15:
		{
					*input = &m_zero; break;
		}
	}
}

void n64_rdp::set_mul_input_rgb(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0x1f)
	{
		case 0:     *input = &userdata->m_combined_color; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &userdata->m_key_scale; break;
		case 7:     *input = &userdata->m_combined_color; break;
		case 8:     *input = &userdata->m_texel0_color; break;
		case 9:     *input = &userdata->m_texel1_color; break;
		case 10:    *input = &userdata->m_prim_color; break;
		case 11:    *input = &userdata->m_shade_color; break;
		case 12:    *input = &userdata->m_env_color; break;
		case 13:    *input = &userdata->m_lod_fraction; break;
		case 14:    *input = &userdata->m_prim_lod_fraction; break;
		case 15:    *input = &userdata->m_k5; break;
		case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23:
		case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31:
		{
					*input = &m_zero; break;
		}
	}
}

void n64_rdp::set_add_input_rgb(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0x7)
	{
		case 0:     *input = &userdata->m_combined_color; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &m_one; break;
		case 7:     *input = &m_zero; break;
	}
}

void n64_rdp::set_sub_input_alpha(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0x7)
	{
		case 0:     *input = &userdata->m_combined_color; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &m_one; break;
		case 7:     *input = &m_zero; break;
	}
}

void n64_rdp::set_mul_input_alpha(color_t** input, int32_t code, rdp_span_aux* userdata)
{
	switch (code & 0x7)
	{
		case 0:     *input = &userdata->m_lod_fraction; break;
		case 1:     *input = &userdata->m_texel0_color; break;
		case 2:     *input = &userdata->m_texel1_color; break;
		case 3:     *input = &userdata->m_prim_color; break;
		case 4:     *input = &userdata->m_shade_color; break;
		case 5:     *input = &userdata->m_env_color; break;
		case 6:     *input = &userdata->m_prim_lod_fraction; break;
		case 7:     *input = &m_zero; break;
	}
}

uint8_t const n64_rdp::s_bayer_matrix[16] =
{ /* Bayer matrix */
	0, 4, 1, 5,
	4, 0, 5, 1,
	3, 7, 2, 6,
	7, 3, 6, 2
};

uint8_t const n64_rdp::s_magic_matrix[16] =
{ /* Magic square matrix */
	0, 6, 1, 7,
	4, 2, 5, 3,
	3, 5, 2, 4,
	7, 1, 6, 0
};

z_decompress_entry_t const n64_rdp::m_z_dec_table[8] =
{
	{ 6, 0x00000 },
	{ 5, 0x20000 },
	{ 4, 0x30000 },
	{ 3, 0x38000 },
	{ 2, 0x3c000 },
	{ 1, 0x3e000 },
	{ 0, 0x3f000 },
	{ 0, 0x3f800 },
};

/*****************************************************************************/

void n64_rdp::z_build_com_table(void)
{
	uint16_t altmem = 0;
	for(int32_t z = 0; z < 0x40000; z++)
	{
		switch((z >> 11) & 0x7f)
		{
			case 0x00:
			case 0x01:
			case 0x02:
			case 0x03:
			case 0x04:
			case 0x05:
			case 0x06:
			case 0x07:
			case 0x08:
			case 0x09:
			case 0x0a:
			case 0x0b:
			case 0x0c:
			case 0x0d:
			case 0x0e:
			case 0x0f:
			case 0x10:
			case 0x11:
			case 0x12:
			case 0x13:
			case 0x14:
			case 0x15:
			case 0x16:
			case 0x17:
			case 0x18:
			case 0x19:
			case 0x1a:
			case 0x1b:
			case 0x1c:
			case 0x1d:
			case 0x1e:
			case 0x1f:
			case 0x20:
			case 0x21:
			case 0x22:
			case 0x23:
			case 0x24:
			case 0x25:
			case 0x26:
			case 0x27:
			case 0x28:
			case 0x29:
			case 0x2a:
			case 0x2b:
			case 0x2c:
			case 0x2d:
			case 0x2e:
			case 0x2f:
			case 0x30:
			case 0x31:
			case 0x32:
			case 0x33:
			case 0x34:
			case 0x35:
			case 0x36:
			case 0x37:
			case 0x38:
			case 0x39:
			case 0x3a:
			case 0x3b:
			case 0x3c:
			case 0x3d:
			case 0x3e:
			case 0x3f:
				altmem = (z >> 4) & 0x1ffc;
				break;
			case 0x40:
			case 0x41:
			case 0x42:
			case 0x43:
			case 0x44:
			case 0x45:
			case 0x46:
			case 0x47:
			case 0x48:
			case 0x49:
			case 0x4a:
			case 0x4b:
			case 0x4c:
			case 0x4d:
			case 0x4e:
			case 0x4f:
			case 0x50:
			case 0x51:
			case 0x52:
			case 0x53:
			case 0x54:
			case 0x55:
			case 0x56:
			case 0x57:
			case 0x58:
			case 0x59:
			case 0x5a:
			case 0x5b:
			case 0x5c:
			case 0x5d:
			case 0x5e:
			case 0x5f:
				altmem = ((z >> 3) & 0x1ffc) | 0x2000;
				break;
			case 0x60:
			case 0x61:
			case 0x62:
			case 0x63:
			case 0x64:
			case 0x65:
			case 0x66:
			case 0x67:
			case 0x68:
			case 0x69:
			case 0x6a:
			case 0x6b:
			case 0x6c:
			case 0x6d:
			case 0x6e:
			case 0x6f:
				altmem = ((z >> 2) & 0x1ffc) | 0x4000;
				break;
			case 0x70:
			case 0x71:
			case 0x72:
			case 0x73:
			case 0x74:
			case 0x75:
			case 0x76:
			case 0x77:
				altmem = ((z >> 1) & 0x1ffc) | 0x6000;
				break;
			case 0x78://uncompressed z = 0x3c000
			case 0x79:
			case 0x7a:
			case 0x7b:
				altmem = (z & 0x1ffc) | 0x8000;
				break;
			case 0x7c://uncompressed z = 0x3e000
			case 0x7d:
				altmem = ((z << 1) & 0x1ffc) | 0xa000;
				break;
			case 0x7e://uncompressed z = 0x3f000
				altmem = ((z << 2) & 0x1ffc) | 0xc000;
				break;
			case 0x7f://uncompressed z = 0x3f000
				altmem = ((z << 2) & 0x1ffc) | 0xe000;
				break;
		}

	m_z_com_table[z] = altmem;

	}
}

void n64_rdp::precalc_cvmask_derivatives(void)
{
	const uint8_t yarray[16] = {0, 0, 1, 0, 2, 0, 1, 0, 3, 0, 1, 0, 2, 0, 1, 0};
	const uint8_t xarray[16] = {0, 3, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};

	for (int32_t i = 0; i < 0x10000; i++)
	{
		m_compressed_cvmasks[i] = (i & 1) | ((i & 4) >> 1) | ((i & 0x20) >> 3) | ((i & 0x80) >> 4) |
		((i & 0x100) >> 4) | ((i & 0x400) >> 5) | ((i & 0x2000) >> 7) | ((i & 0x8000) >> 8);
	}

	for (int32_t i = 0; i < 0x100; i++)
	{
		uint16_t mask = decompress_cvmask_frombyte(i);
		cvarray[i].cvg = cvarray[i].cvbit = 0;
		cvarray[i].cvbit = (i >> 7) & 1;
		for (int32_t k = 0; k < 8; k++)
		{
			cvarray[i].cvg += ((i >> k) & 1);
		}

		uint16_t masky = 0;
		for (int32_t k = 0; k < 4; k++)
		{
			masky |= ((mask & (0xf000 >> (k << 2))) > 0) << k;
		}
		uint8_t offy = yarray[masky];

		uint16_t maskx = (mask & (0xf000 >> (offy << 2))) >> ((offy ^ 3) << 2);
		uint8_t offx = xarray[maskx];

		cvarray[i].xoff = offx;
		cvarray[i].yoff = offy;
	}
}

uint16_t n64_rdp::decompress_cvmask_frombyte(uint8_t x)
{
	uint16_t y = (x & 1) | ((x & 2) << 1) | ((x & 4) << 3) | ((x & 8) << 4) |
		((x & 0x10) << 4) | ((x & 0x20) << 5) | ((x & 0x40) << 7) | ((x & 0x80) << 8);
	return y;
}

// The CPU and DMA write to RDRAM without the RDP noticing, and a console then sets both ninth bits to the halfword's lowest bit.
// Here that happens as soon as the halfword isn't what the RDP has written last.
// TODO: this misses a write of the same value.  A cache line takes the other halfwords of its 16 bytes along, and an uncached
// store of a byte sets only that byte's ninth bit.
uint32_t n64_rdp::read_halfword(uint32_t index) const
{
	if (index > MEM16_LIMIT)
	{
		return 0;
	}
	const uint32_t value = RREADIDX16(index);
	const uint32_t written = m_written[index];
	return ((written >> 2) == value) ? written : ((value << 2) | ((value & 1) * 3));
}

void n64_rdp::write_halfword(uint32_t index, uint16_t value, uint32_t hidden)
{
	if (index <= MEM16_LIMIT)
	{
		RWRITEIDX16(index, value);
		m_written[index] = (uint32_t(value) << 2) | hidden;
	}
}

// hidden: one bit.  The halfword's other byte keeps its own.
void n64_rdp::write_byte(uint32_t address, uint8_t value, uint32_t hidden)
{
	const uint32_t before = read_halfword(address >> 1);
	const uint32_t after = (address & 1) ? ((before & ~0x3fd) | (value << 2) | hidden) : ((before & ~0x3fc02) | (value << 10) | (hidden << 1));
	write_halfword(address >> 1, after >> 2, after & 3);
}

void n64_rdp::z_store(uint32_t zcurpixel, uint32_t z, uint32_t enc)
{
	write_halfword(zcurpixel, m_z_com_table[z & 0x3ffff] | (enc >> 2), enc & 3);
}

int32_t n64_rdp::normalize_dzpix(int32_t sum)
{
	if (sum & 0xc000)
	{
		return 0x8000;
	}
	if (!(sum & 0xffff))
	{
		return 1;
	}
	for(int32_t count = 0x2000; count > 0; count >>= 1)
	{
		if (sum & count)
		{
			return(count << 1);
		}
	}
	return 0;
}

uint32_t n64_rdp::dz_compress(uint32_t value)
{
	// the numbers of all bits that are set, ORed; only for a power of two is that the bit's own
	uint32_t j = 0;
	for (int32_t bit = 0; bit < 16; bit++)
	{
		if (BIT(value, bit))
		{
			j |= bit;
		}
	}
	return j;
}

// The noise isn't random on a console: it comes from twelve shift registers that run from power-on, some with the pixel
// pipeline and some with the clock.  Without exact timing, these are random numbers in the same places.  Of each pixel's:
//  0-2   the combiner's NOISE in the first cycle
//  3-5   the same in the second cycle
//  6-8   alpha dither and alpha compare
//  9-17  colour dither, three bits each for red, green and blue; alpha compare takes some of them too
static inline int32_t noise_color(uint32_t noise, int cycle)
{
	return (BIT(noise, cycle ? 3 : 0, 3) << 6) | 0x20;
}

static int32_t noise_threshold(uint32_t noise)
{
	const uint32_t a = BIT(noise, 8), b = BIT(noise, 7), c = BIT(noise, 6);
	const uint32_t r0 = BIT(noise, 9), g0 = BIT(noise, 12), b0 = BIT(noise, 15), b1 = BIT(noise, 16), b2 = BIT(noise, 17);
	return ((b ^ c) << 7) | ((a ^ c) << 6) | ((a ^ b) << 5) | ((a ^ b2) << 4) | ((b ^ r0) << 3) | ((c ^ g0) << 2) | ((a ^ b1) << 1) | (b ^ b0);
}

// The matrices belong to the image, whatever shape is drawn
void n64_rdp::get_dither_values(int32_t x, int32_t y, uint32_t noise, color_t& cdith, int32_t& adith, const other_modes_t& modes)
{
	const int32_t dithindex = ((y & 3) << 2) | (x & 3);
	const int32_t entry = BIT(modes.rgb_dither_sel, 0) ? s_bayer_matrix[dithindex] : s_magic_matrix[dithindex];

	if (modes.rgb_dither_sel == 2)
	{
		cdith.set(0, BIT(noise, 9, 3), BIT(noise, 12, 3), BIT(noise, 15, 3));
	}
	else
	{
		cdith.set_all(entry);
	}

	switch (modes.alpha_dither_sel)
	{
		case 0: adith = entry; break;
		case 1: adith = entry ^ 7; break;
		case 2: adith = BIT(noise, 6, 3); break;
		case 3: adith = 0; break;
	}
}

int32_t CLAMP(int32_t in, int32_t min, int32_t max)
{
	if(in < min) return min;
	if(in > max) return max;
	return in;
}

bool n64_rdp::z_compare(uint32_t zcurpixel, uint32_t sz, uint16_t dzpix, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	bool force_coplanar = false;
	sz &= 0x3ffff;

	uint32_t oz;
	uint32_t dzmem;
	uint32_t zval;
	int32_t rawdzmem;

	if (object.m_other_modes.z_compare_en)
	{
		// 14 bits of Z and four of delta Z
		const uint32_t stored = read_halfword(zcurpixel);
		oz = m_z_complete_dec_table[stored >> 4];
		zval = stored >> 2;
		rawdzmem = stored & 0xf;
		dzmem = 1 << rawdzmem;
	}
	else
	{
		oz = 0;
		dzmem = 1 << 0xf;
		zval = 0x3;
		rawdzmem = 0xf;
	}

	userdata->m_dzpix_enc = dz_compress(dzpix & 0xffff);
	userdata->m_shift_a = CLAMP(userdata->m_dzpix_enc - rawdzmem, 0, 4);
	userdata->m_shift_b = CLAMP(rawdzmem - userdata->m_dzpix_enc, 0, 4);
	userdata->m_dzmem_enc = rawdzmem;

	int32_t precision_factor = (zval >> 13) & 0xf;
	if (precision_factor < 3)
	{
		int32_t dzmemmodifier = 16 >> precision_factor;
		if (dzmem == 0x8000)
		{
			force_coplanar = true;
		}
		dzmem <<= 1;
		if (dzmem <= dzmemmodifier)
		{
			dzmem = dzmemmodifier;
		}
		if (!dzmem)
		{
			dzmem = 0xffff;
		}
	}
	if (dzmem > 0x8000)
	{
		dzmem = 0xffff;
	}

	uint32_t dznew = std::bit_floor(dzmem | dzpix);
	uint32_t dznotshift = dznew;
	dznew <<= 3;

	bool farther = (sz + dznew) >= oz;
	bool infront = sz < oz;

	if (force_coplanar)
	{
		farther = true;
	}

	bool overflow = ((userdata->m_current_mem_cvg + userdata->m_current_pix_cvg) & 8) > 0;
	userdata->m_blend_enable = (object.m_other_modes.force_blend || (!overflow && object.m_other_modes.antialias_en && farther)) ? 1 : 0;
	userdata->m_pre_wrap = overflow;

	int32_t cvgcoeff = 0;
	uint32_t dzenc = 0;

	if (object.m_other_modes.z_mode == 1 && infront && farther && overflow)
	{
		dzenc = dz_compress(dznotshift & 0xffff);
		cvgcoeff = ((oz >> dzenc) - (sz >> dzenc)) & 0xf;
		userdata->m_current_pix_cvg = ((cvgcoeff * userdata->m_current_pix_cvg) >> 3) & 0xf;
	}

	if (!object.m_other_modes.z_compare_en)
	{
		return true;
	}

	int32_t diff = (int32_t)sz - (int32_t)dznew;
	bool nearer = diff <= (int32_t)oz;
	bool max = (oz == 0x3ffff);
	if (force_coplanar)
	{
		nearer = true;
	}

	switch(object.m_other_modes.z_mode)
	{
	case 0:
		return (max || (overflow ? infront : nearer));
	case 1:
		return (max || (overflow ? infront : nearer));
	case 2:
		return (infront || max);
	case 3:
		return (farther && nearer && !max);
	}

	return false;
}

/*****************************************************************************/

uint64_t n64_rdp::read_data(uint32_t address)
{
	if (m_status & 0x1)     // XBUS_DMEM_DMA enabled
	{
		return (uint64_t(m_dmem[(address & 0xfff) / 4]) << 32) | m_dmem[((address + 4) & 0xfff) / 4];
	}
	else
	{
		return (uint64_t(m_rdram[((address & 0xffffff) / 4)]) << 32) | m_rdram[(((address + 4) & 0xffffff) / 4)];
	}
}

char const *const  n64_rdp::s_image_format[] = { "RGBA", "YUV", "CI", "IA", "I", "???", "???", "???" };
char const *const  n64_rdp::s_image_size[] = { "4-bit", "8-bit", "16-bit", "32-bit" };

int32_t const n64_rdp::s_rdp_command_length[64] =
{
	8,          // 0x00, No Op
	8,          // 0x01, ???
	8,          // 0x02, ???
	8,          // 0x03, ???
	8,          // 0x04, ???
	8,          // 0x05, ???
	8,          // 0x06, ???
	8,          // 0x07, ???
	32,         // 0x08, Non-Shaded Triangle
	32+16,      // 0x09, Non-Shaded, Z-Buffered Triangle
	32+64,      // 0x0a, Textured Triangle
	32+64+16,   // 0x0b, Textured, Z-Buffered Triangle
	32+64,      // 0x0c, Shaded Triangle
	32+64+16,   // 0x0d, Shaded, Z-Buffered Triangle
	32+64+64,   // 0x0e, Shaded+Textured Triangle
	32+64+64+16,// 0x0f, Shaded+Textured, Z-Buffered Triangle
	8,          // 0x10, ???
	8,          // 0x11, ???
	8,          // 0x12, ???
	8,          // 0x13, ???
	8,          // 0x14, ???
	8,          // 0x15, ???
	8,          // 0x16, ???
	8,          // 0x17, ???
	8,          // 0x18, ???
	8,          // 0x19, ???
	8,          // 0x1a, ???
	8,          // 0x1b, ???
	8,          // 0x1c, ???
	8,          // 0x1d, ???
	8,          // 0x1e, ???
	8,          // 0x1f, ???
	8,          // 0x20, ???
	8,          // 0x21, ???
	8,          // 0x22, ???
	8,          // 0x23, ???
	16,         // 0x24, Texture_Rectangle
	16,         // 0x25, Texture_Rectangle_Flip
	8,          // 0x26, Sync_Load
	8,          // 0x27, Sync_Pipe
	8,          // 0x28, Sync_Tile
	8,          // 0x29, Sync_Full
	8,          // 0x2a, Set_Key_GB
	8,          // 0x2b, Set_Key_R
	8,          // 0x2c, Set_Convert
	8,          // 0x2d, Set_Scissor
	8,          // 0x2e, Set_Prim_Depth
	8,          // 0x2f, Set_Other_Modes
	8,          // 0x30, Load_TLUT
	8,          // 0x31, ???
	8,          // 0x32, Set_Tile_Size
	8,          // 0x33, Load_Block
	8,          // 0x34, Load_Tile
	8,          // 0x35, Set_Tile
	8,          // 0x36, Fill_Rectangle
	8,          // 0x37, Set_Fill_Color
	8,          // 0x38, Set_Fog_Color
	8,          // 0x39, Set_Blend_Color
	8,          // 0x3a, Set_Prim_Color
	8,          // 0x3b, Set_Env_Color
	8,          // 0x3c, Set_Combine
	8,          // 0x3d, Set_Texture_Image
	8,          // 0x3e, Set_Mask_Image
	8           // 0x3f, Set_Color_Image
};

namespace {

std::string disassemble_vertices(const std::string &op_name, int32_t lft, const uint64_t *cmd_buf)
{
	const float yl = ((cmd_buf[0] >> 32) & 0x1fff) / 4.0f;
	const float ym = ((cmd_buf[0] >> 16) & 0x1fff) / 4.0f;
	const float yh = ((cmd_buf[0] >> 0) & 0x1fff) / 4.0f;

	const float xl = int32_t(cmd_buf[1] >> 32) / 65536.0f;
	const float xh = int32_t(cmd_buf[2] >> 32) / 65536.0f;
	const float xm = int32_t(cmd_buf[3] >> 32) / 65536.0f;

	// (Currently?) not displayed
	[[maybe_unused]] const float dxldy = int32_t(cmd_buf[1]) / 65536.0f;
	[[maybe_unused]] const float dxhdy = int32_t(cmd_buf[2]) / 65536.0f;
	[[maybe_unused]] const float dxmdy = int32_t(cmd_buf[3]) / 65536.0f;

	return util::string_format("%-20s   %d, XL: %4.4f, XM: %4.4f, XH: %4.4f, YL: %4.4f, YM: %4.4f, YH: %4.4f\n", op_name, lft, xl, xm, xh, yl, ym, yh);
}

std::string disassemble_rgb(const uint64_t *cmd_buf)
{
	const float rt = int32_t(((cmd_buf[4] >> 32) & 0xffff0000) | ((cmd_buf[6] >> 48) & 0xffff)) / 65536.0f;
	const float gt = int32_t((((cmd_buf[4] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[6] >> 32) & 0xffff)) / 65536.0f;
	const float bt = int32_t((cmd_buf[4] & 0xffff0000) | ((cmd_buf[6] >> 16) & 0xffff)) / 65536.0f;
	const float at = int32_t(((cmd_buf[4] & 0x0000ffff) << 16) | (cmd_buf[6] & 0xffff)) / 65536.0f;
	const float drdx = int32_t(((cmd_buf[5] >> 32) & 0xffff0000) | ((cmd_buf[7] >> 48) & 0xffff)) / 65536.0f;
	const float dgdx = int32_t((((cmd_buf[5] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[7] >> 32) & 0xffff)) / 65536.0f;
	const float dbdx = int32_t((cmd_buf[5] & 0xffff0000) | ((cmd_buf[7] >> 16) & 0xffff)) / 65536.0f;
	const float dadx = int32_t(((cmd_buf[5] & 0x0000ffff) << 16) | (cmd_buf[7] & 0xffff)) / 65536.0f;
	const float drde = int32_t(((cmd_buf[8] >> 32) & 0xffff0000) | ((cmd_buf[10] >> 48) & 0xffff)) / 65536.0f;
	const float dgde = int32_t((((cmd_buf[8] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[10] >> 32) & 0xffff)) / 65536.0f;
	const float dbde = int32_t((cmd_buf[8] & 0xffff0000) | ((cmd_buf[10] >> 16) & 0xffff)) / 65536.0f;
	const float dade = int32_t(((cmd_buf[8] & 0x0000ffff) << 16) | (cmd_buf[10] & 0xffff)) / 65536.0f;
	const float drdy = int32_t(((cmd_buf[9] >> 32) & 0xffff0000) | ((cmd_buf[11] >> 48) & 0xffff)) / 65536.0f;
	const float dgdy = int32_t((((cmd_buf[9] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[11] >> 32) & 0xffff)) / 65536.0f;
	const float dbdy = int32_t((cmd_buf[9] & 0xffff0000) | ((cmd_buf[11] >> 16) & 0xffff)) / 65536.0f;
	const float dady = int32_t(((cmd_buf[9] & 0x0000ffff) << 16) | (cmd_buf[11] & 0xffff)) / 65536.0f;

	std::ostringstream buffer;
	buffer << "                             ";
	util::stream_format(buffer, "                       R: %4.4f, G: %4.4f, B: %4.4f, A: %4.4f\n", rt, gt, bt, at);
	buffer << "                             ";
	util::stream_format(buffer, "                       DRDX: %4.4f, DGDX: %4.4f, DBDX: %4.4f, DADX: %4.4f\n", drdx, dgdx, dbdx, dadx);
	buffer << "                             ";
	util::stream_format(buffer, "                       DRDE: %4.4f, DGDE: %4.4f, DBDE: %4.4f, DADE: %4.4f\n", drde, dgde, dbde, dade);
	buffer << "                             ";
	util::stream_format(buffer, "                       DRDY: %4.4f, DGDY: %4.4f, DBDY: %4.4f, DADY: %4.4f\n", drdy, dgdy, dbdy, dady);
	return std::move(buffer).str();
}

std::string disassemble_stw(const uint64_t *cmd_buf)
{
	const float s = int32_t(((cmd_buf[4] >> 32) & 0xffff0000) | ((cmd_buf[6] >> 48) & 0xffff)) / 65536.0f;
	const float t = int32_t((((cmd_buf[4] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[6] >> 32) & 0xffff)) / 65536.0f;
	const float w = int32_t((cmd_buf[4] & 0xffff0000) | ((cmd_buf[6] >> 16) & 0xffff)) / 65536.0f;
	const float dsdx = int32_t(((cmd_buf[5] >> 32) & 0xffff0000) | ((cmd_buf[7] >> 48) & 0xffff)) / 65536.0f;
	const float dtdx = int32_t((((cmd_buf[5] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[7] >> 32) & 0xffff)) / 65536.0f;
	const float dwdx = int32_t((cmd_buf[5] & 0xffff0000) | ((cmd_buf[7] >> 16) & 0xffff)) / 65536.0f;
	const float dsde = int32_t(((cmd_buf[8] >> 32) & 0xffff0000) | ((cmd_buf[10] >> 48) & 0xffff)) / 65536.0f;
	const float dtde = int32_t((((cmd_buf[8] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[10] >> 32) & 0xffff)) / 65536.0f;
	const float dwde = int32_t((cmd_buf[8] & 0xffff0000) | ((cmd_buf[10] >> 16) & 0xffff)) / 65536.0f;
	const float dsdy = int32_t(((cmd_buf[9] >> 32) & 0xffff0000) | ((cmd_buf[11] >> 48) & 0xffff)) / 65536.0f;
	const float dtdy = int32_t((((cmd_buf[9] >> 32) & 0x0000ffff) << 16) | ((cmd_buf[11] >> 32) & 0xffff)) / 65536.0f;
	const float dwdy = int32_t((cmd_buf[9] & 0xffff0000) | ((cmd_buf[11] >> 16) & 0xffff)) / 65536.0f;

	std::ostringstream buffer;
	buffer << "                             ";
	util::stream_format(buffer, "                       S: %4.4f, T: %4.4f, W: %4.4f\n", s, t, w);
	buffer << "                             ";
	util::stream_format(buffer, "                       DSDX: %4.4f, DTDX: %4.4f, DWDX: %4.4f\n", dsdx, dtdx, dwdx);
	buffer << "                             ";
	util::stream_format(buffer, "                       DSDE: %4.4f, DTDE: %4.4f, DWDE: %4.4f\n", dsde, dtde, dwde);
	buffer << "                             ";
	util::stream_format(buffer, "                       DSDY: %4.4f, DTDY: %4.4f, DWDY: %4.4f\n", dsdy, dtdy, dwdy);
	return std::move(buffer).str();
}

} // anonymous namespace

std::string n64_rdp::disassemble(const uint64_t *cmd_buf)
{
	std::ostringstream buffer;

	const int32_t tile = (cmd_buf[0] >> 56) & 0x7;
	auto sl = util::string_format("%4.2f", ((cmd_buf[0] >> 44) & 0xfff) / 4.0f);
	auto tl = util::string_format("%4.2f", ((cmd_buf[0] >> 32) & 0xfff) / 4.0f);
	auto sh = util::string_format("%4.2f", ((cmd_buf[0] >> 12) & 0xfff) / 4.0f);
	auto th = util::string_format("%4.2f", ((cmd_buf[0] >>  0) & 0xfff) / 4.0f);

	const char* format = s_image_format[(cmd_buf[0] >> 53) & 0x7];
	const char* size = s_image_size[(cmd_buf[0] >> 51) & 0x3];

	const uint32_t r = (cmd_buf[0] >> 24) & 0xff;
	const uint32_t g = (cmd_buf[0] >> 16) & 0xff;
	const uint32_t b = (cmd_buf[0] >>  8) & 0xff;
	const uint32_t a = (cmd_buf[0] >>  0) & 0xff;

	const uint32_t command = (cmd_buf[0] >> 56) & 0x3f;
	switch (command)
	{
		case 0x00:  buffer << "No Op"; break;
		case 0x08:      // Tri_NoShade
		{
			const int32_t lft = (cmd_buf[0] >> 55) & 0x1;
			buffer << disassemble_vertices("Tri_NoShade", lft, cmd_buf);
			break;
		}
		case 0x09:      // Tri_NoShadeZ
		{
			const int32_t lft = (cmd_buf[0] >> 55) & 0x1;
			buffer << disassemble_vertices("Tri_NoShadeZ", lft, cmd_buf);
			break;
		}
		case 0x0a:      // Tri_Tex
		{
			const int32_t lft = (cmd_buf[0] >> 55) & 0x1;
			buffer << disassemble_vertices("Tri_Tex", lft, cmd_buf);
			buffer << disassemble_stw(cmd_buf);
			break;
		}
		case 0x0b:      // Tri_TexZ
		{
			const int32_t lft = (cmd_buf[0] >> 55) & 0x1;
			buffer << disassemble_vertices("Tri_TexZ", lft, cmd_buf);
			buffer << disassemble_stw(cmd_buf);
			break;
		}
		case 0x0c:      // Tri_Shade
		{
			const int32_t lft = (cmd_buf[0] >> 23) & 0x1;
			buffer << disassemble_vertices("Tri_Shade", lft, cmd_buf);
			buffer << disassemble_rgb(cmd_buf);
			break;
		}
		case 0x0d:      // Tri_ShadeZ
		{
			const int32_t lft = (cmd_buf[0] >> 23) & 0x1;
			buffer << disassemble_vertices("Tri_ShadeZ", lft, cmd_buf);
			buffer << disassemble_rgb(cmd_buf);
			break;
		}
		case 0x0e:      // Tri_TexShade
		{
			const int32_t lft = (cmd_buf[0] >> 23) & 0x1;
			buffer << disassemble_vertices("Tri_TexShade", lft, cmd_buf);
			buffer << disassemble_rgb(cmd_buf);
			buffer << disassemble_stw(cmd_buf);
			break;
		}
		case 0x0f:      // Tri_TexShadeZ
		{
			const int32_t lft = (cmd_buf[0] >> 23) & 0x1;
			buffer << disassemble_vertices("Tri_TexShadeZ", lft, cmd_buf);
			buffer << disassemble_rgb(cmd_buf);
			buffer << disassemble_stw(cmd_buf);
			break;
		}
		case 0x24:
		case 0x25:
		{
			const float s = int16_t((cmd_buf[1] >> 48) & 0xffff) / 32.0f;
			const float t = int16_t((cmd_buf[1] >> 32) & 0xffff) / 32.0f;
			const float dsdx = int16_t((cmd_buf[1] >> 16) & 0xffff) / 1024.0f;
			const float dtdy = int16_t((cmd_buf[1] >> 0) & 0xffff) / 1024.0f;

			if (command == 0x24)
					util::stream_format(buffer, "Texture_Rectangle      %d, %s, %s, %s, %s,  %4.4f, %4.4f, %4.4f, %4.4f", tile, sh, th, sl, tl, s, t, dsdx, dtdy);
			else
					util::stream_format(buffer, "Texture_Rectangle_Flip %d, %s, %s, %s, %s,  %4.4f, %4.4f, %4.4f, %4.4f", tile, sh, th, sl, tl, s, t, dsdx, dtdy);

			break;
		}
		case 0x26:  buffer << "Sync_Load"; break;
		case 0x27:  buffer << "Sync_Pipe"; break;
		case 0x28:  buffer << "Sync_Tile"; break;
		case 0x29:  buffer << "Sync_Full"; break;
		case 0x2d:  util::stream_format(buffer, "Set_Scissor            %s, %s, %s, %s", sl, tl, sh, th); break;
		case 0x2e:  util::stream_format(buffer, "Set_Prim_Depth         %04X, %04X", uint32_t(cmd_buf[0] >> 16) & 0xffff, (uint32_t)cmd_buf[0] & 0xffff); break;
		case 0x2f:  util::stream_format(buffer, "Set_Other_Modes        %08X %08X", uint32_t(cmd_buf[0] >> 32), (uint32_t)cmd_buf[0]); break;
		case 0x30:  util::stream_format(buffer, "Load_TLUT              %d, %s, %s, %s, %s", tile, sl, tl, sh, th); break;
		case 0x32:  util::stream_format(buffer, "Set_Tile_Size          %d, %s, %s, %s, %s", tile, sl, tl, sh, th); break;
		case 0x33:  util::stream_format(buffer, "Load_Block             %d, %03X, %03X, %03X, %03X", tile, uint32_t(cmd_buf[0] >> 44) & 0xfff, uint32_t(cmd_buf[0] >> 32) & 0xfff, uint32_t(cmd_buf[0] >> 12) & 0xfff, uint32_t(cmd_buf[0]) & 0xfff); break;
		case 0x34:  util::stream_format(buffer, "Load_Tile              %d, %s, %s, %s, %s", tile, sl, tl, sh, th); break;
		case 0x35:  util::stream_format(buffer, "Set_Tile               %d, %s, %s, %d, %04X", tile, format, size, (uint32_t(cmd_buf[0] >> 41) & 0x1ff) * 8, (uint32_t(cmd_buf[0] >> 32) & 0x1ff) * 8); break;
		case 0x36:  util::stream_format(buffer, "Fill_Rectangle         %s, %s, %s, %s", sh, th, sl, tl); break;
		case 0x37:  util::stream_format(buffer, "Set_Fill_Color         R: %d, G: %d, B: %d, A: %d", r, g, b, a); break;
		case 0x38:  util::stream_format(buffer, "Set_Fog_Color          R: %d, G: %d, B: %d, A: %d", r, g, b, a); break;
		case 0x39:  util::stream_format(buffer, "Set_Blend_Color        R: %d, G: %d, B: %d, A: %d", r, g, b, a); break;
		case 0x3a:  util::stream_format(buffer, "Set_Prim_Color         %d, %d, R: %d, G: %d, B: %d, A: %d", uint32_t(cmd_buf[0] >> 40) & 0x1f, uint32_t(cmd_buf[0] >> 32) & 0xff, r, g, b, a); break;
		case 0x3b:  util::stream_format(buffer, "Set_Env_Color          R: %d, G: %d, B: %d, A: %d", r, g, b, a); break;
		case 0x3c:  util::stream_format(buffer, "Set_Combine            %08X %08X", uint32_t(cmd_buf[0] >> 32), (uint32_t)cmd_buf[0]); break;
		case 0x3d:  util::stream_format(buffer, "Set_Texture_Image      %s, %s, %d, %08X", format, size, (uint32_t(cmd_buf[0] >> 32) & 0x1ff) + 1, (uint32_t)cmd_buf[0]); break;
		case 0x3e:  util::stream_format(buffer, "Set_Mask_Image         %08X", (uint32_t)cmd_buf[0]); break;
		case 0x3f:  util::stream_format(buffer, "Set_Color_Image        %s, %s, %d, %08X", format, size, (uint32_t(cmd_buf[0] >> 32) & 0x1ff) + 1, (uint32_t)cmd_buf[0]); break;
		default:    util::stream_format(buffer, "Unknown (%08X %08X)", uint32_t(cmd_buf[0] >> 32), (uint32_t)cmd_buf[0]); break;
	}

	return std::move(buffer).str();
}

/*****************************************************************************/

static uint32_t rightcvghex(uint32_t x, uint32_t fmask)
{
	uint32_t stickybit = ((x >> 1) & 0x1fff) > 0;
	uint32_t covered = ((x >> 14) & 3) + stickybit;
	covered = (0xf0 >> covered) & 0xf;
	return (covered & fmask);
}

static uint32_t leftcvghex(uint32_t x, uint32_t fmask)
{
	uint32_t stickybit = ((x >> 1) & 0x1fff) > 0;
	uint32_t covered = ((x >> 14) & 3) + stickybit;
	covered = 0xf >> covered;
	return (covered & fmask);
}

// left and right: where the four quarter lines begin and end, already inside the scissor
void n64_rdp::compute_cvg(rdp_span_aux& userdata, const int32_t* left, const int32_t* right, const bool* valid)
{
	for (int32_t i = 0; i < 4; i++)
	{
		if (!valid[i] || (left[i] >= right[i]))
		{
			continue;
		}

		const int32_t first = left[i] >> 16;
		const int32_t last = right[i] >> 16;
		const uint32_t fmask = (i & 1) ? 5 : 0xa;
		const int32_t maskshift = (i ^ 3) << 2;
		if (first == last)
		{
			userdata.m_cvg[first] |= (leftcvghex(left[i], fmask) & rightcvghex(right[i], fmask)) << maskshift;
			continue;
		}
		userdata.m_cvg[first] |= leftcvghex(left[i], fmask) << maskshift;
		for (int32_t x = first + 1; x < last; x++)
		{
			userdata.m_cvg[x] |= fmask << maskshift;
		}
		userdata.m_cvg[last] |= rightcvghex(right[i], fmask) << maskshift;
	}
}

void n64_rdp::draw_triangle(uint64_t *cmd_buf, bool shade, bool texture, bool zbuffer, bool rect)
{
	// Edges, then eight words of shade, eight of texture and two of Z.  A triangle without one of these gets its own first
	// word for each of the words that are missing.
	constexpr int32_t shade_base = 4;
	constexpr int32_t texture_base = 12;
	constexpr int32_t zbuffer_base = 20;
	uint64_t full_cmd[22];
	const uint64_t* cmd_data = m_temp_rect_data;
	if (!rect)
	{
		const uint64_t* source = cmd_buf + 4;
		std::copy_n(cmd_buf, 4, full_cmd);
		std::fill(std::begin(full_cmd) + 4, std::end(full_cmd), cmd_buf[0]);
		if (shade)
		{
			std::copy_n(source, 8, &full_cmd[shade_base]);
			source += 8;
		}
		if (texture)
		{
			std::copy_n(source, 8, &full_cmd[texture_base]);
			source += 8;
		}
		if (zbuffer)
		{
			std::copy_n(source, 2, &full_cmd[zbuffer_base]);
		}
		cmd_data = full_cmd;
	}
	const uint64_t w1 = cmd_data[0];

	int32_t flip = int32_t(w1 >> 55) & 1;
	m_misc_state.m_max_level = uint32_t(w1 >> 51) & 7;
	int32_t tilenum = int32_t(w1 >> 48) & 0x7;

	int32_t dsdiff = 0, dtdiff = 0, dwdiff = 0, drdiff = 0, dgdiff = 0, dbdiff = 0, dadiff = 0, dzdiff = 0;
	int32_t dsdeh = 0, dtdeh = 0, dwdeh = 0, drdeh = 0, dgdeh = 0, dbdeh = 0, dadeh = 0, dzdeh = 0;
	int32_t dsdxh = 0, dtdxh = 0, dwdxh = 0, drdxh = 0, dgdxh = 0, dbdxh = 0, dadxh = 0, dzdxh = 0;
	int32_t dsdyh = 0, dtdyh = 0, dwdyh = 0, drdyh = 0, dgdyh = 0, dbdyh = 0, dadyh = 0, dzdyh = 0;

	uint64_t w2 = cmd_data[1];
	uint64_t w3 = cmd_data[2];
	uint64_t w4 = cmd_data[3];

	int32_t yl = int32_t(w1 >> 32) & 0x3fff;
	int32_t ym = int32_t(w1 >> 16) & 0x3fff;
	int32_t yh = int32_t(w1 >>  0) & 0x3fff;
	int32_t xl = (int32_t)(w2 >> 32) & 0x3fffffff;
	int32_t xh = (int32_t)(w3 >> 32) & 0x3fffffff;
	int32_t xm = (int32_t)(w4 >> 32) & 0x3fffffff;
	// Inverse slopes in 16.16 format
	int32_t dxldy = (int32_t)w2;
	int32_t dxhdy = (int32_t)w3;
	int32_t dxmdy = (int32_t)w4;

	if (yl & 0x2000)  yl |= 0xffffc000;
	if (ym & 0x2000)  ym |= 0xffffc000;
	if (yh & 0x2000)  yh |= 0xffffc000;

	// edges have 28 bits, and come back in from the other side if they run out of them
	auto const wrap_edge = [] (int32_t x) { return int32_t(uint32_t(x) << 4) >> 4; };
	xl = wrap_edge(xl);
	xm = wrap_edge(xm);
	xh = wrap_edge(xh);

	int32_t r    = int32_t(((cmd_data[shade_base] >> 32) & 0xffff0000) | ((cmd_data[shade_base + 2] >> 48) & 0x0000ffff));
	int32_t g    = int32_t(((cmd_data[shade_base] >> 16) & 0xffff0000) | ((cmd_data[shade_base + 2] >> 32) & 0x0000ffff));
	int32_t b    = int32_t( (cmd_data[shade_base]        & 0xffff0000) | ((cmd_data[shade_base + 2] >> 16) & 0x0000ffff));
	int32_t a    = int32_t(((cmd_data[shade_base] << 16) & 0xffff0000) |  (cmd_data[shade_base + 2]        & 0x0000ffff));
	const int32_t drdx = int32_t(((cmd_data[shade_base + 1] >> 32) & 0xffff0000) | ((cmd_data[shade_base + 3] >> 48) & 0x0000ffff));
	const int32_t dgdx = int32_t(((cmd_data[shade_base + 1] >> 16) & 0xffff0000) | ((cmd_data[shade_base + 3] >> 32) & 0x0000ffff));
	const int32_t dbdx = int32_t( (cmd_data[shade_base + 1]        & 0xffff0000) | ((cmd_data[shade_base + 3] >> 16) & 0x0000ffff));
	const int32_t dadx = int32_t(((cmd_data[shade_base + 1] << 16) & 0xffff0000) |  (cmd_data[shade_base + 3]        & 0x0000ffff));
	const int32_t drde = int32_t(((cmd_data[shade_base + 4] >> 32) & 0xffff0000) | ((cmd_data[shade_base + 6] >> 48) & 0x0000ffff));
	const int32_t dgde = int32_t(((cmd_data[shade_base + 4] >> 16) & 0xffff0000) | ((cmd_data[shade_base + 6] >> 32) & 0x0000ffff));
	const int32_t dbde = int32_t( (cmd_data[shade_base + 4]        & 0xffff0000) | ((cmd_data[shade_base + 6] >> 16) & 0x0000ffff));
	const int32_t dade = int32_t(((cmd_data[shade_base + 4] << 16) & 0xffff0000) |  (cmd_data[shade_base + 6]        & 0x0000ffff));
	const int32_t drdy = int32_t(((cmd_data[shade_base + 5] >> 32) & 0xffff0000) | ((cmd_data[shade_base + 7] >> 48) & 0x0000ffff));
	const int32_t dgdy = int32_t(((cmd_data[shade_base + 5] >> 16) & 0xffff0000) | ((cmd_data[shade_base + 7] >> 32) & 0x0000ffff));
	const int32_t dbdy = int32_t( (cmd_data[shade_base + 5]        & 0xffff0000) | ((cmd_data[shade_base + 7] >> 16) & 0x0000ffff));
	const int32_t dady = int32_t(((cmd_data[shade_base + 5] << 16) & 0xffff0000) |  (cmd_data[shade_base + 7]        & 0x0000ffff));

	int32_t s    = int32_t(((cmd_data[texture_base] >> 32) & 0xffff0000) | ((cmd_data[texture_base+ 2 ] >> 48) & 0x0000ffff));
	int32_t t    = int32_t(((cmd_data[texture_base] >> 16) & 0xffff0000) | ((cmd_data[texture_base+ 2 ] >> 32) & 0x0000ffff));
	int32_t w    = int32_t( (cmd_data[texture_base]        & 0xffff0000) | ((cmd_data[texture_base+ 2 ] >> 16) & 0x0000ffff));
	const int32_t dsdx = int32_t(((cmd_data[texture_base + 1] >> 32) & 0xffff0000) | ((cmd_data[texture_base + 3] >> 48) & 0x0000ffff));
	const int32_t dtdx = int32_t(((cmd_data[texture_base + 1] >> 16) & 0xffff0000) | ((cmd_data[texture_base + 3] >> 32) & 0x0000ffff));
	const int32_t dwdx = int32_t( (cmd_data[texture_base + 1]        & 0xffff0000) | ((cmd_data[texture_base + 3] >> 16) & 0x0000ffff));
	const int32_t dsde = int32_t(((cmd_data[texture_base + 4] >> 32) & 0xffff0000) | ((cmd_data[texture_base + 6] >> 48) & 0x0000ffff));
	const int32_t dtde = int32_t(((cmd_data[texture_base + 4] >> 16) & 0xffff0000) | ((cmd_data[texture_base + 6] >> 32) & 0x0000ffff));
	const int32_t dwde = int32_t( (cmd_data[texture_base + 4]        & 0xffff0000) | ((cmd_data[texture_base + 6] >> 16) & 0x0000ffff));
	const int32_t dsdy = int32_t(((cmd_data[texture_base + 5] >> 32) & 0xffff0000) | ((cmd_data[texture_base + 7] >> 48) & 0x0000ffff));
	const int32_t dtdy = int32_t(((cmd_data[texture_base + 5] >> 16) & 0xffff0000) | ((cmd_data[texture_base + 7] >> 32) & 0x0000ffff));
	const int32_t dwdy = int32_t( (cmd_data[texture_base + 5]        & 0xffff0000) | ((cmd_data[texture_base + 7] >> 16) & 0x0000ffff));

	int32_t z    = int32_t(cmd_data[zbuffer_base] >> 32);
	const int32_t dzdx = int32_t(cmd_data[zbuffer_base]);
	const int32_t dzde = int32_t(cmd_data[zbuffer_base+1] >> 32);
	const int32_t dzdy = int32_t(cmd_data[zbuffer_base+1]);

	const int32_t dzdy_dz = (dzdy >> 16) & 0xffff;
	const int32_t dzdx_dz = (dzdx >> 16) & 0xffff;

	extent_t spans[4096];
#ifdef MAME_DEBUG
	memset(spans, 0xcc, sizeof(spans));
#endif

	m_span_base.m_span_drdy = drdy;
	m_span_base.m_span_dgdy = dgdy;
	m_span_base.m_span_dbdy = dbdy;
	m_span_base.m_span_dady = dady;
	m_span_base.m_span_dzdy = m_other_modes.z_source_sel ? 0 : dzdy;

	uint32_t temp_dzpix = ((dzdy_dz & 0x8000) ? ((~dzdy_dz) & 0x7fff) : dzdy_dz) + ((dzdx_dz & 0x8000) ? ((~dzdx_dz) & 0x7fff) : dzdx_dz);
	m_span_base.m_span_dr = drdx & ~0x1f;
	m_span_base.m_span_dg = dgdx & ~0x1f;
	m_span_base.m_span_db = dbdx & ~0x1f;
	m_span_base.m_span_da = dadx & ~0x1f;
	m_span_base.m_span_ds = dsdx & ~0x1f;
	m_span_base.m_span_dt = dtdx & ~0x1f;
	m_span_base.m_span_dw = dwdx & ~0x1f;
	m_span_base.m_span_dz = m_other_modes.z_source_sel ? 0 : dzdx;
	m_span_base.m_span_dsdy = dsdy & ~0x7fff;
	m_span_base.m_span_dtdy = dtdy & ~0x7fff;
	m_span_base.m_span_dwdy = dwdy & ~0x7fff;
	m_span_base.m_span_dzpix = m_dzpix_normalize[temp_dzpix & 0xffff];

	int32_t xleft_inc = (dxmdy >> 2) & ~1;
	int32_t xright_inc = (dxhdy >> 2) & ~1;

	int32_t xright = xh & ~1;
	int32_t xleft = xm & ~1;

	const int32_t sign_dxhdy = (dxhdy & 0x80000000) ? 1 : 0;
	const int32_t do_offset = !(sign_dxhdy ^ (flip));

	if (do_offset)
	{
		dsdeh = dsde >> 9;  dsdyh = dsdy >> 9;
		dtdeh = dtde >> 9;  dtdyh = dtdy >> 9;
		dwdeh = dwde >> 9;  dwdyh = dwdy >> 9;
		drdeh = drde >> 9;  drdyh = drdy >> 9;
		dgdeh = dgde >> 9;  dgdyh = dgdy >> 9;
		dbdeh = dbde >> 9;  dbdyh = dbdy >> 9;
		dadeh = dade >> 9;  dadyh = dady >> 9;
		dzdeh = dzde >> 9;  dzdyh = dzdy >> 9;

		dsdiff = (dsdeh << 8) + (dsdeh << 7) - (dsdyh << 8) - (dsdyh << 7);
		dtdiff = (dtdeh << 8) + (dtdeh << 7) - (dtdyh << 8) - (dtdyh << 7);
		dwdiff = (dwdeh << 8) + (dwdeh << 7) - (dwdyh << 8) - (dwdyh << 7);
		drdiff = (drdeh << 8) + (drdeh << 7) - (drdyh << 8) - (drdyh << 7);
		dgdiff = (dgdeh << 8) + (dgdeh << 7) - (dgdyh << 8) - (dgdyh << 7);
		dbdiff = (dbdeh << 8) + (dbdeh << 7) - (dbdyh << 8) - (dbdyh << 7);
		dadiff = (dadeh << 8) + (dadeh << 7) - (dadyh << 8) - (dadyh << 7);
		dzdiff = (dzdeh << 8) + (dzdeh << 7) - (dzdyh << 8) - (dzdyh << 7);
	}
	else
	{
		dsdiff = dtdiff = dwdiff = drdiff = dgdiff = dbdiff = dadiff = dzdiff = 0;
	}

	dsdxh = (dsdx >> 8) & ~1;
	dtdxh = (dtdx >> 8) & ~1;
	dwdxh = (dwdx >> 8) & ~1;
	drdxh = (drdx >> 8) & ~1;
	dgdxh = (dgdx >> 8) & ~1;
	dbdxh = (dbdx >> 8) & ~1;
	dadxh = (dadx >> 8) & ~1;
	dzdxh = (dzdx >> 8) & ~1;

	const int32_t ycur = yh & ~3;
	const int32_t ylfar = yl | 3;
	const int32_t ldflag = (sign_dxhdy ^ flip) ? 0 : 3;
	// the scissor in quarter lines and in the edges' units
	const int32_t clipy1 = m_scissor.m_yh;
	const int32_t clipy2 = m_scissor.m_yl;
	const int32_t clipx1 = m_scissor.m_xh << 14;
	const int32_t clipx2 = m_scissor.m_xl << 14;

	// Trivial reject
	if ((ycur >= clipy2) || (ylfar < clipy1))
	{
		return;
	}

	// in copy mode, a line starts with the same texel wherever it starts inside of a pixel
	const bool copy = m_other_modes.cycle_type == CYCLE_TYPE_COPY;

	rdp_poly_state* object = nullptr;
	rdp_span_aux* previous = nullptr;   // the line above, if it has pixels
	bool first_line = true;
	int32_t left[4];
	int32_t right[4];
	bool valid[4];

	for (int32_t k = ycur; (k <= ylfar) && ((k >> 2) <= ((clipy2 - 1) >> 2)); k++)
	{
		if (k == ym)
		{
			xleft = xl & ~1;
			xleft_inc = (dxldy >> 2) & ~1;
		}

		const int32_t spanidx = (k - ycur) >> 2;
		const int32_t spix = k & 3;

		if ((spanidx < 4096) && ((k >> 2) >= (clipy1 >> 2)))
		{
			left[spix] = flip ? xright : xleft;
			right[spix] = flip ? xleft : xright;
			valid[spix] = (k >= yh) && (k < yl) && (k >= clipy1) && (k < clipy2);

			if (spix == 0)
			{
				if (!object)
				{
					object = &object_data().next();
					std::copy_n(m_tmem.get(), 0x1000, object->m_tmem);
				}

				if ((m_aux_buf_ptr + sizeof(rdp_span_aux)) > EXTENT_AUX_COUNT)
				{
					fatalerror("n64_rdp::draw_triangle: span aux buffer overflow\n");
				}
				rdp_span_aux* const userdata = reinterpret_cast<rdp_span_aux*>(m_aux_buf.get() + m_aux_buf_ptr);
				m_aux_buf_ptr += sizeof(rdp_span_aux);
				spans[spanidx].userdata = userdata;

				userdata->m_blend_color = m_blend_color;
				userdata->m_prim_color = m_prim_color;
				userdata->m_env_color = m_env_color;
				userdata->m_fog_color = m_fog_color;
				userdata->m_key_center = m_key_center;
				userdata->m_key_scale = m_key_scale;
				userdata->m_key_width = m_key_width;
				userdata->m_prim_lod_fraction = m_prim_lod_fraction;
				userdata->m_k4 = m_k4;
				userdata->m_k5 = m_k5;

				// Setup color combiner data for this scanline
				color_inputs_t& inputs = userdata->m_color_inputs;
				set_suba_input_rgb(&inputs.combiner_rgbsub_a[0], m_combine.sub_a_rgb0, userdata);
				set_subb_input_rgb(&inputs.combiner_rgbsub_b[0], m_combine.sub_b_rgb0, userdata);
				set_mul_input_rgb(&inputs.combiner_rgbmul[0], m_combine.mul_rgb0, userdata);
				set_add_input_rgb(&inputs.combiner_rgbadd[0], m_combine.add_rgb0, userdata);
				set_sub_input_alpha(&inputs.combiner_alphasub_a[0], m_combine.sub_a_a0, userdata);
				set_sub_input_alpha(&inputs.combiner_alphasub_b[0], m_combine.sub_b_a0, userdata);
				set_mul_input_alpha(&inputs.combiner_alphamul[0], m_combine.mul_a0, userdata);
				set_sub_input_alpha(&inputs.combiner_alphaadd[0], m_combine.add_a0, userdata);
				inputs.combiner_rgbmul_alpha[0] = (m_combine.mul_rgb0 >= 7) && (m_combine.mul_rgb0 <= 12);

				set_suba_input_rgb(&inputs.combiner_rgbsub_a[1], m_combine.sub_a_rgb1, userdata);
				set_subb_input_rgb(&inputs.combiner_rgbsub_b[1], m_combine.sub_b_rgb1, userdata);
				set_mul_input_rgb(&inputs.combiner_rgbmul[1], m_combine.mul_rgb1, userdata);
				set_add_input_rgb(&inputs.combiner_rgbadd[1], m_combine.add_rgb1, userdata);
				set_sub_input_alpha(&inputs.combiner_alphasub_a[1], m_combine.sub_a_a1, userdata);
				set_sub_input_alpha(&inputs.combiner_alphasub_b[1], m_combine.sub_b_a1, userdata);
				set_mul_input_alpha(&inputs.combiner_alphamul[1], m_combine.mul_a1, userdata);
				set_sub_input_alpha(&inputs.combiner_alphaadd[1], m_combine.add_a1, userdata);
				inputs.combiner_rgbmul_alpha[1] = (m_combine.mul_rgb1 >= 7) && (m_combine.mul_rgb1 <= 12);
			}

			rdp_span_aux* const userdata = reinterpret_cast<rdp_span_aux*>(spans[spanidx].userdata);

			if (spix == ldflag)
			{
				const int32_t xfrac = copy ? 0 : ((xright >> 8) & 0xff);
				auto const start = [xfrac] (int32_t value, int32_t diff, int32_t dxh) { return int32_t(((uint32_t(value) & ~0x1ff) + diff - (xfrac * dxh)) & ~0x3ff); };
				userdata->m_start_x = xright >> 16;
				spans[spanidx].param[SPAN_R].start = start(r, drdiff, drdxh);
				spans[spanidx].param[SPAN_G].start = start(g, dgdiff, dgdxh);
				spans[spanidx].param[SPAN_B].start = start(b, dbdiff, dbdxh);
				spans[spanidx].param[SPAN_A].start = start(a, dadiff, dadxh);
				spans[spanidx].param[SPAN_S].start = start(s, dsdiff, dsdxh);
				spans[spanidx].param[SPAN_T].start = start(t, dtdiff, dtdxh);
				spans[spanidx].param[SPAN_W].start = start(w, dwdiff, dwdxh);
				spans[spanidx].param[SPAN_Z].start = start(z, dzdiff, dzdxh);
			}

			if (spix == 3)
			{
				// A line that is wholly beside the scissor is left out.  Quarter lines above and below the shape count for that.
				bool beside_left = true;
				bool beside_right = true;
				bool visible = false;
				int32_t first = 0x3ff;
				int32_t last = 0;
				for (int32_t i = 0; i < 4; i++)
				{
					beside_left = beside_left && (right[i] < clipx1);
					beside_right = beside_right && (left[i] >= clipx2);

					// quarter lines with crossed edges don't count, but that's only noticed in whole quarter pixels
					valid[i] = valid[i] && ((left[i] >> 14) <= (right[i] >> 14));
					if (valid[i])
					{
						// (not std::clamp, as the scissor can be turned around)
						left[i] = std::min(std::max(left[i], clipx1), clipx2);
						right[i] = std::min(std::max(right[i], clipx1), clipx2);
						first = std::min(first, left[i] >> 16);
						last = std::max(last, right[i] >> 16);
						visible = true;
					}
				}
				const int32_t scanline = k >> 2;
				if (beside_left || beside_right || (scanline < 0) || (first > last) || (m_scissor.m_field && ((scanline & 1) != (m_scissor.m_odd ? 1 : 0))))
				{
					visible = false;
				}

				userdata->m_visible = visible;
				userdata->m_has_next_line = false;
				if (visible)
				{
					userdata->m_first_line = first_line;
					first_line = false;
					spans[spanidx].startx = flip ? last : first;
					spans[spanidx].stopx = flip ? first : last;
					std::fill(&userdata->m_cvg[first], &userdata->m_cvg[last] + 1, 0);
					compute_cvg(*userdata, left, right, valid);

					if (previous)
					{
						previous->m_has_next_line = true;
						previous->m_next_line_stw[0] = spans[spanidx].param[SPAN_S].start;
						previous->m_next_line_stw[1] = spans[spanidx].param[SPAN_T].start;
						previous->m_next_line_stw[2] = spans[spanidx].param[SPAN_W].start;
					}
				}
				else
				{
					spans[spanidx].startx = spans[spanidx].stopx = 0;
				}
				previous = visible ? userdata : nullptr;
			}
		}

		if (spix == 3)
		{
			r += drde;
			g += dgde;
			b += dbde;
			a += dade;
			s += dsde;
			t += dtde;
			w += dwde;
			z += dzde;
		}
		xleft = wrap_edge(xleft + xleft_inc);
		xright = wrap_edge(xright + xright_inc);
	}

	if (object)
	{
		render_spans(ycur >> 2, ylfar >> 2, tilenum, flip ? true : false, spans, rect, object);
	}
	m_aux_buf_ptr = 0;  // Spans can be reused once render completes
	//wait("draw_triangle");
}

/*****************************************************************************/

////////////////////////
// RDP COMMANDS
////////////////////////

void n64_rdp::triangle(uint64_t *cmd_buf, bool shade, bool texture, bool zbuffer)
{
	draw_triangle(cmd_buf, shade, texture, zbuffer, false);
}

void n64_rdp::cmd_tex_rect(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	const uint64_t w2 = cmd_buf[1];

	const uint64_t tilenum = (w1 >> 24) & 0x7;
	const uint64_t xh = (w1 >> 12) & 0xfff;
	const uint64_t xl = (w1 >> 44) & 0xfff;
	const uint64_t yh = (w1 >>  0) & 0xfff;
	uint64_t yl       = (w1 >> 32) & 0xfff;

	const uint64_t s  = (w2 >> 48) & 0xffff;
	const uint64_t t  = (w2 >> 32) & 0xffff;
	const uint64_t dsdx = SIGN16((w2 >> 16) & 0xffff);
	const uint64_t dtdy = SIGN16((w2 >>  0) & 0xffff);

	if (m_other_modes.cycle_type == CYCLE_TYPE_FILL || m_other_modes.cycle_type == CYCLE_TYPE_COPY)
	{
		yl |= 3;
	}

	const uint64_t xlint = (xl >> 2) & 0x3ff;
	const uint64_t xhint = (xh >> 2) & 0x3ff;

	uint64_t* ewdata = m_temp_rect_data;
	ewdata[0] = ((uint64_t)0x24 << 56) | ((0x80L | tilenum) << 48) | (yl << 32) | (yl << 16) | yh;   // command, flipped, tile, yl
	ewdata[1] = (xlint << 48) | ((xl & 3) << 46);               // xl, xl frac, dxldy (0), dxldy frac (0)
	ewdata[2] = (xhint << 48) | ((xh & 3) << 46);               // xh, xh frac, dxhdy (0), dxhdy frac (0)
	ewdata[3] = (xlint << 48) | ((xl & 3) << 46);               // xm, xm frac, dxmdy (0), dxmdy frac (0)
	memset(&ewdata[4], 0, 8 * sizeof(uint64_t));                // shade
	ewdata[12] = (s << 48) | (t << 32);                         // s, t, w (0)
	ewdata[13] = (dsdx >> 5) << 48;                             // dsdx, dtdx, dwdx (0)
	ewdata[14] = 0;                                             // s frac (0), t frac (0), w frac (0)
	ewdata[15] = (dsdx & 0x1f) << 59;                           // dsdx frac, dtdx frac, dwdx frac (0)
	ewdata[16] = ((dtdy >> 5) & 0xffff) << 32;                  // dsde, dtde, dwde (0)
	ewdata[17] = ((dtdy >> 5) & 0xffff) << 32;                  // dsdy, dtdy, dwdy (0)
	ewdata[18] = ((dtdy & 0x1f) << 11) << 32;                   // dsde frac, dtde frac, dwde frac (0)
	ewdata[19] = ((dtdy & 0x1f) << 11) << 32;                   // dsdy frac, dtdy frac, dwdy frac (0)
	ewdata[20] = ewdata[21] = 0;                                // depth

	draw_triangle(cmd_buf, true, true, false, true);
}

void n64_rdp::cmd_tex_rect_flip(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	const uint64_t w2 = cmd_buf[1];

	const uint64_t tilenum  = (w1 >> 24) & 0x7;
	const uint64_t xh = (w1 >> 12) & 0xfff;
	const uint64_t xl = (w1 >> 44) & 0xfff;
	const uint64_t yh = (w1 >>  0) & 0xfff;
	uint64_t yl       = (w1 >> 32) & 0xfff;

	const uint64_t s  = (w2 >> 48) & 0xffff;
	const uint64_t t  = (w2 >> 32) & 0xffff;
	const uint64_t dsdx = SIGN16((w2 >> 16) & 0xffff);
	const uint64_t dtdy = SIGN16((w2 >>  0) & 0xffff);

	if (m_other_modes.cycle_type == CYCLE_TYPE_FILL || m_other_modes.cycle_type == CYCLE_TYPE_COPY)
	{
		yl |= 3;
	}

	const uint64_t xlint = (xl >> 2) & 0x3ff;
	const uint64_t xhint = (xh >> 2) & 0x3ff;

	uint64_t* ewdata = m_temp_rect_data;
	ewdata[0] = ((uint64_t)0x25 << 56) | ((0x80L | tilenum) << 48) | (yl << 32) | (yl << 16) | yh;   // command, flipped, tile, yl
	ewdata[1] = (xlint << 48) | ((xl & 3) << 46);               // xl, xl frac, dxldy (0), dxldy frac (0)
	ewdata[2] = (xhint << 48) | ((xh & 3) << 46);               // xh, xh frac, dxhdy (0), dxhdy frac (0)
	ewdata[3] = (xlint << 48) | ((xl & 3) << 46);               // xm, xm frac, dxmdy (0), dxmdy frac (0)
	memset(&ewdata[4], 0, 8 * sizeof(uint64_t));                // shade
	ewdata[12] = (s << 48) | (t << 32);                         // s, t, w (0)
	ewdata[13] = ((dtdy >> 5) & 0xffff) << 32;                  // dsdx, dtdx, dwdx (0)
	ewdata[14] = 0;                                             // s frac (0), t frac (0), w frac (0)
	ewdata[15] = ((dtdy & 0x1f) << 43);                         // dsdx frac, dtdx frac, dwdx frac (0)
	ewdata[16] = (dsdx >> 5) << 48;                             // dsde, dtde, dwde (0)
	ewdata[17] = (dsdx >> 5) << 48;                             // dsdy, dtdy, dwdy (0)
	ewdata[18] = (dsdx & 0x1f) << 59;                           // dsde frac, dtde frac, dwde frac (0)
	ewdata[19] = (dsdx & 0x1f) << 59;                           // dsdy frac, dtdy frac, dwdy frac (0)
	ewdata[20] = ewdata[21] = 0;                                // depth

	draw_triangle(cmd_buf, true, true, false, true);
}

void n64_rdp::cmd_sync_load(uint64_t *cmd_buf)
{
	//wait("SyncLoad");
}

void n64_rdp::cmd_sync_pipe(uint64_t *cmd_buf)
{
	//wait("SyncPipe");
	m_clocks += 50;
}

void n64_rdp::cmd_sync_tile(uint64_t *cmd_buf)
{
	//wait("SyncTile");
}

void n64_rdp::cmd_sync_full(uint64_t *cmd_buf)
{
	//wait("SyncFull");
	m_n64_periphs->dp_full_sync();
}

void n64_rdp::cmd_set_key_gb(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_key_width.set_g(uint32_t(w1 >> 44) & 0xfff);
	m_key_width.set_b(uint32_t(w1 >> 32) & 0xfff);
	m_key_center.set_g(uint32_t(w1 >> 24) & 0xff);
	m_key_scale.set_g(uint32_t(w1 >> 16) & 0xff);
	m_key_center.set_b(uint32_t(w1 >>  8) & 0xff);
	m_key_scale.set_b(uint32_t(w1 >>  0) & 0xff);
}

void n64_rdp::cmd_set_key_r(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_key_width.set_r(uint32_t(w1 >> 16) & 0xfff);
	m_key_center.set_r(uint32_t(w1 >>  8) & 0xff);
	m_key_scale.set_r(uint32_t(w1 >>  0) & 0xff);
}

void n64_rdp::cmd_set_fill_color32(uint64_t *cmd_buf)
{
	//wait("SetFillColor");
	m_fill_color = (uint32_t)cmd_buf[0];
}

void n64_rdp::cmd_set_convert(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];

	for (int32_t i = 0; i < 4; i++)
	{
		const int32_t k = int32_t(w1 >> (45 - (i * 9))) & 0x1ff;
		m_convert[i] = (int32_t(SIGN9(k)) << 1) + 1;
	}
	m_k4.set_all(int32_t(w1 >> 9) & 0x1ff);
	m_k5.set_all(int32_t(w1 >> 0) & 0x1ff);
}

void n64_rdp::cmd_set_scissor(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];

	m_scissor.m_xh = (w1 >> 44) & 0xfff;
	m_scissor.m_yh = (w1 >> 32) & 0xfff;
	m_scissor.m_field = BIT(w1, 25);
	m_scissor.m_odd = BIT(w1, 24);
	m_scissor.m_xl = (w1 >> 12) & 0xfff;
	m_scissor.m_yl = (w1 >>  0) & 0xfff;
}

void n64_rdp::cmd_set_prim_depth(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_misc_state.m_primitive_z = (uint16_t)(w1 >> 16) & 0x7fff;
	m_misc_state.m_primitive_dz = uint16_t(w1);
}

void n64_rdp::cmd_set_other_modes(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	//wait("SetOtherModes");
	m_other_modes.cycle_type       = (w1 >> 52) & 0x3; // 01
	m_other_modes.persp_tex_en     = (w1 >> 51) & 1; // 1
	m_other_modes.detail_tex_en    = (w1 >> 50) & 1; // 0
	m_other_modes.sharpen_tex_en   = (w1 >> 49) & 1; // 0
	m_other_modes.tex_lod_en       = (w1 >> 48) & 1; // 0
	m_other_modes.en_tlut          = (w1 >> 47) & 1; // 0
	m_other_modes.tlut_type        = (w1 >> 46) & 1; // 0
	m_other_modes.sample_type      = (w1 >> 45) & 1; // 1
	m_other_modes.mid_texel        = (w1 >> 44) & 1; // 0
	m_other_modes.bi_lerp0         = (w1 >> 43) & 1; // 1
	m_other_modes.bi_lerp1         = (w1 >> 42) & 1; // 1
	m_other_modes.convert_one      = (w1 >> 41) & 1; // 0
	m_other_modes.key_en           = (w1 >> 40) & 1; // 0
	m_other_modes.rgb_dither_sel   = (w1 >> 38) & 0x3; // 00
	m_other_modes.alpha_dither_sel = (w1 >> 36) & 0x3; // 01
	m_other_modes.blend_m1a_0      = (w1 >> 30) & 0x3; // 11
	m_other_modes.blend_m1a_1      = (w1 >> 28) & 0x3; // 00
	m_other_modes.blend_m1b_0      = (w1 >> 26) & 0x3; // 10
	m_other_modes.blend_m1b_1      = (w1 >> 24) & 0x3; // 00
	m_other_modes.blend_m2a_0      = (w1 >> 22) & 0x3; // 00
	m_other_modes.blend_m2a_1      = (w1 >> 20) & 0x3; // 01
	m_other_modes.blend_m2b_0      = (w1 >> 18) & 0x3; // 00
	m_other_modes.blend_m2b_1      = (w1 >> 16) & 0x3; // 01
	m_other_modes.force_blend      = (w1 >> 14) & 1; // 0
	m_other_modes.alpha_cvg_select = (w1 >> 13) & 1; // 1
	m_other_modes.cvg_times_alpha  = (w1 >> 12) & 1; // 0
	m_other_modes.z_mode           = (w1 >> 10) & 0x3; // 00
	m_other_modes.cvg_dest         = (w1 >> 8) & 0x3; // 00
	m_other_modes.color_on_cvg     = (w1 >> 7) & 1; // 0
	m_other_modes.image_read_en    = (w1 >> 6) & 1; // 1
	m_other_modes.z_update_en      = (w1 >> 5) & 1; // 1
	m_other_modes.z_compare_en     = (w1 >> 4) & 1; // 1
	m_other_modes.antialias_en     = (w1 >> 3) & 1; // 1
	m_other_modes.z_source_sel     = (w1 >> 2) & 1; // 0
	m_other_modes.dither_alpha_en  = (w1 >> 1) & 1; // 0
	m_other_modes.alpha_compare_en = (w1 >> 0) & 1; // 0
	m_other_modes.alpha_dither_mode = (m_other_modes.alpha_compare_en << 1) | m_other_modes.dither_alpha_en;
}

// Put 64 bits into TMEM.  Odd lines have the two halves swapped, and 32-bit RGBA and YUV have half of it in the upper half
// of TMEM.  s counts 16-bit words.
void n64_rdp::store_tmem(const n64_tile_t& tile, uint32_t line, uint32_t s, const uint16_t (&words)[4])
{
	uint16_t* const tmem = get_tmem16();
	const uint32_t odd = (line & 1) << 1;
	const uint32_t start = ((((tile.line * (line & 0xff)) & 0x1ff) + tile.tmem) << 2) + (s & 0x7ff);
	const uint32_t first = start & 0x7fd;

	// of the four memories, each 16 bits wide, that take a word each
	uint32_t places[4];
	for (uint32_t i = 0; i < 4; i++)
	{
		const uint32_t place = ((first + i) & 0x7ff) ^ odd;
		places[place & 3] = place & 0x3ff;
	}

	const bool yuv = tile.format == FORMAT_YUV;
	if (yuv || ((tile.format == FORMAT_RGBA) && (tile.size == PIXEL_SIZE_32BIT)))
	{
		const uint32_t* const pair = &places[(BIT(s, 1) != (line & 1)) ? 2 : 0];
		for (uint32_t i = 0; i < 2; i++)
		{
			const uint16_t w0 = words[i << 1];
			const uint16_t w1 = words[(i << 1) + 1];
			tmem[pair[i] ^ WORD_ADDR_XOR] = yuv ? ((w0 & 0xff00) | (w1 >> 8)) : w0;
			tmem[(pair[i] | 0x400) ^ WORD_ADDR_XOR] = yuv ? ((w0 << 8) | (w1 & 0xff)) : w1;
		}
	}
	else
	{
		for (uint32_t i = 0; i < 4; i++)
		{
			tmem[(places[i] | (first & 0x400)) ^ WORD_ADDR_XOR] = words[i ^ odd];
		}
	}
}

// All loads take 64 bits at a time.  The image's size says how many texels that is, the tile's size and format where they go.
// What's left of the last 64 bits of a row is filled up with what comes next in memory.  th is DxT for a block.
void n64_rdp::load_tmem(uint32_t tilenum, int32_t sl, int32_t tl, int32_t sh, int32_t th, bool block, bool tlut)
{
	n64_tile_t& tile = m_tiles[tilenum];
	tile.s.lo = sl;
	tile.t.lo = tl;
	tile.s.hi = sh;
	tile.t.hi = th;

	// a block's S has a sign in its twelve bits
	if (block ? ((sh ^ 0x800) < (sl ^ 0x800)) : ((sh < sl) || ((th | 3) <= tl)))
	{
		return;
	}

	const int32_t size = m_misc_state.m_ti_size;
	const int32_t texels = tlut ? 1 : (16 >> size);     // in 64 bits; a colour of a palette is stored four times
	const int32_t count = ((block ? (sh - sl) : ((sh >> 2) - (sl >> 2))) + 1) & 0xfff;
	const int32_t first_row = block ? (tl & 0x3ff) : (tl >> 2);
	const int32_t last_row = block ? first_row : (th >> 2);
	const int32_t first_texel = block ? sl : (sl >> 2);

	auto const read16 = [this] (uint32_t address) -> uint16_t
	{
		if (!(address & 1))
		{
			return U_RREADIDX16((address >> 1) & MEM16_LIMIT);
		}
		return (U_RREADADDR8(address & MEM8_LIMIT) << 8) | U_RREADADDR8((address + 1) & MEM8_LIMIT);
	};

	// The next primitive's first pixel gets what has been read last from the image, but taken as a texel.  Only 16-bit ones
	// have been tried on a console.
	if (size == PIXEL_SIZE_16BIT)
	{
		const uint16_t word = m_last_read[m_last_read_start];
		m_previous_memory.color.set(0, GETHICOL(word), GETMEDCOL(word), GETLOWCOL(word));
	}

	m_clocks += (last_row - first_row + 1) * memory_clocks(((count + texels - 1) / texels) * (tlut ? 2 : 8));

	m_capture.data_begin();

	for (int32_t row = first_row; row <= last_row; row++)
	{
		const uint32_t start = m_misc_state.m_ti_address + (((m_misc_state.m_ti_width * row + first_texel) << size) >> 1);
		for (int32_t i = 0; i < ((count + texels - 1) / texels); i++)
		{
			uint16_t words[4];
			if (tlut)
			{
				std::fill(std::begin(words), std::end(words), read16(start + (i << 1)));
				m_capture.data_block()->put16(words[0]);
			}
			else
			{
				for (int32_t j = 0; j < 4; j++)
				{
					words[j] = read16(start + (i << 3) + (j << 1));
				}

				// a capture has whole words of a block, but only the texels of a tile
				const int32_t bytes = block ? 8 : std::min(8, ((count << size) >> 1) - (i << 3));
				for (int32_t j = 0; j < bytes; j++)
				{
					m_capture.data_block()->put8(words[j >> 1] >> ((j & 1) ? 0 : 8));
				}
			}

			int32_t s = tlut ? (i * (64 >> size)) : (i * texels);
			if ((tile.size == PIXEL_SIZE_8BIT) || (tile.format == FORMAT_YUV))
			{
				s >>= 1;
			}
			else if (tile.size == PIXEL_SIZE_4BIT)
			{
				s >>= 2;
			}
			store_tmem(tile, block ? ((i * th) >> 11) : (row - first_row), s, words);
		}
	}

	m_capture.data_end();
}

void n64_rdp::cmd_load_tlut(uint64_t *cmd_buf)
{
	//wait("LoadTLUT");
	const uint64_t w1 = cmd_buf[0];
	load_tmem(int32_t(w1 >> 24) & 0x7, int32_t(w1 >> 44) & 0xfff, int32_t(w1 >> 32) & 0xfff, int32_t(w1 >> 12) & 0xfff, int32_t(w1 >> 0) & 0xfff, false, true);
}

void n64_rdp::cmd_set_tile_size(uint64_t *cmd_buf)
{
	//wait("SetTileSize");
	const uint64_t w1 = cmd_buf[0];
	n64_tile_t& tile = m_tiles[int32_t(w1 >> 24) & 0x7];

	tile.s.lo = int32_t(w1 >> 44) & 0xfff;
	tile.t.lo = int32_t(w1 >> 32) & 0xfff;
	tile.s.hi = int32_t(w1 >> 12) & 0xfff;
	tile.t.hi = int32_t(w1 >>  0) & 0xfff;
}

void n64_rdp::cmd_load_block(uint64_t *cmd_buf)
{
	//wait("LoadBlock");
	const uint64_t w1 = cmd_buf[0];
	load_tmem(int32_t(w1 >> 24) & 0x7, int32_t(w1 >> 44) & 0xfff, int32_t(w1 >> 32) & 0xfff, int32_t(w1 >> 12) & 0xfff, int32_t(w1 >> 0) & 0xfff, true, false);
}

void n64_rdp::cmd_load_tile(uint64_t *cmd_buf)
{
	//wait("LoadTile");
	const uint64_t w1 = cmd_buf[0];
	load_tmem(int32_t(w1 >> 24) & 0x7, int32_t(w1 >> 44) & 0xfff, int32_t(w1 >> 32) & 0xfff, int32_t(w1 >> 12) & 0xfff, int32_t(w1 >> 0) & 0xfff, false, false);
}

void n64_rdp::cmd_set_tile(uint64_t *cmd_buf)
{
	//wait("SetTile");
	const uint64_t w1 = cmd_buf[0];
	n64_tile_t& tile = m_tiles[int32_t(w1 >> 24) & 0x7];

	tile.format    = int32_t(w1 >> 53) & 0x7;
	tile.size      = int32_t(w1 >> 51) & 0x3;
	tile.line      = int32_t(w1 >> 41) & 0x1ff;
	tile.tmem      = int32_t(w1 >> 32) & 0x1ff;
	tile.palette   = int32_t(w1 >> 20) & 0xf;

	auto const set_axis = [] (n64_tile_axis_t& axis, uint32_t bits)
	{
		axis.shift  = BIT(bits, 0, 4);
		axis.mask   = std::min<uint32_t>(BIT(bits, 4, 4), 10);
		axis.mirror = BIT(bits, 8);
		axis.clamp  = BIT(bits, 9) || !axis.mask;
	};
	set_axis(tile.t, uint32_t(w1 >> 10) & 0x3ff);
	set_axis(tile.s, uint32_t(w1 >>  0) & 0x3ff);
}

void n64_rdp::cmd_fill_rect(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	const uint64_t xh = (w1 >> 12) & 0xfff;
	const uint64_t xl = (w1 >> 44) & 0xfff;
	const uint64_t yh = (w1 >>  0) & 0xfff;
	uint64_t yl       = (w1 >> 32) & 0xfff;

	if (m_other_modes.cycle_type == CYCLE_TYPE_FILL || m_other_modes.cycle_type == CYCLE_TYPE_COPY)
	{
		yl |= 3;
	}

	const uint64_t xlint = (xl >> 2) & 0x3ff;
	const uint64_t xhint = (xh >> 2) & 0x3ff;

	uint64_t* ewdata = m_temp_rect_data;
	ewdata[0] = ((uint64_t)0x3680 << 48) | (yl << 32) | (yl << 16) | yh; // command, flipped, tile, yl, ym, yh
	ewdata[1] = (xlint << 48) | ((xl & 3) << 46); // xl, xl frac, dxldy (0), dxldy frac (0)
	ewdata[2] = (xhint << 48) | ((xh & 3) << 46); // xh, xh frac, dxhdy (0), dxhdy frac (0)
	ewdata[3] = (xlint << 48) | ((xl & 3) << 46); // xm, xm frac, dxmdy (0), dxmdy frac (0)
	memset(&ewdata[4], 0, 18 * sizeof(uint64_t));//shade, texture, depth

	draw_triangle(cmd_buf, false, false, false, true);
}

void n64_rdp::cmd_set_fog_color(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_fog_color.set(uint8_t(w1), uint8_t(w1 >> 24), uint8_t(w1 >> 16), uint8_t(w1 >> 8));
}

void n64_rdp::cmd_set_blend_color(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_blend_color.set(uint8_t(w1), uint8_t(w1 >> 24), uint8_t(w1 >> 16), uint8_t(w1 >> 8));
}

void n64_rdp::cmd_set_prim_color(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_misc_state.m_min_level = uint32_t(w1 >> 40) & 0x1f;
	const uint8_t prim_lod_fraction(w1 >> 32);
	m_prim_lod_fraction.set(prim_lod_fraction, prim_lod_fraction, prim_lod_fraction, prim_lod_fraction);

	const uint8_t alpha(w1);
	m_prim_color.set(alpha, uint8_t(w1 >> 24), uint8_t(w1 >> 16), uint8_t(w1 >> 8));
}

void n64_rdp::cmd_set_env_color(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	const uint8_t alpha(w1);
	m_env_color.set(alpha, uint8_t(w1 >> 24), uint8_t(w1 >> 16), uint8_t(w1 >> 8));
}

void n64_rdp::cmd_set_combine(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_combine.sub_a_rgb0    = uint32_t(w1 >> 52) & 0xf;
	m_combine.mul_rgb0      = uint32_t(w1 >> 47) & 0x1f;
	m_combine.sub_a_a0      = uint32_t(w1 >> 44) & 0x7;
	m_combine.mul_a0        = uint32_t(w1 >> 41) & 0x7;
	m_combine.sub_a_rgb1    = uint32_t(w1 >> 37) & 0xf;
	m_combine.mul_rgb1      = uint32_t(w1 >> 32) & 0x1f;

	m_combine.sub_b_rgb0    = uint32_t(w1 >> 28) & 0xf;
	m_combine.sub_b_rgb1    = uint32_t(w1 >> 24) & 0xf;
	m_combine.sub_a_a1      = uint32_t(w1 >> 21) & 0x7;
	m_combine.mul_a1        = uint32_t(w1 >> 18) & 0x7;
	m_combine.add_rgb0      = uint32_t(w1 >> 15) & 0x7;
	m_combine.sub_b_a0      = uint32_t(w1 >> 12) & 0x7;
	m_combine.add_a0        = uint32_t(w1 >>  9) & 0x7;
	m_combine.add_rgb1      = uint32_t(w1 >>  6) & 0x7;
	m_combine.sub_b_a1      = uint32_t(w1 >>  3) & 0x7;
	m_combine.add_a1        = uint32_t(w1 >>  0) & 0x7;

	/*static const char *s_suba_rgb[16] = { "Combined", "TEX0C", "TEX1C", "PRIMC", "SHADEC", "ENVC", "ONE", "NOISE", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO" };
	static const char *s_subb_rgb[16] = { "Combined", "TEX0C", "TEX1C", "PRIMC", "SHADEC", "ENVC", "KEYC", "K4", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO" };
	static const char *s_mul_rgb[32] = { "Combined", "TEX0C", "TEX1C", "PRIMC", "SHADEC", "ENVC", "KEYS", "CombinedA", "TEX0A", "TEX1A", "PRIMA", "SHADEA", "ENVA", "LODF", "PLODF", "K5",
	    "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO", "ZERO" };
	static const char *s_add_rgb[8] = { "Combined", "TEX0C", "TEX1C", "PRIMC", "SHADEC", "ENVC", "ONE", "ZERO" };
	static const char *s_sub_a[16] = { "CombinedA", "TEX0A", "TEX1A", "PRIMA", "SHADEA", "ENVA", "ONE", "ZERO" };
	static const char *s_mul_a[16] = { "LODF", "TEX0A", "TEX1A", "PRIMA", "SHADEA", "ENVA", "PLODF", "ZERO" };
	printf("Cycle 0, Color: (%s - %s) * %s + %s\n", s_suba_rgb[m_combine.sub_a_rgb0], s_subb_rgb[m_combine.sub_b_rgb0], s_mul_rgb[m_combine.mul_rgb0], s_add_rgb[m_combine.add_rgb0]);
	printf("Cycle 0, Alpha: (%s - %s) * %s + %s\n", s_sub_a[m_combine.sub_a_a0], s_sub_a[m_combine.sub_b_a0], s_mul_a[m_combine.mul_a0], s_add_rgb[m_combine.add_a0]);
	printf("Cycle 1, Color: (%s - %s) * %s + %s\n", s_suba_rgb[m_combine.sub_a_rgb1], s_subb_rgb[m_combine.sub_b_rgb1], s_mul_rgb[m_combine.mul_rgb1], s_add_rgb[m_combine.add_rgb1]);
	printf("Cycle 1, Alpha: (%s - %s) * %s + %s\n\n", s_sub_a[m_combine.sub_a_a1], s_sub_a[m_combine.sub_b_a1], s_mul_a[m_combine.mul_a1], s_add_rgb[m_combine.add_a1]);*/
}

void n64_rdp::cmd_set_texture_image(uint64_t *cmd_buf)
{
	const uint64_t w1 = cmd_buf[0];
	m_misc_state.m_ti_format  = uint32_t(w1 >> 53) & 0x7;
	m_misc_state.m_ti_size    = uint32_t(w1 >> 51) & 0x3;
	m_misc_state.m_ti_width   = (uint32_t(w1 >> 32) & 0x3ff) + 1;
	m_misc_state.m_ti_address = uint32_t(w1) & 0x01ffffff;
}

void n64_rdp::cmd_set_mask_image(uint64_t *cmd_buf)
{
	//wait("SetMaskImage");
	const uint64_t w1 = cmd_buf[0];
	m_misc_state.m_zb_address = uint32_t(w1) & 0x01ffffff;
}

void n64_rdp::cmd_set_color_image(uint64_t *cmd_buf)
{
	//wait("SetColorImage");
	const uint64_t w1 = cmd_buf[0];
	m_misc_state.m_fb_format  = uint32_t(w1 >> 53) & 0x7;
	m_misc_state.m_fb_size    = uint32_t(w1 >> 51) & 0x3;
	m_misc_state.m_fb_width   = (uint32_t(w1 >> 32) & 0x3ff) + 1;
	m_misc_state.m_fb_address = uint32_t(w1) & 0x01ffffff;
}

/*****************************************************************************/

void n64_rdp::cmd_noop(uint64_t *cmd_buf)
{
	// Do nothing
}


void n64_rdp::process_command_list()
{
	int32_t length = m_end - m_current;

	if (length <= 0)
	{
		m_current = m_end;
		return;
	}

	//printf("length: %08x\n", (uint32_t)length); fflush(stdout);

	set_status(get_status() &~ DP_STATUS_FREEZE);

	uint64_t curr_cmd_buf[176];

	while (m_current < m_end)
	{
		uint32_t start = m_current;
		uint32_t buf_index = 0;
		curr_cmd_buf[buf_index++] = read_data(m_current & 0x1fffffff);
		uint8_t cmd = (curr_cmd_buf[0] >> 56) & 0x3f;

		if ((m_end - m_current) < s_rdp_command_length[cmd])
		{
			// Not enough data, continue waiting.
			break;
		}
		m_current += 8;

		while ((buf_index << 3) < s_rdp_command_length[cmd])
		{
			curr_cmd_buf[buf_index++] = read_data(m_current & 0x1fffffff);
			m_current += 8;
		}

		m_capture.command(&curr_cmd_buf[0], s_rdp_command_length[cmd] / 8);

		if (LOG_RDP_EXECUTION)
		{
			auto disassembly = disassemble(curr_cmd_buf);

			fprintf(rdp_exec, "%08X: %08X%08X   %s\n", start, (uint32_t)(curr_cmd_buf[0] >> 32), (uint32_t)curr_cmd_buf[0], disassembly.c_str());
			fflush(rdp_exec);
		}

		// execute the command
		switch(cmd)
		{
			case 0x00:  cmd_noop(curr_cmd_buf);           break;

			case 0x08:  triangle(curr_cmd_buf, false, false, false); break;
			case 0x09:  triangle(curr_cmd_buf, false, false,  true); break;
			case 0x0a:  triangle(curr_cmd_buf, false,  true, false); break;
			case 0x0b:  triangle(curr_cmd_buf, false,  true,  true); break;
			case 0x0c:  triangle(curr_cmd_buf,  true, false, false); break;
			case 0x0d:  triangle(curr_cmd_buf,  true, false,  true); break;
			case 0x0e:  triangle(curr_cmd_buf,  true,  true, false); break;
			case 0x0f:  triangle(curr_cmd_buf,  true,  true,  true); break;

			case 0x24:  cmd_tex_rect(curr_cmd_buf);       break;
			case 0x25:  cmd_tex_rect_flip(curr_cmd_buf);  break;

			case 0x26:  cmd_sync_load(curr_cmd_buf);      break;
			case 0x27:  cmd_sync_pipe(curr_cmd_buf);      break;
			case 0x28:  cmd_sync_tile(curr_cmd_buf);      break;
			case 0x29:  cmd_sync_full(curr_cmd_buf);      break;

			case 0x2a:  cmd_set_key_gb(curr_cmd_buf);     break;
			case 0x2b:  cmd_set_key_r(curr_cmd_buf);      break;

			case 0x2c:  cmd_set_convert(curr_cmd_buf);    break;
			case 0x3c:  cmd_set_combine(curr_cmd_buf);    break;
			case 0x2d:  cmd_set_scissor(curr_cmd_buf);    break;
			case 0x2e:  cmd_set_prim_depth(curr_cmd_buf); break;
			case 0x2f:  cmd_set_other_modes(curr_cmd_buf);break;

			case 0x30:  cmd_load_tlut(curr_cmd_buf);      break;
			case 0x33:  cmd_load_block(curr_cmd_buf);     break;
			case 0x34:  cmd_load_tile(curr_cmd_buf);      break;

			case 0x32:  cmd_set_tile_size(curr_cmd_buf);  break;
			case 0x35:  cmd_set_tile(curr_cmd_buf);       break;

			case 0x36:  cmd_fill_rect(curr_cmd_buf);      break;

			case 0x37:  cmd_set_fill_color32(curr_cmd_buf); break;
			case 0x38:  cmd_set_fog_color(curr_cmd_buf);  break;
			case 0x39:  cmd_set_blend_color(curr_cmd_buf);break;
			case 0x3a:  cmd_set_prim_color(curr_cmd_buf); break;
			case 0x3b:  cmd_set_env_color(curr_cmd_buf);  break;

			case 0x3d:  cmd_set_texture_image(curr_cmd_buf); break;
			case 0x3e:  cmd_set_mask_image(curr_cmd_buf);  break;
			case 0x3f:  cmd_set_color_image(curr_cmd_buf); break;
		}
	};
}

/*****************************************************************************/

n64_rdp::n64_rdp(n64_state &state, uint32_t* rdram, uint32_t* dmem)
	: poly_manager<uint32_t, rdp_poly_state, 8>(state.machine())
	, m_tex_pipe(*this)
	, m_machine(state.machine())
{
	ignore = false;
	dolog = false;

	m_rdram = rdram;
	m_dmem = dmem;

	m_aux_buf_ptr = 0;
	m_aux_buf = nullptr;
	std::fill(std::begin(m_convert), std::end(m_convert), 1);

	m_previous_combined.set(0, 0, 0, 0);
	m_previous_memory.color.set(0, 0, 0, 0);
	m_previous_memory.cvg = 7;
	m_previous_dzmem_enc = 0;

	m_start = 0;
	m_end = 0;
	m_current = 0;
	m_status = 0x88;
	m_clocks = 0;

	m_one.set(0x100, 0x100, 0x100, 0x100); // the combiner's; the blender's is different
	m_zero.set(0, 0, 0, 0);

	m_tmem = nullptr;

	m_n64_periphs = nullptr;

	std::fill(std::begin(m_last_read), std::end(m_last_read), 0);
	m_last_read_start = 0;
	std::fill(std::begin(m_line_hidden), std::end(m_line_hidden), 0);
	std::fill(std::begin(m_line_red), std::end(m_line_red), 0);
	m_line_painted = ~uint32_t(0);
	m_written = std::make_unique<uint32_t[]>(MEM16_LIMIT + 1);

	m_prim_lod_fraction.set(0, 0, 0, 0);
	z_build_com_table();

	memset(m_temp_rect_data, 0, sizeof(uint32_t) * 0x1000);

	for (int32_t i = 0; i < 0x4000; i++)
	{
		uint32_t exponent = (i >> 11) & 7;
		uint32_t mantissa = i & 0x7ff;
		m_z_complete_dec_table[i] = ((mantissa << m_z_dec_table[exponent].shift) + m_z_dec_table[exponent].add) & 0x3fffff;
	}

	precalc_cvmask_derivatives();

	for(int32_t i = 0; i < 32; i++)
	{
		m_replicated_rgba[i] = (i << 3) | ((i >> 2) & 7);
	}

	for(int32_t i = 0; i < 0x10000; i++)
	{
		m_dzpix_normalize[i] = (uint16_t)normalize_dzpix(i & 0xffff);
	}

	m_write_pixel[0] = &n64_rdp::write_pixel4;
	m_write_pixel[1] = &n64_rdp::write_pixel8;
	m_write_pixel[2] = &n64_rdp::write_pixel16;
	m_write_pixel[3] = &n64_rdp::write_pixel32;

	m_read_pixel[0] = &n64_rdp::read_pixel4;
	m_read_pixel[1] = &n64_rdp::read_pixel8;
	m_read_pixel[2] = &n64_rdp::read_pixel16;
	m_read_pixel[3] = &n64_rdp::read_pixel32;

	m_copy_pixel[0] = &n64_rdp::copy_pixel4;
	m_copy_pixel[1] = &n64_rdp::copy_pixel8;
	m_copy_pixel[2] = &n64_rdp::copy_pixel16;
	m_copy_pixel[3] = &n64_rdp::copy_pixel32;

	m_fill_pixel[0] = &n64_rdp::fill_pixel4;
	m_fill_pixel[1] = &n64_rdp::fill_pixel8;
	m_fill_pixel[2] = &n64_rdp::fill_pixel16;
	m_fill_pixel[3] = &n64_rdp::fill_pixel32;
}

// Which inputs the modes make use of.  (A - B) * C can only matter if A and B differ and C isn't zero.
static pipe_uses_t get_pipe_uses(const combine_modes_t& combine, const other_modes_t& modes, int32_t fb_size)
{
	struct cycle_uses { bool combined, texel0, texel1, lod, noise; };
	auto const get_cycle = [] (int32_t rgb_a, int32_t rgb_b, int32_t rgb_c, int32_t rgb_d, int32_t a_a, int32_t a_b, int32_t a_c, int32_t a_d, bool key)
	{
		// 6 and 7 are different things as A and as B
		const bool rgb = ((rgb_a != rgb_b) || (rgb_a == 6) || (rgb_a == 7)) && (rgb_c < 16);
		const bool alpha = (a_a != a_b) && (a_c != 7);
		auto const input = [&] (int32_t code)
		{
			return ((rgb || key) && (rgb_a == code)) || (rgb && ((rgb_b == code) || (rgb_c == code) || (rgb_c == (code + 7)))) || (rgb_d == code)
					|| (alpha && ((a_a == code) || (a_b == code))) || (a_d == code);
		};
		cycle_uses uses;
		uses.combined = input(0);
		uses.texel0 = input(1) || (alpha && (a_c == 1));
		uses.texel1 = input(2) || (alpha && (a_c == 2));
		uses.lod = (rgb && (rgb_c == 13)) || (alpha && (a_c == 0));
		uses.noise = rgb_a == 7;
		return uses;
	};
	const cycle_uses first = get_cycle(combine.sub_a_rgb0, combine.sub_b_rgb0, combine.mul_rgb0, combine.add_rgb0,
			combine.sub_a_a0, combine.sub_b_a0, combine.mul_a0, combine.add_a0, false);
	const cycle_uses last = get_cycle(combine.sub_a_rgb1, combine.sub_b_rgb1, combine.mul_rgb1, combine.add_rgb1,
			combine.sub_a_a1, combine.sub_b_a1, combine.mul_a1, combine.add_a1, modes.key_en);

	const bool two = modes.cycle_type == CYCLE_TYPE_2;
	pipe_uses_t uses;
	if (two)
	{
		// the second cycle has the second texel as TEXEL0, and the next pixel's first one as TEXEL1
		uses.m_texel1 = first.texel1 || last.texel0;
		uses.m_texel0 = first.texel0 || last.texel1 || (uses.m_texel1 && modes.convert_one);
		uses.m_lod = first.lod || last.lod;
		uses.m_noise = first.noise || last.noise;
		uses.m_combined = first.combined;
		uses.m_prev_memory = (modes.blend_m1a_0 == 1) || (modes.blend_m2a_0 == 1) || (modes.blend_m2b_0 == 1);
		uses.m_next = first.combined || last.texel1 || modes.alpha_compare_en || (modes.blend_m1b_1 == 2);
	}
	else
	{
		// there is only the next pixel's texel as TEXEL1
		uses.m_texel0 = last.texel0 || last.texel1;
		uses.m_texel1 = false;
		uses.m_lod = last.lod;
		uses.m_noise = last.noise;
		uses.m_combined = last.combined;
		uses.m_prev_memory = false;
		uses.m_next = last.combined || last.texel1;
	}
	uses.m_lod = uses.m_lod || (modes.tex_lod_en && (uses.m_texel0 || uses.m_texel1));
	uses.m_unpainted = fb_size < PIXEL_SIZE_16BIT;
	uses.m_noise = uses.m_noise || (modes.rgb_dither_sel == 2) || (modes.alpha_dither_sel == 2) || (modes.alpha_compare_en && modes.dither_alpha_en);
	return uses;
}

// How long a line takes, in the RDP's 62.5 MHz clocks.  made: the pixels from the major edge to the line's end, with those that the
// scissor hides and the one at the end that isn't covered.  visible: those inside the scissor.
//
// The steps of the pipeline are measured on a console.  For the memory there is one measurement: writing 32 bytes of a 32-bit
// image takes 14 clocks, which the pipeline only waits for if it is faster.
// TODO: the other accesses are assumed to take as long, and the setup of a triangle to take no time.  Fill and copy mode have
// the 64 bits a clock that Nintendo gives as their peak.
uint32_t n64_rdp::line_clocks(int32_t made, int32_t visible) const
{
	const uint32_t pixel_size = 1 << std::max<int32_t>(m_misc_state.m_fb_size - 1, 0);
	switch (m_other_modes.cycle_type)
	{
		case CYCLE_TYPE_FILL: return ((visible * pixel_size) + 7) / 8;
		case CYCLE_TYPE_COPY: return (made + 3) / 4;
	}

	const uint32_t steps = (m_other_modes.cycle_type == CYCLE_TYPE_2) ? ((made * 2) + 1) : made;
	const uint32_t bytes = (pixel_size * (m_other_modes.image_read_en ? 2 : 1)) + (m_other_modes.z_compare_en ? 2 : 0) + (m_other_modes.z_update_en ? 2 : 0);
	return std::max({ steps, uint32_t(9), memory_clocks(visible * bytes) });
}

void n64_rdp::render_spans(int32_t start, int32_t end, int32_t tilenum, bool flip, extent_t* spans, bool rect, rdp_poly_state* object)
{
	// the lines that the scissor touches; draw_triangle has cut their pixels already
	const rectangle clip(0, 0x3ff, m_scissor.m_yh >> 2, (m_scissor.m_yl - 1) >> 2);
	const int32_t first = std::max<int32_t>(start, clip.top());
	const int32_t last = std::min<int32_t>(end, clip.bottom());
	if (first > last)
	{
		wait("nothing visible"); // gives back the object
		return;
	}
	const extent_t* const extents = spans + (first - start);

	for (int32_t y = first; y <= last; y++)
	{
		const extent_t& extent = extents[y - first];
		const rdp_span_aux* const userdata = reinterpret_cast<const rdp_span_aux*>(extent.userdata);
		if (userdata->m_visible)
		{
			// X has 12 bits, and a line that starts past its end goes all the way round
			const int32_t made = (((extent.startx - userdata->m_start_x) * (flip ? 1 : -1)) & 0xfff) + 1;
			m_clocks += line_clocks(made, std::abs(extent.startx - extent.stopx) + 1);
		}
	}

	object->m_rdp = this;
	object->m_misc_state = m_misc_state;
	object->m_other_modes = m_other_modes;
	object->m_uses = get_pipe_uses(m_combine, m_other_modes, m_misc_state.m_fb_size);
	object->m_span_base = m_span_base;
	object->m_scissor = m_scissor;
	std::copy_n(m_convert, 4, object->m_convert);
	std::copy_n(m_tiles, 8, object->m_tiles);
	object->tilenum = tilenum;
	object->flip = flip;
	object->m_fill_color = m_fill_color;
	object->rect = rect;

	void (n64_rdp::*draw)(int32_t, const extent_t &, const rdp_poly_state &, int32_t) = nullptr;
	switch(m_other_modes.cycle_type)
	{
		case CYCLE_TYPE_1:    draw = &n64_rdp::span_draw_1cycle; break;
		case CYCLE_TYPE_2:    draw = &n64_rdp::span_draw_2cycle; break;
		case CYCLE_TYPE_COPY: draw = &n64_rdp::span_draw_copy;   break;
		case CYCLE_TYPE_FILL: draw = &n64_rdp::span_draw_fill;   break;
	}

	// The image's pixel that is read last can be an input of the next primitive
	n64_blender_t::memory_input last_memory(m_previous_memory);
	int32_t last_dzmem_enc = m_previous_dzmem_enc;
	if (!(m_other_modes.cycle_type & 2) && m_other_modes.image_read_en)
	{
		for (int32_t y = last; y >= first; y--)
		{
			rdp_span_aux* const userdata = reinterpret_cast<rdp_span_aux*>(extents[y - first].userdata);
			if (userdata->m_visible)
			{
				const uint32_t curpixel = (object->m_misc_state.m_fb_width * y) + extents[y - first].startx;
				((this)->*(m_read_pixel[object->m_misc_state.m_fb_size]))(curpixel, userdata, *object);
				last_memory.color = userdata->m_memory_color;
				last_memory.cvg = userdata->m_current_mem_cvg;
				last_dzmem_enc = 0xf;
				if (m_other_modes.z_compare_en)
				{
					const uint32_t zbcur = (object->m_misc_state.m_zb_address >> 1) + curpixel;
					last_dzmem_enc = read_halfword(zbcur) & 0xf;
				}
				remember_read(curpixel, *object);
				break;
			}
		}
	}

	if ((m_misc_state.m_fb_size < PIXEL_SIZE_16BIT) || (!(m_other_modes.cycle_type & 2) && object->m_uses.ordered()))
	{
		// Each line needs something of the one before, so they can't be drawn by several threads.  In 8-bit images, two lines
		// can also meet inside of a halfword.  Nothing else is being drawn at this point.
		for (int32_t y = first; y <= last; y++)
		{
			m_line_painted = ~uint32_t(0);
			(this->*draw)(y, extents[y - first], *object, 0);
		}
	}
	else
	{
		render_extents<8>(clip, render_delegate(draw, this), first, (last - first) + 1, extents);
	}
	wait("render spans"); // also gives back the object
	if (!(m_other_modes.cycle_type & 2) && (m_misc_state.m_fb_size >= PIXEL_SIZE_16BIT))
	{
		remember_written(first, last, extents, flip);
	}

	m_previous_memory = last_memory;
	m_previous_dzmem_enc = last_dzmem_enc;
}

/*****************************************************************************/

////////////////////////
// PIXELS OF A LINE
////////////////////////

// Pixels are counted from the major edge, where the RDP starts to make them, also if the scissor hides them
struct n64_rdp::span_walk
{
	span_walk(const n64_texture_pipe_t& tex_pipe, int32_t y, const extent_t& extent, const rdp_poly_state& poly)
		: object(poly)
		, userdata(reinterpret_cast<const rdp_span_aux*>(extent.userdata))
		, scanline(y)
		, start_x(userdata->m_start_x)
		, direction(poly.flip ? 1 : -1)
		, m_tex_pipe(tex_pipe)
	{
		first = (extent.stopx - start_x) * direction;
		last = (extent.startx - start_x) * direction;
		if (last < 0)
		{
			// past the line's other end: X goes all the way round
			first += 4096;
			last += 4096;
		}
		else if (first < 0)
		{
			// inside of the line: the pixels before are never made, and the others are moved
			move_x = extent.stopx - start_x;
			first = 0;
		}

		const span_base_t& base = poly.m_span_base;
		const int32_t steps[8] = { base.m_span_dr, base.m_span_dg, base.m_span_db, base.m_span_da, base.m_span_ds, base.m_span_dt, base.m_span_dw, base.m_span_dz };
		for (int32_t i = 0; i < 8; i++)
		{
			m_start[i] = extent.param[i].start;
			m_step[i] = uint32_t(steps[i]) * direction;
		}
		if (poly.m_other_modes.z_source_sel)
		{
			m_start[SPAN_Z] = uint32_t(poly.m_misc_state.m_primitive_z) << 16;
			m_step[SPAN_Z] = 0;
		}
	}

	int32_t value(int32_t param, int32_t n) const { return m_start[param] + (m_step[param] * uint32_t(n)); }
	int32_t x(int32_t n) const { return ((start_x + (n * direction)) << 20) >> 20; }

	// S and T of a pixel.  Each is used for several neighbours.
	const n64_texture_pipe_t::texcoord& texcoord(int32_t n)
	{
		const int32_t slot = n & 3;
		if (m_cached[slot] != n)
		{
			m_cached[slot] = n;
			m_cache[slot] = m_tex_pipe.divide(value(SPAN_S, n), value(SPAN_T, n), value(SPAN_W, n), object);
		}
		return m_cache[slot];
	}

	// S and T a line further down
	n64_texture_pipe_t::texcoord texcoord_below(int32_t n) const
	{
		const span_base_t& base = object.m_span_base;
		return m_tex_pipe.divide(value(SPAN_S, n) + uint32_t(base.m_span_dsdy), value(SPAN_T, n) + uint32_t(base.m_span_dtdy), value(SPAN_W, n) + uint32_t(base.m_span_dwdy), object);
	}

	// S and T of a pixel of the next line, and a line below that
	n64_texture_pipe_t::texcoord next_line_texcoord(int32_t n, bool below = false) const
	{
		const span_base_t& base = object.m_span_base;
		const int32_t* const stw = userdata->m_next_line_stw;
		return m_tex_pipe.divide(
				stw[0] + (m_step[SPAN_S] * uint32_t(n)) + (below ? base.m_span_dsdy : 0),
				stw[1] + (m_step[SPAN_T] * uint32_t(n)) + (below ? base.m_span_dtdy : 0),
				stw[2] + (m_step[SPAN_W] * uint32_t(n)) + (below ? base.m_span_dwdy : 0), object);
	}

	const rdp_poly_state& object;
	const rdp_span_aux* const userdata;
	const int32_t scanline;
	const int32_t start_x;
	const int32_t direction;
	int32_t first;              // inside the scissor
	int32_t last;               // can be one at the edge that isn't covered
	int32_t move_x = 0;

private:
	const n64_texture_pipe_t& m_tex_pipe;
	uint32_t m_start[8];
	uint32_t m_step[8];
	n64_texture_pipe_t::texcoord m_cache[4];
	int32_t m_cached[4] = { -1, -1, -1, -1 };
};

// The combiner's nine bits as a colour: 0x100-0x17f are too large, 0x180-0x1ff are negative
static inline void limit_color(color_t& color)
{
	color.add_imm(0x80);
	color.and_imm(0x1ff);
	color.sub_imm(0x80);
	color.max(0);
	color.min(0xff);
}

static inline int32_t limit_channel(int32_t value)
{
	return std::clamp(((value + 0x80) & 0x1ff) - 0x80, 0, 0xff);
}

void n64_rdp::rgbaz_clip(int32_t sr, int32_t sg, int32_t sb, int32_t sa, int32_t sz, rdp_pixel_t& pixel)
{
	// shade keeps nine bits before it's limited
	pixel.m_shade.set(sa, sr, sg, sb);
	limit_color(pixel.m_shade);

	switch ((sz >> 17) & 3)
	{
		case 0:
		case 1: pixel.m_z = sz & 0x3ffff; break;
		case 2: pixel.m_z = 0x3ffff;      break;
		case 3: pixel.m_z = 0;            break; // below 0
	}
}

void n64_rdp::rgbaz_correct_triangle(int32_t offx, int32_t offy, int32_t* r, int32_t* g, int32_t* b, int32_t* a, int32_t* z, const rdp_pixel_t& pixel, const rdp_poly_state &object)
{
	if (pixel.m_cvg == 8)
	{
		*r >>= 2;
		*g >>= 2;
		*b >>= 2;
		*a >>= 2;
		*z = (*z >> 3) & 0x7ffff;
	}
	else
	{
		int32_t summand_xr = offx * SIGN13(object.m_span_base.m_span_dr >> 14);
		int32_t summand_yr = offy * SIGN13(object.m_span_base.m_span_drdy >> 14);
		int32_t summand_xb = offx * SIGN13(object.m_span_base.m_span_db >> 14);
		int32_t summand_yb = offy * SIGN13(object.m_span_base.m_span_dbdy >> 14);
		int32_t summand_xg = offx * SIGN13(object.m_span_base.m_span_dg >> 14);
		int32_t summand_yg = offy * SIGN13(object.m_span_base.m_span_dgdy >> 14);
		int32_t summand_xa = offx * SIGN13(object.m_span_base.m_span_da >> 14);
		int32_t summand_ya = offy * SIGN13(object.m_span_base.m_span_dady >> 14);

		int32_t summand_xz = offx * SIGN22(object.m_span_base.m_span_dz >> 10);
		int32_t summand_yz = offy * SIGN22(object.m_span_base.m_span_dzdy >> 10);

		*r = ((*r << 2) + summand_xr + summand_yr) >> 4;
		*g = ((*g << 2) + summand_xg + summand_yg) >> 4;
		*b = ((*b << 2) + summand_xb + summand_yb) >> 4;
		*a = ((*a << 2) + summand_xa + summand_ya) >> 4;
		*z = (((*z << 2) + summand_xz + summand_yz) >> 5) & 0x7ffff;
	}
}

// Coverage, shade, Z and noise
void n64_rdp::get_pixel(rdp_pixel_t& pixel, const span_walk& walk, int32_t n, const rdp_poly_state &object)
{
	const bool made = (n >= walk.first) && (n <= walk.last);
	const cv_mask_derivative_t& cvg = cvarray[made ? m_compressed_cvmasks[walk.userdata->m_cvg[walk.x(n)]] : 0];
	pixel.m_cvg = cvg.cvg;
	pixel.m_cvg_bit = cvg.cvbit != 0;

	int32_t sr = walk.value(SPAN_R, n) >> 14;
	int32_t sg = walk.value(SPAN_G, n) >> 14;
	int32_t sb = walk.value(SPAN_B, n) >> 14;
	int32_t sa = walk.value(SPAN_A, n) >> 14;
	int32_t sz = (walk.value(SPAN_Z, n) >> 10) & 0x3fffff;
	rgbaz_correct_triangle(cvg.xoff, cvg.yoff, &sr, &sg, &sb, &sa, &sz, pixel, object);
	rgbaz_clip(sr, sg, sb, sa, sz, pixel);

	if (object.m_uses.m_noise)
	{
		pixel.m_noise = machine().rand() & 0xffff;      // the upper bits have a short period
		pixel.m_noise |= machine().rand() << 16;
	}
}

// In 1-cycle mode there is one texel, and the level of detail comes from the next two pixels.  At the end of a line of more
// than 8 pixels, the start of the next line comes in.
void n64_rdp::get_texels_1cycle(rdp_pixel_t& pixel, span_walk& walk, int32_t n, const rdp_poly_state &object)
{
	const pipe_uses_t& uses = object.m_uses;
	const bool next_line = walk.userdata->m_has_next_line;
	const bool long_line = walk.last > 7;
	const int32_t to_last = walk.last - n;

	uint32_t tile = object.tilenum;
	if (uses.m_lod)
	{
		int32_t distance;
		if (next_line && ((long_line && (to_last == 0)) || ((walk.last == 7) && (to_last == -1))))
		{
			distance = n64_texture_pipe_t::lod_distance(0, walk.next_line_texcoord(0), walk.next_line_texcoord(1));
		}
		else if (next_line && long_line && (to_last == -1))
		{
			distance = n64_texture_pipe_t::lod_distance(0, walk.next_line_texcoord(1), walk.next_line_texcoord(2));
		}
		else if (next_line && ((long_line && (to_last == 1)) || ((walk.last == 7) && (to_last == 0)) || ((walk.last == 6) && (to_last == -1))))
		{
			const n64_texture_pipe_t::texcoord before = m_tex_pipe.divide(walk.value(SPAN_S, n - 1), walk.value(SPAN_T, n - 1), walk.value(SPAN_W, n - 1), object);
			distance = n64_texture_pipe_t::lod_distance(0, walk.texcoord(n + 1), before);
		}
		else
		{
			distance = n64_texture_pipe_t::lod_distance(0, walk.texcoord(n + 1), walk.texcoord(n + 2));
		}
		const n64_texture_pipe_t::lod_result lod = n64_texture_pipe_t::lod_choose(distance, object.tilenum, object);
		pixel.m_lod_fraction = lod.fraction;
		tile = lod.tile[0];
	}

	if (uses.m_texel0)
	{
		const bool wrapped = next_line && long_line && (to_last == -1);
		m_tex_pipe.cycle(pixel.m_texel0, nullptr, wrapped ? walk.next_line_texcoord(0) : walk.texcoord(n), tile, object.m_other_modes.bi_lerp0, object);
	}
}

// In 2-cycle mode there are two texels, and the level of detail comes from the next pixel and from the one below.  Past the
// end of a line of 4 or more pixels, the next line comes in.
void n64_rdp::get_texels_2cycle(rdp_pixel_t& pixel, span_walk& walk, int32_t n, const rdp_poly_state &object)
{
	const pipe_uses_t& uses = object.m_uses;
	const other_modes_t& modes = object.m_other_modes;

	if (walk.userdata->m_has_next_line && (n == (walk.last + 1)) && (walk.last >= 3))
	{
		uint32_t tile[2] = { uint32_t(object.tilenum), uint32_t(object.tilenum) };
		const n64_texture_pipe_t::texcoord start = walk.next_line_texcoord(0);
		if (uses.m_lod)
		{
			const int32_t down = n64_texture_pipe_t::lod_distance(0, start, walk.next_line_texcoord(0, true));
			const int32_t both = n64_texture_pipe_t::lod_distance(down, start, walk.next_line_texcoord(1));
			const n64_texture_pipe_t::lod_result lod = n64_texture_pipe_t::lod_choose(down, object.tilenum, object);
			pixel.m_lod_fraction = lod.fraction;
			tile[0] = lod.tile[0];
			tile[1] = n64_texture_pipe_t::lod_choose(both, object.tilenum, object).tile[0];
		}
		if (uses.m_texel0)
		{
			m_tex_pipe.cycle(pixel.m_texel0, nullptr, walk.texcoord(n), tile[0], modes.bi_lerp0, object);
		}
		if (uses.m_texel1)
		{
			m_tex_pipe.cycle(pixel.m_texel1, nullptr, start, tile[1], modes.bi_lerp0, object);
		}
		return;
	}

	uint32_t tile[2] = { uint32_t(object.tilenum), uint32_t(object.tilenum + 1) & 7 };
	if (uses.m_lod)
	{
		const n64_texture_pipe_t::texcoord here = walk.texcoord(n);
		int32_t distance = n64_texture_pipe_t::lod_distance(0, here, walk.texcoord(n + 1));
		distance = n64_texture_pipe_t::lod_distance(distance, here, walk.texcoord_below(n));
		const n64_texture_pipe_t::lod_result lod = n64_texture_pipe_t::lod_choose(distance, object.tilenum, object);
		pixel.m_lod_fraction = lod.fraction;
		std::copy_n(lod.tile, 2, tile);
	}
	if (uses.m_texel0)
	{
		m_tex_pipe.cycle(pixel.m_texel0, nullptr, walk.texcoord(n), tile[0], modes.bi_lerp0, object);
	}
	if (uses.m_texel1)
	{
		m_tex_pipe.cycle(pixel.m_texel1, modes.convert_one ? &pixel.m_texel0 : nullptr, walk.texcoord(n), tile[1], modes.bi_lerp1, object);
	}
}

/*****************************************************************************/

////////////////////////
// FRAMEBUFFER
////////////////////////

// What is stored as coverage, 0-7
uint32_t n64_rdp::get_final_cvg(const rdp_span_aux* userdata, const other_modes_t& modes)
{
	const uint32_t sum = userdata->m_current_pix_cvg + userdata->m_current_mem_cvg;
	switch (modes.cvg_dest)
	{
		case 0:  return !userdata->m_blend_enable ? ((userdata->m_current_pix_cvg - 1) & 7) : (sum & 8) ? 7 : sum;
		case 1:  return sum & 7;
		case 2:  return 7;
		default: return userdata->m_current_mem_cvg;
	}
}

// A whole byte for each pixel, but nothing at odd addresses.  Those write the byte before them as well.
void n64_rdp::write_pixel4(uint32_t curpixel, const color_t& color, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = object.m_misc_state.m_fb_address + curpixel;
	const uint32_t place = (fb >> 1) & 7;
	if (fb & 1)
	{
		m_line_hidden[place] = color.get_g() & 1;
	}
	else
	{
		m_line_red[place] = color.get_r();
	}

	if (userdata->m_painted || ((m_line_painted ^ fb) == 1))
	{
		write_byte(fb & ~1, m_line_red[place], m_line_hidden[place]);
	}
	m_line_painted = userdata->m_painted ? fb : ~uint32_t(0);
}

// Red at even addresses, green at odd ones.  Green's lowest bit is the ninth bit of both, also if only red is painted.
void n64_rdp::write_pixel8(uint32_t curpixel, const color_t& color, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = object.m_misc_state.m_fb_address + curpixel;
	const uint32_t place = (fb >> 1) & 7;
	if (fb & 1)
	{
		const uint8_t green = color.get_g();
		m_line_hidden[place] = green & 1;
		if (m_line_painted == (fb - 1))
		{
			write_byte(fb - 1, m_line_red[place], green & 1);
		}
		if (userdata->m_painted)
		{
			write_byte(fb, green, green & 1);
		}
	}
	else
	{
		m_line_red[place] = color.get_r();
		if (userdata->m_painted)
		{
			write_byte(fb, m_line_red[place], m_line_hidden[place]);
		}
	}
	m_line_painted = userdata->m_painted ? fb : ~uint32_t(0);
}

void n64_rdp::write_pixel16(uint32_t curpixel, const color_t& color, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = (object.m_misc_state.m_fb_address >> 1) + curpixel;
	const uint32_t finalcvg = get_final_cvg(userdata, object.m_other_modes);
	if (object.m_misc_state.m_fb_format == FORMAT_RGBA)
	{
		const uint16_t finalcolor = ((color.get_r() & 0xf8) << 8) | ((color.get_g() & 0xf8) << 3) | ((color.get_b() & 0xf8) >> 2);
		write_halfword(fb, finalcolor | (finalcvg >> 2), finalcvg & 3);
	}
	else
	{
		write_halfword(fb, (color.get_r() << 8) | (finalcvg << 5), 0);
	}
}

void n64_rdp::write_pixel32(uint32_t curpixel, const color_t& color, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = ((object.m_misc_state.m_fb_address >> 2) + curpixel) << 1;
	const uint32_t finalcvg = get_final_cvg(userdata, object.m_other_modes);
	write_halfword(fb, (color.get_r() << 8) | color.get_g(), (color.get_g() & 1) * 3);
	write_halfword(fb + 1, (color.get_b() << 8) | (finalcvg << 5), 0);
}

// Keeps the 128 bits around the pixel that a primitive reads last.  They are read 64 bits at a time, and the half that the line
// hasn't got to is the same again.
void n64_rdp::remember_read(uint32_t curpixel, const rdp_poly_state &object)
{
	const uint32_t last = (object.m_misc_state.m_fb_address + ((curpixel << object.m_misc_state.m_fb_size) >> 1)) >> 1;
	m_last_read_start = last & 4;
	const bool both = (m_last_read_start != 0) == object.flip;
	for (uint32_t i = 0; i < 8; i++)
	{
		m_last_read[i] = read_halfword((last & ~7) | (both ? i : ((i & 3) | m_last_read_start))) >> 2;
	}
}

// Keeps what drawing in a 16-bit or 32-bit image leaves in the line buffer: the ninth bits of the last pixel for each place
void n64_rdp::remember_written(int32_t first, int32_t last, const extent_t* extents, bool flip)
{
	const int32_t shift = m_misc_state.m_fb_size - PIXEL_SIZE_16BIT;
	const uint32_t start = m_misc_state.m_fb_address >> 1;
	uint32_t missing = 0xff;
	for (int32_t y = last; (y >= first) && missing; y--)
	{
		const extent_t& extent = extents[y - first];
		const rdp_span_aux* const userdata = reinterpret_cast<const rdp_span_aux*>(extent.userdata);
		if (!userdata->m_visible)
		{
			continue;
		}
		const int32_t step = flip ? -1 : 1;
		const int32_t count = std::min((extent.startx - extent.stopx) * -step, 8);
		for (int32_t n = 0; (n <= count) && missing; n++)
		{
			const int32_t x = extent.startx + (n * step);
			if (!userdata->m_cvg[x])
			{
				continue;
			}
			const uint32_t pixel = start + (((m_misc_state.m_fb_width * y) + x) << shift);
			for (uint32_t index = pixel; index < (pixel + (1 << shift)); index++)
			{
				if (BIT(missing, index & 7))
				{
					missing &= ~(1 << (index & 7));
					m_line_hidden[index & 7] = BIT(read_halfword(index), 1);
				}
			}
		}
	}
}

void n64_rdp::read_pixel4(uint32_t curpixel, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	read_pixel8(curpixel, userdata, object);
}

void n64_rdp::read_pixel8(uint32_t curpixel, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	// all three colours are the same byte
	const uint32_t fb = object.m_misc_state.m_fb_address + curpixel;
	const uint32_t word = object.m_other_modes.image_read_en ? (read_halfword(fb >> 1) >> 2) : m_last_read[(fb >> 1) & 7];
	userdata->m_memory_color.set_all((fb & 1) ? (word & 0xff) : (word >> 8));
	userdata->m_current_mem_cvg = 7;
}

void n64_rdp::read_pixel16(uint32_t curpixel, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = (object.m_misc_state.m_fb_address >> 1) + curpixel;
	const bool image_read = object.m_other_modes.image_read_en;
	const uint32_t stored = image_read ? read_halfword(fb) : (m_last_read[fb & 7] << 2);
	const uint32_t word = stored >> 2;

	uint32_t cvg;
	if (object.m_misc_state.m_fb_format == FORMAT_RGBA)
	{
		userdata->m_memory_color.set(0, GETHICOL(word), GETMEDCOL(word), GETLOWCOL(word));
		cvg = stored & 7;
	}
	else
	{
		userdata->m_memory_color.set_all(word >> 8);
		cvg = (word >> 5) & 7;
	}
	userdata->m_current_mem_cvg = image_read ? cvg : 7;
}

void n64_rdp::read_pixel32(uint32_t curpixel, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const uint32_t fb = (object.m_misc_state.m_fb_address >> 2) + curpixel;
	const bool image_read = object.m_other_modes.image_read_en;
	const uint32_t place = (fb & 3) << 1;
	const uint32_t mem = image_read ? ((fb <= MEM32_LIMIT) ? RREADIDX32(fb) : 0) : ((uint32_t(m_last_read[place]) << 16) | m_last_read[place + 1]);
	userdata->m_memory_color.set(0, (mem >> 24) & 0xff, (mem >> 16) & 0xff, (mem >> 8) & 0xff);
	userdata->m_current_mem_cvg = image_read ? ((mem >> 5) & 7) : 7;
}

void n64_rdp::copy_pixel4(uint32_t curpixel, uint16_t data, uint16_t next, const rdp_poly_state &object)
{
	// Not yet implemented
}

// next: the texel after this one, whether the line has it or not
void n64_rdp::copy_pixel8(uint32_t curpixel, uint16_t data, uint16_t next, const rdp_poly_state &object)
{
	const uint32_t fb = object.m_misc_state.m_fb_address + curpixel;
	write_byte(fb, data >> 8, BIT((fb & 1) ? data : next, 8));
}

void n64_rdp::copy_pixel16(uint32_t curpixel, uint16_t data, uint16_t next, const rdp_poly_state &object)
{
	const uint32_t fb = (object.m_misc_state.m_fb_address >> 1) + curpixel;
	write_halfword(fb, data, (data & 1) * 3);
}

void n64_rdp::copy_pixel32(uint32_t curpixel, uint16_t data, uint16_t next, const rdp_poly_state &object)
{
	// said to hang the RDP
}

void n64_rdp::fill_pixel4(uint32_t curpixel, const rdp_poly_state &object)
{
	// said to hang the RDP
}

// Every byte is the one at the same place in the fill colour's 32 bits, by its address
void n64_rdp::fill_pixel8(uint32_t curpixel, const rdp_poly_state &object)
{
	const uint32_t fb = object.m_misc_state.m_fb_address + curpixel;
	write_byte(fb, uint8_t(object.m_fill_color >> ((~fb & 3) << 3)), BIT(object.m_fill_color, (fb & 2) ? 0 : 16));
}

void n64_rdp::fill_pixel16(uint32_t curpixel, const rdp_poly_state &object)
{
	const uint32_t fb = (object.m_misc_state.m_fb_address >> 1) + curpixel;
	const uint16_t val = object.m_fill_color >> ((fb & 1) ? 0 : 16);
	write_halfword(fb, val, (val & 1) * 3);
}

void n64_rdp::fill_pixel32(uint32_t curpixel, const rdp_poly_state &object)
{
	const uint32_t fb = ((object.m_misc_state.m_fb_address >> 2) + curpixel) << 1;
	write_halfword(fb, object.m_fill_color >> 16, BIT(object.m_fill_color, 16) * 3);
	write_halfword(fb + 1, object.m_fill_color, BIT(object.m_fill_color, 0) * 3);
}

/*****************************************************************************/

////////////////////////
// SPANS
////////////////////////

// Everything after the combiner.  combined: its nine bits.  next_combined and next: the first cycle's result for the next
// pixel and the pixel itself, in 2-cycle mode.
void n64_rdp::finish_pixel(const span_walk& walk, int32_t n, const rdp_pixel_t& pixel, const color_t& combined, const rdp_key_t* key, const color_t* next_combined, const rdp_pixel_t* next, rdp_span_aux* userdata, const rdp_poly_state &object)
{
	const other_modes_t& modes = object.m_other_modes;
	const int32_t x = walk.x(n) + walk.move_x;
	const uint32_t curpixel = (object.m_misc_state.m_fb_width * walk.scanline) + x;
	const uint32_t zbcur = (object.m_misc_state.m_zb_address >> 1) + curpixel;
	const uint32_t dzpix = modes.z_source_sel ? object.m_misc_state.m_primitive_dz : object.m_span_base.m_span_dzpix;

	color_t cdith;
	int32_t adith;
	get_dither_values(x, object.m_scissor.m_field ? (walk.scanline >> 1) : walk.scanline, pixel.m_noise, cdith, adith, modes);

	color_t& pixel_color = userdata->m_pixel_color;
	pixel_color.set(key ? key->m_color : combined);
	pixel_color.set_a(combined.get_a32());
	limit_color(pixel_color);
	userdata->m_current_pix_cvg = pixel.m_cvg;
	const int32_t alpha = get_alpha_cvg(pixel_color.get_a32(), adith, key ? &key->m_alpha : nullptr, userdata->m_current_pix_cvg, modes);
	pixel_color.set_a(alpha);

	((this)->*(m_read_pixel[object.m_misc_state.m_fb_size]))(curpixel, userdata, object);
	const bool z_passes = z_compare(zbcur, pixel.m_z, dzpix, userdata, object);

	const n64_blender_t::memory_input memory{ userdata->m_memory_color, userdata->m_current_mem_cvg, userdata->m_shift_a, userdata->m_shift_b };
	n64_blender_t::memory_input first_memory(memory);
	if (object.m_uses.m_prev_memory)
	{
		// the image is the previous pixel's in the first of two cycles
		first_memory = m_previous_memory;
		if (modes.z_compare_en)
		{
			first_memory.shift_a = std::clamp(userdata->m_dzpix_enc - m_previous_dzmem_enc, 0, 4);
			first_memory.shift_b = std::clamp(m_previous_dzmem_enc - userdata->m_dzpix_enc, 0, 4);
		}
		else
		{
			first_memory.shift_a = memory.shift_a;
			first_memory.shift_b = memory.shift_b;
		}
		m_previous_memory = memory;
		m_previous_dzmem_enc = userdata->m_dzmem_enc;
	}

	userdata->m_painted = z_passes && pixel.m_cvg && (modes.antialias_en ? (userdata->m_current_pix_cvg != 0) : pixel.m_cvg_bit);
	if (userdata->m_painted && modes.alpha_compare_en)
	{
		// in 2-cycle mode this is the next pixel's alpha, from the first cycle
		int32_t compared = alpha;
		if (next)
		{
			uint32_t next_cvg = next->m_cvg;
			compared = get_alpha_cvg(limit_channel(next_combined->get_a32()), adith, nullptr, next_cvg, modes);
		}
		if (compared < (modes.dither_alpha_en ? noise_threshold(pixel.m_noise) : userdata->m_blend_color.get_a32()))
		{
			userdata->m_painted = false;
		}
	}
	if (!userdata->m_painted && !object.m_uses.m_unpainted)
	{
		return;
	}

	const int32_t shade_alpha = std::min(pixel.m_shade.get_a32() + adith, 0xff);
	color_t blended_pixel;
	if (next)
	{
		color_t first;
		m_blender.first_cycle(first, pixel_color, first_memory, shade_alpha, *userdata, modes);
		m_blender.last_cycle(blended_pixel, first, memory, std::min(next->m_shade.get_a32() + adith, 0xff), *userdata, modes);
	}
	else
	{
		m_blender.last_cycle(blended_pixel, pixel_color, memory, shade_alpha, *userdata, modes);
	}
	if (modes.rgb_dither_sel < 3)
	{
		m_blender.dither(blended_pixel, cdith);
	}

	((this)->*(m_write_pixel[object.m_misc_state.m_fb_size]))(curpixel, blended_pixel, userdata, object);
	if (modes.z_update_en && userdata->m_painted)
	{
		z_store(zbcur, pixel.m_z, userdata->m_dzpix_enc);
	}
}

void n64_rdp::span_draw_1cycle(int32_t scanline, const extent_t &extent, const rdp_poly_state &object, int32_t threadid)
{
	assert(object.m_misc_state.m_fb_size < 4);

	rdp_span_aux* const userdata = reinterpret_cast<rdp_span_aux*>(extent.userdata);
	if (!userdata->m_visible)
	{
		return;
	}

	span_walk walk(m_tex_pipe, scanline, extent, object);
	const pipe_uses_t& uses = object.m_uses;
	const bool keyed = object.m_other_modes.key_en;

	// Hidden pixels do go through the combiner, and a line counts as at least 9 pixels long
	const int32_t begin = uses.m_combined ? 0 : walk.first;
	const int32_t end = uses.m_combined ? std::max(walk.last, 8) : walk.last;

	rdp_pixel_t pixels[2];
	get_pixel(pixels[0], walk, begin, object);
	get_texels_1cycle(pixels[0], walk, begin, object);
	for (int32_t n = begin; n <= end; n++)
	{
		const rdp_pixel_t& pixel = pixels[(n - begin) & 1];
		rdp_pixel_t& next = pixels[(n - begin + 1) & 1];
		if ((n < end) || uses.m_next)
		{
			get_pixel(next, walk, n + 1, object);
			get_texels_1cycle(next, walk, n + 1, object);
		}
		const bool visible = (n >= walk.first) && (n <= walk.last) && (pixel.m_cvg || uses.m_unpainted);
		if (!visible && !uses.m_combined)
		{
			continue;
		}

		userdata->m_combined_color = m_previous_combined;
		userdata->m_shade_color = pixel.m_shade;
		userdata->m_texel0_color = pixel.m_texel0;
		userdata->m_texel1_color = next.m_texel0;
		userdata->m_lod_fraction.set_all(pixel.m_lod_fraction);
		userdata->m_noise_color.set_all(noise_color(pixel.m_noise, 0));

		color_t combined;
		rdp_key_t key;
		combine(1, combined, userdata, keyed ? &key : nullptr);
		if (uses.m_combined)
		{
			m_previous_combined = combined;
		}
		if (visible)
		{
			finish_pixel(walk, n, pixel, combined, keyed ? &key : nullptr, nullptr, nullptr, userdata, object);
		}
	}
}

void n64_rdp::span_draw_2cycle(int32_t scanline, const extent_t &extent, const rdp_poly_state &object, int32_t threadid)
{
	assert(object.m_misc_state.m_fb_size < 4);

	rdp_span_aux* const userdata = reinterpret_cast<rdp_span_aux*>(extent.userdata);
	if (!userdata->m_visible)
	{
		return;
	}

	span_walk walk(m_tex_pipe, scanline, extent, object);
	const pipe_uses_t& uses = object.m_uses;
	const bool keyed = object.m_other_modes.key_en;

	// Hidden pixels do go through the combiner, and a line counts as at least 4 pixels long
	const int32_t begin = uses.m_combined ? 0 : walk.first;
	const int32_t end = uses.m_combined ? std::max(walk.last, 3) : walk.last;

	auto const first_cycle = [this, userdata] (color_t& out, const rdp_pixel_t& pixel, const color_t& previous)
	{
		userdata->m_combined_color = previous;
		userdata->m_shade_color = pixel.m_shade;
		userdata->m_texel0_color = pixel.m_texel0;
		userdata->m_texel1_color = pixel.m_texel1;
		userdata->m_lod_fraction.set_all(pixel.m_lod_fraction);
		userdata->m_noise_color.set_all(noise_color(pixel.m_noise, 0));
		combine(0, out, userdata);
	};

	// The first cycle is a pixel ahead
	rdp_pixel_t pixels[2];
	color_t firsts[2] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 } };
	get_pixel(pixels[0], walk, begin, object);
	get_texels_2cycle(pixels[0], walk, begin, object);
	first_cycle(firsts[0], pixels[0], m_previous_combined);
	for (int32_t n = begin; n <= end; n++)
	{
		const rdp_pixel_t& pixel = pixels[(n - begin) & 1];
		rdp_pixel_t& next = pixels[(n - begin + 1) & 1];
		color_t& next_first = firsts[(n - begin + 1) & 1];
		const bool has_next = (n < end) || uses.m_next;
		if (has_next)
		{
			get_pixel(next, walk, n + 1, object);
			get_texels_2cycle(next, walk, n + 1, object);
		}

		const bool visible = (n >= walk.first) && (n <= walk.last) && (pixel.m_cvg || uses.m_prev_memory || uses.m_unpainted);
		color_t combined(0, 0, 0, 0);
		rdp_key_t key;
		if (visible || uses.m_combined)
		{
			userdata->m_combined_color = firsts[(n - begin) & 1];
			userdata->m_shade_color = pixel.m_shade;
			userdata->m_texel0_color = pixel.m_texel1;
			userdata->m_texel1_color = next.m_texel0;
			userdata->m_lod_fraction.set_all(pixel.m_lod_fraction);
			userdata->m_noise_color.set_all(noise_color(pixel.m_noise, 1));
			combine(1, combined, userdata, keyed ? &key : nullptr);
		}
		if (has_next)
		{
			first_cycle(next_first, next, combined);
		}
		if (visible)
		{
			finish_pixel(walk, n, pixel, combined, keyed ? &key : nullptr, &next_first, &next, userdata, object);
		}
		if ((n == end) && uses.m_combined)
		{
			m_previous_combined = next_first;
		}
	}
}

// Four pixels for each step of S and T, whatever the texture's size
void n64_rdp::span_draw_copy(int32_t scanline, const extent_t &extent, const rdp_poly_state &object, int32_t threadid)
{
	const rdp_span_aux* const userdata = reinterpret_cast<const rdp_span_aux*>(extent.userdata);
	if (!userdata->m_visible)
	{
		return;
	}

	const span_walk walk(m_tex_pipe, scanline, extent, object);
	const uint32_t fb_index = object.m_misc_state.m_fb_width * scanline;
	const int32_t size = object.m_misc_state.m_fb_size;

	auto const fetch = [this, &walk, &object] (uint16_t (&data)[4], int32_t step)
	{
		m_tex_pipe.copy(data, walk.value(SPAN_S, step) >> 16, walk.value(SPAN_T, step) >> 16, object.tilenum, object);
	};

	uint16_t data[2][4];
	fetch(data[(walk.first >> 2) & 1], walk.first >> 2);
	for (int32_t n = walk.first; n <= walk.last; n++)
	{
		if (((n & 3) == 3) && ((n < walk.last) || (size == PIXEL_SIZE_8BIT)))
		{
			fetch(data[((n >> 2) + 1) & 1], (n >> 2) + 1);
		}

		const uint16_t pixel = data[(n >> 2) & 1][n & 3];
		const uint16_t next = data[((n + 1) >> 2) & 1][(n + 1) & 3];
		if (object.m_other_modes.alpha_compare_en)
		{
			// by the byte that is written in an 8-bit image, otherwise by the pixel's lowest bit
			if ((size == PIXEL_SIZE_8BIT) ? ((pixel >> 8) < userdata->m_blend_color.get_a32()) : !(pixel & 1))
			{
				continue;
			}
		}
		((this)->*(m_copy_pixel[size]))(fb_index + walk.x(n) + walk.move_x, pixel, next, object);
	}
}

// All pixels that the shape touches, also the one at the right edge
void n64_rdp::span_draw_fill(int32_t scanline, const extent_t &extent, const rdp_poly_state &object, int32_t threadid)
{
	assert(object.m_misc_state.m_fb_size < 4);

	const rdp_span_aux* const userdata = reinterpret_cast<const rdp_span_aux*>(extent.userdata);
	if (!userdata->m_visible)
	{
		return;
	}

	const uint32_t fb_index = object.m_misc_state.m_fb_width * scanline;
	const int32_t size = object.m_misc_state.m_fb_size;
	const int32_t first = std::min(extent.startx, extent.stopx);
	int32_t last = std::max(extent.startx, extent.stopx);

	// If the scissor hides 8 bytes or more on the left, the RDP loses the line's end and goes on to the end of the 64 bits.
	// The lines after that can lose pixels as well, but not in a way that is known.
	if (userdata->m_first_line && object.flip && ((((first - userdata->m_start_x) << size) >> 1) >= 8))
	{
		while ((object.m_misc_state.m_fb_address + (((fb_index + last + 1) << size) >> 1)) & 7)
		{
			last++;
		}
	}

	for (int32_t x = first; x <= last; x++)
	{
		((this)->*(m_fill_pixel[size]))(fb_index + x, object);
	}
}
