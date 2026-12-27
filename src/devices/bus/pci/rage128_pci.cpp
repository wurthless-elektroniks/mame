// license:BSD-3-Clause
// copyright-holders:<author>
/***************************************************************************

    ATI Rage 128 PCI and AGP cards

    The chip is in video/rage128.cpp.  A card adds the option ROM, its place
    in a slot, and here also the monitor plugged into it.

    PC cards carry an x86 VGA BIOS; Mac cards carry Open Firmware FCode with
    the Mac OS "ndrv" embedded.  The Apple OEM GL ROM image is 74 KiB, so that
    board decodes at least 128 KiB.

    The monitor answers DDC with a generated EDID: a 640x480-only VGA monitor,
    or the modes of the 1999 Apple Studio Displays (15" LCD, 17" and 21" CRT),
    selected with the Monitor configuration setting.

    TODO:
        - Option ROMs: only the Apple OEM Rage 128 GL (113-57407-204) is
          dumped; the other variants have a blank region

***************************************************************************/

#include "emu.h"
#include "rage128_pci.h"

#include <algorithm>

#define LOG_DDC      (1U << 1)

#define VERBOSE (0)
#include "logmacro.h"

#define LOGDDC(...)     LOGMASKED(LOG_DDC, __VA_ARGS__)


DEFINE_DEVICE_TYPE(ATI_RAGE128_GL_PCI, ati_rage128_gl_pci_device, "rage128gl", "ATI Rage 128 GL PCI")
DEFINE_DEVICE_TYPE(ATI_RAGE128_GL_PCI_MAC, ati_rage128_gl_pci_mac_device, "rage128gl_mac", "ATI Rage 128 GL PCI (Apple OEM)")
DEFINE_DEVICE_TYPE(ATI_RAGE128_GL_AGP, ati_rage128_gl_agp_device, "rage128gl_agp", "ATI Rage 128 GL AGP")
DEFINE_DEVICE_TYPE(ATI_RAGE128_VR_PCI, ati_rage128_vr_pci_device, "rage128vr", "ATI Rage 128 VR PCI")
DEFINE_DEVICE_TYPE(ATI_RAGE128_VR_AGP, ati_rage128_vr_agp_device, "rage128vr_agp", "ATI Rage 128 VR AGP")
DEFINE_DEVICE_TYPE(ATI_RAGE128_PRO_PCI, ati_rage128_pro_pci_device, "rage128pro", "ATI Rage 128 Pro PCI")
DEFINE_DEVICE_TYPE(ATI_RAGE128_PRO_AGP, ati_rage128_pro_agp_device, "rage128pro_agp", "ATI Rage 128 Pro AGP 4x")


// No PC Rage 128 option ROM has been dumped for MAME yet.  PC cards carry an x86
// VGA BIOS; Mac cards carry Open Firmware FCode and the Mac OS ndrv.
ROM_START( rage128 )
	ROM_REGION32_LE( 0x10000, "bios", ROMREGION_ERASEFF )
	ROM_LOAD( "rage128.bin", 0x0000, 0x10000, NO_DUMP )
ROM_END

// Apple OEM Rage 128 GL: ATY,Rom# 113-57407-204, ATY,Card# 109-57400-00, ATY,Fcode 1.65.
// A single FCode image (PCIR code type 1, no x86 code) of 0x12800 bytes, with the Mac OS
// ndrv .Display_Rage128 1.0.1 embedded.  Open Firmware sizes the expansion ROM BAR at
// 128 KiB on real hardware; the dump stops at the image length given in the PCIR header.
// TODO: confirm that nothing follows the image in the upper part of the EEPROM.
ROM_START( rage128gl_mac )
	ROM_REGION32_LE( 0x20000, "bios", ROMREGION_ERASEFF )
	ROM_LOAD( "113-57407-204.bin", 0x00000, 0x12800, CRC(ab00bb87) SHA1(6c0153db8e0316c1c59a42b8f6c4d4c312c598b0) )
ROM_END


