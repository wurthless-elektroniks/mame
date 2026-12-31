// license:BSD-3-Clause
// copyright-holders:<author>
#ifndef MAME_VIDEO_RAGE128_H
#define MAME_VIDEO_RAGE128_H

#pragma once

#include "machine/pci.h"
#include "video/pc_vga.h"

#include "screen.h"

#include <memory>
#include <vector>

// uncomment for the "3D capture" configuration switch, see rage128_capture.h
//#define RAGE128_CAPTURE

namespace rage128 {

#ifdef RAGE128_CAPTURE
class capture;
#endif
class renderer;
struct copy_job;
struct fill_job;
struct scale_job;
struct vertex3d;

// what the renderer needs from the chip, besides VRAM and the registers.  The last three
// are never called while emulation carries on.
class render_client
{
public:
	virtual u32 render_read32(u32 addr) = 0;                        // system memory, on the emulation thread only
	virtual void render_plot(int x, int y, u32 color) = 0;          // one pixel through the 2D engine
	virtual bool render_clip_test(int x, int y) const = 0;          // the 2D scissors
	virtual bool render_pattern(int x, int y, int step, u32 &color) const = 0;  // the brush, for a line's pixel number step if not negative; false leaves the pixel alone
	virtual u32 render_compare(u32 src, u32 dst) const = 0;         // the 2D colour compare: bits that may change

protected:
	~render_client() = default;
};

} // namespace rage128


// VGA core of the Rage 128.  The palette, DAC mask and VGA aperture banking are shared
// with the native display controller, so this subclass exposes them to the card.
class ati_rage128_vga_device : public svga_device
{
public:
	ati_rage128_vga_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);

	virtual uint8_t mem_r(offs_t offset) override;
	virtual void mem_w(offs_t offset, uint8_t data) override;

	u8 *vram() { return vga.memory.get(); }
	u32 vram_size() const { return u32(vga.svga_intf.vram_size); }

	// shared DAC: two 256-entry palettes, the second is for CRTC2
	u32 palette_entry(int pal, int index) const { return m_palette[pal & 1][index & 0xff]; }
	void palette_write_index(u8 data);
	void palette_read_index(u8 data);
	u8 palette_write_index_r() const { return m_dac_windex; }
	u8 palette_read_index_r() const { return m_dac_rindex; }
	void palette_data_w(u32 data);
	u32 palette_data_r();
	void set_dac_cntl(u32 data);
	u8 dac_mask() const { return m_dac_mask; }

	void set_banks(u32 wp_sel, u32 rp_sel) { m_wp_sel = wp_sel; m_rp_sel = rp_sel; }
	void set_native(bool native);
	u8 vga_mode_vblank() { return vga_vblank(); }

protected:
	// device_t implementation
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;

	// vga_device implementation
	virtual void io_3cx_map(address_map &map) override ATTR_COLD;
	virtual void palette_update() override;
	virtual void recompute_params() override;

private:
	u8 dac_mask_r();
	void dac_mask_w(u8 data);
	u8 dac_state_r();
	void dac_read_index_w(u8 data);
	u8 dac_write_index_r();
	void dac_write_index_w(u8 data);
	u8 dac_data_r();
	void dac_data_w(u8 data);

	u32 bank_offset(offs_t offset, u32 sel) const;

	u32 m_palette[2][256];
	u8 m_dac_windex, m_dac_rindex, m_dac_state, m_dac_mask;
	u8 m_dac_loading[3];
	bool m_dac_reading;
	bool m_dac_8bit;
	bool m_dac_pal2;
	u32 m_wp_sel, m_rp_sel;
	bool m_native;
};


// The chip as a PCI or AGP device.  It has no option ROM of its own: the cards in
// bus/pci/rage128_pci.cpp add theirs, and a board with the chip soldered on may do without.
class ati_rage128_device : public pci_device, private rage128::render_client
{
public:
	virtual ~ati_rage128_device();

	// 2D engine, display, overlay and CCE are emulated; the 3D pipeline is approximate
	static constexpr feature_type imperfect_features() { return feature::GRAPHICS; }

	void set_vram_size(u32 size) { m_vram_size = size; }

