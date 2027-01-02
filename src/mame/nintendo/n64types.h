// license:BSD-3-Clause
// copyright-holders:Ryan Holtz

#ifndef MAME_NINTENDO_N64TYPES_H
#define MAME_NINTENDO_N64TYPES_H

#pragma once


#include "video/rgbutil.h"

class n64_rdp;

struct misc_state_t
{
	misc_state_t()
	{
		m_max_level = 0;
		m_min_level = 0;
	}

	int32_t m_fb_format = 0;          // Framebuffer pixel format index (0 - I, 1 - IA, 2 - CI, 3 - RGBA)
	int32_t m_fb_size = 0;            // Framebuffer pixel size index (0 - 4bpp, 1 - 8bpp, 2 - 16bpp, 3 - 32bpp)
	int32_t m_fb_width = 0;           // Framebuffer width, in pixels
	int32_t m_fb_height = 0;          // Framebuffer height, in pixels
	uint32_t m_fb_address = 0;        // Framebuffer source address offset (in bytes) from start of RDRAM

	uint32_t m_zb_address = 0;        // Z-buffer source address offset (in bytes) from start of RDRAM

	int32_t m_ti_format = 0;          // Format for Texture Interface (TI) transfers
	int32_t m_ti_size = 0;            // Size (in bytes) of TI transfers
	int32_t m_ti_width = 0;           // Width (in pixels) of TI transfers
	uint32_t m_ti_address = 0;        // Destination address for TI transfers

	uint32_t m_max_level;         // Maximum LOD level for texture filtering
	uint32_t m_min_level;         // Minimum LOD level for texture filtering

	uint16_t m_primitive_z = 0;       // Forced Z value for current primitive, if applicable
	uint16_t m_primitive_dz = 0;      // Forced Delta-Z value for current primitive, if applicable
};

#if 0
class color_t
{
	public:
		color_t()
		{
			c = 0;
		}

		color_t(uint32_t color)
		{
			set(color);
		}