static INPUT_PORTS_START( rage128 )
	// read at reset: the EDID is rebuilt then, so a change needs a reset to take effect
	PORT_START("MONITOR")
	PORT_CONFNAME( 0x07, 0x04, "Monitor" )
	PORT_CONFSETTING(    0x00, "None" )
	PORT_CONFSETTING(    0x01, "VGA (DDC, 640x480 only)" )
	PORT_CONFSETTING(    0x02, "VGA without DDC" )
	PORT_CONFSETTING(    0x03, "Apple Studio Display 15\" LCD (1999, up to 1024x768)" )
	PORT_CONFSETTING(    0x04, "Apple Studio Display 17\" CRT (1999, up to 1600x1200)" )
	PORT_CONFSETTING(    0x05, "Apple Studio Display 21\" CRT (1999, up to 1600x1200)" )
#ifdef RAGE128_CAPTURE
	// the next whole picture, into the snapshot folder
	PORT_START("CAPTURE")
	PORT_CONFNAME( 0x01, 0x00, "3D capture" )
	PORT_CONFSETTING(    0x00, DEF_STR(Off) )
	PORT_CONFSETTING(    0x01, DEF_STR(On) )
#endif
INPUT_PORTS_END


/***************************************************************************
    Cards
***************************************************************************/

rage128_card_device::rage128_card_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock,
		const chip_info &chip, u32 subsystem)
	: ati_rage128_device(mconfig, type, tag, owner, clock, chip, subsystem)
	, pci_card_interface(mconfig, *this)
	, m_bios(*this, "bios")
	, m_monitor(*this, "MONITOR")
{
}

ati_rage128_gl_pci_device::ati_rage128_gl_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_GL_PCI, tag, owner, clock, CHIP_RE, 0x1002'0008)
{
}

// IDs from a Power Mac G4 (PCI Graphics) ioreg dump: 1002:5245 rev 00, subsystem b530:0408
ati_rage128_gl_pci_mac_device::ati_rage128_gl_pci_mac_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_GL_PCI_MAC, tag, owner, clock, CHIP_RE, 0xb530'0408)
{
}

ati_rage128_gl_agp_device::ati_rage128_gl_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_GL_AGP, tag, owner, clock, CHIP_RF, 0x1002'0008)
{
}

ati_rage128_vr_pci_device::ati_rage128_vr_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_VR_PCI, tag, owner, clock, CHIP_RK, 0x1002'0008)
{
}

ati_rage128_vr_agp_device::ati_rage128_vr_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_VR_AGP, tag, owner, clock, CHIP_RL, 0x1002'0008)
{
}

ati_rage128_pro_pci_device::ati_rage128_pro_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_PRO_PCI, tag, owner, clock, CHIP_PD, 0x1002'0008)
{
}