	// The MONID pins, in bits 3:0: monitor sense, or DDC with SDA on bit 1 and SCL on bit 2.
	// The chip sets the levels it leaves them at (1 if it isn't driving) and gets the board's
	// (0 where something pulls a pin low).
	auto gpio_get_cb() { return read_gpio.bind(); }
	auto gpio_set_cb() { return write_gpio.bind(); }
	auto irq_cb() { return write_irq.bind(); }

protected:
	enum : u32
	{
		CHIP_AGP        = 1U << 0,  // AGP interface (otherwise 33/66 MHz PCI)
		CHIP_AGP4X      = 1U << 1   // AGP 4x capable (Rage 128 Pro)
	};

	struct chip_info
	{
		u16 device_id;
		u32 flags;
		u32 vram_size;      // the usual fit, which set_vram_size() changes
	};

	// named after the ASCII in their device IDs, as ATI does
	static constexpr chip_info CHIP_RE = { 0x5245, 0, 16 << 20 };
	static constexpr chip_info CHIP_RF = { 0x5246, CHIP_AGP, 16 << 20 };
	static constexpr chip_info CHIP_RK = { 0x524b, 0, 8 << 20 };
	static constexpr chip_info CHIP_RL = { 0x524c, CHIP_AGP, 8 << 20 };
	static constexpr chip_info CHIP_PD = { 0x5044, 0, 32 << 20 };
	static constexpr chip_info CHIP_PF = { 0x5046, CHIP_AGP | CHIP_AGP4X, 32 << 20 };

	ati_rage128_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock,
			const chip_info &chip, u32 subsystem = 0x1002'0008);

	// device_t implementation
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;
	virtual void device_config_complete() override ATTR_COLD;
	virtual void device_post_load() override ATTR_COLD;
	virtual void device_pre_save() override ATTR_COLD;
	virtual void device_stop() override ATTR_COLD;
	virtual void device_add_mconfig(machine_config &config) override ATTR_COLD;

	// pci_device implementation
	virtual void map_extra(uint64_t memory_window_start, uint64_t memory_window_end, uint64_t memory_offset, address_space *memory_space,
			uint64_t io_window_start, uint64_t io_window_end, uint64_t io_offset, address_space *io_space) override;
	virtual void config_map(address_map &map) override ATTR_COLD;
	virtual uint8_t capptr_r() override;

private:
	// a pixel walker for host data transfers that are waiting to be fed
	struct host_xfer
	{
		bool active;
		bool mono;
		bool byte_aligned;
		s32 x, y;               // current destination pixel
		s32 start_x;
		s32 col, row;           // position within the rectangle
		s32 width, height;
		s32 x_step, y_step;
		u32 byte_acc;           // byte accumulator for 24bpp colour transfers
		u8 byte_count;
		u32 ring_pos;           // dwords taken in this transfer; the next buffer slot is ring_pos & 7
		u32 need;               // dwords the rectangle takes
		u32 pend[8];            // dwords waiting to be drawn in a whole 4-dword unit
		u8 npend;
		bool started;           // drawing has started (mono waits for 8 dwords or all of them)
		bool packet;            // started by a CCE packet rather than the registers
		bool blk_valid;
		u32 blk;                // the aligned 16 bytes holding the last pixel drawn...
		u8 blk_data[16];        // ...and what they held before this transfer
		u32 span_lo, span_hi;   // VRAM the rectangle can reach, for waiting on 3D
	};

	// PCI GART translations, valid for one command buffer or primitive
	struct gart_entry
	{
		u32 tag;                // (page << 1) | 1 when valid
		u32 bus;
	};

	// a host write held behind a WAIT_UNTIL
	struct held_write
	{
		u32 reg, data, mem_mask;
		u32 ib_addr;            // PM4_IW_INDOFF at the time, for PM4_IW_INDSIZE
	};

	// an indirect buffer in progress, and the packet that fired it
	struct ib_state
	{
		u32 addr, left;
		u32 header, remaining, count;
	};

	// bus master clients, which BM_CHUNK_0_VAL can route through the PCI GART separately
	enum bm_client
	{
		BM_DATA,                // textures and vertex buffers
		BM_PM4,                 // command fetch: ring and indirect buffers
		BM_PTR                  // ring read pointer writeback
	};

	static constexpr u32 MMIO_SIZE = 0x2000;       // register file
	static constexpr u32 REG_BAR_SIZE = 0x4000;    // BAR2: the register file twice
	static constexpr u32 PACKET_MAX = 0x4000;
	static constexpr u32 HELD_MAX = 512;           // more than the FIFOs hold together
	static constexpr u32 I2C_FIFO_SIZE = 16;
	static constexpr u32 GART_CACHE_SIZE = 64;

