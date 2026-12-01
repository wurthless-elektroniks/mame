// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    pumlbeccg.cpp

    PUML C++ code generator: turns a block into C++ source with the C
    backend's semantics, for pipelines compiled into MAME at build time
    (the static tier).  The host compiler then does what the JIT has no
    mid-end for: register allocation, invariant hoisting, scheduling.

    Registers become locals (I as u64 holding the zero-extended value, as
    the interpreter's frame does; F as float or double; P as bool; V as
    four u32 lanes), region bases become __restrict pointers (regions never
    overlap, which a hand-written rasteriser can't tell its compiler), and
    IF/ELSE/ENDIF become C++ blocks.  KILL is a continue of the pixel loop.
    Registers a block may read before writing them come from the frame and
    go back to it, as in the arm64 backend.

    Not handled yet (the block is refused, and the device keeps its other
    tiers): CALL, KILL in the span prologue, and F registers used with both
    widths.  Generated files need floating-point contraction off; they
    say so with pragmas, and the C++ reference must be built the same way.

***************************************************************************/

#include "emu.h"
#include "puml.h"

#include <bit>
#include <vector>


namespace puml {

namespace {

std::string hex(u64 v) { return util::string_format("0x%xU", v) + ((v >> 32) ? "LL" : ""); }

class cgen
{
public:
	cgen(const block &b) : m_b(b) { }
	bool run(const std::string &fname, std::string &out, std::string &why);

private:
	const block &m_b;
	std::string m_o;
	int m_depth = 1;
	int m_fwidth[REG_F] = { };      // 0 unused, 4 float, 8 double
	bool m_iused[REG_I] = { }, m_pused[REG_P] = { }, m_vused[REG_V] = { };
	u32 m_live_i = 0, m_live_f = 0, m_live_v = 0, m_live_p = 0;
	bool m_written[MAX_REGIONS] = { };      // regions the block stores to
	std::vector<std::pair<u64, std::string>> m_hoisted;     // (region, size, offset) key -> local
	std::string hoisted_load(const inst &i, int bytes);

	void line(const std::string &s) { m_o.append(size_t(m_depth), '\t'); m_o += s; m_o += '\n'; }
	bool note_f(int n, int width, std::string &why);
	void live_in();

	// operand expressions
	static std::string ireg(int n) { return util::string_format("i%d", n); }
	std::string isrc(const opnd &o, type t) const;
	std::string fr(int n) const { return util::string_format((m_fwidth[n] == 8) ? "fd%d" : "fs%d", n); }
	static std::string pr(const opnd &o) { return util::string_format("p%d", o.index); }
	static std::string vr(int n) { return util::string_format("v%d", n); }
	void iset(const opnd &d, type t, const std::string &e) { line(ireg(d.index) + " = " + ((t == type::I64) ? "u64(" + e + ")" : "u32(" + e + ")") + ";"); }
	bool emit(const inst &i, bool prologue, std::string &why);
	bool emit_vector(const inst &i, std::string &why);
};

std::string cgen::isrc(const opnd &o, type t) const
{
	if (o.is_imm())
		return (t == type::I64) ? "u64(" + hex(o.value) + ")" : "u32(" + hex(u32(o.value)) + ")";
	return (t == type::I64) ? ireg(o.index) : "u32(" + ireg(o.index) + ")";
}

bool cgen::note_f(int n, int width, std::string &why)
{
	if (m_fwidth[n] && (m_fwidth[n] != width))
	{
		why = util::string_format("F%d is used as both f32 and f64", n);
		return false;
	}
	m_fwidth[n] = width;
	return true;
}

// the registers a call may read before writing them (as the arm64 backend works them out)
void cgen::live_in()
{
	struct regset { u32 i = 0, f = 0, v = 0, p = 0; };
	regset w;
	struct branch { regset before, then; bool had_else; };
	std::vector<branch> stack;
	auto mark = [] (u32 &live, u32 written, int n) { if (!BIT(written, n)) live |= 1U << n; };
	auto read = [&] (const opnd &o) {
		switch (o.kind)
		{
		case okind::IREG: mark(m_live_i, w.i, o.index); break;
		case okind::FREG: mark(m_live_f, w.f, o.index); break;
		case okind::VREG: mark(m_live_v, w.v, o.index); break;
		case okind::PREG: mark(m_live_p, w.p, o.index); break;
		default: break;
		}
	};
	auto write = [&] (const opnd &o) {
		switch (o.kind)
		{
		case okind::IREG: w.i |= 1U << o.index; break;
		case okind::FREG: w.f |= 1U << o.index; break;
		case okind::VREG: w.v |= 1U << o.index; break;
		case okind::PREG: w.p |= 1U << o.index; break;
		default: break;
		}
	};
	for (const inst &i : m_b.code)
	{
		if (i.opcode == op::IF) { read(i.src[0]); stack.push_back(branch{ w, regset(), false }); continue; }
		if (i.opcode == op::ELSE) { stack.back().then = w; stack.back().had_else = true; w = stack.back().before; continue; }
		if (i.opcode == op::ENDIF)
		{
			const regset o = stack.back().had_else ? stack.back().then : stack.back().before;
			w.i &= o.i; w.f &= o.f; w.v &= o.v; w.p &= o.p;
			stack.pop_back();
			continue;
		}
		if (i.opcode == op::CBILERP)
			for (int n = 0; n < 4; n++)
				read(opnd::i(i.src[0].index + n));
		if (i.opcode == op::VINSERT)
			read(i.dst);
		for (const opnd &o : i.src)
			read(o);
		if (info(i.opcode).dst)
			write(i.dst);
	}
}

bool cgen::emit_vector(const inst &i, std::string &why)
{
	const bool i4 = i.t == type::I4;
	const std::string d = vr(i.dst.index);
	auto lanes = [&] (const std::string &expr) {
		// expr uses n for the lane
		line("for (int n = 0; n < 4; n++) " + d + "[n] = " + expr + ";");
	};
	auto vsrc = [&] (const opnd &o) { return o.is_imm() ? std::string("u32(" + hex(u32(o.value)) + ")") : vr(o.index) + "[n]"; };
	switch (i.opcode)
	{
	case op::LDI:
		for (int n = 0; n < 4; n++)
			line(util::string_format("%s[%d] = %s;", d, n, hex(i4 ? u32(s32(s16(u16(i.src[0].value >> (16 * n))))) : u32(i.src[0].value))));
		return true;
	case op::MOV: line("std::copy_n(" + vr(i.src[0].index) + ", 4, " + d + ");"); return true;
	case op::SEL: line("std::copy_n(" + pr(i.src[0]) + " ? " + vr(i.src[1].index) + " : " + vr(i.src[2].index) + ", 4, " + d + ");"); return true;
	case op::ADD: lanes(vr(i.src[0].index) + "[n] + " + vsrc(i.src[1])); return true;
	case op::SUB: lanes(vr(i.src[0].index) + "[n] - " + vsrc(i.src[1])); return true;
	case op::MUL: lanes(vr(i.src[0].index) + "[n] * " + vsrc(i.src[1])); return true;
	case op::AND: lanes(vr(i.src[0].index) + "[n] & " + vsrc(i.src[1])); return true;
	case op::OR:  lanes(vr(i.src[0].index) + "[n] | " + vsrc(i.src[1])); return true;
	case op::XOR: lanes(vr(i.src[0].index) + "[n] ^ " + vsrc(i.src[1])); return true;
	case op::SHL: lanes(vr(i.src[0].index) + "[n] << (" + vsrc(i.src[1]) + " & 31)"); return true;
	case op::SHR: lanes(vr(i.src[0].index) + "[n] >> (" + vsrc(i.src[1]) + " & 31)"); return true;
	case op::SAR: lanes("u32(s32(" + vr(i.src[0].index) + "[n]) >> (" + vsrc(i.src[1]) + " & 31))"); return true;
	case op::MINU: lanes("std::min<u32>(" + vr(i.src[0].index) + "[n], " + vsrc(i.src[1]) + ")"); return true;
	case op::MAXU: lanes("std::max<u32>(" + vr(i.src[0].index) + "[n], " + vsrc(i.src[1]) + ")"); return true;
	case op::MINS: lanes("u32(std::min<s32>(s32(" + vr(i.src[0].index) + "[n]), s32(" + vsrc(i.src[1]) + ")))"); return true;
	case op::MAXS: lanes("u32(std::max<s32>(s32(" + vr(i.src[0].index) + "[n]), s32(" + vsrc(i.src[1]) + ")))"); return true;
	case op::FADD: case op::FSUB: case op::FMUL: case op::FDIV:
	{
		const char *sym = (i.opcode == op::FADD) ? " + " : (i.opcode == op::FSUB) ? " - " : (i.opcode == op::FMUL) ? " * " : " / ";
		lanes("std::bit_cast<u32>(puml_lf(" + vr(i.src[0].index) + "[n])" + sym + "puml_lf(" + vr(i.src[1].index) + "[n]))");
		return true;
	}
	case op::FMIN: lanes("std::bit_cast<u32>(puml_fmin(puml_lf(" + vr(i.src[0].index) + "[n]), puml_lf(" + vr(i.src[1].index) + "[n])))"); return true;
	case op::FMAX: lanes("std::bit_cast<u32>(puml_fmax(puml_lf(" + vr(i.src[0].index) + "[n]), puml_lf(" + vr(i.src[1].index) + "[n])))"); return true;
	case op::FCLAMP: lanes("std::bit_cast<u32>(puml_fclamp(puml_lf(" + vr(i.src[0].index) + "[n]), puml_lf(" + vr(i.src[1].index) + "[n]), puml_lf(" + vr(i.src[2].index) + "[n])))"); return true;
	case op::FABS: lanes("std::bit_cast<u32>(std::fabs(puml_lf(" + vr(i.src[0].index) + "[n])))"); return true;
	case op::FNEG: lanes("std::bit_cast<u32>(-puml_lf(" + vr(i.src[0].index) + "[n]))"); return true;
	case op::FSQRT: lanes("std::bit_cast<u32>(std::sqrt(puml_lf(" + vr(i.src[0].index) + "[n])))"); return true;
	case op::FTOI: lanes(util::string_format("u32(puml_ftoi(double(puml_lf(%s[n])), %d))", vr(i.src[0].index), i.cond)); return true;
	case op::ITOF: lanes(util::string_format("std::bit_cast<u32>(puml_itof<float>(%s[n], %d))", vr(i.src[0].index), i.cond)); return true;
	case op::VSPLAT:
	{
		std::string v;
		if (i.src[0].kind == okind::VREG)
			v = util::string_format("%s[%d]", vr(i.src[0].index), i.cond & 3);
		else if (i4)
			v = "u32(" + ireg(i.src[0].index) + ")";
		else
			v = "std::bit_cast<u32>(" + fr(i.src[0].index) + ")";
		line("{ u32 const t = " + v + "; for (int n = 0; n < 4; n++) " + d + "[n] = t; }");
		return true;
	}
	case op::VEXTRACT:
		if (i4)
			line(util::string_format("%s = %s[%d];", ireg(i.dst.index), vr(i.src[0].index), i.cond & 3));
		else
			line(util::string_format("%s = std::bit_cast<float>(%s[%d]);", fr(i.dst.index), vr(i.src[0].index), i.cond & 3));
		return true;
	case op::VINSERT:
		line(util::string_format("%s[%d] = %s;", d, i.cond & 3, i4 ? "u32(" + ireg(i.src[0].index) + ")" : "std::bit_cast<u32>(" + fr(i.src[0].index) + ")"));
		return true;
	case op::CUNPACK:
		line("{ u32 const t = u32(" + ireg(i.src[0].index) + "); for (int n = 0; n < 4; n++) " + d + "[n] = (t >> (24 - 8 * n)) & 0xff; }");
		return true;
	case op::CPACK:
		line(util::string_format("%s = ((%s[0] & 0xff) << 24) | ((%s[1] & 0xff) << 16) | ((%s[2] & 0xff) << 8) | (%s[3] & 0xff);",
				ireg(i.dst.index), vr(i.src[0].index), vr(i.src[0].index), vr(i.src[0].index), vr(i.src[0].index)));
		return true;
	default:
		why = std::string("vector ") + info(i.opcode).name + " not handled";
		return false;
	}
}

bool cgen::emit(const inst &i, bool prologue, std::string &why)
{
	const type t = i.t;
	if ((t == type::I4) || (t == type::F4))
	{
		switch (i.opcode)
		{
		case op::LDI: case op::MOV: case op::SEL: case op::ADD: case op::SUB: case op::MUL: case op::AND: case op::OR: case op::XOR:
		case op::SHL: case op::SHR: case op::SAR: case op::MINU: case op::MAXU: case op::MINS: case op::MAXS:
		case op::FADD: case op::FSUB: case op::FMUL: case op::FDIV: case op::FMIN: case op::FMAX: case op::FCLAMP:
		case op::FABS: case op::FNEG: case op::FSQRT: case op::FTOI: case op::ITOF:
		case op::VSPLAT: case op::VEXTRACT: case op::VINSERT: case op::CUNPACK: case op::CPACK:
			return emit_vector(i, why);
		default:
			break;
		}
	}
	const bool dbl = t == type::F64;
	auto a = [&] () { return isrc(i.src[0], t); };
	auto b = [&] () { return isrc(i.src[1], t); };
	auto f = [&] (int n) { return fr(i.src[n].index); };
	auto fd = [&] () { return fr(i.dst.index); };
	auto pd = [&] () { return pr(i.dst); };
	const char *const sh = (t == type::I64) ? "63" : "31";
	const char *const st = (t == type::I64) ? "s64" : "s32";

	switch (i.opcode)
	{
	case op::NOP: case op::PIXEL: case op::ORDER:
		return true;
	case op::COMMENT:
		return true;
	case op::IF: line("if (" + pr(i.src[0]) + ")"); line("{"); m_depth++; return true;
	case op::ELSE: m_depth--; line("}"); line("else"); line("{"); m_depth++; return true;
	case op::ENDIF: m_depth--; line("}"); return true;
	case op::KILL:
		if (prologue) { why = "KILL in the span prologue"; return false; }
		line("if (" + pr(i.src[0]) + ") continue;");
		return true;
	case op::KILLIF:
		if (prologue) { why = "KILLIF in the span prologue"; return false; }
		line(util::string_format("if (%s) { puml_st32(r%d + 0x%x, puml_ld32(r%d + 0x%x) + 1); continue; }",
				pr(i.src[0]), i.region, u32(i.src[1].value), i.region, u32(i.src[1].value)));
		return true;
	case op::INPUT:
	{
		static char const *const names[] = { "u32(x)", "u32(c.y)", "u32(c.x0)", "u32(x1)", "c.thread" };
		line(ireg(i.dst.index) + " = " + names[std::min<int>(i.cond, 4)] + ";");
		return true;
	}
	case op::CALL:
		why = "CALL (helpers) not handled";
		return false;

	case op::LDI:
		if (i.dst.kind == okind::FREG)
			line(fd() + (dbl ? " = std::bit_cast<double>(u64(" + hex(i.src[0].value) + "));" : " = std::bit_cast<float>(u32(" + hex(u32(i.src[0].value)) + "));"));
		else
			iset(i.dst, t, isrc(i.src[0], t));
		return true;
	case op::MOV:
		if (i.dst.kind == okind::FREG) line(fd() + " = " + f(0) + ";");
		else iset(i.dst, t, a());
		return true;
	case op::SEL:
		if (t == type::P) line(pd() + " = " + pr(i.src[0]) + " ? " + pr(i.src[1]) + " : " + pr(i.src[2]) + ";");
		else if (i.dst.kind == okind::FREG) line(fd() + " = " + pr(i.src[0]) + " ? " + f(1) + " : " + f(2) + ";");
		else iset(i.dst, t, pr(i.src[0]) + " ? " + isrc(i.src[1], t) + " : " + isrc(i.src[2], t));
		return true;
	case op::BITCAST:
		if (i.dst.kind == okind::IREG)
			line(ireg(i.dst.index) + (dbl || t == type::I64 ? " = std::bit_cast<u64>(" : " = std::bit_cast<u32>(") + f(0) + ");");
		else
			line(fd() + ((dbl || t == type::I64) ? " = std::bit_cast<double>(" + ireg(i.src[0].index) + ");" : " = std::bit_cast<float>(u32(" + ireg(i.src[0].index) + "));"));
		return true;

	case op::ADD: iset(i.dst, t, a() + " + " + b()); return true;
	case op::SUB: iset(i.dst, t, a() + " - " + b()); return true;
	case op::MUL: iset(i.dst, t, a() + " * " + b()); return true;
	case op::AND: iset(i.dst, t, a() + " & " + b()); return true;
	case op::OR:  iset(i.dst, t, a() + " | " + b()); return true;
	case op::XOR: iset(i.dst, t, a() + " ^ " + b()); return true;
	case op::SHL: iset(i.dst, t, a() + " << (" + b() + " & " + sh + ")"); return true;
	case op::SHR: iset(i.dst, t, a() + " >> (" + b() + " & " + sh + ")"); return true;
	case op::SAR: iset(i.dst, t, std::string(st) + "(" + a() + ") >> (" + b() + " & " + sh + ")"); return true;
	case op::MINU: iset(i.dst, t, "std::min(" + a() + ", " + b() + ")"); return true;
	case op::MAXU: iset(i.dst, t, "std::max(" + a() + ", " + b() + ")"); return true;
	case op::MINS: iset(i.dst, t, std::string("std::min<") + st + ">(" + st + "(" + a() + "), " + st + "(" + b() + "))"); return true;
	case op::MAXS: iset(i.dst, t, std::string("std::max<") + st + ">(" + st + "(" + a() + "), " + st + "(" + b() + "))"); return true;
	case op::SEXT: iset(i.dst, t, (i.cond == 16) ? "s64(s16(u16(" + a() + ")))" : "s64(s8(u8(" + a() + ")))"); return true;
	case op::CLZ: iset(i.dst, t, "std::countl_zero(" + a() + ")"); return true;
	case op::CMP:
	{
		static char const *const ops[] = { "==", "!=", "<", "<=", ">", ">=", "<", "<=", ">", ">=" };
		const bool sgn = i.cond >= C_LT;
		const std::string x = sgn ? std::string(st) + "(" + a() + ")" : a(), y = sgn ? std::string(st) + "(" + b() + ")" : b();
		line(pd() + " = " + x + " " + ops[i.cond] + " " + y + ";");
		return true;
	}
	case op::TST: line(pd() + " = (" + a() + " & " + b() + ") != 0;"); return true;
	case op::CSET: line(ireg(i.dst.index) + " = " + pr(i.src[0]) + " ? 1 : 0;"); return true;

	case op::FADD: line(fd() + " = " + f(0) + " + " + f(1) + ";"); return true;
	case op::FSUB: line(fd() + " = " + f(0) + " - " + f(1) + ";"); return true;
	case op::FMUL: line(fd() + " = " + f(0) + " * " + f(1) + ";"); return true;
	case op::FDIV: line(fd() + " = " + f(0) + " / " + f(1) + ";"); return true;
	case op::FMIN: line(fd() + " = puml_fmin(" + f(0) + ", " + f(1) + ");"); return true;
	case op::FMAX: line(fd() + " = puml_fmax(" + f(0) + ", " + f(1) + ");"); return true;
	case op::FCLAMP: line(fd() + " = puml_fclamp(" + f(0) + ", " + f(1) + ", " + f(2) + ");"); return true;
	case op::FABS: line(fd() + " = std::fabs(" + f(0) + ");"); return true;
	case op::FNEG: line(fd() + " = -" + f(0) + ";"); return true;
	case op::FSQRT: line(fd() + " = std::sqrt(" + f(0) + ");"); return true;
	case op::FCMP:
	{
		static char const *const ops[] = { "==", "!=", "", "", "", "", "<", "<=", ">", ">=" };
		line(pd() + " = " + f(0) + " " + ops[i.cond] + " " + f(1) + ";");
		return true;
	}
	case op::FTOI: line(util::string_format("%s = puml_ftoi(double(%s), %d);", ireg(i.dst.index), f(0), i.cond)); return true;
	case op::ITOF: line(util::string_format("%s = puml_itof<%s>(%s, %d);", fd(), dbl ? "double" : "float", ireg(i.src[0].index), i.cond)); return true;
	case op::FCVT: line(fd() + (dbl ? " = double(" : " = float(") + f(0) + ");"); return true;

	case op::CBILERP:
	{
		const int c = i.src[0].index;
		line(util::string_format("%s = rgbaint_t::bilinear_filter(u32(%s), u32(%s), u32(%s), u32(%s), u8(%s), u8(%s));",
				ireg(i.dst.index), ireg(c), ireg(c + 1), ireg(c + 2), ireg(c + 3), ireg(i.src[1].index), ireg(i.src[2].index)));
		return true;
	}
	case op::PAND: line(pd() + " = " + pr(i.src[0]) + " && " + pr(i.src[1]) + ";"); return true;
	case op::POR:  line(pd() + " = " + pr(i.src[0]) + " || " + pr(i.src[1]) + ";"); return true;
	case op::PXOR: line(pd() + " = " + pr(i.src[0]) + " != " + pr(i.src[1]) + ";"); return true;
	case op::PNOT: line(pd() + " = !" + pr(i.src[0]) + ";"); return true;

	case op::LD: case op::ST:
	{
		std::string addr = hex(u32(i.src[1].value));
		if (!i.src[0].is_none())
			addr = util::string_format("((%s + u32(%s)) & m%d)", addr, ireg(i.src[0].index), i.region);
		const std::string ptr = util::string_format("r%d + %s", i.region, addr);
		const bool fl = (t == type::F32) || dbl;
		const int bytes = (t == type::F32) ? 4 : dbl ? 8 : ((i.cond == SZ_U8) || (i.cond == SZ_S8)) ? 1 : ((i.cond == SZ_U16) || (i.cond == SZ_S16)) ? 2 : (i.cond == SZ_U32) ? 4 : 8;
		if (i.opcode == op::LD)
		{
			// a constant address in a region the block never writes reads the same
			// value for the whole call: load it once, before the pixel loop
			const std::string v = (i.src[0].is_none() && !m_written[i.region]) ? hoisted_load(i, bytes) : util::string_format("puml_ld%d(%s)", bytes * 8, ptr);
			if (dbl) line(fd() + " = std::bit_cast<double>(" + v + ");");
			else if (fl) line(fd() + " = std::bit_cast<float>(" + v + ");");
			else if (i.cond == SZ_S8) iset(i.dst, t, "s64(s8(" + v + "))");
			else if (i.cond == SZ_S16) iset(i.dst, t, "s64(s16(" + v + "))");
			else iset(i.dst, t, v);
		}
		else
		{
			const std::string v = fl ? (dbl ? "std::bit_cast<u64>(" + f(2) + ")" : "std::bit_cast<u32>(" + f(2) + ")") : ireg(i.src[2].index);
			line(util::string_format("puml_st%d(%s, %s);", bytes * 8, ptr, v));
		}
		return true;
	}
	default:
		why = std::string(info(i.opcode).name) + " not handled";
		return false;
	}
}

std::string cgen::hoisted_load(const inst &i, int bytes)
{
	const u64 key = (u64(i.region) << 40) | (u64(bytes) << 32) | u32(i.src[1].value);
	for (const auto &h : m_hoisted)
		if (h.first == key)
			return h.second;
	const std::string name = util::string_format("k%d_%x_%d", i.region, u32(i.src[1].value), bytes * 8);
	m_hoisted.emplace_back(key, name);
	return name;
}

bool cgen::run(const std::string &fname, std::string &out, std::string &why)
{
	for (const inst &i : m_b.code)
		if ((i.opcode == op::ST) || (i.opcode == op::KILLIF))
			m_written[i.region] = true;

	// F register widths, registers used
	for (const inst &i : m_b.code)
	{
		auto use = [&] (const opnd &o, int width) -> bool {
			switch (o.kind)
			{
			case okind::IREG: m_iused[o.index] = true; return true;
			case okind::PREG: m_pused[o.index] = true; return true;
			case okind::VREG: m_vused[o.index] = true; return true;
			case okind::FREG: return note_f(o.index, width, why);
			default: return true;
			}
		};
		const bool vec = (i.t == type::I4) || (i.t == type::F4);
		int fw = (i.t == type::F64) ? 8 : 4;
		if (vec || (i.opcode == op::BITCAST))
			fw = (i.t == type::I64 || i.t == type::F64) ? 8 : 4;
		int dw = fw, sw = fw;
		if (i.opcode == op::FCVT) sw = (i.t == type::F64) ? 4 : 8;
		if (i.opcode == op::CBILERP)
			for (int n = 1; n < 4; n++)
				m_iused[i.src[0].index + n] = true;
		if (!use(i.dst, dw))
			return false;
		for (const opnd &o : i.src)
			if (!use(o, sw))
				return false;
	}
	live_in();

	m_o.clear();
	m_o += "void " + fname + "(const puml::ctx &c, puml::frame &f)\n{\n";
	bool rused[MAX_REGIONS] = { }, mused[MAX_REGIONS] = { };
	for (const inst &i : m_b.code)
	{
		if ((i.opcode == op::LD) || (i.opcode == op::ST))
		{
			rused[i.region] = true;
			if (!i.src[0].is_none())
				mused[i.region] = true;
		}
		if (i.opcode == op::KILLIF)
			rused[i.region] = true;     // constant offset: no mask
	}
	for (int r = 0; r < MAX_REGIONS; r++)
	{
		if (rused[r])
			line(util::string_format("u8 *const PUML_RESTRICT r%d = c.base[%d];        // %s", r, r, m_b.regions[r].name));
		if (mused[r])
			line(util::string_format("u32 const m%d = c.mask[%d];", r, r));
	}
	for (int n = 0; n < REG_I; n++)
		if (m_iused[n])
			line(util::string_format("u64 i%d = %s;", n, BIT(m_live_i, n) ? util::string_format("f.i[%d]", n) : "0"));
	for (int n = 0; n < REG_F; n++)
		if (m_fwidth[n])
			line(util::string_format("%s %s = %s;", (m_fwidth[n] == 8) ? "double" : "float", fr(n), BIT(m_live_f, n) ? util::string_format((m_fwidth[n] == 8) ? "f.fd(%d)" : "f.fs(%d)", n) : "0"));
	for (int n = 0; n < REG_P; n++)
		if (m_pused[n])
			line(util::string_format("bool p%d = %s;", n, BIT(m_live_p, n) ? util::string_format("f.p[%d] != 0", n) : "false"));
	for (int n = 0; n < REG_V; n++)
		if (m_vused[n])
		{
			line(util::string_format("u32 v%d[4] = { };", n));
			if (BIT(m_live_v, n))
				line(util::string_format("std::memcpy(v%d, f.v[%d], 16);", n, n));
		}
	line("s32 x = c.x0;");
	line("s32 const x1 = c.x1;");
	std::string const head = m_o;
	m_o.clear();

	bool prologue = true;
	for (const inst &i : m_b.code)
	{
		if (i.opcode == op::COMMENT)
		{
			// the generator's comments, as C++ comments
			std::string text = m_b.disassemble(i);
			const size_t semi = text.find(';');
			if (semi != std::string::npos)
				text = text.substr(semi + 1);
			line("//" + text);
			continue;
		}
		if (i.opcode == op::PIXEL)
		{
			prologue = false;
			line("for ( ; x < x1; x++)");
			line("{");
			m_depth++;
			continue;
		}
		if (!emit(i, prologue, why))
			return false;
	}
	if (!prologue)
	{
		m_depth--;
		line("}");
	}

	// registers that came from the frame go back to it
	for (int n = 0; n < REG_I; n++)
		if (BIT(m_live_i, n) && m_iused[n])
			line(util::string_format("f.i[%d] = i%d;", n, n));
	for (int n = 0; n < REG_F; n++)
		if (BIT(m_live_f, n) && m_fwidth[n])
			line(util::string_format((m_fwidth[n] == 8) ? "f.set_fd(%d, %s);" : "f.set_fs(%d, %s);", n, fr(n)));
	for (int n = 0; n < REG_P; n++)
		if (BIT(m_live_p, n) && m_pused[n])
			line(util::string_format("f.p[%d] = p%d ? 1 : 0;", n, n));
	for (int n = 0; n < REG_V; n++)
		if (BIT(m_live_v, n) && m_vused[n])
			line(util::string_format("std::memcpy(f.v[%d], v%d, 16);", n, n));
	m_o += "}\n";
	std::string consts;
	for (const auto &h : m_hoisted)
	{
		const int region = int(h.first >> 40), bits = int((h.first >> 32) & 0xff) * 8;
		consts += util::string_format("\tauto const %s = puml_ld%d(r%d + 0x%x);\n", h.second, bits, region, u32(h.first));
	}
	out = head + consts + m_o;
	return true;
}

} // anonymous namespace


// what every generated file includes once, before its functions
std::string cpp_prelude()
{
	return R"PRELUDE(// generated by PUML (pumlbeccg.cpp); do not edit
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif
#if defined(_MSC_VER)
#define PUML_RESTRICT __restrict
#else
#define PUML_RESTRICT __restrict__
#endif

namespace {

inline u8 puml_ld8(const u8 *p) { return *p; }
inline u16 puml_ld16(const u8 *p) { u16 v; std::memcpy(&v, p, 2); return little_endianize_int16(v); }
inline u32 puml_ld32(const u8 *p) { u32 v; std::memcpy(&v, p, 4); return little_endianize_int32(v); }
inline u64 puml_ld64(const u8 *p) { u64 v; std::memcpy(&v, p, 8); return little_endianize_int64(v); }
inline void puml_st8(u8 *p, u64 v) { *p = u8(v); }
inline void puml_st16(u8 *p, u64 v) { u16 const t = little_endianize_int16(u16(v)); std::memcpy(p, &t, 2); }
inline void puml_st32(u8 *p, u64 v) { u32 const t = little_endianize_int32(u32(v)); std::memcpy(p, &t, 4); }
inline void puml_st64(u8 *p, u64 v) { u64 const t = little_endianize_int64(v); std::memcpy(p, &t, 8); }

inline float puml_lf(u32 bits) { return std::bit_cast<float>(bits); }
template <typename T> inline T puml_fmin(T a, T b) { return (b < a) ? b : a; }
template <typename T> inline T puml_fmax(T a, T b) { return (a < b) ? b : a; }
template <typename T> inline T puml_fclamp(T v, T lo, T hi) { return (v < lo) ? lo : (hi < v) ? hi : v; }

// saturating, truncating, NaN to 0 (puml.h); arm64's FCVTZS/FCVTZU do exactly this
#if defined(__aarch64__) || defined(_M_ARM64)
} // anonymous namespace
#include <arm_neon.h>
namespace {
inline u64 puml_ftoi(double v, int mode)
{
	switch (mode)
	{
#if defined(__GNUC__)
	// the 32-bit forms saturate to the 32-bit range themselves
	case 0: { s32 r; __asm__("fcvtzs %w0, %d1" : "=r"(r) : "w"(v)); return u32(r); }
	case 1: { u32 r; __asm__("fcvtzu %w0, %d1" : "=r"(r) : "w"(v)); return r; }
#else
	case 0: return u32(s32(std::clamp<s64>(vcvtd_s64_f64(v), -0x8000'0000LL, 0x7fff'ffffLL)));
	case 1: return u32(std::min<u64>(vcvtd_u64_f64(v), 0xffff'ffffULL));
#endif
	case 2: return u64(vcvtd_s64_f64(v));
	default: return vcvtd_u64_f64(v);
	}
}
#else
inline u64 puml_ftoi(double v, int mode)
{
	if (v != v)
		return 0;
	switch (mode)
	{
	case 0:
		if (v >= 2147483648.0) return 0x7fff'ffff;
		if (v <= -2147483649.0) return 0x8000'0000;
		return u32(s32(v));
	case 1:
		if (v >= 4294967296.0) return 0xffff'ffff;
		if (v <= -1.0) return 0;
		return u32(v);
	case 2:
		if (v >= 9223372036854775808.0) return u64(0x7fff'ffff'ffff'ffffULL);
		if (v < -9223372036854775808.0) return u64(0x8000'0000'0000'0000ULL);
		return u64(s64(v));
	default:
		if (v >= 18446744073709551616.0) return ~u64(0);
		if (v <= -1.0) return 0;
		return u64(v);
	}
}
#endif
template <typename T> inline T puml_itof(u64 v, int mode)
{
	switch (mode)
	{
	case 0: return T(s32(u32(v)));
	case 1: return T(u32(v));
	case 2: return T(s64(v));
	default: return T(v);
	}
}

} // anonymous namespace

)PRELUDE";
}

bool generate_cpp(const block &b, const std::string &fname, std::string &out, std::string &why)
{
	cgen g(b);
	return g.run(fname, out, why);
}

} // namespace puml
