// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    pumlbearm64.cpp

    PUML arm64 backend, using asmjit.

    Register map (static per block, as in UML's arm64 backend, but chosen
    by use: the PUML registers used most in the pixel loop get these first):
        x19-x23, x28    six I registers
        d8-d15          eight F registers
        w27             P0-P15, one bit each
        x24             frame pointer
        x25             context pointer
        w26             current X
        x3-x6           base pointers of the four regions the block uses
                        most (pixel-loop accesses count most), w7 the mask
                        of the masked region it indexes most
        x9-x12, x16     scratch (x16 also holds helper addresses)
        v16-v19         scratch
        x0-x2, x8, x13-x15, x17     eight more I registers (caller-saved)
        v0-v7, v20-v31              twenty more F registers (caller-saved),
                                    less the ones given to V registers
        v24-v31         up to eight V registers, the most used first, when
                        the block uses any (caller-saved, all 128 bits)
    The rest live in the frame.  A helper call spills the mapped registers
    the helper reads, the caller-saved ones the block uses and the mapped V
    registers, and reloads the ones it writes, those caller-saved ones, the
    V registers and the region pointers.  On entry the frame supplies only
    the registers a call may read before writing them, and on return only
    those go back to it (PUML_ARM64_FULL_FRAME=1 loads and stores them all,
    as the C backend leaves them, for harnesses that compare frames).
    Compares keep their flags for the SELs, KILLs and KILLIFs that follow
    them directly, and skip storing the predicate bit when nothing else reads
    it.  KILLIF's counting sits after the function's return, so a pixel that
    passes the test pays only for the branch.

***************************************************************************/

#include "emu.h"
#include "puml.h"

#if !defined(MAME_NOASM) && (defined(__aarch64__) || defined(_M_ARM64))

#include "asmjit/asmjit/a64.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <vector>
#include <cstdio>


namespace puml {

namespace {

using namespace asmjit;

// 1: every mapped register is loaded from the frame on entry and stored on return
#ifndef PUML_ARM64_FULL_FRAME
#define PUML_ARM64_FULL_FRAME 0
#endif

const a64::Gp REG_FRAME = a64::x24;
const a64::Gp REG_CTX = a64::x25;
const a64::Gp REG_X = a64::w26;
const a64::Gp REG_PRED = a64::w27;
const a64::Gp REG_MASK0 = a64::w7;
constexpr u32 REG_BASE0 = 3;        // x3-x6

constexpr u32 CALLEE_I[] = { 19, 20, 21, 22, 23, 28 };
constexpr u32 CALLER_I[] = { 0, 1, 2, 8, 13, 14, 15, 17 };
constexpr u32 CALLEE_F[] = { 8, 9, 10, 11, 12, 13, 14, 15 };
constexpr u32 CALLER_F[] = { 0, 1, 2, 3, 4, 5, 6, 7, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };

constexpr u32 frame_i(int n) { return u32(offsetof(frame, i) + 8 * n); }
constexpr u32 frame_f(int n) { return u32(offsetof(frame, f) + 8 * n); }
constexpr u32 frame_v(int n) { return u32(offsetof(frame, v) + 16 * n); }
constexpr int MAX_VMAP = 8;         // V registers that get host registers, taken from the end of CALLER_F
static_assert((offsetof(frame, v) % 16) == 0, "V registers must be 16-byte aligned in the frame");
constexpr u32 frame_p(int n) { return u32(offsetof(frame, p) + n); }
constexpr u32 frame_x() { return u32(offsetof(frame, x)); }
constexpr u32 ctx_base(int n) { return u32(offsetof(ctx, base) + sizeof(u8 *) * n); }
constexpr u32 ctx_mask(int n) { return u32(offsetof(ctx, mask) + 4 * n); }

bool wide(type t) { return (t == type::I64) || (t == type::F64); }

class error_recorder : public ErrorHandler
{
public:
	std::string message;
	virtual void handle_error(Error err, const char *msg, BaseEmitter *origin) override
	{
		if (message.empty())
			message = msg ? msg : "asmjit error";
	}
};


class a64_compiled : public compiled
{
public:
	using entry_fn = void (*)(const ctx *, frame *);

	a64_compiled(JitRuntime &rt, entry_fn fn) : m_rt(rt), m_fn(fn) { backend_name = "arm64 backend"; }
	virtual ~a64_compiled() override { m_rt.release(m_fn); }
	virtual void run(const ctx &c, frame &f) const override { m_fn(&c, &f); }

private:
	JitRuntime &m_rt;
	entry_fn m_fn;
};


class emitter
{
public:
	emitter(a64::Assembler &a, const block &b);

	void generate();

private:
	struct if_labels { Label lfalse, lend; bool had_else; };

	static a64::Gp gp(u32 id, bool w64) { return w64 ? a64::x(id) : a64::w(id); }
	static a64::Vec fp(u32 id, bool w64) { return w64 ? a64::d(id) : a64::s(id); }

	// registers
	bool native_i(int n) const { return m_imap[n] >= 0; }
	bool native_f(int n) const { return m_fmap[n] >= 0; }
	void load_imm(const a64::Gp &r, u64 v);
	a64::Gp isrc(const opnd &o, bool w64, u32 scratch);
	a64::Gp idst(const opnd &o, bool w64, u32 scratch) { return native_i(o.index) ? gp(m_imap[o.index], w64) : gp(scratch, w64); }
	void iwrite(const opnd &o, const a64::Gp &r) { if (!native_i(o.index)) a.str(r.x(), a64::Mem(REG_FRAME, frame_i(m_islot[o.index]))); }
	a64::Vec fsrc(const opnd &o, bool w64, u32 scratch);
	a64::Vec fdst(const opnd &o, bool w64, u32 scratch) { return native_f(o.index) ? fp(m_fmap[o.index], w64) : fp(scratch, w64); }
	void fwrite(const opnd &o, const a64::Vec &r) { if (!native_f(o.index)) a.str(r, a64::Mem(REG_FRAME, frame_f(m_fslot[o.index]))); }
	bool native_v(int n) const { return m_vmap[n] >= 0; }
	a64::Vec vsrc(const opnd &o, u32 scratch);
	a64::Vec vdst(const opnd &o, u32 scratch) { return a64::v(native_v(o.index) ? u32(m_vmap[o.index]) : scratch); }
	void vwrite(const opnd &o, const a64::Vec &r) { if (!native_v(o.index)) a.str(a64::q(r.id()), a64::Mem(REG_FRAME, frame_v(o.index))); }

	// predicates are bits of w27
	void pload(const opnd &o, const a64::Gp &w) { a.ubfx(w.w(), REG_PRED, o.index, 1); }
	void pstore(const opnd &o, const a64::Gp &w) { a.bfi(REG_PRED, w.w(), o.index, 1); }
	void ptest(const opnd &o) { a.tst(REG_PRED, u64(1) << o.index); }

	void spill(u32 imask, u32 fmask, u32 vmask);
	void reload(u32 imask, u32 fmask, u32 vmask);
	void load_regions();
	void find_live_in(const block &b);
	void split_live_ranges(const block &b);
	void emit_at(size_t n);
	bool keeps_flags(const inst &i) const;
	bool pred_needed(size_t n, int p) const;
	a64::Gp isrc_z(const opnd &o, bool w64, u32 scratch);

	void emit(const inst &i);
	void emit_memory(const inst &i);
	bool emit_vector(const inst &i);

