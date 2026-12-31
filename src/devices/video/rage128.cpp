// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128 (R128) PCI/AGP graphics

    The Rage 128 replaced the mach64-derived Rage Pro with a new register
    layout that was later carried forward into the original Radeon.
    Chip codes are ASCII in the PCI device ID, as with the other ATI parts:

        RE/RF   Rage 128 GL         (PCI / AGP 2x)
        RK/RL   Rage 128 VR         (PCI / AGP 2x)
        PD/PF   Rage 128 Pro        (PCI / AGP 4x)

    ATI's Windows 2000 miniport knows 43 IDs in four families: Rage 128
    (RE/RF, RK/RL/RM), Rage 128 4X (SE-SH, SK-SN), Rage 128 Pro (PA-PX,
    cycling PCI / AGP 2x / AGP 4x) and Rage 128 Pro II/Ultra (TF, TL,
    TR-TU).  The Mac OS X 10.4 accelerator matches RE, RF, RK, RL, PE, PF,
    PR, TR and the Mobility LE/LF only, so it won't load on the PD.

    PCI resources:
        BAR0    64 MiB prefetchable framebuffer window.  Two 32 MiB
                apertures, each with its own big-endian swapper
                (CONFIG_CNTL bits 1:0 and 3:2).
        BAR1    256 byte I/O window onto MMIO 0x00-0xff, including the
                MM_INDEX/MM_DATA pair that reaches every register.
        BAR2    16 KiB: the 8 KiB register file twice, as register apertures
                0 and 1 (CONFIG_REG_1_BASE points at the second).  PCI config
                space is mirrored read-only at 0xf00.  CONFIG_CNTL
                APER_REG_ENDIAN byte-swaps every register access, through
                either aperture or BAR1.
        ROM     Boards may add an option ROM: the cards are in
                bus/pci/rage128_pci.cpp.  The chip runs without one.

    Emulated:
        - Standard VGA (pc_vga core) with ATI linear aperture banking.
        - Native CRTC: all pixel formats, CRTC_OFFSET flipping, double
          scan, the pixel PLL, DPMS blanking and the 64x64 cursor.
        - Shared 8-bit DAC with direct-colour gamma through the palette.
        - Interrupts: vertical blank, vertical line and vertical sync.
        - The MONID pins, for monitor sense and DDC, through GPIO_MONID and
          the I2C engine.  What's connected to them is up to the board.
        - Overlay scaler: RGB, packed YUV 4:2:2 and planar YUV 4:2:0
          sources with graphics and video colour keys.
        - GUI engine: solid, pattern, mono expansion, screen-to-screen,
          host data and Bresenham line operations, all 256 ROP3s,
          scissors including the three auxiliary rectangles, colour
          compare and write mask.
        - CCE (PM4): PIO and bus mastering modes, ring buffer, indirect
          buffers, read pointer writeback, PCI GART and AGP translation,
          including the BM_CHUNK_0_VAL "force to PCI" routing that Mac OS X
          relies on.  The microcode is accepted but packets are interpreted
          directly.
        - 3D: Type 3 vertex packets rendered with a software rasteriser:
          flat/Gouraud shading, two texture units with the combiners and
          texture lighting,
          perspective correction, mipmapping with per-pixel LOD, nearest,
          bilinear and trilinear filtering, Z test/write,
          stencil, vertex and table fog, alpha test, alpha blending,
          dithering and ROP3s, with a pattern for polygon stipples.  Lines,
          points and wireframe.
        - Scaler blits (SCALE_* registers) with alpha blending, which is
          how the Mac OS X accelerator draws the mouse cursor.
        - Bus-master GUI DMA from the frame buffer to system memory.
        - The time drawing takes: commands wait and the status registers read
          busy as on a 90 MHz Rage 128 GL (other models get the same speed).

    TODO:
        - Tiled scanout (CRTC_OFFSET_CNTL TILE_EN, CRTC2_TILE_EN), and the
          layout textures have with bit 30 of their offset alone
        - CRTC2, LVDS/TMDS panel scaling (registers are kept)
        - Datatype 0 textures: VQ, which no known driver uses.  The Rage 128 Pro
          has S3TC there, the GL doesn't (checked on hardware)
        - Trapezoid GUI primitives; packets 0x26, 0x27 and 0x2e
        - Whether the filter treats 4:2:2 textures as it does the scaler's
          sources, whose chroma it blends before the conversion to RGB
        - WAIT_UNTIL's waits for the overlay and for bus master channels other
          than GUI DMA's
        - DVD sub-picture (0x540-0x588) and motion compensation
          (0x1840-0x1898, IDCT at 0x1f80-0x1fbc) blocks, used by the Mac OS X
          DVD player
        - Verify against hardware; these follow the reference drivers'
          usage rather than documentation:
            - MEM_VGA_WP_SEL/RP_SEL as two 32 KiB page numbers
            - pattern origin (BRUSH_Y_X) added to screen coordinates
            - float colour components as 0.0-1.0 in vertex formats
            - cursor vertical offset shortening rather than skipping rows
            - chip revisions: the Win9x driver only knows Rage 128 GL/VR
              revisions 2 and 3.  The Apple card's PCI revision is 0 and its
              CONFIG_CNTL says 2 (confirmed on hardware); the other variants
              are assumed to match
            - colour brushes from packets at 24 bpp
            - 0x740 reporting free FIFO entries in its low byte, as Mac OS 9
              takes it.  It doesn't on a real card, and what it is isn't known
            - CUR_OFFSET ignoring its low four bits
            - memory-source rectangles ignoring SRC_X/SRC_Y and the source
              scissor when the ROP doesn't use the source
            - the name of TEX_CNTL_C bit 13, taken from the Rage Pro's
              TEX_AMASK_AEN.  Its effect (texels with alpha 0 aren't drawn)
              matches real hardware for Nanosaur's leaves; Unreal's masked
              textures set it too

    Looks wrong but matches real hardware (don't chase these):
        - Unreal under Mac OS 9 RAVE, in the intro flyby at 320x240: a black
          triangle along the right edge of the screen as the camera turns past
          the rock face beside the castle, with the texture next to it
          flickering.  Both happen on real hardware, with the retail release
          and with the 224 patch, and the black is probably just the reduced
          lighting setting.  Traced with LOG_PROBE: the depth order
          and both texture passes are right, and the texels read are dark.
        - Unreal under RAVE has other renderer problems of its own, such as
          missing fog; compare with real hardware before treating one as an
          emulation bug.

    Checked on a real Apple OEM Rage 128 GL PCI card (1002:5245 rev 00):
        - BAR sizes; config mirror contents and read-only behaviour; the PM
          capability (D1, no D2); CONFIG_APER_* and CONFIG_REG_* values
        - register aperture 1 at BAR2 + 0x2000, and APER_REG_ENDIAN swapping
          both register apertures and BAR1
        - MM_INDEX picking registers by its low 13 bits; MM_DATA into VRAM
          swapping reads through the aperture's swapper but not writes
        - linear aperture endian modes 0-3 (3 is modes 1 and 2 at once, ORed)
        - PLL byte access through CLOCK_CNTL_DATA, power-on PLL control
          bytes, AGP_PLL_CNTL and MEM_SDRAM_MODE_REG
        - the PLL reference crystal (29.498 MHz, FEI CXO-52B)
        - the CCE in PIO mode: the microcode store, FREERUN, the FIFO window
          and the FIFO depths (pcipoke, rage128_cce_pio.py)
        - reset values, the PLL registers and post dividers, and the CRTC and
          GUI_IDLE interrupts (pcipoke, rage128_power.py)
        - the PCI GART, indirect buffers, the ring and GUI DMA (pcipoke,
          rage128_bm.py).  A real card keeps one page's translation until the CCE
          fetches from another, even if the table changes; here it's looked up anew for
          each buffer.  2D and vertices don't get to the GART there, but do here
        - when CRTC_OFFSET flips take effect, with OFFSET_FLIP_CNTL and
          OFFSET_LOCK; WAIT_UNTIL and the CRTC_GUI_TRIG_VLINE window (pcipoke,
          rage128_wait_until.py)
        - the layouts of the 2D CCE packets and what they draw, LOAD_PALETTE,
          and the formats TEX_PALETTE_WR_INDEX bits 13:12 keep palette entries
          in (pcipoke, rage128_cce_2d.py)

    Hardware references used:
        - XFree86/X.Org r128 driver (r128_reg.h is derived from ATI's
          "RAGE 128 VR/RAGE 128 GL Register Reference Manual",
          RRG-G04100-C, and "RAGE 128 Software Development Manual")
        - Linux aty128fb and the r128 DRM driver
        - ATI's own drivers, disassembled for the packets and registers they
          use: the Windows 9x/NT4/2000/XP "Rage 128 driver 1.02" CD (whose
          OpenGL ICD carries ATI's register name table), the Mac OS 9
          "ATI Rage 128 3D Accelerator" RAVE engine, "ATI Graphics
          Accelerator" (QuickDraw acceleration) and "ATI Driver Update"
          ndrvs, and the Mac OS X 10.4
          ATIRage128 kext, GL, 2D and DVD drivers (1.4.4)

***************************************************************************/

#include "emu.h"
#include "rage128.h"

#include "rage128_regs.h"
#include "rage128_render.h"

#ifdef RAGE128_CAPTURE
#include "rage128_capture.h"
#endif

#include "corefloat.h"
#include "multibyte.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#define LOG_REG      (1U << 1)
#define LOG_CRTC     (1U << 2)
#define LOG_ENGINE   (1U << 3)
#define LOG_CCE      (1U << 4)
#define LOG_DDC      (1U << 5)
#define LOG_3D       (1U << 6)
#define LOG_UNIMPL   (1U << 7)
#define LOG_PACKET   (1U << 8)
#define LOG_TILE     (1U << 9)

#define VERBOSE (0)
#include "logmacro.h"

// no fused multiplies and adds, as in rage128_render.cpp
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#define LOGREG(...)     LOGMASKED(LOG_REG, __VA_ARGS__)
#define LOGCRTC(...)    LOGMASKED(LOG_CRTC, __VA_ARGS__)
#define LOGENGINE(...)  LOGMASKED(LOG_ENGINE, __VA_ARGS__)
#define LOGCCE(...)     LOGMASKED(LOG_CCE, __VA_ARGS__)
#define LOGDDC(...)     LOGMASKED(LOG_DDC, __VA_ARGS__)
#define LOG3D(...)      LOGMASKED(LOG_3D, __VA_ARGS__)
#define LOGUNIMPL(...)  LOGMASKED(LOG_UNIMPL, __VA_ARGS__)
#define LOGPACKET(...)  LOGMASKED(LOG_PACKET, __VA_ARGS__)
#define LOGTILE(...)    LOGMASKED(LOG_TILE, __VA_ARGS__)

using namespace rage128;


DEFINE_DEVICE_TYPE(ATI_RAGE128_VGA,      ati_rage128_vga_device,      "rage128_vga",   "ATI Rage 128 VGA core")
DEFINE_DEVICE_TYPE(ATI_RAGE128RE,        ati_rage128re_device,        "rage128re",     "ATI Rage 128 GL (PCI)")
DEFINE_DEVICE_TYPE(ATI_RAGE128RF,        ati_rage128rf_device,        "rage128rf",     "ATI Rage 128 GL (AGP)")
DEFINE_DEVICE_TYPE(ATI_RAGE128RK,        ati_rage128rk_device,        "rage128rk",     "ATI Rage 128 VR (PCI)")
DEFINE_DEVICE_TYPE(ATI_RAGE128RL,        ati_rage128rl_device,        "rage128rl",     "ATI Rage 128 VR (AGP)")
DEFINE_DEVICE_TYPE(ATI_RAGE128PD,        ati_rage128pd_device,        "rage128pd",     "ATI Rage 128 Pro (PCI)")
DEFINE_DEVICE_TYPE(ATI_RAGE128PF,        ati_rage128pf_device,        "rage128pf",     "ATI Rage 128 Pro (AGP 4x)")


namespace {

// How long the engine takes, in its own clocks, measured on a Rage 128 GL with a 90 MHz engine
// and 100 MHz memory (pcipoke, rage128_3d_time.py and rage128_2d_time.py).  Everything is drawn as soon as its command
// arrives; the time it would have taken goes to engine_settle(), which holds up the commands
// behind it.  The 3D is in the renderer's prim_clocks().
//
// Of what the CCE fetches from memory only host data counts: the engine stands still until it's
// there.  The rest arrives while the engine draws, and is there in time in games' pictures
// (pcipoke, rage128_3d_dma_time.py).
constexpr double ENGINE_CLOCK = 90'000'000.0;
constexpr float CLOCKS_BYTE_FILL = 1.0f / 16;
constexpr float CLOCKS_BYTE_FILL_TILED = 1.0f / 12;
constexpr float CLOCKS_BYTE_COPY = 1.0f / 7.5f;
constexpr float CLOCKS_BYTE_COPY_TILED[4] = { CLOCKS_BYTE_COPY, 1.0f / 6.6f, 1.0f / 6.2f, 1.0f / 4.8f };        // source tiled + 2 * destination
constexpr float CLOCKS_BYTE_READ = 1.0f / 11;   // more if the destination is read, for the ROP or blending
constexpr float CLOCKS_RECT = 11.0f;            // at least, for any rectangle.  Its rows cost something too,
constexpr float CLOCKS_ROW_FILL = 3.0f;         // but only up to 64 of them
constexpr float CLOCKS_ROW_COPY = 7.0f;
constexpr float CLOCKS_START_COPY = 20.0f;
constexpr float CLOCKS_PIXEL_SCALE = 0.5f;
constexpr float CLOCKS_PIXEL_SCALE_FILTER = 0.6f;
constexpr float CLOCKS_LINE[2] = { 16.0f, 12.0f };                      // level lines, and all others,
constexpr float CLOCKS_LINE_PIXEL[2] = { 2.0f, 3.3f };                  // and each of their pixels
constexpr float CLOCKS_VERTEX_DWORD[2] = { 6.0f, 3.0f };                // the least a triangle takes: vertices sent by the CPU, and fetched ones
constexpr float CLOCKS_STATE_REG = 4.0f;        // a write to the 3D state,
constexpr float CLOCKS_TEX_CNTL = 66.0f;        // more for TEX_CNTL_C, flushing or not,
constexpr float CLOCKS_PURGE = 65.0f;           // and for PC_GUI_CTLSTAT, flushing or purging
constexpr float CLOCKS_DWORD_FETCH = 4.5f;      // host data over a 33 MHz PCI bus, 80 MB/s.  The PCI cards can't do 66 MHz

// The commands behind are held once the engine is this far behind.  The card's FIFOs and pipeline
// hold about as much of a game's drawing, and the timer goes off less often than for each triangle.
const attotime ENGINE_QUEUE = attotime::from_usec(100);
constexpr float ENGINE_SETTLE = 1000.0f;        // clocks collected before looking at the time

// whether a ROP3 depends on the source: bit (P<<2 | S<<1 | D) gives the result,
// so compare the S=1 bits with the S=0 bits
constexpr bool rop_uses_source(u8 rop)
{
	return ((rop >> 2) ^ rop) & 0x33;
}

// the same for the destination
constexpr bool rop_uses_dest(u8 rop)
{
	return ((rop >> 1) ^ rop) & 0x55;
}

// the start of a packet's payload, for logging packets that aren't understood yet
std::string dump_dwords(const u32 *data, u32 count)
{
	std::string result;
	for (u32 i = 0; (i < count) && (i < 20); i++)
		result += util::string_format(" %08x", data[i]);
	if (count > 20)
		result += " ...";
	return result;
}

} // anonymous namespace


/***************************************************************************
    VGA core
***************************************************************************/

ati_rage128_vga_device::ati_rage128_vga_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: svga_device(mconfig, ATI_RAGE128_VGA, tag, owner, clock)
{
}

void ati_rage128_vga_device::device_start()
{
	svga_device::device_start();

	for (auto &pal : m_palette)
		std::fill(std::begin(pal), std::end(pal), 0);
	std::fill(std::begin(m_dac_loading), std::end(m_dac_loading), 0);
	m_dac_windex = m_dac_rindex = 0;
	m_dac_mask = 0xff;
	m_dac_8bit = false;
	m_dac_pal2 = false;
	m_wp_sel = m_rp_sel = 0;

	save_item(NAME(m_palette));
	save_item(NAME(m_dac_windex));
	save_item(NAME(m_dac_rindex));
	save_item(NAME(m_dac_state));
	save_item(NAME(m_dac_mask));
	save_item(NAME(m_dac_loading));
	save_item(NAME(m_dac_reading));
	save_item(NAME(m_dac_8bit));
	save_item(NAME(m_dac_pal2));
	save_item(NAME(m_wp_sel));
	save_item(NAME(m_rp_sel));
	save_item(NAME(m_native));
}

void ati_rage128_vga_device::device_reset()
{
	svga_device::device_reset();
	m_dac_state = 0;
	m_dac_reading = false;
	m_native = false;
}

void ati_rage128_vga_device::io_3cx_map(address_map &map)
{
	svga_device::io_3cx_map(map);
	map(0x06, 0x06).rw(FUNC(ati_rage128_vga_device::dac_mask_r), FUNC(ati_rage128_vga_device::dac_mask_w));
	map(0x07, 0x07).rw(FUNC(ati_rage128_vga_device::dac_state_r), FUNC(ati_rage128_vga_device::dac_read_index_w));
	map(0x08, 0x08).rw(FUNC(ati_rage128_vga_device::dac_write_index_r), FUNC(ati_rage128_vga_device::dac_write_index_w));
	map(0x09, 0x09).rw(FUNC(ati_rage128_vga_device::dac_data_r), FUNC(ati_rage128_vga_device::dac_data_w));
}

void ati_rage128_vga_device::palette_update()
{
	for (int i = 0; i < 256; i++)
	{
		const u32 c = m_palette[0][i & m_dac_mask];
		set_pen_color(i, (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
	}
}

void ati_rage128_vga_device::set_dac_cntl(u32 data)
{
	m_dac_8bit = BIT(data, 8);
	m_dac_pal2 = BIT(data, 5);
	if (m_dac_mask != (data >> 24))
	{
		m_dac_mask = data >> 24;
		vga.dac.mask = m_dac_mask;
		vga.dac.dirty = 1;
	}
}

u8 ati_rage128_vga_device::dac_mask_r() { return m_dac_mask; }

void ati_rage128_vga_device::dac_mask_w(u8 data)
{
	m_dac_mask = data;
	vga.dac.mask = data;
	vga.dac.dirty = 1;
}

u8 ati_rage128_vga_device::dac_state_r() { return m_dac_reading ? 3 : 0; }

void ati_rage128_vga_device::dac_read_index_w(u8 data) { palette_read_index(data); }

u8 ati_rage128_vga_device::dac_write_index_r() { return m_dac_windex; }

void ati_rage128_vga_device::dac_write_index_w(u8 data) { palette_write_index(data); }

u8 ati_rage128_vga_device::dac_data_r()
{
	const u32 c = m_palette[m_dac_pal2 ? 1 : 0][m_dac_rindex];
	u8 v = u8(c >> (16 - 8 * m_dac_state));
	if (!m_dac_8bit)
		v >>= 2;
	if (!machine().side_effects_disabled() && ++m_dac_state == 3)
	{
		m_dac_state = 0;
		m_dac_rindex++;
	}
	return v;
}

void ati_rage128_vga_device::dac_data_w(u8 data)
{
	m_dac_loading[m_dac_state] = m_dac_8bit ? data : pal6bit(data & 0x3f);
	if (++m_dac_state == 3)
	{
		const int pal = m_dac_pal2 ? 1 : 0;
		m_palette[pal][m_dac_windex] = (u32(m_dac_loading[0]) << 16) | (u32(m_dac_loading[1]) << 8) | m_dac_loading[2];
		vga.dac.dirty = 1;
		m_dac_state = 0;
		m_dac_windex++;
	}
}

void ati_rage128_vga_device::palette_write_index(u8 data)
{
	m_dac_windex = data;
	m_dac_state = 0;
	m_dac_reading = false;
}

void ati_rage128_vga_device::palette_read_index(u8 data)
{
	m_dac_rindex = data;
	m_dac_state = 0;
	m_dac_reading = true;
}

// PALETTE_DATA writes a whole 24-bit entry at the write index and advances it
void ati_rage128_vga_device::palette_data_w(u32 data)
{
	u8 r = (data >> 16) & 0xff, g = (data >> 8) & 0xff, b = data & 0xff;
	if (!m_dac_8bit)
	{
		r = pal6bit(r & 0x3f);
		g = pal6bit(g & 0x3f);
		b = pal6bit(b & 0x3f);
	}
	const int pal = m_dac_pal2 ? 1 : 0;
	m_palette[pal][m_dac_windex] = (u32(r) << 16) | (u32(g) << 8) | b;
	vga.dac.dirty = 1;
	m_dac_windex++;
}

u32 ati_rage128_vga_device::palette_data_r()
{
	u32 c = m_palette[m_dac_pal2 ? 1 : 0][m_dac_rindex];
	if (!m_dac_8bit)
		c = (c >> 2) & 0x003f'3f3f;
	if (!machine().side_effects_disabled())
		m_dac_rindex++;
	return c;
}

void ati_rage128_vga_device::set_native(bool native)
{
	if (m_native == native)
		return;
	m_native = native;
	if (!native)
		recompute_params();
}

void ati_rage128_vga_device::recompute_params()
{
	// the native CRTC owns the screen while extended display mode is on
	if (!m_native)
		svga_device::recompute_params();
}

// MEM_VGA_WP_SEL/RP_SEL are taken as two 32 KiB page numbers, for the lower
// and upper halves of the 64 KiB VGA window, as on mach64.  They only take
// effect in packed pixel (chain 4) modes; planar modes use the pc_vga layout.
u32 ati_rage128_vga_device::bank_offset(offs_t offset, u32 sel) const
{
	const u32 page = BIT(offset, 15) ? (sel >> 16) : (sel & 0xffff);
	return ((page << 15) | (offset & 0x7fff)) % vga.svga_intf.vram_size;
}

uint8_t ati_rage128_vga_device::mem_r(offs_t offset)
{
	if (!BIT(vga.sequencer.data[4], 3) || (!m_wp_sel && !m_rp_sel))
		return svga_device::mem_r(offset);
	return vga.memory[bank_offset(offset & 0xffff, m_rp_sel)];
}

void ati_rage128_vga_device::mem_w(offs_t offset, uint8_t data)
{
	if (!BIT(vga.sequencer.data[4], 3) || (!m_wp_sel && !m_rp_sel))
	{
		svga_device::mem_w(offset, data);
		return;
	}
	vga.memory[bank_offset(offset & 0xffff, m_wp_sel)] = data;
}


/***************************************************************************
    Construction and configuration
***************************************************************************/

ati_rage128_device::ati_rage128_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock,
		const chip_info &chip, u32 subsystem)
	: pci_device(mconfig, type, tag, owner, clock)
	, m_vga(*this, "vga")
	, m_screen(*this, "screen")
	, read_gpio(*this, 0x0f)
	, write_gpio(*this)
	, write_irq(*this)
	, m_chip_flags(chip.flags)
	, m_vram_size(chip.vram_size)
#ifdef RAGE128_CAPTURE
	, m_capture_switch(*this, "CAPTURE")
#endif
{
	// all variants report revision 0 for now; see the TODO about revisions
	set_ids(0x1002'0000 | chip.device_id, 0x00, 0x03'0000, subsystem);
}

ati_rage128re_device::ati_rage128re_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128RE, tag, owner, clock, CHIP_RE)
{
}

ati_rage128rf_device::ati_rage128rf_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128RF, tag, owner, clock, CHIP_RF)
{
}

ati_rage128rk_device::ati_rage128rk_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128RK, tag, owner, clock, CHIP_RK)
{
}

ati_rage128rl_device::ati_rage128rl_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128RL, tag, owner, clock, CHIP_RL)
{
}

ati_rage128pd_device::ati_rage128pd_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128PD, tag, owner, clock, CHIP_PD)
{
}

ati_rage128pf_device::ati_rage128pf_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: ati_rage128_device(mconfig, ATI_RAGE128PF, tag, owner, clock, CHIP_PF)
{
}

ati_rage128_device::~ati_rage128_device()
{
}

void ati_rage128_device::device_add_mconfig(machine_config &config)
{
	SCREEN(config, m_screen);
	m_screen->set_raw(XTAL(25'174'800), 800, 0, 640, 525, 0, 480);
	m_screen->set_screen_update(FUNC(ati_rage128_device::screen_update));
	m_screen->screen_vblank().set(FUNC(ati_rage128_device::vblank_w));

	ATI_RAGE128_VGA(config, m_vga);
	m_vga->set_screen(m_screen);
	m_vga->set_vram_size(m_vram_size);
}

void ati_rage128_device::device_config_complete()
{
	// the VRAM size may have been changed after the VGA core was configured
	if (auto *const vga = m_vga.lookup())
		vga->set_vram_size(m_vram_size);
}

