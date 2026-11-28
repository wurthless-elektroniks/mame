// license:BSD-3-Clause
// copyright-holders:
#ifndef MAME_APPLE_GAMEWIZARD_H
#define MAME_APPLE_GAMEWIZARD_H

#pragma once

#include "video/voodoo_pci.h"

#include "screen.h"


/// \brief Micro Conversions Game Wizard for iMac
///
/// 3dfx Voodoo2 card for the Bondi Blue iMac's mezzanine slot.  The card
/// sits between the Rage and the internal CRT: a relay controlled by
/// fbiInit0 bit 0 selects whether the monitor shows the Rage (passthrough)
/// or the Voodoo2.  The monitor's sense/DDC lines stay with the Rage.
///
/// MCI's MacGlide refuses to use the board unless a small ID device,
/// bit-banged over the Voodoo2's DAC data 17 (clock) and DAC data 22
/// (data) pins, answers command 0x04 with 0x28.
class mci_gamewizard_device : public voodoo_2_pci_device
{
public:
	template <typename T>
	mci_gamewizard_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock, T &&cpu_tag)
		: mci_gamewizard_device(mconfig, tag, owner, clock)
	{
		set_cpu(std::forward<T>(cpu_tag));
	}

	mci_gamewizard_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock = 0);

	static constexpr u8 BOARD_ID = 0x28;

protected:
	virtual void device_add_mconfig(machine_config &config) override ATTR_COLD;
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;

private:
	u32 screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect);

	// monitor relay
	void vgapass_w(int state);

	// ID bus
	void id_scl_w(int state);
	void id_sda_ctrl_w(u8 data);
	int id_sda_r();
	int id_master_sda() const { return (m_sda_ctrl == 2) ? 0 : 1; } // 2 = drive 0, 3 = drive 1, 0/1 = released
	void id_update_slave();

	output_finder<> m_3d_active;

	bool m_vga_3d;      // relay: true = Voodoo2 drives the monitor

	u8 m_scl;
	u8 m_sda_ctrl;
	u8 m_slave_sda;
	bool m_active;
	u8 m_bits;
	u8 m_shift;
	u8 m_response;
};

DECLARE_DEVICE_TYPE(MCI_GAMEWIZARD, mci_gamewizard_device)

#endif // MAME_APPLE_GAMEWIZARD_H