	a64::Assembler &a;
	static constexpr int MAX_RANGES = 256;  // live ranges per register class
	block m_rb;                         // the block, with I and F registers renamed to live ranges
	const block &m_block;
	int m_imap[MAX_RANGES], m_fmap[MAX_RANGES], m_vmap[REG_V];
	u8 m_islot[MAX_RANGES], m_fslot[MAX_RANGES];    // a live range's frame slot (its original register)
	s32 m_ilo[MAX_RANGES], m_ihi[MAX_RANGES], m_flo[MAX_RANGES], m_fhi[MAX_RANGES];     // instruction intervals
	bool m_shared = false;              // host registers shared by live ranges that don't overlap
	u32 m_save_i, m_save_f;             // mapped to caller-saved registers and used
	u32 m_save_v;                       // mapped V registers (all caller-saved)
	int m_rslot[MAX_REGIONS];           // x3-x6 slot holding a region's base, or -1
	int m_mask_region;                  // region whose mask is in w7, or -1
	u32 m_live_i, m_live_f, m_live_v, m_live_p;     // registers a call may read before writing them
	size_t m_index = 0;                 // instruction being emitted
	int m_flags_pred = -1;              // predicate the condition flags still hold, or -1
	a64::CondCode m_flags_cond = a64::CondCode::kEQ;
	std::vector<if_labels> m_ifs;
	Label m_next;
	struct kill_stub { Label label; int region; u32 offset; };
	std::vector<kill_stub> m_kill_stubs;    // KILLIF's out-of-line counting
	u32 m_pred_carried = 0;                 // predicates the pixel loop reads before writing them
};


emitter::emitter(a64::Assembler &a, const block &b) : a(a), m_rb(b), m_block(m_rb)
{
	// the frame's live-in registers come from the block as written; then each
	// register's unrelated values become live ranges of their own
	find_live_in(b);
	split_live_ranges(b);

	// The map is per block: the most-used live ranges get host registers,
	// callee-saved first, so a generator's numbering doesn't matter.  Uses in
	// the pixel loop count far more than those in the span prologue.
	u32 use_i[MAX_RANGES] = { }, use_f[MAX_RANGES] = { }, use_v[REG_V] = { };
	u32 use_r[MAX_REGIONS] = { }, use_m[MAX_REGIONS] = { };
	bool in_loop = false;
	for (const inst &i : m_block.code)
	{
		if (i.opcode == op::PIXEL)
			in_loop = true;
		const u32 weight = in_loop ? 16 : 1;
		auto note = [&] (const opnd &o) {
			if (o.kind == okind::IREG)
				use_i[o.index] += weight;
			else if (o.kind == okind::FREG)
				use_f[o.index] += weight;
			else if (o.kind == okind::VREG)
				use_v[o.index] += weight;
		};
		note(i.dst);
		for (const opnd &o : i.src)
			note(o);
		if ((i.opcode == op::LD) || (i.opcode == op::ST))
		{
			use_r[i.region] += weight;
			if (!i.src[0].is_none())
				use_m[i.region] += weight;
		}
	}

	// the four most used regions keep their bases in x3-x6, and the masked
	// region indexed most keeps its mask in w7
	for (int r = 0; r < MAX_REGIONS; r++)
		m_rslot[r] = -1;
	{
		std::vector<int> order;
		for (int r = 0; r < MAX_REGIONS; r++)
			if (m_block.regions[r].size && use_r[r])
				order.push_back(r);
		std::stable_sort(order.begin(), order.end(), [&use_r] (int x, int y) { return use_r[x] > use_r[y]; });
		for (size_t n = 0; (n < order.size()) && (n < 4); n++)
			m_rslot[order[n]] = int(n);
	}
	m_mask_region = -1;
	for (int r = 0; r < MAX_REGIONS; r++)
		if (use_m[r] && ((m_mask_region < 0) || (use_m[r] > use_m[m_mask_region])))
			m_mask_region = r;

	// V registers take host registers from the end of the caller-saved F
	// list, as many as the block uses (up to MAX_VMAP); F keeps the rest
	int vcount = 0;
	for (int n = 0; n < REG_V; n++)
		if (use_v[n])
			vcount++;
	vcount = std::min(vcount, MAX_VMAP);
	const size_t ncaller_f = std::size(CALLER_F) - vcount;
	// Most used first.  With shared registers (blocks without helper calls), a
	// host register takes every live range whose interval doesn't overlap the
	// ones it already holds; otherwise each gets one of its own.
	auto assign = [] (const u32 *use, int count, int *map, const s32 *lo, const s32 *hi, bool share, const u32 *callee, size_t ncallee, const u32 *caller, size_t ncaller) {
		std::vector<int> order;
		for (int n = 0; n < count; n++)
		{
			map[n] = -1;
			if (use[n])
				order.push_back(n);
		}
		std::stable_sort(order.begin(), order.end(), [use] (int x, int y) { return use[x] > use[y]; });
		std::vector<u32> hosts(callee, callee + ncallee);
		if (caller)
			hosts.insert(hosts.end(), caller, caller + ncaller);
		std::vector<std::vector<int>> held(hosts.size());
		for (int n : order)
			for (size_t h = 0; h < hosts.size(); h++)
			{
				bool free = held[h].empty();
				if (!free && share && lo)
				{
					free = true;
					for (int o : held[h])
						if (!((hi[o] < lo[n]) || (hi[n] < lo[o])))
							free = false;
				}
				if (free)
				{
					map[n] = int(hosts[h]);
					held[h].push_back(n);
					break;
				}
			}
	};
	assign(use_i, MAX_RANGES, m_imap, m_ilo, m_ihi, m_shared, CALLEE_I, std::size(CALLEE_I), CALLER_I, std::size(CALLER_I));
	assign(use_f, MAX_RANGES, m_fmap, m_flo, m_fhi, m_shared, CALLEE_F, std::size(CALLEE_F), CALLER_F, ncaller_f);
	assign(use_v, REG_V, m_vmap, nullptr, nullptr, false, CALLER_F + ncaller_f, vcount, nullptr, 0);
	m_save_v = 0;
	for (int n = 0; n < REG_V; n++)
		if (m_vmap[n] >= 0)
			m_save_v |= 1U << n;

	// caller-saved registers the block uses, which helper calls must preserve
	m_save_i = m_save_f = 0;
	auto note = [this] (const opnd &o) {
		if (o.index >= 32)
			return;         // live ranges only exist in blocks without helper calls
		if ((o.kind == okind::IREG) && (m_imap[o.index] >= 0) && (std::find(std::begin(CALLER_I), std::end(CALLER_I), u32(m_imap[o.index])) != std::end(CALLER_I)))
			m_save_i |= 1U << o.index;
		if ((o.kind == okind::FREG) && (m_fmap[o.index] >= 0) && (std::find(std::begin(CALLER_F), std::end(CALLER_F), u32(m_fmap[o.index])) != std::end(CALLER_F)))
			m_save_f |= 1U << o.index;
	};
	for (const inst &i : m_block.code)
	{
		note(i.dst);
		for (const opnd &o : i.src)
			note(o);
	}

	// predicates the pixel loop may read before it writes them at the top
	// level: they carry from one pixel to the next, so their bits are kept
	bool body = false;
	int depth = 0;
	u32 written = 0;
	for (const inst &i : m_block.code)
	{
		if (i.opcode == op::PIXEL)
		{
			body = true;
			continue;
		}
		if (!body)
			continue;
		for (const opnd &o : i.src)
			if ((o.kind == okind::PREG) && !BIT(written, o.index))
				m_pred_carried |= 1U << o.index;
		if (i.opcode == op::IF)
			depth++;
		if (i.opcode == op::ENDIF)
			depth--;
		if (!depth && info(i.opcode).dst && (i.dst.kind == okind::PREG))
			written |= 1U << i.dst.index;
	}
}

// Live ranges: the generators reuse register numbers for unrelated values,
// and a register's later values needn't share a host register (or a frame
// slot's traffic) with its earlier ones.  A write at the top level (not inside
// IF/ELSE) that doesn't read the register starts a new live range; writes
// inside IF/ELSE and read-modify-writes continue the current one.  Registers
// are kept whole when they are live on entry, read in the pixel loop before
// the loop writes them (loop-carried, or set by the span prologue), part of a
// CBILERP quad (consecutive numbers), or in a block with helper calls (which
// see registers by number).  Whole registers keep their numbers; new live
// ranges are numbered from 32 and use their register's frame slot.
void emitter::split_live_ranges(const block &b)
{
	for (int n = 0; n < MAX_RANGES; n++)
	{
		m_islot[n] = m_fslot[n] = u8(n & 31);
		m_ilo[n] = m_flo[n] = 0x7fffffff;
		m_ihi[n] = m_fhi[n] = -1;
	}
	const s32 count = s32(b.code.size());
	s32 pixel = count;
	bool call = false;
	for (s32 n = 0; n < count; n++)
	{
		if (b.code[n].opcode == op::PIXEL)
			pixel = n;
		if (b.code[n].opcode == op::CALL)
			call = true;
	}
	m_shared = !call && !PUML_ARM64_FULL_FRAME;

	// which registers stay whole
	u32 whole_i = m_live_i, whole_f = m_live_f;
	auto reads = [] (const inst &i, okind k, int r) {
		for (const opnd &o : i.src)
			if ((o.kind == k) && (o.index == r))
				return true;
		if ((i.opcode == op::CBILERP) && (k == okind::IREG) && (r >= i.src[0].index) && (r < i.src[0].index + 4))
			return true;
		return false;
	};
	for (s32 n = 0; n < count; n++)
		if (b.code[n].opcode == op::CBILERP)
			for (int k = 0; k < 4; k++)
				whole_i |= 1U << ((b.code[n].src[0].index + k) & 31);
	{
		u32 top_i = 0, top_f = 0;
		int depth = 0;
		for (s32 n = pixel + 1; n < count; n++)
		{
			const inst &i = b.code[n];
			for (int r = 0; r < 32; r++)
			{
				if (reads(i, okind::IREG, r) && !BIT(top_i, r)) whole_i |= 1U << r;
				if (reads(i, okind::FREG, r) && !BIT(top_f, r)) whole_f |= 1U << r;
			}
			if (i.opcode == op::IF) depth++;
			if (i.opcode == op::ENDIF) depth--;
			if (info(i.opcode).dst && !depth)
			{
				if (i.dst.kind == okind::IREG) top_i |= 1U << i.dst.index;
				if (i.dst.kind == okind::FREG) top_f |= 1U << i.dst.index;
			}
		}
	}
	if (!m_shared)
		whole_i = whole_f = ~0U;

	// rename
	int cur_i[32], cur_f[32];
	for (int r = 0; r < 32; r++)
	{
		cur_i[r] = BIT(whole_i, r) ? r : -1;
		cur_f[r] = BIT(whole_f, r) ? r : -1;
	}
	int next_i = 32, next_f = 32;
	int depth = 0;
	for (s32 n = 0; n < count; n++)
	{
		inst &i = m_rb.code[n];
		const inst &orig = b.code[n];
		auto touch = [&] (okind k, int id) {
			s32 *const lo = (k == okind::IREG) ? m_ilo : m_flo, *const hi = (k == okind::IREG) ? m_ihi : m_fhi;
			lo[id] = std::min(lo[id], n);
			hi[id] = std::max(hi[id], n);
		};
		auto fresh = [&] (okind k, int r) {
			int &next = (k == okind::IREG) ? next_i : next_f;
			if (next >= MAX_RANGES)
				return r;           // out of numbers: share the register's own (correct, just less free)
			(k == okind::IREG ? m_islot : m_fslot)[next] = u8(r);
			return next++;
		};
		for (int k = 0; k < 3; k++)
		{
			opnd &o = i.src[k];
			if ((o.kind != okind::IREG) && (o.kind != okind::FREG))
				continue;
			int *const cur = (o.kind == okind::IREG) ? cur_i : cur_f;
			if (cur[o.index] < 0)
				cur[o.index] = fresh(o.kind, o.index);
			const int id = cur[orig.src[k].index];
			o.index = u8(id);
			touch(o.kind, id);
		}
		if (orig.opcode == op::CBILERP)
			for (int k = 1; k < 4; k++)
				touch(okind::IREG, orig.src[0].index + k);
		if (info(orig.opcode).dst && ((orig.dst.kind == okind::IREG) || (orig.dst.kind == okind::FREG)))
		{
			const okind k = orig.dst.kind;
			const int r = orig.dst.index;
			int *const cur = (k == okind::IREG) ? cur_i : cur_f;
			const bool whole = BIT((k == okind::IREG) ? whole_i : whole_f, r);
			if (!whole && (!depth || (cur[r] < 0)) && !reads(orig, k, r))
				cur[r] = fresh(k, r);
			else if (cur[r] < 0)
				cur[r] = fresh(k, r);
			i.dst.index = u8(cur[r]);
			touch(k, cur[r]);
		}
		if (orig.opcode == op::IF) depth++;
		if (orig.opcode == op::ENDIF) depth--;
	}

	// whole registers used in the pixel loop are live around it, and live-in
	// ones from entry to return
	for (int id = 0; id < 32; id++)
	{
		auto extend = [&] (s32 *lo, s32 *hi, u32 live) {
			if (hi[id] < 0)
				return;
			if (hi[id] > pixel)
			{
				lo[id] = std::min(lo[id], pixel);
				hi[id] = count;
			}
			if (BIT(live, id))
			{
				lo[id] = -1;
				hi[id] = count;
			}
		};
		extend(m_ilo, m_ihi, m_live_i);
		extend(m_flo, m_fhi, m_live_f);
	}
}

// The registers a call may read before it has written them, which are the
// only ones whose values come from the frame on entry and must go back to it
// on return (a caller that reuses its frame sees the same values the C
// backend would leave there).  Everything else is scratch, so the entry
// loads and exit stores cover only these.  A linear walk is enough: IF/ELSE
// keep only what both paths write, the pixel loop starts from what the span
// prologue wrote, a KILL only skips the rest of the pixel, and a helper's
// writes are possible rather than certain.  PUML_ARM64_FULL_FRAME=1 keeps the
// old behaviour (every mapped register loaded and stored), for harnesses that
// compare whole frames against the C backend.
void emitter::find_live_in(const block &b)
{
	m_live_i = m_live_f = m_live_v = m_live_p = 0;
	if (PUML_ARM64_FULL_FRAME)
	{
		m_live_i = m_live_f = m_live_v = m_live_p = ~0U;
		return;
	}

	struct regset { u32 i = 0, f = 0, v = 0, p = 0; };
	regset written;
	struct branch { regset before, then; bool had_else; };
	std::vector<branch> stack;
	auto read = [&] (const opnd &o) {
		switch (o.kind)
		{
		case okind::IREG: if (!BIT(written.i, o.index)) m_live_i |= 1U << o.index; break;
		case okind::FREG: if (!BIT(written.f, o.index)) m_live_f |= 1U << o.index; break;
		case okind::VREG: if (!BIT(written.v, o.index)) m_live_v |= 1U << o.index; break;
		case okind::PREG: if (!BIT(written.p, o.index)) m_live_p |= 1U << o.index; break;
		default: break;
		}
	};
	auto write = [&] (const opnd &o) {
		switch (o.kind)
		{
		case okind::IREG: written.i |= 1U << o.index; break;
		case okind::FREG: written.f |= 1U << o.index; break;
		case okind::VREG: written.v |= 1U << o.index; break;
		case okind::PREG: written.p |= 1U << o.index; break;
		default: break;
		}
	};

	for (const inst &i : b.code)
	{
		switch (i.opcode)
		{
		case op::IF:
			read(i.src[0]);
			stack.push_back(branch{ written, regset(), false });
			continue;
		case op::ELSE:
			if (!stack.empty())
			{
				stack.back().then = written;
				stack.back().had_else = true;
				written = stack.back().before;
			}
			continue;
		case op::ENDIF:
			if (!stack.empty())
			{
				const branch &b = stack.back();
				const regset other = b.had_else ? b.then : b.before;
				written.i &= other.i; written.f &= other.f; written.v &= other.v; written.p &= other.p;
				stack.pop_back();
			}
			continue;
		case op::CALL:
		{
			// the helper reads its read sets from the frame and may write its write sets
			const call_info &ci = b.calls[i.src[2].value];
			m_live_i |= ci.read_i & ~written.i;
			m_live_f |= ci.read_f & ~written.f;
			continue;
		}
		case op::CBILERP:
			// four colours in consecutive I registers from src[0]
			for (int n = 0; n < 4; n++)
				read(opnd::i(i.src[0].index + n));
			read(i.src[1]);
			read(i.src[2]);
			write(i.dst);
			continue;
		case op::VINSERT:
			// keeps the other lanes of its destination
			read(i.dst);
			break;
		default:
			break;
		}
		for (const opnd &o : i.src)
			read(o);
		if (info(i.opcode).dst)
			write(i.dst);
	}
}

void emitter::load_imm(const a64::Gp &r, u64 v)
{
	const bool w64 = r.is_gp64();
	if (!w64)
		v = u32(v);
	bool first = true;
	for (int shift = 0; shift < (w64 ? 64 : 32); shift += 16)
	{
		const u64 part = (v >> shift) & 0xffff;
		if (!part)
			continue;
		if (first)
			a.movz(r, part, a64::lsl(shift));
		else
			a.movk(r, part, a64::lsl(shift));
		first = false;
	}
	if (first)
		a.movz(r, 0);
}

a64::Gp emitter::isrc(const opnd &o, bool w64, u32 scratch)
{
	if (o.is_imm())
	{
		const a64::Gp r = gp(scratch, w64);
		load_imm(r, o.value);
		return r;
	}
	if (native_i(o.index))
		return gp(m_imap[o.index], w64);
	const a64::Gp r = gp(scratch, w64);
	a.ldr(r, a64::Mem(REG_FRAME, frame_i(m_islot[o.index])));
	return r;
}

// for operand positions where register 31 is the zero register (the second
// source of shifted-register arithmetic and compares, either source of csel)
a64::Gp emitter::isrc_z(const opnd &o, bool w64, u32 scratch)
{
	if (o.is_imm() && !(w64 ? o.value : u32(o.value)))
		return w64 ? a64::xzr : a64::wzr;
	return isrc(o, w64, scratch);
}

a64::Vec emitter::fsrc(const opnd &o, bool w64, u32 scratch)
{
	if (native_f(o.index))
		return fp(m_fmap[o.index], w64);
	const a64::Vec r = fp(scratch, w64);
	a.ldr(r, a64::Mem(REG_FRAME, frame_f(m_fslot[o.index])));
	return r;
}

a64::Vec emitter::vsrc(const opnd &o, u32 scratch)
{
	if (native_v(o.index))
		return a64::v(m_vmap[o.index]);
	a.ldr(a64::q(scratch), a64::Mem(REG_FRAME, frame_v(o.index)));
	return a64::v(scratch);
}

void emitter::spill(u32 imask, u32 fmask, u32 vmask)
{
	for (int n = 0; n < REG_I; n++)
		if (native_i(n) && BIT(imask, n))
			a.str(a64::x(m_imap[n]), a64::Mem(REG_FRAME, frame_i(n)));
	for (int n = 0; n < REG_F; n++)
		if (native_f(n) && BIT(fmask, n))
			a.str(a64::d(m_fmap[n]), a64::Mem(REG_FRAME, frame_f(n)));
	for (int n = 0; n < REG_V; n++)
		if (native_v(n) && BIT(vmask, n))
			a.str(a64::q(m_vmap[n]), a64::Mem(REG_FRAME, frame_v(n)));
}

void emitter::reload(u32 imask, u32 fmask, u32 vmask)
{
	for (int n = 0; n < REG_I; n++)
		if (native_i(n) && BIT(imask, n))
			a.ldr(a64::x(m_imap[n]), a64::Mem(REG_FRAME, frame_i(n)));
	for (int n = 0; n < REG_F; n++)
		if (native_f(n) && BIT(fmask, n))
			a.ldr(a64::d(m_fmap[n]), a64::Mem(REG_FRAME, frame_f(n)));
	for (int n = 0; n < REG_V; n++)
		if (native_v(n) && BIT(vmask, n))
			a.ldr(a64::q(m_vmap[n]), a64::Mem(REG_FRAME, frame_v(n)));
}

void emitter::load_regions()
{
	for (int r = 0; r < MAX_REGIONS; r++)
		if (m_rslot[r] >= 0)
			a.ldr(a64::x(REG_BASE0 + m_rslot[r]), a64::Mem(REG_CTX, ctx_base(r)));
	if (m_mask_region >= 0)
		a.ldr(REG_MASK0, a64::Mem(REG_CTX, ctx_mask(m_mask_region)));
}

void emitter::generate()
{
	// prologue: x29/x30, x19-x28 and d8-d15
	// callee-saved pairs: x23-x28 always (x24-x27 are the frame, context, X
	// and predicate registers), x19-x22 and d8-d15 only when the map uses them
	u32 used_x = (1U << 23) | (1U << 24) | (1U << 25) | (1U << 26) | (1U << 27) | (1U << 28), used_d = 0;
	for (int n = 0; n < MAX_RANGES; n++)
	{
		if (native_i(n))
			used_x |= 1U << m_imap[n];
		if (native_f(n) && (m_fmap[n] >= 8) && (m_fmap[n] <= 15))
			used_d |= 1U << m_fmap[n];
	}
	auto save_x = [used_x] (int n) { return BIT(used_x, 19 + n) || BIT(used_x, 20 + n); };
	auto save_d = [used_d] (int n) { return BIT(used_d, 8 + n) || BIT(used_d, 9 + n); };

	a.bind(a.new_named_label("entry"));
	a.sub(a64::sp, a64::sp, 160);
	a.stp(a64::x29, a64::x30, a64::Mem(a64::sp, 0));
	for (int n = 0; n < 10; n += 2)
		if (save_x(n))
			a.stp(a64::x(19 + n), a64::x(20 + n), a64::Mem(a64::sp, 16 + 8 * n));
	for (int n = 0; n < 8; n += 2)
		if (save_d(n))
			a.stp(a64::d(8 + n), a64::d(9 + n), a64::Mem(a64::sp, 96 + 8 * n));
	a.mov(a64::x29, a64::sp);
	a.mov(REG_CTX, a64::x0);
	a.mov(REG_FRAME, a64::x1);
	reload(m_live_i, m_live_f, m_live_v);
	load_regions();
	a.movz(REG_PRED, 0);
	for (int n = 0; n < REG_P; n++)
		if (BIT(m_live_p, n))
		{
			a.ldrb(a64::w9, a64::Mem(REG_FRAME, frame_p(n)));
			a.orr(REG_PRED, REG_PRED, a64::w9, a64::lsl(n));
		}
	a.ldr(REG_X, a64::Mem(REG_CTX, offsetof(ctx, x0)));

	Label loop = a.new_named_label("pixel");
	Label done = a.new_named_label("done");
	m_next = a.new_named_label("next");

	size_t n = 0;
	for ( ; (n < m_block.code.size()) && (m_block.code[n].opcode != op::PIXEL); n++)
		emit_at(n);
	m_flags_pred = -1;

	// the pixel loop
	a.ldr(a64::w9, a64::Mem(REG_CTX, offsetof(ctx, x1)));
	a.cmp(REG_X, a64::w9);
	a.b(a64::CondCode::kGE, done);
	a.bind(loop);
	for (n++; n < m_block.code.size(); n++)
		emit_at(n);
	a.bind(m_next);
	a.ldr(a64::w9, a64::Mem(REG_CTX, offsetof(ctx, x1)));
	a.add(REG_X, REG_X, 1);
	a.cmp(REG_X, a64::w9);
	a.b(a64::CondCode::kLT, loop);

	// epilogue: the frame gets back the registers that came from it
	a.bind(done);
	spill(m_live_i, m_live_f, m_live_v);
	for (int r = 0; r < REG_P; r++)
		if (BIT(m_live_p, r))
		{
			a.ubfx(a64::w9, REG_PRED, r, 1);
			a.strb(a64::w9, a64::Mem(REG_FRAME, frame_p(r)));
		}
	for (int r = 0; r < 8; r += 2)
		if (save_d(r))
			a.ldp(a64::d(8 + r), a64::d(9 + r), a64::Mem(a64::sp, 96 + 8 * r));
	for (int r = 0; r < 10; r += 2)
		if (save_x(r))
			a.ldp(a64::x(19 + r), a64::x(20 + r), a64::Mem(a64::sp, 16 + 8 * r));
	a.ldp(a64::x29, a64::x30, a64::Mem(a64::sp, 0));
	a.add(a64::sp, a64::sp, 160);
	a.ret(a64::x30);

	// KILLIF's counting: region[offset] += 1, then the next pixel
	for (const kill_stub &s : m_kill_stubs)
	{
		a.bind(s.label);
		a64::Gp base = a64::x11;
		if (m_rslot[s.region] >= 0)
			base = a64::x(REG_BASE0 + m_rslot[s.region]);
		else
			a.ldr(base, a64::Mem(REG_CTX, ctx_base(s.region)));
		u32 offset = s.offset;
		if ((offset & 3) || (offset >= 16384))
		{
			load_imm(a64::x10, offset);
			a.add(a64::x11, base, a64::x10);
			base = a64::x11;
			offset = 0;
		}
		a.ldr(a64::w9, a64::Mem(base, offset));
		a.add(a64::w9, a64::w9, 1);
		a.str(a64::w9, a64::Mem(base, offset));
		a.b(m_next);
	}
}

void emitter::emit_memory(const inst &i)
{
	const bool fl = (i.t == type::F32) || (i.t == type::F64);
	const bool w64 = wide(i.t);
	const u32 bytes = (i.t == type::F32) ? 4 : (i.t == type::F64) ? 8 :
			((i.cond == SZ_U8) || (i.cond == SZ_S8)) ? 1 : ((i.cond == SZ_U16) || (i.cond == SZ_S16)) ? 2 : (i.cond == SZ_U32) ? 4 : 8;

	// region base: pinned for the four most used regions
	a64::Gp base = a64::x11;
	if (m_rslot[i.region] >= 0)
		base = a64::x(REG_BASE0 + m_rslot[i.region]);
	else
		a.ldr(base, a64::Mem(REG_CTX, ctx_base(i.region)));

	const u32 imm = u32(i.src[1].value);
	a64::Mem mem;
	if (!i.src[0].is_none())
	{
		const a64::Gp r = isrc(i.src[0], false, 9);
		a64::Gp addr = r;
		if (imm)
		{
			load_imm(a64::w10, imm);
			a.add(a64::w9, r, a64::w10);
			addr = a64::w9;
		}
		if (i.region == m_mask_region)
			a.and_(a64::w9, addr, REG_MASK0);
		else
		{
			a.ldr(a64::w10, a64::Mem(REG_CTX, ctx_mask(i.region)));
			a.and_(a64::w9, addr, a64::w10);
		}
		mem = a64::Mem(base, a64::x9);
	}
	else if (!(imm % bytes) && (imm / bytes < 4096))
		mem = a64::Mem(base, int32_t(imm));
	else
	{
		load_imm(a64::x9, imm);
		mem = a64::Mem(base, a64::x9);
	}

	if (i.opcode == op::LD)
	{
		if (fl)
		{
			const a64::Vec d = fdst(i.dst, w64, 16);
			a.ldr(d, mem);
			fwrite(i.dst, d);
			return;
		}
		const a64::Gp d = idst(i.dst, w64, 12);
		switch (i.cond)
		{
		case SZ_U8: a.ldrb(d.w(), mem); break;
		case SZ_U16: a.ldrh(d.w(), mem); break;
		case SZ_U32: a.ldr(d.w(), mem); break;
		case SZ_S8: a.ldrsb(d, mem); break;
		case SZ_S16: a.ldrsh(d, mem); break;
		default: a.ldr(d.x(), mem); break;
		}
		iwrite(i.dst, d);
	}
	else
	{
		if (fl)
		{
			a.str(fsrc(i.src[2], w64, 16), mem);
			return;
		}
		const a64::Gp v = isrc(i.src[2], true, 12);
		switch (i.cond)
		{
		case SZ_U8: case SZ_S8: a.strb(v.w(), mem); break;
		case SZ_U16: case SZ_S16: a.strh(v.w(), mem); break;
		case SZ_U32: a.str(v.w(), mem); break;
		default: a.str(v.x(), mem); break;
		}
	}
}

a64::CondCode int_cond(u8 c)
{
	switch (c)
	{
	case C_EQ: return a64::CondCode::kEQ;
	case C_NE: return a64::CondCode::kNE;
	case C_LTU: return a64::CondCode::kLO;
	case C_LEU: return a64::CondCode::kLS;
	case C_GTU: return a64::CondCode::kHI;
	case C_GEU: return a64::CondCode::kHS;
	case C_LT: return a64::CondCode::kLT;
	case C_LE: return a64::CondCode::kLE;
	case C_GT: return a64::CondCode::kGT;
	default: return a64::CondCode::kGE;
	}
}

// after FCMP a, b: false whenever unordered, except NE (as in C)
a64::CondCode float_cond(u8 c)
{
	switch (c)
	{
	case C_EQ: return a64::CondCode::kEQ;
	case C_NE: return a64::CondCode::kNE;
	case C_LT: return a64::CondCode::kMI;
	case C_LE: return a64::CondCode::kLS;
	case C_GT: return a64::CondCode::kGT;
	default: return a64::CondCode::kGE;
	}
}

// Flag tracking: after CMP, TST or FCMP the condition flags hold the
// predicate just computed.  Instructions whose code doesn't touch the flags
// keep them; a SEL, KILL or KILLIF on that predicate then uses the condition
// directly.
bool emitter::keeps_flags(const inst &i) const
{
	if ((i.t == type::I4) || (i.t == type::F4))
		return i.opcode != op::SEL;
	switch (i.opcode)
	{
	case op::NOP: case op::COMMENT: case op::ORDER: case op::KILL: case op::KILLIF: case op::INPUT:
	case op::LDI: case op::MOV: case op::BITCAST:
	case op::ADD: case op::SUB: case op::MUL: case op::AND: case op::OR: case op::XOR:
	case op::SHL: case op::SHR: case op::SAR: case op::SEXT: case op::CLZ: case op::CSET:
	case op::FADD: case op::FSUB: case op::FMUL: case op::FDIV: case op::FABS: case op::FNEG: case op::FSQRT:
	case op::FTOI: case op::ITOF: case op::FCVT:
	case op::PAND: case op::POR: case op::PXOR: case op::PNOT:
	case op::LD: case op::ST:
	case op::VSPLAT: case op::VEXTRACT: case op::VINSERT: case op::CUNPACK: case op::CPACK:
		return true;
	case op::SEL:
		// only when it is fused with the compare; decided by the caller
		return (i.t != type::P) && (i.src[0].index == m_flags_pred);
	default:
		return false;
	}
}

// Whether the predicate written by the compare at n has to be stored in w27:
// false only when, before anything else could read it, it is overwritten and
// every read in between is a SEL, KILL or KILLIF that will use the flags.
// IF, ELSE, ENDIF, CALL and the loop boundary end the search (the predicate
// may be read on another path).  A predicate the next pixel or the caller may
// read before writing it is always stored: a KILL can skip its overwrite.
bool emitter::pred_needed(size_t n, int p) const
{
	if (BIT(m_pred_carried, p) || BIT(m_live_p, p))
		return true;
	bool flags = true;
	for (size_t j = n + 1; j < m_block.code.size(); j++)
	{
		const inst &i = m_block.code[j];
		if ((i.opcode == op::IF) || (i.opcode == op::ELSE) || (i.opcode == op::ENDIF) || (i.opcode == op::CALL) || (i.opcode == op::PIXEL))
			return true;
		bool reads = false;
		for (const opnd &o : i.src)
			if ((o.kind == okind::PREG) && (o.index == p))
				reads = true;
		const bool vector = (i.t == type::I4) || (i.t == type::F4);
		const bool sel = (i.opcode == op::SEL) && (i.t != type::P) && !vector;
		const bool kill = (i.opcode == op::KILL) || (i.opcode == op::KILLIF);
		const bool fused = flags && (sel || kill) && (i.src[0].kind == okind::PREG) && (i.src[0].index == p);
		if (reads && !fused)
			return true;
		if ((i.dst.kind == okind::PREG) && (i.dst.index == p) && info(i.opcode).dst)
			return false;
		// what keeps_flags decides for this instruction with p in the flags
		if (!fused && (sel || (vector ? (i.opcode == op::SEL) : !keeps_flags(i))))
			flags = false;
	}
	return true;
}

void emitter::emit_at(size_t n)
{
	const inst &i = m_block.code[n];
	m_index = n;
	const bool compare = (i.opcode == op::CMP) || (i.opcode == op::TST) || (i.opcode == op::FCMP);
	const bool keep = !compare && keeps_flags(i);
	emit(i);
	if (compare)
		return;
	if (!keep || ((i.dst.kind == okind::PREG) && (i.dst.index == m_flags_pred)))
		m_flags_pred = -1;
}

void emitter::emit(const inst &i)
{
	const type t = i.t;
	const bool w64 = wide(t);
	if (((t == type::I4) || (t == type::F4)) && emit_vector(i))
		return;

	switch (i.opcode)
	{
	case op::NOP: case op::PIXEL: case op::ORDER:
		break;
	case op::COMMENT:
		if (a.logger())
			a.comment(m_block.disassemble(i).c_str());
		break;

	case op::IF:
	{
		if_labels l{ a.new_label(), a.new_label(), false };
		a.tbz(REG_PRED, i.src[0].index, l.lfalse);
		m_ifs.push_back(l);
		break;
	}
	case op::ELSE:
		a.b(m_ifs.back().lend);
		a.bind(m_ifs.back().lfalse);
		m_ifs.back().had_else = true;
		break;
	case op::ENDIF:
		if (!m_ifs.back().had_else)
			a.bind(m_ifs.back().lfalse);
		a.bind(m_ifs.back().lend);
		m_ifs.pop_back();
		break;
	case op::KILL:
		if (i.src[0].index == m_flags_pred)
			a.b(m_flags_cond, m_next);
		else
			a.tbnz(REG_PRED, i.src[0].index, m_next);
		break;
	case op::KILLIF:
	{
		// the pixel loop only branches; the counting is emitted after the return
		const kill_stub stub{ a.new_label(), i.region, u32(i.src[1].value) };
		if (i.src[0].index == m_flags_pred)
			a.b(m_flags_cond, stub.label);
		else
			a.tbnz(REG_PRED, i.src[0].index, stub.label);
		m_kill_stubs.push_back(stub);
		break;
	}
	case op::INPUT:
	{
		const a64::Gp d = idst(i.dst, false, 11);
		switch (i.cond)
		{
		case IN_X: a.mov(d, REG_X); break;
		case IN_Y: a.ldr(d, a64::Mem(REG_CTX, offsetof(ctx, y))); break;
		case IN_X0: a.ldr(d, a64::Mem(REG_CTX, offsetof(ctx, x0))); break;
		case IN_X1: a.ldr(d, a64::Mem(REG_CTX, offsetof(ctx, x1))); break;
		default: a.ldr(d, a64::Mem(REG_CTX, offsetof(ctx, thread))); break;
		}
		iwrite(i.dst, d);
		break;
	}
	case op::CALL:
	{
		const helper &h = m_block.helpers[i.src[0].value];
		const call_info &ci = m_block.calls[i.src[2].value];
		if (a.logger())
			a.comment(("call " + h.name).c_str());
		spill(ci.read_i | m_save_i, ci.read_f | m_save_f, m_save_v);
		a.str(REG_X, a64::Mem(REG_FRAME, frame_x()));
		a.mov(a64::x0, REG_CTX);
		a.mov(a64::x1, REG_FRAME);
		load_imm(a64::x2, i.src[1].value);
		load_imm(a64::x16, u64(uintptr_t(h.fn)));
		a.blr(a64::x16);
		reload(ci.write_i | m_save_i, ci.write_f | m_save_f, m_save_v);
		load_regions();
		break;
	}

	case op::LDI:
		if (i.dst.kind == okind::FREG)
		{
			const a64::Vec d = fdst(i.dst, w64, 18);
			if (!i.src[0].value)
				a.fmov(d, w64 ? a64::xzr : a64::wzr);
			else
			{
				load_imm(gp(9, w64), i.src[0].value);
				a.fmov(d, gp(9, w64));
			}
			fwrite(i.dst, d);
		}
		else
		{
			const a64::Gp d = idst(i.dst, w64, 11);
			load_imm(d, i.src[0].value);
			iwrite(i.dst, d);
		}
		break;
	case op::MOV:
		if (i.dst.kind == okind::FREG)
		{
			const a64::Vec s = fsrc(i.src[0], true, 16), d = fdst(i.dst, true, 18);
			if (s.id() != d.id())
				a.fmov(d, s);
			fwrite(i.dst, d);
		}
		else
		{
			const a64::Gp s = isrc(i.src[0], w64, 9), d = idst(i.dst, w64, 11);
			if (s.id() != d.id() || !w64)
				a.mov(d, s);
			iwrite(i.dst, d);
		}
		break;
	case op::SEL:
		if (t == type::P)
		{
			pload(i.src[1], a64::w9);
			pload(i.src[2], a64::w10);
			ptest(i.src[0]);
			a.csel(a64::w9, a64::w9, a64::w10, a64::CondCode::kNE);
			pstore(i.dst, a64::w9);
		}
		else if (i.dst.kind == okind::FREG)
		{
			const a64::Vec x = fsrc(i.src[1], true, 16), y = fsrc(i.src[2], true, 17), d = fdst(i.dst, true, 18);
			const bool fused = i.src[0].index == m_flags_pred;
			if (!fused)
				ptest(i.src[0]);
			a.fcsel(d, x, y, fused ? m_flags_cond : a64::CondCode::kNE);
			fwrite(i.dst, d);
		}
		else
		{
			const a64::Gp x = isrc_z(i.src[1], w64, 9), y = isrc_z(i.src[2], w64, 10), d = idst(i.dst, w64, 11);
			const bool fused = i.src[0].index == m_flags_pred;
			if (!fused)
				ptest(i.src[0]);
			a.csel(d, x, y, fused ? m_flags_cond : a64::CondCode::kNE);
			iwrite(i.dst, d);
		}
		break;
	case op::BITCAST:
		if (i.dst.kind == okind::IREG)
		{
			const a64::Vec s = fsrc(i.src[0], w64, 16);
			const a64::Gp d = idst(i.dst, w64, 11);
			a.fmov(d, s);
			iwrite(i.dst, d);
		}
		else
		{
			const a64::Gp s = isrc(i.src[0], w64, 9);
			const a64::Vec d = fdst(i.dst, w64, 18);
			a.fmov(d, s);
			fwrite(i.dst, d);
		}
		break;

	case op::ADD: case op::SUB: case op::MUL: case op::AND: case op::OR: case op::XOR:
	case op::SHL: case op::SHR: case op::SAR: case op::MINU: case op::MAXU: case op::MINS: case op::MAXS:
	{
		const a64::Gp x = isrc(i.src[0], w64, 9), d = idst(i.dst, w64, 11);
		const unsigned bits = w64 ? 64 : 32;
		// constant shifts and small additions don't need the immediate in a register
		if (i.src[1].is_imm() && ((i.opcode == op::SHL) || (i.opcode == op::SHR) || (i.opcode == op::SAR)))
		{
			const unsigned sh = unsigned(i.src[1].value) & (bits - 1);
			if (i.opcode == op::SHL) a.lsl(d, x, sh);
			else if (i.opcode == op::SHR) a.lsr(d, x, sh);
			else a.asr(d, x, sh);
			iwrite(i.dst, d);
			break;
		}
		if (i.src[1].is_imm() && ((i.opcode == op::AND) || (i.opcode == op::OR) || (i.opcode == op::XOR)))
		{
			const u64 v = w64 ? i.src[1].value : u32(i.src[1].value);
			if (arm::Utils::is_logical_imm(v, w64 ? 64 : 32))
			{
				if (i.opcode == op::AND) a.and_(d, x, v);
				else if (i.opcode == op::OR) a.orr(d, x, v);
				else a.eor(d, x, v);
				iwrite(i.dst, d);
				break;
			}
		}
		if (i.src[1].is_imm() && ((i.opcode == op::ADD) || (i.opcode == op::SUB)) && ((w64 ? i.src[1].value : u32(i.src[1].value)) < 4096))
		{
			if (i.opcode == op::ADD) a.add(d, x, unsigned(i.src[1].value));
			else a.sub(d, x, unsigned(i.src[1].value));
			iwrite(i.dst, d);
			break;
		}
		// signed min/max against zero: x & (x >> 31) and x & ~(x >> 31)
		if (i.src[1].is_imm() && !(w64 ? i.src[1].value : u32(i.src[1].value)) && ((i.opcode == op::MINS) || (i.opcode == op::MAXS)))
		{
			if (i.opcode == op::MINS)
				a.and_(d, x, x, a64::asr(bits - 1));
			else
				a.bic(d, x, x, a64::asr(bits - 1));
			iwrite(i.dst, d);
			break;
		}
		const a64::Gp y = isrc_z(i.src[1], w64, 10);
		switch (i.opcode)
		{
		case op::ADD: a.add(d, x, y); break;
		case op::SUB: a.sub(d, x, y); break;
		case op::MUL: a.mul(d, x, y); break;
		case op::AND: a.and_(d, x, y); break;
		case op::OR: a.orr(d, x, y); break;
		case op::XOR: a.eor(d, x, y); break;
		case op::SHL: a.lslv(d, x, y); break;
		case op::SHR: a.lsrv(d, x, y); break;
		case op::SAR: a.asrv(d, x, y); break;
		case op::MINU: a.cmp(x, y); a.csel(d, x, y, a64::CondCode::kLO); break;
		case op::MAXU: a.cmp(x, y); a.csel(d, x, y, a64::CondCode::kHI); break;
		case op::MINS: a.cmp(x, y); a.csel(d, x, y, a64::CondCode::kLT); break;
		default: a.cmp(x, y); a.csel(d, x, y, a64::CondCode::kGT); break;
		}
		iwrite(i.dst, d);
		break;
	}
	case op::SEXT: case op::CLZ:
	{
		const a64::Gp x = isrc(i.src[0], w64, 9), d = idst(i.dst, w64, 11);
		if (i.opcode == op::CLZ)
			a.clz(d, x);
		else if (i.cond == 16)
			a.sxth(d, x.w());
		else
			a.sxtb(d, x.w());
		iwrite(i.dst, d);
		break;
	}
	case op::CMP: case op::TST:
	{
		const a64::Gp x = isrc(i.src[0], w64, 9);
		const u64 imm = i.src[1].is_imm() ? (w64 ? i.src[1].value : u32(i.src[1].value)) : 0;
		a64::CondCode cc;
		if (i.opcode == op::TST)
		{
			if (i.src[1].is_imm() && arm::Utils::is_logical_imm(imm, w64 ? 64 : 32))
				a.tst(x, imm);
			else
				a.tst(x, isrc_z(i.src[1], w64, 10));
			cc = a64::CondCode::kNE;
		}
		else
		{
			if (i.src[1].is_imm() && (imm < 4096))
				a.cmp(x, unsigned(imm));
			else
				a.cmp(x, isrc_z(i.src[1], w64, 10));
			cc = int_cond(i.cond);
		}
		if (pred_needed(m_index, i.dst.index))
		{
			a.cset(a64::w12, cc);
			pstore(i.dst, a64::w12);
		}
		m_flags_pred = i.dst.index;
		m_flags_cond = cc;
		break;
	}
	case op::CSET:
	{
		const a64::Gp d = idst(i.dst, w64, 11);
		pload(i.src[0], d);
		iwrite(i.dst, d);
		break;
	}

	case op::FADD: case op::FSUB: case op::FMUL: case op::FDIV: case op::FMIN: case op::FMAX:
	{
		const a64::Vec x = fsrc(i.src[0], w64, 16), y = fsrc(i.src[1], w64, 17), d = fdst(i.dst, w64, 18);
		switch (i.opcode)
		{
		case op::FADD: a.fadd(d, x, y); break;
		case op::FSUB: a.fsub(d, x, y); break;
		case op::FMUL: a.fmul(d, x, y); break;
		case op::FDIV: a.fdiv(d, x, y); break;
		case op::FMIN: a.fcmp(y, x); a.fcsel(d, y, x, a64::CondCode::kMI); break;     // (b < a) ? b : a
		default: a.fcmp(x, y); a.fcsel(d, y, x, a64::CondCode::kMI); break;            // (a < b) ? b : a
		}
		fwrite(i.dst, d);
		break;
	}
	case op::FCLAMP:
	{
		// t = (hi < v) ? hi : v, then (v < lo) ? lo : t
		const a64::Vec v = fsrc(i.src[0], w64, 16), lo = fsrc(i.src[1], w64, 17), hi = fsrc(i.src[2], w64, 18);
		const a64::Vec t = fp(19, w64);
		a.fcmp(hi, v);
		a.fcsel(t, hi, v, a64::CondCode::kMI);
		a.fcmp(v, lo);
		const a64::Vec d = fdst(i.dst, w64, 18);
		a.fcsel(d, lo, t, a64::CondCode::kMI);
		fwrite(i.dst, d);
		break;
	}
	case op::FABS: case op::FNEG: case op::FSQRT:
	{
		const a64::Vec x = fsrc(i.src[0], w64, 16), d = fdst(i.dst, w64, 18);
		if (i.opcode == op::FABS) a.fabs(d, x);
		else if (i.opcode == op::FNEG) a.fneg(d, x);
		else a.fsqrt(d, x);
		fwrite(i.dst, d);
		break;
	}
	case op::FCMP:
	{
		const a64::Vec x = fsrc(i.src[0], w64, 16), y = fsrc(i.src[1], w64, 17);
		a.fcmp(x, y);
		if (pred_needed(m_index, i.dst.index))
		{
			a.cset(a64::w12, float_cond(i.cond));
			pstore(i.dst, a64::w12);
		}
		m_flags_pred = i.dst.index;
		m_flags_cond = float_cond(i.cond);
		break;
	}
	case op::FTOI:
	{
		const bool r64 = (i.cond == CV_S64) || (i.cond == CV_U64);
		const a64::Vec x = fsrc(i.src[0], w64, 16);
		const a64::Gp d = idst(i.dst, r64, 11);
		if ((i.cond == CV_S32) || (i.cond == CV_S64))
			a.fcvtzs(d, x);
		else
			a.fcvtzu(d, x);
		iwrite(i.dst, d);
		break;
	}
	case op::ITOF:
	{
		const bool r64 = (i.cond == CV_S64) || (i.cond == CV_U64);
		const a64::Gp x = isrc(i.src[0], r64, 9);
		const a64::Vec d = fdst(i.dst, w64, 18);
		if ((i.cond == CV_S32) || (i.cond == CV_S64))
			a.scvtf(d, x);
		else
			a.ucvtf(d, x);
		fwrite(i.dst, d);
		break;
	}
	case op::FCVT:
	{
		const a64::Vec x = fsrc(i.src[0], !w64, 16), d = fdst(i.dst, w64, 18);
		a.fcvt(d, x);
		fwrite(i.dst, d);
		break;
	}

	case op::CBILERP:
	{
		// rgbaint_t::bilinear_filter's NEON arithmetic, step for step
		const int c = i.src[0].index;
		a.ins(a64::v16.s(0), isrc(opnd::i(c), false, 9));
		a.ins(a64::v16.s(1), isrc(opnd::i(c + 2), false, 9));
		a.ins(a64::v17.s(0), isrc(opnd::i(c + 1), false, 9));
		a.ins(a64::v17.s(1), isrc(opnd::i(c + 3), false, 9));
		a.uxtl(a64::v16.h8(), a64::v16.b8());
		a.uxtl(a64::v17.h8(), a64::v17.b8());
		// the weights are u8, as bilinear_filter takes them
		a.and_(a64::w11, isrc(i.src[1], false, 9), 0xff);
		a.movz(a64::w10, 256);
		a.sub(a64::w10, a64::w10, a64::w11);
		a.dup(a64::v18.h8(), a64::w10);
		a.mul(a64::v16.h8(), a64::v16.h8(), a64::v18.h8());
		a.dup(a64::v18.h8(), a64::w11);
		a.mul(a64::v17.h8(), a64::v17.h8(), a64::v18.h8());
		a.uaddl(a64::v19.s4(), a64::v16.h4(), a64::v17.h4());
		a.uaddl2(a64::v17.s4(), a64::v16.h8(), a64::v17.h8());
		a.and_(a64::w11, isrc(i.src[2], false, 9), 0xff);
		a.movz(a64::w10, 256);
		a.sub(a64::w10, a64::w10, a64::w11);
		a.dup(a64::v18.s4(), a64::w10);
		a.mul(a64::v19.s4(), a64::v19.s4(), a64::v18.s4());
		a.dup(a64::v18.s4(), a64::w11);
		a.mla(a64::v19.s4(), a64::v17.s4(), a64::v18.s4());
		a.ushr(a64::v19.s4(), a64::v19.s4(), 16);
		a.uqxtn(a64::v19.h4(), a64::v19.s4());
		a.uqxtn(a64::v19.b8(), a64::v19.h8());
		const a64::Gp d = idst(i.dst, false, 11);
		a.umov(d, a64::v19.s(0));
		iwrite(i.dst, d);
		break;
	}

	case op::PAND: case op::POR: case op::PXOR:
		pload(i.src[0], a64::w9);
		pload(i.src[1], a64::w10);
		if (i.opcode == op::PAND) a.and_(a64::w9, a64::w9, a64::w10);
		else if (i.opcode == op::POR) a.orr(a64::w9, a64::w9, a64::w10);
		else a.eor(a64::w9, a64::w9, a64::w10);
		pstore(i.dst, a64::w9);
		break;
	case op::PNOT:
		if (i.dst.index == i.src[0].index)
			a.eor(REG_PRED, REG_PRED, u64(1) << i.dst.index);
		else
		{
			pload(i.src[0], a64::w9);
			a.eor(a64::w9, a64::w9, 1);
			pstore(i.dst, a64::w9);
		}
		break;

	case op::LD: case op::ST:
		emit_memory(i);
		break;

	default:
		break;      // refused before emission
	}
}


// the vector forms (see puml.h); scratch: v16, v17 sources, v18 result, v19 temporary
bool emitter::emit_vector(const inst &i)
{
	const bool i4 = (i.t == type::I4);
	const a64::Vec t19 = a64::v19;
	switch (i.opcode)
	{
	case op::LDI:
	{
		const a64::Vec d = vdst(i.dst, 18);
		const u64 imm = i.src[0].value;
		u32 lane[4];
		for (int n = 0; n < 4; n++)
			lane[n] = i4 ? u32(s32(s16(u16(imm >> (16 * n))))) : u32(imm);
		if ((lane[0] == lane[1]) && (lane[0] == lane[2]) && (lane[0] == lane[3]))
		{
			load_imm(a64::w9, lane[0]);
			a.dup(d.s4(), a64::w9);
		}
		else
			for (int n = 0; n < 4; n++)
			{
				load_imm(a64::w9, lane[n]);
				a.ins(d.s(n), a64::w9);
			}
		vwrite(i.dst, d);
		return true;
	}
	case op::MOV:
	{
		const a64::Vec s = vsrc(i.src[0], 16), d = vdst(i.dst, 18);
		if (s.id() != d.id())
			a.mov(d.b16(), s.b16());
		vwrite(i.dst, d);
		return true;
	}
	case op::SEL:
	{
		// mask = -(predicate bit), then BSL
		const a64::Vec x = vsrc(i.src[1], 16), y = vsrc(i.src[2], 17);
		pload(i.src[0], a64::w9);
		a.neg(a64::w9, a64::w9);
		a.dup(t19.s4(), a64::w9);
		a.bsl(t19.b16(), x.b16(), y.b16());
		const a64::Vec d = vdst(i.dst, 18);
		a.mov(d.b16(), t19.b16());
		vwrite(i.dst, d);
		return true;
	}
	case op::ADD: case op::SUB: case op::MUL: case op::AND: case op::OR: case op::XOR:
	case op::SHL: case op::SHR: case op::SAR: case op::MINU: case op::MAXU: case op::MINS: case op::MAXS:
	{
		if (!i4)
			return false;
		const a64::Vec x = vsrc(i.src[0], 16), d = vdst(i.dst, 18);
		const bool shift = (i.opcode == op::SHL) || (i.opcode == op::SHR) || (i.opcode == op::SAR);
		if (shift && i.src[1].is_imm())
		{
			const unsigned sh = unsigned(i.src[1].value) & 31;
			if (!sh)
			{
				if (x.id() != d.id())
					a.mov(d.b16(), x.b16());
			}
			else if (i.opcode == op::SHL)
				a.shl(d.s4(), x.s4(), sh);
			else if (i.opcode == op::SHR)
				a.ushr(d.s4(), x.s4(), sh);
			else
				a.sshr(d.s4(), x.s4(), sh);
			vwrite(i.dst, d);
			return true;
		}
		a64::Vec y = a64::v17;
		if (i.src[1].is_imm())
		{
			load_imm(a64::w9, u32(i.src[1].value));
			a.dup(y.s4(), a64::w9);
		}
		else
			y = vsrc(i.src[1], 17);
		if (shift)
		{
			// per-lane counts masked to 31; right shifts are left shifts by minus the count
			a.movz(a64::w9, 31);
			a.dup(t19.s4(), a64::w9);
			a.and_(t19.b16(), y.b16(), t19.b16());
			if (i.opcode != op::SHL)
				a.neg(t19.s4(), t19.s4());
			if (i.opcode == op::SAR)
				a.sshl(d.s4(), x.s4(), t19.s4());
			else
				a.ushl(d.s4(), x.s4(), t19.s4());
			vwrite(i.dst, d);
			return true;
		}
		switch (i.opcode)
		{
		case op::ADD: a.add(d.s4(), x.s4(), y.s4()); break;
		case op::SUB: a.sub(d.s4(), x.s4(), y.s4()); break;
		case op::MUL: a.mul(d.s4(), x.s4(), y.s4()); break;
		case op::AND: a.and_(d.b16(), x.b16(), y.b16()); break;
		case op::OR: a.orr(d.b16(), x.b16(), y.b16()); break;
		case op::XOR: a.eor(d.b16(), x.b16(), y.b16()); break;
		case op::MINU: a.umin(d.s4(), x.s4(), y.s4()); break;
		case op::MAXU: a.umax(d.s4(), x.s4(), y.s4()); break;
		case op::MINS: a.smin(d.s4(), x.s4(), y.s4()); break;
		default: a.smax(d.s4(), x.s4(), y.s4()); break;
		}
		vwrite(i.dst, d);
		return true;
	}
	case op::FADD: case op::FSUB: case op::FMUL: case op::FDIV: case op::FMIN: case op::FMAX:
	{
		const a64::Vec x = vsrc(i.src[0], 16), y = vsrc(i.src[1], 17), d = vdst(i.dst, 18);
		switch (i.opcode)
		{
		case op::FADD: a.fadd(d.s4(), x.s4(), y.s4()); break;
		case op::FSUB: a.fsub(d.s4(), x.s4(), y.s4()); break;
		case op::FMUL: a.fmul(d.s4(), x.s4(), y.s4()); break;
		case op::FDIV: a.fdiv(d.s4(), x.s4(), y.s4()); break;
		case op::FMIN:      // (b < a) ? b : a, lane by lane (a > b is false for NaN)
			a.fcmgt(t19.s4(), x.s4(), y.s4());
			a.bsl(t19.b16(), y.b16(), x.b16());
			a.mov(d.b16(), t19.b16());
			break;
		default:            // (a < b) ? b : a
			a.fcmgt(t19.s4(), y.s4(), x.s4());
			a.bsl(t19.b16(), y.b16(), x.b16());
			a.mov(d.b16(), t19.b16());
			break;
		}
		vwrite(i.dst, d);
		return true;
	}
	case op::FCLAMP:
	{
		// t = (hi < v) ? hi : v, then (v < lo) ? lo : t
		const a64::Vec v = vsrc(i.src[0], 16), lo = vsrc(i.src[1], 17), hi = vsrc(i.src[2], 18);
		a.fcmgt(t19.s4(), v.s4(), hi.s4());
		a.bsl(t19.b16(), hi.b16(), v.b16());
		a.fcmgt(a64::v18.s4(), lo.s4(), v.s4());      // hi is no longer needed
		a.bsl(a64::v18.b16(), lo.b16(), t19.b16());
		const a64::Vec d = vdst(i.dst, 18);
		if (d.id() != 18)
			a.mov(d.b16(), a64::v18.b16());
		vwrite(i.dst, d);
		return true;
	}
	case op::FABS: case op::FNEG: case op::FSQRT:
	{
		const a64::Vec x = vsrc(i.src[0], 16), d = vdst(i.dst, 18);
		if (i.opcode == op::FABS) a.fabs(d.s4(), x.s4());
		else if (i.opcode == op::FNEG) a.fneg(d.s4(), x.s4());
		else a.fsqrt(d.s4(), x.s4());
		vwrite(i.dst, d);
		return true;
	}
	case op::FTOI: case op::ITOF:
	{
		// vector conversions saturate and give 0 for NaN, as the scalar ones do
		const a64::Vec x = vsrc(i.src[0], 16), d = vdst(i.dst, 18);
		const bool sgn = (i.cond == CV_S32);
		if (i.opcode == op::FTOI)
		{
			if (sgn) a.fcvtzs(d.s4(), x.s4()); else a.fcvtzu(d.s4(), x.s4());
		}
		else
		{
			if (sgn) a.scvtf(d.s4(), x.s4()); else a.ucvtf(d.s4(), x.s4());
		}
		vwrite(i.dst, d);
		return true;
	}
	case op::VSPLAT:
	{
		const a64::Vec d = vdst(i.dst, 18);
		if (i.src[0].kind == okind::VREG)
			a.dup(d.s4(), vsrc(i.src[0], 16).s(i.cond & 3));
		else if (i4)
			a.dup(d.s4(), isrc(i.src[0], false, 9));
		else
			a.dup(d.s4(), a64::v(fsrc(i.src[0], false, 16).id()).s(0));
		vwrite(i.dst, d);
		return true;
	}
	case op::VEXTRACT:
	{
		const a64::Vec x = vsrc(i.src[0], 16);
		if (i4)
		{
			const a64::Gp d = idst(i.dst, false, 11);
			a.umov(d, x.s(i.cond & 3));
			iwrite(i.dst, d);
		}
		else
		{
			// through a GP register, so the upper half of the F register is zero as in the C backend
			a.umov(a64::w9, x.s(i.cond & 3));
			const a64::Vec d = fdst(i.dst, false, 18);
			a.fmov(d, a64::w9);
			fwrite(i.dst, d);
		}
		return true;
	}
	case op::VINSERT:
	{
		const a64::Vec d = vsrc(i.dst, 18);         // read, modify, write
		if (i4)
			a.ins(d.s(i.cond & 3), isrc(i.src[0], false, 9));
		else
			a.ins(d.s(i.cond & 3), a64::v(fsrc(i.src[0], false, 16).id()).s(0));
		vwrite(i.dst, d);
		return true;
	}
	case op::CUNPACK:
	{
		// byte-reverse so A is the lowest byte, then widen bytes to lanes
		const a64::Vec d = vdst(i.dst, 18);
		a.rev(a64::w10, isrc(i.src[0], false, 9));
		a.fmov(a64::s(d.id()), a64::w10);
		a.uxtl(d.h8(), d.b8());
		a.uxtl(d.s4(), d.h4());
		vwrite(i.dst, d);
		return true;
	}
	case op::CPACK:
	{
		const a64::Vec x = vsrc(i.src[0], 16);
		a.xtn(t19.h4(), x.s4());
		a.xtn(t19.b8(), t19.h8());
		a.umov(a64::w10, t19.s(0));
		const a64::Gp d = idst(i.dst, false, 11);
		a.rev(d, a64::w10);
		iwrite(i.dst, d);
		return true;
	}
	default:
		return false;
	}
}


class a64_backend : public backend
{
public:
	virtual const char *name() const override { return "arm64 backend"; }