void ati_rage128_device::device_start()
{
	if (!m_vga->started())
		throw device_missing_dependencies();

	pci_device::device_start();

	add_map(0x400'0000, M_MEM | M_PREF, FUNC(ati_rage128_device::fb_map));
	add_map(0x100, M_IO, FUNC(ati_rage128_device::io_bar_map));
	add_map(REG_BAR_SIZE, M_MEM, FUNC(ati_rage128_device::mmio_map));

	intr_pin = 1;
	minimum_grant = 0x08;
	maximum_latency = 0x00;

	m_vram = m_vga->vram();
	m_vram_size = m_vga->vram_size();
	m_vram_mask = m_vram_size - 1;
	if (m_vram_size & m_vram_mask)
		fatalerror("%s: VRAM size must be a power of 2\n", tag());

	std::fill(std::begin(m_regs), std::end(m_regs), 0);
	std::fill(std::begin(m_pll), std::end(m_pll), 0);
	for (auto &w : m_pm4_microcode)
		w[0] = w[1] = 0;
	std::fill(std::begin(m_tex_palette), std::end(m_tex_palette), 0);
	m_tex_pal_index = 0;
	std::fill(std::begin(m_fog_table), std::end(m_fog_table), 0);
	std::fill(std::begin(m_packet), std::end(m_packet), 0);
	std::fill(std::begin(m_held), std::end(m_held), held_write{ });
	std::fill(std::begin(m_ib), std::end(m_ib), ib_state{ });
	std::fill(std::begin(m_i2c_fifo), std::end(m_i2c_fifo), 0);
	m_irq_state = false;
	m_cce_running = false;
	m_cce_fetched = false;
	gart_flush();
	m_surf_on = false;
	m_verts.reserve(256);

	m_host.span_lo = m_host.span_hi = 0;
	std::fill(std::begin(m_host_ring), std::end(m_host_ring), 0);
	m_vline_timer = timer_alloc(FUNC(ati_rage128_device::vline_tick), this);
	m_vsync_timer = timer_alloc(FUNC(ati_rage128_device::vsync_tick), this);
	m_idle_timer = timer_alloc(FUNC(ati_rage128_device::idle_tick), this);
	m_dma_timer = timer_alloc(FUNC(ati_rage128_device::dma_tick), this);
	m_dma_free = attotime::zero;
	m_flip_timer = timer_alloc(FUNC(ati_rage128_device::raster_tick), this);
	m_trig_timer = timer_alloc(FUNC(ati_rage128_device::raster_tick), this);
	m_engine_timer = timer_alloc(FUNC(ati_rage128_device::engine_tick), this);
	m_engine_work = 0.0f;

	m_renderer = std::make_unique<renderer>(*this, static_cast<render_client &>(*this), m_vram, m_vram_size, m_regs, m_tex_palette, m_fog_table);
	m_renderer->register_save();

	save_item(NAME(m_regs));
	save_item(NAME(m_pll));
	save_item(NAME(m_agp_command));
	save_item(NAME(m_pmcsr));
	save_item(NAME(m_crtc_offset_latched));
	save_item(NAME(m_flip_pending));
	save_item(NAME(m_trig_inside));
	save_item(NAME(m_frame_count));
	save_item(NAME(m_int_status));
	save_item(NAME(m_crtc_vblank_save));
	save_item(NAME(m_irq_state));
	save_item(NAME(m_native_mode));
	save_item(NAME(m_cursor_offset));
	save_item(NAME(m_i2c_scl));
	save_item(NAME(m_i2c_sda));
	save_item(NAME(m_i2c_cntl0));
	save_item(NAME(m_i2c_cntl1));
	save_item(NAME(m_i2c_fifo));
	save_item(NAME(m_i2c_fifo_count));
	save_item(NAME(m_i2c_fifo_rd));
	save_item(NAME(m_dst_offset));
	save_item(NAME(m_dst_pitch));
	save_item(NAME(m_src_offset));
	save_item(NAME(m_src_pitch));
	save_item(NAME(m_dst_tile));
	save_item(NAME(m_rect_left));
	save_item(NAME(m_src_tile));
	save_item(NAME(m_dst_x));
	save_item(NAME(m_dst_y));
	save_item(NAME(m_src_x));
	save_item(NAME(m_src_y));
	save_item(NAME(m_dst_width));
	save_item(NAME(m_dst_height));
	save_item(NAME(m_sc_left));
	save_item(NAME(m_sc_right));
	save_item(NAME(m_sc_top));
	save_item(NAME(m_sc_bottom));
	save_item(NAME(m_src_sc_right));
	save_item(NAME(m_src_sc_bottom));
	save_item(NAME(m_gmc));
	save_item(NAME(m_dp_cntl));
	save_item(NAME(m_dp_datatype));
	save_item(NAME(m_dp_mix));
	save_item(NAME(m_host.active));
	save_item(NAME(m_host.mono));
	save_item(NAME(m_host.byte_aligned));
	save_item(NAME(m_host.x));
	save_item(NAME(m_host.y));
	save_item(NAME(m_host.start_x));
	save_item(NAME(m_host.col));
	save_item(NAME(m_host.row));
	save_item(NAME(m_host.width));
	save_item(NAME(m_host.height));
	save_item(NAME(m_host.x_step));
	save_item(NAME(m_host.y_step));
	save_item(NAME(m_host.byte_acc));
	save_item(NAME(m_host.byte_count));
	save_item(NAME(m_host.ring_pos));
	save_item(NAME(m_host.need));
	save_item(NAME(m_host.pend));
	save_item(NAME(m_host.npend));
	save_item(NAME(m_host.started));
	save_item(NAME(m_host.packet));
	save_item(NAME(m_host.blk_valid));
	save_item(NAME(m_host.blk));
	save_item(NAME(m_host.blk_data));
	save_item(NAME(m_host_ring));
	save_item(NAME(m_pm4_microcode));
	save_item(NAME(m_cce_24bpp));
	save_item(NAME(m_pm4_ucode_addr));
	save_item(NAME(m_pm4_ucode_high));
	save_item(NAME(m_pm4_ucode_read));
	save_item(NAME(m_packet));
	save_item(NAME(m_packet_count));
	save_item(NAME(m_packet_header));
	save_item(NAME(m_packet_remaining));
	save_item(NAME(m_stalled));
	save_item(NAME(m_engine_behind));
	save_item(NAME(m_engine_free));
	save_item(NAME(m_dma_free));
	save_item(STRUCT_MEMBER(m_held, reg));
	save_item(STRUCT_MEMBER(m_held, data));
	save_item(STRUCT_MEMBER(m_held, mem_mask));
	save_item(STRUCT_MEMBER(m_held, ib_addr));
	save_item(NAME(m_held_head));
	save_item(NAME(m_held_count));
	save_item(STRUCT_MEMBER(m_ib, addr));
	save_item(STRUCT_MEMBER(m_ib, left));
	save_item(STRUCT_MEMBER(m_ib, header));
	save_item(STRUCT_MEMBER(m_ib, remaining));
	save_item(STRUCT_MEMBER(m_ib, count));
	save_item(NAME(m_ib_level));
	save_item(NAME(m_tex_palette));
	save_item(NAME(m_tex_pal_index));
	save_item(NAME(m_fog_table));
}

void ati_rage128_device::device_pre_save()
{
	pci_device::device_pre_save();

	// get everything rendered into the saved VRAM
	m_renderer->wait_for_render();
}

void ati_rage128_device::device_stop()
{
#ifdef RAGE128_CAPTURE
	if (m_capture)
		capture_end("machine stopped", false);
#endif
	m_renderer.reset();
	pci_device::device_stop();
}

// Primitives queued before the load no longer belong to this timeline.
// TODO: a batch still rendering when the state is restored can land on
// top of the restored VRAM; the screen update waits every frame, so the
// window is short.
void ati_rage128_device::device_post_load()
{
	pci_device::device_post_load();
	m_renderer->discard();
	m_host.span_lo = 0;
	m_host.span_hi = ~0U;

	// screen timing is derived from the restored CRTC and PLL registers
	m_cfg_htotal = 0;
	update_mode();
	gart_flush();
	update_surfaces();
}

void ati_rage128_device::device_reset()
{
	m_renderer->reset();
	pci_device::device_reset();
	if (m_irq_state)
		write_irq(CLEAR_LINE);

	command = 0x0000;
	// Capabilities list, medium DEVSEL.  On the PCI Rage 128 GL, Open Firmware reports
	// fast-back-to-back but not 66mhz-capable; the PCI VR and Pro are assumed to match.
	status = (m_chip_flags & CHIP_AGP) ? 0x0230 : 0x0290;
	m_agp_command = 0;
	m_pmcsr = 0;

	std::fill(std::begin(m_regs), std::end(m_regs), 0);
	std::fill(std::begin(m_pll), std::end(m_pll), 0);

	// As read from the Apple PCI card, before anything had written to it.  A PCI reset
	// leaves most of the 2D engine's registers and the brush alone, and they hold
	// garbage at power-on; here they start from something sensible.
	m_regs[CONFIG_CNTL / 4] = 0;
	m_regs[CONFIG_XSTRAP / 4] = 0x0000'2442;
	m_regs[CONFIG_BONDS / 4] = 0x0000'000e;
	m_regs[MEM_CNTL / 4] = 0x0800'0300;
	m_regs[BUS_CNTL / 4] = 0x880f'4f41;     // bus mastering disabled (bit 6)
	m_regs[AGP_CNTL / 4] = 0x0070'0000;
	m_regs[AGP_APER_OFFSET / 4] = AGP_WINDOW_BASE;  // read-only
	m_regs[PCI_GART_PAGE / 4] = 1;          // PCI GART disabled
	m_regs[BM_CHUNK_0_VAL / 4] = 0x0000'00ff;
	m_regs[BM_QUEUE_FREE_STATUS / 4] = BM_QUEUE_IDLE;
	m_regs[SURFACE_DELAY / 4] = 0x0000'0131;
	m_regs[DAC_CNTL / 4] = 0xff00'0000;      // DAC mask all on
	m_regs[CRTC_EXT_CNTL / 4] = 0x00e0'0000;
	m_regs[CRTC_GEN_CNTL / 4] = 0x0400'0000; // VGA mode, memory requests off
	m_regs[OV0_SCALE_CNTL / 4] = 0x80ff'0000;
	m_regs[PC_GUI_MODE / 4] = 0x0000'0102;
	m_regs[TRI_LIN_CNTL / 4] = 0x0000'00f0;
	m_regs[PM4_BUFFER_CNTL / 4] = 0;        // non-PM4
	m_regs[PM4_MICRO_CNTL / 4] = PM4_MICRO_FREERUN; // Mac OS 9 relies on this
	m_regs[PLANE_3D_MASK_C / 4] = 0xffff'ffff;
	m_regs[DP_WRITE_MASK / 4] = 0xffff'ffff;
	m_regs[CLR_CMP_MASK / 4] = 0xffff'ffff;
	m_regs[DEFAULT_SC_BOTTOM_RIGHT / 4] = 0x1fff'1fff;
	m_regs[GPIO_MONID / 4] = 0;

	m_regs[MEM_SDRAM_MODE_REG / 4] = 0x0030'0000;   // as read from a real card at power-on

	// The PLL control registers power up asleep and held in reset, as on a real
	// card.  The dividers and clock sources, 0 on a real card, resemble a
	// BIOS-initialised card instead, so that drivers which read them back (Linux on
	// PowerPC does) get sane numbers.  The reference divider is the one ATI's NT
	// miniport uses for a 29.5 MHz crystal.
	m_pll[PLL_CLK_PIN_CNTL] = 0x0000'00f7;
	m_pll[PLL_PPLL_CNTL] = 0x0000'cc00 | PLL_CNTL_RESET | PLL_CNTL_SLEEP;
	m_pll[PLL_XPLL_CNTL] = 0x0000'cc00 | PLL_CNTL_RESET | PLL_CNTL_SLEEP;
	m_pll[PLL_XDLL_CNTL] = 0x000b'000b;
	m_pll[PLL_MPLL_CNTL] = 0x0000'cc00 | PLL_CNTL_RESET | PLL_CNTL_SLEEP;
	m_pll[PLL_AGP_PLL_CNTL] = 0x0c77'0000;
	m_pll[PLL_FCP_CNTL] = 0x0000'0404;
	m_pll[PLL_PLL_TEST_CNTL] = 0x0000'0200;
	m_pll[PLL_PPLL_REF_DIV] = REF_DIV_DEFAULT;
	m_pll[PLL_PPLL_DIV_3] = 0x0003'01b5;     // VCO 201.4 MHz / 8 = 25.18 MHz
	m_pll[PLL_VCLK_ECP_CNTL] = 0x0000'0003;  // VCLK from PPLL, ECP divider 1
	m_pll[PLL_X_MPLL_REF_FB_DIV] = 0x004c'4c1e;
	m_pll[PLL_XCLK_CNTL] = 0x0000'0002;
	m_pll[PLL_MCLK_CNTL] = 0x0000'0000;

	m_vga->set_dac_cntl(m_regs[DAC_CNTL / 4]);
	m_vga->set_banks(0, 0);
	m_vga->set_native(false);

	m_crtc_offset_latched = 0;
	m_flip_pending = false;
	m_trig_inside = false;
	m_frame_count = 0;
	m_int_status = 0;
	m_crtc_vblank_save = false;
	m_irq_state = false;
	m_native_mode = false;
	m_cfg_htotal = m_cfg_vtotal = m_cfg_hdisp = m_cfg_vdisp = 0;
	m_cfg_pclk = 0;
	m_cursor_offset = 0;

	m_i2c_scl = m_i2c_sda = 1;
	m_i2c_cntl0 = m_i2c_cntl1 = 0;
	m_i2c_fifo_count = m_i2c_fifo_rd = 0;

	m_pm4_ucode_addr = m_pm4_ucode_high = 0;
	m_pm4_ucode_read[0] = m_pm4_ucode_read[1] = 0;
	m_tex_pal_index = 0;
	m_packet_count = 0;
	m_packet_header = 0;
	m_packet_remaining = 0;
	m_cce_24bpp = false;
	gart_flush();
	update_surfaces();

	gui_power_on();
	m_vline_timer->adjust(attotime::never);
	m_vsync_timer->adjust(attotime::never);
	m_idle_timer->adjust(attotime::never);
	m_dma_timer->adjust(attotime::never);
	m_dma_free = attotime::zero;
	m_flip_timer->adjust(attotime::never);
	m_trig_timer->adjust(attotime::never);
	update_irq();
}


/***************************************************************************
    PCI configuration space
***************************************************************************/

uint8_t ati_rage128_device::capptr_r()
{
	return (m_chip_flags & CHIP_AGP) ? 0x50 : 0x5c;
}

void ati_rage128_device::config_map(address_map &map)
{
	pci_device::config_map(map);

	// AGP capability (AGP parts only) and power management capability
	map(0x50, 0x57).lr32(NAME([this] (offs_t offset) -> u32 { return config_mirror_r(0x50 + offset * 4); }));
	map(0x58, 0x5b).lrw32(
		NAME([this] () -> u32 { return config_mirror_r(0x58); }),
		NAME([this] (offs_t offset, u32 data, u32 mem_mask) {
			if (m_chip_flags & CHIP_AGP)
			{
				COMBINE_DATA(&m_agp_command);
				m_agp_command &= 0x1f00'0307;
			}
		}));
	map(0x5c, 0x5f).lr32(NAME([this] () -> u32 { return config_mirror_r(0x5c); }));
	map(0x60, 0x63).lrw32(
		NAME([this] () -> u32 { return m_pmcsr; }),
		NAME([this] (offs_t offset, u32 data, u32 mem_mask) {
			if (ACCESSING_BITS_0_15)
				m_pmcsr = data & 0x0003;
		}));
}

// the register aperture mirrors the configuration header at 0xf00
u32 ati_rage128_device::config_mirror_r(u32 reg)
{
	switch (reg & 0xfc)
	{
	case 0x00: return main_id;
	case 0x04: return command | (u32(status) << 16);
	case 0x08: return (pclass << 8) | revision;
	case 0x0c: return u32(header_type_r()) << 16;
	case 0x10: case 0x14: case 0x18: case 0x1c: case 0x20: case 0x24:
		return address_base_r((reg & 0xfc) / 4 - 4);
	case 0x2c: return subsystem_id;
	case 0x30: return expansion_rom_base;
	case 0x34: return capptr_r();
	case 0x3c: return intr_line | (u32(intr_pin) << 8) | (u32(minimum_grant) << 16) | (u32(maximum_latency) << 24);
	case 0x50: return (m_chip_flags & CHIP_AGP) ? (0x02 | (0x5c << 8) | (0x10 << 16)) : 0;
	case 0x54: return (m_chip_flags & CHIP_AGP) ? ((0x1fU << 24) | (1U << 9) | ((m_chip_flags & CHIP_AGP4X) ? 0x7 : 0x3)) : 0;
	case 0x58: return (m_chip_flags & CHIP_AGP) ? m_agp_command : 0;
	case 0x5c: return 0x01 | (0x0202U << 16);      // PM, end of list, v1.1, D1 supported (not D2)
	case 0x60: return m_pmcsr;
	default: return 0;
	}
}


/***************************************************************************
    Address maps and apertures
***************************************************************************/

void ati_rage128_device::fb_map(address_map &map)
{
	map(0x000'0000, 0x3ff'ffff).rw(FUNC(ati_rage128_device::fb_r), FUNC(ati_rage128_device::fb_w));
}

void ati_rage128_device::mmio_map(address_map &map)
{
	map(0x0000, REG_BAR_SIZE - 1).rw(FUNC(ati_rage128_device::mmio_r), FUNC(ati_rage128_device::mmio_w));
	map(0x03b0, 0x03df).m(m_vga, FUNC(ati_rage128_vga_device::io_map));
	map(MMIO_SIZE + 0x03b0, MMIO_SIZE + 0x03df).m(m_vga, FUNC(ati_rage128_vga_device::io_map));
}

// BAR1 mirrors the first 256 bytes of the register aperture
void ati_rage128_device::io_bar_map(address_map &map)
{
	map(0x00, 0xff).rw(FUNC(ati_rage128_device::mmio_r), FUNC(ati_rage128_device::mmio_w));
}

void ati_rage128_device::legacy_io_map(address_map &map)
{
	map(0x00, 0x2f).m(m_vga, FUNC(ati_rage128_vga_device::io_map));
}

void ati_rage128_device::map_extra(uint64_t memory_window_start, uint64_t memory_window_end, uint64_t memory_offset, address_space *memory_space,
		uint64_t io_window_start, uint64_t io_window_end, uint64_t io_offset, address_space *io_space)
{
	// a VGA-class device decodes the legacy ranges whenever its decoders are enabled
	if (BIT(command, 1))
	{
		memory_space->install_readwrite_handler(memory_offset + 0xa'0000, memory_offset + 0xb'ffff,
				read8sm_delegate(*this, FUNC(ati_rage128_device::vga_mem_r)), write8sm_delegate(*this, FUNC(ati_rage128_device::vga_mem_w)));
	}

	if (BIT(command, 0))
		io_space->install_device(io_offset + 0x3b0, io_offset + 0x3df, *this, &ati_rage128_device::legacy_io_map);
}

// BAR0: two 32 MiB apertures onto the same memory, each with its own swapper
u32 ati_rage128_device::fb_r(offs_t offset, u32 mem_mask)
{
	return aperture_r(offset << 2, true);
}

void ati_rage128_device::fb_w(offs_t offset, u32 data, u32 mem_mask)
{
	aperture_w(offset << 2, data, mem_mask, true);
}

// the VGA window sees VRAM too, so it waits for 3D rendering like the apertures
u8 ati_rage128_device::vga_mem_r(offs_t offset)
{
	m_renderer->wait_for_render();
	return m_vga->mem_r(offset);
}

void ati_rage128_device::vga_mem_w(offs_t offset, u8 data)
{
	m_renderer->wait_for_render();
	m_vga->mem_w(offset, data);
}

// The SURFACEn windows only apply to the linear apertures, not to MM_DATA.
u32 ati_rage128_device::aperture_r(u32 byte_addr, bool surfaces)
{
	const int swap = BIT(m_regs[CONFIG_CNTL / 4], BIT(byte_addr, 25) ? 2 : 0, 2);
	u32 addr = byte_addr & m_vram_mask & ~3U;
	if (surfaces && m_surf_on)
		addr = surface_xlate(addr);
	m_renderer->wait_for_vram_read(addr);
	return aperture_swap(get_u32le(&m_vram[addr]), swap);
}

void ati_rage128_device::aperture_w(u32 byte_addr, u32 data, u32 mem_mask, bool surfaces, bool swapper)
{
	const int swap = swapper ? BIT(m_regs[CONFIG_CNTL / 4], BIT(byte_addr, 25) ? 2 : 0, 2) : 0;
	u32 addr = byte_addr & m_vram_mask & ~3U;
	if (surfaces && m_surf_on)
		addr = surface_xlate(addr);
	m_renderer->wait_for_vram_write(addr);
	// Mode 3 ORs lanes together.  A real card ORs in whatever is on the byte
	// lanes outside the access too (usually zero, not always); take it as zero.
	data = aperture_swap(data & mem_mask, swap);
	mem_mask = aperture_swap(mem_mask, swap);
	u32 v = get_u32le(&m_vram[addr]);
	COMBINE_DATA(&v);
	put_u32le(&m_vram[addr], v);
#ifdef RAGE128_CAPTURE
	if (m_capture)
		m_capture->vram(addr, mem_mask, data);
#endif
}

// A CPU access inside an enabled SURFACEn window (lower bound inclusive, upper
// exclusive) sees the tiled surface as linear at the window's pitch.  Dword
// accesses never cross a 64-byte tile column, since every pitch is a multiple of 64.
u32 ati_rage128_device::surface_xlate(u32 addr) const
{
	for (int n = 0; n < 4; n++)
	{
		const u32 pitch = SURFACE_PITCH[m_regs[(SURFACE0_INFO + n * 0x10) / 4] & 0x1f];
		const u32 lower = m_regs[(SURFACE0_LOWER_BOUND + n * 0x10) / 4] & 0x03ff'ffff;
		const u32 upper = m_regs[(SURFACE0_UPPER_BOUND + n * 0x10) / 4] & 0x03ff'ffff;
		if (!pitch || (addr < lower) || (addr >= upper))
			continue;
		const u32 off = addr - lower;
		return (lower + tile_offset(off % pitch, off / pitch, pitch, tile_swap(lower, pitch))) & m_vram_mask;
	}
	return addr;
}

void ati_rage128_device::update_surfaces()
{
	m_surf_on = false;
	for (int n = 0; n < 4; n++)
	{
		const u32 info = m_regs[(SURFACE0_INFO + n * 0x10) / 4];
		if (SURFACE_PITCH[info & 0x1f])
			m_surf_on = true;
		LOGTILE("SURFACE%d: %08x-%08x, info %08x (%u bytes per line%s)\n", n,
				m_regs[(SURFACE0_LOWER_BOUND + n * 0x10) / 4], m_regs[(SURFACE0_UPPER_BOUND + n * 0x10) / 4], info,
				SURFACE_PITCH[info & 0x1f], SURFACE_PITCH[info & 0x1f] ? ", tiled" : ", off");
	}
}

u32 ati_rage128_device::mmio_r(offs_t offset, u32 mem_mask)
{
	return host_reg_r(offset << 2, mem_mask);
}

void ati_rage128_device::mmio_w(offs_t offset, u32 data, u32 mem_mask)
{
	host_reg_w(offset << 2, data, mem_mask);
}

// Register accesses from the bus (both register apertures and BAR1) go through
// the APER_REG_ENDIAN swapper; MM_DATA's indirect accesses don't swap again.
u32 ati_rage128_device::host_reg_r(u32 reg, u32 mem_mask)
{
	if (!BIT(m_regs[CONFIG_CNTL / 4], 4))
		return reg_r(reg, mem_mask);
	return swapendian_int32(reg_r(reg, swapendian_int32(mem_mask)));
}

void ati_rage128_device::host_reg_w(u32 reg, u32 data, u32 mem_mask)
{
	if (!BIT(m_regs[CONFIG_CNTL / 4], 4))
		engine_w(reg, data, mem_mask);
	else
		engine_w(reg, swapendian_int32(data), swapendian_int32(mem_mask));
}

// A register write from the host.  Those from 0x1000 on go through the engine's command
// FIFO, so with a WAIT_UNTIL or a busy engine holding it up they queue behind it, as does
// an indirect buffer; the others take effect at once.  The CCE's packets also wait while
// it's stopped.
void ati_rage128_device::engine_w(u32 reg, u32 data, u32 mem_mask)
{
	reg &= (MMIO_SIZE - 1) & ~3;
	u32 target = reg;
	if ((reg == MM_DATA) && !BIT(m_regs[MM_INDEX / 4], 31))
		target = m_regs[MM_INDEX / 4] & (MMIO_SIZE - 1) & ~3;

	const bool engine = (target >= 0x1000) || (target == PM4_IW_INDSIZE);
	if ((held_up() && engine) || (!cce_freerun() && pm4_fifo_window(target)))
	{
		if (m_held_count >= HELD_MAX)
		{
			// the bus would be held up here; not expected, as drivers check for room first
			logerror("too many register writes held up (WAIT_UNTIL %08x, PM4_MICRO_CNTL %08x%s)\n", m_regs[WAIT_UNTIL / 4], m_regs[PM4_MICRO_CNTL / 4],
					m_engine_behind ? ", engine busy" : "");
			while (held_up() && (m_held_count >= HELD_MAX))
			{
				if (m_engine_behind)
					m_engine_behind = false;
				else
					m_regs[WAIT_UNTIL / 4] = 0;
				cce_run();
			}
			if (m_held_count >= HELD_MAX)
				return;
		}
		held_write &w = m_held[(m_held_head + m_held_count++) % HELD_MAX];
		w.reg = target;
		w.data = data;
		w.mem_mask = mem_mask;
		w.ib_addr = m_regs[PM4_IW_INDOFF / 4];
		cce_run();
	}
	else
	{
#ifdef RAGE128_CAPTURE
		capture_host_write(target, data, mem_mask);
#endif
		reg_w(reg, data, mem_mask);
		engine_settle();
		if (m_stalled)
			cce_run();
	}
}

// Turn the work collected into time.  The engine starts on it when it's done with what it has,
// and once it has too much, nothing goes on until it's finished.
void ati_rage128_device::engine_settle()
{
	if (m_engine_work <= 0.0f)
		return;
	const attotime now = machine().time();
	m_engine_free = std::max(m_engine_free, now) + attotime::from_double(m_engine_work / ENGINE_CLOCK);
	m_engine_work = 0.0f;
	const attotime left = m_engine_free - now;
	if (left > ENGINE_QUEUE)
	{
		m_engine_behind = true;
		m_engine_timer->adjust(left);
	}
}

TIMER_CALLBACK_MEMBER(ati_rage128_device::engine_tick)
{
	m_engine_behind = false;
	cce_run();
}

/***************************************************************************
    Register file
***************************************************************************/

u32 ati_rage128_device::reg_r(u32 reg, u32 mem_mask)
{
	reg &= (MMIO_SIZE - 1) & ~3;

	if (reg >= PCI_MIRROR && reg < PCI_MIRROR + 0x100)
		return config_mirror_r(reg - PCI_MIRROR);

	if (reg >= BRUSH_DATA0 && reg <= BRUSH_DATA63)
		return m_regs[reg / 4];

	switch (reg)
	{
	case MM_INDEX:
		return m_regs[MM_INDEX / 4];

	case MM_DATA:
	{
		// the register index wraps at the register file, so MM_INDEX can
		// point at itself (it reads back) or at MM_DATA (not known; 0 here)
		const u32 index = m_regs[MM_INDEX / 4];
		if (BIT(index, 31))
			return aperture_r(index & 0x7fff'ffff, false);
		const u32 target = index & (MMIO_SIZE - 1) & ~3;
		if (target == MM_DATA)
			return 0;
		return reg_r(target, mem_mask);
	}

	case CLOCK_CNTL_DATA:
		return pll_r(m_regs[CLOCK_CNTL_INDEX / 4] & 0x3f);

	case GEN_INT_STATUS:
		return m_int_status | (gui_active() ? 0 : INT_GUI_IDLE);

	case CRTC_STATUS:
	{
		const bool vblank = m_native_mode ? m_screen->vblank() : m_vga->vga_mode_vblank();
		// bit 2 is set in odd lines and bit 3 in odd frames, which here start with line 0
		return (vblank ? 1 : 0) | (m_crtc_vblank_save ? 2 : 0) | (BIT(m_screen->vpos(), 0) << 2) | (BIT(m_frame_count - (vblank ? 1 : 0), 0) << 3);
	}

	case CRTC_VLINE_CRNT_VLINE:
	{
		const u32 vpos = m_screen->vpos();
		return (m_regs[reg / 4] & 0x7ff) | ((vpos & 0x7ff) << 16);
	}

	case CRTC_GUI_TRIG_VLINE:
		return m_regs[reg / 4] | (m_trig_inside ? 0x8000'0000 : 0);

	case CRTC_OFFSET:
		return m_regs[reg / 4] | (m_flip_pending ? CRTC_OFFSET_PENDING : 0);

	case CRTC_CRNT_FRAME:
		return m_frame_count & 0x1f'ffff;

	case SNAPSHOT_VH_COUNTS:
		return (m_screen->hpos() & 0x7ff) | ((m_screen->vpos() & 0x7ff) << 16);

	case SNAPSHOT_F_COUNT:
		return m_frame_count;

	case GPIO_MONID:
	{
		const int pins = monid_pins() & read_gpio();
		return (m_regs[reg / 4] & ~0x0000'0f00) | (pins << 8);
	}

	case I2C_CNTL_0:
		return m_i2c_cntl0;

	case I2C_CNTL_1:
		return m_i2c_cntl1;

	case I2C_DATA:
	{
		u8 data = 0xff;
		if (m_i2c_fifo_rd < m_i2c_fifo_count)
		{
			data = m_i2c_fifo[m_i2c_fifo_rd];
			if (!machine().side_effects_disabled())
				m_i2c_fifo_rd++;
		}
		return data;
	}

	case PALETTE_INDEX:
		return m_vga->palette_write_index_r() | (u32(m_vga->palette_read_index_r()) << 16);

	case PALETTE_DATA:
		return m_vga->palette_data_r();

	case CONFIG_CNTL:
		// chip revision in bits 20:16, not the PCI revision
		return (m_regs[reg / 4] & 0x0000'ffff) | (CHIP_REVISION << 16);

	case CONFIG_MEMSIZE:
		return m_vram_size;

	case CONFIG_MEMSIZE_EMBEDDED:
		return 0;

	case CONFIG_APER_0_BASE:
		return bank_infos[0].adr & ~0x3ff'ffffU;

	case CONFIG_APER_1_BASE:
		return (bank_infos[0].adr & ~0x3ff'ffffU) + 0x200'0000;

	case CONFIG_APER_SIZE:
		return 0x200'0000;

	case CONFIG_REG_1_BASE:
		return (bank_infos[2].adr & ~(REG_BAR_SIZE - 1)) + MMIO_SIZE;

	case CONFIG_REG_APER_SIZE:
		return MMIO_SIZE;

	case PC_NGUI_CTLSTAT:
		// flushes complete instantly; the status bits 31:24 aren't stored (reg_w)
		return m_regs[reg / 4] & ~0x8000'00ffU;

	case PC_GUI_CTLSTAT:
		return m_regs[reg / 4] & ~0x8000'00ffU;

	case GUI_STAT:
		// 64 free FIFO slots and idle, unless something holds up the commands, the
		// engine still has work, or a host data rectangle started through the
		// registers waits for data (see host_data_w()).  A real card then reads
		// 0xac000040, and 0xad000040 before a mono transfer has started drawing
		// (pcipoke, rage128_2d_host.py r128_host_stream).
		if (held_up())
			return stalled_status(64 - std::min<u32>(std::max<u32>(cce_waiting(), 1) - 1, 64));
		if ((m_host.active || m_host.npend) && !m_host.packet)
			return 0xac00'0040 | (m_host.started ? 0 : 0x0100'0000);
		if (m_held_count)
			return stalled_status(64);
		return (engine_busy() ? 0x8000'0000 : 0) | 64;

	case PM4_FIFO_FREE:
		// The Mac OS 9 resource manager polls bits 7:0 (or 8:0) here for free PIO
		// FIFO entries before each submission, waiting for at least 6 or for the
		// size of what it's about to send.  It writes 0 here when it resets the CCE.
		return (m_regs[reg / 4] & ~0x1ffU) | std::min<u32>(pm4_fifo_free(), 0xff);

	case PM4_STAT:
		// Bits 11:0 are the free FIFO entries and bit 31 is busy.  Packets run
		// as soon as they arrive, so except behind a WAIT_UNTIL or a busy engine or
		// with the CCE stopped the whole FIFO is free and the CCE idle.  Mac OS X
		// waits for at least 6 free entries in mode 7 before each submission and
		// silently drops the buffer if it never sees them.
		if (held_up() || m_held_count)
			return stalled_status(pm4_fifo_free());
		return (engine_busy() ? 0x8000'0000 : 0) | pm4_fifo_depth();

	case PM4_BUFFER_ADDR:
		return 0;       // on a real card, with the ring running too

	case PM4_MICROCODE_ADDR:
		return m_pm4_ucode_addr;

	case PM4_MICROCODE_RADDR:
		return 0;

	case PM4_MICROCODE_DATAH:
		return m_pm4_ucode_read[0];

	case PM4_MICROCODE_DATAL:
	{
		const u32 data = m_pm4_ucode_read[1];
		if (!machine().side_effects_disabled())
		{
			m_pm4_ucode_addr = (m_pm4_ucode_addr + 1) & 0xff;
			std::copy_n(m_pm4_microcode[m_pm4_ucode_addr], 2, m_pm4_ucode_read);
		}
		return data;
	}

	case PM4_MICRO_CNTL:
		// Bits 13:0 follow what the microengine is doing: 0x3fff idle, 5 stopped with
		// packets waiting, 0 held up by the engine.
		if (!m_held_count && !m_ib_level)
			return m_regs[reg / 4] | 0x3fff;
		return m_regs[reg / 4] | (cce_freerun() ? 0 : 5);

	case OV0_REG_LOAD_CNTL:
		// LOCK_READBACK follows LOCK, the scaler accepts updates immediately.
		// Mac OS X spins on it before programming the overlay.
		return (m_regs[reg / 4] & 0x7) | (BIT(m_regs[reg / 4], 0) ? 0x8 : 0);

	case BM_QUEUE_STATUS:
		return dma_busy() ? BM_QUEUE_BUSY : BM_QUEUE_IDLE;

	case TEX_PALETTE_WR_INDEX:
		return (m_regs[reg / 4] & ~0xffU) | m_tex_pal_index;

	case DST_OFFSET:            return m_dst_offset;
	case DST_PITCH:             return m_dst_pitch | (m_regs[reg / 4] & 0x7'0000);
	case SRC_OFFSET:            return m_src_offset;
	case SRC_PITCH:             return m_src_pitch;
	// DST_PITCH_OFFSET, SRC_PITCH_OFFSET, DST_Y_X, SC_TOP_LEFT and SC_BOTTOM_RIGHT only
	// load the separate registers they're made of: on a real card they read 0, even
	// straight after a write (pcipoke, rage128_2d.py).  The other combined forms
	// (DST_X_Y, SRC_Y_X, the HEIGHT_WIDTH registers, ...) haven't been checked.
	case DST_PITCH_OFFSET:      return 0;
	case SRC_PITCH_OFFSET:      return 0;
	case DST_X:                 return m_dst_x & 0x3fff;
	case DST_Y:                 return m_dst_y & 0x3fff;
	case SRC_X:                 return m_src_x & 0x3fff;
	case SRC_Y:                 return m_src_y & 0x3fff;
	case DST_Y_X:               return 0;
	case DST_X_Y:               return (u32(m_dst_x & 0xffff) << 16) | (m_dst_y & 0xffff);
	case TEX_CNTL:              return reg_r(TEX_CNTL_C, mem_mask);
	case SCALE_DST_X_Y:         return 0;
	case SCALE_DST_HEIGHT_WIDTH: return 0;
	case SRC_Y_X:               return (u32(m_src_y & 0xffff) << 16) | (m_src_x & 0xffff);
	case SRC_X_Y:               return (u32(m_src_x & 0xffff) << 16) | (m_src_y & 0xffff);
	case DST_WIDTH:             return m_dst_width;
	case DST_HEIGHT:            return m_dst_height;
	case DST_HEIGHT_WIDTH:      return (m_dst_height << 16) | m_dst_width;
	case DST_WIDTH_HEIGHT:      return (m_dst_width << 16) | m_dst_height;
	case SC_LEFT:               return m_sc_left & 0x3fff;
	case SC_RIGHT:              return m_sc_right & 0x3fff;
	case SC_TOP:                return m_sc_top & 0x3fff;
	case SC_BOTTOM:             return m_sc_bottom & 0x3fff;
	case SC_TOP_LEFT:           return 0;
	case SC_BOTTOM_RIGHT:       return 0;
	case SRC_SC_RIGHT:          return m_src_sc_right & 0x3fff;
	case SRC_SC_BOTTOM:         return m_src_sc_bottom & 0x3fff;
	case SRC_SC_BOTTOM_RIGHT:   return (u32(m_src_sc_bottom & 0xffff) << 16) | (m_src_sc_right & 0xffff);
	case DP_GUI_MASTER_CNTL:    return gmc_r();

	// the 3D context copies of 2D registers are write-only; the bits these two
	// keep (pcipoke, rage128_2d_gmc.py r128_gmc_readback)
	case DST_PITCH_OFFSET_C:
	case DP_GUI_MASTER_CNTL_C:
	case SC_TOP_LEFT_C:
	case SC_BOTTOM_RIGHT_C:     return 0;
	case FOG_TABLE_DATA:        return m_fog_table[m_regs[FOG_TABLE_INDEX / 4] & ((m_regs[MISC_3D_STATE_CNTL_REG / 4] & 0x300) ? 0xff : 1)];
	case MISC_3D_STATE_CNTL_REG: return m_regs[reg / 4] & 0xc7ff'73ff;
	case Z_STEN_CNTL_C:         return m_regs[reg / 4] & 0x0777'7076;
	case SETUP_CNTL_PM4:        return m_regs[SETUP_CNTL / 4];
	case DP_CNTL:               return (m_regs[reg / 4] & ~0x7U) | m_dp_cntl;
	case DP_DATATYPE:           return m_dp_datatype;
	case DP_MIX:                return m_dp_mix;
	case DP_CNTL_XDIR_YDIR_YMAJOR:
		return (BIT(m_dp_cntl, 2) << 2) | (BIT(m_dp_cntl, 1) << 15) | (BIT(m_dp_cntl, 0) << 31);

	default:
		return m_regs[reg / 4];
	}
}

void ati_rage128_device::reg_w(u32 reg, u32 data, u32 mem_mask)
{
	reg &= (MMIO_SIZE - 1) & ~3;

	// The configuration mirror is read-only, command register included: the
	// Mac OS X kext's bus master enable through MMIO 0xf04 does nothing on a
	// real card.
	if (reg >= PCI_MIRROR && reg < PCI_MIRROR + 0x100)
		return;

	const u32 old = m_regs[reg / 4];
	u32 val = old;
	COMBINE_DATA(&val);

	if (reg >= BRUSH_DATA0 && reg <= BRUSH_DATA63)
	{
		m_regs[reg / 4] = val;
		return;
	}

	// The interpolators' steps and starts, 9.16 without the last four bits.  They can't be written
	// while SCALE_3D_FN is 0 (pcipoke, rage128_2d_gradient.py r128_grad_regs).
	if (reg >= RED_X_INC && reg <= GRADIENT_LAST)
	{
		if (BIT(m_regs[MISC_3D_STATE_CNTL_REG / 4], 8, 2))
			m_regs[reg / 4] = val & ((((reg - RED_X_INC) / 4) % 3 == 2) ? 0x01ff'fff0 : 0x1fff'fff0);
		return;
	}

	if (reg >= DST_PITCH_OFFSET_C)
		m_engine_work += CLOCKS_STATE_REG + ((reg == TEX_CNTL_C) ? CLOCKS_TEX_CNTL : 0.0f);
	else if (reg == PC_GUI_CTLSTAT)
		m_engine_work += CLOCKS_PURGE;

	if (reg >= HOST_DATA0 && reg <= HOST_DATA_LAST)
	{
		m_regs[reg / 4] = val;
		host_data_w(val, reg == HOST_DATA_LAST);
		return;
	}

	// PIO FIFO window.  Linux and Mac OS X alternate between PM4_FIFO_DATA_EVEN and
	// _ODD, but the Mac OS 9 resource manager also writes packets to consecutive
	// addresses from 0x1000 (up to 0x1014 seen).  The window is 192 dwords on a real
	// card, where address bit 2 has to match the dword's place in the stream (pcipoke,
	// rage128_cce_pio.py); that isn't checked here.  What 0x1300-0x13ff leads to isn't
	// known.
	if (pm4_fifo_window(reg))
	{
		cce_write(val);
		return;
	}

	switch (reg)
	{
	// two views of the same fields: what was written last counts (pcipoke, rage128_3d_tri.py r128_3d_regs)
	case SCALE_3D_CNTL:
		m_regs[reg / 4] = val;
		m_regs[MISC_3D_STATE_CNTL_REG / 4] = (m_regs[MISC_3D_STATE_CNTL_REG / 4] & ~(SCALE_MISC_SAME | (SCALE_MISC_SHIFTED << 2)))
				| (val & SCALE_MISC_SAME) | ((val & SCALE_MISC_SHIFTED) << 2);
		return;

	case MISC_3D_STATE_CNTL_REG:
		m_regs[reg / 4] = val;
		m_regs[SCALE_3D_CNTL / 4] = (m_regs[SCALE_3D_CNTL / 4] & ~(SCALE_MISC_SAME | SCALE_MISC_SHIFTED))
				| (val & SCALE_MISC_SAME) | ((val >> 2) & SCALE_MISC_SHIFTED);
		return;

	// another way to write part of SETUP_CNTL
	case SETUP_CNTL_PM4:
		m_regs[SETUP_CNTL / 4] = (m_regs[SETUP_CNTL / 4] & ~SETUP_PM4_MASK) | (val & SETUP_PM4_MASK);
		return;

	case MM_DATA:
	{
		// VRAM writes through MM_DATA skip the aperture swapper, though reads use it
		const u32 index = m_regs[MM_INDEX / 4];
		const u32 target = index & (MMIO_SIZE - 1) & ~3;
		if (BIT(index, 31))
			aperture_w(index & 0x7fff'ffff, data, mem_mask, false, false);
		else if (target != MM_DATA && target != MM_INDEX)
			reg_w(target, data, mem_mask);
		return;
	}

	case CLOCK_CNTL_DATA:
		// A window onto the selected PLL register: a partial write leaves the
		// register's other bytes alone.  The Mac Open Firmware driver writes the
		// PLL registers a byte at a time.
		m_regs[reg / 4] = val;
		if (BIT(m_regs[CLOCK_CNTL_INDEX / 4], 7))
		{
			const int index = m_regs[CLOCK_CNTL_INDEX / 4] & 0x3f;
			u32 pll = pll_r(index);
			COMBINE_DATA(&pll);
			pll_w(index, pll);
		}
		return;

	case CLOCK_CNTL_INDEX:
		m_regs[reg / 4] = val & 0x3bf;
		if (BIT(old ^ val, 8, 2))
			update_mode();
		return;

	case MEM_VGA_WP_SEL:
	case MEM_VGA_RP_SEL:
		m_regs[reg / 4] = val;
		m_vga->set_banks(m_regs[MEM_VGA_WP_SEL / 4], m_regs[MEM_VGA_RP_SEL / 4]);
		return;

	case GEN_INT_CNTL:
		m_regs[reg / 4] = val & INT_CNTL_MASK;
		update_irq();
		return;

	case GEN_INT_STATUS:
		// write 1 to acknowledge
		m_int_status &= ~(data & mem_mask);
		update_irq();
		return;

	case CRTC_GEN_CNTL:
	case CRTC_EXT_CNTL:
		m_regs[reg / 4] = val;
		// EXT_DISP_EN, CRTC_EN, DISP_REQ_EN_B / HSYNC_DIS, VSYNC_DIS, DISPLAY_DIS
		if ((old ^ val) & ((reg == CRTC_GEN_CNTL) ? 0x0700'0000 : 0x0000'0700))
		{
			LOGCRTC("%s: %s %08x -> %08x (mask %08x), display %s\n", machine().describe_context(),
					(reg == CRTC_GEN_CNTL) ? "CRTC_GEN_CNTL" : "CRTC_EXT_CNTL", old, val, mem_mask, display_enabled() ? "on" : "blanked");
		}
		if (old != val)
			update_mode();
		return;

	case CRTC_H_TOTAL_DISP:
	case CRTC_H_SYNC_STRT_WID:
	case CRTC_V_TOTAL_DISP:
	case CRTC_V_SYNC_STRT_WID:
	case CRTC_PITCH:
		m_regs[reg / 4] = val;
		if (old != val)
			update_mode();
		if (reg == CRTC_V_SYNC_STRT_WID)
			arm_vsync_timer();
		return;

	case CRTC_OFFSET:
		if ((val ^ m_regs[reg / 4]) & 0x07ff'ffff)
		{
			m_renderer->frames().flips++;
#ifdef RAGE128_CAPTURE
			capture_shown();
#endif
		}
		m_regs[reg / 4] = val & ~CRTC_OFFSET_PENDING;
		m_flip_pending = true;      // even if it's the offset already in use
		update_flip();
		return;

	case CRTC_GUI_TRIG_VLINE:
		m_regs[reg / 4] = val & 0x07ff'07ff;
		arm_trig_timer();
		return;

	case CRTC_VLINE_CRNT_VLINE:
		m_regs[reg / 4] = val & 0x7ff;
		arm_vline_timer();
		return;

	case CRTC_STATUS:
		if (BIT(data & mem_mask, 1))
			m_crtc_vblank_save = false;
		return;

	case DAC_CNTL:
		m_regs[reg / 4] = val;
		m_vga->set_dac_cntl(val);
		return;

	case PALETTE_INDEX:
		m_regs[reg / 4] = val;
		if (ACCESSING_BITS_0_7)
			m_vga->palette_write_index(val & 0xff);
		if (ACCESSING_BITS_16_23)
			m_vga->palette_read_index((val >> 16) & 0xff);
		return;

	case PALETTE_DATA:
		m_vga->palette_data_w(val);
		return;

	case GPIO_MONID:
		m_regs[reg / 4] = val;
		m_i2c_scl = m_i2c_sda = 1;
		write_gpio(monid_pins());
		return;

	case I2C_CNTL_0:
		m_i2c_cntl0 = val & ~0x0000'0003;
		if (BIT(data & mem_mask, 0))     // write 1 clears DONE
			m_i2c_cntl0 &= ~1;
		if (BIT(val, 5))                 // soft reset
		{
			m_i2c_fifo_count = m_i2c_fifo_rd = 0;
			i2c_lines(1, 1);
		}
		if (BIT(val, 12))
			i2c_go();
		return;

	case I2C_CNTL_1:
		m_i2c_cntl1 = val;
		return;

	case I2C_DATA:
		if (m_i2c_fifo_rd >= m_i2c_fifo_count)
			m_i2c_fifo_count = m_i2c_fifo_rd = 0;
		if (m_i2c_fifo_count < I2C_FIFO_SIZE)
			m_i2c_fifo[m_i2c_fifo_count++] = val & 0xff;
		return;

	case CONFIG_CNTL:
		m_regs[reg / 4] = val & 0x0000'ffff;
		return;

	case CONFIG_MEMSIZE:
	case CONFIG_APER_0_BASE:
	case CONFIG_APER_1_BASE:
	case CONFIG_APER_SIZE:
	case CONFIG_REG_1_BASE:
	case CONFIG_REG_APER_SIZE:
	case CONFIG_XSTRAP:
	case CONFIG_BONDS:
	case GUI_STAT:
	case PM4_STAT:
		return;

	case GEN_RESET_CNTL:
		m_regs[reg / 4] = val;
		if (BIT(val, 0) && !BIT(old, 0))
		{
			LOGENGINE("GUI soft reset\n");
			gui_reset();
		}
		return;

	case CUR_OFFSET:
		m_regs[reg / 4] = val;
		// The cursor is fetched in whole 16-byte rows, so the low four bits are
		// ignored.  Both Mac OS 9 ndrvs put the image at 64 and add a row offset
		// for a cursor clipped at the top that only works if they're dropped: the
		// ROM ndrv adds yoff * 2, the "ATI Driver Update" one (yoff * 16) & 0xff.
		m_cursor_offset = val & 0x03ff'fff0;
		return;

	case OV0_SCALE_CNTL:
		m_regs[reg / 4] = val;
		if (BIT(val, 31))
			m_regs[reg / 4] &= 0x7fff'ffff;  // soft reset is self-clearing
		return;

	// CCE / PM4
	case PM4_BUFFER_CNTL:
		m_regs[reg / 4] = val;
		LOGCCE("%s: PM4_BUFFER_CNTL = %08x (mode %d, size 2^%d qwords)\n", machine().describe_context(), val, val >> 28, val & 0x1f);
		if (!cce_bm_mode() && !cce_pio_mode())
			m_packet_count = m_packet_remaining = 0;
		return;

	case PM4_BUFFER_DL_WPTR:
		m_regs[reg / 4] = val;
		cce_run();
		return;

	case PM4_BUFFER_DL_RPTR:
		m_regs[reg / 4] = val & 0x7fff'ffff;
		return;

	case PM4_MICRO_CNTL:
		m_regs[reg / 4] = val & ~0x3fffU;
		if (cce_freerun())
			cce_run();
		return;

	// The microcode store has 256 words of 5 + 32 bits and one address, for writing and
	// reading (pcipoke, rage128_cce_pio.py).  A write to DATAH is held until DATAL's
	// stores both halves.  Reads are a word ahead: writing RADDR fetches the word there,
	// and reading DATAL the one after the address it leaves.
	case PM4_MICROCODE_ADDR:
		m_pm4_ucode_addr = val & 0xff;
		return;

	case PM4_MICROCODE_RADDR:
		m_pm4_ucode_addr = val & 0xff;
		std::copy_n(m_pm4_microcode[m_pm4_ucode_addr], 2, m_pm4_ucode_read);
		return;

	case PM4_MICROCODE_DATAH:
		m_pm4_ucode_high = val & 0x1f;
		return;

	case PM4_MICROCODE_DATAL:
		m_pm4_microcode[m_pm4_ucode_addr][0] = m_pm4_ucode_high;
		m_pm4_microcode[m_pm4_ucode_addr][1] = val;
		m_pm4_ucode_addr = (m_pm4_ucode_addr + 1) & 0xff;
		return;

	case PM4_IW_INDOFF:
		m_regs[reg / 4] = val;
		return;

	case PM4_IW_INDSIZE:
		// Mac OS X sends INDOFF and INDSIZE as one two-register Type 0 packet
		// through the PIO FIFO, with the size masked to 23 bits
		m_regs[reg / 4] = val;
		cce_start_indirect(m_regs[PM4_IW_INDOFF / 4], val & 0x007f'ffff);
		return;

	// GUI engine
	// On a real card DST_OFFSET and DEFAULT_OFFSET keep bits 25:4 only, DST_PITCH
	// bits 9:0 and 18:16 and DEFAULT_PITCH bits 9:0 and 16 (what the high pitch
	// bits do isn't known).  A fill with DEFAULT_OFFSET 0x8004 lands at 0x8000.
	case DST_OFFSET:            m_dst_offset = val & 0x03ff'fff0; return;
	case DST_PITCH:
		m_dst_pitch = val & 0x3ff;
		m_regs[reg / 4] = val & 0x7'0000;
		return;
	case SRC_OFFSET:            m_src_offset = val & 0x03ff'ffff; return;
	case SRC_PITCH:             m_src_pitch = val & 0x3ff; return;
	case DST_PITCH_OFFSET:
		m_dst_offset = (val & 0x1f'ffff) << 5;
		m_dst_pitch = (val >> 21) & 0x3ff;
		if (BIT(val, 31) && !m_dst_tile)
			LOGTILE("2D destination tiled: DST_PITCH_OFFSET %08x\n", val);
		m_dst_tile = BIT(val, 31);
		return;
	case SRC_PITCH_OFFSET:
		m_src_offset = (val & 0x1f'ffff) << 5;
		m_src_pitch = (val >> 21) & 0x3ff;
		if (BIT(val, 31) && !m_src_tile)
			LOGTILE("2D source tiled: SRC_PITCH_OFFSET %08x\n", val);
		m_src_tile = BIT(val, 31);
		return;
	case DST_X:                 m_dst_x = s16(val & 0xffff); return;
	case DST_Y:                 m_dst_y = s16(val & 0xffff); return;
	case SRC_X:                 m_src_x = s16(val & 0xffff); return;
	case SRC_Y:                 m_src_y = s16(val & 0xffff); return;
	case DST_X_SUB:             m_dst_x = s32(val) >> 4; return;
	case DST_Y_SUB:             m_dst_y = s32(val) >> 4; return;
	case DST_Y_X:               m_dst_y = hi16s(val); m_dst_x = lo16s(val); return;
	case DST_X_Y:               m_dst_x = hi16s(val); m_dst_y = lo16s(val); return;
	case SRC_Y_X:               m_src_y = hi16s(val); m_src_x = lo16s(val); return;
	case SRC_X_Y:               m_src_x = hi16s(val); m_src_y = lo16s(val); return;
	case DST_WIDTH:             m_dst_width = val & 0x3fff; return;

	case DST_HEIGHT:
		m_dst_height = val & 0x3fff;
		gui_trigger_rect();
		return;
	case DST_HEIGHT_WIDTH:
	case DST_HEIGHT_WIDTH_8:
	case DST_HEIGHT_WIDTH_BW:
		m_dst_height = (val >> 16) & 0x3fff;
		m_dst_width = val & 0x3fff;
		gui_trigger_rect();
		return;
	case DST_WIDTH_HEIGHT:
		m_dst_width = (val >> 16) & 0x3fff;
		m_dst_height = val & 0x3fff;
		gui_trigger_rect();
		return;
	case DST_HEIGHT_Y:
		m_dst_height = (val >> 16) & 0x3fff;
		m_dst_y = lo16s(val);
		gui_trigger_rect();
		return;
	case DST_WIDTH_X:
	case DST_WIDTH_X_INCY:
		m_dst_width = (val >> 16) & 0x3fff;
		m_dst_x = lo16s(val);
		gui_trigger_rect();
		return;

	// Writing either length register draws a line.  DST_BRES_LNTH keeps bits
	// 13:0; DST_BRES_LNTH_SUB is the length in 1/16 pixel (bits 17:0, 14.4) and
	// loads DST_BRES_LNTH with its whole part (pcipoke, rage128_2d_line.py).
	case DST_BRES_LNTH:
		m_regs[reg / 4] = val & 0x3fff;
		gui_trigger_line();
		return;

	case DST_BRES_LNTH_SUB:
		m_regs[reg / 4] = val & 0x3'ffff;
		m_regs[DST_BRES_LNTH / 4] = (val >> 4) & 0x3fff;
		gui_trigger_line();
		return;

	// the bits a real card keeps (pcipoke, rage128_2d_line.py r128_line_regs)
	case DST_BRES_ERR:
	case DST_BRES_INC:
	case DST_BRES_DEC:
		m_regs[reg / 4] = val & 0xf'ffff;
		return;

	case BRUSH_Y_X:
		m_regs[reg / 4] = val & 0x1f'1f1f;
		return;

	case BRUSH_SCALE:
		m_regs[reg / 4] = val & 0xffff;
		return;

	case SC_LEFT:               m_sc_left = sc14(val); return;
	case SC_RIGHT:              m_sc_right = sc14(val); return;
	case SC_TOP:                m_sc_top = sc14(val); return;
	case SC_BOTTOM:             m_sc_bottom = sc14(val); return;
	case SC_TOP_LEFT:           m_sc_top = sc14(val >> 16); m_sc_left = sc14(val); return;
	case SC_BOTTOM_RIGHT:       m_sc_bottom = sc14(val >> 16); m_sc_right = sc14(val); return;
	case SRC_SC_RIGHT:          m_src_sc_right = sc14(val); return;
	case SRC_SC_BOTTOM:         m_src_sc_bottom = sc14(val); return;
	case SRC_SC_BOTTOM_RIGHT:   m_src_sc_bottom = sc14(val >> 16); m_src_sc_right = sc14(val); return;

	// A GMC write, or one to DP_GUI_MASTER_CNTL_C, also sets DP_CNTL's DST_X_DIR,
	// DST_Y_DIR and POLY_LINE (pcipoke, rage128_2d_line.py r128_line_dp_cntl,
	// rage128_2d_gmc.py r128_gmc_c_copies).  Kept out of gmc_w(): CCE packets
	// set the directions themselves.
	case DP_GUI_MASTER_CNTL:
		gmc_w(val);
		m_dp_cntl |= 3;
		m_regs[DP_CNTL / 4] |= DP_POLY_LINE;
		return;

	// The first four registers of the 3D context block (DST_PITCH_OFFSET_C,
	// DP_GUI_MASTER_CNTL_C, SC_TOP_LEFT_C, SC_BOTTOM_RIGHT_C) also load the 2D
	// engine's destination, GUI master control and scissor.  The Mac OS X
	// accelerator sets up its 2D blits through them alone: after its GUI soft
	// reset it never writes DP_GUI_MASTER_CNTL, so without this every rectangle
	// it draws has destination datatype 0.  On a real card the copies load their
	// twins with every side effect, DP_GUI_MASTER_CNTL_C's DP_CNTL bits included,
	// whatever SCALE_3D_FN is, and read 0 (pcipoke, rage128_2d_gmc.py
	// r128_gmc_c_copies).  It works the other way round too: see load_context().
	case DST_PITCH_OFFSET_C:
	case DP_GUI_MASTER_CNTL_C:
	case SC_TOP_LEFT_C:
	case SC_BOTTOM_RIGHT_C:
	{
		static constexpr u32 twins[4] = { DST_PITCH_OFFSET, DP_GUI_MASTER_CNTL, SC_TOP_LEFT, SC_BOTTOM_RIGHT };
		m_regs[reg / 4] = val;
		reg_w(twins[(reg - DST_PITCH_OFFSET_C) / 4], val, ~0U);
		return;
	}

	// one register with two addresses (pcipoke, rage128_3d_pipe.py r128_pipe_mask, r128_pipe_regs)
	case PLANE_3D_MASK_C:
	case DP_WRITE_MASK:
		m_regs[PLANE_3D_MASK_C / 4] = m_regs[DP_WRITE_MASK / 4] = val;
		return;

	case DP_CNTL:
		// directions and Y major in m_dp_cntl; the rest (DST_LAST_PEL) in m_regs.
		// A real card keeps bits 8:0, 15 and 17:16.
		m_regs[reg / 4] = val & 0x0003'81ff;
		m_dp_cntl = val & 0x7;
		return;

	case DP_CNTL_XDIR_YDIR_YMAJOR:
		m_dp_cntl = (BIT(val, 31) << 0) | (BIT(val, 15) << 1) | (BIT(val, 2) << 2);
		return;

	// the bits a real card keeps (pcipoke, rage128_2d.py)
	case DP_DATATYPE:
		m_dp_datatype = val & 0xe003'0f0f;
		return;

	case DP_MIX:
		m_dp_mix = val & 0x00ff'0700;
		return;

	case DEFAULT_OFFSET:
		m_regs[reg / 4] = val & 0x03ff'fff0;
		return;

	case DEFAULT_PITCH:
		m_regs[reg / 4] = val & 0x0001'03ff;
		return;

	case DEFAULT_SC_BOTTOM_RIGHT:
		m_regs[reg / 4] = val & 0x3fff'3fff;
		return;

	case CLR_CMP_CNTL:
		m_regs[reg / 4] = val & 0x0300'0707;
		return;

	case AUX_SC_CNTL:
		m_regs[reg / 4] = val & 0x3f;
		return;

	// the aux scissor rectangles keep 14 bits (pcipoke, rage128_2d_gmc.py)
	case AUX1_SC_LEFT + 0x00: case AUX1_SC_LEFT + 0x04: case AUX1_SC_LEFT + 0x08: case AUX1_SC_LEFT + 0x0c:
	case AUX1_SC_LEFT + 0x10: case AUX1_SC_LEFT + 0x14: case AUX1_SC_LEFT + 0x18: case AUX1_SC_LEFT + 0x1c:
	case AUX1_SC_LEFT + 0x20: case AUX1_SC_LEFT + 0x24: case AUX1_SC_LEFT + 0x28: case AUX1_SC_LEFT + 0x2c:
		m_regs[reg / 4] = val & 0x3fff;
		return;

	// bits 31:24 are status (DIRTY, BUSY...), not stored from a write
	case PC_NGUI_CTLSTAT:
	case PC_GUI_CTLSTAT:
		m_regs[reg / 4] = val & 0x00ff'ffff;
		return;

	case WAIT_UNTIL:
		// holds up the command stream until wait_done(); cce_run() goes on with it
		m_regs[reg / 4] = val & 0x07f0'0fff;
		m_stalled = true;
		LOGCCE("WAIT_UNTIL %08x\n", val);
		return;

	// Texture palette: an entry number, then data that auto-increments it.  The
	// palette keeps 16 bits an entry, and bits 13:12 of the index register say how
	// they're made: the data's low half as it is, or ARGB8888 cut to a 16-bit format.
	// On a card it shares its memory with the texture cache: entries written while the
	// source datatype isn't a palettised one are lost, and drawing with another format
	// overwrites some (rage128_2d_scaler.py r128_scaler_palette).  Not emulated.
	case TEX_PALETTE_WR_INDEX:
		m_regs[reg / 4] = val;
		m_tex_pal_index = val & 0xff;
		return;

	case TEX_PALETTE_WR:
	{
		m_regs[reg / 4] = val;
		u16 entry;
		switch (BIT(m_regs[TEX_PALETTE_WR_INDEX / 4], 12, 2))
		{
		case 1: entry = (BIT(val, 19, 5) << 11) | (BIT(val, 10, 6) << 5) | BIT(val, 3, 5); break;                           // RGB565
		case 2: entry = (BIT(val, 31) << 15) | (BIT(val, 19, 5) << 10) | (BIT(val, 11, 5) << 5) | BIT(val, 3, 5); break;    // ARGB1555
		case 3: entry = (BIT(val, 28, 4) << 12) | (BIT(val, 20, 4) << 8) | (BIT(val, 12, 4) << 4) | BIT(val, 4, 4); break;  // ARGB4444
		default: entry = val; break;
		}
		m_tex_palette[m_tex_pal_index++] = entry;
		return;
	}

	// Entries can't be written while SCALE_3D_FN is 0, but the index still moves on
	// (pcipoke, rage128_3d_fog.py).
	case FOG_TABLE_INDEX:
		m_regs[reg / 4] = val & 0xff;
		return;

	case FOG_TABLE_DATA:
		if (m_regs[MISC_3D_STATE_CNTL_REG / 4] & 0x300)
			m_fog_table[m_regs[FOG_TABLE_INDEX / 4]] = u8(val);
		m_regs[FOG_TABLE_INDEX / 4] = (m_regs[FOG_TABLE_INDEX / 4] + 1) & 0xff;
		return;

	// The scaler (pcipoke, rage128_2d_scaler.py r128_scaler_regs).  It's part of the 3D
	// engine's texture unit, and shares registers with it.
	case SCALE_SRC_HEIGHT_WIDTH:
		m_regs[reg / 4] = val & 0x07ff'0fff;
		return;

	case SCALE_PITCH:
		m_regs[reg / 4] = val & 0xc01f'01ff;
		return;

	case SCALE_HACC:
	case SCALE_VACC:
		m_regs[reg / 4] = val & 0x0fff'ffff;
		return;

	// both accumulators in half texels, and the two top bits of SCALE_PITCH
	case SCALE_START:
		m_regs[reg / 4] = val & 0x3000'0000;
		m_regs[SCALE_HACC / 4] = BIT(val, 0, 13) << 15;
		m_regs[SCALE_VACC / 4] = BIT(val, 16, 12) << 15;
		m_regs[SCALE_PITCH / 4] = (m_regs[SCALE_PITCH / 4] & 0x3fff'ffff) | (val & 0xc000'0000);
		return;

	// without the tile bits, which it clears
	case SCALE_OFFSET_0:
	case PRIM_TEX_0_OFFSET_C:
		m_regs[PRIM_TEX_0_OFFSET_C / 4] = val & ((reg == SCALE_OFFSET_0) ? TEX_OFFSET_MASK : ~0U);
		m_regs[SCALE_OFFSET_0 / 4] = val & TEX_OFFSET_MASK;
		return;

	case SCALE_COMBINE_CNTL:
	case PRIM_TEXTURE_COMBINE_CNTL_C:
		m_regs[SCALE_COMBINE_CNTL / 4] = m_regs[PRIM_TEXTURE_COMBINE_CNTL_C / 4] = val;
		return;

	// Bits 25:16 of both units' TEX_CNTL, the primary one's in bits 9:0.  The top two are the
	// colour key's function: values without them switch it off (rage128_3d_pipe.py r128_pipe_keys).
	case SCALE_3D_DATATYPE:
		m_regs[reg / 4] = val;
		m_regs[PRIM_TEX_CNTL_C / 4] = (m_regs[PRIM_TEX_CNTL_C / 4] & ~0x03ff'0000U) | (BIT(val, 0, 10) << 16);
		m_regs[SEC_TEX_CNTL_C / 4] = (m_regs[SEC_TEX_CNTL_C / 4] & ~0x03ff'0000U) | (val & 0x03ff'0000);
		m_regs[MISC_3D_STATE_CNTL_REG / 4] = (m_regs[MISC_3D_STATE_CNTL_REG / 4] & 0x3fff'ffff) | (val & 0xc000'0000);
		return;

	case PRIM_TEX_CNTL_C:
		m_regs[reg / 4] = val;
		m_regs[SCALE_3D_DATATYPE / 4] = (m_regs[SCALE_3D_DATATYPE / 4] & ~0x3ffU) | BIT(val, 16, 10);
		return;

	// TEX_CNTL_C by another address (pcipoke, rage128_2d_scaler.py r128_scaler_regs).  Mac OS X
	// writes the blend enable for its cursor here.
	case TEX_CNTL:
		reg_w(TEX_CNTL_C, val, ~0U);
		return;

	case SEC_TEX_CNTL_C:
		m_regs[reg / 4] = val;
		m_regs[SCALE_3D_DATATYPE / 4] = (m_regs[SCALE_3D_DATATYPE / 4] & ~0x03ff'0000U) | (val & 0x03ff'0000);
		return;

	case SCALE_DST_X_Y:
		m_dst_x = hi16s(val);
		m_dst_y = lo16s(val);
		return;

	case SCALE_DST_HEIGHT_WIDTH:
		m_regs[reg / 4] = val;
		scaler_blit();
		return;

	case BM_QUEUE_STATUS:
		return;

	case SURFACE0_LOWER_BOUND: case SURFACE0_UPPER_BOUND: case SURFACE0_INFO:
	case SURFACE0_LOWER_BOUND + 0x10: case SURFACE0_UPPER_BOUND + 0x10: case SURFACE0_INFO + 0x10:
	case SURFACE0_LOWER_BOUND + 0x20: case SURFACE0_UPPER_BOUND + 0x20: case SURFACE0_INFO + 0x20:
	case SURFACE0_LOWER_BOUND + 0x30: case SURFACE0_UPPER_BOUND + 0x30: case SURFACE0_INFO + 0x30:
		m_regs[reg / 4] = val;
		if (old != val)
			update_surfaces();
		return;

	case CRTC_OFFSET_CNTL:
		m_regs[reg / 4] = val;
		if (BIT(val, 15) && !BIT(old, 15))
			LOGTILE("CRTC_OFFSET_CNTL = %08x: tiled scanout not supported\n", val);
		update_flip();
		return;

	case AGP_APER_OFFSET:
		return;

	case PCI_GART_PAGE:
	case AGP_BASE:
		m_regs[reg / 4] = val & ((reg == AGP_BASE) ? 0xffc0'0000 : 0xffff'f001);
		gart_flush();
		return;

	case BM_GUI_TABLE:
		m_regs[reg / 4] = val;
		gui_dma_run(val & ~0xfU, BIT(val, 0));
		return;

	default:
		m_regs[reg / 4] = val;
		return;
	}
}


/***************************************************************************
    Clock synthesiser
***************************************************************************/

u32 ati_rage128_device::pll_r(int index)
{
	return m_pll[index & 0x1f];
}

void ati_rage128_device::pll_w(int index, u32 data)
{
	index &= 0x1f;      // the registers repeat from 0x20
	LOGCRTC("%s: PLL[%02x] = %08x\n", machine().describe_context(), index, data);
	switch (index)
	{
	case PLL_PPLL_REF_DIV:
		// atomic updates complete immediately, so the update bit never reads back as set
		m_pll[index] = data & ~0x8000;
		break;

	case PLL_PPLL_DIV_0:
	case PLL_PPLL_DIV_0 + 1:
	case PLL_PPLL_DIV_0 + 2:
	case PLL_PPLL_DIV_3:
		m_pll[index] = data & 0x0007'07ff;  // the update bit here too
		break;

	case PLL_PPLL_CNTL:
	case PLL_XPLL_CNTL:
	case PLL_MPLL_CNTL:
		m_pll[index] = data & ~PLL_CNTL_NOREAD;
		break;

	default:
		m_pll[index] = data;
		break;
	}

	if ((index >= PLL_PPLL_CNTL && index <= PLL_HTOTAL_CNTL))
		update_mode();
}

// pixel clock in Hz for the primary CRTC
double ati_rage128_device::pixel_clock() const
{
	const double ref = REF_CLOCK;
	const u32 source = m_pll[PLL_VCLK_ECP_CNTL] & 3;
	if (source == 0)
		return PCI_CLOCK / 8.0;     // as measured
	if (source != 3)
		return ref;

	const int sel = BIT(m_regs[CLOCK_CNTL_INDEX / 4], 8, 2);
	const u32 div = m_pll[PLL_PPLL_DIV_0 + sel];
	const u32 fb = div & 0x7ff;
	const int post = PLL_POST_DIV[BIT(div, 16, 3)];
	if (!post)
		return PCI_CLOCK;           // reserved in the manual; gives the PCI clock on a real card
	const u32 ref_div = m_pll[PLL_PPLL_REF_DIV] & 0x3ff;
	if (!fb || !ref_div)
		return 25'175'000.0;
	const double vco = ref * double(fb) / double(ref_div);
	if (vco < VCO_MIN || vco > VCO_MAX)
		LOGCRTC("PPLL VCO %.2f MHz is outside the 118-236 MHz range\n", vco / 1e6);
	return vco / double(post);
}


/***************************************************************************
    Display timing and interrupts
***************************************************************************/

void ati_rage128_device::update_mode()
{
	const u32 gen = m_regs[CRTC_GEN_CNTL / 4];
	const bool native = BIT(gen, 24);

	if (native != m_native_mode)
		LOGCRTC("%s display mode\n", native ? "native" : "VGA");
	m_native_mode = native;
	m_vga->set_native(native);

	if (!native)
	{
		// the VGA core has taken the screen back; force a reconfigure next time
		m_cfg_htotal = 0;
		return;
	}

	const u32 h = m_regs[CRTC_H_TOTAL_DISP / 4];
	const u32 v = m_regs[CRTC_V_TOTAL_DISP / 4];
	const int htotal = (BIT(h, 0, 9) + 1) * 8;
	const int hdisp = (BIT(h, 16, 8) + 1) * 8;
	const int vtotal = BIT(v, 0, 11) + 1;
	const int vdisp = BIT(v, 16, 11) + 1;

	if (htotal <= 8 || vtotal <= 1 || hdisp > htotal || vdisp > vtotal)
		return;

	const double pclk = pixel_clock();
	if (pclk <= 0.0)
		return;

	// cursor and blanking bits share CRTC_GEN_CNTL, so only reconfigure on a real timing change
	const u32 pclk_hz = u32(pclk);
	if (htotal == m_cfg_htotal && vtotal == m_cfg_vtotal && hdisp == m_cfg_hdisp && vdisp == m_cfg_vdisp && pclk_hz == m_cfg_pclk)
		return;
	m_cfg_htotal = htotal;
	m_cfg_vtotal = vtotal;
	m_cfg_hdisp = hdisp;
	m_cfg_vdisp = vdisp;
	m_cfg_pclk = pclk_hz;

	const rectangle visarea(0, hdisp - 1, 0, vdisp - 1);
	m_screen->configure(htotal, vtotal, visarea, attotime::from_ticks(u64(htotal) * vtotal, pclk_hz));
	LOGCRTC("native mode %dx%d (total %dx%d), %.3f MHz, format %d\n", hdisp, vdisp, htotal, vtotal, pclk / 1e6, BIT(gen, 8, 3));

	arm_vline_timer();
	arm_vsync_timer();
	arm_trig_timer();
	update_flip();
}

// The status bits latch whether they're enabled or not, and the interrupt line follows
// the enabled ones.  The CRTC's come up once at their line and stay clear once
// acknowledged, even in the same line; GUI_IDLE comes up whenever the engine is idle, so
// it can only be acknowledged while the engine is busy.
void ati_rage128_device::update_irq()
{
	if (!gui_active())
		m_int_status |= INT_GUI_IDLE;
	else if (!(m_int_status & INT_GUI_IDLE))
		m_idle_timer->adjust(std::max(m_engine_free - machine().time(), attotime::from_usec(20)));

	const bool state = (m_int_status & m_regs[GEN_INT_CNTL / 4]) != 0;
	if (state != m_irq_state)
	{
		m_irq_state = state;
		write_irq(state ? ASSERT_LINE : CLEAR_LINE);
	}
}

void ati_rage128_device::vblank_w(int state)
{
	if (!state)
		return;

	m_frame_count++;
	m_crtc_vblank_save = true;

	m_int_status |= INT_CRTC_VBLANK | (m_native_mode ? 0 : INT_CRTC_VSYNC);
	update_irq();
#ifdef RAGE128_CAPTURE
	capture_vblank();
#endif
}

TIMER_CALLBACK_MEMBER(ati_rage128_device::idle_tick)
{
	update_irq();
}

// VSYNC comes up at the end of the line in CRTC_V_SYNC_STRT_WID, well after VBLANK
void ati_rage128_device::arm_vsync_timer()
{
	const int line = m_regs[CRTC_V_SYNC_STRT_WID / 4] & 0x7ff;
	if (!m_native_mode || (line >= m_screen->height()))
		m_vsync_timer->adjust(attotime::never);
	else
		m_vsync_timer->adjust(m_screen->time_until_pos((line + 1) % m_screen->height()));
}

TIMER_CALLBACK_MEMBER(ati_rage128_device::vsync_tick)
{
	if (m_native_mode)
	{
		m_int_status |= INT_CRTC_VSYNC;
		update_irq();
		m_vsync_timer->adjust(m_screen->frame_period());
	}
}

// VLINE comes up at the end of its line, so also if it's set to the current one
void ati_rage128_device::arm_vline_timer()
{
	const int line = m_regs[CRTC_VLINE_CRNT_VLINE / 4] & 0x7ff;
	if (line >= m_screen->height())
	{
		m_vline_timer->adjust(attotime::never);
		return;
	}
	m_vline_timer->adjust(m_screen->time_until_pos((line + 1) % m_screen->height()));
}

TIMER_CALLBACK_MEMBER(ati_rage128_device::vline_tick)
{
	m_int_status |= INT_CRTC_VLINE;
	update_irq();
	// the same line comes round once per frame
	m_vline_timer->adjust(m_screen->frame_period());
}

// A write to CRTC_OFFSET is pending until the frame's last line, not just the start
// of vertical blank, or with OFFSET_FLIP_CNTL set until the next horizontal blank
// (here at once).  With OFFSET_LOCK set it stays pending until that's written clear.
void ati_rage128_device::update_flip()
{
	const int last = m_screen->height() - 1;
	if (!m_flip_pending || (m_regs[CRTC_OFFSET / 4] & CRTC_OFFSET_LOCK))
		m_flip_timer->adjust(attotime::never);
	else if (BIT(m_regs[CRTC_OFFSET_CNTL / 4], 16) || (m_screen->vpos() >= last))
	{
		finish_flip();
		if (m_stalled)
			cce_run();
	}
	else
		m_flip_timer->adjust(m_screen->time_until_pos(last), last);
}

void ati_rage128_device::finish_flip()
{
	m_flip_timer->adjust(attotime::never);
	m_flip_pending = false;
	m_crtc_offset_latched = m_regs[CRTC_OFFSET / 4] & 0x07ff'ffff;
}

// CRTC_GUI_TRIG_VLINE's window, for WAIT_UNTIL: entered when the raster gets to START
// (bits 10:0) and left after END (26:16), nothing else.  Setting it around the current
// line doesn't enter it before the next frame, and moving it away while the raster is
// inside doesn't leave it before the new END has passed.
void ati_rage128_device::trig_lines(int &enter, int &leave) const
{
	const int start = m_regs[CRTC_GUI_TRIG_VLINE / 4] & 0x7ff, end = BIT(m_regs[CRTC_GUI_TRIG_VLINE / 4], 16, 11);
	const int height = m_screen->height();
	enter = (start < height) ? start : -1;
	leave = (end < height) ? ((end + 1) % height) : -1;
}

void ati_rage128_device::arm_trig_timer()
{
	int enter, leave;
	trig_lines(enter, leave);
	const attotime until_enter = (enter >= 0) ? m_screen->time_until_pos(enter) : attotime::never;
	const attotime until_leave = (leave >= 0) ? m_screen->time_until_pos(leave) : attotime::never;
	if (until_enter < until_leave)
		m_trig_timer->adjust(until_enter, enter);
	else
		m_trig_timer->adjust(until_leave, leave);
}

// A line where a flip is due, or the raster gets to an end of the window.  Whichever
// timer comes first does both, as a WAIT_UNTIL wants its conditions in the same line.
TIMER_CALLBACK_MEMBER(ati_rage128_device::raster_tick)
{
	if (m_flip_pending && !(m_regs[CRTC_OFFSET / 4] & CRTC_OFFSET_LOCK))
	{
		if (param == m_screen->height() - 1)
			finish_flip();
		else
			update_flip();      // in case the screen's height has changed since
	}

	int enter, leave;
	trig_lines(enter, leave);
	u32 edges = 0;
	if (m_trig_inside && (param == leave))
	{
		m_trig_inside = false;
		edges |= WAIT_FE_CRTC_VLINE;
	}
	if (param == enter)
	{
		m_trig_inside = true;
		edges |= WAIT_RE_CRTC_VLINE;
	}
	arm_trig_timer();

	if (m_stalled)
		cce_run(edges);
}


/***************************************************************************
    Screen update
***************************************************************************/

// The display is blanked with CRTC_EN clear (CRTC_GEN_CNTL bit 25) or
// CRTC_DISPLAY_DIS set (CRTC_EXT_CNTL bit 10), which is what aty128fb and the
// X.Org r128 driver use for blanking and DPMS.  CRTC_DISP_REQ_EN_B (CRTC_GEN_CNTL
// bit 26) only gates the CRTC's memory requests and isn't treated as a blank.
bool ati_rage128_device::display_enabled() const
{
	return BIT(m_regs[CRTC_GEN_CNTL / 4], 25) && !BIT(m_regs[CRTC_EXT_CNTL / 4], 10);
}

u32 ati_rage128_device::screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	m_renderer->log_progress(m_frame_count);

	if (!m_native_mode)
	{
		m_renderer->wait_for_render();
		return m_vga->screen_update(screen, bitmap, cliprect);
	}

	// wait only for queued drawing into the lines shown and the cursor image
	{
		const u32 pitch = BIT(m_regs[CRTC_PITCH / 4], 0, 10) * 8 * 4;     // at up to 32 bpp
		const s32 last = BIT(m_regs[CRTC_GEN_CNTL / 4], 0) ? (cliprect.bottom() >> 1) : cliprect.bottom();
		u32 lo, hi;
		m_renderer->rows_span(m_crtc_offset_latched, pitch, 1, 0, last, 0, lo, hi);
		m_renderer->wait_for_scanout(lo, hi);
		m_renderer->wait_for_vram_span(m_cursor_offset & m_vram_mask, (m_cursor_offset & m_vram_mask) + 64 * 16, false);
	}
	const auto scanout = m_renderer->lock_scanout();

	// TODO: blank when !display_enabled().  Not done for now: the Mac OS 9 ROM ndrv
	// saves and restores CRTC_GEN_CNTL byte 3 with an unaligned 32-bit read around
	// its monitor sense, and this appears to be mishandled outside the device (CRTC_EN
	// ends up clear).  Changes are still logged under LOG_CRTC.
	draw_native(bitmap, cliprect);
	draw_cursor(bitmap, cliprect);
	return 0;
}

void ati_rage128_device::draw_native(bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	const u32 gen = m_regs[CRTC_GEN_CNTL / 4];
	const int format = BIT(gen, 8, 3);
	const bool dblscan = BIT(gen, 0);
	const u32 base = m_crtc_offset_latched;
	const u32 pitch_px = BIT(m_regs[CRTC_PITCH / 4], 0, 10) * 8;
	const u8 mask = m_vga->dac_mask();

	int bits;
	switch (format)
	{
	case 1: bits = 4; break;
	case 2: case 7: bits = 8; break;
	case 3: case 4: bits = 16; break;
	case 5: bits = 24; break;
	case 6: bits = 32; break;
	default:
		bitmap.fill(rgb_t::black(), cliprect);
		return;
	}
	const u32 pitch = pitch_px * bits / 8;

	// gamma: in the direct colour modes each component indexes the palette
	auto gamma = [this] (u8 r, u8 g, u8 b) -> u32 {
		return (m_vga->palette_entry(0, r) & 0xff'0000) | (m_vga->palette_entry(0, g) & 0x00'ff00) | (m_vga->palette_entry(0, b) & 0x00'00ff);
	};

	for (int y = cliprect.top(); y <= cliprect.bottom(); y++)
	{
		const int sy = dblscan ? (y >> 1) : y;
		const u32 line = base + sy * pitch;
		u32 *dst = &bitmap.pix(y, cliprect.left());

		for (int x = cliprect.left(); x <= cliprect.right(); x++)
		{
			u32 rgb = 0;
			switch (format)
			{
			case 1:
			{
				const u8 pix = m_vram[(line + (x >> 1)) & m_vram_mask];
				rgb = m_vga->palette_entry(0, (BIT(x, 0) ? (pix & 0x0f) : (pix >> 4)) & mask);
				break;
			}
			case 2:
				rgb = m_vga->palette_entry(0, m_vram[(line + x) & m_vram_mask] & mask);
				break;
			case 7:
			{
				// direct 3:3:2
				const u8 pix = m_vram[(line + x) & m_vram_mask];
				rgb = gamma(pal3bit(pix >> 5), pal3bit((pix >> 2) & 7), pal2bit(pix & 3));
				break;
			}
			case 3:
			{
				const u32 pix = get_u16le(&m_vram[(line + x * 2) & m_vram_mask]);
				rgb = gamma(BIT(pix, 10, 5) << 3, BIT(pix, 5, 5) << 3, BIT(pix, 0, 5) << 3);
				break;
			}
			case 4:
			{
				const u32 pix = get_u16le(&m_vram[(line + x * 2) & m_vram_mask]);
				rgb = gamma(BIT(pix, 11, 5) << 3, BIT(pix, 5, 6) << 2, BIT(pix, 0, 5) << 3);
				break;
			}
			case 5:
			{
				const u32 pix = get_u24le(&m_vram[(line + x * 3) & m_vram_mask]);
				rgb = gamma(pix >> 16, pix >> 8, pix);
				break;
			}
			case 6:
			{
				const u32 pix = get_u32le(&m_vram[(line + x * 4) & m_vram_mask]);
				rgb = gamma(pix >> 16, pix >> 8, pix);
				break;
			}
			}
			*dst++ = rgb;
		}
	}

	if (BIT(m_regs[OV0_SCALE_CNTL / 4], 30))
		draw_overlay(bitmap, cliprect, bits, base, pitch);
}

// Overlay scaler: composites a scaled RGB or YUV surface over the graphics
// using the graphics/video colour key functions.
void ati_rage128_device::draw_overlay(bitmap_rgb32 &bitmap, const rectangle &cliprect, int bits, u32 base, u32 pitch)
{
	const u32 cntl = m_regs[OV0_SCALE_CNTL / 4];
	const int srcfmt = BIT(cntl, 8, 4);
	const u32 start = m_regs[OV0_Y_X_START / 4];
	const u32 end = m_regs[OV0_Y_X_END / 4];
	const int x0 = start & 0x7ff, y0 = (start >> 16) & 0x7ff;
	const int x1 = end & 0x7ff, y1 = (end >> 16) & 0x7ff;
	if (x1 <= x0 || y1 <= y0)
		return;

	const u32 buf0 = m_regs[OV0_VID_BUF0_BASE_ADRS / 4] & 0x03ff'fff0;
	const u32 buf1 = m_regs[OV0_VID_BUF1_BASE_ADRS / 4] & 0x03ff'fff0;
	const u32 buf2 = m_regs[OV0_VID_BUF2_BASE_ADRS / 4] & 0x03ff'fff0;
	const u32 pitch0 = m_regs[OV0_VID_BUF_PITCH0_VALUE / 4] & 0xf'ffff;
	const u32 pitch1 = m_regs[OV0_VID_BUF_PITCH1_VALUE / 4] & 0xf'ffff;
	const int step_by = std::max<int>(1, m_regs[OV0_STEP_BY / 4] & 0x7);
	const u32 h_inc = (m_regs[OV0_H_INC / 4] & 0x3fff) << (step_by - 1);  // 4.12
	const u32 v_inc = m_regs[OV0_V_INC / 4] & 0x03ff'ffff;                 // 6.20
	const int src_left = BIT(m_regs[OV0_P1_X_START_END / 4], 16, 4);

	const u32 key = m_regs[OV0_KEY_CNTL / 4];
	const u32 gkey = m_regs[OV0_GRAPHICS_KEY_CLR / 4], gmsk = m_regs[OV0_GRAPHICS_KEY_MSK / 4];
	const u32 vkey = m_regs[OV0_VIDEO_KEY_CLR / 4], vmsk = m_regs[OV0_VIDEO_KEY_MSK / 4];

	auto keyfn = [] (int fn, u32 a, u32 b, u32 m) -> bool {
		switch (fn & 7)
		{
		case 0: return false;
		case 1: return true;
		case 4: return (a & m) == (b & m);
		case 5: return (a & m) != (b & m);
		default: return false;
		}
	};

	auto yuv = [] (int y, int u, int v) -> u32 {
		const float yy = 1.164f * (y - 16);
		const float uu = u - 128.0f, vv = v - 128.0f;
		return (u32(clamp8(yy + 1.596f * vv)) << 16) | (u32(clamp8(yy - 0.813f * vv - 0.391f * uu)) << 8) | clamp8(yy + 2.018f * uu);
	};

	const int ymin = std::max(y0, cliprect.top()), ymax = std::min(y1 - 1, cliprect.bottom());
	const int xmin = std::max(x0, cliprect.left()), xmax = std::min(x1 - 1, cliprect.right());

	for (int y = ymin; y <= ymax; y++)
	{
		const u32 sy = u32((u64(y - y0) * v_inc) >> 20);
		const u32 gline = base + y * pitch;
		u32 *dst = &bitmap.pix(y);

		for (int x = xmin; x <= xmax; x++)
		{
			const u32 sx = src_left + u32((u64(x - x0) * h_inc) >> 12);

			// raw graphics pixel for the key comparison
			u32 graw = 0;
			switch (bits)
			{
			case 4: graw = (m_vram[(gline + (x >> 1)) & m_vram_mask] >> (BIT(x, 0) ? 0 : 4)) & 0xf; break;
			case 8: graw = m_vram[(gline + x) & m_vram_mask]; break;
			case 16: graw = get_u16le(&m_vram[(gline + x * 2) & m_vram_mask]); break;
			case 24: graw = get_u24le(&m_vram[(gline + x * 3) & m_vram_mask]); break;
			case 32: graw = get_u32le(&m_vram[(gline + x * 4) & m_vram_mask]) & 0xff'ffff; break;
			}

			u32 video = 0;
			switch (srcfmt)
			{
			case 3:
			{
				const u32 p = get_u16le(&m_vram[(buf0 + sy * pitch0 + sx * 2) & m_vram_mask]);
				video = (u32(pal5bit(p >> 10)) << 16) | (u32(pal5bit(p >> 5)) << 8) | pal5bit(p);
				break;
			}
			case 4:
			{
				const u32 p = get_u16le(&m_vram[(buf0 + sy * pitch0 + sx * 2) & m_vram_mask]);
				video = (u32(pal5bit(p >> 11)) << 16) | (u32(pal6bit(p >> 5)) << 8) | pal5bit(p);
				break;
			}
			case 6:
				video = get_u32le(&m_vram[(buf0 + sy * pitch0 + sx * 4) & m_vram_mask]) & 0xff'ffff;
				break;
			case 0xb:   // Y0 U Y1 V
			case 0xc:   // U Y0 V Y1
			{
				const u32 pair = buf0 + sy * pitch0 + (sx & ~1) * 2;
				const u8 *p = &m_vram[pair & m_vram_mask & ~3];
				int y_, u_, v_;
				if (srcfmt == 0xb)
				{
					y_ = BIT(sx, 0) ? p[2] : p[0];
					u_ = p[1];
					v_ = p[3];
				}
				else
				{
					y_ = BIT(sx, 0) ? p[3] : p[1];
					u_ = p[0];
					v_ = p[2];
				}
				video = yuv(y_, u_, v_);
				break;
			}
			case 0xa:   // planar 4:2:0, Y in buffer 0, U and V in buffers 1 and 2
			case 0x9:   // planar 4:1:0
			{
				const int sub = (srcfmt == 0xa) ? 1 : 2;
				const int y_ = m_vram[(buf0 + sy * pitch0 + sx) & m_vram_mask];
				const u32 cofs = (sy >> sub) * pitch1 + (sx >> sub);
				const int u_ = m_vram[(buf1 + cofs) & m_vram_mask];
				const int v_ = m_vram[(buf2 + cofs) & m_vram_mask];
				video = yuv(y_, u_, v_);
				break;
			}
			default:
				LOGUNIMPL("overlay source format %x not supported\n", srcfmt);
				return;
			}

			const bool gres = keyfn(BIT(key, 4, 3), graw, gkey, gmsk);
			const bool vres = keyfn(BIT(key, 0, 3), video, vkey, vmsk);
			const bool show_graphics = BIT(key, 8) ? (gres && vres) : (gres || vres);
			if (!show_graphics)
				dst[x] = video;
		}
	}
}

// 64x64 two-plane cursor: each 16 byte row is 64 AND bits then 64 XOR bits, MSB first
void ati_rage128_device::draw_cursor(bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	if (!BIT(m_regs[CRTC_GEN_CNTL / 4], 16))
		return;

	const u32 posn = m_regs[CUR_HORZ_VERT_POSN / 4];
	const u32 off = m_regs[CUR_HORZ_VERT_OFF / 4];
	const int px = (posn >> 16) & 0x7ff, py = posn & 0x7ff;
	const int xoff = (off >> 16) & 0x3f, yoff = off & 0x3f;
	const u32 clr0 = m_regs[CUR_CLR0 / 4] & 0xff'ffff;
	const u32 clr1 = m_regs[CUR_CLR1 / 4] & 0xff'ffff;
	const bool dblscan = BIT(m_regs[CRTC_GEN_CNTL / 4], 0);

	for (int row = 0; row < 64 - yoff; row++)
	{
		const u32 rowaddr = m_cursor_offset + row * 16;
		for (int rep = 0; rep < (dblscan ? 2 : 1); rep++)
		{
			const int y = py + (dblscan ? (row * 2 + rep) : row);
			if (y < cliprect.top() || y > cliprect.bottom())
				continue;
			u32 *const line = &bitmap.pix(y);

			for (int col = xoff; col < 64; col++)
			{
				const int x = px + col - xoff;
				if (x < cliprect.left() || x > cliprect.right())
					continue;
				const int bit = ~col & 7;
				const bool and_bit = BIT(m_vram[(rowaddr + (col >> 3)) & m_vram_mask], bit);
				const bool xor_bit = BIT(m_vram[(rowaddr + 8 + (col >> 3)) & m_vram_mask], bit);
				if (!and_bit)
					line[x] = xor_bit ? clr1 : clr0;
				else if (xor_bit)
					line[x] ^= 0x00ff'ffff;
			}
		}
	}
}


/***************************************************************************
    GPIO_MONID and the I2C engine
***************************************************************************/

// level the chip puts on each of the four MONID pins: driven low when the
// output is enabled with A=0, otherwise pulled up
int ati_rage128_device::monid_pins() const
{
	const u32 r = m_regs[GPIO_MONID / 4];
	int pins = 0;
	for (int i = 0; i < 4; i++)
	{
		const bool driven = BIT(r, 16 + i);
		pins |= (driven ? BIT(r, i) : 1) << i;
	}
	return pins;
}

// The I2C engine shares the DDC pins: SDA on MONID1, SCL on MONID2.  It works
// through a whole transaction at once.
void ati_rage128_device::i2c_lines(int scl, int sda)
{
	m_i2c_scl = scl;
	m_i2c_sda = sda;
	write_gpio(monid_pins() & ~((scl ? 0 : 0x4) | (sda ? 0 : 0x2)));
}

// one clock with SDA at the given level (1 to let the other end drive it); returns SDA
int ati_rage128_device::i2c_bit(int sda)
{
	i2c_lines(0, sda);
	i2c_lines(1, sda);
	const int level = sda & BIT(read_gpio(), 1);
	i2c_lines(0, sda);
	return level;
}

// returns whether the byte was acknowledged
bool ati_rage128_device::i2c_write(u8 data)
{
	for (int i = 7; i >= 0; i--)
		i2c_bit(BIT(data, i));
	return !i2c_bit(1);
}

u8 ati_rage128_device::i2c_read(bool ack)
{
	u8 data = 0;
	for (int i = 0; i < 8; i++)
		data = (data << 1) | i2c_bit(1);
	i2c_bit(ack ? 0 : 1);
	return data;
}

// I2C engine: a transaction is described by the FIFO contents and the
// address/data counts.  With START the first FIFO byte is the slave address.
void ati_rage128_device::i2c_go()
{
	const bool start = BIT(m_i2c_cntl0, 8);
	const bool stop = BIT(m_i2c_cntl0, 9);
	const bool receive = BIT(m_i2c_cntl0, 10);
	const u32 data_count = m_i2c_cntl1 & 0xf;

	m_i2c_cntl0 &= ~((1U << 12) | 0x3);

	// bytes queued by the host, consumed by this transaction
	u8 pos = m_i2c_fifo_rd;
	const u8 end = m_i2c_fifo_count;
	m_i2c_fifo_count = m_i2c_fifo_rd = 0;

	bool nack = false;
	if (start && (pos < end))
	{
		i2c_lines(m_i2c_scl, 1);
		i2c_lines(1, 1);
		i2c_lines(1, 0);
		i2c_lines(0, 0);
		const u8 addr = m_i2c_fifo[pos++];
		nack = !i2c_write((addr & 0xfe) | (receive ? 1 : 0));
		if (nack)
			LOGDDC("I2C engine: no ACK for address %02x\n", addr);
	}

	if (!nack && receive)
	{
		// the last byte before a stop isn't acknowledged
		const u32 count = data_count ? data_count : I2C_FIFO_SIZE;
		for (u32 i = 0; i < count; i++)
			m_i2c_fifo[m_i2c_fifo_count++] = i2c_read(!stop || (i < (count - 1)));
	}
	else if (!nack)
	{
		while (pos < end)
			i2c_write(m_i2c_fifo[pos++]);
	}

	if (stop || nack)
	{
		i2c_lines(m_i2c_scl, 0);
		i2c_lines(1, 0);
		i2c_lines(1, 1);
	}

	if (!nack)
		LOGDDC("I2C engine: %s complete\n", receive ? "read" : "write");
	m_i2c_cntl0 |= nack ? 0x3 : 0x1;    // DONE, and NACK
}


/***************************************************************************
    GUI (2D) engine

    Every operation runs to completion when its initiator register is
    written, so the FIFO always reports free and the engine idle.
***************************************************************************/

// Power-on state of the 2D engine's registers (not measured on a card).
void ati_rage128_device::gui_power_on()
{
	m_dst_offset = m_dst_pitch = m_src_offset = m_src_pitch = 0;
	m_dst_tile = m_src_tile = false;
	m_rect_left = 0;
	m_dst_x = m_dst_y = m_src_x = m_src_y = 0;
	m_dst_width = m_dst_height = 0;
	m_sc_left = m_sc_top = 0;
	m_sc_right = m_sc_bottom = 0x1fff;
	m_src_sc_right = m_src_sc_bottom = 0x1fff;
	m_gmc = 0;
	m_dp_cntl = 3;
	m_dp_datatype = 0;
	m_dp_mix = 0;
	gui_reset();
}

// GEN_RESET_CNTL SOFT_RESET_GUI.  On a real card it changes no register that
// reads back: GMC, DP_DATATYPE, DP_MIX, DP_CNTL, the DEFAULT_* registers,
// scissors, destination offset/pitch and position, colours, write mask,
// compare and aux scissors all survive it (pcipoke, rage128_2d.py
// r128_engine_reset).  Only state that can't be read goes: a host data
// transfer in progress, the packet parser, and a WAIT_UNTIL with what's behind it.
// It also sets FREERUN, as a PCI reset does (pcipoke, rage128_power.py).
void ati_rage128_device::gui_reset()
{
	// A transfer stopped partway through a row loses the aligned 16 bytes of VRAM
	// holding the last pixel drawn: the pixel cache line, apparently, not yet
	// written back (pcipoke, rage128_2d_host.py; stopped at a row's end, nothing).
	if (m_host.active && m_host.col && m_host.blk_valid)
	{
		m_renderer->wait_for_vram_span(m_host.blk, m_host.blk + 16, true);
		std::copy_n(m_host.blk_data, 16, &m_vram[m_host.blk]);
	}
	m_host = host_xfer();
	m_host.active = false;
	m_packet_count = 0;
	m_packet_remaining = 0;
	m_stalled = false;
	m_engine_behind = false;
	m_engine_free = attotime::zero;
	m_engine_work = 0.0f;
	m_held_head = m_held_count = 0;
	m_ib_level = 0;
	m_regs[PM4_MICRO_CNTL / 4] |= PM4_MICRO_FREERUN;
}

// DP_GUI_MASTER_CNTL is an alias for fields of DP_DATATYPE and DP_MIX, plus
// "load defaults" controls: a clear SRC/DST pitch-offset or clipping bit
// reloads that state from the DEFAULT_* registers.  CLR_CMP_CNTL_DIS,
// AUX_CLIP_DIS and WR_MSK_DIS work the same way: when the GMC is written with
// one set, the colour compare, the auxiliary scissors or the write mask are
// loaded with their "off" values, and register writes after the GMC still
// apply.  The VR/GL manual has WR_MSK_DIS "set" the write masks to 0xffffffff.
// The Mac OS 9 accelerator depends on it: it highlights the text of an icon
// name being edited with four fills, each sending a GMC with these bits set
// and then the write mask and colour compare state they draw with.  The
// compare mask going back to 0xffffffff with the compare is taken from that
// sequence, which only swaps the two colours if it does.
void ati_rage128_device::gmc_w(u32 data)
{
	m_gmc = data;

	// on a real card bit 15 (CONVERSION_TEMP) goes to DP_DATATYPE bit 31 too
	m_dp_datatype = (m_dp_datatype & ~0xc003'0f0fU)
			| BIT(data, 8, 4)
			| (BIT(data, 4, 4) << 8)
			| (BIT(data, 12, 2) << 16)
			| (BIT(data, 14) << 30)
			| (BIT(data, 15) << 31);
	m_dp_mix = (m_dp_mix & ~0x00ff'0700U) | (BIT(data, 24, 3) << 8) | (BIT(data, 16, 8) << 16);

	// Bits 27-30 load registers at the time of the write; writes after the GMC
	// still apply (pcipoke, rage128_2d_gmc.py r128_gmc_dis, r128_gmc_dis_draw,
	// r128_gmc_3d_fcn): bit 28 clears all of CLR_CMP_CNTL (CLR_CMP_SRC too),
	// bit 29 clears the aux scissor enables (bits 0, 2, 4; the mode bits and
	// rectangles stay), bit 30 sets DP_WRITE_MASK and CLR_CMP_MASK to all ones,
	// and bit 27 clear clears MISC_3D_STATE_CNTL_REG SCALE_3D_FN (bits 9:8).
	if (data & GMC_CLR_CMP_CNTL_DIS)
		m_regs[CLR_CMP_CNTL / 4] = 0;
	if (data & GMC_AUX_CLIP_DIS)
		m_regs[AUX_SC_CNTL / 4] &= ~0x15U;
	if (data & GMC_WR_MSK_DIS)
	{
		m_regs[PLANE_3D_MASK_C / 4] = m_regs[DP_WRITE_MASK / 4] = 0xffff'ffff;
		m_regs[CLR_CMP_MASK / 4] = 0xffff'ffff;
	}
	if (!(data & GMC_3D_FCN_EN))
	{
		m_regs[MISC_3D_STATE_CNTL_REG / 4] &= ~0x300U;
		m_regs[SCALE_3D_CNTL / 4] &= ~0xc0U;
	}

	const u32 def_ofs = m_regs[DEFAULT_OFFSET / 4] & 0x03ff'ffff;
	const u32 def_pitch = m_regs[DEFAULT_PITCH / 4] & 0x3ff;
	const u32 def_br = m_regs[DEFAULT_SC_BOTTOM_RIGHT / 4];

	if (!(data & GMC_SRC_PITCH_OFFSET_CNTL))
	{
		m_src_offset = def_ofs;
		m_src_pitch = def_pitch;
		m_src_tile = false;
	}
	if (!(data & GMC_DST_PITCH_OFFSET_CNTL))
	{
		m_dst_offset = def_ofs;
		m_dst_pitch = def_pitch;
		m_dst_tile = false;
	}
	// the default scissor loads all 14 bits of each edge (pcipoke,
	// rage128_2d_gmc.py r128_gmc_defaults)
	if (!(data & GMC_SRC_CLIPPING))
	{
		m_src_sc_right = sc14(def_br);
		m_src_sc_bottom = sc14(def_br >> 16);
	}
	if (!(data & GMC_DST_CLIPPING))
	{
		m_sc_left = 0;
		m_sc_top = 0;
		m_sc_right = sc14(def_br);
		m_sc_bottom = sc14(def_br >> 16);
	}

	LOGENGINE("GMC = %08x: brush %d dst %d src %d rop %02x source %d\n", data,
			BIT(data, 4, 4), BIT(data, 8, 4), BIT(data, 12, 2), BIT(data, 16, 8), BIT(data, 24, 3));
}

u32 ati_rage128_device::gmc_r() const
{
	// a real card reads bit 31 (LD_BRUSH_Y_X) as 0 and bit 15 from DP_DATATYPE bit 31
	return (m_gmc & 0x7800'000fU)
			| (BIT(m_dp_datatype, 8, 4) << 4)
			| (BIT(m_dp_datatype, 0, 4) << 8)
			| (BIT(m_dp_datatype, 16, 2) << 12)
			| (BIT(m_dp_datatype, 30) << 14)
			| (BIT(m_dp_datatype, 31) << 15)
			| (BIT(m_dp_mix, 16, 8) << 16)
			| (BIT(m_dp_mix, 8, 3) << 24);
}

int ati_rage128_device::dst_bpp() const
{
	return DTYPE_BYTES[m_dp_datatype & 0xf];
}

// Pitch is in units of 8 pixels; 24 bpp surfaces are programmed in units of 8
// bytes.  A real card rounds the pitch down to a multiple of 16 bytes, for the
// source, the destination and DEFAULT_PITCH alike: 3 or 5 units at 8 bpp (24 or
// 40 bytes) draw at 16 or 32 bytes per row (pcipoke, rage128_2d_blit.py; 24 bpp
// hasn't been checked).
u32 ati_rage128_device::dst_pitch_bytes() const
{
	const int bpp = dst_bpp();
	return ((bpp == 3) ? m_dst_pitch * 8 : m_dst_pitch * 8 * bpp) & ~15U;
}

u32 ati_rage128_device::src_pitch_bytes() const
{
	const int bpp = dst_bpp();
	return ((bpp == 3) ? m_src_pitch * 8 : m_src_pitch * 8 * bpp) & ~15U;
}

bool ati_rage128_device::clip_test(int x, int y) const
{
	if (x < m_sc_left || x > m_sc_right || y < m_sc_top || y > m_sc_bottom)
		return false;
	if (x < 0 || y < 0)
		return false;

	if (m_regs[AUX_SC_CNTL / 4] & 0x15)
	{
		const u32 cntl = m_regs[AUX_SC_CNTL / 4];
		bool any_or = false, or_hit = false;
		for (int i = 0; i < 3; i++)
		{
			if (!BIT(cntl, i * 2))
				continue;
			const u32 base = (AUX1_SC_LEFT + i * 0x10) / 4;
			const s32 l = sc14(m_regs[base + 0]), r = sc14(m_regs[base + 1]);
			const s32 t = sc14(m_regs[base + 2]), b = sc14(m_regs[base + 3]);
			const bool inside = (x >= l) && (x <= r) && (y >= t) && (y <= b);
			if (BIT(cntl, i * 2 + 1))
			{
				// NAND: draw outside the rectangle only
				if (inside)
					return false;
			}
			else
			{
				any_or = true;
				or_hit |= inside;
			}
		}
		if (any_or && !or_hit)
			return false;
	}
	return true;
}

// Returns false if the pattern leaves this pixel alone (transparent mono brush bit).
//
// Rectangles align every brush to the screen plus the BRUSH_Y_X origin.  Lines
// (line_ptr >= 0) read every brush along the line instead (pcipoke,
// rage128_2d_line.py r128_line_pattern): the column is the line pattern
// pointer, which starts at BRUSH_Y_X bits 20:16 and counts one per pixel
// (taken mod 8 or mod 32 for the brush's width), and the row is BRUSH_Y alone,
// never the screen position.  So 1x8 brushes draw one constant pixel on a line.
bool ati_rage128_device::pattern_pixel(int x, int y, u32 &color, int line_ptr) const
{
	const u32 type = BIT(m_dp_datatype, 8, 4);
	const bool lsb_first = BIT(m_dp_datatype, 30);
	const u32 brush_yx = m_regs[BRUSH_Y_X / 4];
	const int bx = brush_yx & 0x1f;
	const int by = (brush_yx >> 8) & 0x1f;
	const u32 *const data = &m_regs[BRUSH_DATA0 / 4];
	const bool line = line_ptr >= 0;
	// At 24 bpp the columns count from the rectangle's left edge rounded down to 8
	// pixels, plus BRUSH_Y_X's X; at other depths from the screen's left edge.  Only
	// the 32-pixel brushes can tell (pcipoke, rage128_2d_24bpp.py r128_24_brush).
	const int col = line ? line_ptr : (x + bx - ((dst_bpp() == 3) ? (m_rect_left & ~7) : 0));
	const int row = line ? by : (y + by);

	auto mono_byte_bit = [lsb_first] (u8 byte, int col) -> bool {
		return lsb_first ? BIT(byte, col) : BIT(byte, ~col & 7);
	};

	// The 32-pixel brushes go MSB or LSB first within each byte too, as the 8x8
	// does: MSB first, pixel i is bit 7 - (i & 7) of byte i >> 3 (a real card).
	auto mono_dword_bit = [lsb_first] (u32 d, int idx) -> bool {
		return lsb_first ? BIT(d, idx) : BIT(d, (idx & ~7) | (~idx & 7));
	};

	int bit = -1;
	switch (type)
	{
	case BRUSH_SOLID_COLOR:
		color = m_regs[DP_BRUSH_FRGD_CLR / 4];
		return true;

	case BRUSH_NONE:
		color = 0;
		return true;

	case BRUSH_8X8_MONO_FG_BG:
	case BRUSH_8X8_MONO_FG_LA:
	{
		const int r = row & 7;
		const u8 byte = u8(data[r >> 2] >> ((r & 3) * 8));
		bit = mono_byte_bit(byte, col & 7);
		break;
	}

	case BRUSH_8X1_MONO_FG_BG:
	case BRUSH_8X1_MONO_FG_LA:
		bit = mono_byte_bit(u8(data[0]), col & 7);
		break;

	case BRUSH_1X8_MONO_FG_BG:
	case BRUSH_1X8_MONO_FG_LA:
		bit = mono_byte_bit(u8(data[0]), row & 7);
		break;

	case BRUSH_32X1_MONO_FG_BG:
	case BRUSH_32X1_MONO_FG_LA:
		bit = mono_dword_bit(data[0], col & 31);
		break;

	case BRUSH_32X32_MONO_FG_BG:
	case BRUSH_32X32_MONO_FG_LA:
		bit = mono_dword_bit(data[row & 31], col & 31);
		break;

	case BRUSH_8X8_COLOR:
	case BRUSH_8X1_COLOR:
	case BRUSH_1X8_COLOR:
	{
		// colour brush pixels are packed at the destination depth: 8x8 row by row,
		// 8x1 across (every row), 1x8 down (one pixel per row).  At 24 bpp each takes
		// 4 bytes, the low 3 used, as at 32 bpp (a real card: pcipoke,
		// rage128_2d_24bpp.py r128_24_brush)
		const int bpp = std::max(1, dst_bpp());
		const int stride = (bpp == 3) ? 4 : bpp;
		const int crow = (type == BRUSH_8X8_COLOR) ? (row & 7) : 0;
		const int ccol = (type == BRUSH_1X8_COLOR) ? (row & 7) : (col & 7);
		u32 c = 0;
		for (int i = 0; i < bpp; i++)
		{
			// brush data registers are little-endian dwords
			const int ofs = (crow * 8 + ccol) * stride + i;
			c |= u32(u8(data[ofs >> 2] >> ((ofs & 3) * 8))) << (i * 8);
		}
		color = c;
		return true;
	}

	default:
		// Codes 14 and 15 draw the same on a real card (measured at 32 bpp with the
		// origin at 0): the dword-per-row brush data for the screen row, ORed with
		// the 8x8 colour brush pixel in that row counted from the rectangle's left
		// edge, as if two decoders drove the bus at once.  Nothing is known to use
		// either directly (15 is the PM4 parser's "no brush"), so neither is
		// emulated: 14 draws the foreground colour here, 15 draws 0 (above).
		color = m_regs[DP_BRUSH_FRGD_CLR / 4];
		return true;
	}

	if (bit)
	{
		color = m_regs[DP_BRUSH_FRGD_CLR / 4];
		return true;
	}
	// odd mono brush types leave background pixels alone
	if (type & 1)
		return false;
	color = m_regs[DP_BRUSH_BKGD_CLR / 4];
	return true;
}

// Colour compare, as measured on a real card (pcipoke, rage128_2d_fill.py
// r128_fill_color_compare).  CLR_CMP_SRC (bits 25:24) chooses the tests: 0 the
// destination function only, 1 the source function only, 2 both, 3 none.  The
// source function tests the source pixel; a fill with a memory source reads it
// for this even when its ROP doesn't use it.  Functions: 0 draws always, 1 never,
// 4 where the value equals the compare colour, 5 where it differs; 2, 3, 6 and 7
// draw always as a source function and never as a destination function.  Only
// the pixel's bits are compared.  The Mac OS 9 accelerator's TRANS_BITBLT sends
// 0x01000005: source function only, draw where the source isn't the key.
// At 24 bpp each byte is compared, and kept or written, on its own: the byte
// against the same byte of the compare colour under the same byte of the mask
// (pcipoke, rage128_2d_24bpp.py r128_24_fill; destination function measured,
// the source function assumed to work the same way).
// Returns the bits of the pixel that may be written: all, none, or at 24 bpp
// whole bytes.
u32 ati_rage128_device::color_compare_keep(u32 src, u32 dst) const
{
	const u32 cntl = m_regs[CLR_CMP_CNTL / 4];
	const int bpp = dst_bpp();

	auto pass = [this, cntl] (u32 src, u32 dst, u32 lanes) -> bool {
		const u32 mask = m_regs[CLR_CMP_MASK / 4] & lanes;
		auto test = [mask] (int fn, u32 value, u32 ref, bool other) -> bool {
			switch (fn)
			{
			case 0: return true;
			case 1: return false;
			case 4: return (value & mask) == (ref & mask);
			case 5: return (value & mask) != (ref & mask);
			default: return other;
			}
		};
		const bool src_ok = test(BIT(cntl, 0, 3), src, m_regs[CLR_CMP_CLR_SRC / 4], true);
		const bool dst_ok = test(BIT(cntl, 8, 3), dst, m_regs[CLR_CMP_CLR_DST / 4], false);
		switch (BIT(cntl, 24, 2))
		{
		case 0: return dst_ok;
		case 1: return src_ok;
		case 2: return src_ok && dst_ok;
		default: return true;
		}
	};

	if (bpp == 3)
	{
		u32 keep = 0;
		for (int i = 0; i < 3; i++)
			if (pass(src, dst, 0xffU << (i * 8)))
				keep |= 0xffU << (i * 8);
		return keep;
	}
	return pass(src, dst, ((bpp >= 4) || !bpp) ? ~0U : ((1U << (bpp * 8)) - 1)) ? ~0U : 0;
}

// whether the colour compare can leave a pixel alone
bool ati_rage128_device::color_compare_active() const
{
	const u32 cntl = m_regs[CLR_CMP_CNTL / 4];
	const int src_fn = BIT(cntl, 0, 3);
	const bool src_active = (src_fn == 1) || (src_fn == 4) || (src_fn == 5);
	const bool dst_active = BIT(cntl, 8, 3) != 0;
	switch (BIT(cntl, 24, 2))
	{
	case 0: return dst_active;
	case 1: return src_active;
	case 2: return src_active || dst_active;
	default: return false;
	}
}

// whether the colour compare tests the source pixel
bool ati_rage128_device::color_compare_reads_source() const
{
	const u32 cntl = m_regs[CLR_CMP_CNTL / 4];
	const int src_fn = BIT(cntl, 0, 3);
	return ((src_fn == 1) || (src_fn == 4) || (src_fn == 5)) && ((BIT(cntl, 24, 2) == 1) || (BIT(cntl, 24, 2) == 2));
}

// keep: the bits of the pixel that may change (24 bpp mono sources leave single bytes)
void ati_rage128_device::plot(int x, int y, u32 src, bool src_valid, int line_ptr, u32 keep)
{
	if (!clip_test(x, y))
		return;

	u32 pat;
	if (!pattern_pixel(x, y, pat, line_ptr))
		return;

	const int bpp = dst_bpp();
	if (!bpp)
		return;
	const u32 pitch = dst_pitch_bytes();
	const u32 dst = m_renderer->read_pixel(m_dst_offset, pitch, bpp, x, y, m_dst_tile);

	keep &= color_compare_keep(src, dst);
	if (!keep)
		return;

	u32 res = renderer::rop3(BIT(m_dp_mix, 16, 8), pat, src_valid ? src : m_regs[DP_SRC_FRGD_CLR / 4], dst);
	const u32 wmask = m_regs[DP_WRITE_MASK / 4] & keep;
	res = (res & wmask) | (dst & ~wmask);
	m_renderer->write_pixel(m_dst_offset, pitch, bpp, x, y, res, m_dst_tile);
}

// The time for a rectangle.  A card spends as long on pixels the scissor hides as on the others
// (three quarters of it for a copy).
void ati_rage128_device::engine_rect(s32 w, s32 h, float clocks, float start, float row)
{
	m_engine_work += std::max(start + float(std::min(h, 64)) * row + float(w) * float(h) * clocks, CLOCKS_RECT);
}

// A rectangle leaves DST_X and DST_Y where they were: a real card doesn't move
// DST_Y down past the rectangle as the mach64 does, for fills, blits and host
// data alike (pcipoke, rage128_2d.py, rage128_2d_blit.py, rage128_2d_host.py).
// Lines still leave the position after their last pixel here.
void ati_rage128_device::gui_trigger_rect()
{
	const int w = m_dst_width, h = m_dst_height;
	const int bpp = dst_bpp();
	const u32 source = BIT(m_dp_mix, 8, 3);
	const u32 src_dtype = BIT(m_dp_datatype, 16, 2);
	const int x_step = BIT(m_dp_cntl, 0) ? 1 : -1;
	const int y_step = BIT(m_dp_cntl, 1) ? 1 : -1;

	if (m_host.active)
	{
		LOGENGINE("rectangle started with a host transfer pending, %d pixels dropped\n",
				(m_host.height - m_host.row) * m_host.width - m_host.col);
		m_host.active = false;
	}
	m_host.npend = 0;

	if (!w || !h)
		return;
	if (!bpp)
	{
		LOGUNIMPL("rectangle with unsupported destination datatype %d\n", m_dp_datatype & 0xf);
		return;
	}
	m_rect_left = (x_step > 0) ? m_dst_x : (m_dst_x - w + 1);

	// with the 3D engine on, that's where the source comes from
	if ((BIT(m_regs[MISC_3D_STATE_CNTL_REG / 4], 8, 2) >= 2) && (source == SRC_SOURCE_MEMORY) && rop_uses_source(BIT(m_dp_mix, 16, 8)))
	{
		gradient_rect(w, h);
		return;
	}

	// characters and other host data take as long as fills
	const bool copies = (source == SRC_SOURCE_MEMORY) && rop_uses_source(BIT(m_dp_mix, 16, 8));
	float byte_clocks = copies ? CLOCKS_BYTE_COPY_TILED[(m_src_tile ? 1 : 0) | (m_dst_tile ? 2 : 0)] : m_dst_tile ? CLOCKS_BYTE_FILL_TILED : CLOCKS_BYTE_FILL;
	if (rop_uses_dest(BIT(m_dp_mix, 16, 8)))
		byte_clocks += CLOCKS_BYTE_READ;
	engine_rect(w, h, bpp * byte_clocks, copies ? CLOCKS_START_COPY : 0.0f, copies ? CLOCKS_ROW_COPY : CLOCKS_ROW_FILL);

	LOGENGINE("rect %dx%d at %d,%d src %d,%d%s source %d dtype %d rop %02x dir %d/%d\n", w, h, m_dst_x, m_dst_y,
			m_src_x, m_src_y, rop_uses_source(BIT(m_dp_mix, 16, 8)) ? "" : " (unused)", source, m_dp_datatype & 0xf,
			BIT(m_dp_mix, 16, 8), x_step, y_step);

	// A fill joins the queued 3D: each render thread fills the rows of its own
	// stripes after the primitives before it, so nothing has to wait.  Fills
	// whose rows overlap through a narrow pitch are done here, in order.
	const bool host_source = (source == SRC_SOURCE_HOST_DATA) || (source == SRC_SOURCE_HOST_DATA_BYTE_ALIGNED);
	if (!DEBUG_NO_QUEUED_2D && !host_source && !((source == SRC_SOURCE_MEMORY) && rop_uses_source(BIT(m_dp_mix, 16, 8))))
	{
		fill_job f;
		bool draws;
		if (make_fill(w, h, x_step, y_step, m_regs[DP_SRC_FRGD_CLR / 4], f, draws))
		{
			if (draws)
			{
				if (u64(f.right + 1) * f.bpp <= f.pitch)
				{
					m_renderer->queue_fill(f);
				}
				else
				{
					u32 lo, hi;
					m_renderer->rows_span(f.base, f.pitch, f.bpp, f.top, f.bottom, f.right, lo, hi);
					m_renderer->wait_for_vram_span(lo, hi, true);
					m_renderer->do_fill(f, 0, 1);
				}
			}
			return;
		}
	}

	// Wait only for queued 3D that touches the rows the rectangle can reach on
	// the destination, and for a blit the rows it can read from the source.
	const s32 dst_y0 = (y_step > 0) ? m_dst_y : (m_dst_y - h + 1);
	u32 dst_lo, dst_hi;
	m_renderer->rows_span(m_dst_offset, dst_pitch_bytes(), bpp, std::max<s32>(dst_y0, m_sc_top), std::min<s32>(dst_y0 + h - 1, m_sc_bottom), m_sc_right, dst_lo, dst_hi);
	m_renderer->wait_for_vram_span(dst_lo, dst_hi, true);

	// Host data on a real card (pcipoke, rage128_2d_host.py): bottom to top works as
	// modelled here, but right to left comes out scrambled (the engine writes
	// aligned 16-byte blocks right to left, the data left to right within each,
	// with stray values in between), so it's left as the plain reverse walk;
	// drivers send host data left to right.
	if (source == SRC_SOURCE_HOST_DATA || source == SRC_SOURCE_HOST_DATA_BYTE_ALIGNED)
	{
		m_host.span_lo = dst_lo;
		m_host.span_hi = dst_hi;
		m_host.active = true;
		m_host.mono = src_dtype != 3;
		m_host.byte_aligned = source == SRC_SOURCE_HOST_DATA_BYTE_ALIGNED;
		m_host.x = m_host.start_x = m_dst_x;
		m_host.y = m_dst_y;
		m_host.col = m_host.row = 0;
		m_host.width = w;
		m_host.height = h;
		m_host.x_step = x_step;
		m_host.y_step = y_step;
		m_host.byte_acc = 0;
		m_host.byte_count = 0;
		m_host.ring_pos = 0;
		m_host.need = !m_host.mono ? u32((u64(w) * u64(h) * u64(bpp) + 3) / 4)
				: m_host.byte_aligned ? u32((u64((w + 7) / 8) * u64(h) + 3) / 4)
				: u32((u64(w) * u64(h) + 31) / 32);
		m_host.npend = 0;
		m_host.started = false;
		m_host.packet = false;
		m_host.blk_valid = false;
		return;
	}

	// The source is only read, and only clipped against the source scissor, when the
	// ROP uses it.  The Mac OS 9 accelerator paints with DP_SRC_SOURCE set to memory
	// and ROP 0xf0 (PATCOPY), leaving SRC_X/SRC_Y wherever the last blit finished;
	// clipping those against SRC_SC_BOTTOM_RIGHT cut the following fills short.
	const bool from_memory = (source == SRC_SOURCE_MEMORY) && rop_uses_source(BIT(m_dp_mix, 16, 8));

	// A colour compare that tests the source reads it from memory too, ROP or not
	// (a real card does, in step with the destination).  Read only for the compare,
	// it isn't clipped against the source scissor here; whether a card clips it
	// hasn't been checked.
	const bool compare_source = (source == SRC_SOURCE_MEMORY) && !from_memory && color_compare_reads_source();
	if (compare_source)
		m_renderer->wait_for_render();

	// A copy of at least a quarter of the screen into the lines shown is a copy
	// to the screen; one whose source the last 3D state drew into presents a frame.
	bool to_screen = false;
	if (from_memory)
	{
		const rectangle &vis = m_screen->visible_area();
		if ((u64(w) * u64(h) * 4) >= (u64(vis.width()) * u64(vis.height())))
		{
			const u32 pitch = BIT(m_regs[CRTC_PITCH / 4], 0, 10) * 8 * 4;
			u32 lo, hi;
			m_renderer->rows_span(m_crtc_offset_latched, pitch, 1, 0, vis.height() - 1, 0, lo, hi);
			to_screen = (dst_lo < hi) && (lo < dst_hi);
		}
	}
	if (to_screen)
		m_renderer->frames().screen_blits++;
	if (from_memory)
	{
		const s32 src_y0 = (y_step > 0) ? m_src_y : (m_src_y - h + 1);
		u32 src_lo, src_hi;
		if (src_dtype == 3)
			m_renderer->rows_span(m_src_offset, src_pitch_bytes(), bpp, src_y0, std::min<s32>(src_y0 + h - 1, m_src_sc_bottom), m_src_sc_right, src_lo, src_hi);
		else
			m_renderer->rows_span(m_src_offset, m_src_pitch & ~15U, 1, src_y0, std::min<s32>(src_y0 + h - 1, m_src_sc_bottom),
					((m_src_sc_right + 1) * ((bpp == 3) ? 3 : 1) + 7) / 8, src_lo, src_hi);

		// A present whose source and destination don't overlap, and whose rows stay
		// inside the pitch, goes to the render threads behind the frame (see
		// PRESENT_QUEUE) with each band copying the rows of its own stripes.  The
		// colour compare reads registers, so a copy using it isn't queued.
		const bool present = to_screen && m_renderer->drew_into(src_lo, src_hi);
#ifdef RAGE128_CAPTURE
		// smaller copies too, for 3D in a window
		if (m_renderer->drew_into(src_lo, src_hi) && !m_renderer->drew_into(dst_lo, dst_hi))
			capture_shown();
#endif
		copy_job job;
		const bool queue = PRESENT_QUEUE && !DEBUG_NO_QUEUED_2D && present && (src_dtype == 3) &&
				((src_hi <= dst_lo) || (dst_hi <= src_lo)) && (u64(m_sc_right + 1) * u64(bpp) <= dst_pitch_bytes()) &&
				make_copy(w, h, x_step, y_step, job) && !job.compare;
		if (!queue)
			m_renderer->wait_for_vram_span(src_lo, src_hi, false);

		if (present)
			m_renderer->frames().presents++;
		if (queue)
		{
			m_renderer->frames().queued++;
			m_renderer->queue_copy(job, src_lo, src_hi, dst_lo, dst_hi);
			return;
		}
	}
	const u32 fg = m_regs[DP_SRC_FRGD_CLR / 4], bg = m_regs[DP_SRC_BKGD_CLR / 4];
	const u32 spitch = src_pitch_bytes();
	// A mono source in memory, as a real card reads it (pcipoke,
	// rage128_2d_mono.py, runs 20261214-085220 and -085649): a source row is
	// SRC_PITCH bytes (8 pixels per pitch unit at 1 bpp), rounded down to 16 like
	// every pitch; pixel x is bit x of the row, LSB first in each byte whatever
	// BYTE_PIX_ORDER says (that bit applies to host data only).  ATI's guide calls
	// mono expansion from the frame buffer unsupported, and the card has defects
	// that aren't emulated: a row that continues past its first aligned 16-byte
	// destination block, with SRC_X = 0 or a destination not on a 16-byte
	// boundary, gets only the last byte or two of that block; a source scissor
	// that clips the row garbles it; right to left is scrambled.  At 24 bpp every
	// destination byte takes a bit of its own, from bit 3 * x of the row on, and
	// draws that byte of the foreground or background colour (pcipoke,
	// rage128_2d_24bpp.py r128_24_mono, left to right only).
	const u32 mono_pitch_bits = (m_src_pitch & ~15U) * 8;

	if (from_memory && (src_dtype == 3) && copy_rect(w, h, x_step, y_step))
		return;

	for (int row = 0; row < h; row++)
	{
		const int dy = m_dst_y + row * y_step;
		const int sy = m_src_y + row * y_step;
		for (int col = 0; col < w; col++)
		{
			const int dx = m_dst_x + col * x_step;
			const int sx = m_src_x + col * x_step;
			u32 src = fg;
			u32 keep = ~0U;
			if (from_memory || compare_source)
			{
				if (from_memory && (sx < 0 || sy < 0 || sx > m_src_sc_right || sy > m_src_sc_bottom))
					continue;
				if (src_dtype == 3)
					src = m_renderer->read_pixel(m_src_offset, spitch, bpp, sx, sy, m_src_tile);
				else if (bpp == 3)
				{
					// monochrome source at 24 bpp: a bit per byte
					src = 0;
					keep = 0;
					for (int i = 0; i < 3; i++)
					{
						const u32 bitpos = u32(sy) * mono_pitch_bits + u32(sx) * 3 + i;
						const bool bit = BIT(m_vram[(m_src_offset + (bitpos >> 3)) & m_vram_mask], bitpos & 7);
						src |= (bit ? fg : bg) & (0xffU << (i * 8));
						if (bit || src_dtype != 1)
							keep |= 0xffU << (i * 8);
					}
					if (!keep)
						continue;
				}
				else
				{
					// monochrome source expanded through the source colours
					const u32 bitpos = u32(sy) * mono_pitch_bits + u32(sx);
					const u8 byte = m_vram[(m_src_offset + (bitpos >> 3)) & m_vram_mask];
					const bool bit = BIT(byte, bitpos & 7);
					if (!bit && src_dtype == 1)
						continue;
					src = bit ? fg : bg;
				}
			}
			plot(dx, dy, src, from_memory || compare_source, -1, keep);
		}
	}
}

// A rectangle whose source and pattern are the same for every pixel, with no
// auxiliary scissors and a colour compare that doesn't look at the destination,
// is filled a row at a time; plot() gives the same result for each pixel.
// Returns false when that doesn't apply, and clears draws when the rectangle
// draws nothing at all.
bool ati_rage128_device::make_fill(int w, int h, int x_step, int y_step, u32 src, fill_job &f, bool &draws)
{
	draws = false;
	const int brush = BIT(m_dp_datatype, 8, 4);
	if ((brush != BRUSH_SOLID_COLOR) && (brush != BRUSH_NONE))
		return false;
	if ((m_regs[AUX_SC_CNTL / 4] & 0x15))
		return false;

	// a colour compare tests each pixel's destination or memory source: plot() does it
	if (color_compare_active())
		return false;

	f.bpp = dst_bpp();
	f.pitch = dst_pitch_bytes();
	f.base = m_dst_offset;
	f.tiled = m_dst_tile;
	f.rop = BIT(m_dp_mix, 16, 8);
	f.pat = (brush == BRUSH_SOLID_COLOR) ? m_regs[DP_BRUSH_FRGD_CLR / 4] : 0;
	f.src = src;
	const u32 pixel_mask = (f.bpp >= 4) ? ~0U : ((1U << (f.bpp * 8)) - 1);
	f.wmask = m_regs[DP_WRITE_MASK / 4] | ~pixel_mask;
	f.uses_dst = ((f.rop >> 1) ^ f.rop) & 0x55;
	f.read_dst = f.uses_dst || (f.wmask != ~0U);
	f.value = renderer::rop3(f.rop, f.pat, src, 0);
	f.x_step = x_step;
	f.y_step = y_step;

	// the pixels covered, whichever way the rectangle is drawn, inside the scissor
	const s32 x0 = (x_step > 0) ? m_dst_x : (m_dst_x - w + 1), y0 = (y_step > 0) ? m_dst_y : (m_dst_y - h + 1);
	f.left = std::max<s32>({ x0, m_sc_left, 0 });
	f.right = std::min<s32>(x0 + w - 1, m_sc_right);
	f.top = std::max<s32>({ y0, m_sc_top, 0 });
	f.bottom = std::min<s32>(y0 + h - 1, m_sc_bottom);
	draws = (f.left <= f.right) && (f.top <= f.bottom);
	return true;
}

// A colour HOSTDATA_BLT with all of its data in the packet goes to the render
// threads as a batch of its own: the CPU often replaces a texture that queued
// primitives still read.  Same conditions as copy_rect(), with no colour
// compare, a left-to-right top-to-bottom rectangle and 16 or 32 bpp.  Returns
// false, doing nothing, when it doesn't apply.
bool ati_rage128_device::queue_host_blit(const u32 *data, u32 avail)
{
	const int w = m_dst_width, h = m_dst_height;
	const int bpp = dst_bpp();
	const u32 source = BIT(m_dp_mix, 8, 3);
	const u8 rop = BIT(m_dp_mix, 16, 8);
	const int brush = BIT(m_dp_datatype, 8, 4);
	const bool uses_pat = ((rop >> 4) ^ rop) & 0x0f;
	const bool constant_pat = (brush == BRUSH_SOLID_COLOR) || (brush == BRUSH_NONE);
	if (!w || !h || ((bpp != 2) && (bpp != 4)) || (BIT(m_dp_datatype, 16, 2) != 3) || ((m_dp_cntl & 3) != 3))
		return false;
	if ((source != SRC_SOURCE_HOST_DATA) && (source != SRC_SOURCE_HOST_DATA_BYTE_ALIGNED))
		return false;
	if (((brush < BRUSH_8X8_COLOR) && (brush & 1)) || (uses_pat && !constant_pat))
		return false;
	if ((m_regs[AUX_SC_CNTL / 4] & 0x15))
		return false;
	if (color_compare_active())
		return false;
	const u32 dwords = u32((u64(w) * u64(h) * u64(bpp) + 3) / 4);
	if (avail < dwords)
		return false;

	m_host.active = false;
	m_host.npend = 0;
	engine_rect(w, h, bpp * CLOCKS_BYTE_FILL, 0.0f, CLOCKS_ROW_FILL);
	LOGENGINE("host blit %dx%d at %d,%d queued, dtype %d rop %02x\n", w, h, m_dst_x, m_dst_y, m_dp_datatype & 0xf, rop);

	host_job &j = m_renderer->new_host_job();
	j.base = m_dst_offset;
	j.pitch = dst_pitch_bytes();
	j.bpp = bpp;
	j.tiled = m_dst_tile;
	j.swap = m_dp_datatype & DP_HOST_BIG_ENDIAN_EN;
	j.rop = rop;
	j.pat = (brush == BRUSH_SOLID_COLOR) ? m_regs[DP_BRUSH_FRGD_CLR / 4] : 0;
	const u32 pixel_mask = (bpp >= 4) ? ~0U : ((1U << (bpp * 8)) - 1);
	j.wmask = m_regs[DP_WRITE_MASK / 4] | ~pixel_mask;
	j.read_dst = (((rop >> 1) ^ rop) & 0x55) || (j.wmask != ~0U);
	j.x0 = m_dst_x;
	j.y0 = m_dst_y;
	j.w = w;
	j.h = h;
	j.left = std::max<s32>(m_sc_left, 0);
	j.right = m_sc_right;
	j.top = std::max<s32>(m_sc_top, 0);
	j.bottom = m_sc_bottom;
	j.data.assign(data, data + dwords);

	u32 lo, hi;
	m_renderer->rows_span(j.base, j.pitch, bpp, std::max<s32>(j.y0, j.top), std::min<s32>(j.y0 + h - 1, j.bottom), j.right, lo, hi);
	m_renderer->queue_host_job(lo, hi);

	// the last dwords stay in the engine's host data buffer (see host_data_w())
	for (u32 i = (dwords > 8) ? (dwords - 8) : 0; i < dwords; i++)
		m_host_ring[i & 7] = data[i];
	return true;
}

// A blit from a colour source in memory: what plot() does, with the scissor
// and the pattern worked out once per rectangle.  Pixels are visited in the
// same order as the general loop, so overlapping copies come out the same.
// Returns false, drawing nothing, when it doesn't apply.
bool ati_rage128_device::copy_rect(int w, int h, int x_step, int y_step)
{
	copy_job j;
	if (!make_copy(w, h, x_step, y_step, j))
		return false;
	m_renderer->copy_rows(j, 0, 1);
	return true;
}

bool ati_rage128_device::make_copy(int w, int h, int x_step, int y_step, copy_job &j) const
{
	const u8 rop = BIT(m_dp_mix, 16, 8);
	const int brush = BIT(m_dp_datatype, 8, 4);
	const bool uses_pat = ((rop >> 4) ^ rop) & 0x0f;
	const bool constant_pat = (brush == BRUSH_SOLID_COLOR) || (brush == BRUSH_NONE);
	if (((brush < BRUSH_8X8_COLOR) && (brush & 1)) || (uses_pat && !constant_pat))
		return false;
	if ((m_regs[AUX_SC_CNTL / 4] & 0x15))
		return false;

	j.bpp = dst_bpp();
	j.pitch = dst_pitch_bytes();
	j.spitch = src_pitch_bytes();
	j.src_base = m_src_offset;
	j.dst_base = m_dst_offset;
	j.src_tiled = m_src_tile;
	j.dst_tiled = m_dst_tile;
	j.rop = rop;
	j.pat = (brush == BRUSH_SOLID_COLOR) ? m_regs[DP_BRUSH_FRGD_CLR / 4] : 0;
	const u32 pixel_mask = (j.bpp >= 4) ? ~0U : ((1U << (j.bpp * 8)) - 1);
	j.wmask = m_regs[DP_WRITE_MASK / 4] | ~pixel_mask;
	j.compare = color_compare_active();
	const bool uses_dst = ((rop >> 1) ^ rop) & 0x55;
	j.read_dst = uses_dst || j.compare || (j.wmask != ~0U);
	j.dst_x = m_dst_x;
	j.dst_y = m_dst_y;
	j.src_x = m_src_x;
	j.src_y = m_src_y;
	j.x_step = x_step;
	j.y_step = y_step;
	j.src_right = m_src_sc_right;
	j.src_bottom = m_src_sc_bottom;

	// the columns and rows whose destination is inside the scissor
	const s32 left = std::max<s32>(m_sc_left, 0), right = m_sc_right;
	const s32 top = std::max<s32>(m_sc_top, 0), bottom = m_sc_bottom;
	auto range = [] (s32 start, int step, int n, s32 lo, s32 hi, int &first, int &end) {
		if (step > 0)
		{
			first = std::max<s32>(0, lo - start);
			end = std::min<s32>(n, hi - start + 1);
		}
		else
		{
			first = std::max<s32>(0, start - hi);
			end = std::min<s32>(n, start - lo + 1);
		}
	};
	range(m_dst_x, x_step, w, left, right, j.col0, j.col1);
	range(m_dst_y, y_step, h, top, bottom, j.row0, j.row1);
	return true;
}

// A Bresenham line started by a DST_BRES_LNTH or DST_BRES_LNTH_SUB write, as a
// real card draws it (pcipoke, rage128_2d_line.py, run 20261214-075137):
//  - DST_BRES_ERR, DST_BRES_INC and DST_BRES_DEC are 20-bit signed.  For each
//    of the LNTH pixels: plot, step the major axis, add INC; if the error is
//    then positive, or zero (see below), step the minor axis and add DEC.
//    That reproduces every line drawn with ATI's set-up (ERR = -major,
//    INC = 2 * minor, DEC = -2 * major, LNTH = major + 1).
//  - A zero error steps the minor axis, except with DP_CNTL BRES_SIGN set on
//    X-major lines going down and Y-major lines going right.
//  - Afterwards DST_X/DST_Y hold the position after the last pixel, and
//    DST_BRES_ERR the error then plus INC (the card adds INC once before the
//    first pixel and tests the sum).
//  - DST_LAST_PEL draws one more pixel at that end position, without moving.
//  - A ROP using S reads the memory source pixel at SRC_X/SRC_Y, the same one
//    for the whole line (with DP_SRC_SOURCE = memory).
//  - Brushes are read along the line (pattern_pixel()).  Afterwards BRUSH_Y_X
//    bits 20:16 are reloaded from BRUSH_X (bits 4:0).  With DP_CNTL POLY_LINE
//    set, the mono brushes that use the pointer keep it instead (codes 0-3 mod
//    8, 6-9 mod 32; the DST_LAST_PEL pixel counts), so the next line's pattern
//    carries on; codes 4 (1x8 mono), 10-12 (colour) and 13 (solid) leave
//    bits 20:16 at 0 (5 not checked, taken to match 4).
// Not emulated: the card's behaviour with values ATI's set-up never writes (a
// positive starting error moves the first pixel, a positive DEC keeps stepping
// the minor axis, all-zero ERR/INC/DEC never steps).  A length with bit 13 set
// (0x2000-0x3fff) left DST_X/DST_Y alone on the card and is taken to draw
// nothing.
void ati_rage128_device::gui_trigger_line()
{
	m_renderer->wait_for_render();

	const int len = m_regs[DST_BRES_LNTH / 4] & 0x3fff;
	s32 err = util::sext(m_regs[DST_BRES_ERR / 4], 20);
	const s32 inc = util::sext(m_regs[DST_BRES_INC / 4], 20);
	const s32 dec = util::sext(m_regs[DST_BRES_DEC / 4], 20);
	const u32 cntl = m_regs[DP_CNTL / 4];
	const int x_step = BIT(m_dp_cntl, 0) ? 1 : -1;
	const int y_step = BIT(m_dp_cntl, 1) ? 1 : -1;
	const bool y_major = BIT(m_dp_cntl, 2);
	const bool zero_steps = !(cntl & DP_BRES_SIGN) || (y_major ? (x_step < 0) : (y_step < 0));

	LOGENGINE("line from %d,%d len %d err %d inc %d dec %d %s-major\n", m_dst_x, m_dst_y, len, err, inc, dec, y_major ? "y" : "x");

	if (!dst_bpp() || BIT(len, 13))
		return;
	const int slanted = (y_major || inc) ? 1 : 0;
	m_engine_work += CLOCKS_LINE[slanted] + float(len) * CLOCKS_LINE_PIXEL[slanted];

	// the source pixel, if the ROP or the colour compare reads one
	const u32 source = BIT(m_dp_mix, 8, 3);
	const bool from_memory = (source == SRC_SOURCE_MEMORY)
			&& (rop_uses_source(BIT(m_dp_mix, 16, 8)) || color_compare_reads_source());
	u32 src = m_regs[DP_SRC_FRGD_CLR / 4];
	if (from_memory)
	{
		const int bpp = dst_bpp();
		const u32 src_dtype = BIT(m_dp_datatype, 16, 2);
		if (src_dtype == 3)
			src = m_renderer->read_pixel(m_src_offset, src_pitch_bytes(), bpp, m_src_x, m_src_y, m_src_tile);
		else
		{
			// monochrome source expanded through the source colours, as for
			// rectangles (not checked on lines)
			const u32 bitpos = u32(m_src_y) * ((m_src_pitch & ~15U) * 8) + u32(m_src_x);
			const u8 byte = m_vram[(m_src_offset + (bitpos >> 3)) & m_vram_mask];
			const bool bit = BIT(byte, bitpos & 7);
			src = bit ? m_regs[DP_SRC_FRGD_CLR / 4] : m_regs[DP_SRC_BKGD_CLR / 4];
		}
	}

	const u32 brush_yx = m_regs[BRUSH_Y_X / 4];
	const int ptr = BIT(brush_yx, 16, 5);
	int x = m_dst_x, y = m_dst_y;
	for (int i = 0; i < len; i++)
	{
		plot(x, y, src, from_memory, ptr + i);
		if (y_major)
			y += y_step;
		else
			x += x_step;
		err += inc;
		if ((err > 0) || ((err == 0) && zero_steps))
		{
			if (y_major)
				x += x_step;
			else
				y += y_step;
			err += dec;
		}
	}
	if (cntl & DP_DST_LAST_PEL)
		plot(x, y, src, from_memory, ptr + len);

	m_dst_x = x;
	m_dst_y = y;
	m_regs[DST_BRES_ERR / 4] = u32(err + inc) & 0xf'ffff;

	// the line pattern pointer for the next line
	const u32 type = BIT(m_dp_datatype, 8, 4);
	int next = brush_yx & 0x1f;
	if (cntl & DP_POLY_LINE)
	{
		const int count = ptr + len + ((cntl & DP_DST_LAST_PEL) ? 1 : 0);
		switch (type)
		{
		case BRUSH_8X8_MONO_FG_BG:
		case BRUSH_8X8_MONO_FG_LA:
		case BRUSH_8X1_MONO_FG_BG:
		case BRUSH_8X1_MONO_FG_LA:
			next = count & 7;
			break;
		case BRUSH_32X1_MONO_FG_BG:
		case BRUSH_32X1_MONO_FG_LA:
		case BRUSH_32X32_MONO_FG_BG:
		case BRUSH_32X32_MONO_FG_LA:
			next = count & 31;
			break;
		default:
			next = 0;
			break;
		}
	}
	m_regs[BRUSH_Y_X / 4] = (brush_yx & ~0x1f'0000U) | (u32(next) << 16);
}

// one pixel of a host data transfer; advances the walker
void ati_rage128_device::host_pixel(u32 src, bool draw)
{
	if (!m_host.active)
		return;

	if (draw)
	{
		// what a soft reset would lose if the transfer stopped here (gui_reset())
		if (clip_test(m_host.x, m_host.y))
		{
			const int bpp = dst_bpp();
			const u32 blk = (m_dst_offset + surface_offset(m_dst_offset, u32(m_host.x) * bpp, u32(m_host.y), dst_pitch_bytes(), m_dst_tile))
					& m_vram_mask & ~15U;
			if (!m_host.blk_valid || (blk != m_host.blk))
			{
				m_host.blk = blk;
				m_host.blk_valid = true;
				std::copy_n(&m_vram[blk], 16, m_host.blk_data);
			}
		}
		plot(m_host.x, m_host.y, src, true, -1);
	}

	m_host.x += m_host.x_step;
	if (++m_host.col >= m_host.width)
	{
		m_host.col = 0;
		m_host.x = m_host.start_x;
		m_host.y += m_host.y_step;
		if (++m_host.row >= m_host.height)
			m_host.active = false;
	}
}

// Host data as a real card takes it (pcipoke, rage128_2d_host.py): every
// HOST_DATAn register feeds one stream for the whole rectangle, rows unpadded,
// and data beyond the rectangle is dropped.  The engine keeps the dwords in an
// 8-entry buffer, filled from entry 0 by each transfer and kept between
// transfers, in the form the bit order leaves them: MSB-first mono data goes in
// with each byte's bits reversed.  It draws in whole 4-dword units, counted
// from the transfer's start: mono data only once 8 dwords or all of the
// rectangle's data are in (6 of a rectangle's 12 drew nothing), colour data at
// once (6 of 20 drew the first 4).  Data that ends partway through a unit
// leaves the engine busy waiting for the rest, even when the rectangle has
// every pixel it needs (4, 12, 16, 48, 52 and 104 dwords completed; 5, 6, 9,
// 21, 39 and 65 hung).  HOST_DATA_LAST draws whatever is waiting, then, if the
// rectangle isn't finished, goes round the buffer again, so with fewer than 8
// dwords sent it replays entries an earlier transfer left (through this
// transfer's bit order: colour dwords replayed MSB first come out with their
// bytes' bits reversed).  A GUI soft reset ends the wait (gui_reset()).
// Drivers send exactly the data a rectangle needs or end with HOST_DATA_LAST,
// so none of this shows normally.
u32 ati_rage128_device::host_stored(u32 data) const
{
	if (!m_host.mono || BIT(m_dp_datatype, 30))
		return data;
	data = ((data >> 1) & 0x5555'5555) | ((data & 0x5555'5555) << 1);
	data = ((data >> 2) & 0x3333'3333) | ((data & 0x3333'3333) << 2);
	return ((data >> 4) & 0x0f0f'0f0f) | ((data & 0x0f0f'0f0f) << 4);
}

void ati_rage128_device::host_data_w(u32 data, bool last)
{
	m_renderer->wait_for_vram_span(m_host.span_lo, m_host.span_hi, true);

	if (!m_host.active)
	{
		LOGENGINE("host data %08x with no transfer in progress\n", data);
		if (last)
			m_host.npend = 0;
		return;
	}

	m_host_ring[m_host.ring_pos++ & 7] = host_stored(data);
	m_host.pend[m_host.npend++] = data;
	if (!m_host.started && (!m_host.mono || (m_host.ring_pos >= 8) || (m_host.ring_pos >= m_host.need)))
		m_host.started = true;
	while (m_host.started && (m_host.npend >= 4))
	{
		for (int i = 0; i < 4; i++)
			host_data_decode(m_host.pend[i]);
		m_host.npend -= 4;
		std::copy_n(&m_host.pend[4], m_host.npend, &m_host.pend[0]);
	}

	if (last)
	{
		for (int i = 0; i < m_host.npend; i++)
			host_data_decode(m_host.pend[i]);
		m_host.npend = 0;
		if (m_host.active)
			LOGENGINE("HOST_DATA_LAST with %d pixels to go: finishing from the host data buffer\n",
					(m_host.height - m_host.row) * m_host.width - m_host.col);
		while (m_host.active)
			host_data_decode(host_stored(m_host_ring[m_host.ring_pos++ & 7]));
	}
}

// one dword of host data; every dword draws at least one pixel while active
void ati_rage128_device::host_data_decode(u32 data)
{
	if (m_host.mono)
	{
		const bool lsb_first = BIT(m_dp_datatype, 30);
		const bool transparent = BIT(m_dp_datatype, 16, 2) == 1;
		const u32 fg = m_regs[DP_SRC_FRGD_CLR / 4], bg = m_regs[DP_SRC_BKGD_CLR / 4];

		// Mono data is a byte stream in memory order whatever HOST_BIG_ENDIAN_EN says
		// (real card; the Mac OS 9 accelerator sends the same unswapped glyph and icon
		// bitmaps at 8 bpp with the bit clear and at 16 and 32 bpp with it set).
		for (int byte = 0; byte < 4 && m_host.active; byte++)
		{
			const u8 b = u8(data >> (byte * 8));
			for (int i = 0; i < 8 && m_host.active; i++)
			{
				const bool bit = lsb_first ? BIT(b, i) : BIT(b, 7 - i);
				const int row = m_host.row;
				// a clear bit with the transparent source type leaves the pixel alone
				host_pixel(bit ? fg : bg, bit || !transparent);
				// byte aligned transfers start each row on a fresh byte
				if (m_host.byte_aligned && m_host.row != row)
					break;
			}
		}
	}
	else
	{
		// HOST_BIG_ENDIAN_EN swaps colour data within each pixel, as a real card does
		// at 8 (nothing), 16 and 32 bpp.  The Mac OS 9 accelerator copies big-endian
		// pixels into its command buffers unswapped and sets the bit at 16 and 32 bpp.
		// TODO: what it does at 24 bpp (24 bpp host data without it matches the card)
		const int bpp = dst_bpp();
		if (m_dp_datatype & DP_HOST_BIG_ENDIAN_EN)
			data = aperture_swap(data, (bpp == 2) ? 1 : (bpp == 4) ? 2 : 0);

		switch (bpp)
		{
		case 1:
			for (int i = 0; i < 4; i++)
				host_pixel((data >> (i * 8)) & 0xff);
			break;
		case 2:
			host_pixel(data & 0xffff);
			host_pixel(data >> 16);
			break;
		case 3:
			for (int i = 0; i < 4; i++)
			{
				m_host.byte_acc |= ((data >> (i * 8)) & 0xff) << (m_host.byte_count * 8);
				if (++m_host.byte_count == 3)
				{
					host_pixel(m_host.byte_acc);
					m_host.byte_acc = 0;
					m_host.byte_count = 0;
				}
			}
			break;
		case 4:
			host_pixel(data);
			break;
		}
	}
}


/***************************************************************************
    Scaler

    A scaled copy from a texture-format source to the 2D destination,
    started by writing SCALE_DST_HEIGHT_WIDTH.  The Mac OS X accelerator
    draws its 32-bit ARGB cursor this way, blended with
    MISC_3D_STATE_CNTL_REG = 0x00540100 (source alpha, inverse source
    alpha) and TEX_CNTL = 0x300, and clipped to the cursor rectangle by SC_TOP_LEFT_C and
    SC_BOTTOM_RIGHT_C.  Mac OS 9 shows RAVE frames rendered at a lower
    resolution with SCALING packets, which write the same registers.

    What a real card does with a texel is in setup_scale() and
    scale_texel().  Of the destination (pcipoke, rage128_2d_scaler.py):
     - clipping, ROP, colour compare and write mask are those of a blit
     - in a rectangle that starts at an odd pixel, the source colour a pixel
       is compared by is that of the other pixel of its aligned pair (what
       the first column goes by isn't known for a filtered source)
     - 8 bpp pixels get red
    Not emulated: right to left (hangs a card) or bottom to top, and the
    blit it does with SCALE_3D_FN 0.  With 2 or 3 it's a gradient.
***************************************************************************/

void ati_rage128_device::scaler_blit()
{
	const u32 dst_hw = m_regs[SCALE_DST_HEIGHT_WIDTH / 4];
	scale_job j;
	j.w = dst_hw & 0x3fff;
	j.h = (dst_hw >> 16) & 0x3fff;
	j.dst_x = util::sext(m_dst_x, 14);
	j.dst_y = util::sext(m_dst_y, 14);

	const int fn = BIT(m_regs[MISC_3D_STATE_CNTL_REG / 4], 8, 2);
	if (fn >= 2)
	{
		gradient_rect(j.w, j.h);
		return;
	}
	if (!fn)
	{
		LOGUNIMPL("scaler started with SCALE_3D_FN 0\n");
		return;
	}
	gart_flush();
	load_context();
	u64 src_start, src_end;
	if (!m_renderer->setup_scale(j, src_start, src_end))
		return;

	LOGENGINE("scale %s%s format %d at %08x%s pitch %u from %08x,%08x step %08x/%08x -> %dx%d at %d,%d dtype %d rop %02x\n",
			j.replicate ? "replicated" : "filtered", j.rs.blend ? " blended" : "", j.src_fmt, j.src_base, j.src_tiled ? " tiled" : "", j.src_pitch,
			j.u0, j.v0, j.x_inc, j.y_inc, j.w, j.h, j.dst_x, j.dst_y, j.dtype, BIT(m_dp_mix, 16, 8));
#ifdef RAGE128_CAPTURE
	if (m_renderer->drew_into(j.src_base, j.src_base + j.src_pitch) && !m_renderer->drew_into(m_dst_offset, m_dst_offset + 1))
		capture_shown();
#endif
	draw_scaled(j, src_start, src_end);
}


// A rectangle whose colours are the 3D engine's interpolators': GDI's GradientFill under Windows
// XP, and Mac OS X's OpenGL writes the registers too.  Afterwards the starts have moved down by the
// rectangle's rows.  A texture hangs a card here, and SETUP_CNTL bit 0 has it draw right to left and
// bottom to top; neither is emulated.
void ati_rage128_device::gradient_rect(int w, int h)
{
	const bool leftwards = !BIT(m_dp_cntl, 0), upwards = !BIT(m_dp_cntl, 1);
	scale_job j;
	j.w = w;
	j.h = h;
	j.dst_x = util::sext(m_dst_x, 14) - (leftwards ? (w - 1) : 0);
	j.dst_y = util::sext(m_dst_y, 14) - (upwards ? (h - 1) : 0);
	load_context();
	if (!m_renderer->setup_gradient(j, leftwards, upwards))
		return;

	LOGENGINE("gradient%s %dx%d at %d,%d dtype %d rop %02x\n", j.rs.blend ? " blended" : "", w, h, j.dst_x, j.dst_y, j.dtype, BIT(m_dp_mix, 16, 8));
	draw_scaled(j, 0, 0);
	for (u32 reg = RED_X_INC / 4; reg < GRADIENT_LAST / 4; reg += 3)
		m_regs[reg + 2] = (m_regs[reg + 2] + u32(h) * m_regs[reg + 1]) & 0x01ff'fff0;
}


// Draw what setup_scale() or setup_gradient() has worked out.  The source is given by the memory it
// takes, if any.
void ati_rage128_device::draw_scaled(scale_job &j, u64 src_start, u64 src_end)
{
	engine_rect(j.w, j.h, (j.replicate ? CLOCKS_PIXEL_SCALE : CLOCKS_PIXEL_SCALE_FILTER) + (j.rs.blend ? (j.bpp * CLOCKS_BYTE_READ) : 0.0f));
	m_host.active = false;
	m_host.npend = 0;

	j.dpitch = dst_pitch_bytes();
	j.dst_offset = m_dst_offset;
	j.dst_tile = m_dst_tile;

	// For a source copy with no auxiliary scissors and no "leave alone" mono
	// brush, plot() comes down to the scissor, the colour compare and the write
	// mask.  The Mac OS 9 driver leaves the compare enabled after TRANS_BITBLT.
	const int brush = BIT(m_dp_datatype, 8, 4);
	const u32 pixel_mask = (j.bpp >= 4) ? ~0U : ((1U << (j.bpp * 8)) - 1);
	j.fast = (BIT(m_dp_mix, 16, 8) == 0xcc)
			&& !(m_regs[AUX_SC_CNTL / 4] & 0x15)
			&& !((brush < BRUSH_8X8_COLOR) && (brush & 1));
	j.compare = color_compare_active();
	j.compare_pair = j.compare && !j.rs.blend && BIT(j.dst_x, 0);
	j.wmask = m_regs[DP_WRITE_MASK / 4] | ~pixel_mask;
	j.clip_l = std::max<s32>(m_sc_left, 0);
	j.clip_r = m_sc_right;
	j.clip_t = std::max<s32>(m_sc_top, 0);
	j.clip_b = m_sc_bottom;

	// The rows are independent, so a large job is shared out among the render
	// threads, as long as the source is all in VRAM and doesn't overlap the
	// rows written.  The extents are conservative: whole 16-line tiles of the
	// destination.
	const u64 vram_size = u64(m_vram_mask) + 1;
	const s32 dy0 = std::max<s32>(j.dst_y, 0), dy1 = j.dst_y + j.h - 1;
	bool parallel = m_renderer->threaded() && ((u64(j.w) * u64(j.h)) >= 4096) && (src_end <= AGP_WINDOW_BASE) && (src_end <= vram_size);
	u64 dst_start = 0, dst_end = 0;
	if (parallel && (dy1 >= 0))
	{
		dst_start = u64(m_dst_offset) + u64(j.dpitch) * u64(dy0 & ~15);
		dst_end = u64(m_dst_offset) + u64(j.dpitch) * u64((dy1 + 16) & ~15) + u64(std::max<s32>(j.dst_x + j.w, 0)) * j.bpp;
		if ((dst_end > vram_size) || ((src_start < dst_end) && (dst_start < src_end)))
			parallel = false;
	}

	// A job that needs nothing from the engine state but what it has captured
	// is queued behind the 3D before it, and emulation carries on.  That rules
	// out the general plot() path and the colour compare.
	if (!DEBUG_NO_QUEUED_2D && parallel && (dy1 >= 0) && j.fast && !j.compare)
	{
		m_renderer->queue_scale(j, u32(src_start), u32(src_end), u32(dst_start), u32(dst_end));
		return;
	}

	m_renderer->run_scale(j, parallel);
}

// The eleven dwords of the SCALING and TRANS_SCALING packets.  The microcode writes them to
// these registers in turn, and nothing else: SCALE_SRC_HEIGHT_WIDTH and most of PRIM_TEX_CNTL_C
// keep what was there.  The destination, clipping, ROP, colour compare and write mask come from
// the GUI master control header, as for a blit.
void ati_rage128_device::scale_packet(const u32 *b)
{
	static constexpr u32 regs[11] = {
		MISC_3D_STATE_CNTL_REG, TEX_CNTL_C, SCALE_COMBINE_CNTL, SCALE_3D_DATATYPE, SCALE_OFFSET_0, SCALE_PITCH,
		SCALE_START, SCALE_X_INC, SCALE_Y_INC, SCALE_DST_X_Y, SCALE_DST_HEIGHT_WIDTH };
	for (int i = 0; i < 11; i++)
		reg_w(regs[i], b[i], ~0U);
}


/***************************************************************************
    Bus-master GUI DMA

    Mac OS X copies surfaces from VRAM to system memory with a table of
    16-byte little-endian descriptors: frame buffer offset, system memory
    address, command and an unused word.  The addresses don't go through the
    GART.  It waits for BM_QUEUE_STATUS bit 27 to clear, writes the table address
    to 0xa50 with bit 0 set, and waits again.  With bit 0 clear a real card copies
    the other way.  The command has the byte count in bits 20:0 and the end of
    the list in bit 31; bit 30 repeats the same 16 bytes of VRAM.  Bits 27 and 29,
    which Mac OS X sets, make no difference, nor do 21-26 (pcipoke, rage128_bm.py
    r128_bm_gui; bit 28 froze the PC's bus).

    The copy is made at once, but takes its time to be done.
***************************************************************************/

void ati_rage128_device::gui_dma_run(u32 table, bool down)
{
	m_renderer->wait_for_render();

	address_space *const space = get_pci_busmaster_space();
	if (!space)
	{
		LOGUNIMPL("GUI DMA with no bus master space\n");
		return;
	}
	if (BIT(m_regs[BUS_CNTL / 4], 6))
		LOGENGINE("GUI DMA with BUS_MASTER_DIS set\n");

	u64 total = 0;
	for (int entry = 0; entry < 4096; entry++, table += 16)
	{
		const u32 fb = space->read_dword(table + 0) & 0x03ff'ffff;
		const u32 sys = space->read_dword(table + 4);
		const u32 cmd = space->read_dword(table + 8);
		const u32 bytes = cmd & 0x1f'ffff;
		LOGENGINE("GUI DMA %06x bytes VRAM %08x %s %08x, command %08x\n", bytes, fb, down ? "to" : "from", sys, cmd);

		const u32 mask = (cmd & BM_CMD_HOLD) ? 15 : ~0U;
		for (u32 i = 0; i < bytes; i++)
		{
			u8 &vram = m_vram[(fb + (i & mask)) & m_vram_mask];
			if (down)
				space->write_byte(sys + i, vram);
			else
				vram = space->read_byte(sys + i);
		}
		total += bytes;

		if (cmd & BM_CMD_EOL)
			break;
	}

	const attotime now = machine().time();
	m_dma_free = std::max(m_dma_free, now) + attotime::from_double(double(total) / (down ? GUI_DMA_DOWN : GUI_DMA_UP));
	m_dma_timer->adjust(m_dma_free - now);
}

TIMER_CALLBACK_MEMBER(ati_rage128_device::dma_tick)
{
	m_int_status |= INT_BM_EOL;
	update_irq();
	if (m_stalled)
		cce_run();
}


/***************************************************************************
    CCE (PM4) command processor

    The real CCE runs microcode loaded by the driver; here the packet
    formats that the microcode implements are interpreted directly.

    Type 0: register writes, count+1 dwords, optionally all to one register
    Type 1: two register writes packed into one header
    Type 2: filler
    Type 3: opcode in bits 15:8, count+1 dwords of payload
***************************************************************************/

bool ati_rage128_device::pm4_fifo_window(u32 reg)
{
	return (reg >= PM4_FIFO_DATA_EVEN) && (reg < PM4_FIFO_WINDOW_END);
}

// the microengine runs; otherwise packets wait in the FIFOs
bool ati_rage128_device::cce_freerun() const
{
	return m_regs[PM4_MICRO_CNTL / 4] & PM4_MICRO_FREERUN;
}

bool ati_rage128_device::cce_pio_mode() const
{
	switch (m_regs[PM4_BUFFER_CNTL / 4] >> 28)
	{
	case 1: case 3: case 5: case 7: case 15: return true;
	default: return false;
	}
}

bool ati_rage128_device::cce_bm_mode() const
{
	switch (m_regs[PM4_BUFFER_CNTL / 4] >> 28)
	{
	case 2: case 4: case 6: case 8: return true;
	default: return false;
	}
}

// Depth of the primary command FIFO for each PM4_BUFFER_CNTL mode: 192 entries,
// or 128 or 64 when the rest is given to the indirect and vertex FIFOs.  Mac OS X
// runs mode 7 (64 PIO, 64 vertex and 64 indirect bus master entries).
u32 ati_rage128_device::pm4_fifo_depth() const
{
	switch (m_regs[PM4_BUFFER_CNTL / 4] >> 28)
	{
	case 1: case 2: return 192;
	case 3: case 4: return 128;
	case 5: case 6: case 7: case 8: case 15: return 64;
	default: return 192;
	}
}

// Translate a card address to a PCI bus address; false means local memory.
//
// The card sees VRAM from 0 and the AGP/GART window from 32 MiB.  Each bus master
// client goes through AGP or the PCI GART: PCI_GART_PAGE bit 0 selects AGP, and
// the BM_CHUNK_0_VAL "force to PCI" bits override that per client.
//
// The CCE only fetches from system memory.  Mac OS X gives indirect buffers as
// plain GART offsets (masked to 25 bits) while Linux ORs in the 32 MiB window
// base, so command fetch addresses are taken as GART offsets either way.
// The read pointer writeback address is a physical bus address on a real PCI card, with
// or without BM_PTR_FORCE_TO_PCI, which Linux sets for them.
bool ati_rage128_device::card_to_bus(u32 addr, u32 &bus, bm_client client)
{
	const u32 chunk = m_regs[BM_CHUNK_0_VAL / 4];

	if ((client == BM_PTR) && ((chunk & BM_PTR_FORCE_TO_PCI) || !(m_chip_flags & CHIP_AGP)))
	{
		bus = addr;
		return true;
	}

	if ((client != BM_PM4) && (addr < AGP_WINDOW_BASE))
		return false;

	const u32 offset = (addr >= AGP_WINDOW_BASE) ? (addr - AGP_WINDOW_BASE) : addr;
	bool force_pci = (chunk & BM_GLOBAL_FORCE_TO_PCI) != 0;
	if (client == BM_PM4)
		force_pci = force_pci || (chunk & BM_PM4_RD_FORCE_TO_PCI);

	if (!force_pci && BIT(m_regs[PCI_GART_PAGE / 4], 0))
	{
		// AGP: the chipset GART translates the AGP aperture
		bus = m_regs[AGP_BASE / 4] + offset;
	}
	else
	{
		// PCI GART: a flat table of little-endian page addresses in system memory.
		// Entries are cached for the current command buffer or primitive (see gart_flush).
		const u32 page = offset / PCI_GART_PAGE_SIZE;
		gart_entry &cached = m_gart_cache[page % GART_CACHE_SIZE];
		if (cached.tag != ((page << 1) | 1))
		{
			address_space *const space = get_pci_busmaster_space();
			if (!space)
				return false;
			const u32 table = m_regs[PCI_GART_PAGE / 4] & ~(PCI_GART_PAGE_SIZE - 1);
			cached.bus = space->read_dword(table + page * 4) & ~(PCI_GART_PAGE_SIZE - 1);
			cached.tag = (page << 1) | 1;
		}
		bus = cached.bus | (offset & (PCI_GART_PAGE_SIZE - 1));
	}
	return true;
}

// The CPU can only rewrite GART entries between command buffers and PIO packets, so
// translations are dropped whenever the CCE starts on one, and before each primitive.
void ati_rage128_device::gart_flush()
{
	for (auto &entry : m_gart_cache)
		entry.tag = 0;
}

u32 ati_rage128_device::card_read32(u32 addr, bm_client client)
{
	u32 bus;
	if (!card_to_bus(addr, bus, client))
	{
		// command and vertex buffers in VRAM are fetched while rendering goes on
		const u32 vaddr = addr & m_vram_mask & ~3;
		m_renderer->wait_for_vram_read(vaddr);
		return get_u32le(&m_vram[vaddr]);
	}

	address_space *const space = get_pci_busmaster_space();
	if (!space)
	{
		LOGUNIMPL("bus master read from %08x with no bus master space\n", bus);
		return 0;
	}
	return space->read_dword(bus & ~3);
}

void ati_rage128_device::card_write32(u32 addr, u32 data, bm_client client)
{
	u32 bus;
	if (!card_to_bus(addr, bus, client))
	{
		const u32 vaddr = addr & m_vram_mask & ~3;
		m_renderer->wait_for_vram_write(vaddr);
		put_u32le(&m_vram[vaddr], data);
#ifdef RAGE128_CAPTURE
		if (m_capture)
			m_capture->vram(vaddr, ~0U, data);
#endif
		return;
	}

	address_space *const space = get_pci_busmaster_space();
	if (space)
		space->write_dword(bus & ~3, data);
}

// the renderer's textures in system memory, and the 2D state its slower paths need
u32 ati_rage128_device::render_read32(u32 addr) { return card_read32(addr); }
void ati_rage128_device::render_plot(int x, int y, u32 color) { plot(x, y, color, true, -1); }
bool ati_rage128_device::render_clip_test(int x, int y) const { return clip_test(x, y); }
bool ati_rage128_device::render_pattern(int x, int y, int step, u32 &color) const
{
	return pattern_pixel(x, y, color, (step >= 0) ? int(BIT(m_regs[BRUSH_Y_X / 4], 16, 5) + step) : -1);
}
u32 ati_rage128_device::render_compare(u32 src, u32 dst) const { return color_compare_keep(src, dst); }

void ati_rage128_device::cce_write(u32 data)
{
	if (!m_packet_remaining)
	{
		m_packet_header = data;
		m_packet_count = 0;
		switch (data >> 30)
		{
		case 0: m_packet_remaining = BIT(data, 16, 14) + 1; break;
		case 1: m_packet_remaining = 2; break;
		case 2: break;
		case 3: m_packet_remaining = BIT(data, 16, 14) + 1; break;
		}
		if ((data >> 30) == 0)
			LOGPACKET("CCE type 0: %u dword(s) to %04x%s\n", m_packet_remaining, (data & 0x7ff) << 2, BIT(data, 15) ? " (one register)" : "");
		else if ((data >> 30) == 1)
			LOGPACKET("CCE type 1: %04x, %04x\n", (data & 0x7ff) << 2, ((data >> 11) & 0x7ff) << 2);
		return;
	}

	const u32 index = m_packet_count++;
	m_packet_remaining--;

	switch (m_packet_header >> 30)
	{
	case 0:
	{
		// register writes are streamed as they arrive
		const u32 base = (m_packet_header & 0x7ff) << 2;
		const u32 reg = BIT(m_packet_header, 15) ? base : (base + index * 4);
		LOGPACKET("  %04x = %08x\n", reg, data);
#ifdef RAGE128_CAPTURE
		if (m_capture)
			m_capture->creg(reg, data);
#endif
		reg_w(reg, data, ~0U);
		break;
	}

	case 1:
#ifdef RAGE128_CAPTURE
		if (m_capture)
			m_capture->creg(index ? (((m_packet_header >> 11) & 0x7ff) << 2) : ((m_packet_header & 0x7ff) << 2), data);
#endif
		reg_w(index ? (((m_packet_header >> 11) & 0x7ff) << 2) : ((m_packet_header & 0x7ff) << 2), data, ~0U);
		break;

	case 3:
		m_packet[index] = data;
		if (!m_packet_remaining)
		{
			LOGPACKET("CCE packet3 %02x, %u dwords:%s\n", BIT(m_packet_header, 8, 8), m_packet_count, dump_dwords(m_packet, m_packet_count).c_str());
			cce_packet3(BIT(m_packet_header, 8, 8), m_packet, m_packet_count);
		}
		break;
	}
}

// The command stream stops at a WAIT_UNTIL until all its conditions hold in the same
// line, as on a real card (pcipoke, rage128_wait_until.py).  Bits 0-3 are the flip done,
// the raster entering and leaving the CRTC_GUI_TRIG_VLINE window, and being inside it.
// The edges only count after the wait has started, and each ends one wait only.  Bit 10
// waits for the number of entries in bits 26:20, at least one, to be queued behind it
// (counted in dwords for the CCE here, not the register writes they turn into).  The
// others, for bus master channels and the overlay, are always done.
bool ati_rage128_device::wait_done(u32 edges) const
{
	const u32 wait = m_regs[WAIT_UNTIL / 4];
	if ((wait & WAIT_CRTC_OFFSET) && m_flip_pending)
		return false;
	if (wait & ~edges & (WAIT_RE_CRTC_VLINE | WAIT_FE_CRTC_VLINE))
		return false;
	if ((wait & WAIT_CRTC_VLINE) && !m_trig_inside)
		return false;
	if ((wait & WAIT_BM_VIP3) && dma_busy())
		return false;
	if ((wait & WAIT_CMDFIFO) && (cce_waiting() < std::max<u32>(BIT(wait, 20, 7), 1)))
		return false;
	return true;
}

bool ati_rage128_device::cce_ring_enabled() const
{
	return cce_bm_mode() && cce_freerun();
}

// what's left to run: host writes held behind a wait, indirect buffers and the ring
u32 ati_rage128_device::cce_waiting() const
{
	u32 count = m_held_count;
	for (u32 i = 0; i < m_ib_level; i++)
		count += m_ib[i].left;
	if (cce_ring_enabled())
		count += (m_regs[PM4_BUFFER_DL_WPTR / 4] - m_regs[PM4_BUFFER_DL_RPTR / 4]) & ((2U << (m_regs[PM4_BUFFER_CNTL / 4] & 0x1f)) - 1);
	return count;
}

// Room in the CCE's primary FIFO.  Behind a wait or a busy engine, packets fill the 64-entry
// command FIFO first, unless an indirect buffer is in the way.  A stopped CCE takes two dwords out.
u32 ati_rage128_device::pm4_fifo_free() const
{
	const u32 depth = pm4_fifo_depth();
	u32 used;
	if (!held_up())
		used = std::max<u32>(m_held_count, 2) - 2;
	else if (m_ib_level)
		used = m_held_count;
	else
		used = std::max<u32>(cce_waiting(), 65) - 65;
	return depth - std::min(used, depth);
}

// GUI_STAT and PM4_STAT while something waits: busy, ENG_EV_BUSY (bit 21) behind a
// WAIT_UNTIL (left out behind a busy engine; not checked on a card), and bits 17:16 when
// the CCE is held up, or stopped with packets waiting
u32 ati_rage128_device::stalled_status(u32 free) const
{
	const bool cce = !held_up() || ((cce_pio_mode() || cce_bm_mode()) && (cce_waiting() > 65));
	return 0x8000'0000 | (m_stalled ? 0x0020'0000 : 0) | (cce ? 0x0003'0000 : 0) | free;
}

// Run the command stream until there's nothing left, or a WAIT_UNTIL or a busy engine holds
// it up: the indirect buffer in progress, then host writes held behind an earlier wait, then
// the ring.  With FREERUN clear only register writes go on.  edges are the window's ends the
// raster has just passed.
void ati_rage128_device::cce_run(u32 edges)
{
	if (m_cce_running || m_engine_behind)
		return;
	if (m_stalled && !wait_done(edges))
		return;

	m_cce_running = true;
	gart_flush();

	const u32 cntl = m_regs[PM4_BUFFER_CNTL / 4];
	const u32 size = 2U << (cntl & 0x1f);
	const bool ring = cce_ring_enabled();
	if (ring && BIT(m_regs[BUS_CNTL / 4], 6))
		LOGCCE("ring fetch with BUS_MASTER_DIS set\n");
	u32 guard = size;

	do
	{
		m_stalled = false;
		if (m_ib_level && cce_freerun())
		{
			ib_state &ib = m_ib[m_ib_level - 1];
			if (ib.left)
			{
				const u32 addr = ib.addr;
				ib.addr += 4;
				ib.left--;
				m_cce_fetched = true;
				cce_write(card_read32(addr, BM_PM4));
				m_cce_fetched = false;
			}
			else
			{
				if (m_packet_remaining)
					LOGCCE("indirect buffer ended inside a packet\n");
				m_packet_header = ib.header;
				m_packet_remaining = ib.remaining;
				m_packet_count = ib.count;
				m_ib_level--;
			}
		}
		else if (m_held_count && (cce_freerun() || !pm4_fifo_window(m_held[m_held_head].reg)))
		{
			const held_write w = m_held[m_held_head];
			m_held_head = (m_held_head + 1) % HELD_MAX;
			m_held_count--;
			if (w.reg == PM4_IW_INDSIZE)
				cce_start_indirect(w.ib_addr, w.data & 0x007f'ffff);
			else
			{
#ifdef RAGE128_CAPTURE
				capture_host_write(w.reg, w.data, w.mem_mask);
#endif
				reg_w(w.reg, w.data, w.mem_mask);
			}
		}
		else if (ring && guard && ((m_regs[PM4_BUFFER_DL_RPTR / 4] ^ m_regs[PM4_BUFFER_DL_WPTR / 4]) & (size - 1)))
		{
			const u32 rptr = m_regs[PM4_BUFFER_DL_RPTR / 4] & (size - 1);
			const u32 data = card_read32(m_regs[PM4_BUFFER_OFFSET / 4] + rptr * 4, BM_PM4);
			m_regs[PM4_BUFFER_DL_RPTR / 4] = (rptr + 1) & (size - 1);
			guard--;
			m_cce_fetched = true;
			cce_write(data);
			m_cce_fetched = false;
		}
		else
			break;
		if (m_engine_work >= ENGINE_SETTLE)
			engine_settle();
	}
	while (!m_engine_behind && (!m_stalled || wait_done(0)));
	engine_settle();

	m_cce_running = false;
	if (m_engine_behind)
		m_renderer->kick_if_idle();
	else
		m_renderer->kick_render();

	if (ring && !(cntl & PM4_BUFFER_CNTL_NOUPDATE) && m_regs[PM4_BUFFER_DL_RPTR_ADDR / 4])
		card_write32(m_regs[PM4_BUFFER_DL_RPTR_ADDR / 4], m_regs[PM4_BUFFER_DL_RPTR / 4] & (size - 1), BM_PTR);
}

// An indirect buffer is fired by a Type 0 write to PM4_IW_INDSIZE, so the outer
// packet is a register write that needs only its header and position kept.
void ati_rage128_device::cce_start_indirect(u32 addr, u32 dwords)
{
	if (m_ib_level >= std::size(m_ib))
	{
		LOGCCE("indirect buffer nested too deeply\n");
		return;
	}
	LOGCCE("indirect buffer at %08x, %u dwords\n", addr, dwords);
	addr &= ~7U;        // a real card fetches 8 bytes at a time
	gart_flush();

	ib_state &ib = m_ib[m_ib_level++];
	ib.addr = addr;
	ib.left = dwords;
	ib.header = m_packet_header;
	ib.remaining = m_packet_remaining;
	ib.count = m_packet_count;
	m_packet_remaining = 0;
	cce_run();
}

void ati_rage128_device::cce_packet3(u8 opcode, const u32 *data, u32 count)
{
#ifdef RAGE128_CAPTURE
	if (m_capture && (opcode != 0x23) && (opcode != 0x25))      // draws: render_prim()
		m_capture->packet(m_packet_header, data, count);
#endif

	// 0x28 has a handler only in Windows XP's microcode: BITBLT with a header, whether
	// or not bit 7 is set.  Words 4-12 of the microcode are the handlers' addresses,
	// a byte each from 0x10 (NOP) on.
	if ((opcode & 0x7f) == 0x28)
	{
		if ((m_pm4_microcode[10][1] & 0xff) == (m_pm4_microcode[4][1] & 0xff))
		{
			LOGCCE("packet3 %02x isn't in this microcode\n", opcode);
			return;
		}
		opcode = 0x92;
	}

	// 2D packets draw straight into VRAM, after the 3D queued before them
	switch (opcode & 0x7f)
	{
	case 0x10: case 0x1e: case 0x1f: case 0x20: case 0x21: case 0x23: case 0x25: case 0x2c: case 0x2d: case 0x2e: case 0x31:
		break;
	// rectangles, host data and the scaler wait for the 3D they overlap themselves
	case 0x11: case 0x12: case 0x13: case 0x14: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d:
		break;
	default:
		m_renderer->wait_for_render();
		break;
	}

	u32 idx = 0;
	auto next = [&idx, data, count] () -> u32 { return (idx < count) ? data[idx++] : 0; };

	// after SET_MODE_24BPP the microcode turns X into byte columns
	auto load_scissors = [this, &next] () {
		u32 tl = next(), br = next();
		if (m_cce_24bpp)
		{
			tl = (tl & 0xffff'0000) | ((tl * 3) & 0xffff);
			br = (br & 0xffff'0000) | ((br * 3 + 2) & 0xffff);
		}
		reg_w(SC_TOP_LEFT, tl, ~0U);
		reg_w(SC_BOTTOM_RIGHT, br, ~0U);
	};

	// The CNTL_ variants start with GUI master control and the state it selects:
	// pitch/offset words for GMC bits 0 and 1, then clipping words for bits 2
	// and 3 (one for the source, two for the destination), then the brush,
	// BRUSH_Y_X for bit 31 and source colours.  Every packet carries the words
	// its GMC asks for, whether it has a source or not.
	//
	// Mono brushes send the background and foreground colours if they're FG_BG
	// and only the foreground if FG_LA, then the pattern.  The 8x1 and 1x8 colour
	// brushes send 16 dwords at 24 and 32 bpp, of which only the first 8 are used.
	auto load_header = [this, &next, &load_scissors] (bool src_colours) {
		const u32 gmc = next();
		gmc_w(gmc);
		if (gmc & GMC_SRC_PITCH_OFFSET_CNTL)
			reg_w(SRC_PITCH_OFFSET, next(), ~0U);
		if (gmc & GMC_DST_PITCH_OFFSET_CNTL)
			reg_w(DST_PITCH_OFFSET, next(), ~0U);
		if (gmc & GMC_SRC_CLIPPING)
			reg_w(SRC_SC_BOTTOM_RIGHT, next(), ~0U);
		if (gmc & GMC_DST_CLIPPING)
			load_scissors();

		const u32 brush = BIT(gmc, 4, 4);
		switch (brush)
		{
		case BRUSH_8X8_MONO_FG_BG:
		case BRUSH_8X8_MONO_FG_LA:
		case BRUSH_8X1_MONO_FG_BG:
		case BRUSH_8X1_MONO_FG_LA:
		case BRUSH_1X8_MONO_FG_BG:
		case BRUSH_1X8_MONO_FG_LA:
		case BRUSH_32X1_MONO_FG_BG:
		case BRUSH_32X1_MONO_FG_LA:
		case BRUSH_32X32_MONO_FG_BG:
		case BRUSH_32X32_MONO_FG_LA:
		{
			// the odd (FG_LA) types leave background pixels alone and carry no background colour
			if (!(brush & 1))
				m_regs[DP_BRUSH_BKGD_CLR / 4] = next();
			m_regs[DP_BRUSH_FRGD_CLR / 4] = next();
			const int rows = (brush <= BRUSH_8X8_MONO_FG_LA) ? 2 : (brush <= BRUSH_32X1_MONO_FG_LA) ? 1 : 32;
			for (int i = 0; i < rows; i++)
				m_regs[BRUSH_DATA0 / 4 + i] = next();
			break;
		}
		case BRUSH_8X8_COLOR:
		{
			const int n = (dst_bpp() >= 3) ? 64 : (16 * std::max(1, dst_bpp()));
			for (int i = 0; i < n; i++)
				m_regs[BRUSH_DATA0 / 4 + i] = next();
			break;
		}
		case BRUSH_8X1_COLOR:
		case BRUSH_1X8_COLOR:
		{
			const int n = (dst_bpp() >= 3) ? 16 : (2 * std::max(1, dst_bpp()));
			for (int i = 0; i < n; i++)
				m_regs[BRUSH_DATA0 / 4 + i] = next();
			break;
		}
		case BRUSH_SOLID_COLOR:
			m_regs[DP_BRUSH_FRGD_CLR / 4] = next();
			break;
		default:
			break;
		}

		if (gmc & GMC_LD_BRUSH_Y_X)
			m_regs[BRUSH_Y_X / 4] = next();

		if (src_colours)
		{
			m_regs[DP_SRC_FRGD_CLR / 4] = next();
			m_regs[DP_SRC_BKGD_CLR / 4] = next();
		}
	};

	// a bitmap from the packet, through the host data path; the packet may be short of data
	auto host_bitmap = [this, &idx, data, count] (s32 x, s32 y, u32 w, u32 h, u32 dwords) {
		const u32 avail = std::min(dwords, count - idx);
		const float before = m_engine_work;
		m_dp_cntl = 3;
		m_dst_x = x;
		m_dst_y = y;
		m_dst_width = w;
		m_dst_height = h;
		if (DEBUG_NO_QUEUED_2D || !queue_host_blit(data + idx, avail))
		{
			gui_trigger_rect();
			m_host.packet = true;
			for (u32 i = 0; i < avail; i++)
				host_data_w(data[idx + i], i == avail - 1);
		}
		// drawing it and waiting for it go on at the same time.  AGP isn't measured
		if (m_cce_fetched && !(m_chip_flags & CHIP_AGP))
			m_engine_work = std::max(m_engine_work, before + float(avail) * CLOCKS_DWORD_FETCH);
		idx += avail;
	};

	const bool cntl = BIT(opcode, 7);

	switch (opcode & 0x7f)
	{
	case 0x10:  // NOP
		break;

	case 0x11:  // PAINT: (top << 16) | left, then the exclusive (bottom << 16) | right
		if (cntl)
			load_header(false);
		m_dp_cntl = 3;
		while (count - idx >= 2)
		{
			const u32 tl = next(), br = next();
			m_dst_x = lo16s(tl);
			m_dst_y = hi16s(tl);
			m_dst_width = std::clamp<s32>(lo16s(br) - m_dst_x, 0, 0x3fff);
			m_dst_height = std::clamp<s32>(hi16s(br) - m_dst_y, 0, 0x3fff);
			gui_trigger_rect();
		}
		break;

	case 0x1a:  // PAINT_MULTI: (x << 16) | y, then (width << 16) | height
		if (cntl)
			load_header(false);
		m_dp_cntl = 3;
		while (count - idx >= 2)
		{
			const u32 xy = next(), wh = next();
			m_dst_x = hi16s(xy);
			m_dst_y = lo16s(xy);
			m_dst_width = (wh >> 16) & 0x3fff;
			m_dst_height = wh & 0x3fff;
			gui_trigger_rect();
		}
		break;

	case 0x12:  // BITBLT
	case 0x1b:  // BITBLT_MULTI
	case 0x1c:  // TRANS_BITBLT
	{
		// the non-CNTL forms use the current engine state
		if (cntl && count)
			load_header(BIT(data[0], 12, 2) != 3);

		// TRANS_BITBLT puts the colour compare state between the header and the blits.
		// The Mac OS 9 accelerator sends CLR_CMP_CNTL = 0x01000005 (write source pixels
		// that differ from the key) with the port background colour as the key, and its
		// GMC leaves CLR_CMP_CNTL_DIS clear.  The non-CNTL form is assumed to match.
		if ((opcode & 0x7f) == 0x1c)
		{
			reg_w(CLR_CMP_CNTL, next(), ~0U);
			reg_w(CLR_CMP_CLR_SRC, next(), ~0U);
			reg_w(CLR_CMP_CLR_DST, next(), ~0U);
		}

		while (count - idx >= 3)
		{
			const u32 sxy = next(), dxy = next(), wh = next();
			s32 sx = hi16s(sxy), sy = lo16s(sxy);
			s32 dx = hi16s(dxy), dy = lo16s(dxy);
			const int w = (wh >> 16) & 0x3fff, h = wh & 0x3fff;

			// the microcode picks a direction that keeps overlapping copies correct
			int dirs = 3;
			if (m_src_offset == m_dst_offset && m_src_pitch == m_dst_pitch)
			{
				if (sx < dx)
				{
					dirs &= ~1;
					sx += w - 1;
					dx += w - 1;
				}
				if (sy < dy)
				{
					dirs &= ~2;
					sy += h - 1;
					dy += h - 1;
				}
			}
			m_dp_cntl = (m_dp_cntl & ~3U) | dirs;
			m_src_x = sx; m_src_y = sy;
			m_dst_x = dx; m_dst_y = dy;
			m_dst_width = w;
			m_dst_height = h;
			gui_trigger_rect();
		}
		m_dp_cntl |= 3;
		break;
	}

	case 0x13:  // SMALL_TEXT
	{
		// The colour and the baseline's (y << 16) | x, then a dword for each glyph:
		// the step from the last glyph's origin in bits 7:0, the top row's height above
		// the baseline in 15:8, both signed, the width in 23:16 and the height in 31:24.
		// Its bits follow, the rows packed.  A 0x0 glyph only moves the origin.
		if (cntl)
			load_header(false);
		m_regs[DP_SRC_FRGD_CLR / 4] = next();
		const u32 yx = next();
		s32 x = lo16s(yx);
		while (idx < count)
		{
			const u32 glyph = next();
			const u32 w = BIT(glyph, 16, 8), h = BIT(glyph, 24, 8);
			x += s8(glyph);
			if (w && h)
				host_bitmap(x, hi16s(yx) - s8(glyph >> 8), w, h, (w * h + 31) / 32);
		}
		break;
	}

	case 0x14:  // HOSTDATA_BLT: bitmaps as (y << 16) | x, (height << 16) | width, a dword count and the data
		if (cntl)
			load_header(true);
		while (count - idx >= 3)
		{
			const u32 yx = next(), hw = next(), dwords = next();
			host_bitmap(lo16s(yx), hi16s(yx), hw & 0x3fff, (hw >> 16) & 0x3fff, dwords);
		}
		break;

	case 0x19:  // NEXT_CHAR: one more bitmap with the state already set, its data to the end of the packet
	{
		const u32 yx = next(), hw = next();
		host_bitmap(lo16s(yx), hi16s(yx), hw & 0x3fff, (hw >> 16) & 0x3fff, count - idx);
		break;
	}

	case 0x15:  // POLYLINE: a list of (y << 16) | x points joined by Bresenham lines
	{
		// Each segment is a line without its end point, or with it if DP_CNTL
		// DST_LAST_PEL is set (the Mac OS 9 accelerator sets it around each polyline),
		// so inner points are then drawn twice.  The microcode clears BRUSH_Y_X, a
		// header's included, and the line pattern runs on from segment to segment.
		if (cntl)
			load_header(false);
		if (idx >= count)
			break;
		m_regs[BRUSH_Y_X / 4] = 0;
		m_regs[DP_CNTL / 4] = (m_regs[DP_CNTL / 4] & ~DP_BRES_SIGN) | DP_POLY_LINE;
		u32 from = next();
		while (idx < count)
		{
			const u32 to = next();
			const s32 dx = lo16s(to) - lo16s(from), dy = hi16s(to) - hi16s(from);
			const s32 major = std::max(std::abs(dx), std::abs(dy)), minor = std::min(std::abs(dx), std::abs(dy));
			m_dp_cntl = ((dx > 0) ? 1 : 0) | ((dy > 0) ? 2 : 0) | ((std::abs(dy) > std::abs(dx)) ? 4 : 0);
			m_dst_x = lo16s(from);
			m_dst_y = hi16s(from);
			m_regs[DST_BRES_ERR / 4] = u32(-major);
			m_regs[DST_BRES_INC / 4] = u32(2 * minor);
			m_regs[DST_BRES_DEC / 4] = u32(-2 * major);
			m_regs[DST_BRES_LNTH / 4] = u32(major);
			gui_trigger_line();
			from = to;
		}
		break;
	}

	case 0x18:  // POLYSCANLINES
	case 0x1d:  // PLY_NEXTSCAN: more of them, with the state already set
	{
		// POLYSCANLINES has a count of entries, then for each a count of spans,
		// (height << 16) | y and the spans as (x_end << 16) | x_start, the end
		// exclusive.  It may stop after the header, just to set up the state.
		// PLY_NEXTSCAN is a single entry without either count.
		const bool more = (opcode & 0x7f) == 0x1d;
		if (cntl)
			load_header(false);
		m_dp_cntl = 3;
		for (u32 entries = more ? 1 : next(); entries && (idx < count); entries--)
		{
			u32 spans = more ? count : next();
			const u32 line = next();
			for ( ; spans && (idx < count); spans--)
			{
				const u32 span = next();
				m_dst_x = lo16s(span);
				m_dst_y = lo16s(line);
				m_dst_width = std::clamp<s32>(hi16s(span) - m_dst_x, 0, 0x3fff);
				m_dst_height = (line >> 16) & 0x3fff;
				gui_trigger_rect();
			}
		}
		break;
	}

	case 0x1e:  // SET_SCISSORS: (top << 16) | left, then the inclusive bottom-right corner
		load_scissors();
		break;

	case 0x1f:  // SET_MODE_24BPP
		m_cce_24bpp = next() != 0;
		break;

	case 0x31:  // one dword (0, 0x40, 0x100 or 0x400) around flushes and DVD motion compensation
		LOGCCE("packet3 %02x (%08x) ignored\n", opcode, count ? data[0] : 0);
		break;

	case 0x16:  // SCALING
	case 0x17:  // TRANS_SCALING
	{
		// The GUI master control header, the colour compare state for TRANS_SCALING,
		// then an 11-dword scaler block.  Mac OS 9 presents RAVE frames rendered at
		// a lower resolution with CNTL_SCALING.
		if (cntl && count)
			load_header(BIT(data[0], 12, 2) != 3);
		if ((opcode & 0x7f) == 0x17)
		{
			reg_w(CLR_CMP_CNTL, next(), ~0U);
			reg_w(CLR_CMP_CLR_SRC, next(), ~0U);
			reg_w(CLR_CMP_CLR_DST, next(), ~0U);
		}
		if (count - std::min(idx, count) < 11)
		{
			LOGUNIMPL("packet3 %02x: scaler block cut short (%u dwords):%s\n", opcode, count, dump_dwords(data, count).c_str());
			break;
		}
		scale_packet(data + idx);
		break;
	}

	case 0x20:  // 3D_SAVE_CONTEXT
	case 0x21:  // 3D_PLAY_CONTEXT
	case 0x2d:  // PURGE
		LOGCCE("packet3 %02x ignored\n", opcode);
		break;

	case 0x23:  // 3D_RNDR_GEN_INDX_PRIM
	{
		const u32 vb = next();
		const u32 vb_size = next();
		const u32 fmt = next();
		const u32 vc = next();
		LOG3D("3D_RNDR_GEN_INDX_PRIM: vertex buffer %08x size %08x format %03x VC_CNTL %08x (prim %d walk %d, %u vertices), %u dwords follow:%s\n",
				vb, vb_size, fmt, vc, vc & 0xf, BIT(vc, 4, 2), vc >> 16, count - std::min(idx, count),
				dump_dwords(data + std::min(idx, count), count - std::min(idx, count)).c_str());
		if (BIT(vc, 4, 2) == 1)
		{
			// indices follow, two per dword
			render_prim(fmt, vc, nullptr, 0, vb, data + idx, (count - idx) * 2);
		}
		else
			render_prim(fmt, vc, nullptr, 0, vb, nullptr, 0);
		break;
	}

	case 0x25:  // 3D_RNDR_GEN_PRIM
	{
		const u32 fmt = next();
		const u32 vc = next();
		LOG3D("3D_RNDR_GEN_PRIM: format %03x VC_CNTL %08x (prim %d walk %d, %u vertices of %u dwords), %u dwords follow\n",
				fmt, vc, vc & 0xf, BIT(vc, 4, 2), vc >> 16, vertex_dwords(fmt), count - std::min(idx, count));
		if (BIT(vc, 4, 2) == 3)
			render_prim(fmt, vc, data + idx, count - idx, 0, nullptr, 0);
		else
			LOGUNIMPL("3D_RNDR_GEN_PRIM walk mode %d\n", BIT(vc, 4, 2));
		break;
	}

	case 0x2c:  // LOAD_PALETTE: the source datatype, then ARGB8888 entries from entry 0, kept as RGB565
		reg_w(SCALE_3D_DATATYPE, next(), ~0U);
		reg_w(MISC_3D_STATE_CNTL_REG, 0x100, ~0U);
		reg_w(TEX_PALETTE_WR_INDEX, 0x1000, ~0U);
		while (idx < count)
			reg_w(TEX_PALETTE_WR, next(), ~0U);
		break;

	case 0x2e:  // NEXT_VERTEX_BUNDLE
		LOGUNIMPL("NEXT_VERTEX_BUNDLE not supported\n");
		break;

	default:
		LOGUNIMPL("packet3 opcode %02x (%u dwords) not supported\n", opcode, count);
		break;
	}
}

/***************************************************************************
    3D engine

    Vertices arrive through 3D_RNDR_GEN_PRIM (inline) or
    3D_RNDR_GEN_INDX_PRIM (from a vertex buffer, listed or indexed).
    The setup engine and pixel pipeline are modelled in software, in
    rage128_render.cpp.  The
    register state is captured once per primitive packet (setup_raster_state)
    and triangles are walked one span per row with plane equations.

    Texturing follows 86Box's Rage 128 (vid_ati_rage128_3d.c), which was
    checked against real games:
    - the largest level is in offset slot TEX_SIZE - TEX_MIN_SIZE, and each
      lower slot holds the next smaller level, so a full mip chain from
      256x256 down to 1x1 puts the base level in PRIM_TEX_8_OFFSET_C and the
      1x1 level in PRIM_TEX_0_OFFSET_C
    - the largest level is 2^TEX_PITCH texels wide (also its pitch) and
      2^TEX_HEIGHT high; TEX_SIZE is the log2 of the larger side
    - S and T are normalised; with SCALE_3D_CNTL bit 30 (TEX_MAP_ALPHA_IN_
      TEXTURE) clear, texture alpha reads as 0xFF after the chroma key test
***************************************************************************/

namespace {

// CCE_VC_FRMT bits
constexpr u32 VC_FRMT_RHW           = 1U << 0;
constexpr u32 VC_FRMT_DIFFUSE_BGR   = 1U << 1;
constexpr u32 VC_FRMT_DIFFUSE_A     = 1U << 2;
constexpr u32 VC_FRMT_DIFFUSE_ARGB  = 1U << 3;
constexpr u32 VC_FRMT_SPEC_BGR      = 1U << 4;
constexpr u32 VC_FRMT_SPEC_F        = 1U << 5;
constexpr u32 VC_FRMT_SPEC_FRGB     = 1U << 6;
constexpr u32 VC_FRMT_S_T           = 1U << 7;
constexpr u32 VC_FRMT_S2_T2         = 1U << 8;
constexpr u32 VC_FRMT_RHW2          = 1U << 9;

} // anonymous namespace

u32 ati_rage128_device::vertex_dwords(u32 f)
{
	// x, y, z then the optional fields in order
	return 3
			+ ((f & VC_FRMT_RHW) ? 1 : 0)
			+ ((f & VC_FRMT_DIFFUSE_BGR) ? 3 : 0)
			+ ((f & VC_FRMT_DIFFUSE_A) ? 1 : 0)
			+ ((f & VC_FRMT_DIFFUSE_ARGB) ? 1 : 0)
			+ ((f & VC_FRMT_SPEC_BGR) ? 3 : 0)
			+ ((f & VC_FRMT_SPEC_F) ? 1 : 0)
			+ ((f & VC_FRMT_SPEC_FRGB) ? 1 : 0)
			+ ((f & VC_FRMT_S_T) ? 2 : 0)
			+ ((f & VC_FRMT_S2_T2) ? 2 : 0)
			+ ((f & VC_FRMT_RHW2) ? 1 : 0);
}

bool ati_rage128_device::fetch_vertex(u32 f, const u32 *&src, const u32 *end, vertex3d &v)
{
	if (end - src < ptrdiff_t(vertex_dwords(f)))
		return false;

	auto flt = [&src] () { return u2f(*src++); };

	// A colour or fog factor is multiplied by 256, cut to a whole number and limited to
	// 0-255 before it's interpolated (pcipoke, rage128_3d_tri.py r128_tri_colour).  The
	// limit shows: Mac OS X's Chess sends 1.28 for its lit board.
	auto colour = [&flt] () {
		const float c = std::floor(flt() * 256.0f);
		return (c > 0.0f) ? std::min(c, 255.0f) : 0.0f;     // also catches NaN
	};

	v.x = flt();
	v.y = flt();
	// Z is limited to 0-1 here, not in each pixel (pcipoke, rage128_3d_pipe.py r128_pipe_range)
	v.z = std::clamp(flt(), 0.0f, 1.0f);
	v.w = (f & VC_FRMT_RHW) ? flt() : 1.0f;
	v.r = v.g = v.b = v.a = 255.0f;
	v.sr = v.sg = v.sb = 0.0f;
	v.sf = 255.0f;
	v.s0 = v.t0 = v.s1 = v.t1 = 0.0f;

	if (f & VC_FRMT_DIFFUSE_BGR)
	{
		v.b = colour();
		v.g = colour();
		v.r = colour();
	}
	if (f & VC_FRMT_DIFFUSE_A)
		v.a = colour();
	if (f & VC_FRMT_DIFFUSE_ARGB)
	{
		const u32 c = *src++;
		v.a = float(c >> 24);
		v.r = float((c >> 16) & 0xff);
		v.g = float((c >> 8) & 0xff);
		v.b = float(c & 0xff);
	}
	if (f & VC_FRMT_SPEC_BGR)
	{
		v.sb = colour();
		v.sg = colour();
		v.sr = colour();
	}
	if (f & VC_FRMT_SPEC_F)
		v.sf = colour();
	if (f & VC_FRMT_SPEC_FRGB)
	{
		const u32 c = *src++;
		v.sf = float(c >> 24);
		v.sr = float((c >> 16) & 0xff);
		v.sg = float((c >> 8) & 0xff);
		v.sb = float(c & 0xff);
	}
	if (f & VC_FRMT_S_T)
	{
		v.s0 = flt();
		v.t0 = flt();
	}
	if (f & VC_FRMT_S2_T2)
	{
		v.s1 = flt();
		v.t1 = flt();
	}
	if (f & VC_FRMT_RHW2)
		src++;

	return true;
}

bool ati_rage128_device::fetch_vertex_mem(u32 f, u32 addr, vertex3d &v)
{
	u32 buf[24];
	const u32 n = vertex_dwords(f);
	for (u32 i = 0; i < n; i++)
		buf[i] = card_read32(addr + i * 4);
	const u32 *p = buf;
	return fetch_vertex(f, p, buf + n, v);
}

// The 3D engine draws where the 2D engine does: the destination, its datatype, the raster
// operation and the scissors exist once, whichever address they're written by (pcipoke,
// rage128_3d_pipe.py r128_pipe_regs).  Here the 2D engine has them; this puts them where the
// renderer reads them.
void ati_rage128_device::load_context()
{
	constexpr u32 GMC_SHARED = 0x07ff'fff0;
	m_regs[DST_PITCH_OFFSET_C / 4] = ((m_dst_offset >> 5) & 0x1f'ffff) | ((m_dst_pitch & 0x3ff) << 21) | (m_dst_tile ? 0x8000'0000 : 0);
	m_regs[DP_GUI_MASTER_CNTL_C / 4] = (m_regs[DP_GUI_MASTER_CNTL_C / 4] & ~GMC_SHARED) | (gmc_r() & GMC_SHARED);
	m_regs[SC_TOP_LEFT_C / 4] = (u32(m_sc_top & 0xffff) << 16) | (m_sc_left & 0xffff);
	m_regs[SC_BOTTOM_RIGHT_C / 4] = (u32(m_sc_bottom & 0xffff) << 16) | (m_sc_right & 0xffff);
}

void ati_rage128_device::render_prim(u32 vc_format, u32 vc_cntl, const u32 *inline_data, u32 inline_count, u32 vb_addr, const u32 *indices, u32 index_count)
{
	const int prim = vc_cntl & 0xf;
	const int walk = BIT(vc_cntl, 4, 2);
	const u32 num = vc_cntl >> 16;
	const u32 stride = vertex_dwords(vc_format) * 4;

	// a 2D DP_GUI_MASTER_CNTL turns 3D drawing off (pcipoke, rage128_3d_pipe.py r128_pipe_regs)
	if (!(m_regs[MISC_3D_STATE_CNTL_REG / 4] & 0x300))
		return;

	gart_flush();
	load_context();
	m_renderer->setup_raster_state();
	const raster_state &rs = m_renderer->state();
#ifdef RAGE128_CAPTURE
	if (m_capture)
		capture_draw(vc_format, vc_cntl, inline_data, inline_count, vb_addr, indices, index_count);
#endif

	m_verts.clear();
	for (u32 i = 0; i < num; i++)
	{
		vertex3d v;
		bool ok = false;
		switch (walk)
		{
		case 3:     // inline in the packet
		{
			const u32 *p = inline_data + i * (stride / 4);
			ok = (i + 1) * (stride / 4) <= inline_count && fetch_vertex(vc_format, p, inline_data + inline_count, v);
			break;
		}
		case 2:     // sequential from the vertex buffer
			ok = fetch_vertex_mem(vc_format, vb_addr + i * stride, v);
			break;
		case 1:     // indexed
			if (indices && i < index_count)
			{
				const u32 index = (indices[i >> 1] >> ((i & 1) * 16)) & 0xffff;
				ok = fetch_vertex_mem(vc_format, vb_addr + index * stride, v);
			}
			break;
		}
		if (!ok)
			break;
		m_verts.push_back(v);
	}

	LOG3D("prim %d walk %d: %u vertices, format %03x, FPU_SETUP %08x SETUP_CNTL %08x (shade %d) TEX_CNTL_C %08x MISC %08x SCALE_3D_CNTL %08x Z_STEN %08x FOG_COLOR %08x DST %08x Z %08x/%08x\n",
			prim, walk, u32(m_verts.size()), vc_format, rs.fpu_setup, m_regs[SETUP_CNTL / 4], rs.shade, rs.tex_cntl, rs.misc,
			m_regs[SCALE_3D_CNTL / 4], m_regs[Z_STEN_CNTL_C / 4], m_regs[FOG_COLOR_C / 4],
			m_regs[DST_PITCH_OFFSET_C / 4], m_regs[Z_OFFSET_C / 4], m_regs[Z_PITCH_C / 4]);
	if (m_verts.size() != num)
		LOG3D("  only %u of %u vertices fetched\n", u32(m_verts.size()), num);
	if ((VERBOSE & LOG_3D) && (walk != 3))
	{
		u32 bus = 0;
		const bool system = card_to_bus(vb_addr, bus, BM_DATA);
		LOG3D("  vertex buffer %08x is %s %08x\n", vb_addr, system ? "system memory at" : "VRAM at", system ? bus : (vb_addr & m_vram_mask));
	}
	if (indices)
		LOG3D("  indices:%s\n", dump_dwords(indices, std::min<u32>((index_count + 1) / 2, 8)).c_str());
	for (size_t i = 0; i < std::min<size_t>(m_verts.size(), 8); i++)
	{
		const vertex3d &v = m_verts[i];
		LOG3D("  v%u: %.2f,%.2f z %f rhw %f argb %.0f,%.0f,%.0f,%.0f spec %.0f,%.0f,%.0f fog %.0f st %f,%f st2 %f,%f\n",
				u32(i), v.x, v.y, v.z, v.w, v.a, v.r, v.g, v.b, v.sr, v.sg, v.sb, v.sf, v.s0, v.t0, v.s1, v.t1);
	}
	if (rs.textured)
	{
		for (int unit = 0; unit < 2; unit++)
		{
			const texunit &tu = rs.tex[unit];
			if (tu.enabled)
			{
				LOG3D("  tex%d: %dx%d format %d, base slot %d at %08x, PRIM/SEC_TEX_CNTL %08x (min %d, mag %s%s), wrap %d/%d, combine %08x\n",
						unit, 1 << tu.width_l2, 1 << tu.height_l2, tu.fmt, tu.top, tu.offset[tu.top], tu.cntl,
						tu.min_filter, tu.linear_mag ? "linear" : "nearest", tu.mip_disable ? ", no mips" : "", tu.s_mode, tu.t_mode, tu.combine);
			}
		}
	}

	const std::vector<vertex3d> &verts = m_verts;
	const size_t n = verts.size();

	// Vertices go in while the triangles before them are drawn, so they only show with small
	// triangles, which take as long as their vertices do (pcipoke, rage128_3d_time.py
	// r128_time_shape and rage128_3d_dma_time.py).  Lines and points don't show it.
	const size_t triangles = ((prim == 4) || (prim == 7)) ? (n / 3) : ((prim > 4) && (n > 2)) ? (n - 2) : 0;
	const float least = triangles ? (float(n) * float(vertex_dwords(vc_format)) * CLOCKS_VERTEX_DWORD[m_cce_fetched ? 1 : 0] / float(triangles)) : 0.0f;
	auto draw = [this, least] (u8 kind, const vertex3d &v0, const vertex3d &v1, const vertex3d &v2, bool swapped = false, u8 first = 0) {
		m_engine_work += std::max(m_renderer->prim_clocks(kind, v0, v1, v2), least);
		m_renderer->queue_prim(kind, v0, v1, v2, swapped, first);
	};
	// The "first" vertex of flat shading is Direct3D's: the oldest in a strip, and the one after
	// the middle in a fan (pcipoke, rage128_3d_tri.py r128_tri_prim).
	switch (prim)
	{
	case 1:     // points
		for (size_t i = 0; i < n; i++)
			draw(PRIM_POINT, verts[i], verts[i], verts[i]);
		break;
	case 2:     // lines
		for (size_t i = 0; i + 1 < n; i += 2)
			draw(PRIM_LINE, verts[i], verts[i + 1], verts[i + 1]);
		break;
	case 3:     // line strip
		for (size_t i = 0; i + 1 < n; i++)
			draw(PRIM_LINE, verts[i], verts[i + 1], verts[i + 1]);
		break;
	case 4:     // triangle list
	case 7:     // "type 2" triangles behave like a list here
		for (size_t i = 0; i + 2 < n; i += 3)
			draw(PRIM_TRIANGLE, verts[i], verts[i + 1], verts[i + 2]);
		break;
	case 5:     // fan: a new vertex takes the place of the older of the last two (pcipoke, rage128_scenes.py)
		for (size_t i = 1; i + 1 < n; i++)
			draw(PRIM_TRIANGLE, verts[0], verts[i], verts[i + 1], !(i & 1), 1);
		break;
	case 6:     // strip
		for (size_t i = 0; i + 2 < n; i++)
		{
			if (i & 1)
				draw(PRIM_TRIANGLE, verts[i + 1], verts[i], verts[i + 2], false, 1);
			else
				draw(PRIM_TRIANGLE, verts[i], verts[i + 1], verts[i + 2]);
		}
		break;
	default:
		break;
	}

	// keep the render threads busy while the CPU builds the next batch
	m_renderer->kick_full_batch();
}

#ifdef RAGE128_CAPTURE

/***************************************************************************
    3D capture, see rage128_capture.h
***************************************************************************/

void ati_rage128_device::capture_vblank()
{
	const bool wanted = m_capture_switch.found() && BIT(m_capture_switch->read(), 0);
	if (m_capture)
	{
		m_capture->frame(++m_capture_frame, u32((machine().time() - m_capture_start).as_double() * 1'000'000));
		if (!wanted)
			capture_end("switched off", false);
		else if (m_capture->full())
			capture_end("size limit", false);
	}
	else if (!wanted)
	{
		m_capture_wanted = false;
	}
	else if (!m_capture_wanted && !m_host.active)       // not halfway through a host data transfer
	{
		m_capture_wanted = true;
		m_capture = std::make_unique<capture>();
		capture_begin(false);
		machine().popmessage("3D capture: waiting for a whole picture");
	}
}

void ati_rage128_device::capture_begin(bool shown)
{
	m_renderer->wait_for_render();
	const std::vector<u32> last = m_capture->restart(shown);
	m_capture_frame = 0;
	m_capture_start = machine().time();
	capture_state(0);
	m_capture->again(last);
}

// The program is about to show what 3D has drawn: a picture ends here, and the next one starts with the copy
void ati_rage128_device::capture_shown()
{
	if (!m_capture)
		return;
	if (m_capture->complete())
	{
		m_capture->drop_last();         // the copy itself
		capture_end("a whole picture", true);
	}
	else
		capture_begin(true);
}

void ati_rage128_device::capture_state(u32 offset)
{
	m_renderer->wait_for_render();

	// the register file, with what the 2D engine keeps elsewhere
	static constexpr u32 ENGINE[] = {
			DST_OFFSET, DST_PITCH, SRC_OFFSET, SRC_PITCH, DST_X, DST_Y, SRC_X, SRC_Y, DST_WIDTH, DST_HEIGHT,
			SC_LEFT, SC_RIGHT, SC_TOP, SC_BOTTOM, SRC_SC_RIGHT, SRC_SC_BOTTOM,
			DP_GUI_MASTER_CNTL, DP_CNTL, DP_DATATYPE, DP_MIX, TEX_PALETTE_WR_INDEX };
	std::vector<u32> regs(std::begin(m_regs), std::end(m_regs));
	for (u32 const reg : ENGINE)
		regs[reg / 4] = reg_r(reg, ~0U);
	const u32 misc[4] = { m_dst_tile ? 1U : 0U, m_src_tile ? 1U : 0U, m_cce_24bpp ? 1U : 0U, m_crtc_offset_latched };

	m_capture->block(offset + capture::REGS, regs.data(), u32(regs.size()));
	m_capture->block(offset + capture::TEX_PALETTE, m_tex_palette, std::size(m_tex_palette));
	m_capture->block(offset + capture::MISC, misc, std::size(misc));
	m_capture->image(offset + capture::IMAGE, m_vram, m_vram_size);
}

void ati_rage128_device::capture_end(const char *reason, bool whole)
{
	capture_state(capture::AT_END);
	const u32 draws = m_capture->draws(), size = m_capture->megabytes();
	const std::string path = m_capture->write(machine(), main_id, m_vram_size, whole);
	m_capture.reset();
	if (path.empty())
	{
		machine().popmessage("3D capture: can't write the file");
		return;
	}
	osd_printf_info("3D capture: %s, %u draws, %u MB: %s\n", reason, draws, size, path);
	machine().popmessage("3D capture: %s, %u draws", reason, draws);
}

// A register write from the host, but for packets, which are recorded once they're complete, and VRAM
// through MM_DATA, which aperture_w() records
void ati_rage128_device::capture_host_write(u32 reg, u32 data, u32 mem_mask)
{
	if (m_capture && !pm4_fifo_window(reg) && (reg != MM_DATA) && (reg != MM_INDEX))
		m_capture->reg(reg, mem_mask, data);
}

// A draw with its vertices fetched, after any textures it takes from system memory
void ati_rage128_device::capture_draw(u32 vc_format, u32 vc_cntl, const u32 *inline_data, u32 inline_count, u32 vb_addr, const u32 *indices, u32 index_count)
{
	for (const texunit &unit : m_renderer->state().tex)
	{
		if (!unit.enabled)
			continue;
		const bool mipmapped = !unit.mip_disable && (unit.min_filter >= 2);
		for (int slot = mipmapped ? 0 : unit.top; slot <= unit.top; slot++)
		{
			const u32 base = unit.offset[slot] & TEX_OFFSET_MASK;
			if (base < AGP_WINDOW_BASE)
				continue;
			const int shift = unit.top - slot;
			const u32 texels = (1U << std::max(unit.width_l2 - shift, 0)) << std::max(unit.height_l2 - shift, 0);
			std::vector<u32> data((texels * TEXEL_BITS[unit.fmt] + 31) / 32);
			for (size_t i = 0; i < data.size(); i++)
				data[i] = card_read32(base + u32(i) * 4);
			m_capture->texture(base, std::move(data));
		}
	}

	const int walk = BIT(vc_cntl, 4, 2);
	const u32 size = vertex_dwords(vc_format);
	std::vector<u32> payload{ vc_format, 0 };
	u32 count = 0;
	for ( ; count < (vc_cntl >> 16); count++)
	{
		if (walk == 3)
		{
			if ((count + 1) * size > inline_count)
				break;
			payload.insert(payload.end(), inline_data + count * size, inline_data + (count + 1) * size);
			continue;
		}
		u32 index = count;
		if (walk == 1)
		{
			if (!indices || (count >= index_count))
				break;
			index = (indices[count >> 1] >> ((count & 1) * 16)) & 0xffff;
		}
		for (u32 i = 0; i < size; i++)
			payload.push_back(card_read32(vb_addr + (index * size + i) * 4));
	}
	payload[1] = (count << 16) | (3 << 4) | (vc_cntl & 0xf);
	m_capture->draw(walk != 3, payload);
}

#endif // RAGE128_CAPTURE
