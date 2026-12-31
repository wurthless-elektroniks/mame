// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128: registers, their fields, and pixel and surface formats

***************************************************************************/

#ifndef MAME_VIDEO_RAGE128_REGS_H
#define MAME_VIDEO_RAGE128_REGS_H

#pragma once


namespace rage128 {

// register byte offsets
enum : u32
{
	MM_INDEX                = 0x0000,
	MM_DATA                 = 0x0004,
	CLOCK_CNTL_INDEX        = 0x0008,
	CLOCK_CNTL_DATA         = 0x000c,
	BIOS_0_SCRATCH          = 0x0010,
	BIOS_7_SCRATCH          = 0x002c,
	BUS_CNTL                = 0x0030,
	BUS_CNTL1               = 0x0034,
	MEM_VGA_WP_SEL          = 0x0038,
	MEM_VGA_RP_SEL          = 0x003c,
	GEN_INT_CNTL            = 0x0040,
	GEN_INT_STATUS          = 0x0044,
	CRTC_GEN_CNTL           = 0x0050,
	CRTC_EXT_CNTL           = 0x0054,
	DAC_CNTL                = 0x0058,
	CRTC_STATUS             = 0x005c,
	GPIO_MONID              = 0x0068,
	GPIO_MONIDB             = 0x006c,
	I2C_CNTL_0              = 0x0090,
	I2C_CNTL_1              = 0x0094,
	I2C_DATA                = 0x0098,
	PALETTE_INDEX           = 0x00b0,
	PALETTE_DATA            = 0x00b4,
	CONFIG_CNTL             = 0x00e0,
	CONFIG_XSTRAP           = 0x00e4,
	CONFIG_BONDS            = 0x00e8,
	GEN_RESET_CNTL          = 0x00f0,
	CONFIG_MEMSIZE          = 0x00f8,
	CONFIG_APER_0_BASE      = 0x0100,
	CONFIG_APER_1_BASE      = 0x0104,
	CONFIG_APER_SIZE        = 0x0108,
	CONFIG_REG_1_BASE       = 0x010c,
	CONFIG_REG_APER_SIZE    = 0x0110,
	CONFIG_MEMSIZE_EMBEDDED = 0x0114,
	MEM_CNTL                = 0x0140,
	MEM_SDRAM_MODE_REG      = 0x0158,
	AGP_BASE                = 0x0170,
	AGP_CNTL                = 0x0174,
	AGP_APER_OFFSET         = 0x0178,
	PCI_GART_PAGE           = 0x017c,
	PC_NGUI_CTLSTAT         = 0x0184,
	CRTC_H_TOTAL_DISP       = 0x0200,
	CRTC_H_SYNC_STRT_WID    = 0x0204,
	CRTC_V_TOTAL_DISP       = 0x0208,
	CRTC_V_SYNC_STRT_WID    = 0x020c,
	CRTC_VLINE_CRNT_VLINE   = 0x0210,
	CRTC_CRNT_FRAME         = 0x0214,
	CRTC_GUI_TRIG_VLINE     = 0x0218,
	CRTC_OFFSET             = 0x0224,
	CRTC_OFFSET_CNTL        = 0x0228,
	CRTC_PITCH              = 0x022c,
	SNAPSHOT_VH_COUNTS      = 0x0240,
	SNAPSHOT_F_COUNT        = 0x0244,
	CUR_OFFSET              = 0x0260,
	CUR_HORZ_VERT_POSN      = 0x0264,
	CUR_HORZ_VERT_OFF       = 0x0268,
	CUR_CLR0                = 0x026c,
	CUR_CLR1                = 0x0270,
	OV0_Y_X_START           = 0x0400,
	OV0_Y_X_END             = 0x0404,
	OV0_REG_LOAD_CNTL       = 0x0410,
	OV0_SCALE_CNTL          = 0x0420,
	OV0_V_INC               = 0x0424,
	OV0_P1_V_ACCUM_INIT     = 0x0428,
	OV0_VID_BUF0_BASE_ADRS  = 0x0440,
	OV0_VID_BUF1_BASE_ADRS  = 0x0444,
	OV0_VID_BUF2_BASE_ADRS  = 0x0448,
	OV0_VID_BUF_PITCH0_VALUE = 0x0460,
	OV0_VID_BUF_PITCH1_VALUE = 0x0464,
	OV0_H_INC               = 0x0480,
	OV0_STEP_BY             = 0x0484,
	OV0_P1_H_ACCUM_INIT     = 0x0488,
	OV0_P1_X_START_END      = 0x0494,
	OV0_VIDEO_KEY_CLR       = 0x04e4,
	OV0_VIDEO_KEY_MSK       = 0x04e8,
	OV0_GRAPHICS_KEY_CLR    = 0x04ec,
	OV0_GRAPHICS_KEY_MSK    = 0x04f0,
	OV0_KEY_CNTL            = 0x04f4,

