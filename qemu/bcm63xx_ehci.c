/*
 * EHCI sysbus variant for the Broadcom BCM63xx on-chip USB 2.0 host.
 *
 * The register file is a standard EHCI with the capability registers at
 * offset 0 and the operational registers at 0x10 (CAPLENGTH 0x10), one
 * root port. On the BCM6328 it sits at 0x10002500; the firmware's
 * ehci-hcd drives it as PCI function 0000:00:0a.0 whose BAR0 the kernel
 * pins to that address.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "hw/usb/hcd-ehci.h"
#include "qemu/module.h"

#define TYPE_BCM63XX_EHCI "bcm63xx-ehci"

static void bcm63xx_ehci_class_init(ObjectClass *oc, void *data)
{
    SysBusEHCIClass *sec = SYS_BUS_EHCI_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    sec->capsbase = 0x0;
    sec->opregbase = 0x10;
    sec->portnr = 1;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo bcm63xx_ehci_type_info = {
    .name = TYPE_BCM63XX_EHCI,
    .parent = TYPE_SYS_BUS_EHCI,
    .class_init = bcm63xx_ehci_class_init,
};

static void bcm63xx_ehci_register_types(void)
{
    type_register_static(&bcm63xx_ehci_type_info);
}

type_init(bcm63xx_ehci_register_types)
