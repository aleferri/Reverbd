/*
 * The BCM63xx integrated switch's MAC: the IUDMA engine that carries the
 * frames between the switch's IMP port and memory.
 *
 * Three register files, 0x80 each, 0x10 to a channel: the engine's own
 * (ENETDMA, 0x1000d800 on the BCM6328), the channels' control (ENETDMAC,
 * 0x1000da00) and their state (ENETDMAS, 0x1000dc00). A channel's ring is
 * descriptors of two big-endian words, the length and the flags in the
 * first and the buffer's address in the second; the engine owns a
 * descriptor while bit 15 is set and hands it back by clearing it. Even
 * channels receive and odd ones transmit, as the BCM6328's device tree has
 * it (`dma-rx = <0>`, `dma-tx = <1>`, with the RX_DMA0 and TX_DMA0 lines).
 * The registers are OpenWrt's `bcm6368-enetsw.c` (target/linux/bmips), the
 * driver for this engine; there is no datasheet.
 *
 * The frames go to a QEMU network backend, which is the one port of the
 * switch that has a cable (`port`). The switch itself, the ARL and the
 * EPHYs are the board's (`bcm6328.c`): this is only the MAC's end of the
 * IMP port, so nothing here filters by address or by VLAN.
 *
 * On that port the frames carry the switch's 6-byte tag between the source
 * address and the ethertype, which is how the host names the ports: the
 * type 0x8874, a word of flags and the frame's length in 16-bit words
 * (the tag itself left out), and a word that is the ports to send to, one
 * bit each, in a frame the host sends, and the port a frame came in on, as
 * a number, in one it receives. The TG582n's firmware puts the switch in
 * that mode, and its own frames are where the tag's layout comes from: it
 * sends its IGMP queries to 0x01, 0x02, 0x04 and 0x08 in turn, one to each
 * of the four ports, and the rest of its LAN traffic to 0x08. A frame it
 * receives is taken only when the tag's last byte is 0 to 3, the ports the
 * BCM6328 has.
 *
 * What the engine does on its own is not modelled: the flow control's
 * thresholds and the buffer allocation counter are registers that read
 * back, the state words are the driver's to clear, and a channel's burst
 * length does not divide a transfer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "hw/irq.h"
#include "hw/net/bcm63xx_enetsw.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "sysemu/dma.h"

/* the switch's tag, between the source address and the ethertype */
#define TAG_OFF             12
#define TAG_LEN             6
#define TAG_TYPE            0x8874

/* ENETDMA, the engine's own registers */
#define DMA_CFG             0x00
#define DMA_CFG_EN          (1u << 0)

/* ENETDMAC, a channel's control */
#define DMAC_CHANCFG        0x00
#define DMAC_CHANCFG_EN     (1u << 0)
#define DMAC_IR             0x04
#define DMAC_IR_BUFDONE     (1u << 0)
#define DMAC_IR_PKTDONE     (1u << 1)
#define DMAC_IRMASK         0x08
#define DMAC_MAXBURST       0x0c

/* ENETDMAS, a channel's state: the ring's start, then three words */
#define DMAS_RSTART         0x00

#define DESC_SIZE           8
#define DESC_LENGTH_SHIFT   16
#define DESC_LENGTH_MASK    0xfff
#define DESC_OWNER          (1u << 15)
#define DESC_EOP            (1u << 14)
#define DESC_SOP            (1u << 13)
#define DESC_WRAP           (1u << 12)
#define DESC_STATUS_MASK    0x0fff

/* the longest frame a descriptor's length can hold, FCS included */
#define ENETSW_MAX_FRAME    (DESC_LENGTH_MASK + 1)
#define ENETSW_FCS          4
#define ENETSW_PORTS        4

static bool bcm_enetsw_running(BcmEnetswState *s, int n)
{
    return (s->cfg & DMA_CFG_EN) && (s->ch[n].cfg & DMAC_CHANCFG_EN);
}

static void bcm_enetsw_update_irq(BcmEnetswState *s, int n)
{
    qemu_set_irq(s->irq[n], (s->ch[n].ir & s->ch[n].irmask) != 0);
}

/* where the channel's descriptor is; the ring ends where one says it wraps */
static hwaddr bcm_enetsw_desc(BcmEnetswState *s, int n)
{
    return s->ch[n].rstart + s->ch[n].desc * DESC_SIZE;
}

