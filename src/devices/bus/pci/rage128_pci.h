// license:BSD-3-Clause
// copyright-holders:<author>
#ifndef MAME_BUS_PCI_RAGE128_PCI_H
#define MAME_BUS_PCI_RAGE128_PCI_H

#pragma once

#include "pci_slot.h"

#include "video/rage128.h"


class rage128_card_device : public ati_rage128_device, public pci_card_interface
{
protected:
	rage128_card_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock,
			const chip_info &chip, u32 subsystem);

	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;
	virtual void device_add_mconfig(machine_config &config) override ATTR_COLD;
	virtual const tiny_rom_entry *device_rom_region() const override ATTR_COLD;
	virtual ioport_constructor device_input_ports() const override ATTR_COLD;

private:
	required_memory_region m_bios;
	required_ioport m_monitor;

	// the monitor's DDC: an I2C EEPROM at 0x50 holding a generated EDID block
	u8 m_edid[128];
	u8 m_ddc_scl, m_ddc_sda_in, m_ddc_sda_out;
	u8 m_ddc_state, m_ddc_bits, m_ddc_shift, m_ddc_ptr;
	bool m_ddc_read;

	void irq_w(int state);
	u8 monid_r();
	void monid_w(u8 data);

	void build_edid() ATTR_COLD;
	bool ddc_present();
	void ddc_clock(int scl, int sda);
};

class ati_rage128_gl_pci_device : public rage128_card_device
{
public:
	ati_rage128_gl_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

// Apple OEM Rage 128 GL, 16 MiB (ATY,Rage128y): the stock card in the Power Mac G3 (Blue & White)
// and Power Mac G4 (PCI Graphics).  Its option ROM carries Open Firmware FCode and the Mac OS ndrv.
class ati_rage128_gl_pci_mac_device : public rage128_card_device
{
public:
	ati_rage128_gl_pci_mac_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);

protected:
	virtual const tiny_rom_entry *device_rom_region() const override ATTR_COLD;
};

class ati_rage128_gl_agp_device : public rage128_card_device
{
public:
	ati_rage128_gl_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

class ati_rage128_vr_pci_device : public rage128_card_device
{
public:
	ati_rage128_vr_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

class ati_rage128_vr_agp_device : public rage128_card_device
{
public:
	ati_rage128_vr_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

class ati_rage128_pro_pci_device : public rage128_card_device
{
public:
	ati_rage128_pro_pci_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

class ati_rage128_pro_agp_device : public rage128_card_device
{
public:
	ati_rage128_pro_agp_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
};

DECLARE_DEVICE_TYPE(ATI_RAGE128_GL_PCI, ati_rage128_gl_pci_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_GL_PCI_MAC, ati_rage128_gl_pci_mac_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_GL_AGP, ati_rage128_gl_agp_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_VR_PCI, ati_rage128_vr_pci_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_VR_AGP, ati_rage128_vr_agp_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_PRO_PCI, ati_rage128_pro_pci_device)
DECLARE_DEVICE_TYPE(ATI_RAGE128_PRO_AGP, ati_rage128_pro_agp_device)

#endif // MAME_BUS_PCI_RAGE128_PCI_H