	required_device<ati_rage128_vga_device> m_vga;
	required_device<screen_device> m_screen;

	devcb_read8 read_gpio;
	devcb_write8 write_gpio;
	devcb_write_line write_irq;

	const u32 m_chip_flags;
	u32 m_vram_size;
	u8 *m_vram;
	u32 m_vram_mask;

	// register file (byte offset / 4) for everything that doesn't need decoding on access
	u32 m_regs[MMIO_SIZE / 4];
	u32 m_pll[0x40];

	// PCI capabilities
	u32 m_agp_command;
	u16 m_pmcsr;

	// display
	u32 m_crtc_offset_latched;
	bool m_flip_pending;        // CRTC_OFFSET was written and isn't in m_crtc_offset_latched yet
	u32 m_frame_count;
	u32 m_int_status;
	bool m_crtc_vblank_save;
	bool m_irq_state;
	bool m_native_mode;
	s32 m_cfg_htotal, m_cfg_vtotal, m_cfg_hdisp, m_cfg_vdisp;  // last screen configuration, rebuilt after loading
	u32 m_cfg_pclk;
	emu_timer *m_vline_timer;
	emu_timer *m_vsync_timer;
	emu_timer *m_dma_timer;
	attotime m_dma_free;        // when GUI DMA is done with what it has been given
	emu_timer *m_idle_timer;    // looks for the engine to go idle once GUI_IDLE has been acknowledged
	emu_timer *m_flip_timer;
	bool m_trig_inside;         // the raster is in the CRTC_GUI_TRIG_VLINE window
	emu_timer *m_trig_timer;
	emu_timer *m_engine_timer;

	// cursor
	u32 m_cursor_offset;

	// I2C engine
	u8 m_i2c_scl, m_i2c_sda;    // the levels it leaves its pins at
	u32 m_i2c_cntl0, m_i2c_cntl1;
	u8 m_i2c_fifo[I2C_FIFO_SIZE];
	u8 m_i2c_fifo_count, m_i2c_fifo_rd;

	// GUI engine state
	u32 m_dst_offset, m_dst_pitch, m_src_offset, m_src_pitch;
	bool m_dst_tile, m_src_tile;
	s32 m_rect_left;            // the current rectangle's left edge, for 24 bpp 32-pixel brushes
	s32 m_dst_x, m_dst_y, m_src_x, m_src_y;
	u32 m_dst_width, m_dst_height;
	s32 m_sc_left, m_sc_right, m_sc_top, m_sc_bottom;
	s32 m_src_sc_right, m_src_sc_bottom;
	u32 m_gmc;
	u32 m_dp_cntl;
	u32 m_dp_datatype;
	u32 m_dp_mix;
	host_xfer m_host;
	u32 m_host_ring[8];         // the engine's host data buffer, kept between transfers

	// CCE / PM4
	u32 m_pm4_microcode[256][2];
	u32 m_pm4_ucode_addr;
	u32 m_pm4_ucode_high;       // the last DATAH write, stored by the next DATAL one
	u32 m_pm4_ucode_read[2];    // the word read ahead
	u32 m_packet[PACKET_MAX];
	u32 m_packet_count;
	u32 m_packet_header;
	u32 m_packet_remaining;
	bool m_cce_24bpp;           // SET_MODE_24BPP: X in packet scissors counts 3-byte pixels
	bool m_cce_running;         // in cce_run(), always false between accesses
	bool m_cce_fetched;         // the dword cce_write() has came from memory, always false between accesses
	bool m_stalled;             // a WAIT_UNTIL holds up the command stream
	bool m_engine_behind;       // the engine's work does, until m_engine_timer
	attotime m_engine_free;     // when the engine is done with all it has
	float m_engine_work;        // clocks not in m_engine_free yet, 0 between accesses
	held_write m_held[HELD_MAX];
	u32 m_held_head, m_held_count;
	ib_state m_ib[3];
	u32 m_ib_level;
	u32 m_tex_palette[256];
	u8 m_fog_table[256];
	u8 m_tex_pal_index;         // TEX_PALETTE_WR_INDEX, advanced by TEX_PALETTE_WR
	gart_entry m_gart_cache[GART_CACHE_SIZE];