static void bcm_enetsw_done(BcmEnetswState *s, int n, hwaddr desc,
                            uint32_t len_stat)
{
    BcmEnetswChan *c = &s->ch[n];

    stl_be_dma(&address_space_memory, desc, len_stat & ~DESC_OWNER,
               MEMTXATTRS_UNSPECIFIED);
    c->desc = len_stat & DESC_WRAP ? 0 : c->desc + 1;
    c->ir |= DMAC_IR_BUFDONE | DMAC_IR_PKTDONE;
    bcm_enetsw_update_irq(s, n);
}

/*
 * The frame of a transmitted descriptor, with the switch's tag taken off:
 * nothing goes out of the modelled port unless the tag sends it there. The
 * FCS is the engine's to append (DESC_APPEND_CRC), so there is none to
 * take off for the backend.
 */
static void bcm_enetsw_send(BcmEnetswState *s, uint8_t *buf, size_t len)
{
    if (len < TAG_OFF + TAG_LEN || lduw_be_p(buf + TAG_OFF) != TAG_TYPE) {
        qemu_send_packet(qemu_get_queue(s->nic), buf, len);
        return;
    }
    if (!(lduw_be_p(buf + TAG_OFF + 4) & 1 << s->port)) {
        return;
    }
    memmove(buf + TAG_LEN, buf, TAG_OFF);
    qemu_send_packet(qemu_get_queue(s->nic), buf + TAG_LEN, len - TAG_LEN);
}

/*
 * A transmitting channel is kicked by a write of the enable bit and drains
 * the ring up to the first descriptor the host still owns.
 */
