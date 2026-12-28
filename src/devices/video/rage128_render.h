// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128 rendering: the 3D pipeline, and the 2D operations that are
    drawn by the same threads

***************************************************************************/

#ifndef MAME_VIDEO_RAGE128_RENDER_H
#define MAME_VIDEO_RAGE128_RENDER_H

#pragma once

#include "rage128.h"
#include "rage128_regs.h"

#include "video/puml.h"

#include "multibyte.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <source_location>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>


namespace rage128 {

// Debugging switches for the render pipeline: wait for every batch as soon as
// it is submitted, and do fills, host data and the scaler on the emulation
// thread instead of queuing them.  Neither should change what is drawn.
inline constexpr bool DEBUG_SYNC_RENDER = false;
inline constexpr bool DEBUG_NO_QUEUED_2D = false;

// A present goes to the render threads behind the 3D frame instead of waiting
// for it, so the CPU runs on into the next frame while this one renders, as it
// would on the real card.  The next present, or anything else that touches the
// screen or the frame, waits for it as usual.  The screen shows the previous
// frame until the copy has been done: whether a refresh shows the new frame
// depends on host speed, but nothing the guest can see does.  Set
// RAGE128_PRESENT_QUEUE=0 to wait for the frame at the present instead.
#ifndef RAGE128_PRESENT_QUEUE
#define RAGE128_PRESENT_QUEUE 1
#endif
inline constexpr bool PRESENT_QUEUE = RAGE128_PRESENT_QUEUE;

// Debugging switches, also settable from the build (-DRAGE128_PUML=0 and so on):
// PUML_ENABLE off draws everything with the C++ path; PUML_VERIFY runs every
// pixel through both, keeps the C++ result and logs the first mismatches.
#ifndef RAGE128_PUML
#define RAGE128_PUML 1
#endif
#ifndef RAGE128_PUML_VERIFY
#define RAGE128_PUML_VERIFY 0
#endif
inline constexpr bool PUML_ENABLE = RAGE128_PUML;
inline constexpr bool PUML_VERIFY = RAGE128_PUML_VERIFY;

// The regions a PUML block sees: VRAM, the raster_state and the triangle's planes
enum : int { RGN_VRAM = 0, RGN_STATE, RGN_TRI, RGN_RECIPROCAL };

// what a triangle interpolates: colours, specular colours and fog in level_planes, ...
enum : int { PL_R, PL_G, PL_B, PL_A, PL_SR, PL_SG, PL_SB, PL_SF, LEVELS };
// ... and texture coordinates in coord_planes, as in draw_triangle
enum : int { PL_Q, PL_S0, PL_T0, PL_S1, PL_T1, PL_COUNT };

// The largest texture coordinate below 1, as a card's 1 / Q for a Q of 1 is this and not 1 (see
// reciprocal()).  So a coordinate that's exactly on a sixteenth of a texel gets the filter weights
// of the one before, and a picture drawn 1:1 with bilinear filtering is blurred by a sixteenth.
inline constexpr float RECIPROCAL_ONE = 1.0f - 0x1p-18f;

inline u8 clamp8(float v)
{
	return u8(std::clamp(v, 0.0f, 255.0f) + 0.5f);
}


// A colour in the 3D pipeline: alpha, red, green and blue, normally 0 to 255
using color4 = std::array<int, 4>;

// what a 16- or 8-bit destination does with the bits it drops
enum : int
{
	DITHER_NONE = 0,
	DITHER_TABLE,
	DITHER_DIFFUSE
};

// Two blend factors that add up to 1 are one mix, by the source's
inline bool blend_by_one(int src, int dst)
{
	return ((src ^ 1) == dst) && (src >= 2) && (src <= 9);
}

// for texture lighting: the texel and the interpolated colour, for both functions
inline constexpr u32 LIGHT_COMBINE = (4U << 4) | (4U << 10) | (6U << 18) | (2U << 25);

// a resolved 3D vertex
struct vertex3d
{
	float x, y, z, w;
	float r, g, b, a;       // 0..255
	float sr, sg, sb, sf;   // specular and fog
	float s0, t0, s1, t1;
};

// A resolved texture unit.  Levels live in offset slots 0-10: the largest level
// is in slot TEX_SIZE - TEX_MIN_SIZE and each lower slot holds the next smaller
// one, down to TEX_MIN_SIZE in slot 0.
struct texunit
{
	static constexpr int LEVELS = 11;