	PM4_BUFFER_OFFSET       = 0x0700,
	PM4_BUFFER_CNTL         = 0x0704,
	PM4_BUFFER_WM_CNTL      = 0x0708,
	PM4_BUFFER_DL_RPTR_ADDR = 0x070c,
	PM4_BUFFER_DL_RPTR      = 0x0710,
	PM4_BUFFER_DL_WPTR      = 0x0714,
	PM4_IW_INDOFF           = 0x0738,
	PM4_IW_INDSIZE          = 0x073c,
	PM4_FIFO_FREE           = 0x0740,       // name unknown; see reg_r
	PM4_STAT                = 0x07b8,
	PM4_MICROCODE_ADDR      = 0x07d4,
	PM4_MICROCODE_RADDR     = 0x07d8,
	PM4_MICROCODE_DATAH     = 0x07dc,
	PM4_MICROCODE_DATAL     = 0x07e0,
	PM4_BUFFER_ADDR         = 0x07f0,
	PM4_MICRO_CNTL          = 0x07fc,

	// Bus master unit; names after r128_reg.h, except that 0xa50 takes the table for GUI DMA and
	// WAIT_UNTIL's bit for VIP channel 3 waits for it, so that's probably the channel it is
	BM_QUEUE_STATUS         = 0x0a10,
	BM_QUEUE_FREE_STATUS    = 0x0a14,
	BM_CHUNK_0_VAL          = 0x0a18,
	BM_GUI_TABLE            = 0x0a50,

	// named in ATI's register table; Mac OS 9 programs them, nothing else does
	SURFACE_DELAY           = 0x0b00,
	SURFACE0_LOWER_BOUND    = 0x0b04,
	SURFACE0_UPPER_BOUND    = 0x0b08,
	SURFACE0_INFO           = 0x0b0c,

	PCI_MIRROR              = 0x0f00,

	PM4_FIFO_DATA_EVEN      = 0x1000,       // start of the PIO FIFO window, see reg_w
	PM4_FIFO_DATA_ODD       = 0x1004,
	PM4_FIFO_WINDOW_END     = 0x1300,