	// none of the optional paths has code yet; candidates are listed above
	virtual u32 optional_paths() const override { return 0; }

	virtual std::unique_ptr<compiled> compile(const block &b, const capabilities &caps, std::string &why, FILE *native_log) override
	{
		for (const inst &i : b.code)
		{
			if (!info(i.opcode).a64_impl)
			{
				why = std::string(info(i.opcode).name) + " not implemented in the arm64 backend";
				return nullptr;
			}
		}

		CodeHolder ch;
		ch.init(m_rt.environment(), m_rt.cpu_features());
		error_recorder errors;
		ch.set_error_handler(&errors);
		FileLogger logger(native_log);
		if (native_log)
		{
			logger.set_flags(FormatFlags::kHexOffsets | FormatFlags::kHexImms | FormatFlags::kMachineCode);
			logger.set_indentation(FormatIndentationGroup::kCode, 4);
			ch.set_logger(&logger);
		}
		a64::Assembler a(&ch);
		if (native_log)
			a.add_diagnostic_options(DiagnosticOptions::kValidateIntermediate);

		emitter e(a, b);
		e.generate();
		if (!errors.message.empty())
		{
			why = "asmjit: " + errors.message;
			return nullptr;
		}

		a64_compiled::entry_fn fn = nullptr;
		const Error err = m_rt.add(&fn, &ch);
		if (err != Error::kOk)
		{
			why = std::string("asmjit: ") + DebugUtils::error_as_string(err);
			return nullptr;
		}
		return std::make_unique<a64_compiled>(m_rt, fn);
	}

private:
	JitRuntime m_rt;
};

} // anonymous namespace


std::unique_ptr<backend> make_arm64_backend()
{
	return std::make_unique<a64_backend>();
}

bool arm64_backend_available()
{
	return true;
}

} // namespace puml

#else // no arm64 backend on this host

namespace puml {

std::unique_ptr<backend> make_arm64_backend()
{
	return nullptr;
}

bool arm64_backend_available()
{
	return false;
}

} // namespace puml

#endif