	bool enabled;
	bool sec_st;            // secondary unit reading the second coordinate set
	bool linear_mag;
	bool mip_disable;
	bool need_lod;          // the minification and magnification filters differ
	int min_filter;
	int fmt, pal_fmt;
	int s_mode, t_mode;
	int top;                // slot of the largest level
	int width_l2, height_l2;    // size of the largest level
	u32 cntl, combine;
	u32 offset[LEVELS];
	u32 border;
};

// 3D state, captured once per primitive packet rather than read back per pixel
enum : int
{
	SHADE_SOLID = 0,
	SHADE_FLAT,
	SHADE_GOURAUD
};

// Texels that aren't drawn
struct texel_key
{
	bool mask;              // TEX_CNTL_C bit 13: those with alpha 0
	u8 fn;                  // CLR_CMP_FCN_3D with TEX_CNTL_C bit 12: 1 all, 2 those that differ from clr, 3 those that match it
	u32 clr, msk;           // compared with the texel as it's stored

	bool on() const { return mask || fn; }
};

struct raster_state
{
	texunit tex[2];
	bool textured;
	bool perspective;
	bool premultiply;       // the setup engine multiplies S and T by RHW
	s32 lod_bias;           // taken off the level of detail, in 2^-23 levels
	u32 tex_amask;          // forced texture alpha when TEX_MAP_ALPHA_IN_TEXTURE is clear
	int shade;              // SHADE_SOLID, SHADE_FLAT or SHADE_GOURAUD
	int flat_vertex;        // vertex giving the colour in flat shading: 0 first (see queue_prim()), 2 last
	u32 solid_color;        // SOLID_COLOR, for solid shading
	u32 fpu_setup;
	float subpixels;        // positions a pixel, 4 or 16
	bool round_positions;   // to the nearest of them, not cut toward zero
	float window_x, window_y;   // added to every position

	u32 dst_base, dst_pitch;
	int dst_type, dst_bpp;
	bool dst_tiled;
	u32 dst_swap;           // tile_swap() of the destination
	u32 write_mask;
	s32 sc_left, sc_top, sc_right, sc_bottom;
	u32 aux_cntl;
	s32 aux[3][4];
	u8 rop;                 // ROP3 with the finished pixel as the source; PUML only does copies
	bool rop_pattern, rop_dst;      // what else it uses.  The 2D brush's registers need the emulation thread.

	u32 tex_cntl, misc;
	bool z_test, z_write, stencil;
	int z_func, z_width, z_bytes;
	bool z_tiled;
	u32 z_base, z_pitch, z_max;     // z_pitch in bytes
	u32 z_swap;             // tile_swap() of the Z buffer
	u8 sten_ref, sten_mask, sten_wmask;
	int sten_func, sten_fail_op, sten_zpass_op, sten_zfail_op;

	u32 const_color;
	u8 light_fn, light_alpha_fn;    // TEX_LIGHT_FN and ALPHA_LIGHT_FN
	bool specular, fog, fog_table;
	u32 fog_color;
	u8 fog_entries[257];            // for table fog only
	bool alpha_test;
	int alpha_func;
	u32 alpha_ref;
	bool blend;
	int blend_how;          // ALPHA_COMB_FCN: bit 1 subtracts, bit 0 doesn't clamp
	int blend_src, blend_dst;
	texel_key key;          // the first unit's
	int dither;             // DITHER_NONE, DITHER_TABLE or DITHER_DIFFUSE
	bool dither_reset;      // diffusion starts each row without an error
	bool round_color;       // half a step is added before bits are dropped