	DST_OFFSET              = 0x1404,
	DST_PITCH               = 0x1408,
	DST_WIDTH               = 0x140c,
	DST_HEIGHT              = 0x1410,
	SRC_X                   = 0x1414,
	SRC_Y                   = 0x1418,
	DST_X                   = 0x141c,
	DST_Y                   = 0x1420,
	SRC_PITCH_OFFSET        = 0x1428,
	DST_PITCH_OFFSET        = 0x142c,
	SRC_Y_X                 = 0x1434,
	DST_Y_X                 = 0x1438,
	DST_HEIGHT_WIDTH        = 0x143c,
	DP_GUI_MASTER_CNTL      = 0x146c,
	BRUSH_SCALE             = 0x1470,
	BRUSH_Y_X               = 0x1474,
	DP_BRUSH_BKGD_CLR       = 0x1478,
	DP_BRUSH_FRGD_CLR       = 0x147c,
	BRUSH_DATA0             = 0x1480,
	BRUSH_DATA63            = 0x157c,
	DST_WIDTH_X             = 0x1588,
	DST_HEIGHT_WIDTH_8      = 0x158c,
	SRC_X_Y                 = 0x1590,
	DST_X_Y                 = 0x1594,
	DST_WIDTH_HEIGHT        = 0x1598,
	DST_WIDTH_X_INCY        = 0x159c,
	DST_HEIGHT_Y            = 0x15a0,
	DST_X_SUB               = 0x15a4,
	DST_Y_SUB               = 0x15a8,
	SRC_OFFSET              = 0x15ac,
	SRC_PITCH               = 0x15b0,
	DST_HEIGHT_WIDTH_BW     = 0x15b4,
	CLR_CMP_CNTL            = 0x15c0,
	CLR_CMP_CLR_SRC         = 0x15c4,
	CLR_CMP_CLR_DST         = 0x15c8,
	CLR_CMP_MASK            = 0x15cc,
	DP_SRC_FRGD_CLR         = 0x15d8,
	DP_SRC_BKGD_CLR         = 0x15dc,
	GUI_SCRATCH_REG0        = 0x15e0,       // Mac OS X writes a fence stamp here after each buffer
	GUI_SCRATCH_REG5        = 0x15f4,
	DST_BRES_ERR            = 0x1628,
	DST_BRES_INC            = 0x162c,
	DST_BRES_DEC            = 0x1630,
	DST_BRES_LNTH           = 0x1634,
	DST_BRES_LNTH_SUB       = 0x1638,
	SC_LEFT                 = 0x1640,
	SC_RIGHT                = 0x1644,
	SC_TOP                  = 0x1648,
	SC_BOTTOM               = 0x164c,
	SRC_SC_RIGHT            = 0x1654,
	SRC_SC_BOTTOM           = 0x165c,
	AUX_SC_CNTL             = 0x1660,
	AUX1_SC_LEFT            = 0x1664,
	DP_CNTL                 = 0x16c0,
	DP_DATATYPE             = 0x16c4,
	DP_MIX                  = 0x16c8,
	DP_WRITE_MASK           = 0x16cc,
	DP_CNTL_XDIR_YDIR_YMAJOR = 0x16d0,
	DEFAULT_OFFSET          = 0x16e0,
	DEFAULT_PITCH           = 0x16e4,
	DEFAULT_SC_BOTTOM_RIGHT = 0x16e8,
	SC_TOP_LEFT             = 0x16ec,
	SC_BOTTOM_RIGHT         = 0x16f0,
	SRC_SC_BOTTOM_RIGHT     = 0x16f4,
	// FLUSH_1-FLUSH_7: the drivers write them as pipeline delays (35 writes of
	// FLUSH_1 before each primitive on the first Rage 128, FLUSH_7 = 0 after
	// every PC_GUI_CTLSTAT flush); nothing visible is known to happen
	FLUSH_1                 = 0x1704,
	FLUSH_7                 = 0x171c,
	WAIT_UNTIL              = 0x1720,
	CACHE_CNTL              = 0x1724,
	GUI_STAT                = 0x1740,
	PC_GUI_MODE             = 0x1744,       // name unconfirmed; Mac OS X writes 0x122
	PC_GUI_CTLSTAT          = 0x1748,
	HOST_DATA0              = 0x17c0,
	HOST_DATA7              = 0x17dc,
	HOST_DATA_LAST          = 0x17e0,