		color_t(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
		{
			set(a, r, g, b);
		}

		inline void set(color_t& other)
		{
			c = other.c;
		}

		inline void set(uint32_t color)
		{
			i.a = (color >> 24) & 0xff;
			i.r = (color >> 16) & 0xff;
			i.g = (color >>  8) & 0xff;
			i.b = color & 0xff;
		}

		void set(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
		{
			i.a = a;
			i.r = r;
			i.g = g;
			i.b = b;
		}

		inline void set_direct(uint32_t color)
		{
			c = color;
		}

		uint32_t get()
		{
			return i.a << 24 | i.r << 16 | i.g << 8 | i.b;
		}

		union
		{
			uint32_t c;
#ifdef LSB_FIRST
			struct { uint8_t a, b, g, r; } i;
#else
			struct { uint8_t r, g, b, a; } i;
#endif
		};
};
#else
#define color_t rgbaint_t
#endif

enum
{
	BIT_DEPTH_32 = 0,
	BIT_DEPTH_16,

	BIT_DEPTH_COUNT
};

// One direction of a tile: which texel a coordinate means
struct n64_tile_axis_t
{
	uint16_t lo = 0, hi = 0;    // SL and SH, or TL and TH, 10.2 fixed-point
	uint8_t shift = 0;          // 0-10 to the right, 11-15 to the left by 16 less this
	uint8_t mask = 0;           // bits of the texel's number that count, 10 at most; 0 doesn't wrap
	bool clamp = true;          // always on without a mask
	bool mirror = false;
};

struct n64_tile_t
{
	int32_t format = 0; // Image data format: RGBA, YUV, CI, IA, I
	int32_t size = 0; // Size of texel element: 4b, 8b, 16b, 32b
	int32_t line = 0; // Size of tile line in 64-bit words
	int32_t tmem = 0; // Starting tmem address for this tile in 64-bit words
	int32_t palette = 0; // Palette number for 4b CI texels
	n64_tile_axis_t s, t;
};

struct span_base_t
{
	int32_t m_span_dr;
	int32_t m_span_dg;
	int32_t m_span_db;
	int32_t m_span_da;
	int32_t m_span_ds;
	int32_t m_span_dt;
	int32_t m_span_dw;
	int32_t m_span_dz;
	int32_t m_span_dzpix;
	int32_t m_span_drdy;
	int32_t m_span_dgdy;
	int32_t m_span_dbdy;
	int32_t m_span_dady;
	int32_t m_span_dzdy;
	int32_t m_span_dsdy;        // for the level of detail only
	int32_t m_span_dtdy;
	int32_t m_span_dwdy;
};

struct combine_modes_t
{
	int32_t sub_a_rgb0;
	int32_t sub_b_rgb0;
	int32_t mul_rgb0;
	int32_t add_rgb0;
	int32_t sub_a_a0;
	int32_t sub_b_a0;
	int32_t mul_a0;
	int32_t add_a0;

	int32_t sub_a_rgb1;
	int32_t sub_b_rgb1;
	int32_t mul_rgb1;
	int32_t add_rgb1;
	int32_t sub_a_a1;
	int32_t sub_b_a1;
	int32_t mul_a1;
	int32_t add_a1;
};

struct color_inputs_t
{
	// combiner inputs; alpha's are taken from the alpha of the colour pointed at
	color_t* combiner_rgbsub_a[2];
	color_t* combiner_rgbsub_b[2];
	color_t* combiner_rgbmul[2];
	color_t* combiner_rgbadd[2];
	bool combiner_rgbmul_alpha[2];  // the colour is multiplied by the input's alpha

	color_t* combiner_alphasub_a[2];
	color_t* combiner_alphasub_b[2];
	color_t* combiner_alphamul[2];
	color_t* combiner_alphaadd[2];
};

struct other_modes_t
{
	int32_t cycle_type;
	bool persp_tex_en;
	bool detail_tex_en;
	bool sharpen_tex_en;
	bool tex_lod_en;
	bool en_tlut;
	bool tlut_type;
	bool sample_type;
	bool mid_texel;
	bool bi_lerp0;
	bool bi_lerp1;
	bool convert_one;
	bool key_en;
	int32_t rgb_dither_sel;
	int32_t alpha_dither_sel;
	int32_t blend_m1a_0;
	int32_t blend_m1a_1;
	int32_t blend_m1b_0;
	int32_t blend_m1b_1;
	int32_t blend_m2a_0;
	int32_t blend_m2a_1;
	int32_t blend_m2b_0;
	int32_t blend_m2b_1;
	int32_t force_blend;
	bool alpha_cvg_select;
	bool cvg_times_alpha;
	int32_t z_mode;
	int32_t cvg_dest;
	bool color_on_cvg;
	uint8_t image_read_en;
	bool z_update_en;
	bool z_compare_en;
	bool antialias_en;
	bool z_source_sel;
	int32_t dither_alpha_en;
	int32_t alpha_compare_en;
	int32_t alpha_dither_mode;
};

struct rectangle_t
{
	uint16_t m_xl;    // 10.2 fixed-point
	uint16_t m_yl;    // 10.2 fixed-point
	uint16_t m_xh;    // 10.2 fixed-point
	uint16_t m_yh;    // 10.2 fixed-point
	bool m_field;     // only draw the even or the odd lines
	bool m_odd;
};

// What the combiner and the texture unit take from the modes, worked out once per primitive
struct pipe_uses_t
{
	bool m_texel0;              // the texture unit's result in its first cycle
	bool m_texel1;              // ... and in the second
	bool m_lod;                 // the level of detail, for a tile or as a fraction
	bool m_noise;
	bool m_combined;            // COMBINED before anything has been combined: the previous pixel's
	bool m_prev_memory;         // the image in the first of two blender cycles: the previous pixel's
	bool m_next;                // something of the next pixel
	bool m_unpainted;           // 8-bit and 4-bit images: pixels that aren't painted leave something for the ninth bits

	// these depend on the line before, so lines have to be drawn in order
	bool ordered() const { return m_combined || m_prev_memory || m_unpainted; }
};

struct rdp_poly_state
{
	n64_rdp*            m_rdp;                  /* pointer back to the RDP state */

	misc_state_t        m_misc_state;           /* miscellaneous rasterizer bits */
	other_modes_t       m_other_modes;          /* miscellaneous rasterizer bits (2) */
	pipe_uses_t         m_uses;
	span_base_t         m_span_base;            /* span initial values for triangle rasterization */
	rectangle_t         m_scissor;              /* screen-space scissor bounds */
	uint32_t            m_fill_color;           /* poly fill color */
	int32_t             m_convert[4];           /* K0 to K3 */
	n64_tile_t          m_tiles[8];             /* texture tile state */
	uint8_t             m_tmem[0x1000];         /* texture cache */
	int32_t             tilenum;                /* texture tile index */
	bool                flip;                   /* left-major / right-major flip */
	bool                rect;                   /* primitive is rectangle (vs. triangle) */
};

#define RDP_CVG_SPAN_MAX            (1024)

// What chroma key makes of a pixel.  The next pixel's COMBINED is still what the combiner calculated.
struct rdp_key_t
{
	color_t m_color;        // the combiner's input A
	int32_t m_alpha = 0;
};

// Everything about a pixel that doesn't depend on other pixels' results
struct rdp_pixel_t
{
	color_t             m_shade = { 0, 0, 0, 0 };
	color_t             m_texel0 = { 0, 0, 0, 0 };
	color_t             m_texel1 = { 0, 0, 0, 0 };
	int32_t             m_lod_fraction = 0;
	int32_t             m_z = 0;
	uint32_t            m_cvg = 0;              // covered samples, 0-8
	bool                m_cvg_bit = false;      // the one at the pixel's own position is
	uint32_t            m_noise = 0;            // see get_dither_values
};

// This is enormous and horrible
struct rdp_span_aux
{
	bool                m_visible;              // the line has pixels inside the scissor
	int32_t             m_start_x;              // the pixel at the major edge, where the line is started
	bool                m_first_line;           // the first line of the shape that is visible
	bool                m_has_next_line;
	int32_t             m_next_line_stw[3];     // S, T and W at the start of the line below
	uint16_t            m_cvg[RDP_CVG_SPAN_MAX];
	color_t             m_memory_color;
	color_t             m_pixel_color;
	color_t             m_combined_color;
	color_t             m_texel0_color;
	color_t             m_texel1_color;
	color_t             m_blend_color;          /* constant blend color */
	color_t             m_prim_color;           /* flat primitive color */
	color_t             m_env_color;            /* generic color constant ('environment') */
	color_t             m_fog_color;            /* generic color constant ('fog') */
	color_t             m_shade_color;          /* gouraud-shaded color */
	color_t             m_key_center;           /* color-keying constants */
	color_t             m_key_scale;
	color_t             m_key_width;
	color_t             m_noise_color;          /* noise */
	color_t             m_lod_fraction;         /* Z-based LOD fraction for this poly */
	color_t             m_prim_lod_fraction;    /* fixed LOD fraction for this poly */
	color_t             m_k4;
	color_t             m_k5;
	color_inputs_t      m_color_inputs;
	uint32_t              m_current_pix_cvg;
	uint32_t              m_current_mem_cvg;
	int32_t               m_shift_a;
	int32_t               m_shift_b;
	int32_t               m_blend_enable;
	bool                m_pre_wrap;
	bool                m_painted;
	int32_t               m_dzpix_enc;
	int32_t               m_dzmem_enc;
};

struct z_decompress_entry_t
{
	uint32_t shift;
	uint32_t add;
};

struct cv_mask_derivative_t
{
	uint8_t cvg;
	uint8_t cvbit;
	uint8_t xoff;
	uint8_t yoff;
};

#endif // MAME_NINTENDO_N64TYPES_H