	bool sync;              // samples system memory or uses a pattern, so can't leave the emulation thread
	u32 palette[256];       // texture palette, for palettised textures only
};

// what a triangle's PUML block reads (region TRI): the planes of draw_triangle,
// with row holding this row's values at x = 0
struct puml_tri
{
	static constexpr int PLANES = PL_COUNT;
	s64 z_row, z_dx;                // see depth_plane; the row's value where x is 0
	u32 level_row[LEVELS], level_dx[LEVELS];    // see level_plane; the same
	u32 coord_row[PLANES], coord_dx[PLANES];    // see coord_plane; the same
	float coord_scale[PLANES];      // of S and T, see coord_plane::divided()
	float row[PLANES];              // floats are enough for the level of detail
	float dx[PLANES], dy[PLANES];
	float tex_w[2], tex_h[2];       // largest level, for the level of detail
	// the largest level as sample_level() addresses it, for blocks that fetch texels themselves
	u32 tex_vbase[2], tex_pitch[2]; // VRAM byte address, bytes per line (16-bit texels)
	u32 tex_wi[2], tex_hi[2];       // size in texels
	u32 tex_direct[2];              // 16-bit and wholly in VRAM, so read directly
	u32 tex_swap[2];                // tile_swap()
	u32 dither_row;                 // this row of the dither table, four bits for each of four pixels
	u32 dither_error[2];            // what diffusion has left over at the start of the run, see diffuse_start()
};

// Z over a triangle, for the centre of pixel (x, y): (base + dx * x + dy * y) >> SHIFT, as a fraction
// of 32 bits.  Sums may wrap on the way.
struct depth_plane
{
	static constexpr int FRACTION = 26;     // below the vertices' 24 bits
	static constexpr int SHIFT = FRACTION - 8;
	s64 base, dx, dy;