	TEX_CNTL                = 0x1800,
	TRI_LIN_CNTL            = 0x1804,
	TEX_PALETTE_WR_INDEX    = 0x1968,
	TEX_PALETTE_WR          = 0x196c,
	SCALE_SRC_HEIGHT_WIDTH  = 0x1994,
	SCALE_OFFSET_0          = 0x1998,
	SCALE_PITCH             = 0x199c,
	SCALE_X_INC             = 0x19a0,
	SCALE_Y_INC             = 0x19a4,
	SCALE_HACC              = 0x19a8,
	SCALE_VACC              = 0x19ac,
	SCALE_DST_X_Y           = 0x19b0,
	SCALE_DST_HEIGHT_WIDTH  = 0x19b4,
	SCALE_START             = 0x19d8,       // no known name; a start in half texels, which goes to SCALE_HACC and SCALE_VACC
	SCALE_3D_CNTL           = 0x1a00,
	SCALE_COMBINE_CNTL      = 0x1a08,       // no known name; PRIM_TEXTURE_COMBINE_CNTL_C
	FOG_TABLE_INDEX         = 0x1a14,
	FOG_TABLE_DATA          = 0x1a18,
	SCALE_3D_DATATYPE       = 0x1a20,       // name from X.Org's driver; texture datatypes, see reg_w()
	CLR_CMP_CLR_3D          = 0x1a24,
	CLR_CMP_MSK_3D          = 0x1a28,
	RED_X_INC               = 0x1a40,       // first of eight triples, X_INC, Y_INC and START: red, green, blue, specular red, green and blue, alpha, fog
	GRADIENT_LAST           = 0x1a9c,
	SETUP_CNTL              = 0x1bc4,
	SOLID_COLOR             = 0x1bc8,
	WINDOW_XY_OFFSET        = 0x1bcc,
	SETUP_CNTL_PM4          = 0x1bd4,
	DST_PITCH_OFFSET_C      = 0x1c80,
	DP_GUI_MASTER_CNTL_C    = 0x1c84,
	SC_TOP_LEFT_C           = 0x1c88,
	SC_BOTTOM_RIGHT_C       = 0x1c8c,
	Z_OFFSET_C              = 0x1c90,
	Z_PITCH_C               = 0x1c94,
	Z_STEN_CNTL_C           = 0x1c98,
	TEX_CNTL_C              = 0x1c9c,
	MISC_3D_STATE_CNTL_REG  = 0x1ca0,
	TEXTURE_CLR_CMP_CLR_C   = 0x1ca4,
	TEXTURE_CLR_CMP_MSK_C   = 0x1ca8,
	FOG_COLOR_C             = 0x1cac,
	PRIM_TEX_CNTL_C         = 0x1cb0,
	PRIM_TEXTURE_COMBINE_CNTL_C = 0x1cb4,
	TEX_SIZE_PITCH_C        = 0x1cb8,
	PRIM_TEX_0_OFFSET_C     = 0x1cbc,
	SEC_TEX_CNTL_C          = 0x1d00,
	SEC_TEX_COMBINE_CNTL_C  = 0x1d04,
	SEC_TEX_0_OFFSET_C      = 0x1d08,
	CONSTANT_COLOR_C        = 0x1d34,
	PRIM_TEXTURE_BORDER_COLOR_C = 0x1d38,
	SEC_TEXTURE_BORDER_COLOR_C = 0x1d3c,
	STEN_REF_MASK_C         = 0x1d40,
	PLANE_3D_MASK_C         = 0x1d44,
	PM4_VC_FPU_SETUP        = 0x071c
};

// PLL register indices
enum : int
{
	PLL_CLK_PIN_CNTL        = 0x01,
	PLL_PPLL_CNTL           = 0x02,
	PLL_PPLL_REF_DIV        = 0x03,
	PLL_PPLL_DIV_0          = 0x04,
	PLL_PPLL_DIV_3          = 0x07,
	PLL_VCLK_ECP_CNTL       = 0x08,
	PLL_HTOTAL_CNTL         = 0x09,
	PLL_X_MPLL_REF_FB_DIV   = 0x0a,
	PLL_XPLL_CNTL           = 0x0b,
	PLL_XDLL_CNTL           = 0x0c,
	PLL_XCLK_CNTL           = 0x0d,
	PLL_MPLL_CNTL           = 0x0e,
	PLL_MCLK_CNTL           = 0x0f,
	PLL_AGP_PLL_CNTL        = 0x10,
	PLL_FCP_CNTL            = 0x12,
	PLL_PLL_TEST_CNTL       = 0x13
};

// GEN_INT_CNTL / GEN_INT_STATUS
inline constexpr u32 INT_CRTC_VBLANK = 1U << 0;
inline constexpr u32 INT_CRTC_VLINE  = 1U << 1;
inline constexpr u32 INT_CRTC_VSYNC  = 1U << 2;
inline constexpr u32 INT_BM_EOL      = 1U << 16;
inline constexpr u32 INT_GUI_IDLE    = 1U << 19;
inline constexpr u32 INT_CNTL_MASK   = 0x010f'000f;     // the bits GEN_INT_CNTL keeps

// CRTC_OFFSET
inline constexpr u32 CRTC_OFFSET_PENDING = 1U << 30;     // reads set until the flip is done
inline constexpr u32 CRTC_OFFSET_LOCK    = 1U << 31;

// WAIT_UNTIL
inline constexpr u32 WAIT_CRTC_OFFSET   = 1U << 0;
inline constexpr u32 WAIT_RE_CRTC_VLINE = 1U << 1;
inline constexpr u32 WAIT_FE_CRTC_VLINE = 1U << 2;
inline constexpr u32 WAIT_CRTC_VLINE    = 1U << 3;
inline constexpr u32 WAIT_BM_VIP3       = 1U << 7;
inline constexpr u32 WAIT_CMDFIFO       = 1U << 10;

// DP_GUI_MASTER_CNTL
inline constexpr u32 GMC_SRC_PITCH_OFFSET_CNTL = 1U << 0;
inline constexpr u32 GMC_DST_PITCH_OFFSET_CNTL = 1U << 1;
inline constexpr u32 GMC_SRC_CLIPPING          = 1U << 2;
inline constexpr u32 GMC_DST_CLIPPING          = 1U << 3;
inline constexpr u32 GMC_3D_FCN_EN             = 1U << 27;
inline constexpr u32 GMC_CLR_CMP_CNTL_DIS      = 1U << 28;
inline constexpr u32 GMC_AUX_CLIP_DIS          = 1U << 29;
inline constexpr u32 GMC_WR_MSK_DIS            = 1U << 30;
inline constexpr u32 GMC_LD_BRUSH_Y_X          = 1U << 31;

// DP_DATATYPE
inline constexpr u32 DP_HOST_BIG_ENDIAN_EN = 1U << 29;

// DP_CNTL
inline constexpr u32 DP_DST_LAST_PEL = 1U << 5;
inline constexpr u32 DP_BRES_SIGN    = 1U << 8;
inline constexpr u32 DP_POLY_LINE    = 1U << 15;

// DP_SRC_SOURCE
enum : u32
{
	SRC_SOURCE_MEMORY       = 2,
	SRC_SOURCE_HOST_DATA    = 3,
	SRC_SOURCE_HOST_DATA_BYTE_ALIGNED = 4
};

// brush types; WxH is width x height: 1X8 is a column, one pixel per row, and
// 8X1 a row (a real card, pcipoke rage128_2d_brush.py; the manual lists neither
// 2, 3 nor 11)
enum : u32
{
	BRUSH_8X8_MONO_FG_BG    = 0,
	BRUSH_8X8_MONO_FG_LA    = 1,
	BRUSH_8X1_MONO_FG_BG    = 2,
	BRUSH_8X1_MONO_FG_LA    = 3,
	BRUSH_1X8_MONO_FG_BG    = 4,
	BRUSH_1X8_MONO_FG_LA    = 5,
	BRUSH_32X1_MONO_FG_BG   = 6,
	BRUSH_32X1_MONO_FG_LA   = 7,
	BRUSH_32X32_MONO_FG_BG  = 8,
	BRUSH_32X32_MONO_FG_LA  = 9,
	BRUSH_8X8_COLOR         = 10,
	BRUSH_8X1_COLOR         = 11,
	BRUSH_1X8_COLOR         = 12,
	BRUSH_SOLID_COLOR       = 13,
	BRUSH_NONE              = 15
};

// PM4_BUFFER_CNTL modes
inline constexpr u32 PM4_BUFFER_CNTL_NOUPDATE = 1U << 27;
inline constexpr u32 PM4_MICRO_FREERUN = 1U << 30;

inline constexpr u32 PCI_GART_PAGE_SIZE = 0x1000;

// BM_CHUNK_0_VAL: route bus master traffic through the PCI GART rather than AGP.
// Mac OS X sets PM4_RD for PCI cards; GUI DMA sets PM4_RD and GLOBAL.
inline constexpr u32 BM_PTR_FORCE_TO_PCI    = 1U << 21;
inline constexpr u32 BM_PM4_RD_FORCE_TO_PCI = 1U << 22;
inline constexpr u32 BM_GLOBAL_FORCE_TO_PCI = 1U << 23;

// GUI DMA descriptor command word
inline constexpr u32 BM_CMD_EOL = 1U << 31;
inline constexpr u32 BM_CMD_HOLD = 1U << 30;        // the frame buffer offset stays within 16 bytes

// BM_QUEUE_STATUS: what a real card reads when idle, and what changes while GUI DMA goes on
inline constexpr u32 BM_QUEUE_IDLE = 0x0080'2222;
inline constexpr u32 BM_QUEUE_BUSY = 0x0880'1222;

// bytes a second, with a real card in an Intel 810 PC
inline constexpr double GUI_DMA_DOWN = 60e6, GUI_DMA_UP = 76e6;

// PLL reference crystal: 29.498 MHz on the Apple OEM Rage 128 GL (FEI CXO-52B oscillator).
// Drivers round it to the 29.50 MHz they assume when no BIOS PLL block is found;
// ATI's NT miniport falls back to reference divider 64 and a 118-236 MHz VCO for it.
inline constexpr u32 REF_CLOCK = 29'498'000;
inline constexpr u32 REF_DIV_DEFAULT = 0x40;
inline constexpr u32 PCI_CLOCK = 33'333'333;
inline constexpr double VCO_MIN = 118'000'000.0, VCO_MAX = 236'000'000.0;

// CONFIG_CNTL bits 20:16 on the Apple Rage 128 GL, whose PCI revision is 0
inline constexpr u32 CHIP_REVISION = 2;

// Card address of the AGP/GART window.  Linux (R128_AGP_OFFSET) and Mac OS X both
// put GART memory at 32 MiB in the card's address space.
inline constexpr u32 AGP_WINDOW_BASE = 0x0200'0000;

// PPLL_CNTL, XPLL_CNTL and MPLL_CNTL low byte: reset and sleep are set at power-on.
// Bits 5:3 read back as zero on a real card whatever is written.
inline constexpr u32 PLL_CNTL_RESET = 1U << 0;
inline constexpr u32 PLL_CNTL_SLEEP = 1U << 1;
inline constexpr u32 PLL_CNTL_NOREAD = 0x38;

// PPLL post divider encoding.  5 is reserved and gives the PCI clock on a real card.
inline constexpr int PLL_POST_DIV[8] = { 1, 2, 4, 8, 3, 0, 6, 12 };

// bytes per pixel for each engine datatype (0 means unsupported)
inline constexpr int DTYPE_BYTES[16] = { 0, 0, 1, 2, 2, 3, 4, 1, 1, 1, 0, 2, 2, 0, 4, 2 };

// Bits per texel for each texture datatype, as measured (pcipoke, rage128_3d_tex.py).
// CI4 (1) takes a byte a texel, with the index in its low nibble; 10 is 8-bit alpha over an
// 8-bit index, 13 alpha over intensity (86Box found it in Serious Sam).  0 is VQ and isn't
// supported.  RGB888 (5) isn't either: a card reads it a byte a texel.
inline constexpr int TEXEL_BITS[16] = { 0, 8, 8, 16, 16, 8, 32, 8, 8, 8, 16, 16, 16, 16, 32, 16 };

// 4:2:2 datatypes, whose chroma is in the other half of an aligned dword
inline bool texel_paired(int fmt) { return (fmt == 11) || (fmt == 12); }

// datatypes that the filter blends as Y, U and V, before they're converted: Y8, 4:2:2 and AYUV
// (pcipoke, rage128_3d_tex.py r128_tex_border)
inline bool texel_yuv(int fmt) { return (fmt == 8) || (fmt == 14) || texel_paired(fmt); }

// texture offsets: bits 25:0 address the card (bit 25 selects the AGP/GART half),
// bits 31:30 select a tiled layout
inline constexpr u32 TEX_OFFSET_MASK = 0x03ff'ffff;

// signed fields packed as 16:16 in coordinate registers
inline s32 lo16s(u32 v) { return s16(v & 0xffff); }
inline s32 hi16s(u32 v) { return s16(v >> 16); }

// Scissor edges (main, source, default and aux) are 14-bit signed on a real
// card: 0x3fff is -1, so a scissor right edge of 0x3fff clips everything
// (pcipoke, rage128_2d_line.py and rage128_2d_gmc.py).
inline s32 sc14(u32 v) { return util::sext(v, 14); }

// byte swap for the big-endian apertures
inline u32 aperture_swap(u32 data, int mode)
{
	switch (mode)
	{
	case 1: return ((data & 0x00ff'00ff) << 8) | ((data >> 8) & 0x00ff'00ff);
	case 2: return swapendian_int32(data);
	// both swappers at once, outputs ORed: lane n gets bytes n ^ 1 and 3 - n
	case 3: return ((data & 0x00ff'00ff) << 8) | ((data >> 8) & 0x00ff'00ff) | swapendian_int32(data);
	default: return data;
	}
}

// Tiled surfaces: 64-byte x 16-line tiles of 1 KiB, stored row by row, so byte xb of
// line y lands at 16 * pitch * (y / 16) + 1024 * (xb / 64) + 64 * (y % 16) + xb % 64
// from the surface base (the programming guide misprints the third term).  But in every
// other row of tiles, that address is XORed with tile_swap().  The 2D engine, SURFACE
// windows, textures and Z buffers of a real card all do it (pcipoke, rage128_2d_tile.py,
// rage128_3d_tex.py and rage128_scenes.py).  Only for a pitch that is a nonzero multiple of
// 64 bytes; anything else is linear here, though a card tiles it in a way nobody can use.
inline bool tile_pitch_ok(u32 pitch)
{
	return pitch && !(pitch & 63);
}

// by how many tiles the pitch and how many KiB the base are a multiple of: 2 or 4 swap
// neighbours, 8 also the halves of each group of eight
inline u32 tile_swap(u32 base, u32 pitch)
{
	const u32 k = (base >> 10) | (pitch >> 6);
	return ((base & 0x3ff) || (k & 1)) ? 0 : (k & 7) ? 0x0400 : 0x1400;
}

inline u32 tile_offset(u32 xb, u32 y, u32 pitch, u32 swap)
{
	// (the base is aligned to twice the swap's top bit, so this is as good as the address)
	return (16 * pitch * (y / 16) + 1024 * (xb / 64) + 64 * (y % 16) + (xb % 64)) ^ (BIT(y, 4) ? swap : 0);
}

// byte offset from the base of byte xb of line y in a surface, tiled or linear
inline u32 surface_offset(u32 base, u32 xb, u32 y, u32 pitch, bool tiled)
{
	return (tiled && tile_pitch_ok(pitch)) ? tile_offset(xb, y, pitch, tile_swap(base, pitch)) : (y * pitch + xb);
}

// SURFACEn_INFO PITCHSEL (bits 4:0): bytes per line; 0 turns the window off
inline constexpr u32 SURFACE_PITCH[32] = {
	0, 64, 128, 256, 512, 1024, 2048, 4096, 640, 1280, 2560, 5120, 1600, 3200, 6400, 832,
	1664, 3328, 1920, 3840, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

// TEX_CNTL_C bits
inline constexpr u32 TEX_Z_ENABLE          = 1U << 0;
inline constexpr u32 TEX_Z_WRITE_ENABLE    = 1U << 1;
inline constexpr u32 TEX_STENCIL_ENABLE    = 1U << 3;
inline constexpr u32 TEX_TEXMAP_ENABLE     = 1U << 4;
inline constexpr u32 TEX_SEC_TEXMAP_ENABLE = 1U << 5;
inline constexpr u32 TEX_FOG_ENABLE        = 1U << 7;
inline constexpr u32 TEX_DITHER_ENABLE     = 1U << 8;
inline constexpr u32 TEX_ALPHA_ENABLE      = 1U << 9;
inline constexpr u32 TEX_ALPHA_TEST_ENABLE = 1U << 10;
inline constexpr u32 TEX_SPEC_LIGHT_ENABLE = 1U << 11;
inline constexpr u32 TEX_CHROMA_KEY_ENABLE = 1U << 12;
inline constexpr u32 TEX_AMASK_ENABLE      = 1U << 13;     // name assumed, after the Rage Pro's TEX_AMASK_AEN; effect checked on hardware

// SCALE_3D_CNTL
inline constexpr u32 SCALE_DITHER_TABLE    = 1U << 1;       // rather than error diffusion
inline constexpr u32 SCALE_DITHER_RESET    = 1U << 3;       // DITHER_INIT: diffusion starts each row afresh; no table while blending
inline constexpr u32 SCALE_ROUND_EN        = 1U << 4;
inline constexpr u32 SCALE_TEX_MAP_ALPHA_IN_TEXTURE = 1U << 30;

// SETUP_CNTL
inline constexpr u32 SETUP_SUBPIX_4BIT     = 1U << 19;     // 4 sub-pixel bits rather than 2
inline constexpr u32 SETUP_PM4_MASK        = 0x003f'c1b8;  // the bits SETUP_CNTL_PM4 writes

// Fields that SCALE_3D_CNTL and MISC_3D_STATE_CNTL_REG share.  SCALE_3D_FN and
// SCALE_PIX_REP are two bits further up in the second, the others (combining alpha,
// table fog, the blend factors and the alpha test's function) in the same place.
inline constexpr u32 SCALE_MISC_SAME       = 0x07ff'7000;
inline constexpr u32 SCALE_MISC_SHIFTED    = 0x0000'01c0;  // in SCALE_3D_CNTL

// Texture wrap modes (PRIM_TEX_CNTL_C bits 9:8 and 12:11).  TEX_BORDER is OpenGL's old
// CLAMP: S or T is held to 0 to 1, so the filter blends in up to half of the border colour
// and point sampling none of it.
enum : int
{
	TEX_WRAP = 0,
	TEX_MIRROR,
	TEX_CLAMP,
	TEX_BORDER
};

} // namespace rage128

#endif // MAME_VIDEO_RAGE128_REGS_H
