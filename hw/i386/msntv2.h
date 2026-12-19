/*
 * MSN TV 2 (RCA RM4100) machine: shared declarations for its board devices.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I386_MSNTV2_H
#define HW_I386_MSNTV2_H

#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/isa/isa.h"
#include "hw/i2c/i2c.h"
#include "chardev/char.h"

#define TYPE_I830M_PCI_HOST     "msntv2-i830m-pcihost"
#define TYPE_I830M              "msntv2-i830m"
#define TYPE_ICH4_LPC           "msntv2-ich4-lpc"
#define TYPE_ICH4_SMBUS         "msntv2-ich4-smbus"
#define TYPE_LPC47M192          "msntv2-lpc47m192"
#define TYPE_MSNTV2_I830        "msntv2-i830"
#define TYPE_MSNTV2_CX25873     "msntv2-cx25873"
#define TYPE_MSNTV2_MODEM_CHARDEV "chardev-msntv2-modem"

/* msntv2-ich4.c */
ISABus *msntv2_ich4_lpc_attach(PCIDevice *lpc, qemu_irq *gsi);
ISADevice *msntv2_ich4_lpc_rtc(PCIDevice *lpc);
I2CBus *msntv2_ich4_smbus(PCIDevice *smb);

/* msntv2-modem.c */
Chardev *msntv2_modem_new(Error **errp);

#endif
