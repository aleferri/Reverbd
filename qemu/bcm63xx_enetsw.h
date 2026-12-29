/*
 * Broadcom BCM63xx integrated switch MAC, its IUDMA engine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_BCM63XX_ENETSW_H
#define HW_NET_BCM63XX_ENETSW_H

#include "hw/sysbus.h"
#include "net/net.h"
#include "qom/object.h"

#define TYPE_BCM63XX_ENETSW "bcm63xx-enetsw"
OBJECT_DECLARE_SIMPLE_TYPE(BcmEnetswState, BCM63XX_ENETSW)

/* 0x80 of registers at each of the three bases, 0x10 to a channel */
#define ENETSW_CHANS        8
#define ENETSW_CHAN_WIDTH   0x10
#define ENETSW_REGION       (ENETSW_CHANS * ENETSW_CHAN_WIDTH)

typedef struct BcmEnetswChan {
    uint32_t cfg;
    uint32_t ir;
    uint32_t irmask;
    uint32_t maxburst;
    uint32_t rstart;
    uint32_t sram[3];
    uint32_t desc;
} BcmEnetswChan;

struct BcmEnetswState {
    SysBusDevice parent_obj;

    MemoryRegion dma, chan, sram;
    qemu_irq irq[ENETSW_CHANS];
    NICState *nic;
    NICConf conf;
    uint32_t rx_chan;
    uint32_t port;
    uint32_t cfg;
    uint8_t flow[ENETSW_REGION];
    BcmEnetswChan ch[ENETSW_CHANS];
};

#endif