	// drawing: the 3D pipeline, and the 2D operations that go to its threads
	std::unique_ptr<rage128::renderer> m_renderer;
	std::vector<rage128::vertex3d> m_verts;

	bool m_surf_on;             // a SURFACEn window is enabled

#ifdef RAGE128_CAPTURE
	optional_ioport m_capture_switch;
	std::unique_ptr<rage128::capture> m_capture;
	bool m_capture_wanted = true;       // a switch left on from the last session isn't a request
	u32 m_capture_frame = 0;
	attotime m_capture_start;

	void capture_vblank();
	void capture_begin(bool shown);
	void capture_shown();
	void capture_state(u32 offset);
	void capture_end(const char *reason, bool whole);
	void capture_host_write(u32 reg, u32 data, u32 mem_mask);
	void capture_draw(u32 vc_format, u32 vc_cntl, const u32 *inline_data, u32 inline_count, u32 vb_addr, const u32 *indices, u32 index_count);
#endif

	// register access
	u32 mmio_r(offs_t offset, u32 mem_mask = ~0);
	void mmio_w(offs_t offset, u32 data, u32 mem_mask = ~0);
	u32 host_reg_r(u32 reg, u32 mem_mask);
	void host_reg_w(u32 reg, u32 data, u32 mem_mask);
	void engine_w(u32 reg, u32 data, u32 mem_mask);
	static bool pm4_fifo_window(u32 reg);
	u32 reg_r(u32 reg, u32 mem_mask);
	void reg_w(u32 reg, u32 data, u32 mem_mask);
	u32 config_mirror_r(u32 reg);

	// framebuffer apertures and address maps
	u32 fb_r(offs_t offset, u32 mem_mask = ~0);
	void fb_w(offs_t offset, u32 data, u32 mem_mask = ~0);
	u32 aperture_r(u32 byte_addr, bool surfaces);
	void aperture_w(u32 byte_addr, u32 data, u32 mem_mask, bool surfaces, bool swapper = true);
	u32 surface_xlate(u32 addr) const;
	void update_surfaces();
	void fb_map(address_map &map) ATTR_COLD;
	void mmio_map(address_map &map) ATTR_COLD;
	void io_bar_map(address_map &map) ATTR_COLD;
	void legacy_io_map(address_map &map) ATTR_COLD;
	u8 vga_mem_r(offs_t offset);
	void vga_mem_w(offs_t offset, u8 data);

