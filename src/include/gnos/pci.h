/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pci.h — minimal PCI bus enumeration. (GPLv2)
 *
 * Type-1 configuration access through ports 0xCF8/0xCFC: the address port
 * selects a (bus, device, function, register) tuple and the data port reads
 * or writes its 32-bit config word.  We scan bus 0 (where QEMU puts every
 * device) and record what we find so the E1000 and AC97 drivers can locate
 * themselves by vendor/device id without re-walking the bus.
 */
#ifndef GNOS_PCI_H
#define GNOS_PCI_H

#include <stdint.h>
#include <stddef.h>

#include <gnos/panic.h>

#define PCI_MAX_DEVICES 16

typedef struct {
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, progif;
    uint8_t  hdr_type;
    uint32_t bar[6]; /* raw BAR values as read from config space */
    uint8_t  irq_line, irq_pin;
    /* Capability list (offset 0x34): which capability ids this function
     * carries, so a driver can ask for MSI/MSI-X/PM without walking config
     * space again. */
    uint8_t caps[8];
    uint8_t n_caps;
} pci_dev_t;

extern pci_dev_t g_pci_devs[PCI_MAX_DEVICES];
extern int       g_pci_count;

/* Scan every (bus,dev,fn) on bus 0, fill g_pci_devs.  Safe to call once. */
void pci_init(void);

/* Find the first device matching a vendor/device pair, or NULL. */
const pci_dev_t *pci_find(uint16_t vendor, uint16_t device);

/*
 * Find the first device of a given class/subclass, or NULL.  Some devices are
 * better identified by what they *are* than by who made them: QEMU's HD Audio
 * controller is 8086:2668 as `intel-hda` and 8086:293E as `ich9-intel-hda`,
 * but both are class 04 subclass 03 and both are driven by the same code.
 */
const pci_dev_t *pci_find_class(uint8_t class_code, uint8_t subclass);

/*
 * Map memory-type BAR `idx` of device `d` into the kernel address space with
 * the uncacheable attribute and return its virtual base.  Returns 0 for I/O
 * BARs or unmapped regions.  The mapping size is discovered by the standard
 * "write all-ones, read back, restore" trick.
 */
uint64_t pci_map_bar(const pci_dev_t *d, int idx);

/*
 * Set I/O space, memory space and bus-master enable in the command register.
 * Bus mastering is not optional for the E1000: without it the card cannot
 * fetch its own descriptors and every transmit silently does nothing.
 */
void pci_enable(const pci_dev_t *d);

/*
 * Base I/O port of BAR `idx`, or 0 if that BAR is memory-mapped instead.
 * Not every device moved to MMIO: QEMU's AC97 still exposes both of its
 * register banks in I/O space, the way ICH chipsets always did.
 */
uint16_t pci_bar_io(const pci_dev_t *d, int idx);

/* Capability ids we recognise (include/uapi/linux/pci_regs.h). */
#define PCI_CAP_ID_POWER_MANAGEMENT 0x01
#define PCI_CAP_ID_MSI              0x05
#define PCI_CAP_ID_VENDOR_SPECIFIC  0x09
#define PCI_CAP_ID_MSIX             0x11
#define PCI_CAP_ID_PCIE             0x10

/*
 * Byte-granular config-space read.  A capability's fields are allowed to be
 * unaligned, so callers cannot just read a dword and index it by accident.
 */
uint8_t pci_cfg_read8(const pci_dev_t *d, uint16_t off);

/*
 * Walk the capability list looking for the next entry of `cap_id` after
 * `from` (pass 0 to start at 0x34).  Returns the config offset, or 0 when the
 * list has no such capability.  The list is bounded because firmware has been
 * known to hand out loops.
 */
uint8_t pci_find_next_cap(const pci_dev_t *d, uint8_t cap_id, uint8_t from);

/* Move `d` onto MSI (falls back to its INTx line when the function has no
 * MSI capability); the chosen vector is stored in *out_vec. */
struct regs;
typedef void (*pci_msi_handler_t)(regs_t *r);
int pci_enable_msi(const pci_dev_t *d, pci_msi_handler_t handler, uint8_t *out_vec);
int pci_enable_msix(const pci_dev_t *d, pci_msi_handler_t handler, uint8_t *out_vec);

/*
 * Undo pci_enable_msi()/pci_enable_msix() and re-enable the INTx line.  The
 * vector is not returned to the pool: this is only used during bring-up,
 * before anything can have depended on it.
 */
void pci_disable_msi(const pci_dev_t *d);

/* Does this function carry the given capability? */
int pci_has_cap(const pci_dev_t *d, uint8_t cap_id);

/* Class codes we care about. */
#define PCI_CLASS_NETWORK    0x02
#define PCI_CLASS_MULTIMEDIA 0x04
#define PCI_SUBCLASS_AUDIO   0x01 /* AC'97 and older: "multimedia audio" */
#define PCI_SUBCLASS_HDA     0x03 /* Intel High Definition Audio */

/* A few well-known ids. */
#define PCI_VENDOR_INTEL  0x8086
#define E1000_DEV_82540EM 0x100E /* QEMU `-device e1000` */
#define AC97_DEV_82801AA  0x2415 /* QEMU `-device ac97` (Intel ICH AC97) */

#endif