static void bcm_enetsw_transmit(BcmEnetswState *s, int n)
{
    uint8_t buf[ENETSW_MAX_FRAME];

    while (bcm_enetsw_running(s, n)) {
        hwaddr desc = bcm_enetsw_desc(s, n);
        uint32_t len_stat, addr, len;

        if (ldl_be_dma(&address_space_memory, desc, &len_stat,
                       MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            return;
        }
        if (!(len_stat & DESC_OWNER)) {
            return;
        }
        if (ldl_be_dma(&address_space_memory, desc + 4, &addr,
                       MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            return;
        }
        len = (len_stat >> DESC_LENGTH_SHIFT) & DESC_LENGTH_MASK;
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        if (dma_memory_read(&address_space_memory, addr, buf, len,
                            MEMTXATTRS_UNSPECIFIED) == MEMTX_OK) {
            bcm_enetsw_send(s, buf, len);
        }
        bcm_enetsw_done(s, n, desc, len_stat & ~DESC_STATUS_MASK);
    }
}

static bool bcm_enetsw_can_receive(NetClientState *nc)
{
    BcmEnetswState *s = qemu_get_nic_opaque(nc);
    uint32_t len_stat;

    if (!bcm_enetsw_running(s, s->rx_chan)) {
        return false;
    }
    if (ldl_be_dma(&address_space_memory, bcm_enetsw_desc(s, s->rx_chan),
                   &len_stat, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return false;
    }
    return len_stat & DESC_OWNER;
}

/*
 * A received frame fills one descriptor of the receiving channel, whole:
 * the engine would split a frame longer than the buffer over descriptors
 * of its own, which the backend's frames never are. The switch's tag goes
 * in as the frame crosses the IMP port, and the FCS follows the frame into
 * memory and is in the length the descriptor is handed back with.
 */
static ssize_t bcm_enetsw_receive(NetClientState *nc, const uint8_t *buf,
                                  size_t size)
{
    BcmEnetswState *s = qemu_get_nic_opaque(nc);
    uint8_t frame[ENETSW_MAX_FRAME];
    int n = s->rx_chan;
    hwaddr desc = bcm_enetsw_desc(s, n);
    uint32_t len_stat, addr, len, fcs;

    if (size < TAG_OFF || size + TAG_LEN + ENETSW_FCS > sizeof(frame)) {
        return size;
    }
    if (ldl_be_dma(&address_space_memory, desc, &len_stat,
                   MEMTXATTRS_UNSPECIFIED) != MEMTX_OK ||
        !(len_stat & DESC_OWNER) ||
        ldl_be_dma(&address_space_memory, desc + 4, &addr,
                   MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return -1;
    }
    memcpy(frame, buf, TAG_OFF);
    stw_be_p(frame + TAG_OFF, TAG_TYPE);
    stw_be_p(frame + TAG_OFF + 2, size / 2);
    stw_be_p(frame + TAG_OFF + 4, s->port);
    memcpy(frame + TAG_OFF + TAG_LEN, buf + TAG_OFF, size - TAG_OFF);
    len = size + TAG_LEN;
    /* the FCS reaches memory as the frame's last four bytes */
    fcs = cpu_to_le32(~net_crc32_le(frame, len));
    memcpy(frame + len, &fcs, ENETSW_FCS);
    len += ENETSW_FCS;

    len = MIN(len, len_stat >> DESC_LENGTH_SHIFT & DESC_LENGTH_MASK);
    if (dma_memory_write(&address_space_memory, addr, frame, len,
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return -1;
    }
    len_stat &= DESC_WRAP;
    len_stat |= len << DESC_LENGTH_SHIFT | DESC_SOP | DESC_EOP;
    bcm_enetsw_done(s, n, desc, len_stat);
    return size;
}

static uint64_t bcm_enetsw_dma_read(void *opaque, hwaddr off, unsigned size)
{
    BcmEnetswState *s = opaque;

    return off == DMA_CFG ? s->cfg : ldn_be_p(s->flow + off, size);
}

static void bcm_enetsw_dma_write(void *opaque, hwaddr off, uint64_t val,
                                 unsigned size)
{
    BcmEnetswState *s = opaque;
    int n;

    if (off != DMA_CFG) {
        /* the thresholds and the count of the buffers the host has armed */
        stn_be_p(s->flow + off, size, val);
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        return;
    }
    s->cfg = val;
    if (val & DMA_CFG_EN) {
        for (n = 1; n < ENETSW_CHANS; n += 2) {
            bcm_enetsw_transmit(s, n);
        }
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

static uint64_t bcm_enetsw_chan_read(void *opaque, hwaddr off, unsigned size)
{
    BcmEnetswState *s = opaque;
    BcmEnetswChan *c = &s->ch[off / ENETSW_CHAN_WIDTH];

    switch (off % ENETSW_CHAN_WIDTH) {
    case DMAC_CHANCFG:
        return c->cfg;
    case DMAC_IR:
        return c->ir;
    case DMAC_IRMASK:
        return c->irmask;
    case DMAC_MAXBURST:
        return c->maxburst;
    default:
        g_assert_not_reached();
    }
}

static void bcm_enetsw_chan_write(void *opaque, hwaddr off, uint64_t val,
                                  unsigned size)
{
    BcmEnetswState *s = opaque;
    int n = off / ENETSW_CHAN_WIDTH;
    BcmEnetswChan *c = &s->ch[n];

    switch (off % ENETSW_CHAN_WIDTH) {
    case DMAC_CHANCFG:
        c->cfg = val;
        if (!(val & DMAC_CHANCFG_EN)) {
            c->desc = 0;
        } else if (n & 1) {
            bcm_enetsw_transmit(s, n);
        } else {
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
        return;
    case DMAC_IR:
        c->ir &= ~val;
        break;
    case DMAC_IRMASK:
        c->irmask = val;
        break;
    case DMAC_MAXBURST:
        c->maxburst = val;
        return;
    default:
        g_assert_not_reached();
    }
    bcm_enetsw_update_irq(s, n);
}

static uint64_t bcm_enetsw_sram_read(void *opaque, hwaddr off, unsigned size)
{
    BcmEnetswState *s = opaque;
    BcmEnetswChan *c = &s->ch[off / ENETSW_CHAN_WIDTH];
    unsigned reg = off % ENETSW_CHAN_WIDTH;

    return reg == DMAS_RSTART ? c->rstart : c->sram[reg / 4 - 1];
}

static void bcm_enetsw_sram_write(void *opaque, hwaddr off, uint64_t val,
                                  unsigned size)
{
    BcmEnetswState *s = opaque;
    BcmEnetswChan *c = &s->ch[off / ENETSW_CHAN_WIDTH];
    unsigned reg = off % ENETSW_CHAN_WIDTH;

    if (reg != DMAS_RSTART) {
        c->sram[reg / 4 - 1] = val;
        return;
    }
    c->rstart = val;
    c->desc = 0;
}

static const MemoryRegionOps bcm_enetsw_dma_ops = {
    .read = bcm_enetsw_dma_read,
    .write = bcm_enetsw_dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps bcm_enetsw_chan_ops = {
    .read = bcm_enetsw_chan_read,
    .write = bcm_enetsw_chan_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps bcm_enetsw_sram_ops = {
    .read = bcm_enetsw_sram_read,
    .write = bcm_enetsw_sram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static NetClientInfo bcm_enetsw_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = bcm_enetsw_can_receive,
    .receive = bcm_enetsw_receive,
};

static void bcm_enetsw_reset(DeviceState *dev)
{
    BcmEnetswState *s = BCM63XX_ENETSW(dev);
    int n;

    s->cfg = 0;
    memset(s->flow, 0, sizeof(s->flow));
    memset(s->ch, 0, sizeof(s->ch));
    for (n = 0; n < ENETSW_CHANS; n++) {
        qemu_set_irq(s->irq[n], 0);
    }
}

static void bcm_enetsw_init(Object *obj)
{
    BcmEnetswState *s = BCM63XX_ENETSW(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    int n;

    memory_region_init_io(&s->dma, obj, &bcm_enetsw_dma_ops, s,
                          "bcm63xx-enetsw.dma", ENETSW_REGION);
    memory_region_init_io(&s->chan, obj, &bcm_enetsw_chan_ops, s,
                          "bcm63xx-enetsw.dma-channels", ENETSW_REGION);
    memory_region_init_io(&s->sram, obj, &bcm_enetsw_sram_ops, s,
                          "bcm63xx-enetsw.dma-sram", ENETSW_REGION);
    sysbus_init_mmio(sbd, &s->dma);
    sysbus_init_mmio(sbd, &s->chan);
    sysbus_init_mmio(sbd, &s->sram);
    for (n = 0; n < ENETSW_CHANS; n++) {
        sysbus_init_irq(sbd, &s->irq[n]);
    }
}

static void bcm_enetsw_realize(DeviceState *dev, Error **errp)
{
    BcmEnetswState *s = BCM63XX_ENETSW(dev);

    if (s->rx_chan >= ENETSW_CHANS || (s->rx_chan & 1)) {
        error_setg(errp, "rx-chan must be an even channel below %d",
                   ENETSW_CHANS);
        return;
    }
    if (s->port >= ENETSW_PORTS) {
        error_setg(errp, "port must be below %d", ENETSW_PORTS);
        return;
    }
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&bcm_enetsw_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static const VMStateDescription bcm_enetsw_chan_vmstate = {
    .name = "bcm63xx-enetsw-chan",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cfg, BcmEnetswChan),
        VMSTATE_UINT32(ir, BcmEnetswChan),
        VMSTATE_UINT32(irmask, BcmEnetswChan),
        VMSTATE_UINT32(maxburst, BcmEnetswChan),
        VMSTATE_UINT32(rstart, BcmEnetswChan),
        VMSTATE_UINT32_ARRAY(sram, BcmEnetswChan, 3),
        VMSTATE_UINT32(desc, BcmEnetswChan),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription bcm_enetsw_vmstate = {
    .name = "bcm63xx-enetsw",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cfg, BcmEnetswState),
        VMSTATE_UINT8_ARRAY(flow, BcmEnetswState, ENETSW_REGION),
        VMSTATE_STRUCT_ARRAY(ch, BcmEnetswState, ENETSW_CHANS, 1,
                             bcm_enetsw_chan_vmstate, BcmEnetswChan),
        VMSTATE_END_OF_LIST()
    },
};

static Property bcm_enetsw_properties[] = {
    DEFINE_NIC_PROPERTIES(BcmEnetswState, conf),
    DEFINE_PROP_UINT32("rx-chan", BcmEnetswState, rx_chan, 0),
    DEFINE_PROP_UINT32("port", BcmEnetswState, port, 3),
    DEFINE_PROP_END_OF_LIST(),
};

static void bcm_enetsw_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm_enetsw_realize;
    dc->reset = bcm_enetsw_reset;
    dc->vmsd = &bcm_enetsw_vmstate;
    device_class_set_props(dc, bcm_enetsw_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo bcm_enetsw_info = {
    .name = TYPE_BCM63XX_ENETSW,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BcmEnetswState),
    .instance_init = bcm_enetsw_init,
    .class_init = bcm_enetsw_class_init,
};

static void bcm_enetsw_register_types(void)
{
    type_register_static(&bcm_enetsw_info);
}

type_init(bcm_enetsw_register_types)