	// PLL and display timing
	u32 pll_r(int index);
	void pll_w(int index, u32 data);
	double pixel_clock() const;
	void update_mode();
	void update_irq();
	void vblank_w(int state);
	TIMER_CALLBACK_MEMBER(vline_tick);
	void arm_vline_timer();
	TIMER_CALLBACK_MEMBER(vsync_tick);
	void arm_vsync_timer();
	TIMER_CALLBACK_MEMBER(idle_tick);
	TIMER_CALLBACK_MEMBER(dma_tick);
	bool dma_busy() const { return m_dma_free > machine().time(); }
	void update_flip();
	void finish_flip();
	void trig_lines(int &enter, int &leave) const;
	void arm_trig_timer();
	TIMER_CALLBACK_MEMBER(raster_tick);
	bool display_enabled() const;
	u32 screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect);
	void draw_native(bitmap_rgb32 &bitmap, const rectangle &cliprect);
	void draw_overlay(bitmap_rgb32 &bitmap, const rectangle &cliprect, int bits, u32 base, u32 pitch);
	void draw_cursor(bitmap_rgb32 &bitmap, const rectangle &cliprect);

	// GPIO and I2C
	int monid_pins() const;
	void i2c_lines(int scl, int sda);
	int i2c_bit(int sda);
	bool i2c_write(u8 data);
	u8 i2c_read(bool ack);
	void i2c_go();

	// GUI engine
	void gui_power_on();
	void gui_reset();
	void gmc_w(u32 data);
	u32 gmc_r() const;
	int dst_bpp() const;
	u32 dst_pitch_bytes() const;
	u32 src_pitch_bytes() const;
	bool clip_test(int x, int y) const;
	bool pattern_pixel(int x, int y, u32 &color, int line_ptr) const;
	u32 color_compare_keep(u32 src, u32 dst) const;
	u32 host_stored(u32 data) const;
	bool color_compare_active() const;
	bool color_compare_reads_source() const;
	void plot(int x, int y, u32 src, bool src_valid, int line_ptr, u32 keep = ~0U);
	void gui_trigger_rect();
	bool make_fill(int w, int h, int x_step, int y_step, u32 src, rage128::fill_job &f, bool &draws);
	bool queue_host_blit(const u32 *data, u32 avail);
	bool copy_rect(int w, int h, int x_step, int y_step);
	bool make_copy(int w, int h, int x_step, int y_step, rage128::copy_job &j) const;
	void gui_trigger_line();
	void host_data_w(u32 data, bool last);
	void host_data_decode(u32 data);
	void host_pixel(u32 src, bool draw = true);
	void engine_rect(s32 w, s32 h, float clocks, float start = 0.0f, float row = 0.0f);
	void scaler_blit();
	void scale_packet(const u32 *b);
	void gradient_rect(int w, int h);
	void draw_scaled(rage128::scale_job &j, u64 src_start, u64 src_end);
	void gui_dma_run(u32 table, bool down);

	// CCE
	void cce_write(u32 data);
	void cce_packet3(u8 opcode, const u32 *data, u32 count);
	void cce_run(u32 edges = 0);
	void cce_start_indirect(u32 addr, u32 dwords);
	bool wait_done(u32 edges) const;
	bool held_up() const { return m_stalled || m_engine_behind; }
	bool engine_busy() const { return m_engine_free > machine().time(); }
	bool gui_active() const { return held_up() || m_held_count || engine_busy() || ((m_host.active || m_host.npend) && !m_host.packet); }
	void engine_settle();
	TIMER_CALLBACK_MEMBER(engine_tick);
	u32 cce_waiting() const;
	bool cce_ring_enabled() const;
	bool cce_freerun() const;
	u32 stalled_status(u32 free) const;
	bool cce_pio_mode() const;
	bool cce_bm_mode() const;
	u32 pm4_fifo_depth() const;
	u32 pm4_fifo_free() const;
	u32 card_read32(u32 addr, bm_client client = BM_DATA);
	void card_write32(u32 addr, u32 data, bm_client client = BM_DATA);
	bool card_to_bus(u32 addr, u32 &bus, bm_client client);

	// 3D
	void render_prim(u32 vc_format, u32 vc_cntl, const u32 *inline_data, u32 inline_count, u32 vb_addr, const u32 *indices, u32 index_count);
	void load_context();
	bool fetch_vertex(u32 vc_format, const u32 *&src, const u32 *end, rage128::vertex3d &v);
	bool fetch_vertex_mem(u32 vc_format, u32 addr, rage128::vertex3d &v);
	static u32 vertex_dwords(u32 vc_format);
	void gart_flush();

	// rage128::render_client implementation
	virtual u32 render_read32(u32 addr) override;
	virtual void render_plot(int x, int y, u32 color) override;
	virtual bool render_clip_test(int x, int y) const override;
	virtual bool render_pattern(int x, int y, int step, u32 &color) const override;
	virtual u32 render_compare(u32 src, u32 dst) const override;
};


// Rage 128 GL, PCI
class ati_rage128re_device : public ati_rage128_device
{
public:
	ati_rage128re_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Rage 128 GL, AGP 2x
class ati_rage128rf_device : public ati_rage128_device
{
public:
	ati_rage128rf_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Rage 128 VR, PCI
class ati_rage128rk_device : public ati_rage128_device
{
public:
	ati_rage128rk_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Rage 128 VR, AGP 2x
class ati_rage128rl_device : public ati_rage128_device
{
public:
	ati_rage128rl_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Rage 128 Pro, PCI
class ati_rage128pd_device : public ati_rage128_device
{
public:
	ati_rage128pd_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Rage 128 Pro, AGP 4x
class ati_rage128pf_device : public ati_rage128_device
{
public:
	ati_rage128pf_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

DECLARE_DEVICE_TYPE(ATI_RAGE128_VGA, ati_rage128_vga_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128RE,   ati_rage128re_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128RF,   ati_rage128rf_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128RK,   ati_rage128rk_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128RL,   ati_rage128rl_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128PD,   ati_rage128pd_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128PF,   ati_rage128pf_device)

#endif // MAME_VIDEO_RAGE128_H