ati_rage128_pro_agp_device::ati_rage128_pro_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: rage128_card_device(mconfig, ATI_RAGE128_PRO_AGP, tag, owner, clock, CHIP_PF, 0x1002'0008)
{
}

const tiny_rom_entry *rage128_card_device::device_rom_region() const
{
	return ROM_NAME(rage128);
}

const tiny_rom_entry *ati_rage128_gl_pci_mac_device::device_rom_region() const
{
	return ROM_NAME(rage128gl_mac);
}

ioport_constructor rage128_card_device::device_input_ports() const
{
	return INPUT_PORTS_NAME(rage128);
}

void rage128_card_device::device_add_mconfig(machine_config &config)
{
	ati_rage128_device::device_add_mconfig(config);

	gpio_get_cb().set(FUNC(rage128_card_device::monid_r));
	gpio_set_cb().set(FUNC(rage128_card_device::monid_w));
	irq_cb().set(FUNC(rage128_card_device::irq_w));
}

void rage128_card_device::device_start()
{
	ati_rage128_device::device_start();

	add_rom(m_bios->base(), m_bios->bytes());

	std::fill(std::begin(m_edid), std::end(m_edid), 0);

	save_item(NAME(m_ddc_scl));
	save_item(NAME(m_ddc_sda_in));
	save_item(NAME(m_ddc_sda_out));
	save_item(NAME(m_ddc_state));
	save_item(NAME(m_ddc_bits));
	save_item(NAME(m_ddc_shift));
	save_item(NAME(m_ddc_ptr));
	save_item(NAME(m_ddc_read));
	save_item(NAME(m_edid));
}

void rage128_card_device::device_reset()
{
	ati_rage128_device::device_reset();

	m_ddc_scl = m_ddc_sda_in = m_ddc_sda_out = 1;
	m_ddc_state = 0;
	m_ddc_bits = m_ddc_shift = m_ddc_ptr = 0;
	m_ddc_read = false;
	build_edid();       // the monitor selection may have changed since the last reset
}

// the chip uses INTA#
void rage128_card_device::irq_w(int state)
{
	if (!m_pci_slot)
		return;

	std::array<u8, 4> irq_map;
	m_pci_slot->get_irq_map(irq_map);
	m_pci_root->irq_pin_w(irq_map[0], state);
}


/***************************************************************************
    DDC monitor
***************************************************************************/

namespace {

// Selectable DDC monitors.  Mode lists come from Apple's technical
// specifications for each display; the timings are VESA DMT or Apple's own.
// Real EDID dumps of these monitors haven't been found, so the identification
// (manufacturer "MAM", product codes, names) is made up and only the timing
// content follows the real displays.  GTF is not advertised, so a driver only
// sees the modes listed here.

struct edid_dtd
{
	u32 clock_khz;
	u16 hactive, hfp, hsync, hbp;
	u16 vactive, vfp, vsync, vbp;
	bool hsync_pos, vsync_pos;
};

struct edid_monitor
{
	const char *name;           // display product name descriptor, up to 13 characters
	u16 product;
	u8 width_cm, height_cm;
	u8 established[3];
	u16 standard[8];            // standard timing codes; unused slots are 0x0101
	edid_dtd dtd[2];            // dtd[0] is the preferred timing; clock 0 = unused
	u8 vmin_hz, vmax_hz, hmin_khz, hmax_khz, max_clock_10mhz;
};

// EDID 1.3 standard timing code; aspect 1 = 4:3, 2 = 5:4
constexpr u16 std_timing(int width, int aspect, int refresh)
{
	return u16(((width / 8 - 31) << 8) | (aspect << 6) | (refresh - 60));
}

// established timing bits, byte 35
constexpr u8 EST_720x400_70  = 0x80;
constexpr u8 EST_640x480_60  = 0x20;
constexpr u8 EST_640x480_67  = 0x10;    // Apple Macintosh II
constexpr u8 EST_640x480_72  = 0x08;
constexpr u8 EST_640x480_75  = 0x04;
constexpr u8 EST_800x600_56  = 0x02;
constexpr u8 EST_800x600_60  = 0x01;
// byte 36
constexpr u8 EST_800x600_72  = 0x80;
constexpr u8 EST_800x600_75  = 0x40;
constexpr u8 EST_832x624_75  = 0x20;    // Apple Macintosh II
constexpr u8 EST_1024x768_60 = 0x08;
constexpr u8 EST_1024x768_70 = 0x04;
constexpr u8 EST_1024x768_75 = 0x02;
constexpr u8 EST_1280x1024_75 = 0x01;
// byte 37
constexpr u8 EST_1152x870_75 = 0x80;    // Apple Macintosh II

constexpr u16 STD_UNUSED = 0x0101;

//                               clock   hact  hfp hsync  hbp  vact vfp vsync vbp  +H     +V
constexpr edid_dtd DTD_640x480_60   = {  25'175,  640,  16,  96,  48,  480, 10, 2, 33, false, false };    // VESA DMT
constexpr edid_dtd DTD_1024x768_60  = {  65'000, 1024,  24, 136, 160,  768,  3, 6, 29, false, false };    // VESA DMT
constexpr edid_dtd DTD_1024x768_75  = {  78'750, 1024,  16,  96, 176,  768,  1, 3, 28, true,  true  };    // VESA DMT
constexpr edid_dtd DTD_1152x870_75  = { 100'000, 1152,  32, 128, 144,  870,  3, 3, 39, false, false };    // Apple 21"
constexpr edid_dtd DTD_1600x1200_60 = { 162'000, 1600,  64, 192, 304, 1200,  1, 3, 46, true,  true  };    // VESA DMT
constexpr edid_dtd DTD_1600x1200_85 = { 229'500, 1600,  64, 192, 304, 1200,  1, 3, 46, true,  true  };    // VESA DMT
constexpr edid_dtd DTD_NONE = { };

const edid_monitor EDID_MONITORS[] =
{
	// 1: generic fixed-frequency VGA monitor, 640x480 at 60, 72 and 75 Hz only.  The
	// range limits are just wide enough for those modes (31.5-37.9 kHz), so that
	// drivers deriving modes from them can't go above 640x480.
	{
		"MAME MONITOR", 0x0128, 32, 24,
		{ EST_640x480_60 | EST_640x480_72 | EST_640x480_75, 0, 0 },
		{ STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED },
		{ DTD_640x480_60, DTD_NONE },
		59, 76, 31, 38, 4
	},

	// 3: Apple Studio Display 15" LCD, January 1999 revision (M6356xx/B), VGA input.
	// 1024x768 native at 60, 70 or 75 Hz; 832x624 at 75; 800x600 at 56, 72 or 75;
	// 720x400 at 70; 640x480 at 60, 67, 72 or 75.  Apple's 1024x768@75 runs an
	// 80 MHz clock, hence the clock limit.
	{
		"Studio 15 LCD", 0x0129, 31, 23,
		{
			EST_720x400_70 | EST_640x480_60 | EST_640x480_67 | EST_640x480_72 | EST_640x480_75 | EST_800x600_56,
			EST_800x600_72 | EST_800x600_75 | EST_832x624_75 | EST_1024x768_60 | EST_1024x768_70 | EST_1024x768_75,
			0
		},
		{ STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED },
		{ DTD_1024x768_60, DTD_NONE },
		56, 76, 31, 61, 8
	},

	// 4: Apple Studio Display 17" CRT (M6496, January 1999), 16" viewable Diamondtron,
	// 30-85 kHz, 48-160 Hz.  640x480 at 60 and 67 Hz, 800x600 at 60 and 85, 832x624
	// at 75, 1024x768 at 60 and 75, 1152x870 at 75, 1280x1024 at 75, 1600x1200 at 60.
	{
		"Studio 17 CRT", 0x012a, 33, 24,
		{
			EST_640x480_60 | EST_640x480_67 | EST_800x600_60,
			EST_832x624_75 | EST_1024x768_60 | EST_1024x768_75 | EST_1280x1024_75,
			EST_1152x870_75
		},
		{ std_timing(800, 1, 85), STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED, STD_UNUSED },
		{ DTD_1024x768_75, DTD_1600x1200_60 },
		48, 160, 30, 85, 17
	},

	// 5: Apple Studio Display 21" CRT (M4868, January 1999), 19.8" viewable Trinitron,
	// 31.5-106 kHz (the vertical range isn't documented; the limits below cover the
	// listed modes).  640x480 at 60, 67 and 85 Hz, 800x600 at 85, 832x624 at 75,
	// 1024x768 at 75 and 85, 1152x870 at 75, 1280x1024 at 75 and 85, 1600x1200 at
	// 75 and 85.
	{
		"Studio 21 CRT", 0x012b, 40, 30,
		{
			EST_640x480_60 | EST_640x480_67,
			EST_832x624_75 | EST_1024x768_75 | EST_1280x1024_75,
			EST_1152x870_75
		},
		{
			std_timing(640, 1, 85), std_timing(800, 1, 85), std_timing(1024, 1, 85), std_timing(1280, 2, 85),
			std_timing(1600, 1, 75), std_timing(1600, 1, 85), STD_UNUSED, STD_UNUSED
		},
		{ DTD_1152x870_75, DTD_1600x1200_85 },
		50, 120, 31, 106, 23
	},
};

void write_dtd(u8 *d, const edid_dtd &t, int width_mm, int height_mm)
{
	const int clk = (t.clock_khz + 5) / 10;
	const int hb = t.hfp + t.hsync + t.hbp;
	const int vb = t.vfp + t.vsync + t.vbp;
	d[0] = clk & 0xff; d[1] = clk >> 8;
	d[2] = t.hactive & 0xff; d[3] = hb & 0xff; d[4] = ((t.hactive >> 8) << 4) | (hb >> 8);
	d[5] = t.vactive & 0xff; d[6] = vb & 0xff; d[7] = ((t.vactive >> 8) << 4) | (vb >> 8);
	d[8] = t.hfp & 0xff; d[9] = t.hsync & 0xff;
	d[10] = ((t.vfp & 0xf) << 4) | (t.vsync & 0xf);
	d[11] = ((t.hfp >> 8) << 6) | ((t.hsync >> 8) << 4) | ((t.vfp >> 4) << 2) | (t.vsync >> 4);
	d[12] = width_mm & 0xff; d[13] = height_mm & 0xff; d[14] = ((width_mm >> 8) << 4) | (height_mm >> 8);
	d[15] = 0; d[16] = 0;
	d[17] = 0x18 | (t.vsync_pos ? 0x04 : 0) | (t.hsync_pos ? 0x02 : 0);    // digital separate sync
}

} // anonymous namespace

// monitor setting 1 and 3 upwards answer DDC
bool rage128_card_device::ddc_present()
{
	const u32 sel = m_monitor->read() & 7;
	return sel == 1 || (sel >= 3 && sel < 3 + std::size(EDID_MONITORS) - 1);
}

// EDID 1.3 block for the selected monitor
void rage128_card_device::build_edid()
{
	u8 *const e = m_edid;
	std::fill_n(e, 128, 0);
	if (!ddc_present())
		return;

	const u32 sel = m_monitor->read() & 7;
	const edid_monitor &m = EDID_MONITORS[(sel == 1) ? 0 : (sel - 2)];

	constexpr u8 header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	std::copy(std::begin(header), std::end(header), e);

	// manufacturer "MAM" (compressed ASCII), serial 1, week 1 of 2000
	const u16 mfg = ((('M' - '@') << 10) | (('A' - '@') << 5) | ('M' - '@'));
	e[8] = mfg >> 8;
	e[9] = mfg & 0xff;
	e[10] = m.product & 0xff; e[11] = m.product >> 8;
	e[12] = 0x01;
	e[16] = 1;
	e[17] = 2000 - 1990;
	e[18] = 1; e[19] = 3;           // EDID 1.3
	e[20] = 0x0e;                   // analog, 0.7/0.0 V, separate/composite sync supported
	e[21] = m.width_cm; e[22] = m.height_cm;
	e[23] = 120;                    // gamma 2.20
	e[24] = 0xea;                   // DPMS standby/suspend/off, RGB colour, preferred timing in DTD 1, no GTF

	// chromaticity (sRGB-like)
	constexpr u8 chroma[10] = { 0x5e, 0xc0, 0xa4, 0x59, 0x4a, 0x98, 0x25, 0x20, 0x50, 0x54 };
	std::copy(std::begin(chroma), std::end(chroma), &e[25]);

	e[35] = m.established[0];
	e[36] = m.established[1];
	e[37] = m.established[2];

	for (int i = 0; i < 8; i++)
	{
		e[38 + i * 2] = m.standard[i] >> 8;
		e[39 + i * 2] = m.standard[i] & 0xff;
	}

	// descriptors: one or two detailed timings, range limits, name, then dummies
	int desc = 54;
	for (const edid_dtd &t : m.dtd)
	{
		if (t.clock_khz)
		{
			write_dtd(&e[desc], t, m.width_cm * 10, m.height_cm * 10);
			desc += 18;
		}
	}

	{
		u8 *d = &e[desc];
		d[3] = 0xfd;
		d[5] = m.vmin_hz; d[6] = m.vmax_hz; d[7] = m.hmin_khz; d[8] = m.hmax_khz; d[9] = m.max_clock_10mhz;
		d[10] = 0x00; d[11] = 0x0a;     // no secondary timing formula
		for (int i = 12; i < 18; i++)
			d[i] = 0x20;
		desc += 18;
	}

	{
		u8 *d = &e[desc];
		d[3] = 0xfc;
		int i = 0;
		for (; m.name[i] && i < 13; i++)
			d[5 + i] = m.name[i];
		if (i < 13)
			d[5 + i++] = 0x0a;
		for (; i < 13; i++)
			d[5 + i] = 0x20;
		desc += 18;
	}

	for (; desc < 126; desc += 18)
		e[desc + 3] = 0x10;

	u8 sum = 0;
	for (int i = 0; i < 127; i++)
		sum += e[i];
	e[127] = u8(0x100 - sum);
}

// VGA DDC: SDA on MONID1, SCL on MONID2
u8 rage128_card_device::monid_r()
{
	return (ddc_present() && !m_ddc_sda_out) ? 0x0d : 0x0f;
}

void rage128_card_device::monid_w(u8 data)
{
	if (ddc_present())
		ddc_clock(BIT(data, 2), BIT(data, 1));
}

// I2C slave at 0x50: random read of the EDID EEPROM
void rage128_card_device::ddc_clock(int scl, int sda)
{
	enum { IDLE = 0, ADDR, WDATA, RDATA, WAIT_STOP };

	if (scl && m_ddc_scl && sda != m_ddc_sda_in)
	{
		// SDA changing with SCL high is a start or stop
		if (!sda)
		{
			m_ddc_state = ADDR;
			m_ddc_bits = 0;
			m_ddc_shift = 0;
		}
		else
			m_ddc_state = IDLE;
		m_ddc_sda_out = 1;
	}
	else if (scl && !m_ddc_scl)
	{
		// rising edge: sample
		switch (m_ddc_state)
		{
		case ADDR:
		case WDATA:
			if (m_ddc_bits < 8)
			{
				m_ddc_shift = (m_ddc_shift << 1) | (sda ? 1 : 0);
				m_ddc_bits++;
			}
			break;

		case RDATA:
			if (m_ddc_bits < 8)
				m_ddc_bits++;
			else if (sda)
				m_ddc_state = WAIT_STOP;    // master NAK ends the read
			else
				m_ddc_bits = 9;             // master ACK, another byte follows
			break;
		}
	}
	else if (!scl && m_ddc_scl)
	{
		// falling edge: the slave changes SDA
		switch (m_ddc_state)
		{
		case ADDR:
			if (m_ddc_bits == 8)
			{
				if ((m_ddc_shift >> 1) == 0x50)
				{
					m_ddc_read = BIT(m_ddc_shift, 0);
					m_ddc_sda_out = 0;
					m_ddc_bits = 9;
					LOGDDC("DDC address %02x (%s)\n", m_ddc_shift, m_ddc_read ? "read" : "write");
				}
				else
				{
					m_ddc_state = WAIT_STOP;
					m_ddc_sda_out = 1;
				}
			}
			else if (m_ddc_bits == 9)
			{
				m_ddc_bits = 0;
				m_ddc_shift = 0;
				if (m_ddc_read)
				{
					m_ddc_state = RDATA;
					m_ddc_shift = m_edid[m_ddc_ptr & 0x7f];
					m_ddc_ptr = (m_ddc_ptr + 1) & 0xff;
					m_ddc_sda_out = BIT(m_ddc_shift, 7);
				}
				else
				{
					m_ddc_state = WDATA;
					m_ddc_sda_out = 1;
				}
			}
			break;

		case WDATA:
			if (m_ddc_bits == 8)
			{
				m_ddc_ptr = m_ddc_shift & 0xff;
				m_ddc_sda_out = 0;
				m_ddc_bits = 9;
			}
			else if (m_ddc_bits == 9)
			{
				m_ddc_sda_out = 1;
				m_ddc_bits = 0;
				m_ddc_shift = 0;
			}
			break;

		case RDATA:
			if (m_ddc_bits < 8)
				m_ddc_sda_out = BIT(m_ddc_shift, 7 - m_ddc_bits);
			else if (m_ddc_bits == 8)
				m_ddc_sda_out = 1;          // release for the master's ACK
			else
			{
				m_ddc_shift = m_edid[m_ddc_ptr & 0x7f];
				m_ddc_ptr = (m_ddc_ptr + 1) & 0xff;
				m_ddc_bits = 0;
				m_ddc_sda_out = BIT(m_ddc_shift, 7);
			}
			break;

		default:
			m_ddc_sda_out = 1;
			break;
		}
	}

	m_ddc_scl = scl;
	m_ddc_sda_in = sda;
}
