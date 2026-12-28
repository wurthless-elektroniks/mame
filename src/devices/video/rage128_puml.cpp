// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128 PUML pixel pipeline

    Triangles are shaded by PUML blocks, one per combination of the draw
    state's modes (see puml_key), compiled on the emulation thread when a
    state is queued and run by the render threads over each covered run of
    a row.  The block does what shade_pixel does, in the same order and
    with the same arithmetic, so the result is identical byte for byte;
    the texture sampler is called through a helper.  Lines, points, the
    probe build, raster operations other than a copy and states the
    generator refuses stay on the C++ path.

    Regions: VRAM (masked by m_vram_mask), STATE (the raster_state, constant
    offsets only) and TRI (the triangle's planes).

***************************************************************************/

#include "emu.h"
#include "rage128_render.h"

#include "emuopts.h"

#include <cmath>
#include <cstring>

#define VERBOSE (0)
#include "logmacro.h"

// no fused multiplies and adds, as in rage128_render.cpp
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif


namespace rage128 {

namespace {

// With RAGE128_PUML_TEXTURE=1, blocks fetch and filter single-level 16-bit
// textures in VRAM themselves; otherwise every sample calls sample_texture
// through a helper.  Off by default: it is exact, but the generated code is
// still slower than the compiled sampler (51 against 42 ns a pixel, measured
// single-threaded on arm64 for Unreal-like sky states).
#ifndef RAGE128_PUML_TEXTURE
#define RAGE128_PUML_TEXTURE 0
#endif
constexpr bool PUML_TEXTURE = RAGE128_PUML_TEXTURE;
constexpr u32 PUML_VERIFY_LOG_LIMIT = 32;

// CALL parameter for the texture helper: register numbers ride along
constexpr u64 tex_param(int unit, bool lod, bool key, int sreg, int treg, int nreg, int qreg, int out, int drawn)
{
	return u64(unit) | (u64(lod) << 1) | (u64(key) << 2) | (u64(sreg) << 8) | (u64(treg) << 13) | (u64(nreg) << 18) | (u64(out) << 23) | (u64(drawn) << 28) | (u64(qreg) << 33);
}

} // anonymous namespace


// the -drc_* options choose and log the backend
void renderer::puml_start()
{
	puml::config cfg;
	cfg.force_c = m_device.machine().options().drc_use_c();
	cfg.log_ir = m_device.machine().options().drc_log_uml();
	cfg.log_native = m_device.machine().options().drc_log_native();
	cfg.tag = std::string(m_device.shortname()) + m_device.tag();
	std::replace(cfg.tag.begin(), cfg.tag.end(), ':', '_');
	cfg.log = [this] (const std::string &text) { m_device.logerror("%s", text); };
	m_puml = std::make_unique<puml::jit>(cfg);
	m_puml_refused.clear();
	m_puml_mismatches = 0;
}

void renderer::puml_stop()
{
	puml_flush_log();
	if (m_puml_mismatches)
		m_device.logerror("PUML verify: %u mismatching pixels\n", m_puml_mismatches.load());
	m_puml->log_statistics();
}

// The modes the generated code depends on.  Everything else (bases, pitches,
// colours, references, masks, the palette, texture addresses) is read from
// the state at run time, so states that differ only in data share a block.
std::string renderer::puml_key(const raster_state &rs) const
{
	std::string key;
	auto put = [&key] (u32 v) { key.append(reinterpret_cast<const char *>(&v), sizeof(v)); };
	put(u32(rs.textured) | (u32(rs.perspective) << 1) | (u32(rs.z_test) << 3) | (u32(rs.z_write) << 4)
			| (u32(rs.stencil) << 5) | (u32(rs.z_tiled && tile_pitch_ok(rs.z_pitch)) << 6) | (u32(rs.specular) << 7) | (u32(rs.fog) << 8)
			| (u32(rs.alpha_test) << 9) | (u32(rs.key.on()) << 10) | (u32(rs.blend) << 12)
			| (u32(rs.round_color) << 13) | (u32(rs.dst_tiled && tile_pitch_ok(rs.dst_pitch)) << 14) | (u32(rs.write_mask != ~0U) << 15));
	put(u32(rs.aux_cntl & 0x3f) | (u32(rs.z_func & 7) << 8) | (u32(rs.z_width & 3) << 11) | (u32(rs.sten_func & 7) << 13)
			| (u32(rs.sten_fail_op & 7) << 16) | (u32(rs.sten_zpass_op & 7) << 19) | (u32(rs.sten_zfail_op & 7) << 22) | (u32(rs.alpha_func & 7) << 25)
			| (u32(rs.dither) << 30));
	put(u32(rs.dst_type & 15) | (u32(rs.dst_bpp & 7) << 4) | (u32(rs.blend_src & 15) << 8) | (u32(rs.blend_dst & 15) << 12)
			| (u32(rs.blend_how) << 16) | (u32(rs.light_fn) << 18) | (u32(rs.light_alpha_fn) << 22) | (u32(rs.fog_table) << 25));
	if (rs.textured)
	{
		for (const texunit &tu : rs.tex)
		{
			put(u32(tu.enabled) | (u32(tu.sec_st) << 1) | (u32(tu.need_lod) << 2) | (u32(tu.linear_mag) << 3)
					| (u32(tu.fmt & 15) << 4) | (u32(tu.s_mode & 3) << 8) | (u32(tu.t_mode & 3) << 10)
					| (u32((tu.offset[tu.top] >> 30) && tile_pitch_ok(u32(2) << tu.width_l2)) << 12));
			put(tu.combine);
		}
	}
	return key;
}

// texture helper: param from tex_param; reads s, t and what texture_lod() takes, writes the texel and whether the key lets it through
void renderer::puml_texture(const puml::ctx &c, puml::frame &f, u64 param)
{
	renderer &dev = *reinterpret_cast<renderer *>(c.user);
	const raster_state &rs = *reinterpret_cast<const raster_state *>(c.base[RGN_STATE]);
	const int lod = BIT(param, 1) ? texture_lod(rs, f.fs(BIT(param, 18, 5)), f.fs(BIT(param, 33, 5))) : -1;
	bool drawn = true;
	const u32 texel = dev.sample_texture(rs.tex[BIT(param, 0)], rs.palette, f.fs(BIT(param, 8, 5)), f.fs(BIT(param, 13, 5)), lod, BIT(param, 2) ? &rs.key : nullptr, drawn);
	f.i[BIT(param, 23, 5)] = texel;
	f.i[BIT(param, 28, 5)] = drawn;
}

// table fog helper: param has the numbers of the I registers with Z and for the factor
void renderer::puml_table_fog(const puml::ctx &c, puml::frame &f, u64 param)
{
	f.i[BIT(param, 8, 5)] = u32(table_fog(*reinterpret_cast<const raster_state *>(c.base[RGN_STATE]), u32(f.i[BIT(param, 0, 5)])));
}

// sample_texture() for one 16-bit level read straight from VRAM, as
// sample_level() does it without a key: texel ends up with the filtered (or point) colour.
void renderer::puml_fetch_texture(puml::builder &g, int unit, const texunit &tu, int s, int t, int texel, int fzero, int fone)
{
	using puml::opnd;
	using puml::op;
	using puml::type;
	using regmark = puml::builder::regmark;
	const regmark m = g.mark();
	const int fmt = tu.fmt & 15;
	const bool linear = tu.linear_mag;
	const size_t unit_off = offsetof(raster_state, tex) + sizeof(texunit) * unit;

	auto tri_u32 = [&g] (size_t off) { const int r = g.alloc_i(); g.ld(r, RGN_TRI, -1, u32(off), puml::SZ_U32); return r; };
	const int vbase = tri_u32(offsetof(puml_tri, tex_vbase) + 4 * unit);
	const int pitch = tri_u32(offsetof(puml_tri, tex_pitch) + 4 * unit);
	const int wi = tri_u32(offsetof(puml_tri, tex_wi) + 4 * unit);
	const int hi = tri_u32(offsetof(puml_tri, tex_hi) + 4 * unit);
	// tiled or not is part of the key (it follows the texture's offset), so it's known here
	const bool tiled = (tu.offset[tu.top] >> 30) && tile_pitch_ok(u32(2) << tu.width_l2);
	const int border = g.alloc_i();
	g.ld(border, RGN_STATE, -1, u32(unit_off + offsetof(texunit, border)), puml::SZ_U32);

	// int(std::floor(x)) into i, and as a float into f, for |x| <= 2^24
	auto floor_ = [&g, fone] (int fdst, int idst, int x) {
		const regmark m2 = g.mark();
		const int p = g.alloc_p(), t1 = g.alloc_i(), f1 = g.alloc_f();
		g.ftoi(idst, x, puml::CV_S32);
		g.itof(fdst, idst, puml::CV_S32);
		g.fcmp(puml::C_GT, p, fdst, x);
		g.alui(op::SUB, t1, idst, 1);
		g.sel(idst, p, opnd::i(t1), opnd::i(idst));
		g.fop(op::FSUB, f1, fdst, fone);
		g.fsel(fdst, p, f1, fdst);
		g.release(m2);
	};
	// u = tex_coord(s * w), v = tex_coord(t * h)
	const int u = g.alloc_f(), v = g.alloc_f();
	{
		const regmark m2 = g.mark();
		const int k = g.alloc_f(), lo = g.alloc_f(), hi_ = g.alloc_f(), mn = g.alloc_f();
		const int p = g.alloc_p();
		g.fldi(lo, -16'777'216.0f);
		g.fldi(hi_, 16'777'216.0f);
		const size_t sizes[2] = { offsetof(puml_tri, tex_w) + 4 * unit, offsetof(puml_tri, tex_h) + 4 * unit };
		const int coord[2] = { s, t }, out[2] = { u, v };
		for (int c = 0; c < 2; c++)
		{
			g.fld(k, RGN_TRI, -1, u32(sizes[c]));
			g.fop(op::FMUL, out[c], coord[c], k);
			// (v > -2^24) ? std::min(v, 2^24) : -2^24, which also turns NaN into -2^24
			g.fcmp(puml::C_GT, p, out[c], lo);
			g.fop(op::FMIN, mn, out[c], hi_);
			g.fsel(out[c], p, mn, lo);
			// tex_fold()
			const int mode = c ? tu.t_mode : tu.s_mode;
			if (mode == TEX_MIRROR)
			{
				const regmark m3 = g.mark();
				const int n2 = g.alloc_f(), whole = g.alloc_f(), unused = g.alloc_i();
				g.fop(op::FADD, n2, k, k);
				g.fop(op::FDIV, mn, out[c], n2);
				floor_(whole, unused, mn);
				g.fop(op::FMUL, whole, whole, n2);
				g.fop(op::FSUB, out[c], out[c], whole);
				g.fop(op::FSUB, whole, n2, out[c]);
				g.fop(op::FMIN, out[c], out[c], whole);
				g.release(m3);
			}
			else if (mode == TEX_BORDER)
			{
				g.fldi(mn, RECIPROCAL_ONE);
				g.fop(op::FMUL, mn, k, mn);
				g.emit(op::FCLAMP, type::F32, opnd::f(out[c]), opnd::f(out[c]), opnd::f(fzero), opnd::f(mn));
			}
		}
		g.release(m2);
	}

	// tex_wrap(c, n, mode)
	auto wrap = [&g] (int dst, int c, int n, int mode) {
		const regmark m2 = g.mark();
		const int a = g.alloc_i(), b = g.alloc_i();
		const int p = g.alloc_p();
		switch (mode & 3)
		{
		case 0:     // TEX_WRAP: c & (n - 1)
			g.alui(op::SUB, a, n, 1);
			g.alu(op::AND, dst, c, opnd::i(a));
			break;
		case 1:     // TEX_MIRROR, folded already
		case 2:     // TEX_CLAMP: std::clamp(c, 0, n - 1)
			g.alui(op::SUB, a, n, 1);
			g.alui(op::MAXS, b, c, 0);
			g.alu(op::MINS, dst, b, opnd::i(a));
			break;
		default:    // TEX_BORDER: -1 outside
		{
			const int q = g.alloc_p();
			g.cmp(puml::C_LT, p, c, opnd::imm(0));
			g.cmp(puml::C_GE, q, c, opnd::i(n));
			g.pop(op::POR, p, p, q);
			g.sel(dst, p, opnd::imm(0xffff'ffff), opnd::i(c));
			break;
		}
		}
		g.release(m2);
	};
	// A texel's byte offset splits into a part from its line and a part from its
	// column, for tiled surfaces too: 16 pitch (y / 16) + 64 (y % 16) plus
	// 1024 (xb / 64) + xb % 64.  The line part includes the texture's base.  Their
	// sum is then XORed in every other row of tiles.
	auto row_part = [&g, tiled, pitch, vbase] (int dst, int y) {
		const regmark m2 = g.mark();
		const int a = g.alloc_i();
		if (tiled)
		{
			g.alui(op::SHR, a, y, 4);
			g.alu(op::MUL, a, a, opnd::i(pitch));
			g.alui(op::SHL, a, a, 4);
			g.alui(op::AND, dst, y, 15);
			g.alui(op::SHL, dst, dst, 6);
			g.alu(op::ADD, dst, dst, opnd::i(a));
		}
		else
			g.alu(op::MUL, dst, y, opnd::i(pitch));
		g.alu(op::ADD, dst, dst, opnd::i(vbase));
		g.release(m2);
	};
	auto col_part = [&g, tiled] (int dst, int x) {
		g.alui(op::SHL, dst, x, 1);
		if (tiled)
		{
			const regmark m2 = g.mark();
			const int a = g.alloc_i();
			g.alui(op::SHR, a, dst, 6);
			g.alui(op::SHL, a, a, 10);
			g.alui(op::AND, dst, dst, 63);
			g.alu(op::OR, dst, dst, opnd::i(a));
			g.release(m2);
		}
	};
	// one texel: the border colour for a negative coordinate, else read and expanded to ARGB8888
	auto fetch = [&] (int dst, int x, int y, int row, int col) {
		const regmark m2 = g.mark();
		const int a = g.alloc_i(), b = g.alloc_i(), raw = g.alloc_i(), d = g.alloc_i();
		const int pneg = g.alloc_p();
		g.alu(op::OR, a, x, opnd::i(y));
		g.cmp(puml::C_LT, pneg, a, opnd::imm(0));
		g.alu(op::ADD, b, row, opnd::i(col));
		if (tiled)
		{
			g.alui(op::SHR, d, y, 4);
			g.alui(op::AND, d, d, 1);
			g.ld(raw, RGN_TRI, -1, u32(offsetof(puml_tri, tex_swap) + 4 * unit), puml::SZ_U32);
			g.alu(op::MUL, d, d, opnd::i(raw));
			g.alu(op::XOR, b, b, opnd::i(d));
		}
		g.alui(op::AND, b, b, ~1U);
		g.ld(raw, RGN_VRAM, b, 0, puml::SZ_U16);
		// palNbit(raw >> shift) << out, ORed into d
		auto field = [&] (int shift, int bits, int out) {
			g.alui(op::SHR, a, raw, shift);
			g.alui(op::AND, a, a, (1U << bits) - 1);
			switch (bits)
			{
			case 4: g.alui(op::MUL, a, a, 0x11); break;
			case 5: g.alui(op::SHL, b, a, 3); g.alui(op::SHR, a, a, 2); g.alu(op::OR, a, a, opnd::i(b)); break;
			case 6: g.alui(op::SHL, b, a, 2); g.alui(op::SHR, a, a, 4); g.alu(op::OR, a, a, opnd::i(b)); break;
			default: break;
			}
			g.alui(op::SHL, a, a, out);
			g.alu(op::OR, d, d, opnd::i(a));
		};
		switch (fmt)
		{
		case 3:
		{
			const int p = g.alloc_p();
			g.tst(p, raw, opnd::imm(0x8000));
			g.sel(d, p, opnd::imm(0xff00'0000), opnd::imm(0));
			field(10, 5, 16); field(5, 5, 8); field(0, 5, 0);
			break;
		}
		case 4:
			g.ldi(d, 0xff00'0000);
			field(11, 5, 16); field(5, 6, 8); field(0, 5, 0);
			break;
		default:    // 15
			g.ldi(d, 0);
			field(12, 4, 24); field(8, 4, 16); field(4, 4, 8); field(0, 4, 0);
			break;
		}
		g.sel(dst, pneg, opnd::i(border), opnd::i(d));
		g.release(m2);
	};

	if (!linear)
	{
		const regmark m2 = g.mark();
		const int fx = g.alloc_f(), fy = g.alloc_f(), ix = g.alloc_i(), iy = g.alloc_i(), c = g.alloc_i();
		floor_(fx, ix, u);
		floor_(fy, iy, v);
		wrap(ix, ix, wi, tu.s_mode);
		wrap(iy, iy, hi, tu.t_mode);
		{
			const regmark m3 = g.mark();
			const int row = g.alloc_i(), col = g.alloc_i();
			row_part(row, iy);
			col_part(col, ix);
			fetch(c, ix, iy, row, col);
			g.release(m3);
		}
		g.mov(texel, c);
		g.release(m2);
	}

	if (linear)
	{
		const regmark m2 = g.mark();
		const int wu = g.alloc_i(), wv = g.alloc_i();
		const int c00 = g.alloc_i(), c01 = g.alloc_i(), c10 = g.alloc_i(), c11 = g.alloc_i();
		{
			// the four texels around (u - 0.5, v - 0.5) and the weights in sixteenths
			const regmark m3 = g.mark();
			const int xa = g.alloc_i(), xb = g.alloc_i(), ya = g.alloc_i(), yb = g.alloc_i();
			{
				const regmark m4 = g.mark();
				const int f = g.alloc_f(), k = g.alloc_f(), whole = g.alloc_f();
				const int x0 = g.alloc_i(), y0 = g.alloc_i();
				g.fldi(k, 0.5f);
				g.fop(op::FSUB, f, u, k);
				g.fldi(k, 16.0f);
				g.fop(op::FMUL, f, f, k);
				floor_(whole, x0, f);
				g.fldi(k, 0.5f);
				g.fop(op::FSUB, f, v, k);
				g.fldi(k, 16.0f);
				g.fop(op::FMUL, f, f, k);
				floor_(whole, y0, f);
				g.alui(op::AND, wu, x0, 15);
				g.alui(op::AND, wv, y0, 15);
				g.alui(op::SAR, x0, x0, 4);
				g.alui(op::SAR, y0, y0, 4);
				wrap(xa, x0, wi, tu.s_mode);
				g.alui(op::ADD, xb, x0, 1);
				wrap(xb, xb, wi, tu.s_mode);
				wrap(ya, y0, hi, tu.t_mode);
				g.alui(op::ADD, yb, y0, 1);
				wrap(yb, yb, hi, tu.t_mode);
				g.release(m4);
			}
			const int ra = g.alloc_i(), rb = g.alloc_i(), ca = g.alloc_i(), cb = g.alloc_i();
			row_part(ra, ya);
			row_part(rb, yb);
			col_part(ca, xa);
			col_part(cb, xb);
			fetch(c00, xa, ya, ra, ca);
			fetch(c01, xb, ya, ra, cb);
			fetch(c10, xa, yb, rb, ca);
			fetch(c11, xb, yb, rb, cb);
			g.release(m3);
		}

		// filter_texels(): 16 a + (b - a) w for a (16 - w) + b w
		const int va = g.alloc_v(), vb = g.alloc_v(), vc = g.alloc_v(), vw = g.alloc_v();
		auto blend = [&g, vw] (int a, int b, int round, int shift) {
			g.vop(op::SUB, b, b, opnd::v(a));
			g.vop(op::MUL, b, b, opnd::v(vw));
			g.vop(op::SHL, a, a, opnd::imm(4));
			g.vop(op::ADD, a, a, opnd::v(b));
			g.vop(op::ADD, a, a, opnd::imm(round));
			g.vop(op::SHR, a, a, opnd::imm(shift));
		};
		g.vsplat(vw, wu);
		g.cunpack(va, c00);
		g.cunpack(vb, c01);
		blend(va, vb, 4, 3);
		g.cunpack(vb, c10);
		g.cunpack(vc, c11);
		blend(vb, vc, 4, 3);
		g.vsplat(vw, wv);
		blend(va, vb, 16, 5);
		g.cpack(texel, va);
		g.release(m2);
	}
	g.release(m);
}

// Writes the block for a state.  Only fields that puml_key covers may steer
// the generator; anything else must be loaded from the STATE region.
bool renderer::puml_generate(const raster_state &rs, puml::block &b) const
{
	using puml::opnd;
	using puml::op;
	puml::builder g(b);
	using regmark = puml::builder::regmark;

	g.region(RGN_VRAM, "VRAM", m_vram_mask + 1, true);
	g.region(RGN_STATE, "STATE", sizeof(raster_state), false);
	g.region(RGN_TRI, "TRI", sizeof(puml_tri), false);
	g.region(RGN_RECIPROCAL, "RECIPROCAL", 256 * 2 * sizeof(u32), true);
#define PUML_SYM(f) g.symbol(RGN_STATE, offsetof(raster_state, f), sizeof(rs.f), #f)
	PUML_SYM(tex_amask); PUML_SYM(dst_base); PUML_SYM(dst_pitch); PUML_SYM(write_mask); PUML_SYM(aux);
	 PUML_SYM(z_base); PUML_SYM(z_pitch); PUML_SYM(sten_ref); PUML_SYM(sten_mask); PUML_SYM(sten_wmask);
	PUML_SYM(const_color); PUML_SYM(fog_color);
	PUML_SYM(alpha_ref);
#undef PUML_SYM
	g.symbol(RGN_TRI, offsetof(puml_tri, level_row), sizeof(puml_tri::level_row), "level_row");
	g.symbol(RGN_TRI, offsetof(puml_tri, level_dx), sizeof(puml_tri::level_dx), "level_dx");
	g.symbol(RGN_TRI, offsetof(puml_tri, coord_row), sizeof(puml_tri::coord_row), "coord_row");
	g.symbol(RGN_TRI, offsetof(puml_tri, coord_dx), sizeof(puml_tri::coord_dx), "coord_dx");
	g.symbol(RGN_TRI, offsetof(puml_tri, coord_scale), sizeof(puml_tri::coord_scale), "coord_scale");
	g.symbol(RGN_TRI, offsetof(puml_tri, row), sizeof(puml_tri::row), "row");
	g.symbol(RGN_TRI, offsetof(puml_tri, dx), sizeof(puml_tri::dx), "dx");
	g.symbol(RGN_TRI, offsetof(puml_tri, dy), sizeof(puml_tri::dy), "dy");
	g.symbol(RGN_TRI, offsetof(puml_tri, tex_w), sizeof(puml_tri::tex_w), "tex_w");
	g.symbol(RGN_TRI, offsetof(puml_tri, tex_h), sizeof(puml_tri::tex_h), "tex_h");
	g.symbol(RGN_TRI, offsetof(puml_tri, dither_error), sizeof(puml_tri::dither_error), "dither_error");
	const int tex_helper = g.add_helper(&renderer::puml_texture, "sample_texture");
	const int fog_helper = g.add_helper(&renderer::puml_table_fog, "table_fog");

	// a predicate that may be known at generation time
	struct pred { int reg; bool k; };
	const pred always{ -1, true }, never{ -1, false };

	auto alloc_f = [&g] { return g.alloc_f(); };
	auto alloc_i = [&g] { return g.alloc_i(); };
	auto fconst = [&g] (float v) { const int r = g.alloc_f(); g.fldi(r, v); return r; };
	auto istate = [&g] (size_t off, puml::msize sz) { const int r = g.alloc_i(); g.ld(r, RGN_STATE, -1, u32(off), sz); return r; };
	auto ftri = [&g] (size_t off) { const int r = g.alloc_f(); g.fld(r, RGN_TRI, -1, u32(off)); return r; };
	int fzero = -1, fone = -1;      // loaded in the span prologue
	auto kill_if = [&g] (pred p, int any_i) {
		if (p.reg >= 0)
			g.kill(p.reg);
		else if (p.k)
		{
			const regmark m = g.mark();
			const int t = g.alloc_p();
			g.cmp(puml::C_EQ, t, any_i, opnd::i(any_i));
			g.kill(t);
			g.release(m);
		}
	};
	auto kill_unless = [&g, &kill_if] (pred p, int any_i) {
		if (p.reg < 0)
			kill_if(pred{ -1, !p.k }, any_i);
		else
		{
			const regmark m = g.mark();
			const int t = g.alloc_p();
			g.pnot(t, p.reg);
			g.kill(t);
			g.release(m);
		}
	};
	// depth_test(fn, a, b) with unsigned compares
	auto dtest = [&g] (int fn, int a, opnd bv) -> pred {
		static const puml::cond conds[8] = { puml::C_EQ, puml::C_LTU, puml::C_LEU, puml::C_EQ, puml::C_GEU, puml::C_GTU, puml::C_NE, puml::C_EQ };
		fn &= 7;
		if (fn == 0)
			return pred{ -1, false };
		if (fn == 7)
			return pred{ -1, true };
		const int p = g.alloc_p();
		g.cmp(conds[fn], p, a, bv);
		return pred{ p, false };
	};
	// byte offset of byte xb of line y in a surface, as surface_offset
	auto surface = [&g, &istate] (int dst, int xb, int y, int pitch, bool tiled, size_t swap) {
		if (tiled)
		{
			g.tile_address(dst, xb, y, pitch, 6, 4);
			const regmark m = g.mark();
			const int s = istate(swap, puml::SZ_U32), odd = g.alloc_i();
			g.alui(op::SHR, odd, y, 4);
			g.alui(op::AND, odd, odd, 1);
			g.alu(op::MUL, s, s, opnd::i(odd));
			g.alu(op::XOR, dst, dst, opnd::i(s));
			g.release(m);
		}
		else
			g.linear_address(dst, xb, y, pitch);
	};

	g.comment(util::string_format("Rage 128: %s%s%s%s%s dst type %d", rs.textured ? "textured " : "", rs.z_test ? "Z " : "",
			rs.stencil ? "stencil " : "", rs.blend ? "blend " : "", rs.fog ? "fog " : "", rs.dst_type));

	// span prologue: the row and anything that depends only on it
	const int iy = alloc_i();
	g.input(iy, puml::IN_Y);
	fzero = fconst(0.0f);
	fone = fconst(1.0f);

	// colours are vectors: alpha, red, green, blue
	auto alloc_v = [&g] { return g.alloc_v(); };
	auto vconst = [&g] (int l0, int l1, int l2, int l3) { const int r = g.alloc_v(); g.vldi(r, l0, l1, l2, l3); return r; };
	auto vstate = [&g, &istate] (size_t off) {
		const int r = g.alloc_v();
		const regmark m = g.mark();
		g.cunpack(r, istate(off, puml::SZ_U32));
		g.release(m);
		return r;
	};
	// four planes' values at the row's start and their steps; the first may be missing
	auto vplanes = [&] (int p0, int p1, int &vrow, int &vdx) {
		vrow = g.alloc_v();
		vdx = g.alloc_v();
		const int planes[4] = { p0, p1, p1 + 1, p1 + 2 };
		if (p0 < 0)
		{
			g.vldi(vrow, 0, 0, 0, 0);
			g.vldi(vdx, 0, 0, 0, 0);
		}
		const regmark m = g.mark();
		const int t = alloc_i();
		for (int lane = 0; lane < 4; lane++)
		{
			if (planes[lane] < 0)
				continue;
			g.ld(t, RGN_TRI, -1, u32(offsetof(puml_tri, level_row) + 4 * planes[lane]), puml::SZ_U32);
			g.vinsert(vrow, lane, t);
			g.ld(t, RGN_TRI, -1, u32(offsetof(puml_tri, level_dx) + 4 * planes[lane]), puml::SZ_U32);
			g.vinsert(vdx, lane, t);
		}
		g.release(m);
	};
	int crow, cdx, srow = -1, sdx = -1;
	vplanes(PL_A, PL_R, crow, cdx);
	if (rs.specular)
		vplanes(-1, PL_SR, srow, sdx);

	// dithering: see pack_pixel().  The errors stay in registers, as a run is one call.
	int dmul = -1, dtop = -1, dunit = -1, derr[2] = { -1, -1 };
	if (rs.dither)
	{
		switch (rs.dst_type)
		{
		case 3: dmul = vconst(0, 31, 31, 31); dtop = vconst(0, 7, 6, 7); dunit = vconst(0, 16, 8, 16); break;
		case 4: dmul = vconst(0, 31, 63, 31); dtop = vconst(0, 7, 6, 7); dunit = vconst(0, 16, 16, 16); break;
		default: dmul = vconst(0, 7, 7, 3); dtop = vconst(0, 7, 6, 7); dunit = vconst(0, 4, 2, 2); break;
		}
	}
	if (rs.dither == DITHER_DIFFUSE)
		for (int k = 0; k < 2; k++)
		{
			derr[k] = alloc_v();
			const regmark m = g.mark();
			const int t = alloc_i();
			g.ld(t, RGN_TRI, -1, u32(offsetof(puml_tri, dither_error) + 4 * k), puml::SZ_U32);
			g.cunpack(derr[k], t);
			g.release(m);
		}
	g.pixel();

	const int ix = alloc_i();
	g.input(ix, puml::IN_X);
	const int px = alloc_f();
	{
		const regmark m = g.mark();
		g.itof(px, ix, puml::CV_S32);
		const int h = fconst(0.5f);
		g.fop(op::FADD, px, px, h);
		g.release(m);
	}
	// a plane's value at this pixel: row + dx * px
	auto plane = [&] (int dst, int i) {
		const regmark m = g.mark();
		g.fld(dst, RGN_TRI, -1, u32(offsetof(puml_tri, row) + 4 * i));
		const int d = ftri(offsetof(puml_tri, dx) + 4 * i);
		g.fop(op::FMUL, d, d, px);
		g.fop(op::FADD, dst, dst, d);
		g.release(m);
	};

	// auxiliary scissors
	if (rs.aux_cntl & 0x15)
	{
		g.comment("aux scissors");
		const regmark m = g.mark();
		const int or_hit = g.alloc_p();
		bool any_or = false;
		for (int i = 0; i < 3; i++)
		{
			if (!BIT(rs.aux_cntl, i * 2))
				continue;
			const regmark m2 = g.mark();
			const int inside = g.alloc_p(), t = g.alloc_p();
			const size_t base = offsetof(raster_state, aux) + 16 * i;
			const int l = istate(base + 0, puml::SZ_U32), r = istate(base + 4, puml::SZ_U32);
			const int tp = istate(base + 8, puml::SZ_U32), bt = istate(base + 12, puml::SZ_U32);
			g.cmp(puml::C_GE, inside, ix, opnd::i(l));
			g.cmp(puml::C_LE, t, ix, opnd::i(r));
			g.pop(op::PAND, inside, inside, t);
			g.cmp(puml::C_GE, t, iy, opnd::i(tp));
			g.pop(op::PAND, inside, inside, t);
			g.cmp(puml::C_LE, t, iy, opnd::i(bt));
			g.pop(op::PAND, inside, inside, t);
			if (BIT(rs.aux_cntl, i * 2 + 1))
				g.kill(inside);
			else
			{
				g.pop(op::POR, or_hit, any_or ? or_hit : inside, inside);
				any_or = true;
			}
			g.release(m2);
		}
		if (any_or)
		{
			const int t = g.alloc_p();
			g.pnot(t, or_hit);
			g.kill(t);
		}
		g.release(m);
	}

	// Z in 32 bits, as depth_plane::at()
	auto depth = [&g] (int dst) {
		using puml::type;
		const regmark m = g.mark();
		const int t = g.alloc_i();
		g.ld(t, RGN_TRI, -1, u32(offsetof(puml_tri, z_dx)), puml::SZ_U64);
		g.input(dst, puml::IN_X);
		g.alu(op::MUL, dst, dst, opnd::i(t), type::I64);
		g.ld(t, RGN_TRI, -1, u32(offsetof(puml_tri, z_row)), puml::SZ_U64);
		g.alu(op::ADD, dst, dst, opnd::i(t), type::I64);
		g.alui(op::SAR, dst, dst, depth_plane::SHIFT, type::I64);
		g.alui(op::MAXS, dst, dst, 0, type::I64);
		g.alui(op::MINS, dst, dst, 0xffff'ffff, type::I64);
		g.release(m);
	};

	// depth and stencil buffer
	int zaddr = -1, zval = -1, zword = -1, zstored = -1;
	pred zpass = always;
	if (rs.z_test || rs.stencil)
	{
		g.comment("depth");
		zaddr = alloc_i(); zval = alloc_i(); zword = alloc_i(); zstored = alloc_i();
		const regmark m = g.mark();
		const int xb = alloc_i();
		g.alui(op::SHL, xb, ix, (rs.z_bytes == 2) ? 1 : 2);
		const int pitch = istate(offsetof(raster_state, z_pitch), puml::SZ_U32);
		surface(zaddr, xb, iy, pitch, rs.z_tiled && tile_pitch_ok(rs.z_pitch), offsetof(raster_state, z_swap));
		const int zb = istate(offsetof(raster_state, z_base), puml::SZ_U32);
		g.alu(op::ADD, zaddr, zb, opnd::i(zaddr));

		depth(zval);
		if (rs.z_width != 2)
			g.alui(op::SHR, zval, zval, (rs.z_width == 0) ? 16 : 8);

		const int a = alloc_i();
		g.alui(op::AND, a, zaddr, (rs.z_bytes == 2) ? ~1U : ~3U);
		g.ld(zword, RGN_VRAM, a, 0, (rs.z_bytes == 2) ? puml::SZ_U16 : puml::SZ_U32);
		g.alui(op::AND, zstored, zword, rs.z_max);
		g.release(m);

		if (rs.z_test)
			zpass = dtest(rs.z_func, zval, opnd::i(zstored));      // lives to the end
		if (!rs.stencil)
			kill_unless(zpass, ix);
	}

	// colour
	g.comment("colour");
	int vpx;
	// level_plane::at() of four planes
	auto channels = [&] (int dst, int vrow, int vdx) {
		const regmark m = g.mark();
		const int t = alloc_v();
		g.vop(op::MUL, t, vdx, opnd::v(vpx));
		g.vop(op::ADD, t, vrow, opnd::v(t));
		g.vop(op::SHR, t, t, opnd::imm(level_plane::SHIFT));
		g.vop(op::SUB, dst, t, opnd::imm(level_plane::BIAS));
		g.vop(op::MAXS, dst, dst, opnd::imm(0));
		g.vop(op::MINS, dst, dst, opnd::imm(255));
		g.release(m);
	};
	const int col = alloc_v();
	{
		const regmark m = g.mark();
		vpx = alloc_v();
		g.vsplat(vpx, ix);
		channels(col, crow, cdx);
		g.release(m);
	}

	// w = weight ? (weight + 1) : 0
	auto weigh = [&g] (int dst, int src) {
		const regmark m = g.mark();
		const int t = g.alloc_v();
		g.vop(op::MINU, t, src, opnd::imm(1));
		g.vop(op::ADD, dst, src, opnd::v(t));
		g.release(m);
	};
	// mix(a, b, weight), before the shift plus round; dst may be any of them
	auto vmix = [&g, &weigh] (int dst, int a, int b, int weight, int round) {
		const regmark m = g.mark();
		const int w = g.alloc_v(), t = g.alloc_v();
		weigh(w, weight);
		g.vop(op::SUB, t, a, opnd::v(b));
		g.vop(op::MUL, t, t, opnd::v(w));
		if (round)
			g.vop(op::ADD, t, t, opnd::imm(round));
		g.vop(op::SAR, t, t, opnd::imm(8));
		g.vop(op::ADD, dst, b, opnd::v(t));
		g.release(m);
	};

	// combine(): c becomes the result.  Colour and alpha are worked out together where they
	// have the same function.
	auto combine_block = [&] (u32 cntl, bool first, int t, int input, int c) {
		const regmark mc = g.mark();
		const int fn = cntl & 0xf, cfac = BIT(cntl, 4, 4), ifac = BIT(cntl, 10, 4);
		const int afn = BIT(cntl, 14, 4), afac = BIT(cntl, 18, 4), iafac = BIT(cntl, 25, 3);
		const bool uses_f = (fn != 0) && (fn != 2), uses_x = fn > 1;
		const bool uses_fa = (afn != 0) && (afn != 2), uses_xa = afn > 1;

		int k = -1;
		if ((uses_x && ((ifac == 2) || (ifac == 3))) || (fn == 10) || (fn == 15) || (uses_xa && (iafac == 1)))
			k = vstate(offsetof(raster_state, const_color));

		// A colour operand and alpha's in its lane.  negate: 1 - v.
		auto operand = [&] (int src, bool splat, bool negate, int asrc, bool anegate, bool used, bool aused) {
			// src and asrc are vectors, or -1 for 0
			if (!used && !aused)
				return -1;
			if (!used)
			{
				src = asrc;
				splat = false;
				negate = anegate;
			}
			if (!used || ((asrc == src) && (anegate == negate)))
				aused = false;      // it comes with the rest
			if (!aused && !splat && !negate && (src >= 0))
				return src;

			const int dst = alloc_v();
			if (src < 0)
				g.vldi(dst, 0);
			else
			{
				if (splat)
					g.vsplat_lane(dst, src, 0);
				if (negate)
					g.vop(op::XOR, dst, splat ? dst : src, opnd::imm(255));
				else if (!splat)
					g.vmov(dst, src);
			}
			if (aused)
			{
				const regmark m = g.mark();
				const int a = alloc_i();
				if (asrc < 0)
					g.ldi(a, 0);
				else
				{
					g.vextract(a, asrc, 0);
					if (anegate)
						g.alui(op::XOR, a, a, 255);
				}
				g.vinsert(dst, 0, a);
				g.release(m);
			}
			return dst;
		};

		int f = -1, x = -1;
		if (uses_f || uses_fa)
		{
			const bool some = (cfac >= 4) && (cfac <= 7), asome = (afac == 6) || (afac == 7);
			f = operand((some || !first) ? t : -1, some && (cfac >= 6), some && (cfac & 1), (asome || !first) ? t : -1, asome && (afac & 1), uses_f, uses_fa);
		}
		if (uses_x || uses_xa)
		{
			int src = -1;
			switch (ifac)
			{
			case 2: case 3: src = k; break;
			case 4: case 5: src = input; break;
			case 8: case 9: src = first ? -1 : c; break;
			}
			const int asrc = (iafac == 1) ? k : (iafac == 2) ? input : ((iafac == 4) && !first) ? c : -1;
			x = operand(src, BIT(ifac, 0) && (src >= 0), false, asrc, false, uses_x, uses_xa);
		}

		auto splat = [&] (int src) { const int v = alloc_v(); g.vsplat_lane(v, src, 0); return v; };
		auto apply = [&] (int dst, int mode, bool alpha) {
			const regmark m = g.mark();
			switch (mode)
			{
			case 0:
				if (first && (dst != t))
					g.vmov(dst, t);
				else if (!first && (dst != c))
					g.vmov(dst, c);
				break;
			case 1: g.vmov(dst, f); break;
			case 2: g.vmov(dst, x); break;
			case 3: case 4: case 5:
			{
				// f * (x + 1); dst may be f
				const int v = alloc_v();
				g.vop(op::ADD, v, x, opnd::imm(1));
				g.vop(op::MUL, v, v, opnd::v(f));
				g.vop(op::SHR, dst, v, opnd::imm(11 - mode));
				if (mode != 3)
					g.vop(op::MINU, dst, dst, opnd::imm(255));
				break;
			}
			case 6:
				g.vop(op::ADD, dst, f, opnd::v(x));
				g.vop(op::MINU, dst, dst, opnd::imm(255));
				break;
			case 7: case 14:
				g.vop(op::ADD, dst, f, opnd::v(x));
				g.vop(op::SUB, dst, dst, opnd::imm(128));
				if (mode == 14)
					g.vop(op::SHL, dst, dst, opnd::imm(1));
				g.vop(op::MAXS, dst, dst, opnd::imm(0));
				g.vop(op::MINS, dst, dst, opnd::imm(255));
				break;
			case 11: case 13:
				if (!alpha)
				{
					// the weight without its lowest bit, 256 at the top
					const int h = alloc_i(), p = g.alloc_p(), v = alloc_v();
					g.vextract(h, t, 0);
					if (mode == 11)
						g.alui(op::XOR, h, h, 255);
					g.cmp(puml::C_GEU, p, h, opnd::imm(254));
					g.alui(op::AND, h, h, ~1U);
					g.sel(h, p, opnd::imm(256), opnd::i(h));
					g.vsplat(v, h);
					g.vop(op::MUL, v, v, opnd::v(x));
					g.vop(op::ADD, v, v, opnd::imm(128));
					g.vop(op::SHR, v, v, opnd::imm(8));
					g.vop(op::ADD, dst, f, opnd::v(v));
					g.vop(op::MINU, dst, dst, opnd::imm(255));
					break;
				}
				[[fallthrough]];
			default:
				if (alpha)
					vmix(dst, f, x, x, 0);
				else
				{
					const int w = (mode == 8) ? splat(input) : (mode == 9) ? splat(t) : (mode == 10) ? splat(k)
							: (mode == 12) ? splat(first ? t : c) : k;
					vmix(dst, f, x, w, 128);
				}
				break;
			}
			g.release(m);
		};

		if ((fn == afn) && ((fn < 8) || (fn == 14)))
			apply(c, fn, false);
		else
		{
			// alpha first, kept in an I register; the colour then replaces c
			const int va = alloc_v(), a = alloc_i(), res = alloc_v();
			if (afn)
			{
				apply(va, afn, true);
				g.vextract(a, va, 0);
			}
			else
				g.vextract(a, first ? t : c, 0);
			if (fn)
			{
				apply(res, fn, false);
				g.vmov(c, res);
			}
			else
				apply(c, 0, false);
			g.vinsert(c, 0, a);
		}
		g.release(mc);
	};

	if (rs.textured)
	{
		const bool persp = rs.perspective;
		const regmark mt = g.mark();
		const int input = alloc_v();
		g.vmov(input, col);
		for (int unit = 0; unit < 2; unit++)
		{
			const texunit &tu = rs.tex[unit];
			if (!tu.enabled)
				continue;
			g.comment(util::string_format("texture unit %d, combine %08x", unit, tu.combine));
			const regmark mu = g.mark();
			const int texel = alloc_i(), drawn = alloc_i();
			const bool key = !unit && rs.key.on();
			const int sp = tu.sec_st ? PL_S1 : PL_S0, tp = tu.sec_st ? PL_T1 : PL_T0;
			const bool lod = tu.need_lod;
			{
				const regmark m = g.mark();
				const int s = alloc_f(), t = alloc_f(), q = alloc_f(), n = alloc_f();
				{
					// coord_plane::at()
					auto coord = [&] (int dst, int pl) {
						const regmark mc = g.mark();
						const int d = alloc_i();
						g.ld(d, RGN_TRI, -1, u32(offsetof(puml_tri, coord_dx) + 4 * pl), puml::SZ_U32);
						g.alu(op::MUL, d, d, opnd::i(ix));
						g.ld(dst, RGN_TRI, -1, u32(offsetof(puml_tri, coord_row) + 4 * pl), puml::SZ_U32);
						g.alu(op::ADD, dst, dst, opnd::i(d));
						g.release(mc);
					};
					const regmark mq = g.mark();
					const int iq = alloc_i(), power = alloc_f();
					if (persp)
					{
						// coord_plane::reciprocal()
						const regmark mr = g.mark();
						const int qi = alloc_i(), e = alloc_i(), place = alloc_i(), fall = alloc_i(), even = alloc_i();
						coord(qi, PL_Q);
						g.emit(op::CLZ, puml::type::I32, opnd::i(e), opnd::i(qi));
						g.alu(op::SHL, qi, qi, opnd::i(e));
						g.alui(op::ADD, e, e, 127 - (32 - coord_plane::BITS));
						g.alui(op::SHL, e, e, 23);
						g.emit(op::BITCAST, puml::type::F32, opnd::f(power), opnd::i(e));
						g.alui(op::SHR, e, qi, 23);
						g.alui(op::SHL, e, e, 3);           // the region's mask drops the leading one
						g.alui(op::SHR, place, qi, 13);
						g.alui(op::AND, place, place, 0x3ff);
						g.ld(iq, RGN_RECIPROCAL, e, 0, puml::SZ_U32);
						g.ld(fall, RGN_RECIPROCAL, e, 4, puml::SZ_U32);
						g.alui(op::AND, even, fall, 1);
						g.alu(op::MAXU, place, place, opnd::i(even));
						g.alui(op::SHR, fall, fall, 1);
						g.alu(op::MUL, fall, fall, opnd::i(place));
						g.alu(op::SUB, iq, iq, opnd::i(fall));
						g.alui(op::SHR, iq, iq, 10);
						g.release(mr);
					}
					else
					{
						g.ldi(iq, 1 << 18);
						g.fldi(power, 1.0f);
					}
					// coord_plane::divided()
					auto divided = [&] (int dst, int pl) {
						const regmark mc = g.mark();
						const int v = alloc_i(), sign = alloc_i(), scale = alloc_f();
						coord(v, pl);
						g.alui(op::SAR, sign, v, 31);
						g.alui(op::SAR, v, v, coord_plane::SPARE);
						g.alu(op::XOR, v, v, opnd::i(sign));
						g.alu(op::MUL, v, v, opnd::i(iq), puml::type::I64);
						g.alui(op::SHR, v, v, 18, puml::type::I64);
						g.alu(op::XOR, v, v, opnd::i(sign));
						g.itof(dst, v, puml::CV_S32);
						g.fld(scale, RGN_TRI, -1, u32(offsetof(puml_tri, coord_scale) + 4 * pl));
						g.fop(op::FMUL, dst, dst, scale);
						g.fop(op::FMUL, dst, dst, power);
						g.release(mc);
					};
					divided(s, sp);
					divided(t, tp);
					g.release(mq);
				}
				if (lod)
					plane(q, PL_Q);
				if (lod)
				{
					// for texture_lod(): the largest |dS Q - S dQ|, across and down, in texels, or the same of T
					const int lsp = unit ? sp : PL_S0, ltp = unit ? tp : PL_T0;
					const regmark m2 = g.mark();
					const int d = alloc_f();
					auto change = [&] (int dst, int pl, size_t size) {
						const regmark m3 = g.mark();
						const int value = alloc_f(), dq = alloc_f(), other = alloc_f();
						plane(value, pl);
						const size_t tables[2] = { offsetof(puml_tri, dx), offsetof(puml_tri, dy) };
						const int out[2] = { dst, other };
						for (int i = 0; i < 2; i++)
						{
							g.fld(out[i], RGN_TRI, -1, u32(tables[i] + 4 * pl));
							g.fop(op::FMUL, out[i], out[i], q);
							g.fld(dq, RGN_TRI, -1, u32(tables[i] + 4 * PL_Q));
							g.fop(op::FMUL, dq, value, dq);
							g.fop(op::FSUB, out[i], out[i], dq);
							g.fop1(op::FABS, out[i], out[i]);
						}
						g.fop(op::FMAX, dst, dst, other);
						g.fld(dq, RGN_TRI, -1, u32(size));
						g.fop(op::FMUL, dst, dst, dq);
						g.release(m3);
					};
					change(n, lsp, offsetof(puml_tri, tex_w) + 4 * unit);
					change(d, ltp, offsetof(puml_tri, tex_h) + 4 * unit);
					g.fop(op::FMAX, n, n, d);
					g.release(m2);
				}
				puml::call_info regs;
				regs.read_i = 0;
				regs.read_f = (1U << s) | (1U << t) | (lod ? ((1U << n) | (1U << q)) : 0);
				regs.write_i = (1U << texel) | (1U << drawn);
				regs.write_f = 0;

				// One level, read straight from VRAM, as sample_level() does for 16-bit
				// textures there; other textures, or this one outside VRAM, use the helper.
				const int fmt = tu.fmt & 15;
				// Keys are left to the helper too.
				const bool inline_fetch = PUML_TEXTURE && !lod && !key && ((fmt == 3) || (fmt == 4) || (fmt == 15));
				if (inline_fetch)
				{
					const regmark mf = g.mark();
					const int pd = g.alloc_p(), df = alloc_i();
					g.ld(df, RGN_TRI, -1, u32(offsetof(puml_tri, tex_direct) + 4 * unit), puml::SZ_U32);
					g.cmp(puml::C_NE, pd, df, opnd::imm(0));
					g.if_(pd);
					g.comment(util::string_format("unit %d: fetch and %s inline", unit, tu.linear_mag ? "filter" : "point sample"));
					puml_fetch_texture(g, unit, tu, s, t, texel, fzero, fone);
					g.else_();
					g.call(tex_helper, tex_param(unit, lod, key, s, t, n, q, texel, drawn), regs);
					g.endif();
					g.release(mf);
				}
				else
					g.call(tex_helper, tex_param(unit, lod, key, s, t, n, q, texel, drawn), regs);
				g.release(m);
			}
			const int vt = alloc_v();
			{
				if (key)
				{
					g.comment("texel key");
					const regmark mk = g.mark();
					const int p = g.alloc_p();
					g.cmp(puml::C_EQ, p, drawn, opnd::imm(0));
					g.kill(p);
					g.release(mk);
				}

				const regmark m2 = g.mark();
				const int am = istate(offsetof(raster_state, tex_amask), puml::SZ_U32);
				g.alu(op::OR, texel, texel, opnd::i(am));
				g.cunpack(vt, texel);
				g.release(m2);
			}
			combine_block(tu.combine, !unit, vt, input, col);
			g.release(mu);
		}
		if (rs.light_fn | rs.light_alpha_fn)
		{
			g.comment("texture lighting");
			combine_block(LIGHT_COMBINE | rs.light_fn | (u32(rs.light_alpha_fn) << 14), true, col, input, col);
		}
		g.release(mt);
	}

	if (rs.specular)
	{
		g.comment("specular");
		const regmark m = g.mark();
		const int s = alloc_v();
		vpx = alloc_v();
		g.vsplat(vpx, ix);
		channels(s, srow, sdx);
		g.vop(op::ADD, col, col, opnd::v(s));
		g.release(m);
	}

	if (rs.fog)
	{
		g.comment("fog");
		const regmark m = g.mark();
		const int f = alloc_i(), w = alloc_v(), full = alloc_i();
		{
			const regmark m2 = g.mark();
			if (rs.fog_table)
			{
				const int z = alloc_i();
				depth(z);
				puml::call_info regs;
				regs.read_i = 1U << z;
				regs.read_f = 0;
				regs.write_i = 1U << f;
				regs.write_f = 0;
				g.call(fog_helper, u64(z) | (u64(f) << 8), regs);
			}
			else
			{
				// level_plane::at()
				const int d = alloc_i();
				g.ld(d, RGN_TRI, -1, u32(offsetof(puml_tri, level_dx) + 4 * PL_SF), puml::SZ_U32);
				g.alu(op::MUL, d, d, opnd::i(ix));
				g.ld(f, RGN_TRI, -1, u32(offsetof(puml_tri, level_row) + 4 * PL_SF), puml::SZ_U32);
				g.alu(op::ADD, f, f, opnd::i(d));
				g.alui(op::SHR, f, f, level_plane::SHIFT);
				g.alui(op::SUB, f, f, level_plane::BIAS);
				g.alui(op::MAXS, f, f, 0);
				g.alui(op::MINS, f, f, 255);
			}
			g.release(m2);
		}
		g.vsplat(w, f);
		g.ldi(full, 255);
		g.vinsert(w, 0, full);      // alpha stays as it is
		vmix(col, col, vstate(offsetof(raster_state, fog_color)), w, 0);
		g.release(m);
	}
	if (rs.specular)
		g.vop(op::MINS, col, col, opnd::imm(255));

	if (rs.alpha_test)
	{
		g.comment("alpha test");
		const regmark m = g.mark();
		const int v = alloc_i();
		g.vextract(v, col, 0);
		const int ref = istate(offsetof(raster_state, alpha_ref), puml::SZ_U32);
		kill_unless(dtest(rs.alpha_func, v, opnd::i(ref)), ix);
		g.release(m);
	}

	g.order();

	if (rs.stencil)
	{
		g.comment("stencil");
		const regmark m = g.mark();
		const int value = alloc_i();
		g.alui(op::SHR, value, zword, 24);
		const int ref = istate(offsetof(raster_state, sten_ref), puml::SZ_U8);
		const int msk = istate(offsetof(raster_state, sten_mask), puml::SZ_U8);
		const int a = alloc_i(), bb = alloc_i();
		g.alu(op::AND, a, ref, opnd::i(msk));
		g.alu(op::AND, bb, value, opnd::i(msk));
		const pred spass = dtest(rs.sten_func, a, opnd::i(bb));

		// stencil_op for each of the three operations
		auto sop = [&] (int dst, int opn) {
			const regmark m2 = g.mark();
			switch (opn & 7)
			{
			case 1: g.ldi(dst, 0); break;
			case 2: g.mov(dst, ref); break;
			case 3: g.alui(op::ADD, dst, value, 1); g.alui(op::MINU, dst, dst, 0xff); break;
			case 4: g.alui(op::MAXU, dst, value, 1); g.alui(op::SUB, dst, dst, 1); break;
			case 5: g.alui(op::XOR, dst, value, 0xff); break;
			default: g.mov(dst, value); break;
			}
			g.release(m2);
		};
		const int rfail = alloc_i(), rpass = alloc_i(), rzfail = alloc_i(), res = alloc_i();
		sop(rfail, rs.sten_fail_op);
		sop(rpass, rs.sten_zpass_op);
		sop(rzfail, rs.sten_zfail_op);
		if (zpass.reg >= 0)
			g.sel(res, zpass.reg, opnd::i(rpass), opnd::i(rzfail));
		else
			g.mov(res, zpass.k ? rpass : rzfail);
		if (spass.reg >= 0)
			g.sel(res, spass.reg, opnd::i(res), opnd::i(rfail));
		else if (!spass.k)
			g.mov(res, rfail);

		// (result & wmask) | (value & ~wmask)
		const int wm = istate(offsetof(raster_state, sten_wmask), puml::SZ_U8);
		g.alu(op::AND, res, res, opnd::i(wm));
		g.alui(op::XOR, wm, wm, 0xff);
		g.alu(op::AND, a, value, opnd::i(wm));
		g.alu(op::OR, res, res, opnd::i(a));

		// zwrite = spass && zpass && z_write
		pred both = never;
		const int pb = g.alloc_p();
		if (spass.reg >= 0 && zpass.reg >= 0)
		{
			g.pop(op::PAND, pb, spass.reg, zpass.reg);
			both = pred{ pb, false };
		}
		else if (spass.reg >= 0)
			both = zpass.k ? spass : never;
		else if (zpass.reg >= 0)
			both = spass.k ? zpass : never;
		else
			both = pred{ -1, spass.k && zpass.k };

		const int low = alloc_i();
		if (rs.z_write && (both.reg >= 0))
			g.sel(low, both.reg, opnd::i(zval), opnd::i(zstored));
		else if (rs.z_write && both.k)
			g.mov(low, zval);
		else
			g.mov(low, zstored);
		g.alui(op::SHL, res, res, 24);
		g.alu(op::OR, res, res, opnd::i(low));
		g.alui(op::AND, a, zaddr, ~3U);
		g.st(RGN_VRAM, a, 0, res, puml::SZ_U32);
		kill_unless(both, ix);
		g.release(m);
	}

	if (rs.dst_bpp)
	{
		g.comment("destination");
		const int bpp = rs.dst_bpp;
		const bool partial = rs.write_mask != ~0U;
		const bool tiled = rs.dst_tiled && tile_pitch_ok(rs.dst_pitch);
		const regmark m = g.mark();

		// byte addresses: one, or three for 24-bit pixels, which can straddle a tile column
		int caddr[3] = { -1, -1, -1 };
		for (int k = 0; k < ((bpp == 3) ? 3 : 1); k++)
			caddr[k] = alloc_i();
		{
			const regmark m2 = g.mark();
			const int pitch = istate(offsetof(raster_state, dst_pitch), puml::SZ_U32);
			const int base = istate(offsetof(raster_state, dst_base), puml::SZ_U32);
			const int xb = alloc_i(), xk = alloc_i();
			if (bpp == 3)
				g.alui(op::MUL, xb, ix, 3);
			else
				g.alui(op::SHL, xb, ix, (bpp == 4) ? 2 : (bpp == 2) ? 1 : 0);
			for (int k = 0; k < ((bpp == 3) ? 3 : 1); k++)
			{
				if (k)
					g.alui(op::ADD, xk, xb, k);
				surface(caddr[k], k ? xk : xb, iy, pitch, tiled, offsetof(raster_state, dst_swap));
				g.alu(op::ADD, caddr[k], base, opnd::i(caddr[k]));
			}
			g.release(m2);
		}
		auto aligned = [&g, &alloc_i] (int a, int bytes) {
			const int r = alloc_i();
			g.alui(op::AND, r, a, (bytes == 2) ? ~1U : ~3U);
			return r;
		};

		int old = -1;
		if (rs.blend || partial)
		{
			old = alloc_i();
			switch (bpp)
			{
			case 1: g.ld(old, RGN_VRAM, caddr[0], 0, puml::SZ_U8); break;
			case 2: g.ld(old, RGN_VRAM, aligned(caddr[0], 2), 0, puml::SZ_U16); break;
			case 3:
			{
				const regmark m2 = g.mark();
				const int t = alloc_i();
				g.ld(old, RGN_VRAM, caddr[0], 0, puml::SZ_U8);
				for (int k = 1; k < 3; k++)
				{
					g.ld(t, RGN_VRAM, caddr[k], 0, puml::SZ_U8);
					g.alui(op::SHL, t, t, 8 * k);
					g.alu(op::OR, old, old, opnd::i(t));
				}
				g.release(m2);
				break;
			}
			default: g.ld(old, RGN_VRAM, aligned(caddr[0], 4), 0, puml::SZ_U32); break;
			}
		}

		if (rs.blend)
		{
			g.comment("blend");
			const regmark m2 = g.mark();
			const int d = alloc_v();
			{
				// the pixel as ARGB8888: every field's bits, repeated below
				const regmark m3 = g.mark();
				const int argb = alloc_i(), t = alloc_i();
				auto piece = [&] (int shift, u32 mask) {        // to the left if positive
					if (shift >= 0)
						g.alui(op::SHL, t, old, shift);
					else
						g.alui(op::SHR, t, old, -shift);
					g.alui(op::AND, t, t, mask);
					g.alu(op::OR, argb, argb, opnd::i(t));
				};
				g.ldi(argb, 0xff00'0000);
				switch (rs.dst_type & 15)
				{
				case 2: case 9:
					g.alui(op::AND, t, old, 0xff);
					g.alui(op::MUL, t, t, 0x01'0101);
					g.alu(op::OR, argb, argb, opnd::i(t));
					break;
				case 3:
				{
					const int p = g.alloc_p();
					g.tst(p, old, opnd::imm(0x8000));
					g.sel(argb, p, opnd::i(argb), opnd::imm(0));
					piece(9, 0xf8'0000); piece(4, 0x07'0000); piece(6, 0xf800); piece(1, 0x0700); piece(3, 0xf8); piece(-2, 0x07);
					break;
				}
				case 4: piece(8, 0xf8'0000); piece(3, 0x07'0000); piece(5, 0xfc00); piece(-1, 0x0300); piece(3, 0xf8); piece(-2, 0x07); break;
				case 5: piece(0, 0xff'ffff); break;
				case 7:
					piece(16, 0xe0'0000); piece(13, 0x1c'0000); piece(10, 0x03'0000);
					piece(11, 0xe000); piece(8, 0x1c00); piece(5, 0x0300);
					g.alui(op::AND, t, old, 3);
					g.alui(op::MUL, t, t, 0x55);
					g.alu(op::OR, argb, argb, opnd::i(t));
					break;
				case 15:
					g.ldi(argb, 0);
					piece(12, 0x0f00'0000); piece(8, 0x0f'0000); piece(4, 0x0f00); piece(0, 0x0f);
					g.alui(op::MUL, argb, argb, 0x11);
					break;
				default: g.mov(argb, old); break;
				}
				g.cunpack(d, argb);
				g.release(m3);
			}

			// blend_factors()
			auto factor = [&] (int mode) {
				const int src = (mode & 8) || (BIT(mode, 1, 2) == 3) ? d : col;     // 2-5 the source, 6-9 the destination
				if (mode == 2)
					return col;
				if (mode == 8)
					return d;
				const int f = alloc_v();
				switch (mode)
				{
				case 0: g.vldi(f, 0); break;
				case 3: case 9: g.vop(op::XOR, f, src, opnd::imm(255)); break;
				case 4: case 6: g.vsplat_lane(f, src, 0); break;
				case 5: case 7: g.vsplat_lane(f, src, 0); g.vop(op::XOR, f, f, opnd::imm(255)); break;
				case 10:
				{
					const regmark m3 = g.mark();
					const int a = alloc_i(), b2 = alloc_i();
					g.vextract(a, col, 0);
					g.vextract(b2, d, 0);
					g.alui(op::XOR, b2, b2, 255);
					g.alu(op::MINU, a, a, opnd::i(b2));
					g.vsplat(f, a);
					g.ldi(a, 255);
					g.vinsert(f, 0, a);
					g.release(m3);
					break;
				}
				default: g.vldi(f, 255); break;
				}
				return f;
			};
			const int how = rs.blend_how, sf = rs.blend_src, df = rs.blend_dst;
			if (!(how & 2) && blend_by_one(sf, df))
				vmix(col, col, d, factor(sf), 0);       // stays within 0 to 255
			else
			{
				// multiply(v, factor), which is v for 1 and 0 for 0
				auto product = [&] (int v, int mode) {
					if ((mode == 1) || (mode > 10))
						return v;
					const int p = alloc_v(), f = factor(mode);
					if (!mode)
						return f;
					g.vop(op::ADD, p, f, opnd::imm(1));
					g.vop(op::MUL, p, p, opnd::v(v));
					g.vop(op::SHR, p, p, opnd::imm(8));
					return p;
				};
				const int s2 = product(col, sf), d2 = product(d, df);
				g.vop((how & 2) ? op::SUB : op::ADD, col, s2, opnd::v(d2));
				if (how & 1)
					g.vop(op::AND, col, col, opnd::imm(255));
				else if (how & 2)
					g.vop(op::MAXS, col, col, opnd::imm(0));
				else
					g.vop(op::MINU, col, col, opnd::imm(255));
			}
			g.release(m2);
		}

		// pack_pixel()
		g.comment("pack");
		const int dtype = rs.dst_type & 15;
		const int res = alloc_i(), t = alloc_i();
		if (rs.dither)
		{
			const regmark m2 = g.mark();
			const int s = alloc_v(), v = alloc_v(), a = alloc_i();
			if (dtype == 3)
				g.vextract(a, col, 0);
			g.vop(op::SHR, s, col, opnd::v(dtop));
			g.vop(op::ADD, s, s, opnd::imm(1));
			g.vop(op::MUL, s, s, opnd::v(dunit));
			g.vop(op::MUL, v, col, opnd::v(dmul));
			g.vop(op::ADD, s, s, opnd::v(v));
			g.vop(op::SUB, s, s, opnd::imm(1));
			g.vop(op::SAR, s, s, opnd::imm(4));
			if (rs.dither == DITHER_TABLE)
			{
				const int e = alloc_i(), x = alloc_i();
				g.ld(e, RGN_TRI, -1, u32(offsetof(puml_tri, dither_row)), puml::SZ_U32);
				g.alui(op::AND, x, ix, 3);
				g.alui(op::SHL, x, x, 2);
				g.alu(op::SHR, e, e, opnd::i(x));
				g.alui(op::AND, e, e, 15);
				g.vsplat(v, e);
				g.vop(op::ADD, s, s, opnd::v(v));
			}
			else
			{
				const int odd = g.alloc_p();
				g.tst(odd, ix, opnd::imm(1));
				g.vsel(v, odd, derr[1], derr[0]);
				g.vop(op::ADD, s, s, opnd::v(v));
				g.vop(op::AND, v, s, opnd::imm(15));
				g.vsel(derr[1], odd, v, derr[1]);
				g.vsel(derr[0], odd, derr[0], v);
			}
			g.vop(op::SHR, s, s, opnd::imm(4));
			g.cpack(t, s);
			auto field = [&] (int shift, u32 mask) {
				const regmark m3 = g.mark();
				const int u = alloc_i();
				g.alui(op::SHR, u, t, shift);
				g.alui(op::AND, u, u, mask);
				g.alu(op::OR, res, res, opnd::i(u));
				g.release(m3);
			};
			switch (dtype)
			{
			case 3:
				g.alui(op::SHR, a, a, 7);
				g.alui(op::SHL, res, a, 15);
				field(6, 0x7c00); field(3, 0x03e0); field(0, 0x001f);
				break;
			case 4: g.ldi(res, 0); field(5, 0xf800); field(3, 0x07e0); field(0, 0x001f); break;
			default: g.ldi(res, 0); field(11, 0xe0); field(6, 0x1c); field(0, 0x03); break;
			}
			g.release(m2);
		}
		else
		{
			if (rs.round_color)
			{
				const regmark m2 = g.mark();
				const int half = (dtype == 3) ? vconst(0, 4, 4, 4) : (dtype == 4) ? vconst(0, 4, 2, 4) : vconst(0, 16, 16, 32);
				g.vop(op::ADD, col, col, opnd::v(half));
				g.vop(op::MINU, col, col, opnd::imm(255));
				g.release(m2);
			}
			const regmark m2 = g.mark();
			const int argb = alloc_i();
			g.cpack(argb, col);
			auto field = [&] (int shift, u32 mask) {
				g.alui(op::SHR, t, argb, shift);
				g.alui(op::AND, t, t, mask);
				g.alu(op::OR, res, res, opnd::i(t));
			};
			g.ldi(res, 0);
			switch (dtype)
			{
			case 2: case 9: field(16, 0xff); break;
			case 3: field(16, 0x8000); field(9, 0x7c00); field(6, 0x03e0); field(3, 0x001f); break;
			case 4: field(8, 0xf800); field(5, 0x07e0); field(3, 0x001f); break;
			case 5: g.alui(op::AND, res, argb, 0xff'ffff); break;
			case 7: field(16, 0xe0); field(11, 0x1c); field(6, 0x03); break;
			case 15: field(16, 0xf000); field(12, 0x0f00); field(8, 0x00f0); field(4, 0x000f); break;
			default: g.mov(res, argb); break;
			}
			g.release(m2);
		}

		if (partial)
		{
			const int wm = istate(offsetof(raster_state, write_mask), puml::SZ_U32);
			g.alu(op::AND, res, res, opnd::i(wm));
			g.alui(op::XOR, wm, wm, ~0U);
			g.alu(op::AND, t, old, opnd::i(wm));
			g.alu(op::OR, res, res, opnd::i(t));
		}

		switch (bpp)
		{
		case 1: g.st(RGN_VRAM, caddr[0], 0, res, puml::SZ_U8); break;
		case 2: g.st(RGN_VRAM, aligned(caddr[0], 2), 0, res, puml::SZ_U16); break;
		case 3:
			g.st(RGN_VRAM, caddr[0], 0, res, puml::SZ_U8);
			for (int k = 1; k < 3; k++)
			{
				g.alui(op::SHR, t, res, 8 * k);
				g.st(RGN_VRAM, caddr[k], 0, t, puml::SZ_U8);
			}
			break;
		default: g.st(RGN_VRAM, aligned(caddr[0], 4), 0, res, puml::SZ_U32); break;
		}
		g.release(m);

		// depth write without stencil
		if (!rs.stencil && rs.z_write)
		{
			g.comment("depth write");
			const regmark m2 = g.mark();
			const int a = alloc_i(), v = alloc_i();
			if (rs.z_bytes == 2)
			{
				g.alui(op::AND, a, zaddr, ~1U);
				g.st(RGN_VRAM, a, 0, zval, puml::SZ_U16);
			}
			else
			{
				g.alui(op::AND, a, zaddr, ~3U);
				g.mov(v, zval);
				if (rs.z_width == 1)
				{
					g.alui(op::AND, v, zword, 0xff00'0000);
					g.alu(op::OR, v, v, opnd::i(zval));
				}
				g.st(RGN_VRAM, a, 0, v, puml::SZ_U32);
			}
			g.release(m2);
		}
	}

	if (g.overflow())
	{
		const puml::builder::regmark peak = g.peak();
		m_puml->log(util::string_format("PUML: block %s needs more registers than PUML has (I%d F%d P%d), drawing with C++\n", b.name, peak.i, peak.f, peak.p));
		return false;
	}
	return true;
}

// The compiled block for a state, compiling it if need be; nullptr draws with
// the C++ path.  Called on the emulation thread only.
const puml::compiled *renderer::puml_block(const raster_state &rs)
{
	if (!PUML_ENABLE || !m_puml || m_probing || (rs.rop != 0xcc))
		return nullptr;

	const std::string key = puml_key(rs);
	if (const puml::compiled *code = m_puml->find(key))
		return code;
	if (m_puml_refused.count(key))
		return nullptr;

	// a full cache is flushed once nothing that might use it is queued or rendering
	if (m_puml->full())
	{
		wait_for_render();
		m_puml->flush();
		m_puml_refused.clear();
		LOG("PUML: block cache flushed\n");
	}

	puml::block b;
	b.name = util::string_format("rage128_%u", u32(m_puml->statistics().compiled + m_puml->statistics().refused));
	const puml::compiled *code = puml_generate(rs, b) ? m_puml->add(key, std::move(b)) : nullptr;
	if (!code)
		m_puml_refused.insert(key);
	return code;
}

// Runs one pixel through the block and through the C++ path, keeps the C++
// result and records any difference in the bytes either may write.
void renderer::puml_verify_pixel(const puml::compiled &code, puml::ctx &pc, puml::frame &pf, const raster_state &rs,
		int x, int y, const std::function<void ()> &cpp)
{
	// what the pixel may write: its colour bytes and the depth/stencil word
	u32 addr[8];
	int count = 0;
	if (rs.dst_bpp)
	{
		const u32 xb = u32(x) * rs.dst_bpp;
		for (int k = 0; k < rs.dst_bpp; k++)
			addr[count++] = (rs.dst_base + surface_offset(rs.dst_base, xb + k, u32(y), rs.dst_pitch, rs.dst_tiled)) & m_vram_mask;
	}
	if (rs.z_test || rs.stencil)
	{
		const u32 z = ((rs.z_base + surface_offset(rs.z_base, u32(x) * rs.z_bytes, u32(y), rs.z_pitch, rs.z_tiled)) & m_vram_mask) & ~3U;
		for (int k = 0; k < 4; k++)
			addr[count++] = (z + k) & m_vram_mask;
	}
	u8 before[8], jit[8], ref[8];
	for (int n = 0; n < count; n++)
		before[n] = m_vram[addr[n]];

	pc.x0 = x;
	pc.x1 = x + 1;
	code.run(pc, pf);
	// (the colour and depth bytes may overlap, so read everything before restoring)
	for (int n = 0; n < count; n++)
		jit[n] = m_vram[addr[n]];
	for (int n = count - 1; n >= 0; n--)
		m_vram[addr[n]] = before[n];
	cpp();
	for (int n = 0; n < count; n++)
		ref[n] = m_vram[addr[n]];

	if (std::memcmp(jit, ref, count))
	{
		const u32 seen = m_puml_mismatches.fetch_add(1, std::memory_order_relaxed);
		if (seen < PUML_VERIFY_LOG_LIMIT)
		{
			std::string text = util::string_format("PUML verify: %s mismatch at %d,%d:", code.backend_name, x, y);
			for (int n = 0; n < count; n++)
				text += util::string_format(" %06x:%02x/%02x", addr[n], jit[n], ref[n]);
			std::lock_guard<std::mutex> lock(m_probe_lock);
			m_puml_verify_log.push_back(std::move(text));
		}
	}
}

// PUML_VERIFY findings from the render threads, logged on the emulation thread
void renderer::puml_flush_log()
{
	std::vector<std::string> lines;
	{
		std::lock_guard<std::mutex> lock(m_probe_lock);
		lines.swap(m_puml_verify_log);
	}
	for (const std::string &l : lines)
		m_device.logerror("%s\n", l);
}

} // namespace rage128