	s64 row(int y) const { return s64(u64(base) + u64(dy) * u64(s64(y))); }
	static u32 at(s64 row, s64 dx, int x) { return u32(std::clamp<s64>(s64(u64(row) + u64(dx) * u64(s64(x))) >> SHIFT, 0, 0xffff'ffff)); }
};

// A colour channel over a triangle, for the centre of pixel (x, y).  The setup engine counts levels
// with 12 bits of fraction and modulo 512: 0-255 are as they are, 256-383 give 255 and the rest 0.
// Here they're moved up to the top of 32 bits, which does the modulo, and by 128 levels, so that
// the ones below 0 aren't the highest.
struct level_plane
{
	static constexpr int UP = 7, SHIFT = UP + 12, BIAS = 128;
	u32 base, dx, dy;

	u32 row(int y) const { return base + dy * u32(y); }
	static int at(u32 row, u32 dx, int x) { return std::clamp(int((row + dx * u32(x)) >> SHIFT) - BIAS, 0, 255); }
};

// S, T or Q over a triangle, for the centre of pixel (x, y).  The setup engine counts in 2^-27 of
// the power of two above the largest of the three vertices'.
struct coord_plane
{
	static constexpr int BITS = 27, SPARE = 9;      // SPARE of them don't get into the division
	u32 base, dx, dy;
	int exponent;

	u32 row(int y) const { return base + dy * u32(y); }
	static s32 at(u32 row, u32 dx, int x) { return s32(row + dx * u32(x)); }

	// 1 / Q as 18 bits, and the power of two to go with it: 1 for Q from 2^(exponent - 1) on, 2 below ...
	static u32 reciprocal(s32 q, float &power);
	// ... S / Q by these, times scale: 2^(S's exponent - Q's - 17)
	static float divided(s32 s, u32 reciprocal, float power, float scale)
	{
		const s32 sign = s >> 31;
		return float(s32((u64(u32((s >> SPARE) ^ sign)) * reciprocal) >> 18) ^ sign) * scale * power;
	}
};

// 3D primitives waiting for the render threads, each with its state
enum : u8
{
	PRIM_TRIANGLE = 0,
	PRIM_LINE,
	PRIM_POINT,
	PRIM_FILL               // a 2D fill; state indexes the batch's fills
};

struct queued_prim
{
	u8 kind;
	bool swapped;           // see queue_prim()
	u8 first;
	u32 state;
	vertex3d v[3];
};

// A few spans of VRAM byte addresses, kept apart so that the colour buffer,
// the Z buffer and the textures don't merge into one range covering the
// command buffers between them.  Past MAX spans, the one that grows least
// absorbs the new one.
struct vram_ranges
{
	static constexpr int MAX = 4;
	u32 lo[MAX], hi[MAX];
	int count = 0;

	void add(u32 start, u32 end)
	{
		int best = 0;
		u32 best_growth = ~0U;
		for (int i = 0; i < count; i++)
		{
			// touching or overlapping spans merge for nothing
			const u32 growth = ((start <= hi[i]) && (end >= lo[i])) ? 0 : ((std::max(hi[i], end) - std::min(lo[i], start)) - (hi[i] - lo[i]));
			if (growth < best_growth)
			{
				best = i;
				best_growth = growth;
			}
		}
		if (best_growth && (count < MAX))
		{
			lo[count] = start;
			hi[count] = end;
			count++;
			return;
		}
		lo[best] = std::min(lo[best], start);
		hi[best] = std::max(hi[best], end);
	}

	bool overlaps(u32 start, u32 end) const
	{
		for (int i = 0; i < count; i++)
			if ((start < hi[i]) && (end > lo[i]))
				return true;
		return false;
	}

	bool overlaps(const vram_ranges &other) const
	{
		for (int i = 0; i < other.count; i++)
			if (overlaps(other.lo[i], other.hi[i]))
				return true;
		return false;
	}
};

// A scaled copy, as setup_scale() and scaler_blit() work it out.  fast means plot() reduces to
// the colour compare and write mask inside the clip rectangle.
struct scale_job
{
	raster_state rs;        // what the scaler shares with 3D: combining, blending, dithering, keys, the palette
	bool replicate, fast, compare;
	bool plain;             // the texel is the pixel, but for its format
	bool raw;               // and that's the same
	u32 raw_alpha;          // the alpha to set then
	bool gradient;          // no source: the colours come from the interpolators, see setup_gradient()
	u32 plane[8][3];        // each one's start and steps across and down, modulo 2^25
	bool border_row;        // the filter takes the border colour for its upper row, see scale_texel()
	bool compare_pair;      // pixels are compared by the other pixel of their aligned pair
	bool src_tiled, direct16;
	int src_fmt, dtype, bpp;
	u32 src_base, src_pitch;        // the pitch in texels
	u32 last_u, last_v;     // the source's last texel
	u32 u0, v0, x_inc, y_inc;       // in 1/65536 texels
	u32 wmask;
	s32 dst_x, dst_y;
	int w, h;
	u32 dpitch;
	u32 dst_offset;
	bool dst_tile;
	s32 clip_l, clip_r, clip_t, clip_b;
};

// A 2D rectangle fill reduced to a constant source and pattern, as
// make_fill() works it out: plot() for every pixel inside the scissor.
struct fill_job
{
	u32 base, pitch;
	int bpp;
	bool tiled;
	u8 rop;
	u32 pat, src, wmask, value;
	bool uses_dst, read_dst;
	s32 left, right, top, bottom;
	int x_step, y_step;
};

// A colour HOSTDATA_BLT whose pixels all came in one packet: what
// host_data_w() and plot() do, from a copy of the data.
struct host_job
{
	u32 base, pitch;
	int bpp;
	bool tiled, swap;
	u8 rop;
	u32 pat, wmask;
	bool read_dst;
	s32 x0, y0;
	int w, h;
	s32 left, right, top, bottom;
	std::vector<u32> data;
};

// A blit from a colour source in memory, as copy_rect() works it out: the
// columns and rows whose destination is inside the scissor, and what plot()
// does to each pixel.
struct copy_job
{
	u32 src_base, spitch, dst_base, pitch;
	int bpp;
	bool src_tiled, dst_tiled;
	u8 rop;
	u32 pat, wmask;
	bool compare, read_dst;
	s32 dst_x, dst_y, src_x, src_y;
	int x_step, y_step;
	int col0, col1, row0, row1;
	s32 src_right, src_bottom;
};

// LOG_PROBE: what happened to one pixel, recorded by the render threads
struct probe_event
{
	char why;               // z: depth fail, k: keyed or masked out, a: alpha test, w: written
	u32 misc, tex_cntl, tex_base;
	float s, t;
	u32 texel, old, res, z, zstored;
};


class renderer
{
public:
	// LOG_PERF: the frames the guest shows, counted by the chip
	struct frame_counts
	{
		u32 flips = 0;
		u32 screen_blits = 0;       // copies to the screen,
		u32 presents = 0;           // those of a 3D frame,
		u32 queued = 0;             // and those queued behind it
	};

	// regs, tex_palette and fog_table are the chip's own: the register file, dword-indexed, the texture
	// palette and the 256 entries for table fog.  Only setup_raster_state() and work on the emulation thread read them.
	renderer(device_t &device, render_client &client, u8 *vram, u32 vram_size, const u32 *regs, const u32 *tex_palette, const u8 *fog_table);
	~renderer();

	device_t &device() const { return m_device; }

	void register_save() ATTR_COLD;
	void reset();
	void discard();         // drops what's queued, and waits for what's rendering

	// 3D: take the state once per primitive packet, then queue its primitives
	void setup_raster_state();
	const raster_state &state() const { return m_rs; }
	// swapped: the setup engine has a triangle's last two vertices in each other's places, which
	// decides ties between them.  first: which of the three gives a triangle its colour if it's
	// flat shaded by the first vertex
	void queue_prim(u8 kind, const vertex3d &v0, const vertex3d &v1, const vertex3d &v2, bool swapped = false, u8 first = 0);
	float prim_clocks(u8 kind, const vertex3d &v0, const vertex3d &v1, const vertex3d &v2) const;   // the time it takes on a card
	void kick_full_batch() { if (m_pending->prims.size() >= RENDER_BATCH_PRIMS) kick_render(); }
	void kick_if_idle();    // or full: more will follow soon

	// 2D operations for the render threads
	void queue_fill(const fill_job &f);
	void do_fill(const fill_job &f, int band, int bands);
	void queue_copy(const copy_job &j, u32 src_lo, u32 src_hi, u32 dst_lo, u32 dst_hi);
	void copy_rows(const copy_job &j, int band, int bands);
	host_job &new_host_job();       // to be filled in, then queued with the VRAM it writes
	void queue_host_job(u32 lo, u32 hi);
	bool setup_scale(scale_job &j, u64 &src_lo, u64 &src_hi);   // from the registers; false if there's nothing to draw
	bool setup_gradient(scale_job &j, bool leftwards, bool upwards);    // the same for a rectangle without a source
	void queue_scale(const scale_job &j, u32 src_lo, u32 src_hi, u32 dst_lo, u32 dst_hi);
	void run_scale(const scale_job &j, bool parallel);
	bool threaded() const { return m_band_count > 1; }

	// submitting work and waiting for it
	void kick_render(const std::source_location &where = std::source_location::current());
	void wait_for_render(const std::source_location &where = std::source_location::current());
	void wait_for_vram_span(u32 start, u32 end, bool write, const std::source_location &where = std::source_location::current());
	void wait_for_vram_read(u32 addr, const std::source_location &where = std::source_location::current()) { wait_for_vram_span(addr, addr + 4, false, where); }
	void wait_for_vram_write(u32 addr, const std::source_location &where = std::source_location::current()) { wait_for_vram_span(addr, addr + 4, true, where); }
	void wait_for_scanout(u32 lo, u32 hi);
	std::unique_lock<std::shared_mutex> lock_scanout();
	bool drew_into(u32 lo, u32 hi) const { return (lo < m_3d_dst_hi) && (m_3d_dst_lo < hi); }   // the last 3D state

	// pixels and surfaces
	u32 read_pixel(u32 base, u32 pitch, int bpp, int x, int y, bool tiled = false) const;
	void write_pixel(u32 base, u32 pitch, int bpp, int x, int y, u32 data, bool tiled = false);
	u32 read_texel(u32 base, u32 pitch, int x, int y, int fmt, int pal_fmt, bool tiled = false, const u32 *palette = nullptr, u32 *stored = nullptr);
	void rows_span(u32 base, u32 pitch, int bpp, s32 top, s32 bottom, s32 right, u32 &lo, u32 &hi) const;
	static u32 rop3(u8 rop, u32 p, u32 s, u32 d);
	static void unpack_color(int dtype, u32 pix, float &r, float &g, float &b, float &a);

	// logging, once a screen update
	frame_counts &frames() { return m_frames; }
	void log_progress(u32 frame_count);

private:
	static constexpr size_t RENDER_BATCH_PRIMS = 2048;   // queued primitives that start a render

	// destination rows [first, last) of a scale job for one render thread
	struct scale_band
	{
		renderer *owner;
		const scale_job *job;
		int first, last;
	};

	struct render_batch;

	// One render work item: rows in 16-line stripes are dealt out to the
	// bands round robin, so the bands never share a byte of a linear or
	// tiled surface and each sees its primitives in order.  A scale job's
	// rows are split into contiguous runs instead.
	struct render_band
	{
		renderer *owner;
		render_batch *batch;
		int index;
		int count;
	};

	// Primitives with the states they use, or one scale job, and the VRAM
	// they read (textures, the scaler source) and write (colour, Z and
	// stencil, the scaler destination).  Batches render one after another,
	// each started by the last band of the one before; done tells the
	// emulation thread that it may reuse the batch.
	struct render_batch
	{
		std::vector<raster_state> states;
		std::vector<const puml::compiled *> blocks;     // each state's PUML block, or nullptr
		std::vector<u32> perf_ids;          // LOG_PERF: each state's statistics slot
		std::vector<queued_prim> prims;
		vram_ranges reads, writes;
		std::vector<fill_job> fills;
		vram_ranges fill_writes;    // what the fills write, which other bands mustn't read
		bool is_scale = false, is_host = false, is_copy = false;
		scale_job scale;
		host_job host;
		copy_job copy;              // a present: a copy of a 3D frame to the screen
		render_band bands[16];
		std::atomic<int> bands_left{ 0 };
		std::atomic<bool> done{ false };
		osd_ticks_t launched = 0;           // LOG_PERF: when the first band started
		std::atomic<u64> band_ticks{ 0 };   // LOG_PERF: time the bands spent working
		std::atomic<u64> band_cpu_ns{ 0 };  // LOG_PERF: thread CPU time the bands got while working

		bool empty() const { return prims.empty() && !is_scale && !is_host && !is_copy; }
		void clear() { states.clear(); blocks.clear(); perf_ids.clear(); band_ticks.store(0); band_cpu_ns.store(0); prims.clear(); fills.clear(); fill_writes.count = 0; reads.count = 0; writes.count = 0; is_scale = is_host = is_copy = false; host.data.clear(); done.store(false); }
	};

	device_t &m_device;
	render_client &m_client;
	u8 *const m_vram;
	const u32 m_vram_mask;
	const u32 *const m_regs;
	const u32 *const m_tex_palette;
	const u8 *const m_fog_table;
	const bool m_probing;               // LOG_PROBE

	raster_state m_rs;
	osd_work_queue *m_render_queue;
	int m_band_count;                   // render work items per batch
	std::unique_ptr<render_batch> m_pending;    // being queued by the emulation thread
	std::deque<std::unique_ptr<render_batch>> m_outstanding;    // submitted, oldest first
	std::vector<std::unique_ptr<render_batch>> m_spare;
	std::mutex m_chain_lock;            // guards m_chain and m_chain_busy
	std::deque<render_batch *> m_chain; // submitted but not started
	bool m_chain_busy;                  // a batch is rendering
	std::shared_mutex m_scanout_lock;   // queued presents hold it shared, screen_update() exclusive
	std::mutex m_probe_lock;
	std::vector<probe_event> m_probe;
	u32 m_probe_frame;
	bool m_tile_warned;
	u64 m_perf_prims, m_perf_batches, m_perf_waits, m_perf_sync;
	std::unique_ptr<puml::jit> m_puml;  // pixel pipeline code generation
	std::unordered_set<std::string> m_puml_refused;     // keys the generator or backends turned down
	std::atomic<u32> m_puml_mismatches; // PUML_VERIFY differences
	std::vector<std::string> m_puml_verify_log;         // guarded by m_probe_lock
	osd_ticks_t m_perf_wait_ticks;
	u32 m_perf_second;

	// LOG_PERF detail: why batches were submitted and waited for (by call site),
	// how busy the render threads were, and where their time went by state
	struct perf_site
	{
		const char *file;
		u32 line;
		std::string func;
		u32 kicks, waits;
		u64 kick_prims;
		osd_ticks_t wait_ticks;
	};
	static constexpr u32 PERF_STATES = 1024;    // the last slot collects the rest
	std::vector<perf_site> m_perf_sites;
	std::unordered_map<std::string, u32> m_perf_state_ids;
	std::vector<std::string> m_perf_state_desc;
	std::atomic<u64> m_perf_state_ticks[PERF_STATES];
	std::atomic<u64> m_perf_state_pixels[PERF_STATES];
	std::atomic<u64> m_perf_state_prims[PERF_STATES];
	std::atomic<u64> m_perf_fill_ticks, m_perf_band_busy, m_perf_band_slots, m_perf_batch_wall, m_perf_band_cpu_ns;
	frame_counts m_frames;
	u32 m_perf_last_vblank;
	u32 m_3d_dst_lo, m_3d_dst_hi;       // the bytes the last 3D state draws into
	bool m_dst3d_tile_logged;
	u32 m_zpitch_logged;

	u8 system_read8(u32 addr) { return u8(m_client.render_read32(addr & ~3U) >> ((addr & 3) * 8)); }

	void host_rows(const host_job &j, int first, int last);
	bool scale_texel(const scale_job &j, u32 u, u32 v, color4 &c);
	color4 gradient_color(const scale_job &j, int col, int row);
	void scale_rows(const scale_job &j, int first, int last);
	static void *scale_band_callback(void *param, int threadid);
	void puml_start();
	void puml_stop();
	void setup_texunit(texunit &unit, int which);
	void launch_batch(render_batch *batch);
	void retire_batches();
	std::unique_ptr<render_batch> spare_batch();
	void wait_for_outstanding(const std::source_location &where = std::source_location::current());
	void wait_for_batch(render_batch *batch, const std::source_location &where = std::source_location::current());
	render_batch *last_batch_touching(u32 start, u32 end, bool write, bool skip_presents);
	perf_site &perf_site_for(const std::source_location &where);
	void note_3d_destination(const raster_state &rs);
	static u64 thread_cpu_ns();
	u32 perf_state_id(const raster_state &rs, const puml::compiled *block);
	void perf_log_detail(u32 frame_count);
	void note_vram_use(render_batch &batch, const raster_state &rs);
	void texture_spans(const raster_state &rs, vram_ranges &ranges) const;
	void perf_tick(u32 frame_count);
	static void *render_band_callback(void *param, int threadid);
	void render_batch_band(const render_batch &batch, int band, int bands);
	static void apply_solid_color(const raster_state &rs, vertex3d &v);
	static void direct_st(const raster_state &rs, vertex3d &v);
	static void place(const raster_state &rs, vertex3d &v);
	u32 draw_triangle(const raster_state &rs, const vertex3d &p0, const vertex3d &p1, const vertex3d &p2, bool swapped, u8 first, int band, int bands, const puml::compiled *block = nullptr);
	std::string puml_key(const raster_state &rs) const;
	bool puml_generate(const raster_state &rs, puml::block &b) const;
	const puml::compiled *puml_block(const raster_state &rs);
	static void puml_texture(const puml::ctx &c, puml::frame &f, u64 param);
	static void puml_fetch_texture(puml::builder &g, int unit, const texunit &tu, int s, int t, int texel, int fzero, int fone);
	void puml_verify_pixel(const puml::compiled &code, puml::ctx &pc, puml::frame &pf, const raster_state &rs, int x, int y, const std::function<void ()> &cpp);
	void puml_flush_log();
	void draw_point(const raster_state &rs, const vertex3d &v, const vertex3d &flat, int band, int bands);
	void draw_line3d(const raster_state &rs, const vertex3d &v0, const vertex3d &v1, const vertex3d &flat, int band, int bands);
	void shade_pixel(const raster_state &rs, int x, int y, const vertex3d &p, u32 z, const int *lod, u32 *error, int step = -1);     // z: 32 bits, p.z isn't used; error: dither_error, step: along a line
	static int texture_lod(const raster_state &rs, float n, float q);
	u32 sample_texture(const texunit &unit, const u32 *palette, float s, float t, int lod, const texel_key *key, bool &drawn);
	u32 sample_level(const texunit &unit, const u32 *palette, int slot, float s, float t, bool linear, const texel_key *key, bool &drawn);
	bool key_rejects(const texel_key &key, const texunit &unit, u32 base, int w, int x, int y, bool tiled);
	u32 decode_texel(int fmt, int pal_fmt, u32 raw, const u32 *palette) const;
	static color4 combine(u32 cntl, bool first, const color4 &t, const color4 &input, const color4 &c, const color4 &k);
	static int table_fog(const raster_state &rs, u32 z);
	struct triangle_setup
	{
		triangle_setup(const vertex3d &v0, const vertex3d &v1, const vertex3d &v2, bool swapped);
		std::pair<s64, s64> steps(double d1, double d2, double unit) const;

		const vertex3d *v[3];       // the top one first
		double across[2], down[2];  // sides divided by the area
		s32 x0, y0;                 // the top vertex in sixteenths of a pixel
		s32 column, row;            // the first pixel whose centre is beside and below it ...
		int from_x, from_y;         // ... and how far away that is, in sixteenths
		bool edge_left;             // the edge from the top to the bottom vertex goes left ...
		bool walk_left;             // ... and rows are drawn from it to the left
	};
	static depth_plane setup_depth(const raster_state &rs, const triangle_setup &t);
	static level_plane setup_level(const triangle_setup &t, float c0, float c1, float c2);
	static coord_plane setup_coord(const triangle_setup &t, double c0, double c1, double c2);
	static void diffuse_start(const raster_state &rs, int x, int y, u32 *error);
	static u32 dither_row(int y);
	static u32 pack_pixel(const raster_state &rs, const color4 &c, int x, int y, u32 *error);
	static void puml_table_fog(const puml::ctx &c, puml::frame &f, u64 param);
	static color4 blend_factors(int mode, const color4 &s, const color4 &d);
	static void blend_pixel(const raster_state &rs, color4 &c, u32 old);
};


// 24-bit pixels can straddle a tile column, so they're addressed a byte at a time
inline u32 renderer::read_pixel(u32 base, u32 pitch, int bpp, int x, int y, bool tiled) const
{
	const u32 xb = u32(x) * bpp;
	const u32 addr = base + surface_offset(base, xb, u32(y), pitch, tiled);
	switch (bpp)
	{
	case 1: return m_vram[addr & m_vram_mask];
	case 2: return get_u16le(&m_vram[addr & m_vram_mask & ~1]);
	case 3:
		return m_vram[addr & m_vram_mask]
				| (m_vram[(base + surface_offset(base, xb + 1, u32(y), pitch, tiled)) & m_vram_mask] << 8)
				| (m_vram[(base + surface_offset(base, xb + 2, u32(y), pitch, tiled)) & m_vram_mask] << 16);
	case 4: return get_u32le(&m_vram[addr & m_vram_mask & ~3]);
	default: return 0;
	}
}

inline void renderer::write_pixel(u32 base, u32 pitch, int bpp, int x, int y, u32 data, bool tiled)
{
	const u32 xb = u32(x) * bpp;
	const u32 addr = base + surface_offset(base, xb, u32(y), pitch, tiled);
	switch (bpp)
	{
	case 1: m_vram[addr & m_vram_mask] = u8(data); break;
	case 2: put_u16le(&m_vram[addr & m_vram_mask & ~1], data); break;
	case 3:
		m_vram[addr & m_vram_mask] = u8(data);
		m_vram[(base + surface_offset(base, xb + 1, u32(y), pitch, tiled)) & m_vram_mask] = u8(data >> 8);
		m_vram[(base + surface_offset(base, xb + 2, u32(y), pitch, tiled)) & m_vram_mask] = u8(data >> 16);
		break;
	case 4: put_u32le(&m_vram[addr & m_vram_mask & ~3], data); break;
	}
}

// ROP3: bit (P<<2 | S<<1 | D) of the code gives the result
inline u32 renderer::rop3(u8 rop, u32 p, u32 s, u32 d)
{
	switch (rop)
	{
	case 0x00: return 0;
	case 0xff: return ~0U;
	case 0xcc: return s;
	case 0xf0: return p;
	case 0xaa: return d;
	case 0x33: return ~s;
	case 0x0f: return ~p;
	case 0x55: return ~d;
	case 0x66: return s ^ d;
	case 0x5a: return p ^ d;
	case 0x88: return s & d;
	case 0xee: return s | d;
	case 0xa0: return p & d;
	case 0xfa: return p | d;
	default:
	{
		u32 r = 0;
		for (int i = 0; i < 8; i++)
		{
			if (!BIT(rop, i))
				continue;
			r |= (BIT(i, 2) ? p : ~p) & (BIT(i, 1) ? s : ~s) & (BIT(i, 0) ? d : ~d);
		}
		return r;
	}
	}
}

} // namespace rage128

#endif // MAME_VIDEO_RAGE128_RENDER_H
