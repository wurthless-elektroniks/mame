// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ppcest.h

    The estimate instructions of the PowerPC 7400, bit for bit.

    The architecture only limits the error of these, so the results are
    different on every model.  These were worked out from, and match,
    recordings of a Power Mac G4's 7400.

    Integer arithmetic only, so the results don't depend on the host.
    Operands and results are the raw bits of floats or doubles.

***************************************************************************/
#ifndef MAME_CPU_POWERPC_PPCEST_H
#define MAME_CPU_POWERPC_PPCEST_H

#pragma once


namespace ppc7400_estimate {

// One element of the vector estimates.  With nj (VSCR[NJ]) set, denormals are
// zeros.  With it clear, the CPU doesn't finish the instruction if there is a
// denormal operand or result: these set assist, and the result means nothing.
u32 vrefp(u32 x, bool nj, bool &assist);
u32 vrsqrtefp(u32 x, bool nj, bool &assist);
u32 vlogefp(u32 x, bool nj, bool &assist);
u32 vexptefp(u32 x, bool nj, bool &assist);

// These do everything that the instruction does to frD and FPSCR.  If an enabled
// exception suppresses the result, frd is left alone.
void fres(u64 &frd, u64 frb, u32 &fpscr);
void frsqrte(u64 &frd, u64 frb, u32 &fpscr);

} // namespace ppc7400_estimate

#endif // MAME_CPU_POWERPC_PPCEST_H
