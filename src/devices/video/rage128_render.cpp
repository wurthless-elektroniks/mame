// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128 rendering

    The chip (rage128.cpp) decodes registers and packets and hands over
    vertices, and 2D operations worked out as jobs.  This file queues them,
    runs them on the render threads and draws the pixels.  Triangles are
    normally shaded by generated code: see rage128_puml.cpp.

***************************************************************************/

#include "emu.h"
#include "rage128_render.h"

#include "video/rgbutil.h"

#include "corefloat.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <thread>
#if !defined(_WIN32)
#include <time.h>
#endif

#define LOG_UNIMPL   (1U << 1)
#define LOG_TILE     (1U << 2)
#define LOG_PERF     (1U << 3)
#define LOG_PROBE    (1U << 4)

#define VERBOSE (LOG_PERF)
#include "logmacro.h"

#define LOGUNIMPL(...)  LOGMASKED(LOG_UNIMPL, __VA_ARGS__)
#define LOGTILE(...)    LOGMASKED(LOG_TILE, __VA_ARGS__)
#define LOGPERF(...)    LOGMASKED(LOG_PERF, __VA_ARGS__)
#define LOGPROBE(...)   LOGMASKED(LOG_PROBE, __VA_ARGS__)

// The pixel pipeline is the reference PUML blocks are checked against byte for
// byte, so the compiler mustn't fuse multiplies and adds here (GCC and clang
// both do by default on arm64); PUML never does.
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif


