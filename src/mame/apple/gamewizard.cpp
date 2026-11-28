// license:BSD-3-Clause
// copyright-holders:
/****************************************************************************

    Micro Conversions Game Wizard for iMac (VP-GW8M-IM)

    3dfx Voodoo2 (8 MB) on the Bondi Blue iMac's mezzanine connector,
    wired internally between the Rage and the iMac's CRT.

    Monitor:
    The internal CRT is a fixed ~60 kHz monitor.  Its EDID (still wired
    only to the Rage) lists 640x480 @ 116.9 Hz (50.00 MHz), 800x600 @
    94.9 Hz (62.40 MHz) and 1024x768 @ 75 Hz, so the Voodoo2's screen is
    run at a fixed line rate instead of the core's 15/25/31 kHz guess.
    MacGlide reduces the resolutions it offers when it sees an iMac.

    ID bus (from MCI MacGlide 2.53r7, sst1InitRegisters):
      clock:  fbiInit5 bit 3 (DAC data 17)
      data:   fbiInit6 bits 10:9 (DAC data 22) - 2 = drive 0, 3 = drive 1,
              1 = release; level read back on fbiInit6 bit 9
      protocol: I2C-like START, 0x04, ack, 8 bits in MSB first, ack, STOP.
      Run twice, the second byte must be 0x28 or MacGlide reports "The
      GameWizard board could not be found!".  What the device on the
      card actually is (PAL, MCU, ...) is unknown.

    TODO:
    - relay polarity (fbiInit0 bit 0 set = Voodoo2 drives the monitor
      here, as on PC cards; unconfirmed for MacGlide)
    - mezzanine INTA# routing, expansion ROM, real ID device

****************************************************************************/

#include "emu.h"
#include "gamewizard.h"

#define LOG_IDBUS   (1U << 1)
#define LOG_RELAY   (1U << 2)

//#define VERBOSE (LOG_IDBUS | LOG_RELAY)
#include "logmacro.h"

#define LOGIDBUS(...) LOGMASKED(LOG_IDBUS, __VA_ARGS__)
#define LOGRELAY(...) LOGMASKED(LOG_RELAY, __VA_ARGS__)


DEFINE_DEVICE_TYPE(MCI_GAMEWIZARD, mci_gamewizard_device, "mci_gamewizard", "Micro Conversions Game Wizard (iMac)")


mci_gamewizard_device::mci_gamewizard_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock)
	: voodoo_2_pci_device(mconfig, MCI_GAMEWIZARD, tag, owner, clock)
	, m_3d_active(*this, "gamewizard_3d")
	, m_vga_3d(false)
	, m_scl(0)
	, m_sda_ctrl(0)
	, m_slave_sda(1)
	, m_active(false)
	, m_bits(0)
	, m_shift(0)
	, m_response(0xff)
{
	m_screen.set_tag(*this, "screen");

	// 4 MB frame buffer + 2x 2 MB texture memory (unconfirmed split of the 8 MB)
	set_fbmem(4);
	set_tmumem(2, 2);
}

void mci_gamewizard_device::device_add_mconfig(machine_config &config)
{
	// the iMac's internal CRT as seen through the passthrough cabling
	SCREEN(config, m_screen);
	m_screen->set_raw(50'000'000, 832, 0, 640, 514, 0, 480); // 640x480 @ 116.9 Hz until Glide programs a mode
	m_screen->set_screen_update(FUNC(mci_gamewizard_device::screen_update));

	voodoo_2_pci_device::device_add_mconfig(config);

	m_voodoo->set_monitor_hfreq(60'000);
	m_voodoo->vgapass_callback().set(FUNC(mci_gamewizard_device::vgapass_w));
	m_voodoo->dac_data17_callback().set(FUNC(mci_gamewizard_device::id_scl_w));
	m_voodoo->dac_data22_callback().set(FUNC(mci_gamewizard_device::id_sda_ctrl_w));
	m_voodoo->dac_data22_in_callback().set(FUNC(mci_gamewizard_device::id_sda_r));
}

void mci_gamewizard_device::device_start()
{
	voodoo_2_pci_device::device_start();

	save_item(NAME(m_vga_3d));
	save_item(NAME(m_scl));
	save_item(NAME(m_sda_ctrl));
	save_item(NAME(m_slave_sda));
	save_item(NAME(m_active));
	save_item(NAME(m_bits));
	save_item(NAME(m_shift));
	save_item(NAME(m_response));
}

void mci_gamewizard_device::device_reset()
{
	voodoo_2_pci_device::device_reset();

	// PCI reset puts the relay back to the Rage
	vgapass_w(0);

	m_scl = 0;
	m_sda_ctrl = 0;
	m_slave_sda = 1;
	m_active = false;
	m_bits = 0;
}

u32 mci_gamewizard_device::screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	// in passthrough the Voodoo2's output goes nowhere
	if (!m_vga_3d)
	{
		bitmap.fill(rgb_t::black(), cliprect);
		return 0;
	}
	return voodoo_pci_device::screen_update(screen, bitmap, cliprect);
}


//**************************************************************************
//  Monitor relay
//**************************************************************************

void mci_gamewizard_device::vgapass_w(int state)
{
	if (bool(state) != m_vga_3d)
		LOGRELAY("monitor relay: %s\n", state ? "Voodoo2" : "Rage (passthrough)");

	m_vga_3d = bool(state);
	m_3d_active = m_vga_3d ? 1 : 0;
}


//**************************************************************************
//  ID bus
//**************************************************************************

int mci_gamewizard_device::id_sda_r()
{
	return id_master_sda() & m_slave_sda;
}

void mci_gamewizard_device::id_update_slave()
{
	// called on the falling clock edge after rising edge number m_bits
	if (m_bits == 8)
	{
		m_response = (m_shift == 0x04) ? BOARD_ID : 0xff;
		LOGIDBUS("ID bus: command %02x, answering %02x\n", m_shift, m_response);
		m_slave_sda = 0; // ack
	}
	else if (m_bits >= 9 && m_bits < 17)
	{
		m_slave_sda = BIT(m_response, 7 - (m_bits - 9));
	}
	else
	{
		m_slave_sda = 1;
	}
}

void mci_gamewizard_device::id_scl_w(int state)
{
	state = state ? 1 : 0;
	if (state == m_scl)
		return;
	m_scl = state;

	if (!m_active)
		return;

	if (state)
	{
		m_bits++;
		if (m_bits <= 8)
			m_shift = (m_shift << 1) | id_master_sda();
	}
	else
	{
		id_update_slave();
	}
}

void mci_gamewizard_device::id_sda_ctrl_w(u8 data)
{
	int const old_sda = id_master_sda();
	m_sda_ctrl = data & 3;
	int const new_sda = id_master_sda();

	if (m_scl && (old_sda != new_sda))
	{
		if (!new_sda)
		{
			LOGIDBUS("ID bus: START\n");
			m_active = true;
			m_bits = 0;
			m_shift = 0;
			m_slave_sda = 1;
		}
		else
		{
			LOGIDBUS("ID bus: STOP\n");
			m_active = false;
			m_slave_sda = 1;
		}
	}
}