namespace rage128 {

namespace {

// LOG_PROBE logs every 3D write or rejection at this pixel of the 3D destination
constexpr int PROBE_X = 316, PROBE_Y = 190;

// render batches queued or rendering before the emulation thread waits for the oldest
constexpr size_t MAX_OUTSTANDING_BATCHES = 16;

inline bool depth_test(int fn, u32 incoming, u32 stored)
{
	switch (fn & 7)
	{
	case 0: return false;
	case 1: return incoming < stored;
	case 2: return incoming <= stored;
	case 3: return incoming == stored;
	case 4: return incoming >= stored;
	case 5: return incoming > stored;
	case 6: return incoming != stored;
	default: return true;
	}
}

// Z_STEN_CNTL_C stencil operations: keep, zero, replace, increment, decrement, invert
inline u8 stencil_op(int op, u8 value, u8 ref)
{
	switch (op & 7)
	{
	case 1: return 0;
	case 2: return ref;
	case 3: return (value == 0xff) ? value : (value + 1);
	case 4: return value ? (value - 1) : 0;
	case 5: return ~value;
	default: return value;
	}
}

// 4:2:2 and 4:4:4 texels to RGB, exactly as a card does it (pcipoke, rage128_3d_tex.py)
inline u32 yuv_to_rgb(int y, int u, int v)
{
	y = (74 * (std::clamp(y, 16, 235) - 16) + 32) >> 6;
	u = std::clamp(u, 16, 240) - 128;
	v = std::clamp(v, 16, 240) - 128;
	const int r = y + ((100 * v) >> 6), g = y - ((25 * u) >> 6) - ((52 * v) >> 6), b = y + 2 * u;
	return (u32(std::clamp(r, 0, 255)) << 16) | (u32(std::clamp(g, 0, 255)) << 8) | u32(std::clamp(b, 0, 255));
}

// What the filter takes for a texel_yuv() texel: A, Y, U and V from the top byte down, as the
// border colour register has them.  In raw texels it's A, V, Y and U.
inline u32 yuv_parts(int fmt, u32 raw)
{
	if (fmt == 8)
		return 0xff00'8080 | ((raw & 0xff) << 16);
	return ((fmt == 14) ? (raw & 0xff00'0000) : 0xff00'0000) | ((raw & 0xffff) << 8) | ((raw >> 16) & 0xff);
}

// and what comes out of it, as ARGB8888
inline u32 yuv_parts_to_argb(u32 c)
{
	return (c & 0xff00'0000) | yuv_to_rgb((c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
}

// ARGB8888 with 16 bits for each channel, for the filters below
inline u64 spread(u32 c)
{
	const u64 v = (u64(c) << 16 | c) & 0x0000'ffff'0000'ffffULL;
	return (v | (v << 8)) & 0x00ff'00ff'00ff'00ffULL;
}

inline u32 gather(u64 v)
{
	v &= 0x00ff'00ff'00ff'00ffULL;
	v = (v | (v >> 8)) & 0x0000'ffff'0000'ffffULL;
	return u32(v | (v >> 16));
}

// The bilinear filter of a card, bit for bit: weights are in sixteenths, and a bit more is
// kept between blending across and blending down (pcipoke, rage128_3d_tex.py).
inline u32 filter_texels(u32 c00, u32 c01, u32 c10, u32 c11, u32 fx, u32 fy)
{
	const u64 p = ((spread(c00) * (16 - fx) + spread(c01) * fx + 0x0004'0004'0004'0004ULL) >> 3) & 0x01ff'01ff'01ff'01ffULL;
	const u64 q = ((spread(c10) * (16 - fx) + spread(c11) * fx + 0x0004'0004'0004'0004ULL) >> 3) & 0x01ff'01ff'01ff'01ffULL;
	return gather((p * (16 - fy) + q * fy + 0x0010'0010'0010'0010ULL) >> 5);
}

// two levels blended, also in sixteenths
inline u32 blend_levels(u32 c0, u32 c1, u32 f)
{
	return gather((spread(c0) * (16 - f) + spread(c1) * f + 0x0008'0008'0008'0008ULL) >> 4);
}

// a texel coordinate wrapped into a level n texels across, or -1 for the border colour
inline int tex_wrap(int c, int n, int mode)
{
	switch (mode)
	{
	case TEX_WRAP:
		return c & (n - 1);
	case TEX_MIRROR:        // tex_fold() has done the rest
	case TEX_CLAMP:
		return std::clamp(c, 0, n - 1);
	default:
		return ((c < 0) || (c >= n)) ? -1 : c;
	}
}

// what two of the modes do to a coordinate before texels are looked up, in texels of a level n across
inline float tex_fold(float c, float n, int mode)
{
	switch (mode)
	{
	case TEX_MIRROR:
	{
		const float m = c - std::floor(c / (n * 2.0f)) * (n * 2.0f);
		return std::min(m, n * 2.0f - m);
	}
	case TEX_BORDER:        // to just below the end
		return std::clamp(c, 0.0f, n * RECIPROCAL_ONE);
	default:
		return c;
	}
}

// keep wild texture coordinates in a range that converts to int safely
inline float tex_coord(float v)
{
	return (v > -16'777'216.0f) ? std::min(v, 16'777'216.0f) : -16'777'216.0f;    // also catches NaN
}

inline color4 unpack_argb(u32 c)
{
	return color4{ int(c >> 24), int((c >> 16) & 0xff), int((c >> 8) & 0xff), int(c & 0xff) };
}

inline color4 same(int v) { return color4{ v, v, v, v }; }

// The card's arithmetic on channels, where 255 stands for 1 (pcipoke, rage128_3d_pipe.py)
inline int clamp255(int v) { return std::clamp(v, 0, 255); }
inline int multiply(int a, int b) { return (a * (b + 1)) >> 8; }
inline int mix(int a, int b, int weight) { return b + (((a - b) * (weight ? (weight + 1) : 0)) >> 8); }

// an interpolated colour or fog factor, cut to a whole number
inline int channel(float v) { return (v > 0.0f) ? int(std::min(v, 255.0f)) : 0; }

// Z in steps of 2^-24; 1.0 gives the last one
inline u32 depth24(float z) { return (z > 0.0f) ? std::min(u32(std::min(z, 1.0f) * 16'777'216.0f), 0xff'ffffU) : 0; }

// cut to the 24 significant bits of a float
inline double cut24(double v) { return std::bit_cast<double>(std::bit_cast<u64>(v) & ~((u64(1) << 29) - 1)); }

} // anonymous namespace


renderer::renderer(device_t &device, render_client &client, u8 *vram, u32 vram_size, const u32 *regs, const u32 *tex_palette, const u8 *fog_table)
	: m_device(device)
	, m_client(client)
	, m_vram(vram)
	, m_vram_mask(vram_size - 1)
	, m_regs(regs)
	, m_tex_palette(tex_palette)
	, m_fog_table(fog_table)
	, m_probing(VERBOSE & LOG_PROBE)
{
	std::memset(&m_rs, 0, sizeof(m_rs));
	m_3d_dst_lo = m_3d_dst_hi = 0;
	m_tile_warned = false;
	m_dst3d_tile_logged = false;
	m_zpitch_logged = ~0U;

	// one band per render thread; with no threads the queue runs the items itself
	m_render_queue = osd_work_queue_alloc(WORK_QUEUE_FLAG_MULTI | WORK_QUEUE_FLAG_HIGH_FREQ | WORK_QUEUE_FLAG_COARSE);
	const int bands = std::clamp(osd_work_queue_thread_count(m_render_queue), 1, 16);
	m_band_count = bands;
	m_device.logerror("3D: %d render threads (work queue reports %d; host reports %u hardware threads)\n",
			bands, osd_work_queue_thread_count(m_render_queue), std::thread::hardware_concurrency());
	m_pending = spare_batch();
	m_chain_busy = false;
	m_probe_frame = 0;
	m_perf_prims = m_perf_batches = m_perf_waits = m_perf_sync = 0;
	m_perf_wait_ticks = 0;
	m_perf_second = 0;
	m_perf_sites.clear();
	m_perf_state_ids.clear();
	m_perf_state_desc.clear();
	for (u32 i = 0; i < PERF_STATES; i++)
		m_perf_state_ticks[i] = m_perf_state_pixels[i] = m_perf_state_prims[i] = 0;
	m_perf_fill_ticks = m_perf_band_busy = m_perf_band_slots = m_perf_batch_wall = 0;
	m_perf_last_vblank = 0;

	puml_start();
}

renderer::~renderer()
{
	wait_for_render();
	puml_stop();
	osd_work_queue_free(m_render_queue);
}

void renderer::register_save()
{
	m_device.save_item(NAME(m_3d_dst_lo));
	m_device.save_item(NAME(m_3d_dst_hi));
}

void renderer::reset()
{
	discard();
	m_3d_dst_lo = m_3d_dst_hi = 0;
}

void renderer::discard()
{
	m_pending->clear();
	wait_for_render();
}

void renderer::log_progress(u32 frame_count)
{
	perf_tick(frame_count);
	if (VERBOSE & LOG_PROBE)
	{
		std::vector<probe_event> events;
		{
			std::lock_guard<std::mutex> lock(m_probe_lock);
			events.swap(m_probe);
		}
		if (!events.empty())
			LOGPROBE("probe %d,%d, screen update %u:\n", PROBE_X, PROBE_Y, m_probe_frame++);
		for (const probe_event &e : events)
		{
			LOGPROBE("  %c MISC %08x TEX_CNTL_C %08x tex %08x st %f,%f texel %08x z %04x/%04x dst %08x -> %08x\n",
					e.why, e.misc, e.tex_cntl, e.tex_base, e.s, e.t, e.texel, e.z, e.zstored, e.old, e.res);
		}
	}
}


/***************************************************************************
    3D rendering threads

    After powervr2.cpp: primitives are queued with a copy of the state they
    were issued with, and rendered on the OSD work queue while emulation
    carries on.  Each work item draws every primitive of a batch, but only
    the rows of its own 16-line stripes.  Up to MAX_OUTSTANDING_BATCHES
    batches are in flight; each starts when the one before it is done.  2D
    fills ride along with the primitives (each band fills its own rows), and
    a scaler job or a colour host data blit is a batch of its own, so the
    CPU doesn't wait for them either.  Each batch records the VRAM it
    may read and write, and anything else that touches VRAM (the apertures,
    CCE fetches from local memory, the 2D rectangles, host data, the screen
    update) waits only when it overlaps, so the result doesn't depend on
    host timing.  The VGA window, lines, the register-driven scaler, GUI DMA
    and save states wait for everything.  Primitives that sample system
    memory are drawn on the emulation thread, since only it may touch the bus.
***************************************************************************/

void renderer::queue_prim(u8 kind, const vertex3d &v0, const vertex3d &v1, const vertex3d &v2, bool swapped, u8 first)
{
	if (m_rs.sync)
	{
		m_perf_sync++;
		note_3d_destination(m_rs);
		wait_for_render();
		switch (kind)
		{
		case PRIM_TRIANGLE:
		{
			const puml::compiled *const block = puml_block(m_rs);
			const osd_ticks_t start = (VERBOSE & LOG_PERF) ? osd_ticks() : 0;
			const u32 pixels = draw_triangle(m_rs, v0, v1, v2, swapped, first, 0, 1, block);
			if (VERBOSE & LOG_PERF)
			{
				const u32 id = perf_state_id(m_rs, block);
				m_perf_state_ticks[id] += osd_ticks() - start;
				m_perf_state_pixels[id] += pixels;
				m_perf_state_prims[id]++;
			}
			break;
		}
		case PRIM_LINE: draw_line3d(m_rs, v0, v1, m_rs.flat_vertex ? v1 : v0, 0, 1); break;
		default: draw_point(m_rs, v0, v0, 0, 1); break;
		}
		return;
	}

	if (m_pending->states.empty() || std::memcmp(&m_pending->states.back(), &m_rs, sizeof(raster_state)))
	{
		// a texture a fill in this batch writes may be in another band's rows
		if (m_pending->fill_writes.count)
		{
			vram_ranges textures;
			texture_spans(m_rs, textures);
			if (m_pending->fill_writes.overlaps(textures))
				kick_render();
		}
		note_3d_destination(m_rs);
		// (compiling may flush the cache, which first waits for everything queued)
		const puml::compiled *const block = puml_block(m_rs);
		m_pending->states.push_back(m_rs);
		m_pending->blocks.push_back(block);
		if (VERBOSE & LOG_PERF)
			m_pending->perf_ids.push_back(perf_state_id(m_rs, block));
		note_vram_use(*m_pending, m_rs);
	}
	render_batch &batch = *m_pending;

	queued_prim &p = batch.prims.emplace_back();
	p.kind = kind;
	p.swapped = swapped;
	p.first = first;
	p.state = u32(batch.states.size() - 1);
	p.v[0] = v0;
	p.v[1] = v1;
	p.v[2] = v2;
}

// Engine clocks a primitive with the current state takes on a real card, its vertices and state
// changes aside.  Measured on a Rage 128 GL with full rectangles in each mode, then with the frames
// of Nanosaur and Unreal a few triangles at a time (pcipoke, rage128_3d_time.py).  The engine draws
// two pixels a clock.  Reading textures, blending and a 32-bit Z buffer cost more, and whichever is
// slowest sets the pace; fog, specular, dithering and masks cost nothing, and pixels that fail the
// Z test as much as others.  Lines take several clocks a pixel, and blended ones far more.
float renderer::prim_clocks(u8 kind, const vertex3d &v0, const vertex3d &v1, const vertex3d &v2) const
{
	const raster_state &rs = m_rs;
	auto line = [&rs] (const vertex3d &a, const vertex3d &b) {
		const float dx = std::abs(b.x - a.x), dy = std::abs(b.y - a.y);
		const float pixel = !rs.blend ? 3.5f : ((dy * 8.0f) < dx) ? 19.0f : 9.0f;
		return std::clamp(std::max(dx, dy) * pixel, 30.0f, 40000.0f);
	};
	if (kind != PRIM_TRIANGLE)
		return (kind == PRIM_LINE) ? line(v0, v1) : 25.0f;

	const float ex1 = v1.x - v0.x, ey1 = v1.y - v0.y, ex2 = v2.x - v0.x, ey2 = v2.y - v0.y;
	const float cross = ex1 * ey2 - ex2 * ey1;
	if (!std::isfinite(cross) || (cross == 0.0f))
		return 0.0f;
	const bool front = BIT(rs.fpu_setup, 0) ? (cross < 0.0f) : (cross > 0.0f);
	switch (BIT(rs.fpu_setup, 18) ? 3 : BIT(rs.fpu_setup, front ? 3 : 1, 2))
	{
	case 0: return 0.0f;    // culled
	case 1: return 75.0f;
	case 2: return line(v0, v1) + line(v1, v2) + line(v2, v0);
	}

	// only roughly clipped: no more than the scissor's part of the box around it
	const float cols = std::min(std::max({ v0.x, v1.x, v2.x }), rs.sc_right + 1.0f) - std::max(std::min({ v0.x, v1.x, v2.x }), float(rs.sc_left));
	const float rows = std::min(std::max({ v0.y, v1.y, v2.y }), rs.sc_bottom + 1.0f) - std::max(std::min({ v0.y, v1.y, v2.y }), float(rs.sc_top));
	if (!(cols > 0.0f) || !(rows > 0.0f))
		return 0.0f;
	const float area = std::abs(cross) * 0.5f;
	const float pixels = std::min(area, cols * rows);

	const bool blend_alpha = ((rs.blend_src == 4) && (rs.blend_dst == 5)) || ((rs.blend_src < 2) && (rs.blend_dst < 2));
	float pixel = 0.5f;
	if (rs.z_test && (rs.z_bytes == 4))
		pixel = rs.z_write ? 0.95f : 0.6f;
	if (rs.blend)
		pixel = std::max(pixel, !blend_alpha ? 1.0f : (rs.dst_bpp == 4) ? 0.7f : 0.5f);

	float texels = 0.0f;
	for (int i = 0; i < 2; i++)
	{
		const texunit &tu = rs.tex[i];
		if (!tu.enabled)
			continue;

		// texels for each pixel along a side, on average over the triangle
		const bool second = i && tu.sec_st;
		auto st = [&rs, second] (const vertex3d &v) {
			const float q = (rs.perspective && !rs.premultiply && (v.w != 0.0f)) ? (1.0f / v.w) : 1.0f;
			return std::pair<float, float>((second ? v.s1 : v.s0) * q, (second ? v.t1 : v.t0) * q);
		};
		const auto [s0, t0] = st(v0);
		const auto [s1, t1] = st(v1);
		const auto [s2, t2] = st(v2);
		const float covered = std::abs((s1 - s0) * (t2 - t0) - (s2 - s0) * (t1 - t0)) * 0.5f * float(1 << (tu.width_l2 + tu.height_l2));
		float density = std::sqrt(covered / area);
		if (!std::isfinite(density))
			density = 1.0f;

		// the filter, and further apart than two texels the cache helps less and less
		const bool mipmapped = !tu.mip_disable && (tu.min_filter >= 2);
		const bool linear = (density > 1.0f) ? BIT(tu.min_filter, 0) : tu.linear_mag;
		float clocks = !linear ? 0.5f : (density < 0.35f) ? 0.65f : 0.87f;
		if (mipmapped && (density > 1.0f))
			clocks *= (tu.min_filter >= 4) ? 1.7f : 1.0f;
		else if (density > 2.0f)
			clocks = std::max(clocks, 0.31f * std::min(density, 8.0f));
		texels += clocks * ((TEXEL_BITS[tu.fmt] == 32) ? 1.65f : 1.0f);
	}
	if (rs.tex[0].enabled && rs.tex[1].enabled)
		texels *= 1.4f;     // two textures take more than twice as long as one
	if (rs.blend && !blend_alpha && (texels > 0.0f))
		pixel += 0.19f;

	return pixels * std::max(pixel, texels) + rows * 3.0f;
}

// Submit the queued primitives.  They start at once if nothing else is
// rendering, otherwise when the batches before them are done.
void renderer::kick_render(const std::source_location &where)
{
	if (m_pending->empty())
		return;

	// keep the number of batches in flight bounded (shows up as kick_render's own site)
	retire_batches();
	if (m_outstanding.size() >= MAX_OUTSTANDING_BATCHES)
		wait_for_batch(m_outstanding.front().get(), where);

	render_batch *const batch = m_pending.get();
	if (VERBOSE & LOG_PERF)
	{
		perf_site &site = perf_site_for(where);
		site.kicks++;
		site.kick_prims += batch->prims.size();
	}
	m_perf_prims += batch->prims.size();
	m_perf_batches++;
	for (int i = 0; i < m_band_count; i++)
		batch->bands[i] = render_band{ this, batch, i, m_band_count };
	m_outstanding.push_back(std::move(m_pending));
	m_pending = spare_batch();

	bool start;
	{
		std::lock_guard<std::mutex> lock(m_chain_lock);
		start = !m_chain_busy;
		if (start)
			m_chain_busy = true;
		else
			m_chain.push_back(batch);
	}
	if (start)
		launch_batch(batch);
	if (DEBUG_SYNC_RENDER)
		wait_for_outstanding();
}

void renderer::kick_if_idle()
{
	retire_batches();
	if (m_outstanding.empty())
		kick_render();
	else
		kick_full_batch();
}

// Called without m_chain_lock held: with no render threads the work queue
// runs the items, and so the next batch, on the calling thread.
void renderer::launch_batch(render_batch *batch)
{
	if (VERBOSE & LOG_PERF)
		batch->launched = osd_ticks();
	batch->bands_left.store(m_band_count, std::memory_order_relaxed);
	osd_work_item_queue_multiple(m_render_queue, render_band_callback, m_band_count, &batch->bands[0], sizeof(render_band), WORK_ITEM_FLAG_AUTO_RELEASE);
}

// finished batches go back to the spare list, oldest first
void renderer::retire_batches()
{
	while (!m_outstanding.empty() && m_outstanding.front()->done.load(std::memory_order_acquire))
	{
		m_outstanding.front()->clear();
		m_spare.push_back(std::move(m_outstanding.front()));
		m_outstanding.pop_front();
	}
}

std::unique_ptr<renderer::render_batch> renderer::spare_batch()
{
	if (m_spare.empty())
	{
		auto batch = std::make_unique<render_batch>();
		batch->prims.reserve(RENDER_BATCH_PRIMS + 1024);
		return batch;
	}
	std::unique_ptr<render_batch> batch = std::move(m_spare.back());
	m_spare.pop_back();
	return batch;
}

// Every submitted batch is in VRAM when this returns.
void renderer::wait_for_outstanding(const std::source_location &where)
{
	retire_batches();
	if (m_outstanding.empty())
		return;

	const osd_ticks_t start = osd_ticks();
	while (!osd_work_queue_wait(m_render_queue, osd_ticks_per_second() * 10)) { }
	retire_batches();
	m_perf_waits++;
	const osd_ticks_t waited = osd_ticks() - start;
	m_perf_wait_ticks += waited;
	if (VERBOSE & LOG_PERF)
	{
		perf_site &site = perf_site_for(where);
		site.waits++;
		site.wait_ticks += waited;
	}
}

// Everything queued so far is in VRAM when this returns.
void renderer::wait_for_render(const std::source_location &where)
{
	kick_render(where);
	wait_for_outstanding(where);
}

// An access by anything but the render threads to a span of VRAM waits only
// for batches that may write it (a read) or touch it at all (a write).  The
// ranges are conservative, so the result doesn't depend on host timing.
void renderer::wait_for_vram_span(u32 start, u32 end, bool write, const std::source_location &where)
{
	if (m_pending->writes.overlaps(start, end) || (write && m_pending->reads.overlaps(start, end)))
	{
		wait_for_render(where);
		return;
	}

	retire_batches();
	render_batch *const batch = last_batch_touching(start, end, write, false);
	if (batch)
		wait_for_batch(batch, where);
}

// The newest submitted batch not yet done that may write a span (a read) or
// touch it at all (a write), optionally passing over queued presents.  Batches
// finish in order, so once it is done so is everything before it.
renderer::render_batch *renderer::last_batch_touching(u32 start, u32 end, bool write, bool skip_presents)
{
	render_batch *last = nullptr;
	for (const auto &batch : m_outstanding)
	{
		if (batch->done.load(std::memory_order_acquire) || (skip_presents && batch->is_copy))
			continue;
		if (batch->writes.overlaps(start, end) || (write && batch->reads.overlaps(start, end)))
			last = batch.get();
	}
	return last;
}

// Wait until a submitted batch, and so every one before it, is in VRAM.  The
// newest one is waited for through the work queue, which has this thread
// render as well; for an older one this thread only waits, so that the
// batches after it carry on rendering behind it.
void renderer::wait_for_batch(render_batch *batch, const std::source_location &where)
{
	if (batch->done.load(std::memory_order_acquire))
	{
		retire_batches();
		return;
	}
	if (batch == m_outstanding.back().get())
	{
		wait_for_outstanding(where);
		return;
	}

	const osd_ticks_t start = osd_ticks();
	while (!batch->done.load(std::memory_order_acquire))
		std::this_thread::yield();
	retire_batches();
	m_perf_waits++;
	const osd_ticks_t waited = osd_ticks() - start;
	m_perf_wait_ticks += waited;
	if (VERBOSE & LOG_PERF)
	{
		perf_site &site = perf_site_for(where);
		site.waits++;
		site.wait_ticks += waited;
	}
}

// before the lines shown are drawn, whose VRAM this is
void renderer::wait_for_scanout(u32 lo, u32 hi)
{
	if (m_pending->writes.overlaps(lo, hi))
	{
		wait_for_render();
	}
	else
	{
		// a present that hasn't been copied yet leaves the previous frame showing
		retire_batches();
		render_batch *const batch = last_batch_touching(lo, hi, false, PRESENT_QUEUE);
		if (batch)
			wait_for_batch(batch);
	}
}

// held while the screen is drawn, so that no present is copied meanwhile
std::unique_lock<std::shared_mutex> renderer::lock_scanout()
{
	std::unique_lock<std::shared_mutex> scanout(m_scanout_lock, std::defer_lock);
	if (PRESENT_QUEUE)
		scanout.lock();
	return scanout;
}

// The VRAM a 2D operation can reach on a surface: rows top to bottom, in whole
// 16-line tiles, out to column right.  A span past the end of VRAM is all of it.
void renderer::rows_span(u32 base, u32 pitch, int bpp, s32 top, s32 bottom, s32 right, u32 &lo, u32 &hi) const
{
	top = std::max<s32>(top, 0);
	if ((bottom < top) || (right < 0))
	{
		lo = hi = 0;
		return;
	}
	const u64 vram_size = u64(m_vram_mask) + 1;
	const u64 start = u64(base & m_vram_mask) + u64(pitch) * u64(top & ~15);
	const u64 end = u64(base & m_vram_mask) + u64(pitch) * u64((bottom + 16) & ~15) + u64(right + 1) * u64(std::max(bpp, 1));
	if (end > vram_size)
	{
		lo = 0;
		hi = u32(vram_size);
	}
	else
	{
		lo = u32(start);
		hi = u32(end);
	}
}

// Widen a batch's VRAM ranges to cover what a state can reach: the colour and
// Z buffers down to the scissor's bottom (rounded up to whole 16-line tiles)
// and every texture level the filters can select.  A range that wraps around
// the end of VRAM covers all of it.
void renderer::note_vram_use(render_batch &batch, const raster_state &rs)
{
	const u64 vram_size = u64(m_vram_mask) + 1;
	auto add = [vram_size] (vram_ranges &ranges, u32 base, u64 bytes) {
		const u64 end = u64(base) + bytes;
		if (end > vram_size)
			ranges.add(0, u32(vram_size));
		else
			ranges.add(base, u32(end));
	};

	if ((rs.sc_bottom >= 0) && (rs.sc_right >= 0))
	{
		const u64 rows = (u64(rs.sc_bottom) + 16) & ~u64(15);
		if (rs.dst_bpp)
			add(batch.writes, rs.dst_base & m_vram_mask, u64(rs.dst_pitch) * rows + u64(rs.sc_right + 1) * rs.dst_bpp);
		if (rs.z_test || rs.stencil)
			add(batch.writes, rs.z_base & m_vram_mask, u64(rs.z_pitch) * rows + u64(rs.sc_right + 1) * rs.z_bytes);
	}

	texture_spans(rs, batch.reads);
}

// every texture level a state's filters can select, in whole 16-line tiles
void renderer::texture_spans(const raster_state &rs, vram_ranges &ranges) const
{
	const u64 vram_size = u64(m_vram_mask) + 1;
	for (const texunit &unit : rs.tex)
	{
		if (!unit.enabled || !TEXEL_BITS[unit.fmt])
			continue;
		const bool mipmapped = !unit.mip_disable && (unit.min_filter >= 2);
		for (int slot = mipmapped ? 0 : unit.top; slot <= unit.top; slot++)
		{
			const u32 base = unit.offset[slot] & TEX_OFFSET_MASK;
			if (base >= AGP_WINDOW_BASE)
				continue;
			const int shift = unit.top - slot;
			const u64 w = u64(1) << std::max(unit.width_l2 - shift, 0);
			const u64 h = u64(1) << std::max(unit.height_l2 - shift, 0);
			const u64 pitch = std::max<u64>((w * TEXEL_BITS[unit.fmt]) >> 3, 1);
			const u64 start = base & m_vram_mask, end = start + pitch * ((h + 15) & ~u64(15));
			if (end > vram_size)
				ranges.add(0, u32(vram_size));
			else
				ranges.add(u32(start), u32(end));
		}
	}
}

// LOG_PERF: once per emulated second, how much 3D went to the render threads
// and how long emulation was held up waiting for it
void renderer::perf_tick(u32 frame_count)
{
	puml_flush_log();
	const u32 second = m_device.machine().time().seconds();
	if (second == m_perf_second)
		return;
	m_perf_second = second;
	if (m_perf_prims || m_perf_waits || m_perf_sync)
	{
		LOGPERF("3D: %u primitives in %u batches, %u drawn on the emulation thread (system memory textures), %u waits for the render threads totalling %.1f ms\n",
				u32(m_perf_prims), u32(m_perf_batches), u32(m_perf_sync), u32(m_perf_waits),
				double(m_perf_wait_ticks) * 1000.0 / double(osd_ticks_per_second()));
		perf_log_detail(frame_count);
	}
	m_perf_prims = m_perf_batches = m_perf_waits = m_perf_sync = 0;
	m_perf_wait_ticks = 0;
}

// the bytes a 3D state can draw into, for spotting the present of a 3D frame
void renderer::note_3d_destination(const raster_state &rs)
{
	if (rs.dst_bpp)
		rows_span(rs.dst_base, rs.dst_pitch, rs.dst_bpp, rs.sc_top, rs.sc_bottom, rs.sc_right, m_3d_dst_lo, m_3d_dst_hi);
}

// LOG_PERF: CPU time the calling thread has used, where the host can say
u64 renderer::thread_cpu_ns()
{
#if defined(CLOCK_THREAD_CPUTIME_ID)
	struct timespec ts;
	if (!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts))
		return u64(ts.tv_sec) * 1'000'000'000U + u64(ts.tv_nsec);
#endif
	return 0;
}

// LOG_PERF: the statistics for a call site of kick_render() and the waits
renderer::perf_site &renderer::perf_site_for(const std::source_location &where)
{
	for (perf_site &s : m_perf_sites)
		if ((s.line == where.line()) && !std::strcmp(s.file, where.file_name()))
			return s;

	// "void rage128::renderer::queue_prim(u8, ...)" -> "queue_prim"
	std::string func = where.function_name();
	const size_t paren = func.find('(');
	if (paren != std::string::npos)
		func.resize(paren);
	const size_t colons = func.rfind("::");
	if (colons != std::string::npos)
		func.erase(0, colons + 2);
	const size_t space = func.rfind(' ');
	if (space != std::string::npos)
		func.erase(0, space + 1);
	m_perf_sites.push_back(perf_site{ where.file_name(), u32(where.line()), func, 0, 0, 0, 0 });
	return m_perf_sites.back();
}

// LOG_PERF: a statistics slot per distinct pipeline configuration, named by
// what drives its cost: texture units and their filters, blending, depth,
// stencil, fog, the destination format and whether a PUML block shades it
u32 renderer::perf_state_id(const raster_state &rs, const puml::compiled *block)
{
	std::string desc;
	if (rs.textured)
	{
		for (int u = 0; u < 2; u++)
		{
			const texunit &tu = rs.tex[u];
			if (!tu.enabled)
				continue;
			desc += util::string_format("tex%d fmt %d %dx%d min %d mag %s%s%s%s comb %08x; ", u, tu.fmt, 1 << tu.width_l2, 1 << tu.height_l2,
					tu.min_filter, tu.linear_mag ? "linear" : "nearest", tu.mip_disable ? " nomip" : "", tu.need_lod ? " lod" : "",
					(tu.offset[tu.top] >> 30) ? " tiled" : "", tu.combine);
		}
		desc += rs.perspective ? "persp; " : "";
	}
	else
		desc += "untextured; ";
	if (rs.blend)
		desc += util::string_format("blend %d/%d%s; ", rs.blend_src, rs.blend_dst, (rs.blend_how & 2) ? " sub" : "");
	if (rs.z_test)
		desc += util::string_format("z fn %d%s %d-bit; ", rs.z_func, rs.z_write ? " write" : "", rs.z_bytes * 8);
	if (rs.stencil)
		desc += "stencil; ";
	if (rs.alpha_test)
		desc += util::string_format("atest %d; ", rs.alpha_func);
	if (rs.fog)
		desc += "fog; ";
	if (rs.specular)
		desc += "spec; ";
	if (rs.dither)
		desc += "dither; ";
	if (rs.key.on())
		desc += "keys; ";
	desc += util::string_format("dst %d%s; %s", rs.dst_type, rs.dst_tiled ? " tiled" : "", block ? block->backend_name : "C++ path");

	const auto it = m_perf_state_ids.find(desc);
	if (it != m_perf_state_ids.end())
		return it->second;
	const u32 id = std::min<u32>(u32(m_perf_state_desc.size()), PERF_STATES - 1);
	if (id < PERF_STATES - 1)
	{
		m_perf_state_desc.push_back(desc);
		m_perf_state_ids.emplace(std::move(desc), id);
	}
	return id;
}

// LOG_PERF: the second's waits and submits by call site, the render threads'
// use of their time, and the configurations that took it
void renderer::perf_log_detail(u32 frame_count)
{
	const double ms = 1000.0 / double(osd_ticks_per_second());

	std::vector<perf_site *> sites;
	for (perf_site &s : m_perf_sites)
		if (s.kicks || s.waits)
			sites.push_back(&s);
	std::sort(sites.begin(), sites.end(), [] (const perf_site *a, const perf_site *b) { return a->wait_ticks > b->wait_ticks; });
	std::string waits, kicks;
	for (const perf_site *s : sites)
		if (s->waits && (waits.size() < 400))
			waits += util::string_format(" %s:%u %ux %.1f ms;", s->func, s->line, s->waits, double(s->wait_ticks) * ms);
	std::sort(sites.begin(), sites.end(), [] (const perf_site *a, const perf_site *b) { return a->kicks > b->kicks; });
	for (const perf_site *s : sites)
		if (s->kicks && (kicks.size() < 400))
			kicks += util::string_format(" %s:%u %ux (%u prims each);", s->func, s->line, s->kicks, u32(s->kick_prims / s->kicks));
	LOGPERF("3D frames: %u flips, %u copies to the screen (%u presenting 3D, %u queued behind the frame), %u vblanks this emulated second\n",
			m_frames.flips, m_frames.screen_blits, m_frames.presents, m_frames.queued, frame_count - m_perf_last_vblank);
	m_frames = frame_counts();
	m_perf_last_vblank = frame_count;
	LOGPERF("3D waits by site:%s\n", waits.empty() ? " none" : waits);
	LOGPERF("3D submits by site:%s\n", kicks.empty() ? " none" : kicks);
	for (perf_site &s : m_perf_sites)
		s.kicks = s.waits = 0, s.kick_prims = 0, s.wait_ticks = 0;

	const u64 busy = m_perf_band_busy.exchange(0), slots = m_perf_band_slots.exchange(0), wall = m_perf_batch_wall.exchange(0);
	const u64 fill = m_perf_fill_ticks.exchange(0), cpu_ns = m_perf_band_cpu_ns.exchange(0);
	LOGPERF("3D render threads: %d bands busy %.1f ms of %.1f ms in batches (%.0f%%; the rest idle at batch ends), batches in flight %.1f ms, fills %.1f ms\n",
			m_band_count, double(busy) * ms, double(slots) * ms, slots ? (100.0 * double(busy) / double(slots)) : 0.0, double(wall) * ms, double(fill) * ms);
	// wall time a band is busy but not on a CPU is time it was descheduled or blocked
	if (cpu_ns)
		LOGPERF("3D render threads: %.1f ms of thread CPU time in those %.1f ms busy (%.0f%%)\n",
				double(cpu_ns) / 1e6, double(busy) * ms, busy ? (100.0 * double(cpu_ns) / 1e6 / (double(busy) * ms)) : 0.0);

	struct entry { u32 id; u64 ticks, pixels, prims; };
	std::vector<entry> states;
	for (u32 i = 0; i < PERF_STATES; i++)
	{
		const u64 t = m_perf_state_ticks[i].exchange(0), px = m_perf_state_pixels[i].exchange(0), pr = m_perf_state_prims[i].exchange(0);
		if (t || pr)
			states.push_back(entry{ i, t, px, pr });
	}
	std::sort(states.begin(), states.end(), [] (const entry &a, const entry &b) { return a.ticks > b.ticks; });
	for (size_t n = 0; (n < states.size()) && (n < 6); n++)
	{
		const entry &e = states[n];
		LOGPERF("3D state %u: %.1f ms, %u prims, %u pixels (%.1f ns each): %s\n", e.id, double(e.ticks) * ms, u32(e.prims), u32(e.pixels),
				e.pixels ? (double(e.ticks) * 1e9 / double(osd_ticks_per_second()) / double(e.pixels)) : 0.0,
				(e.id < m_perf_state_desc.size()) ? m_perf_state_desc[e.id] : std::string("(other states)"));
	}
}

void *renderer::render_band_callback(void *param, int threadid)
{
	const render_band &band = *reinterpret_cast<const render_band *>(param);
	renderer *const owner = band.owner;
	render_batch *const batch = band.batch;
	const osd_ticks_t band_start = (VERBOSE & LOG_PERF) ? osd_ticks() : 0;
	const u64 cpu_start = (VERBOSE & LOG_PERF) ? thread_cpu_ns() : 0;
	if (batch->is_scale)
	{
		const scale_job &j = batch->scale;
		owner->scale_rows(j, j.h * band.index / band.count, j.h * (band.index + 1) / band.count);
	}
	else if (batch->is_host)
	{
		const host_job &j = batch->host;
		owner->host_rows(j, j.h * band.index / band.count, j.h * (band.index + 1) / band.count);
	}
	else if (batch->is_copy)
	{
		std::shared_lock<std::shared_mutex> scanout(owner->m_scanout_lock);
		owner->copy_rows(batch->copy, band.index, band.count);
	}
	else
	{
		owner->render_batch_band(*batch, band.index, band.count);
	}

	if (VERBOSE & LOG_PERF)
	{
		batch->band_ticks.fetch_add(osd_ticks() - band_start, std::memory_order_relaxed);
		batch->band_cpu_ns.fetch_add(thread_cpu_ns() - cpu_start, std::memory_order_relaxed);
	}

	// The last band to finish starts the next batch.  Once done is set the
	// emulation thread may reuse the batch, so nothing here touches it after.
	if (batch->bands_left.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		if (VERBOSE & LOG_PERF)
		{
			// bands idle before the last one finishes are time lost to the batch barrier
			const u64 wall = osd_ticks() - batch->launched;
			owner->m_perf_batch_wall.fetch_add(wall, std::memory_order_relaxed);
			owner->m_perf_band_slots.fetch_add(wall * u64(band.count), std::memory_order_relaxed);
			owner->m_perf_band_busy.fetch_add(batch->band_ticks.load(std::memory_order_relaxed), std::memory_order_relaxed);
			owner->m_perf_band_cpu_ns.fetch_add(batch->band_cpu_ns.load(std::memory_order_relaxed), std::memory_order_relaxed);
		}
		render_batch *next = nullptr;
		{
			std::lock_guard<std::mutex> lock(owner->m_chain_lock);
			batch->done.store(true, std::memory_order_release);
			if (owner->m_chain.empty())
			{
				owner->m_chain_busy = false;
			}
			else
			{
				next = owner->m_chain.front();
				owner->m_chain.pop_front();
			}
		}
		if (next)
			owner->launch_batch(next);
	}
	return nullptr;
}

void renderer::render_batch_band(const render_batch &batch, int band, int bands)
{
	for (const queued_prim &p : batch.prims)
	{
		const osd_ticks_t start = (VERBOSE & LOG_PERF) ? osd_ticks() : 0;
		u32 pixels = 0;
		switch (p.kind)
		{
		case PRIM_TRIANGLE: pixels = draw_triangle(batch.states[p.state], p.v[0], p.v[1], p.v[2], p.swapped, p.first, band, bands, batch.blocks[p.state]); break;
		case PRIM_LINE: draw_line3d(batch.states[p.state], p.v[0], p.v[1], batch.states[p.state].flat_vertex ? p.v[1] : p.v[0], band, bands); break;
		case PRIM_FILL: do_fill(batch.fills[p.state], band, bands); break;
		default: draw_point(batch.states[p.state], p.v[0], p.v[0], band, bands); break;
		}
		if (VERBOSE & LOG_PERF)
		{
			const osd_ticks_t spent = osd_ticks() - start;
			if (p.kind == PRIM_FILL)
				m_perf_fill_ticks.fetch_add(spent, std::memory_order_relaxed);
			else
			{
				const u32 id = batch.perf_ids[p.state];
				m_perf_state_ticks[id].fetch_add(spent, std::memory_order_relaxed);
				m_perf_state_pixels[id].fetch_add(pixels, std::memory_order_relaxed);
				m_perf_state_prims[id].fetch_add(1, std::memory_order_relaxed);
			}
		}
	}
}


/***************************************************************************
    2D operations on the render threads
***************************************************************************/

// A fill goes in with the primitives, each band filling the rows of its own
// stripes, which is only safe while no other band reads what it writes: not
// as a texture, and not as part of a surface laid out differently from the
// 3D colour or Z buffer.  Otherwise it starts a new batch, after everything
// before it; primitives that later sample it start another (see queue_prim).
void renderer::queue_fill(const fill_job &f)
{
	u32 lo, hi;
	rows_span(f.base, f.pitch, f.bpp, f.top, f.bottom, f.right, lo, hi);

	const raster_state &rs = m_rs;
	const u32 base = f.base & m_vram_mask;
	const bool colour = (base == (rs.dst_base & m_vram_mask)) && (f.pitch == rs.dst_pitch) && (f.bpp == rs.dst_bpp) && (f.tiled == rs.dst_tiled);
	const bool depth = (base == (rs.z_base & m_vram_mask)) && (f.pitch == rs.z_pitch) && (f.bpp == rs.z_bytes) && (f.tiled == rs.z_tiled);
	if (m_pending->reads.overlaps(lo, hi) || (m_pending->writes.overlaps(lo, hi) && !colour && !depth))
		kick_render();

	render_batch &batch = *m_pending;
	batch.fills.push_back(f);
	queued_prim &p = batch.prims.emplace_back();
	p.kind = PRIM_FILL;
	p.state = u32(batch.fills.size() - 1);
	batch.writes.add(lo, hi);
	batch.fill_writes.add(lo, hi);
	if (batch.prims.size() >= RENDER_BATCH_PRIMS)
		kick_render();
}

// The rows of a fill in this band's 16-line stripes (all of them for one band).
void renderer::do_fill(const fill_job &f, int band, int bands)
{
	auto mine = [band, bands] (s32 y) { return (bands == 1) || (((y >> 4) % bands) == band); };

	// plain writes to a linear surface wholly in VRAM go a row at a time
	const u64 last = u64(f.base) + u64(f.bottom) * f.pitch + u64(f.right + 1) * f.bpp;
	if (!f.read_dst && (!f.tiled || !tile_pitch_ok(f.pitch)) && (f.bpp != 3) && !((f.base | f.pitch) & (f.bpp - 1)) && (last <= u64(m_vram_mask) + 1))
	{
		for (s32 y = f.top; y <= f.bottom; y++)
		{
			if (!mine(y))
				continue;
			u8 *p = &m_vram[f.base + u32(y) * f.pitch + u32(f.left) * f.bpp];
			const s32 n = f.right - f.left + 1;
			switch (f.bpp)
			{
			case 1: std::fill_n(p, n, u8(f.value)); break;
			case 2: for (s32 i = 0; i < n; i++) put_u16le(p + i * 2, u16(f.value)); break;
			default: for (s32 i = 0; i < n; i++) put_u32le(p + i * 4, f.value); break;
			}
		}
		return;
	}

	// in the rectangle's own direction, in case a narrow pitch makes rows overlap
	for (s32 yi = f.top; yi <= f.bottom; yi++)
	{
		const s32 y = (f.y_step > 0) ? yi : (f.top + f.bottom - yi);
		if (!mine(y))
			continue;
		for (s32 xi = f.left; xi <= f.right; xi++)
		{
			const s32 x = (f.x_step > 0) ? xi : (f.left + f.right - xi);
			u32 res = f.value;
			if (f.read_dst)
			{
				const u32 dst = read_pixel(f.base, f.pitch, f.bpp, x, y, f.tiled);
				if (f.uses_dst)
					res = rop3(f.rop, f.pat, f.src, dst);
				res = (res & f.wmask) | (dst & ~f.wmask);
			}
			write_pixel(f.base, f.pitch, f.bpp, x, y, res, f.tiled);
		}
	}
}

// A present goes to the render threads as a batch of its own, after the frame.
void renderer::queue_copy(const copy_job &j, u32 src_lo, u32 src_hi, u32 dst_lo, u32 dst_hi)
{
	kick_render();
	render_batch &batch = *m_pending;
	batch.copy = j;
	batch.is_copy = true;
	batch.reads.add(src_lo, src_hi);
	batch.writes.add(dst_lo, dst_hi);
	kick_render();
}

// The rows of a copy in this band's 16-line stripes (all of them for one band).
// Only a copy whose source and destination don't overlap is split into bands.
void renderer::copy_rows(const copy_job &j, int band, int bands)
{
	for (int row = j.row0; row < j.row1; row++)
	{
		const int dy = j.dst_y + row * j.y_step;
		if ((bands > 1) && (((dy >> 4) % bands) != band))
			continue;
		const int sy = j.src_y + row * j.y_step;
		if ((sy < 0) || (sy > j.src_bottom))
			continue;
		for (int col = j.col0; col < j.col1; col++)
		{
			const int dx = j.dst_x + col * j.x_step;
			const int sx = j.src_x + col * j.x_step;
			if ((sx < 0) || (sx > j.src_right))
				continue;
			const u32 src = read_pixel(j.src_base, j.spitch, j.bpp, sx, sy, j.src_tiled);
			u32 res = src;
			if (j.read_dst)
			{
				const u32 dst = read_pixel(j.dst_base, j.pitch, j.bpp, dx, dy, j.dst_tiled);
				const u32 keep = j.compare ? m_client.render_compare(src, dst) : ~0U;
				if (!keep)
					continue;
				res = (rop3(j.rop, j.pat, src, dst) & j.wmask & keep) | (dst & ~(j.wmask & keep));
			}
			else if (j.rop != 0xcc)
				res = rop3(j.rop, j.pat, src, 0);
			write_pixel(j.dst_base, j.pitch, j.bpp, dx, dy, res, j.dst_tiled);
		}
	}
}

host_job &renderer::new_host_job()
{
	kick_render();
	return m_pending->host;
}

void renderer::queue_host_job(u32 lo, u32 hi)
{
	render_batch &batch = *m_pending;
	batch.writes.add(lo, hi);
	batch.is_host = true;
	kick_render();
}

void renderer::host_rows(const host_job &j, int first, int last)
{
	const int swap = (j.bpp == 2) ? 1 : 2;
	for (int row = first; row < last; row++)
	{
		const s32 y = j.y0 + row;
		if ((y < j.top) || (y > j.bottom))
			continue;
		for (int col = 0; col < j.w; col++)
		{
			const s32 x = j.x0 + col;
			if ((x < j.left) || (x > j.right))
				continue;
			const u32 i = u32(row) * u32(j.w) + u32(col);
			u32 src;
			if (j.bpp == 2)
			{
				const u32 d = j.swap ? aperture_swap(j.data[i >> 1], swap) : j.data[i >> 1];
				src = (i & 1) ? (d >> 16) : (d & 0xffff);
			}
			else
			{
				src = j.swap ? aperture_swap(j.data[i], swap) : j.data[i];
			}

			u32 res = src;
			if (j.read_dst)
			{
				const u32 dst = read_pixel(j.base, j.pitch, j.bpp, x, y, j.tiled);
				res = (rop3(j.rop, j.pat, src, dst) & j.wmask) | (dst & ~j.wmask);
			}
			else if (j.rop != 0xcc)
			{
				res = rop3(j.rop, j.pat, src, 0);
			}
			write_pixel(j.base, j.pitch, j.bpp, x, y, res, j.tiled);
		}
	}
}

// The scaler is the 3D engine's texture unit walking a rectangle.  Texel formats, the filter,
// combining, blending, the alpha test, the colour key, the alpha mask and dithering are those of
// 3D, by the same registers (pcipoke, rage128_2d_scaler.py).  The registers must be up to date,
// the 3D context's copies of the 2D ones too.  Only wants the destination's place and size.
bool renderer::setup_scale(scale_job &j, u64 &src_lo, u64 &src_hi)
{
	setup_raster_state();
	j.rs = m_rs;
	const u32 texcntl = m_regs[TEX_CNTL_C / 4], misc = m_regs[MISC_3D_STATE_CNTL_REG / 4];
	const u32 pitch = m_regs[SCALE_PITCH / 4], size = m_regs[SCALE_SRC_HEIGHT_WIDTH / 4];
	const texunit &tu = j.rs.tex[0];

	j.gradient = false;
	j.src_fmt = tu.fmt;
	j.dtype = j.rs.dst_type;
	j.bpp = j.rs.dst_bpp;
	j.replicate = BIT(misc, 10);

	// SCALE_PITCH bits 20:17 pick one of the 3D engine's offsets, the first one being SCALE_OFFSET_0;
	// bits 31:30 double the pitch, or double it twice.  3 does nothing.
	const int slot = BIT(pitch, 17, 4), times = BIT(pitch, 30, 2);
	const u32 offset = m_regs[((slot < 11) ? (PRIM_TEX_0_OFFSET_C / 4 + slot) : (SEC_TEX_0_OFFSET_C / 4 + slot - 11))];
	j.src_base = offset & TEX_OFFSET_MASK;
	j.src_tiled = BIT(offset, 31);
	j.src_pitch = ((pitch & 0x1ff) * 8) << ((times == 3) ? 0 : times);

	const int bits = TEXEL_BITS[j.src_fmt];
	if ((j.w <= 0) || (j.h <= 0) || !j.bpp || !bits || !j.src_pitch)
		return false;

	// Past the size in SCALE_SRC_HEIGHT_WIDTH the last texel repeats.  0 is no end.
	j.last_u = ((size & 0xfff) - 1) & 0xfff;
	j.last_v = (BIT(size, 16, 11) - 1) & 0x7ff;
	j.u0 = m_regs[SCALE_HACC / 4];
	j.v0 = m_regs[SCALE_VACC / 4];
	j.x_inc = m_regs[SCALE_X_INC / 4];
	j.y_inc = m_regs[SCALE_Y_INC / 4];

	// The keys don't need the texture switched on here, but the alpha mask does nothing with
	// texture alpha switched off.
	j.rs.key.fn = (texcntl & TEX_CHROMA_KEY_ENABLE) ? BIT(misc, 30, 2) : 0;
	j.rs.key.mask = (texcntl & TEX_AMASK_ENABLE) && !j.rs.tex_amask;
	const bool palettised = (j.src_fmt == 1) || (j.src_fmt == 2) || (j.src_fmt == 10);
	if (palettised)
		std::copy_n(m_tex_palette, std::size(j.rs.palette), j.rs.palette);

	// 3D drawing can leave its wrap mode for T here, and it counts.  Mode 3 mixes in the border
	// colour, and does so everywhere.  No other bit of PRIM_TEX_CNTL_C changes anything.
	j.border_row = tu.t_mode == TEX_BORDER;

	// combining function 0 is the texel, for colour and alpha
	j.plain = !(tu.combine & 0x0003'c00f) && !j.rs.key.on() && !j.rs.alpha_test && !j.rs.blend;

	// the memory the source may take: the rows and columns walked, and one more of each for the filter
	auto walked = [] (u32 start, u32 inc, int n, u32 limit, u32 last, u32 &lo, u32 &hi) {
		const s64 a = start & (limit - 1), b = a + s64(s32(inc)) * (n - 1);
		const bool wraps = (b < 0) || (b >= limit);
		lo = wraps ? 0 : std::min<u32>(std::min(a, b) >> 16, last);
		hi = wraps ? last : std::min<u32>((std::max(a, b) >> 16) + 1, last);
	};
	u32 u_lo, u_hi, v_lo, v_hi;
	walked(j.u0, j.x_inc, j.w, 1U << 28, j.last_u, u_lo, u_hi);
	walked(j.v0, j.y_inc, j.h, 1U << 27, j.last_v, v_lo, v_hi);
	if (j.src_tiled)
	{
		v_lo &= ~15U;
		v_hi |= 15;
	}
	const u64 pitch_bytes = (u64(j.src_pitch) * bits) >> 3;
	src_lo = u64(j.src_base) + v_lo * pitch_bytes;
	src_hi = u64(j.src_base) + v_hi * pitch_bytes + std::max<u64>(pitch_bytes, ((u64(u_hi) + 2) * bits) >> 3);
	if (j.src_tiled)
		src_hi = u64(j.src_base) + (v_hi + 1 + 16) * pitch_bytes;       // tiles swapped with their neighbours
	const bool linear = !j.src_tiled && (src_hi <= AGP_WINDOW_BASE) && (src_hi <= u64(m_vram_mask) + 1);
	j.direct16 = linear && (bits == 16) && !texel_paired(j.src_fmt);

	// the common copy: unpacking the texels and packing them again would change nothing
	j.raw = linear && j.plain && j.replicate && (j.src_fmt == j.dtype)
			&& ((j.dtype == 6) || (((j.dtype == 3) || (j.dtype == 4) || (j.dtype == 15)) && !j.rs.dither && !j.rs.round_color));
	j.raw_alpha = !j.rs.tex_amask ? 0 : (j.dtype == 3) ? 0x8000 : (j.dtype == 6) ? 0xff00'0000 : (j.dtype == 15) ? 0xf000 : 0;
	return true;
}

// With SCALE_3D_FN 2 or 3 the interpolators give a rectangle its colours, by steps and starts from
// the registers (pcipoke, rage128_2d_gradient.py).  Textures and the combiner have no part in it.
// Drawn right to left or bottom to top the steps go that way; it's turned round here.
bool renderer::setup_gradient(scale_job &j, bool leftwards, bool upwards)
{
	setup_raster_state();
	j.rs = m_rs;
	j.dtype = j.rs.dst_type;
	j.bpp = j.rs.dst_bpp;
	if ((j.w <= 0) || (j.h <= 0) || !j.bpp)
		return false;

	j.gradient = j.replicate = true;
	j.raw = j.border_row = j.src_tiled = j.direct16 = false;
	j.raw_alpha = 0;
	j.src_fmt = 0;
	j.src_base = j.src_pitch = j.last_u = j.last_v = j.u0 = j.v0 = j.x_inc = j.y_inc = 0;
	j.plain = !j.rs.alpha_test && !j.rs.blend;
	for (int i = 0; i < 8; i++)
	{
		const u32 *const reg = &m_regs[RED_X_INC / 4 + i * 3];
		u32 start = reg[2], across = reg[0], down = reg[1];
		if (leftwards)
		{
			start += u32(j.w - 1) * across;
			across = -across;
		}
		if (upwards)
		{
			// a card has taken two steps before the first row, and is two units short
			start += u32(j.h + 1) * down - 0x20;
			down = -down;
		}
		j.plane[i][0] = start;
		j.plane[i][1] = across;
		j.plane[i][2] = down;
	}
	return true;
}

// Levels are modulo 512, the last quarter of them being negative.
color4 renderer::gradient_color(const scale_job &j, int col, int row)
{
	auto level = [&j, col, row] (int i) -> int {
		const int v = BIT(j.plane[i][0] + u32(col) * j.plane[i][1] + u32(row) * j.plane[i][2], 16, 9);
		return (v >= 384) ? 0 : std::min(v, 255);
	};
	color4 c{ level(6), level(0), level(1), level(2) };
	if (j.rs.specular)
		for (int i = 1; i < 4; i++)
			c[i] += level(i + 2);
	if (j.rs.fog && !j.rs.fog_table)        // table fog hasn't been tried here
	{
		const color4 fog = unpack_argb(j.rs.fog_color);
		const int f = level(7);
		for (int i = 1; i < 4; i++)
			c[i] = mix(c[i], fog[i], f);
	}
	for (int i = 1; i < 4; i++)
		c[i] = std::min(c[i], 255);
	return c;
}

// What a pixel gets from the source, up to the combiner.  u and v are the texel's position in 1/65536
// texels, of which the scaler has 12 bits of whole ones across and 11 down.  They're unsigned, so
// anything left of or above the source is past its end.  Returns false if a key leaves the pixel out.
bool renderer::scale_texel(const scale_job &j, u32 u, u32 v, color4 &c)
{
	const u32 opaque = j.rs.tex_amask;
	const texel_key &key = j.rs.key;
	const bool yuv = !j.replicate && texel_yuv(j.src_fmt);
	const int x0 = std::min((u >> 16) & 0xfff, j.last_u), y0 = std::min((v >> 16) & 0x7ff, j.last_v);

	auto fetch = [this, &j, &key, yuv] (int x, int y, bool &drawn) -> u32 {
		u32 stored, texel;
		if (j.direct16)
		{
			const u32 addr = j.src_base + u32(y) * j.src_pitch * 2 + u32(x) * 2;
			stored = get_u16le(&m_vram[addr & m_vram_mask & ~1U]);
			texel = decode_texel(j.src_fmt, j.rs.tex[0].pal_fmt, stored, j.rs.palette);
		}
		else
		{
			texel = read_texel(j.src_base, j.src_pitch, x, y, j.src_fmt, j.rs.tex[0].pal_fmt, j.src_tiled, j.rs.palette, &stored);
		}
		if (key.on())
			drawn = !(key.mask && !(texel >> 24)) && ((key.fn < 2) ? !key.fn : (((stored & key.msk) == key.clr) != (key.fn == 3)));
		return yuv ? yuv_parts(j.src_fmt, stored) : texel;
	};

	u32 texel;
	if (j.replicate)
	{
		bool drawn = true;
		texel = fetch(x0, y0, drawn) | opaque;
		if (!drawn)
			return false;
	}
	else
	{
		const int x1 = std::min<int>(x0 + 1, j.last_u), y1 = std::min<int>(y0 + 1, j.last_v);
		const u32 fx = BIT(u, 12, 4), fy = BIT(v, 12, 4);
		bool drawn[4] = { true, true, true, true };
		u32 t[4] = { fetch(x0, y0, drawn[0]), fetch(x1, y0, drawn[1]), fetch(x0, y1, drawn[2]), fetch(x1, y1, drawn[3]) };
		if (key.on())
		{
			// as for textures: the nearest texel decides, and takes the place of any left out
			const int nearest = BIT(fx, 3) | (BIT(fy, 3) << 1);
			if (!drawn[nearest])
				return false;
			for (int i = 0; i < 4; i++)
				if (!drawn[i])
					t[i] = t[nearest];
		}
		for (u32 &i : t)
			i |= opaque;
		if (j.border_row && (fy >= 8) && (y1 != y0))
			t[0] = t[1] = j.rs.tex[0].border;
		texel = filter_texels(t[0], t[1], t[2], t[3], fx, fy);
		if (yuv)        // blended as it is, with 4:2:2 each texel having its own pair's chroma, then converted
			texel = yuv_parts_to_argb(texel);
	}

	c = unpack_argb(texel);
	// no functions that use the interpolated colour have been tried
	if (j.rs.tex[0].combine & 0x0003'c00f)
		c = combine(j.rs.tex[0].combine, true, c, same(255), same(0), unpack_argb(j.rs.const_color));
	return true;
}

void renderer::queue_scale(const scale_job &j, u32 src_lo, u32 src_hi, u32 dst_lo, u32 dst_hi)
{
	kick_render();
	render_batch &batch = *m_pending;
	batch.is_scale = true;
	batch.scale = j;
	if (src_hi > src_lo)
		batch.reads.add(src_lo, src_hi);
	batch.writes.add(dst_lo, dst_hi);
	kick_render();
}

// a scaler job done before this returns, shared among the render threads if parallel
void renderer::run_scale(const scale_job &j, bool parallel)
{
	wait_for_render();
	if (!parallel)
	{
		scale_rows(j, 0, j.h);
		return;
	}

	// the render threads are idle after wait_for_render()
	const int bands = m_band_count;
	scale_band items[16];
	for (int i = 0; i < bands; i++)
		items[i] = scale_band{ this, &j, j.h * i / bands, j.h * (i + 1) / bands };
	osd_work_item_queue_multiple(m_render_queue, scale_band_callback, bands, &items[0], sizeof(scale_band), WORK_ITEM_FLAG_AUTO_RELEASE);
	while (!osd_work_queue_wait(m_render_queue, osd_ticks_per_second() * 10)) { }
}

void *renderer::scale_band_callback(void *param, int threadid)
{
	const scale_band &band = *reinterpret_cast<const scale_band *>(param);
	band.owner->scale_rows(*band.job, band.first, band.last);
	return nullptr;
}

void renderer::scale_rows(const scale_job &j, int first, int last)
{
	// with the fast path only the columns inside the scissor are computed
	int col0 = 0, col1 = j.w - 1;
	if (j.fast)
	{
		col0 = std::max<s32>(col0, j.clip_l - j.dst_x);
		col1 = std::min<s32>(col1, j.clip_r - j.dst_x);
	}
	const u32 pixel_mask = (j.bpp >= 4) ? ~0U : ((1U << (j.bpp * 8)) - 1);

	auto source = [this, &j] (int col, int row, u32 u, u32 v, color4 &c) -> bool {
		if (!j.gradient)
			return scale_texel(j, u, v, c);
		c = gradient_color(j, col, row);
		return true;
	};

	// The colour a pixel is compared by, if that's the other one of its pair.  Left of the
	// rectangle, the row before supplies it; to the right of it, its last pair.  A gradient
	// goes on to the right, and on the left it's the pixel to the right that counts.
	auto compared = [&j, &source, pixel_mask] (int col, int row, u32 color) -> u32 {
		int c = ((j.dst_x + col) ^ 1) - j.dst_x, r = row;
		if (j.gradient)
		{
			if (c < 0)
				c = col + 1;
		}
		else if (c < 0)
		{
			c = j.w - 1 - (((j.dst_x + j.w - 1) ^ j.dst_x ^ 1) & 1);
			r--;
		}
		else if (c >= j.w)
			c -= 2;
		color4 other;
		if ((c < 0) || (r < 0) || !source(c, r, j.u0 + u32(c) * j.x_inc, j.v0 + u32(r) * j.y_inc, other))
			return color;
		u32 unused[2] = { 0, 0 };
		return pack_pixel(j.rs, other, j.dst_x + c, j.dst_y + r, unused) & pixel_mask;
	};

	for (int row = first; row < last; row++)
	{
		const int y = j.dst_y + row;
		if (j.fast && ((y < j.clip_t) || (y > j.clip_b)))
			continue;
		const u32 v = j.v0 + u32(row) * j.y_inc;
		u32 u = j.u0 + u32(col0) * j.x_inc;
		u32 error[2] = { 0, 0 };
		if (j.rs.dither == DITHER_DIFFUSE)
			diffuse_start(j.rs, j.dst_x + col0, y, error);

		for (int col = col0; col <= col1; col++, u += j.x_inc)
		{
			const int x = j.dst_x + col;
			u32 color;
			if (j.raw)
			{
				const int sx = std::min((u >> 16) & 0xfff, j.last_u), sy = std::min((v >> 16) & 0x7ff, j.last_v);
				color = read_pixel(j.src_base, j.src_pitch * j.bpp, j.bpp, sx, sy) | j.raw_alpha;
			}
			else
			{
				color4 c;
				if (!source(col, row, u, v, c))
					continue;
				if (!j.plain)
				{
					if (j.rs.alpha_test && !depth_test(j.rs.alpha_func, u32(c[0]), j.rs.alpha_ref))
						continue;
					if (j.rs.blend && (j.fast || m_client.render_clip_test(x, y)))
						blend_pixel(j.rs, c, read_pixel(j.dst_offset, j.dpitch, j.bpp, x, y, j.dst_tile));
				}
				color = pack_pixel(j.rs, c, x, y, error) & pixel_mask;
			}

			if (!j.fast)
			{
				m_client.render_plot(x, y, color);
				continue;
			}
			if (j.compare || (j.wmask != ~0U))
			{
				const u32 dst = read_pixel(j.dst_offset, j.dpitch, j.bpp, x, y, j.dst_tile);
				const u32 keep = j.compare ? m_client.render_compare(j.compare_pair ? compared(col, row, color) : color, dst) : ~0U;
				if (!keep)
					continue;
				color = (color & j.wmask & keep) | (dst & ~(j.wmask & keep));
			}
			write_pixel(j.dst_offset, j.dpitch, j.bpp, x, y, color, j.dst_tile);
		}
	}
}


/***************************************************************************
    3D pipeline
***************************************************************************/

void renderer::setup_texunit(texunit &unit, int which)
{
	const u32 size = m_regs[TEX_SIZE_PITCH_C / 4] >> (which ? 16 : 0);
	const u32 cntl = m_regs[(which ? SEC_TEX_CNTL_C : PRIM_TEX_CNTL_C) / 4];
	const u32 first = (which ? SEC_TEX_0_OFFSET_C : PRIM_TEX_0_OFFSET_C) / 4;

	// the secondary unit does nothing without the primary one
	unit.enabled = (m_regs[TEX_CNTL_C / 4] & TEX_TEXMAP_ENABLE) && (!which || (m_regs[TEX_CNTL_C / 4] & TEX_SEC_TEXMAP_ENABLE));
	unit.cntl = cntl;
	unit.combine = m_regs[(which ? SEC_TEX_COMBINE_CNTL_C : PRIM_TEXTURE_COMBINE_CNTL_C) / 4];
	unit.sec_st = which && BIT(cntl, 0);
	unit.min_filter = BIT(cntl, 1, 3);
	// MAG_BLEND (bits 6:4): odd values are linear, in both units (pcipoke, rage128_3d_interp.py).
	// Unreal under Mac OS 9 writes 5.
	unit.linear_mag = BIT(cntl, 4);
	unit.mip_disable = BIT(cntl, 7);
	unit.s_mode = BIT(cntl, 8, 2);
	unit.t_mode = BIT(cntl, 11, 2);
	unit.fmt = BIT(cntl, 16, 4);
	unit.pal_fmt = BIT(cntl, 24, 2);
	unit.width_l2 = BIT(size, 0, 4);
	unit.height_l2 = BIT(size, 8, 4);
	unit.top = std::clamp<int>(int(BIT(size, 4, 4)) - int(BIT(size, 12, 4)), 0, texunit::LEVELS - 1);
	for (int i = 0; i < texunit::LEVELS; i++)
		unit.offset[i] = m_regs[first + i];
	unit.border = m_regs[(which ? SEC_TEXTURE_BORDER_COLOR_C : PRIM_TEXTURE_BORDER_COLOR_C) / 4];

	// LOD is only worth computing when it changes the result
	const bool mipmapped = !unit.mip_disable && (unit.min_filter >= 2);
	unit.need_lod = mipmapped || (BIT(unit.min_filter, 0) != unit.linear_mag);

	if (unit.enabled && !TEXEL_BITS[unit.fmt])
		LOGUNIMPL("texture unit %d: datatype %d not supported\n", which, unit.fmt);
	if (unit.enabled && (unit.offset[unit.top] >> 30) && !m_tile_warned)
	{
		m_tile_warned = true;
		LOGTILE("tiled texture: unit %d offset %08x\n", which, unit.offset[unit.top]);
	}
}

void renderer::setup_raster_state()
{
	// cleared first so that queued states can be compared byte for byte
	raster_state &rs = m_rs;
	std::memset(&rs, 0, sizeof(rs));
	const u32 texcntl = m_regs[TEX_CNTL_C / 4];
	const u32 misc = m_regs[MISC_3D_STATE_CNTL_REG / 4];
	const u32 gmc = m_regs[DP_GUI_MASTER_CNTL_C / 4];

	rs.tex_cntl = texcntl;
	rs.misc = misc;

	setup_texunit(rs.tex[0], 0);
	setup_texunit(rs.tex[1], 1);
	rs.textured = rs.tex[0].enabled || rs.tex[1].enabled;
	rs.tex_amask = (m_regs[SCALE_3D_CNTL / 4] & SCALE_TEX_MAP_ALPHA_IN_TEXTURE) ? 0 : 0xff00'0000;

	// Shading for CCE primitives comes from PM4_VC_FPU_SETUP COLOR_FCN (bits 6:5:
	// solid, flat, Gouraud, Gouraud).  Solid shading uses SOLID_COLOR, and flat
	// shading the first vertex, or the third with FLAT_SHADE_VERTEX (bit 14) set.
	// SETUP_CNTL's own COLOR_FCN (bits 5:3) does nothing here: the vertex walker
	// overwrites it (pcipoke, rage128_3d_tri.py r128_tri_first, r128_tri_flat).
	const u32 setup = m_regs[SETUP_CNTL / 4];
	const u32 fpu = m_regs[PM4_VC_FPU_SETUP / 4];
	const int fpu_color = BIT(fpu, 5, 2);
	rs.shade = (fpu_color == 0) ? SHADE_SOLID : (fpu_color == 1) ? SHADE_FLAT : SHADE_GOURAUD;
	rs.flat_vertex = BIT(fpu, 14) ? 2 : 0;
	rs.solid_color = m_regs[SOLID_COLOR / 4];
	rs.fpu_setup = fpu;

	// Mac OS 9 has positions cut to a quarter of a pixel, Mac OS X's OpenGL to a sixteenth
	rs.subpixels = (setup & SETUP_SUBPIX_4BIT) ? 16.0f : 4.0f;
	rs.round_positions = BIT(fpu, 15);

	// WINDOW_XY_OFFSET is X in bits 31:16 and Y in 15:0, signed, in the same steps.  A card
	// goes by the SETUP_CNTL it had when this was written (pcipoke, rage128_3d_geom.py).
	const u32 window = m_regs[WINDOW_XY_OFFSET / 4];
	rs.window_x = float(hi16s(window)) / rs.subpixels;
	rs.window_y = float(lo16s(window)) / rs.subpixels;

	// Perspective correction divides the interpolated S and T by the interpolated
	// RHW unless PRIM_TEX_CNTL_C PERSPECTIVE_DIS (bit 14) is set.  The setup engine
	// first multiplies the vertex S and T by RHW, unless SETUP_CNTL TEXTURE_ST_DIRECT
	// (bit 9) says the driver already has; Mac OS 9 sets it.  After 86Box.
	rs.perspective = !BIT(rs.tex[0].cntl, 14);
	rs.premultiply = !BIT(setup, 9);

	rs.lod_bias = s32(s8(texcntl >> 24)) << 16;     // 1/128 of a level

	// destination
	const u32 dpo = m_regs[DST_PITCH_OFFSET_C / 4];
	rs.dst_type = BIT(gmc, 8, 4);
	rs.dst_bpp = DTYPE_BYTES[rs.dst_type];
	rs.dst_base = (dpo & 0x1f'ffff) << 5;
	rs.dst_pitch = ((dpo >> 21) & 0x3ff) * 8 * ((rs.dst_bpp == 3) ? 1 : rs.dst_bpp);
	rs.dst_tiled = BIT(dpo, 31);
	rs.dst_swap = rs.dst_tiled ? tile_swap(rs.dst_base, rs.dst_pitch) : 0;
	if ((rs.dst_tiled != m_dst3d_tile_logged) || (m_regs[Z_PITCH_C / 4] != m_zpitch_logged))
	{
		m_dst3d_tile_logged = rs.dst_tiled;
		m_zpitch_logged = m_regs[Z_PITCH_C / 4];
		LOGTILE("3D destination %s: DST_PITCH_OFFSET_C %08x, Z_OFFSET_C %08x, Z_PITCH_C %08x (%u pixels%s)\n",
				rs.dst_tiled ? "tiled" : "linear", dpo, m_regs[Z_OFFSET_C / 4], m_regs[Z_PITCH_C / 4],
				(m_regs[Z_PITCH_C / 4] & 0x3ff) * 8, BIT(m_regs[Z_PITCH_C / 4], 16) ? ", tiled" : "");
	}
	rs.write_mask = m_regs[PLANE_3D_MASK_C / 4];

	const u32 tl = m_regs[SC_TOP_LEFT_C / 4], br = m_regs[SC_BOTTOM_RIGHT_C / 4];
	rs.sc_left = std::max<s32>(lo16s(tl), 0);
	rs.sc_top = std::max<s32>(hi16s(tl), 0);
	rs.sc_right = std::min<s32>(lo16s(br), 4095);
	rs.sc_bottom = std::min<s32>(hi16s(br), 4095);

	// auxiliary scissors (used by the DRM for cliprects)
	rs.aux_cntl = m_regs[AUX_SC_CNTL / 4] & 0x3f;
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 4; j++)
			rs.aux[i][j] = sc14(m_regs[(AUX1_SC_LEFT + i * 0x10) / 4 + j]);

	// The raster operation works on finished 3D pixels too, with the 2D engine's brush.  A
	// polygon stipple is a 32x32 "leave alone" brush and a ROP that uses the pattern; with
	// a plain copy, as Mesa's r128 driver and every game seen so far set it, the brush does
	// nothing.  Its origin and bits are the 2D engine's; lines take it along their length,
	// as 2D ones do, and points take its first pixel (pcipoke, rage128_3d_geom.py).
	rs.rop = BIT(gmc, 16, 8);
	rs.rop_pattern = ((rs.rop >> 4) ^ rs.rop) & 0x0f;
	rs.rop_dst = ((rs.rop >> 1) ^ rs.rop) & 0x55;

	// depth and stencil; stencil is the top byte of 24-bit Z
	const u32 zcntl = m_regs[Z_STEN_CNTL_C / 4];
	rs.z_test = texcntl & TEX_Z_ENABLE;
	rs.z_write = rs.z_test && (texcntl & TEX_Z_WRITE_ENABLE);
	rs.z_func = BIT(zcntl, 4, 3);
	// Z_STEN_CNTL_C Z_PIX_WIDTH (bits 2:1): 16-bit Z, 24-bit Z with 8-bit stencil
	// above it, or 32-bit Z, for which only the vertices are cut to 24 bits.  3 is never
	// written.  With the stencil on, 2 and 3 are the same as 1 (pcipoke,
	// rage128_3d_depth.py).  Z_PITCH_C
	// is in units of 8 pixels, and bit 16 tiles the Z buffer.  86Box ignores
	// bit 0 of the pitch, but Mac OS X sets odd pitches (47 for a Chess window
	// 374 pixels wide) and clears its Z buffer at that pitch.  Read at one unit
	// less, the two pixels past the end of every cleared row land inside the
	// window, 8 pixels further along on each row, keep a Z of 0 and reject
	// everything drawn there; the real card shows no such holes.
	const u32 zpitch = m_regs[Z_PITCH_C / 4];
	rs.z_width = BIT(zcntl, 1, 2);
	rs.stencil = (texcntl & TEX_STENCIL_ENABLE) && rs.z_width;
	if (rs.stencil)
		rs.z_width = 1;
	else if (rs.z_width == 3)
		rs.z_write = false;
	rs.z_bytes = (rs.z_width == 0) ? 2 : 4;
	rs.z_max = (rs.z_width == 0) ? 0xffff : (rs.z_width == 2) ? 0xffff'ffff : 0xff'ffff;
	rs.z_base = m_regs[Z_OFFSET_C / 4] & TEX_OFFSET_MASK;
	rs.z_pitch = (zpitch & 0x3ff) * 8 * rs.z_bytes;
	rs.z_tiled = BIT(zpitch, 16);
	rs.z_swap = rs.z_tiled ? tile_swap(rs.z_base, rs.z_pitch) : 0;

	// STEN_REF_MASK_C: reference, compare mask in bits 23:16, write mask in bits
	// 31:24; operations for stencil fail, Z pass and Z fail at bits 16, 20 and 24
	// of Z_STEN_CNTL_C, as on Radeon
	const u32 srm = m_regs[STEN_REF_MASK_C / 4];
	rs.sten_ref = srm & 0xff;
	rs.sten_mask = (srm >> 16) & 0xff;
	rs.sten_wmask = srm >> 24;
	rs.sten_func = BIT(zcntl, 12, 3);
	rs.sten_fail_op = BIT(zcntl, 16, 3);
	rs.sten_zpass_op = BIT(zcntl, 20, 3);
	rs.sten_zfail_op = BIT(zcntl, 24, 3);

	// A plane mask of 0 for the byte that holds a pixel's top bits also stops writes to
	// the Z and stencil buffer, whatever its other bits say; the tests still work
	// (pcipoke, rage128_3d_stencil.py r128_stencil_mask).  So Mac OS X's Chess never
	// marks its board in the stencil buffer, and shows no reflections of the pieces.
	if (((rs.dst_bpp == 4) && !(rs.write_mask >> 24)) || ((rs.dst_bpp == 2) && !BIT(rs.write_mask, 8, 8)))
	{
		rs.z_write = false;
		rs.sten_wmask = 0;
	}

	rs.const_color = m_regs[CONSTANT_COLOR_C / 4];
	rs.light_fn = rs.textured ? BIT(texcntl, 14, 4) : 0;
	rs.light_alpha_fn = rs.textured ? BIT(texcntl, 18, 3) : 0;
	rs.specular = texcntl & TEX_SPEC_LIGHT_ENABLE;
	rs.fog = texcntl & TEX_FOG_ENABLE;
	rs.fog_table = rs.fog && BIT(misc, 14);
	rs.fog_color = m_regs[FOG_COLOR_C / 4] & 0x00ff'ffff;
	if (rs.fog_table)
	{
		std::copy_n(m_fog_table, 256, rs.fog_entries);
		rs.fog_entries[256] = m_fog_table[254];     // what the last entry is blended with
	}

	rs.alpha_test = texcntl & TEX_ALPHA_TEST_ENABLE;
	rs.alpha_func = BIT(misc, 24, 3);
	rs.alpha_ref = misc & 0xff;

	// blending ONE/ZERO is a plain write (Unreal draws most of its world that way)
	rs.blend_src = BIT(misc, 16, 4);
	rs.blend_dst = BIT(misc, 20, 4);
	if (rs.blend_dst == 11)
		rs.blend_dst = 5;
	else if (rs.blend_dst == 12)
		rs.blend_dst = 4;
	// BOTHSRCALPHA and BOTHINVSRCALPHA set the destination factor as well
	if (rs.blend_src == 11)
	{
		rs.blend_src = 4;
		rs.blend_dst = 5;
	}
	else if (rs.blend_src == 12)
	{
		rs.blend_src = 5;
		rs.blend_dst = 4;
	}
	rs.blend_how = BIT(misc, 12, 2);
	rs.blend = (texcntl & TEX_ALPHA_ENABLE) && !((rs.blend_src == 1) && (rs.blend_dst == 0));

	// ARGB4444 and 32-bit pixels are never dithered, and what's dithered isn't rounded
	const u32 scale = m_regs[SCALE_3D_CNTL / 4];
	const bool shortened = (rs.dst_type == 3) || (rs.dst_type == 4) || (rs.dst_type == 7);
	if (shortened && (texcntl & TEX_DITHER_ENABLE))
		rs.dither = !(scale & SCALE_DITHER_TABLE) ? DITHER_DIFFUSE
				: ((scale & SCALE_DITHER_RESET) && (texcntl & TEX_ALPHA_ENABLE)) ? DITHER_NONE : DITHER_TABLE;
	rs.dither_reset = (rs.dither == DITHER_DIFFUSE) && (scale & SCALE_DITHER_RESET);
	rs.round_color = shortened && !rs.dither && (scale & SCALE_ROUND_EN);

	// Palettised textures take a copy of the palette.  Levels in system memory can
	// only be read from the emulation thread.
	rs.sync = rs.rop_pattern;
	for (const texunit &tu : rs.tex)
	{
		if (!tu.enabled)
			continue;
		if ((tu.fmt == 1) || (tu.fmt == 2) || (tu.fmt == 10))
			std::copy_n(m_tex_palette, std::size(rs.palette), rs.palette);
		// Only the levels the filters can select are read.  The others hold
		// whatever the driver left there: Unreal under Mac OS 9 leaves garbage
		// such as 4eba0098 in PRIM_TEX_0_OFFSET_C, which looks like system memory.
		const bool mipmapped = !tu.mip_disable && (tu.min_filter >= 2);
		for (int slot = mipmapped ? 0 : tu.top; slot <= tu.top; slot++)
		{
			const int shift = tu.top - slot;
			const u32 texels = u32(1) << (std::max(tu.width_l2 - shift, 0) + std::max(tu.height_l2 - shift, 0));
			if (((tu.offset[slot] & TEX_OFFSET_MASK) + ((texels * TEXEL_BITS[tu.fmt]) >> 3)) > AGP_WINDOW_BASE)
				rs.sync = true;
		}
	}

	// The colour key needs both TEX_CHROMA_KEY_ENABLE and a function, CLR_CMP_FCN_3D in
	// MISC_3D_STATE_CNTL_REG.  It compares the texel as it's stored, with alpha or as a palette index,
	// to CLR_CMP_CLR_3D under CLR_CMP_MSK_3D; TEXTURE_CLR_CMP_CLR_C and _MSK_C do nothing (pcipoke,
	// rage128_3d_pipe.py r128_pipe_keys).  Windows' Direct3D drivers use it, no Mac program seen does.
	rs.key.fn = ((texcntl & TEX_CHROMA_KEY_ENABLE) && rs.tex[0].enabled) ? BIT(misc, 30, 2) : 0;
	rs.key.msk = m_regs[CLR_CMP_MSK_3D / 4];
	rs.key.clr = m_regs[CLR_CMP_CLR_3D / 4] & rs.key.msk;

	// Alpha masking: Mac OS 9 cuts out Nanosaur's leaves and Unreal's masked
	// textures (1555, with blending and the alpha test off for Nanosaur) by
	// setting TEX_CNTL_C bit 13.  Like the colour key it tests the nearest
	// texel of the first unit.  For both, the filter then takes the nearest texel in
	// place of those that aren't drawn, so edges are hard and nothing of the masked
	// colour shows (pcipoke, rage128_scenes.py with a scene from Unreal, r128_pipe_keys).
	rs.key.mask = (texcntl & TEX_AMASK_ENABLE) && rs.tex[0].enabled;
}

// One texel of a surface in VRAM or GART memory, converted to ARGB8888.
// pal_fmt selects the 16-bit palette entry format for the indexed formats.  stored gets the
// texel before that; 4:2:2 ones come as AYUV.
u32 renderer::read_texel(u32 base, u32 pitch, int x, int y, int fmt, int pal_fmt, bool tiled, const u32 *palette, u32 *stored)
{
	const int bits = TEXEL_BITS[fmt & 0xf];
	if (!bits)
		return 0xffff'ffff;

	const u32 addr = (base & TEX_OFFSET_MASK) + surface_offset(base & TEX_OFFSET_MASK, (u32(x) * bits) >> 3, u32(y), (pitch * bits) >> 3, tiled);
	u32 raw;
	if (texel_paired(fmt))
	{
		// two texels with their own Y and one U and V, as an AYUV texel
		const u32 pair = (addr < AGP_WINDOW_BASE) ? get_u32le(&m_vram[addr & m_vram_mask & ~3]) : m_client.render_read32(addr & ~3U);
		const u32 half = pair >> ((addr & 2) * 8);
		if (fmt == 11)      // Y0 U Y1 V in memory
			raw = ((pair >> 8) & 0xff'0000) | ((half & 0xff) << 8) | ((pair >> 8) & 0xff);
		else                // U Y0 V Y1
			raw = (pair & 0xff'0000) | (half & 0xff00) | (pair & 0xff);
	}
	else if (addr < AGP_WINDOW_BASE)
	{
		switch (bits)
		{
		case 8: raw = m_vram[addr & m_vram_mask]; break;
		case 16: raw = get_u16le(&m_vram[addr & m_vram_mask & ~1]); break;
		default: raw = get_u32le(&m_vram[addr & m_vram_mask & ~3]); break;
		}
	}
	else
	{
		// texture in AGP / PCI GART memory
		switch (bits)
		{
		case 8: raw = system_read8(addr); break;
		case 16: raw = (m_client.render_read32(addr & ~3U) >> ((addr & 2) * 8)) & 0xffff; break;
		default: raw = m_client.render_read32(addr & ~3U); break;
		}
	}

	if (stored)
		*stored = raw;
	return decode_texel(fmt, pal_fmt, raw, palette ? palette : m_tex_palette);
}

// a texel's raw bits converted to ARGB8888; 4:2:2 ones come as AYUV
u32 renderer::decode_texel(int fmt, int pal_fmt, u32 raw, const u32 *palette) const
{
	auto from_palette = [palette, pal_fmt] (u32 index) -> u32 {
		const u32 e = palette[index & 0xff] & 0xffff;
		const u32 as1555 = (BIT(e, 15) ? 0xff00'0000 : 0) | (u32(pal5bit(e >> 10)) << 16) | (u32(pal5bit(e >> 5)) << 8) | pal5bit(e);
		const u32 as4444 = (u32(pal4bit(e >> 12)) << 24) | (u32(pal4bit(e >> 8)) << 16) | (u32(pal4bit(e >> 4)) << 8) | pal4bit(e);
		switch (pal_fmt)
		{
		case 1: return as1555;
		case 2: return as4444;
		case 3: return 0xff00'0000 | as1555 | as4444;   // both at once
		default: return 0xff00'0000 | (u32(pal5bit(e >> 11)) << 16) | (u32(pal6bit(e >> 5)) << 8) | pal5bit(e);
		}
	};

	switch (fmt & 0xf)
	{
	case 1:
		return from_palette(raw & 0xf);
	case 2:
		return from_palette(raw);
	case 3:
		return (BIT(raw, 15) ? 0xff00'0000 : 0) | (u32(pal5bit(raw >> 10)) << 16) | (u32(pal5bit(raw >> 5)) << 8) | pal5bit(raw);
	case 4:
		return 0xff00'0000 | (u32(pal5bit(raw >> 11)) << 16) | (u32(pal6bit(raw >> 5)) << 8) | pal5bit(raw);
	case 5:         // not RGB888, but a byte in blue
	case 6:
		return raw;
	case 7:
		return 0xff00'0000 | (u32(pal3bit(raw >> 5)) << 16) | (u32(pal3bit(raw >> 2)) << 8) | pal2bit(raw);
	case 8:
		return 0xff00'0000 | yuv_to_rgb(raw, 128, 128);
	case 9:
		return raw * 0x0101'0101;       // alpha too
	case 10:
		return ((raw & 0xff00) << 16) | (from_palette(raw) & 0x00ff'ffff);
	case 11: case 12:
		return 0xff00'0000 | yuv_to_rgb((raw >> 8) & 0xff, raw & 0xff, (raw >> 16) & 0xff);
	case 13:
		// alpha in the high byte, intensity in the low byte
		return ((raw & 0xff00) << 16) | ((raw & 0xff) * 0x01'0101);
	case 14:
		return (raw & 0xff00'0000) | yuv_to_rgb((raw >> 8) & 0xff, raw & 0xff, (raw >> 16) & 0xff);
	case 15:
		return (u32(pal4bit(raw >> 12)) << 24) | (u32(pal4bit(raw >> 8)) << 16) | (u32(pal4bit(raw >> 4)) << 8) | pal4bit(raw);
	default:
		return 0xffff'ffff;
	}
}

// The colour key's verdict on one texel.  Whether it can reject the border colour isn't known.
bool renderer::key_rejects(const texel_key &key, const texunit &unit, u32 base, int w, int x, int y, bool tiled)
{
	if (key.fn == 1)
		return true;
	if ((x | y) < 0)
		return false;
	u32 stored = 0;
	read_texel(base, w, x, y, unit.fmt, unit.pal_fmt, tiled, nullptr, &stored);
	return ((stored & key.msk) == key.clr) == (key.fn == 3);
}

// Sample one level with normalised coordinates.  With a key, texels it leaves out
// are replaced by the one under the sample point, and drawn says if that one is drawn.
u32 renderer::sample_level(const texunit &unit, const u32 *palette, int slot, float s, float t, bool linear, const texel_key *key, bool &drawn)
{
	const int shift = unit.top - slot;
	const int w_l2 = std::max(unit.width_l2 - shift, 0);
	const int h_l2 = std::max(unit.height_l2 - shift, 0);
	const int w = 1 << w_l2, h = 1 << h_l2;
	const float u = tex_fold(tex_coord(s * float(w)), float(w), unit.s_mode);
	const float v = tex_fold(tex_coord(t * float(h)), float(h), unit.t_mode);

	// Each level's pitch is its width; a coordinate wrapped to -1 is the border
	// colour.  16-bit levels wholly in VRAM, the usual case, are read directly.
	const u32 base = unit.offset[slot];
	const bool tiled = base >> 30;
	const u32 vbase = base & TEX_OFFSET_MASK;
	const u32 pitch16 = u32(w) * 2;
	const bool direct = (TEXEL_BITS[unit.fmt] == 16) && !texel_paired(unit.fmt) && ((vbase + pitch16 * u32(h)) <= AGP_WINDOW_BASE);
	const bool direct_tiled = tiled && tile_pitch_ok(pitch16);
	const u32 swap = tile_swap(vbase, pitch16);
	const bool yuv = linear && texel_yuv(unit.fmt);
	auto texel = [this, &unit, palette, base, vbase, w, pitch16, tiled, direct, direct_tiled, swap, yuv] (int x, int y) -> u32 {
		if ((x | y) < 0)
			return unit.border;
		if (direct)
		{
			const u32 off = direct_tiled ? tile_offset(u32(x) * 2, u32(y), pitch16, swap) : (u32(y) * pitch16 + u32(x) * 2);
			const u32 raw = get_u16le(&m_vram[(vbase + off) & m_vram_mask & ~1U]);
			// the common 16-bit formats inline, the rest through decode_texel()
			switch (unit.fmt)
			{
			case 3:
				return (BIT(raw, 15) ? 0xff00'0000 : 0) | (u32(pal5bit(raw >> 10)) << 16) | (u32(pal5bit(raw >> 5)) << 8) | pal5bit(raw);
			case 4:
				return 0xff00'0000 | (u32(pal5bit(raw >> 11)) << 16) | (u32(pal6bit(raw >> 5)) << 8) | pal5bit(raw);
			case 15:
				return (u32(pal4bit(raw >> 12)) << 24) | (u32(pal4bit(raw >> 8)) << 16) | (u32(pal4bit(raw >> 4)) << 8) | pal4bit(raw);
			default:
				return decode_texel(unit.fmt, unit.pal_fmt, raw, palette);
			}
		}
		u32 stored;
		const u32 color = read_texel(base, w, x, y, unit.fmt, unit.pal_fmt, tiled, palette, &stored);
		return yuv ? yuv_parts(unit.fmt, stored) : color;
	};

	auto left_out = [this, &unit, key, base, w, tiled] (int x, int y, u32 c) {
		return (key->mask && !(c >> 24)) || (key->fn && key_rejects(*key, unit, base, w, x, y, tiled));
	};

	u32 point = 0;
	if (!linear || key)
	{
		const int x = tex_wrap(int(std::floor(u)), w, unit.s_mode), y = tex_wrap(int(std::floor(v)), h, unit.t_mode);
		point = texel(x, y);
		if (key)
			drawn = !left_out(x, y, point);
		if (!linear)
			return point;
	}
	// in sixteenths of a texel
	const int fu = int(std::floor((u - 0.5f) * 16.0f)), fv = int(std::floor((v - 0.5f) * 16.0f));
	const int x0 = fu >> 4, y0 = fv >> 4;
	const int xa = tex_wrap(x0, w, unit.s_mode), xb = tex_wrap(x0 + 1, w, unit.s_mode);
	const int ya = tex_wrap(y0, h, unit.t_mode), yb = tex_wrap(y0 + 1, h, unit.t_mode);
	u32 a = texel(xa, ya), b = texel(xb, ya), c = texel(xa, yb), d = texel(xb, yb);
	if (key)
	{
		if (left_out(xa, ya, a))
			a = point;
		if (left_out(xb, ya, b))
			b = point;
		if (left_out(xa, yb, c))
			c = point;
		if (left_out(xb, yb, d))
			d = point;
	}
	const u32 blended = filter_texels(a, b, c, d, fu & 15, fv & 15);
	// Y, U and V are blended as they are, with 4:2:2 each texel having its own pair's chroma, then
	// converted.  So a border colour's U and V count too, even for Y8.
	return yuv ? yuv_parts_to_argb(blended) : blended;
}

// The level of detail in sixteenths of a level, as a card works it out (pcipoke,
// rage128_3d_tex.py r128_tex_lod, r128_tex_slope and r128_tex_far).  S and T are planes
// divided by Q, so the texels a pixel, say across for S, are (dS Q - S dQ) / Q^2.  n is the
// largest of those four, before the division.  Then it's log2 n - 2 log2 Q less the bias, with
// the mantissa less one for log2 of a mantissa, which is what a float's bits already are.
// The result is rounded up, but for a hair above a sixteenth.  Below 0 the texture is magnified.
int renderer::texture_lod(const raster_state &rs, float n, float q)
{
	constexpr s32 ONE = 0x3f80'0000;        // 1.0f; a level is 1 << 23
	if (!(n > 0.0f) || !(q > 0.0f) || !std::isfinite(n) || !std::isfinite(q))
		return -1;
	const s64 lod = s64(s32(f2u(n)) - ONE) - 2 * s64(s32(f2u(q)) - ONE) - rs.lod_bias;
	return int((lod + (1 << 19) - (1 << 13)) >> 19);
}

// MIN_BLEND: 0 nearest, 1 linear, 2 nearest on one level, 3 linear on one level, 4
// nearest blended between two levels, 5 trilinear.  2 and 3 take the next smaller level
// as soon as the level of detail has a fraction; drivers set a bias of half a level.
// key: texels it leaves out don't take part.  Between two levels it's the smaller one whose
// nearest texel decides whether there's a pixel, and its colour alone if the other's is left out.
u32 renderer::sample_texture(const texunit &unit, const u32 *palette, float s, float t, int lod, const texel_key *key, bool &drawn)
{
	const int minf = unit.min_filter;
	if (unit.mip_disable || (minf < 2) || (lod < 0))
	{
		const bool linear = (lod >= 0) ? BIT(minf, 0) : unit.linear_mag;
		return sample_level(unit, palette, unit.top, s, t, linear, key, drawn);
	}

	lod = std::min(lod, unit.top * 16);
	const bool linear = BIT(minf, 0);
	if (minf >= 4)
	{
		const int l0 = lod >> 4;
		const u32 c0 = sample_level(unit, palette, unit.top - l0, s, t, linear, key, drawn);
		if (!(lod & 15))
			return c0;
		const bool larger = !key || drawn;
		const u32 c1 = sample_level(unit, palette, unit.top - l0 - 1, s, t, linear, key, drawn);
		if (!larger)
			return c1;
		return blend_levels(c0, c1, lod & 15);
	}
	return sample_level(unit, palette, unit.top - ((lod + 15) >> 4), s, t, linear, key, drawn);
}

// A texture combiner, as a card does it (pcipoke, rage128_3d_pipe.py).  t is the texel, input the
// vertex colour, c the result so far (the same for the primary unit) and k the constant colour.
// Reserved input codes give 0, and so do reserved factors in the primary unit; in the secondary
// one those are the texel.  Function 0 is "disable": the primary unit then outputs its texel and
// the secondary one what it got.  COMB_FCN_MSB (bit 8) doesn't exist on the GL.
// Not a card's result: the secondary unit's alpha blends of the primary's alpha, where it gives
// half the texel's.
color4 renderer::combine(u32 cntl, bool first, const color4 &t, const color4 &input, const color4 &c, const color4 &k)
{
	auto twice = [] (int a, int b, int shift) { return std::min((a * (b + 1)) >> (8 - shift), 255); };
	auto rounded = [] (int a, int b, int weight) { return b + (((a - b) * (weight ? (weight + 1) : 0) + 128) >> 8); };
	// without its lowest bit, and 256 at the top
	auto coarse = [] (int weight) { return (weight >= 254) ? 256 : (weight & ~1); };

	color4 f = first ? same(0) : t;
	switch (BIT(cntl, 4, 4))
	{
	case 4: f = t; break;
	case 5: f = color4{ 0, 255 - t[1], 255 - t[2], 255 - t[3] }; break;
	case 6: f = same(t[0]); break;
	case 7: f = same(255 - t[0]); break;
	}
	color4 x = same(0);
	switch (BIT(cntl, 10, 4))
	{
	case 2: x = k; break;
	case 3: x = same(k[0]); break;
	case 4: x = input; break;
	case 5: x = same(input[0]); break;
	case 8: if (!first) x = c; break;
	case 9: if (!first) x = same(c[0]); break;
	}

	color4 out;
	const int fn = cntl & 0xf;
	for (int i = 1; i < 4; i++)
	{
		switch (fn)
		{
		case 0: out[i] = first ? t[i] : c[i]; break;
		case 1: out[i] = f[i]; break;
		case 2: out[i] = x[i]; break;
		case 3: case 4: case 5: out[i] = twice(f[i], x[i], fn - 3); break;
		case 6: out[i] = std::min(f[i] + x[i], 255); break;
		case 7: out[i] = clamp255(f[i] + x[i] - 128); break;
		case 8: out[i] = rounded(f[i], x[i], input[0]); break;
		case 9: out[i] = rounded(f[i], x[i], t[0]); break;
		case 10: out[i] = rounded(f[i], x[i], k[0]); break;
		case 11: out[i] = std::min(f[i] + ((x[i] * coarse(255 - t[0]) + 128) >> 8), 255); break;
		case 12: out[i] = rounded(f[i], x[i], first ? t[0] : c[0]); break;
		case 13: out[i] = std::min(f[i] + ((x[i] * coarse(t[0]) + 128) >> 8), 255); break;
		case 14: out[i] = clamp255((f[i] + x[i] - 128) * 2); break;
		default: out[i] = rounded(f[i], x[i], k[i]); break;
		}
	}

	const int afac = BIT(cntl, 18, 4), iafac = BIT(cntl, 25, 3), afn = BIT(cntl, 14, 4);
	const int fa = (afac == 7) ? (255 - t[0]) : ((afac == 6) || !first) ? t[0] : 0;
	const int xa = (iafac == 1) ? k[0] : (iafac == 2) ? input[0] : ((iafac == 4) && !first) ? c[0] : 0;
	switch (afn)
	{
	case 0: out[0] = first ? t[0] : c[0]; break;
	case 1: out[0] = fa; break;
	case 2: out[0] = xa; break;
	case 3: case 4: case 5: out[0] = twice(fa, xa, afn - 3); break;
	case 6: out[0] = std::min(fa + xa, 255); break;
	case 7: out[0] = clamp255(fa + xa - 128); break;
	case 14: out[0] = clamp255((fa + xa - 128) * 2); break;
	default: out[0] = mix(fa, xa, xa); break;       // all the blends, by the input itself
	}
	return out;
}

// The factor for table fog, 255 for none.  Z in 256ths is the entry, blended with the next one in
// sixteenths (pcipoke, rage128_3d_pipe.py r128_pipe_table).
int renderer::table_fog(const raster_state &rs, u32 z)
{
	const int entry = z >> 24, fraction = BIT(z, 20, 4);
	return (rs.fog_entries[entry] * (16 - fraction) + rs.fog_entries[entry + 1] * fraction + 8) >> 4;
}

// Dithering, as a card does it (pcipoke, rage128_3d_pipe.py r128_pipe_dither).  A channel is first
// scaled to sixteenths of the destination's steps, see pack_pixel().  With the table, 0 to 15 is
// added by position: a 4x4 pattern, moved two pixels along in every other four rows.  With
// diffusion, even and odd pixels each add what the one before them dropped.
u32 renderer::dither_row(int y)
{
	u32 row = 0;
	for (int x = 0; x < 4; x++)
	{
		const int u = (x + ((y >> 1) & 2)) & 3;
		const int rank = (((u ^ y) & 1) << 3) | ((y & 1) << 2) | ((u ^ y) & 2) | ((y >> 1) & 1);
		row |= u32(15 - rank) << (x * 4);
	}
	return row;
}

// Unless DITHER_INIT resets it, a card carries diffusion's error over from the last pixel of the
// row or triangle before, undrawn ones included.  That order is lost when threads share the rows
// out, so each run starts from an error that only depends on where it is.  Pixels that aren't drawn
// don't change it either.  The four channels have a byte each.
void renderer::diffuse_start(const raster_state &rs, int x, int y, u32 *error)
{
	if (rs.dither_reset)
	{
		error[0] = error[1] = 0;
		return;
	}
	u32 h = u32(x) * 0x9e37'79b1U + u32(y) * 0x85eb'ca77U;
	h = (h ^ (h >> 15)) * 0xc2b2'ae3dU;
	h ^= h >> 13;
	error[0] = h & 0x0f0f'0f0f;
	error[1] = (h >> 4) & 0x0f0f'0f0f;
}

// a finished colour in the destination's format
u32 renderer::pack_pixel(const raster_state &rs, const color4 &c, int x, int y, u32 *error)
{
	int bits[4];        // of each channel
	switch (rs.dst_type)
	{
	case 3: bits[0] = 1; bits[1] = bits[2] = bits[3] = 5; break;
	case 4: bits[0] = 0; bits[1] = bits[3] = 5; bits[2] = 6; break;
	case 7: bits[0] = 0; bits[1] = bits[2] = 3; bits[3] = 2; break;
	case 15: bits[0] = bits[1] = bits[2] = bits[3] = 4; break;
	case 2: case 9: return c[1];
	case 5: return (c[1] << 16) | (c[2] << 8) | c[3];
	default: return (u32(c[0]) << 24) | (c[1] << 16) | (c[2] << 8) | c[3];
	}

	u32 res = bits[0] ? (c[0] >> (8 - bits[0])) : 0;
	const int offset = (rs.dither == DITHER_TABLE) ? BIT(dither_row(y), (x & 3) * 4, 4) : 0;
	for (int i = 1; i < 4; i++)
	{
		const int n = bits[i];
		int v = c[i];
		if (rs.dither)
		{
			// Sixteenths of a step.  Green goes by its two top bits where the others go by one.
			const int top = (i == 2) ? 2 : 1, unit = 1 << (n - top);
			int s = (v * ((1 << n) - 1) + ((v >> (8 - top)) + 1) * unit - 1) >> 4;
			if (rs.dither == DITHER_TABLE)
			{
				s += offset;
			}
			else
			{
				const int at = 24 - i * 8;
				u32 &e = error[x & 1];
				s += BIT(e, at, 4);
				e = (e & ~(0xffU << at)) | (u32(s & 15) << at);
			}
			v = s >> 4;
		}
		else
		{
			if (rs.round_color)
				v = std::min(v + (0x80 >> n), 255);
			v >>= 8 - n;
		}
		res = (res << n) | u32(v);
	}
	return res;
}

// All four channels of a 3D blend function at once.  Codes 13 to 15 are reserved, as is 10 for
// the destination.
color4 renderer::blend_factors(int mode, const color4 &s, const color4 &d)
{
	switch (mode)
	{
	case 0: return same(0);
	case 2: return s;
	case 3: return color4{ 255 - s[0], 255 - s[1], 255 - s[2], 255 - s[3] };
	case 4: return same(s[0]);
	case 5: return same(255 - s[0]);
	case 6: return same(d[0]);
	case 7: return same(255 - d[0]);
	case 8: return d;
	case 9: return color4{ 255 - d[0], 255 - d[1], 255 - d[2], 255 - d[3] };
	case 10: { const int v = std::min(s[0], 255 - d[0]); return color4{ 255, v, v, v }; }
	default: return same(255);
	}
}

void renderer::unpack_color(int dtype, u32 p, float &r, float &g, float &b, float &a)
{
	switch (dtype)
	{
	case 2: case 9: r = g = b = float(p & 0xff); a = 255; break;
	case 3: a = BIT(p, 15) ? 255.0f : 0.0f; r = pal5bit(p >> 10); g = pal5bit(p >> 5); b = pal5bit(p); break;
	case 4: a = 255; r = pal5bit(p >> 11); g = pal6bit(p >> 5); b = pal5bit(p); break;
	case 5: a = 255; r = (p >> 16) & 0xff; g = (p >> 8) & 0xff; b = p & 0xff; break;
	case 7: a = 255; r = pal3bit(p >> 5); g = pal3bit(p >> 2); b = pal2bit(p); break;
	case 15: a = pal4bit(p >> 12); r = pal4bit(p >> 8); g = pal4bit(p >> 4); b = pal4bit(p); break;
	default: a = (p >> 24) & 0xff; r = (p >> 16) & 0xff; g = (p >> 8) & 0xff; b = p & 0xff; break;
	}
}

// a colour blended with the pixel it's drawn over
void renderer::blend_pixel(const raster_state &rs, color4 &c, u32 old)
{
	float dr, dg, db, da;
	unpack_color(rs.dst_type, old, dr, dg, db, da);
	const color4 d{ int(da), int(dr), int(dg), int(db) };
	const color4 sf = blend_factors(rs.blend_src, c, d), df = blend_factors(rs.blend_dst, c, d);
	for (int i = 0; i < 4; i++)
	{
		int v;
		if (rs.blend_how & 2)
			v = multiply(c[i], sf[i]) - multiply(d[i], df[i]);
		else if (blend_by_one(rs.blend_src, rs.blend_dst))
			v = mix(c[i], d[i], sf[i]);
		else
			v = multiply(c[i], sf[i]) + multiply(d[i], df[i]);
		c[i] = (rs.blend_how & 1) ? (v & 0xff) : clamp255(v);
	}
}

// One pixel through the 3D pipeline.  The arithmetic is a card's, bit for bit (pcipoke,
// rage128_3d_pipe.py).  lod[n] is texture unit n's level of detail.
void renderer::shade_pixel(const raster_state &rs, int x, int y, const vertex3d &p, u32 z, const int *lod, u32 *error, int step)
{
	// 3D scissor (also clamped to the 0-4095 coordinate range)
	if ((x < rs.sc_left) || (y < rs.sc_top) || (x > rs.sc_right) || (y > rs.sc_bottom))
		return;

	const bool probe = (VERBOSE & LOG_PROBE) && (x == PROBE_X) && (y == PROBE_Y);
	u32 probe_texel = 0;
	auto record = [&] (char why, u32 z, u32 zstored, u32 old, u32 res) {
		if (!probe)
			return;
		std::lock_guard<std::mutex> lock(m_probe_lock);
		m_probe.push_back(probe_event{ why, rs.misc, rs.tex_cntl, rs.tex[0].offset[rs.tex[0].top], p.s0, p.t0, probe_texel, old, res, z, zstored });
	};

	u32 pattern = 0;
	if (rs.rop_pattern && !m_client.render_pattern(x, y, step, pattern))
		return;

	if (rs.aux_cntl)
	{
		bool any_or = false, or_hit = false;
		for (int i = 0; i < 3; i++)
		{
			if (!BIT(rs.aux_cntl, i * 2))
				continue;
			const bool inside = (x >= rs.aux[i][0]) && (x <= rs.aux[i][1]) && (y >= rs.aux[i][2]) && (y <= rs.aux[i][3]);
			if (BIT(rs.aux_cntl, i * 2 + 1))
			{
				if (inside)
					return;
			}
			else
			{
				any_or = true;
				or_hit |= inside;
			}
		}
		if (any_or && !or_hit)
			return;
	}

	// depth and stencil buffer
	u32 zaddr = 0, zval = 0, zword = 0, zstored = 0;
	bool zpass = true;
	if (rs.z_test || rs.stencil)
	{
		zaddr = (rs.z_base + surface_offset(rs.z_base, u32(x) * rs.z_bytes, u32(y), rs.z_pitch, rs.z_tiled)) & m_vram_mask;
		zval = (rs.z_width == 0) ? (z >> 16) : (rs.z_width == 2) ? z : (z >> 8);
		zword = (rs.z_bytes == 2) ? get_u16le(&m_vram[zaddr & ~1]) : get_u32le(&m_vram[zaddr & ~3]);
		zstored = zword & rs.z_max;
		zpass = !rs.z_test || depth_test(rs.z_func, zval, zstored);

		// Without stencil a failed depth test changes nothing, so reject early.  With
		// stencil the fail operations apply only to pixels that survive alpha test.
		if (!rs.stencil && !zpass)
		{
			record('z', zval, zstored, 0, 0);
			return;
		}
	}

	// colour
	const color4 input{ channel(p.a), channel(p.r), channel(p.g), channel(p.b) };
	color4 c = input;

	if (rs.textured)
	{
		const color4 k = unpack_argb(rs.const_color);
		for (int unit = 0; unit < 2; unit++)
		{
			const texunit &tu = rs.tex[unit];
			if (!tu.enabled)
				continue;

			// the keys look at texels before the alpha override
			bool drawn = true;
			u32 texel = sample_texture(tu, rs.palette, tu.sec_st ? p.s1 : p.s0, tu.sec_st ? p.t1 : p.t0, lod[unit], (rs.key.on() && !unit) ? &rs.key : nullptr, drawn);
			if (!drawn)
			{
				record('k', zval, zstored, texel, 0);
				return;
			}
			texel |= rs.tex_amask;
			if (!unit)
				probe_texel = texel;
			c = combine(tu.combine, !unit, unpack_argb(texel), input, c, k);
		}

		// Texture lighting combines the result with the vertex colour once more, by the
		// combiners' functions: as a primary unit would with that result for its texel.
		// (functions 11 and 13 give the average of the two on a card)
		if (rs.light_fn | rs.light_alpha_fn)
			c = combine(LIGHT_COMBINE | rs.light_fn | (u32(rs.light_alpha_fn) << 14), true, c, input, c, k);
	}

	// Specular colour and fog.  Their sum isn't clamped in between.
	if (rs.specular)
	{
		c[1] += channel(p.sr);
		c[2] += channel(p.sg);
		c[3] += channel(p.sb);
	}

	// Vertex fog: the factor arrives in the specular alpha (SPEC_F), 255 meaning
	// no fog.  Mac OS 9 computes it on the CPU for every fog mode.  Table fog
	// takes it from a table indexed by Z.
	if (rs.fog)
	{
		const int f = rs.fog_table ? table_fog(rs, z) : channel(p.sf);
		const color4 fog = unpack_argb(rs.fog_color);
		for (int i = 1; i < 4; i++)
			c[i] = mix(c[i], fog[i], f);
	}
	if (rs.specular)
		for (int i = 1; i < 4; i++)
			c[i] = std::min(c[i], 255);

	if (rs.alpha_test && !depth_test(rs.alpha_func, u32(c[0]), rs.alpha_ref))
	{
		record('a', zval, zstored, 0, u32(c[0]));
		return;
	}

	if (rs.stencil)
	{
		const u8 value = zword >> 24;
		const bool spass = depth_test(rs.sten_func, rs.sten_ref & rs.sten_mask, value & rs.sten_mask);
		const int op = !spass ? rs.sten_fail_op : (zpass ? rs.sten_zpass_op : rs.sten_zfail_op);
		const u8 result = (stencil_op(op, value, rs.sten_ref) & rs.sten_wmask) | (value & ~rs.sten_wmask);
		const bool zwrite = spass && zpass && rs.z_write;
		put_u32le(&m_vram[zaddr & ~3], (u32(result) << 24) | (zwrite ? zval : zstored));
		if (!spass || !zpass)
			return;
	}

	if (!rs.dst_bpp)
		return;
	const u32 old = (rs.blend || rs.rop_dst || (rs.write_mask != ~0U)) ? read_pixel(rs.dst_base, rs.dst_pitch, rs.dst_bpp, x, y, rs.dst_tiled) : 0;

	if (rs.blend)
		blend_pixel(rs, c, old);

	u32 res = pack_pixel(rs, c, x, y, error);
	if (rs.rop != 0xcc)
		res = rop3(rs.rop, pattern, res, old);
	if (probe)
		record('w', zval, zstored, read_pixel(rs.dst_base, rs.dst_pitch, rs.dst_bpp, x, y, rs.dst_tiled), res);
	write_pixel(rs.dst_base, rs.dst_pitch, rs.dst_bpp, x, y, (res & rs.write_mask) | (old & ~rs.write_mask), rs.dst_tiled);

	if (!rs.stencil && rs.z_write)
	{
		if (rs.z_bytes == 2)
			put_u16le(&m_vram[zaddr & ~1], zval);
		else if (rs.z_width == 1)
			put_u32le(&m_vram[zaddr & ~3], (zword & 0xff00'0000) | zval);
		else
			put_u32le(&m_vram[zaddr & ~3], zval);
	}
}

// What the setup engine works out from a triangle's corners first.  The sides start at the top
// vertex and are divided by the area with a float's 24 bits, cut.
renderer::triangle_setup::triangle_setup(const vertex3d &v0, const vertex3d &v1, const vertex3d &v2, bool swapped)
	: v{ &v0, swapped ? &v2 : &v1, swapped ? &v1 : &v2 }
{
	// of two equally high, the first is the top one and the last the bottom one
	const vertex3d *bottom = v[0];
	for (const vertex3d *p : v)
		if (p->y >= bottom->y)
			bottom = p;
	std::rotate(&v[0], std::min_element(&v[0], &v[3], [] (const vertex3d *p, const vertex3d *q) { return p->y < q->y; }), &v[3]);
	const double dx1 = v[1]->x - v[0]->x, dy1 = v[1]->y - v[0]->y;
	const double dx2 = v[2]->x - v[0]->x, dy2 = v[2]->y - v[0]->y;
	const double area = cut24(dx1 * dy2 - dx2 * dy1), scale = cut24(1.0 / area);
	across[0] = cut24(dy2 * scale);
	across[1] = cut24(dy1 * scale);
	down[0] = cut24(dx1 * scale);
	down[1] = cut24(dx2 * scale);
	x0 = s32(v[0]->x * 16.0f);
	y0 = s32(v[0]->y * 16.0f);
	edge_left = bottom->x < v[0]->x;
	walk_left = (area > 0) != (bottom == v[2]);

	row = (y0 + 7) >> 4;
	from_y = row * 16 + 8 - y0;
	// a vertex in the very middle counts as a whole pixel away to the left, unless the edge goes there
	column = walk_left ? ((x0 - (edge_left ? 8 : 9)) >> 4) : ((x0 + 7) >> 4);
	from_x = std::abs(column * 16 + 8 - x0);
}

// The steps of a value that changes by d1 and d2 along the sides.  The two products are cut
// towards zero to whole units, unit of them to 1, before they're subtracted.
std::pair<s64, s64> renderer::triangle_setup::steps(double d1, double d2, double unit) const
{
	auto cut = [unit] (double v) { return s64(std::clamp(v * unit, -4e18, 4e18)); };
	return { s64(u64(cut(d1 * across[0])) - u64(cut(d2 * across[1]))), s64(u64(cut(d2 * down[0])) - u64(cut(d1 * down[1]))) };
}

// Z the way the setup engine does it (pcipoke, rage128_3d_depth.py, rage128_scenes.py and
// rage128_3d_interp.py).  The vertices' Z is cut to 24 bits.  The steps have 20 bits below that.
// For 16-bit Z only the three highest of them count, cut downwards, and the step across is
// negative if the edge from the top to the bottom vertex goes left when that happens.  That
// matters: Unreal draws its light maps with Z equal.
depth_plane renderer::setup_depth(const raster_state &rs, const triangle_setup &t)
{
	constexpr int BITS = 20;
	const s32 z0 = depth24(t.v[0]->z);
	const auto [across, down] = t.steps(s32(depth24(t.v[1]->z)) - z0, s32(depth24(t.v[2]->z)) - z0, double(1 << BITS));

	// in 1/16 of a pixel, as positions are
	auto step = [&rs] (s64 d) {
		if (!rs.z_width)
			d &= -(s64(1) << (BITS - 3));
		return u64(d) << (depth_plane::FRACTION - 4 - BITS);
	};
	const u64 dx = t.edge_left ? (0 - step(-across)) : step(across), dy = step(down);
	depth_plane plane;
	plane.dx = s64(dx * 16);
	plane.dy = s64(dy * 16);
	plane.base = s64((u64(z0) << depth_plane::FRACTION) + dx * u64(s64(8 - t.x0)) + dy * u64(s64(8 - t.y0)));
	return plane;
}

// Colours, specular colours and the fog factor, to the bit (pcipoke, rage128_3d_interp.py reads
// them from the interpolators, 0x1a40-0x1a9c).  A level has 12 bits of fraction, and everything
// counts modulo 512 levels.
level_plane renderer::setup_level(const triangle_setup &t, float c0, float c1, float c2)
{
	const auto [across, down] = t.steps(c1 - c0, c2 - c0, 4096.0);
	const s32 dx = util::sext(u32(across), 25), dy = util::sext(u32(down), 25);

	// From the vertex to the first pixel's middle, n sixteenths of a pixel on.  Quarters and
	// sixteenths are taken from the step cut to as many bits less.
	auto along = [] (s32 step, int n) { return u32((step >> 2) * (n >> 2) + (step >> 4) * (n & 3)); };
	const u32 start = along(t.walk_left ? -dx : dx, t.from_x) + along(dy, t.from_y) - u32(dx) * u32(t.column) - u32(dy) * u32(t.row);
	level_plane plane;
	plane.dx = u32(dx) << level_plane::UP;
	plane.dy = u32(dy) << level_plane::UP;
	plane.base = ((u32(s32(c0)) + level_plane::BIAS) * 4096 + start) << level_plane::UP;
	return plane;
}

// Texture coordinates and Q, to the bit (pcipoke, rage128_3d_interp.py; they're not in readable
// registers, but large ones show all their bits in which texel is taken).
coord_plane renderer::setup_coord(const triangle_setup &t, double c0, double c1, double c2)
{
	coord_plane plane{ 0, 0, 0, 0 };
	const double most = std::max({ std::fabs(c0), std::fabs(c1), std::fabs(c2) });
	if (!(most > 0.0) || !std::isfinite(most) || !std::isfinite(c0 + c1 + c2))
		return plane;
	std::frexp(most, &plane.exponent);

	// the vertices get 24 bits, and the steps three more
	constexpr int MORE = coord_plane::BITS - 24;
	auto fixed = [&plane] (double c) { return std::trunc(std::ldexp(c, 24 - plane.exponent)); };
	const double f0 = fixed(c0);
	const auto [dx, dy] = t.steps(fixed(c1) - f0, fixed(c2) - f0, double(1 << MORE));

	// From the vertex to the first pixel's middle, n sixteenths of a pixel on, bit by bit.  The step
	// across is kept in the direction of the edge from the top to the bottom vertex.
	auto along = [] (s64 step, int n) {
		s64 sum = 0;
		for (int bit = 16; bit; bit >>= 1)
			sum += (step * (n & bit)) >> 4;
		return u32(sum);
	};
	const u32 across = along(t.edge_left ? -dx : dx, t.from_x);
	plane.dx = u32(dx);
	plane.dy = u32(dy);
	plane.base = (u32(s32(f0)) << MORE) + ((t.walk_left == t.edge_left) ? across : (0 - across)) + along(dy, t.from_y)
			- plane.dx * u32(t.column) - plane.dy * u32(t.row);
	return plane;
}

// 1 / Q is looked up by the 8 bits of Q below the leading one, and the next 10 are the place on the
// line to the next entry.  Entries: 1 / Q, and what it falls by along the line.  Read from a card
// (rage128_3d_interp.py r128_interp_table); they aren't quite the nearest numbers.
constexpr u32 RECIPROCALS[256][2] = {
	{ 0x40000, 1020 }, { 0x3fc04, 1013 }, { 0x3f810, 1005 }, { 0x3f423,  997 }, { 0x3f03f,  989 }, { 0x3ec62,  982 }, { 0x3e88d,  975 }, { 0x3e4be,  966 },
	{ 0x3e0f9,  961 }, { 0x3dd38,  952 }, { 0x3d981,  945 }, { 0x3d5d0,  938 }, { 0x3d226,  931 }, { 0x3ce83,  924 }, { 0x3cae7,  917 }, { 0x3c752,  911 },
	{ 0x3c3c4,  904 }, { 0x3c03c,  897 }, { 0x3bcbb,  891 }, { 0x3b940,  884 }, { 0x3b5cc,  878 }, { 0x3b25e,  871 }, { 0x3aef7,  866 }, { 0x3ab95,  859 },
	{ 0x3a83b,  854 }, { 0x3a4e5,  847 }, { 0x3a197,  841 }, { 0x39e4e,  835 }, { 0x39b0b,  829 }, { 0x397ce,  824 }, { 0x39496,  817 }, { 0x39165,  812 },
	{ 0x38e39,  806 }, { 0x38b13,  801 }, { 0x387f2,  795 }, { 0x384d7,  790 }, { 0x381c1,  785 }, { 0x37eb0,  778 }, { 0x37ba5,  773 }, { 0x378a0,  769 },
	{ 0x3759f,  763 }, { 0x372a4,  758 }, { 0x36fae,  754 }, { 0x36cbc,  748 }, { 0x369d0,  743 }, { 0x366e9,  738 }, { 0x36407,  734 }, { 0x36129,  728 },
	{ 0x35e51,  724 }, { 0x35b7d,  719 }, { 0x358ae,  714 }, { 0x355e4,  710 }, { 0x3531e,  705 }, { 0x3505d,  701 }, { 0x34da0,  696 }, { 0x34ae8,  691 },
	{ 0x34835,  688 }, { 0x34585,  682 }, { 0x342db,  679 }, { 0x34034,  674 }, { 0x33d92,  670 }, { 0x33af4,  666 }, { 0x3385a,  661 }, { 0x335c5,  658 },
	{ 0x33333,  653 }, { 0x330a6,  649 }, { 0x32e1d,  646 }, { 0x32b97,  641 }, { 0x32916,  637 }, { 0x32699,  633 }, { 0x3241f,  629 }, { 0x321aa,  626 },
	{ 0x31f38,  622 }, { 0x31cca,  618 }, { 0x31a60,  614 }, { 0x317fa,  611 }, { 0x31597,  607 }, { 0x31338,  603 }, { 0x310dd,  600 }, { 0x30e85,  596 },
	{ 0x30c31,  593 }, { 0x309e0,  589 }, { 0x30793,  586 }, { 0x30549,  582 }, { 0x30303,  579 }, { 0x300c0,  575 }, { 0x2fe81,  572 }, { 0x2fc45,  569 },
	{ 0x2fa0c,  566 }, { 0x2f7d6,  562 }, { 0x2f5a4,  559 }, { 0x2f375,  555 }, { 0x2f14a,  553 }, { 0x2ef21,  549 }, { 0x2ecfc,  547 }, { 0x2ead9,  543 },
	{ 0x2e8ba,  540 }, { 0x2e69e,  537 }, { 0x2e485,  534 }, { 0x2e26f,  531 }, { 0x2e05c,  528 }, { 0x2de4c,  525 }, { 0x2dc3f,  522 }, { 0x2da35,  519 },
	{ 0x2d82e,  517 }, { 0x2d629,  513 }, { 0x2d427,  510 }, { 0x2d229,  508 }, { 0x2d02d,  505 }, { 0x2ce34,  502 }, { 0x2cc3d,  499 }, { 0x2ca4a,  497 },
	{ 0x2c859,  494 }, { 0x2c66b,  492 }, { 0x2c47f,  489 }, { 0x2c296,  486 }, { 0x2c0b0,  483 }, { 0x2becd,  482 }, { 0x2bceb,  478 }, { 0x2bb0d,  476 },
	{ 0x2b931,  473 }, { 0x2b758,  471 }, { 0x2b580,  468 }, { 0x2b3ac,  466 }, { 0x2b1da,  463 }, { 0x2b00b,  461 }, { 0x2ae3d,  458 }, { 0x2ac73,  456 },
	{ 0x2aaaa,  453 }, { 0x2a8e5,  452 }, { 0x2a721,  449 }, { 0x2a560,  447 }, { 0x2a3a0,  444 }, { 0x2a1e4,  442 }, { 0x2a02a,  440 }, { 0x29e72,  438 },
	{ 0x29cbc,  436 }, { 0x29b08,  433 }, { 0x29957,  431 }, { 0x297a8,  429 }, { 0x295fa,  426 }, { 0x29450,  425 }, { 0x292a7,  422 }, { 0x29101,  421 },
	{ 0x28f5c,  418 }, { 0x28dba,  417 }, { 0x28c19,  414 }, { 0x28a7b,  412 }, { 0x288df,  410 }, { 0x28745,  408 }, { 0x285ac,  405 }, { 0x28417,  405 },
	{ 0x28282,  402 }, { 0x280f0,  400 }, { 0x27f60,  398 }, { 0x27dd2,  397 }, { 0x27c45,  394 }, { 0x27abb,  392 }, { 0x27932,  390 }, { 0x277ac,  389 },
	{ 0x27627,  386 }, { 0x274a5,  386 }, { 0x27323,  383 }, { 0x271a4,  381 }, { 0x27027,  380 }, { 0x26eab,  377 }, { 0x26d31,  375 }, { 0x26bba,  375 },
	{ 0x26a43,  372 }, { 0x268cf,  371 }, { 0x2675c,  368 }, { 0x265ec,  368 }, { 0x2647c,  365 }, { 0x2630f,  364 }, { 0x261a3,  362 }, { 0x26039,  361 },
	{ 0x25ed0,  358 }, { 0x25d6a,  357 }, { 0x25c04,  355 }, { 0x25aa1,  354 }, { 0x2593f,  352 }, { 0x257df,  351 }, { 0x25680,  348 }, { 0x25524,  348 },
	{ 0x253c8,  346 }, { 0x2526e,  344 }, { 0x25116,  343 }, { 0x24fbf,  341 }, { 0x24e6a,  340 }, { 0x24d16,  338 }, { 0x24bc4,  336 }, { 0x24a74,  336 },
	{ 0x24924,  333 }, { 0x247d7,  332 }, { 0x2468a,  330 }, { 0x24540,  329 }, { 0x243f6,  327 }, { 0x242af,  326 }, { 0x24168,  324 }, { 0x24024,  324 },
	{ 0x23ee0,  321 }, { 0x23d9f,  321 }, { 0x23c5d,  318 }, { 0x23b1f,  318 }, { 0x239e0,  316 }, { 0x238a4,  315 }, { 0x23769,  313 }, { 0x23630,  313 },
	{ 0x234f7,  311 }, { 0x233c0,  310 }, { 0x2328a,  308 }, { 0x23156,  307 }, { 0x23023,  306 }, { 0x22ef1,  304 }, { 0x22dc0,  302 }, { 0x22c92,  302 },
	{ 0x22b63,  300 }, { 0x22a37,  299 }, { 0x2290b,  297 }, { 0x227e2,  297 }, { 0x226b9,  296 }, { 0x22591,  294 }, { 0x2246b,  293 }, { 0x22346,  292 },
	{ 0x22222,  291 }, { 0x220ff,  289 }, { 0x21fde,  288 }, { 0x21ebe,  288 }, { 0x21d9e,  285 }, { 0x21c81,  285 }, { 0x21b64,  283 }, { 0x21a49,  283 },
	{ 0x2192e,  281 }, { 0x21815,  280 }, { 0x216fc,  278 }, { 0x215e6,  278 }, { 0x214d0,  277 }, { 0x213bb,  275 }, { 0x212a7,  274 }, { 0x21195,  273 },
	{ 0x21084,  272 }, { 0x20f74,  271 }, { 0x20e64,  269 }, { 0x20d57,  270 }, { 0x20c49,  267 }, { 0x20b3e,  267 }, { 0x20a33,  266 }, { 0x20929,  265 },
	{ 0x20820,  263 }, { 0x20719,  263 }, { 0x20612,  261 }, { 0x2050d,  261 }, { 0x20408,  259 }, { 0x20305,  259 }, { 0x20202,  257 }, { 0x20101,  257 },
};

// The same as reciprocal() wants them: with the rounding, and with bit 0 of the second set for even
// entries, whose lines start one place on
constexpr auto RECIPROCAL_LINES = [] {
	std::array<std::array<u32, 2>, 256> lines{ };
	for (u32 i = 0; i < 256; i++)
		lines[i] = { (RECIPROCALS[i][0] << 10) + 512 - (i & 1), (RECIPROCALS[i][1] << 1) | (~i & 1) };
	return lines;
}();

// What a card does with a Q of 0 or less isn't known; triangles don't get here with that.
u32 coord_plane::reciprocal(s32 q, float &power)
{
	const int zeros = std::countl_zero(u32(q)) & 31;
	const u32 mantissa = u32(q) << zeros;
	power = std::bit_cast<float>(u32(127 + zeros - (32 - BITS)) << 23);
	const auto &line = RECIPROCAL_LINES[BIT(mantissa, 23, 8)];
	return (line[0] - (line[1] >> 1) * std::max<u32>(BIT(mantissa, 13, 10), line[1] & 1)) >> 10;
}

// Only this band's rows are drawn: rows go to the bands in 16-line stripes.
u32 renderer::draw_triangle(const raster_state &rs, const vertex3d &p0, const vertex3d &p1, const vertex3d &p2, bool swapped, u8 first, int band, int bands, const puml::compiled *block)
{
	// The setup engine cuts positions to its sub-pixel grid before anything else, so
	// edges and every interpolated value follow the moved vertices.  With quarter pixels
	// a pixel's centre is often exactly on an edge, which the top-left rule decides
	// (pcipoke, rage128_3d_tri.py r128_tri_cover and rage128_scenes.py).
	vertex3d v0 = p0, v1 = p1, v2 = p2;
	for (vertex3d *const v : { &v0, &v1, &v2 })
		place(rs, *v);

	const float ex1 = v1.x - v0.x, ey1 = v1.y - v0.y;
	const float ex2 = v2.x - v0.x, ey2 = v2.y - v0.y;
	const float area = ex1 * ey2 - ex2 * ey1;
	if (!(area != 0.0f) || !std::isfinite(area))
		return 0;

	// face culling and fill mode (PM4_VC_FPU_SETUP: front is CCW with bit 0 set,
	// back and front face functions in bits 2:1 and 4:3, bit 18 draws every face solid)
	const bool ccw_front = BIT(rs.fpu_setup, 0);
	const bool front = ccw_front ? (area < 0.0f) : (area > 0.0f);
	const int flat_vertex = (rs.flat_vertex == 2) ? 2 : first;
	const int face_fn = BIT(rs.fpu_setup, 18) ? 3 : (front ? BIT(rs.fpu_setup, 3, 2) : BIT(rs.fpu_setup, 1, 2));
	switch (face_fn)
	{
	case 0:
		return 0;
	case 1:
	case 2:
	{
		const vertex3d *const p[4] = { &p0, &p1, &p2, &p0 };
		const vertex3d &c = *p[flat_vertex];
		for (int i = 0; i < 3; i++)
		{
			if (face_fn == 1)
				draw_point(rs, *p[i], c, band, bands);
			else
				draw_line3d(rs, *p[i], *p[i + 1], c, band, bands);
		}
		return 0;
	}
	}

	// flat colour source; the fog factor is still interpolated
	vertex3d flat = (flat_vertex == 1) ? v1 : (flat_vertex == 2) ? v2 : v0;
	if (rs.shade == SHADE_SOLID)
		apply_solid_color(rs, flat);
	const bool gouraud = rs.shade == SHADE_GOURAUD;

	const triangle_setup setup(v0, v1, v2, swapped);
	const depth_plane depth = setup_depth(rs, setup);

	// the colours' planes, in the order of PL_R and so on
	level_plane levels[LEVELS];
	{
		const vertex3d *const c[3] = { gouraud ? setup.v[0] : &flat, gouraud ? setup.v[1] : &flat, gouraud ? setup.v[2] : &flat };
		static constexpr float vertex3d::*MEMBERS[] = { &vertex3d::r, &vertex3d::g, &vertex3d::b, &vertex3d::a, &vertex3d::sr, &vertex3d::sg, &vertex3d::sb };
		static_assert((std::size(MEMBERS) == PL_SF) && (LEVELS == PL_SF + 1));
		for (int i = 0; i < PL_SF; i++)
			levels[i] = setup_level(setup, c[0]->*MEMBERS[i], c[1]->*MEMBERS[i], c[2]->*MEMBERS[i]);
		levels[PL_SF] = setup_level(setup, setup.v[0]->sf, setup.v[1]->sf, setup.v[2]->sf);
	}

	// With perspective correction the texture coordinates are interpolated
	// multiplied by RHW (Q), by the setup engine or already by the driver, and
	// divided again per pixel.  The level of detail makes do with the planes
	// a(x, y) = base + dx * x + dy * y in floats.
	enum { P_Q, P_S0, P_T0, P_S1, P_T1, P_COUNT };
	const bool persp = rs.textured && rs.perspective;
	auto load = [&] (const vertex3d &v, float *a) {
		const float q = persp ? v.w : 1.0f;
		const float m = (persp && rs.premultiply) ? q : 1.0f;
		a[P_Q] = q;
		a[P_S0] = v.s0 * m; a[P_T0] = v.t0 * m;
		a[P_S1] = v.s1 * m; a[P_T1] = v.t1 * m;
	};
	float a0[P_COUNT], a1[P_COUNT], a2[P_COUNT];
	load(v0, a0);
	load(v1, a1);
	load(v2, a2);

	coord_plane coords[P_COUNT] = { };
	float coord_scale[P_COUNT] = { };
	if (rs.textured)
	{
		auto coord = [&setup, persp, multiply = persp && rs.premultiply] (float vertex3d::*c) {
			auto value = [c, persp, multiply] (const vertex3d &v) { return !c ? (persp ? double(v.w) : 1.0) : multiply ? (double(v.*c) * v.w) : double(v.*c); };
			return setup_coord(setup, value(*setup.v[0]), value(*setup.v[1]), value(*setup.v[2]));
		};
		static constexpr float vertex3d::*MEMBERS[P_COUNT] = { nullptr, &vertex3d::s0, &vertex3d::t0, &vertex3d::s1, &vertex3d::t1 };
		for (int i = 0; i < (rs.tex[1].sec_st ? int(P_COUNT) : int(P_S1)); i++)
		{
			coords[i] = coord(MEMBERS[i]);
			coord_scale[i] = std::ldexp(1.0f, std::clamp(persp ? (coords[i].exponent - coords[P_Q].exponent + 1 - 18) : (coords[i].exponent - 18), -126, 127));
		}
	}

	const float inv_area = 1.0f / area;
	float base[P_COUNT], dx[P_COUNT], dy[P_COUNT];
	for (int i = 0; i < P_COUNT; i++)
	{
		const float d1 = a1[i] - a0[i], d2 = a2[i] - a0[i];
		dx[i] = (d1 * ey2 - d2 * ey1) * inv_area;
		dy[i] = (d2 * ex1 - d1 * ex2) * inv_area;
		base[i] = a0[i] - dx[i] * v0.x - dy[i] * v0.y;
	}

	// Edge functions, positive inside.  Each edge is evaluated with its end points
	// in a fixed order and the sign flipped as needed, so that triangles sharing
	// an edge get bit-identical values and the top-left rule (an edge owns pixel
	// centres exactly on it if it is a top or left edge) gives each pixel to
	// exactly one of them.  a, b and c are the same function scaled by 1/area,
	// only used to find each row's span.
	struct edge_t
	{
		float a, b, c;
		float x0, y0, dxe, dye;
		bool negate, owns;

		float eval(float px, float py) const
		{
			const float v = dxe * (py - y0) - dye * (px - x0);
			return negate ? -v : v;
		}
	};
	auto make_edge = [area, inv_area] (const vertex3d &p, const vertex3d &q) {
		const float dxe = q.x - p.x, dye = q.y - p.y;
		edge_t e;
		e.a = -dye * inv_area;
		e.b = dxe * inv_area;
		e.c = (dye * p.x - dxe * p.y) * inv_area;
		e.owns = (area > 0) ? ((dye < 0) || ((dye == 0) && (dxe > 0))) : ((dye > 0) || ((dye == 0) && (dxe < 0)));
		const bool swap = (q.y < p.y) || ((q.y == p.y) && (q.x < p.x));
		const vertex3d &s = swap ? q : p, &t = swap ? p : q;
		e.x0 = s.x;
		e.y0 = s.y;
		e.dxe = t.x - s.x;
		e.dye = t.y - s.y;
		e.negate = swap != (area < 0);
		return e;
	};
	const edge_t edges[3] = { make_edge(v1, v2), make_edge(v2, v0), make_edge(v0, v1) };

	const int miny = std::max(rs.sc_top, int(std::floor(std::min({ v0.y, v1.y, v2.y }))));
	const int maxy = std::min(rs.sc_bottom, int(std::ceil(std::max({ v0.y, v1.y, v2.y }))));
	const int bminx = std::max(rs.sc_left, int(std::floor(std::min({ v0.x, v1.x, v2.x }))));
	const int bmaxx = std::min(rs.sc_right, int(std::ceil(std::max({ v0.x, v1.x, v2.x }))));
	if ((miny > maxy) || (bminx > bmaxx))
		return 0;

	// level of detail, for units whose filters depend on it
	const bool lod_unit[2] = { rs.tex[0].enabled && rs.tex[0].need_lod, rs.tex[1].enabled && rs.tex[1].need_lod };
	const int s_param[2] = { P_S0, rs.tex[1].sec_st ? P_S1 : P_S0 };
	const int t_param[2] = { P_T0, rs.tex[1].sec_st ? P_T1 : P_T0 };

	float row[P_COUNT];
	float val[P_COUNT];
	vertex3d p;
	puml_tri tri;       // the C++ pipeline only uses the integer planes' rows and dither_error

	// one pixel through the C++ pipeline
	auto shade_cpp = [&] (int x, int y, float px, float py) {
		for (int i = 0; i < P_COUNT; i++)
			val[i] = row[i] + dx[i] * px;

		p.x = px;
		p.y = py;
		p.w = val[P_Q];
		auto level = [&] (int i) { return float(level_plane::at(tri.level_row[i], levels[i].dx, x)); };
		p.r = level(PL_R); p.g = level(PL_G); p.b = level(PL_B); p.a = level(PL_A);
		p.sr = level(PL_SR); p.sg = level(PL_SG); p.sb = level(PL_SB); p.sf = level(PL_SF);

		int lod[2] = { -1, -1 };
		if (rs.textured)
		{
			float power = 1.0f;
			const u32 iq = persp ? coord_plane::reciprocal(coord_plane::at(tri.coord_row[P_Q], coords[P_Q].dx, x), power) : (1U << 18);
			auto divided = [&] (int i) { return coord_plane::divided(coord_plane::at(tri.coord_row[i], coords[i].dx, x), iq, power, coord_scale[i]); };
			p.s0 = divided(P_S0); p.t0 = divided(P_T0);
			if (rs.tex[1].sec_st)
			{
				p.s1 = divided(P_S1); p.t1 = divided(P_T1);
			}

			for (int unit = 0; unit < 2; unit++)
			{
				if (!lod_unit[unit])
					continue;
				const int sp = s_param[unit], tp = t_param[unit];

				// without perspective Q is 1 and dQ 0
				const float q = val[P_Q];
				const float w = float(1 << rs.tex[unit].width_l2), h = float(1 << rs.tex[unit].height_l2);
				const float across = std::max(std::fabs(dx[sp] * q - val[sp] * dx[P_Q]), std::fabs(dy[sp] * q - val[sp] * dy[P_Q])) * w;
				const float down = std::max(std::fabs(dx[tp] * q - val[tp] * dx[P_Q]), std::fabs(dy[tp] * q - val[tp] * dy[P_Q])) * h;
				lod[unit] = texture_lod(rs, std::max(across, down), q);
			}
		}

		shade_pixel(rs, x, y, p, depth_plane::at(tri.z_row, depth.dx, x), lod, tri.dither_error);
	};

	// With a PUML block the covered pixels of each row are handed over a run at
	// a time; the block repeats the per-pixel work above.
	static_assert((puml_tri::PLANES == int(P_COUNT)) && (int(PL_Q) == int(P_Q)) && (int(PL_T1) == int(P_T1)));
	puml::ctx pc{};
	puml::frame pf{};
	if (block)
	{
		tri.z_dx = depth.dx;
		for (int i = 0; i < LEVELS; i++)
			tri.level_dx[i] = levels[i].dx;
		for (int i = 0; i < P_COUNT; i++)
			tri.coord_dx[i] = coords[i].dx;
		std::copy_n(coord_scale, P_COUNT, tri.coord_scale);
		std::copy_n(dx, P_COUNT, tri.dx);
		std::copy_n(dy, P_COUNT, tri.dy);
		for (int unit = 0; unit < 2; unit++)
		{
			const texunit &tu = rs.tex[unit];
			tri.tex_w[unit] = tu.enabled ? float(1 << tu.width_l2) : 1.0f;
			tri.tex_h[unit] = tu.enabled ? float(1 << tu.height_l2) : 1.0f;

			// as sample_level() sees the largest level
			const u32 tbase = tu.offset[tu.top];
			const u32 w = u32(1) << tu.width_l2, h = u32(1) << tu.height_l2;
			tri.tex_vbase[unit] = tbase & TEX_OFFSET_MASK;
			tri.tex_pitch[unit] = w * 2;
			tri.tex_swap[unit] = tile_swap(tbase & TEX_OFFSET_MASK, w * 2);
			tri.tex_wi[unit] = w;
			tri.tex_hi[unit] = h;
			tri.tex_direct[unit] = tu.enabled && (TEXEL_BITS[tu.fmt & 15] == 16) && !texel_paired(tu.fmt) && (((tbase & TEX_OFFSET_MASK) + w * 2 * h) <= AGP_WINDOW_BASE);
		}
		pc.base[RGN_VRAM] = m_vram;
		pc.mask[RGN_VRAM] = m_vram_mask;
		pc.base[RGN_STATE] = const_cast<u8 *>(reinterpret_cast<const u8 *>(&rs));
		pc.base[RGN_TRI] = reinterpret_cast<u8 *>(&tri);
		pc.base[RGN_RECIPROCAL] = const_cast<u8 *>(reinterpret_cast<const u8 *>(RECIPROCAL_LINES.data()));
		pc.mask[RGN_RECIPROCAL] = sizeof(RECIPROCAL_LINES) - 1;
		pc.user = this;
		pc.thread = u32(band);
	}

	u32 pixels = 0;
	for (int y = miny; y <= maxy; y++)
	{
		// skip to this band's next stripe
		if (((y >> 4) % bands) != band)
		{
			y |= 15;
			continue;
		}
		const float py = float(y) + 0.5f;

		// the span where every edge function is non-negative, widened by a pixel
		// each side so that the exact test below decides the boundary pixels
		float lo = float(bminx), hi = float(bmaxx) + 1.0f;
		for (const edge_t &e : edges)
		{
			const float k = e.b * py + e.c;
			if (e.a > 0.0f)
				lo = std::max(lo, -k / e.a);
			else if (e.a < 0.0f)
				hi = std::min(hi, -k / e.a);
		}
		if (!(lo <= hi + 2.0f))
			continue;
		const int minx = std::max(bminx, int(std::floor(lo - 0.5f)) - 1);
		const int maxx = std::min(bmaxx, int(std::ceil(hi - 0.5f)) + 1);
		if (minx > maxx)
			continue;

		for (int i = 0; i < P_COUNT; i++)
			row[i] = base[i] + dy[i] * py;
		tri.z_row = depth.row(y);
		for (int i = 0; i < LEVELS; i++)
			tri.level_row[i] = levels[i].row(y);
		for (int i = 0; rs.textured && (i < P_COUNT); i++)
			tri.coord_row[i] = coords[i].row(y);
		if (block)
		{
			std::copy_n(row, P_COUNT, tri.row);
			tri.dither_row = dither_row(y);
			pc.y = y;
		}

		int run = 0;
		bool in_run = false, before = false;
		for (int x = minx; x <= maxx + (block ? 1 : 0); x++)
		{
			const float px = float(x) + 0.5f;
			bool inside = x <= maxx;
			for (const edge_t &e : edges)
			{
				if (!inside)
					break;
				const float w = e.eval(px, py);
				if ((w < 0.0f) || ((w == 0.0f) && !e.owns))
					inside = false;
			}

			pixels += inside ? 1 : 0;
			if (inside && !before && (rs.dither == DITHER_DIFFUSE))
				diffuse_start(rs, x, y, tri.dither_error);
			before = inside;
			if (block)
			{
				if (inside && !in_run)
				{
					run = x;
					in_run = true;
				}
				else if (!inside && in_run)
				{
					in_run = false;
					if (PUML_VERIFY)
					{
						for (int vx = run; vx < x; vx++)
							puml_verify_pixel(*block, pc, pf, rs, vx, y, [&] { shade_cpp(vx, y, float(vx) + 0.5f, py); });
					}
					else
					{
						pc.x0 = run;
						pc.x1 = x;
						block->run(pc, pf);
					}
				}
			}
			else if (inside)
				shade_cpp(x, y, px, py);
		}
	}
	return pixels;
}

// solid shading: SOLID_COLOR, no specular
void renderer::apply_solid_color(const raster_state &rs, vertex3d &v)
{
	const u32 c = rs.solid_color;
	v.a = float(c >> 24);
	v.r = float((c >> 16) & 0xff);
	v.g = float((c >> 8) & 0xff);
	v.b = float(c & 0xff);
	v.sr = v.sg = v.sb = 0.0f;
}

// points and lines have no perspective to correct, but coordinates the driver
// multiplied by RHW still need dividing
void renderer::direct_st(const raster_state &rs, vertex3d &v)
{
	if (rs.textured && rs.perspective && !rs.premultiply && (v.w != 0.0f))
	{
		const float iw = 1.0f / v.w;
		v.s0 *= iw; v.t0 *= iw;
		v.s1 *= iw; v.t1 *= iw;
	}
}

// The setup engine cuts positions toward zero to its sub-pixel grid, or rounds them, then
// adds the window offset.
void renderer::place(const raster_state &rs, vertex3d &v)
{
	auto grid = [&rs] (float f) { return (rs.round_positions ? std::floor(f * rs.subpixels + 0.5f) : std::trunc(f * rs.subpixels)) / rs.subpixels; };
	v.x = grid(v.x) + rs.window_x;
	v.y = grid(v.y) + rs.window_y;
}

// A point is the one pixel it's in (pcipoke, rage128_3d_geom.py).
void renderer::draw_point(const raster_state &rs, const vertex3d &v, const vertex3d &flat, int band, int bands)
{
	vertex3d p = (rs.shade == SHADE_FLAT) ? flat : v;
	p.x = v.x;
	p.y = v.y;
	place(rs, p);
	if (!(std::fabs(p.x) < 8192.0f) || !(std::fabs(p.y) < 8192.0f))
		return;
	const int y = int(std::floor(p.y));
	if ((y < 0) || (((y >> 4) % bands) != band))
		return;
	direct_st(rs, p);
	if (rs.shade == SHADE_SOLID)
		apply_solid_color(rs, p);
	const int lod[2] = { -1, -1 };
	const int x = int(std::floor(p.x));
	u32 error[2];
	diffuse_start(rs, x, y, error);
	shade_pixel(rs, x, y, p, depth24(p.z) << 8, lod, error, 0);
}

// Lines follow OpenGL's diamond exit rule.  Along the longer axis (X at 45 degrees) a pixel is
// drawn if the line passes its middle, or starts inside its diamond, and doesn't end inside it.
// On the other axis it's the pixel the line is in there; exactly between two, the lower one, but
// the higher one if the line is level or upright.  The first pixel drawn has the first vertex's
// colour, and each further one an equal step more.  This gives every pixel of 454 lines on a card
// (pcipoke, rage128_3d_geom.py r128_geom_line and r128_geom_ramp).
void renderer::draw_line3d(const raster_state &rs, const vertex3d &v0, const vertex3d &v1, const vertex3d &flat, int band, int bands)
{
	constexpr s32 ONE = 16, HALF = ONE / 2;
	vertex3d e0 = v0, e1 = v1;
	place(rs, e0);
	place(rs, e1);
	for (const float f : { e0.x, e0.y, e1.x, e1.y })
		if (!(std::fabs(f) < 8192.0f))
			return;
	const s32 a[2] = { s32(e0.x * ONE), s32(e0.y * ONE) }, b[2] = { s32(e1.x * ONE), s32(e1.y * ONE) };
	const int m = (std::abs(b[0] - a[0]) >= std::abs(b[1] - a[1])) ? 0 : 1;
	const s32 length = std::abs(b[m] - a[m]), across = b[1 - m] - a[1 - m];
	if (!length)
		return;
	const int dir = (b[m] > a[m]) ? 1 : -1;

	auto inside = [m] (const s32 *q, int p, int n) {
		return (std::abs(q[m] - p * ONE - HALF) + std::abs(q[1 - m] - n * ONE - HALF)) < HALF;
	};

	const int lod[2] = { -1, -1 };
	int count = 0;
	for (int p = a[m] >> 4, last = b[m] >> 4; p != last + dir; p += dir)
	{
		const s32 middle = p * ONE + HALF;
		const s32 along = (middle - a[m]) * dir;        // from the start to the pixel's middle

		// the place on the other axis, times length
		const s64 at = s64(a[1 - m]) * length + s64(along) * across, pixel = s64(length) * ONE;
		int n = int((at >= 0) ? (at / pixel) : ((at - pixel + 1) / pixel));
		if (across && (at == n * pixel))
			n--;
		if ((!((along > 0) && (along <= length)) && !inside(a, p, n)) || inside(b, p, n))
			continue;

		const int step = count++;
		const float f = float(step * ONE) / float(length);
		const int x = m ? n : p, y = m ? p : n;
		if ((x < 0) || (y < 0) || (((y >> 4) % bands) != band))
			continue;

		auto blend = [f] (float from, float to) { return from + (to - from) * f; };
		vertex3d v;
		v.x = float(x);
		v.y = float(y);
		v.z = blend(v0.z, v1.z);
		v.w = blend(v0.w, v1.w);
		v.r = blend(v0.r, v1.r);
		v.g = blend(v0.g, v1.g);
		v.b = blend(v0.b, v1.b);
		v.a = blend(v0.a, v1.a);
		v.sr = blend(v0.sr, v1.sr);
		v.sg = blend(v0.sg, v1.sg);
		v.sb = blend(v0.sb, v1.sb);
		v.sf = blend(v0.sf, v1.sf);
		v.s0 = blend(v0.s0, v1.s0);
		v.t0 = blend(v0.t0, v1.t0);
		v.s1 = blend(v0.s1, v1.s1);
		v.t1 = blend(v0.t1, v1.t1);
		direct_st(rs, v);
		if (rs.shade == SHADE_SOLID)
		{
			apply_solid_color(rs, v);
		}
		else if (rs.shade == SHADE_FLAT)
		{
			v.r = flat.r; v.g = flat.g; v.b = flat.b; v.a = flat.a;
			v.sr = flat.sr; v.sg = flat.sg; v.sb = flat.sb;
		}
		u32 error[2];
		diffuse_start(rs, x, y, error);
		shade_pixel(rs, x, y, v, depth24(v.z) << 8, lod, error, step);
	}
}

} // namespace rage128
