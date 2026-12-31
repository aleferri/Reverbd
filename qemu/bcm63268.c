/*
 * Broadcom BCM63268 board, enough of it for the Netgear D6220's kernel
 * (linux-3.4rt, BCM963268) to boot and drive a board on its PCIe port.
 *
 * The CPU is TP0 of the BMIPS4350 as a MIPS32 R1 with its PRId; kseg3 is
 * unmapped onto 0x00000000-0x1fffffff (SegCtl), as the BMIPS leaves its
 * CBR at 0xff400000. The interrupt controller, the UART and the PCIe host
 * are models; the peripherals' other registers are a page that reads back
 * what was written, with the values the kernel's clock, memory and boot
 * code reads; the rest of the peripheral space reads 0
 * (unimplemented-device). The NAND's boot window at 0x18000000 is a page
 * for the image with the board's NVRAM at 0x580 (-device loader).
 *
 * The kernel is loaded from its ELF and started as CFE starts it: a0 argc,
 * a1 argv, argv[1] the command line, which gets the initrd's rd_start and
 * rd_size.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include "qemu/memalign.h"
#include "hw/boards.h"
#include "hw/char/bcm63xx_uart.h"
#include "hw/clock.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "elf.h"
#include "hw/mips/mips.h"
#include "hw/misc/unimp.h"
#include "hw/pci-host/bcm63268_pcie.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "sysemu/reset.h"
#include "sysemu/sysemu.h"
#include "exec/address-spaces.h"
#include "cpu.h"

#define BCM_PERIPH_BASE     0x10000000
#define BCM_PERF_IRQ        0x10000020
#define BCM_RING_OSC        0x10000108
#define BCM_UART0           0x10000180
#define BCM_MISC            0x10001800
#define BCM_MEMC            0x10003000
#define BCM_PCIE_REGS       0x106e0000
/*
 * What RGLoader leaves in a3 when it starts the gateway's kernel. That kernel
 * reads the argc and argv of a0 and a1 only when it finds this there, and
 * takes its command line from its own text when it does not, -append and all.
 */
#define BCM_BOOT_SEAL       0x59eeb001

#define BCM_NAND_WINDOW     0x18000000
#define BCM_NAND_WINDOW_SZ  (32 * MiB)   /* up to the boot registers */
#define BCM_CBR             0x1f400000

#define BMIPS4350_PRID      0x0002a080
#define BCM63268_REV_ID     (0x63268 << 12 | 0xd0)
/* MIPS PLL 400 MHz (cpu_speed_table[11]), NAND boot */
#define BCM_STRAP_BUS       (11 << 21)
#define BCM_CPU_HZ          400000000

/* Internal interrupts, the kernel's numbers less INTERNAL_ISR_TABLE_OFFSET */
#define BCM_EHCI            0x10002500
#define BCM_OHCI            0x10002600
#define BCM_USB_WINDOW_SZ   0x100
#define BCM_IRQ_UART        5
#define BCM_IRQ_OHCI        9
#define BCM_IRQ_EHCI        10
#define BCM_IRQ_PCIE_RC     40
#define BCM_IRQS            128

#define TYPE_BCM63268_INTC "bcm63268-intc"
OBJECT_DECLARE_SIMPLE_TYPE(BcmIntcState, BCM63268_INTC)

/*
 * PERF IrqControl[0..2] at 0x20, 0x40, 0x60: ExtIrqMask, IrqMask,
 * ExtIrqStatus, IrqStatus, 64 bits each, high word first. Inputs 0-63 are
 * IrqStatus, 64-127 ExtIrqStatus; output n is IrqControl[n] pending.
 */
struct BcmIntcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out[3];
    uint64_t status;
    uint64_t ext_status;
    uint64_t mask[3];
    uint64_t ext_mask[3];
};

static void bcm_intc_update(BcmIntcState *s)
{
    int n;

    for (n = 0; n < 3; n++) {
        qemu_set_irq(s->out[n], (s->status & s->mask[n]) ||
                     (s->ext_status & s->ext_mask[n]));
    }
}

static void bcm_intc_set_irq(void *opaque, int irq, int level)
{
    BcmIntcState *s = opaque;
    uint64_t *reg = irq < 64 ? &s->status : &s->ext_status;

    *reg = deposit64(*reg, irq % 64, 1, level != 0);
    bcm_intc_update(s);
}

static uint64_t *bcm_intc_reg(BcmIntcState *s, hwaddr off)
{
    int n = off / 0x20;

    switch (off % 0x20 / 8) {
    case 0:
        return &s->ext_mask[n];
    case 1:
        return &s->mask[n];
    case 2:
        return &s->ext_status;
    default:
        return &s->status;
    }
}

static uint64_t bcm_intc_read(void *opaque, hwaddr off, unsigned size)
{
    uint64_t v = *bcm_intc_reg(opaque, off);

    return off & 4 ? (uint32_t)v : v >> 32;
}

static void bcm_intc_write(void *opaque, hwaddr off, uint64_t val,
                           unsigned size)
{
    BcmIntcState *s = opaque;
    uint64_t *reg = bcm_intc_reg(s, off);

    if (reg == &s->status || reg == &s->ext_status) {
        return;
    }
    *reg = deposit64(*reg, off & 4 ? 0 : 32, 32, val);
    bcm_intc_update(s);
}

static const MemoryRegionOps bcm_intc_ops = {
    .read = bcm_intc_read,
    .write = bcm_intc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void bcm_intc_init(Object *obj)
{
    BcmIntcState *s = BCM63268_INTC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    int n;

    memory_region_init_io(&s->iomem, obj, &bcm_intc_ops, s,
                          TYPE_BCM63268_INTC, 0x60);
    sysbus_init_mmio(sbd, &s->iomem);
    for (n = 0; n < 3; n++) {
        sysbus_init_irq(sbd, &s->out[n]);
    }
    qdev_init_gpio_in(DEVICE(obj), bcm_intc_set_irq, BCM_IRQS);
}

static const TypeInfo bcm_intc_info = {
    .name = TYPE_BCM63268_INTC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BcmIntcState),
    .instance_init = bcm_intc_init,
};

static void bcm63268_register_types(void)
{
    type_register_static(&bcm_intc_info);
}

type_init(bcm63268_register_types)

/*
 * GPIO RingOscCtrl0/1: a measurement ends as soon as it starts, with the
 * same count every time (the 1V2 regulator check finds no difference)
 */
#define RING_OSC_IRQ        (1 << 18)
#define RING_OSC_COUNT      0x1000

static uint64_t bcm_ring_osc_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t *reg = opaque;

    return off ? (reg[1] & ~0xffff) | RING_OSC_IRQ | RING_OSC_COUNT : reg[0];
}

static void bcm_ring_osc_write(void *opaque, hwaddr off, uint64_t val,
                               unsigned size)
{
    uint32_t *reg = opaque;

    reg[off / 4] = val;
}

static const MemoryRegionOps bcm_ring_osc_ops = {
    .read = bcm_ring_osc_read,
    .write = bcm_ring_osc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * NAND interface interrupt/ECC-status register at PERIPH + 0xb0. cferam reads
 * it after every page to look for ECC errors (bit 0x80 correctable, 0x40
 * uncorrectable) and writes it to clear. The plain register page would hand
 * the written clear-mask straight back and look like a permanent correctable
 * error, so read it as clear and swallow writes.
 */
#define BCM_NAND_INTR   0xb0

static uint64_t bcm_nand_intr_read(void *o, hwaddr off, unsigned sz) { return 0; }
static void bcm_nand_intr_write(void *o, hwaddr off, uint64_t val, unsigned sz) { }
static const MemoryRegionOps bcm_nand_intr_ops = {
    .read = bcm_nand_intr_read,
    .write = bcm_nand_intr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * Integrated-UDMA (IUDMA) channels the CFE Ethernet driver drives: config
 * registers at +0xa00 (per channel, 0x10 apart) and a descriptor-ring state
 * RAM at +0xc00. cferam transmits by filling a ring descriptor, setting its
 * OWN bit (status halfword bit 15), enabling the TX channel at +0xa10, then
 * spinning on the OWN bit. With no network the packet goes nowhere, so model
 * just the completion: on the TX kick, clear OWN down the ring (whose base the
 * driver left in the state RAM at +0xc10) up to the WRAP descriptor.
 */
#define BCM_IUDMA_BASE  0x1000d000
#define BCM_IUDMA_TXCFG 0xa10
#define BCM_IUDMA_TXBASE 0xc10
#define BCM_DESC_OWN    0x8000
#define BCM_DESC_WRAP   0x1000

typedef struct {
    MemoryRegion mr;
    uint32_t regs[0x1000 / 4];
} BcmIudma;

static uint64_t bcm_iudma_read(void *opaque, hwaddr off, unsigned size)
{
    BcmIudma *s = opaque;
    return s->regs[(off & 0xffc) >> 2];
}

static void bcm_iudma_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    BcmIudma *s = opaque;

    s->regs[(off & 0xffc) >> 2] = val;
    if (off == BCM_IUDMA_TXCFG && (val & 1)) {
        hwaddr desc = s->regs[BCM_IUDMA_TXBASE >> 2];
        for (int i = 0; i < 64 && desc; i++) {
            uint16_t st = lduw_be_phys(&address_space_memory, desc + 2);
            if (st & BCM_DESC_OWN) {
                stw_be_phys(&address_space_memory, desc + 2, st & ~BCM_DESC_OWN);
            }
            if (st & BCM_DESC_WRAP) {
                break;
            }
            desc += 8;
        }
    }
}

static const MemoryRegionOps bcm_iudma_ops = {
    .read = bcm_iudma_read,
    .write = bcm_iudma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void bcm_io(MemoryRegion *sysmem, const MemoryRegionOps *ops,
                   void *opaque, const char *name, hwaddr base, uint64_t size)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, ops, opaque, name, size);
    memory_region_add_subregion_overlap(sysmem, base, mr, 1);
}

typedef struct BcmBoot {
    MIPSCPU *cpu;
    uint32_t entry;
    uint32_t argv;
    bool probe;
} BcmBoot;

static void bcm63268_cpu_reset(void *opaque)
{
    BcmBoot *boot = opaque;
    CPUMIPSState *env = &boot->cpu->env;

    cpu_reset(CPU(boot->cpu));
    env->CP0_PRid = BMIPS4350_PRID;
    /* kseg3 unmapped, physical 0 */
    env->CP0_SegCtl0 &= ~0xffffULL;
    /*
     * useg (0x00000000-0x3fffffff) is where the first-stage nandloader sizes
     * DRAM: it writes a marker at each power-of-two offset and reads it back to
     * find the wrap. On the board those accesses reach DRAM while the loader
     * runs from boot SRAM, so they never hit its own code. Here code and DRAM
     * are one memory at physical 0, so point useg's segment (SegCtl2 CFG5) at
     * the separate sizing aperture at 0x40000000 instead, leaving the loader's
     * code at physical 0 intact. AM stays UK (unmapped, kernel), PA field = 2.
     *
     * Only the loader needs this, and only until it has sized DRAM: an
     * unmapped kernel-only useg is no user space at all, and every program the
     * kernel later runs would take an address error at its first instruction.
     * So it goes in only for a boot that starts at physical 0, which is where
     * the loader is linked and no kernel is, and the NAND controller takes it
     * back out at the loader's first page read, past the sizing.
     */
    if (boot->probe) {
        env->CP0_SegCtl2 = (env->CP0_SegCtl2 & ~0xffff0000ULL) |
                           (0x0400ULL << 16);
    }
    env->active_tc.PC = (int32_t)boot->entry;
    env->active_tc.gpr[4] = 2;
    env->active_tc.gpr[5] = (int32_t)(0x80000000 | boot->argv);
    env->active_tc.gpr[7] = BCM_BOOT_SEAL;
}

static void *bcm_regs(MemoryRegion *sysmem, const char *name, hwaddr base,
                      uint64_t size, int prio)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion_overlap(sysmem, base, mr, prio);
    return memory_region_get_ram_ptr(mr);
}

/*
 * The NAND flash controller the nandloader and cferam drive. Registers sit at
 * PERIPH + 0x200: +0x04 command, +0x08 extended address, +0x0c byte address,
 * +0x6c status; a 512-byte page cache at +0x400 (PERIPH + 0x600) and a spare
 * window at +0x20. Commands: 0x01000000 copies a 512-byte page from the flash
 * image at the byte address into the cache; 0x07000000 presents the chip id at
 * +0x60; 0x02000000 reads the spare. +0x40 and +0x48 hold the part's ECC and
 * geometry, which the boot code and the kernel's driver read before anything
 * else. The flash image is the raw NAND dump from $BCM_NAND (data-only, byte
 * address = file offset); without it pages read back erased.
 */
#define BCM_NAND_REGS   0x200
#define BCM_NAND_SPARE  0x20            /* PERIPH + 0x220, 0x02 spare read */
#define BCM_NAND_SPARE_SZ 0x20
#define BCM_NAND_ACC    0x40            /* access control: ECC */
#define BCM_NAND_CONFIG 0x48            /* geometry */
#define BCM_NAND_CACHE  0x400           /* PERIPH + 0x600 */
#define BCM_NAND_OP_READ 0x01000000
#define BCM_NAND_OP_PROGRAM 0x04000000
#define BCM_NAND_OP_ERASE 0x08000000
#define BCM_NAND_BLOCK  (128 * KiB)     /* the part's erase block */

/*
 * Config as the boot ROM leaves it for the S34ML02G100: block size 128 KiB
 * (field 30:28 = 1), device size 256 MiB (27:24 = 6), page size 2 KiB
 * (21:20 = 1). The nandloader reads the register, replaces the device-size
 * field from the chip id and keeps the rest, so the geometry it reads the
 * JFFS2 with is this one: with the field left at 0 it takes 16 KiB blocks,
 * scans one chunk in eight and never finds all of cferam's nodes.
 */
#define BCM_NAND_CONFIG_VAL 0x16100000

/*
 * Access control as the boot code leaves it: ECC level 15 (Hamming, the three
 * bytes at 6 to 8 of each 16-byte spare) in both of the register's level
 * fields at 23:20 and 19:16, spare area 16 bytes per 512, read and write ECC
 * on. The kernel's NAND driver takes the level from here and BUG()s on a
 * level it does not know, which is what an all-zero register gives it.
 */
#define BCM_NAND_ACC_VAL 0xc0ff0010

/*
 * The spare of the first 512-byte chunk of a block, as CFE's JFFS2 wrote it:
 * the 8-byte cleanmarker node (magic 0x1985, nodetype 0x2003, length 8) in the
 * free bytes of the layout, around the bad-block markers at 0 and 1 and the
 * three ECC bytes at 6 to 8. After every block read cferam reads this spare
 * back and takes the block only when the eight free bytes are the cleanmarker,
 * so an all-erased spare fails every read of the JFFS2 and no kernel is found.
 */
static const uint8_t bcm_nand_cleanmarker[16] = {
    0xff, 0xff, 0x19, 0x85, 0x20, 0x03, 0xff, 0xff,
    0xff, 0x00, 0x00, 0x00, 0x08, 0xff, 0xff, 0xff,
};

typedef struct {
    MemoryRegion mr;
    MIPSCPU *cpu;
    bool sized;
    uint32_t addr;
    uint32_t acc;
    uint32_t config;
    uint8_t *flash;
    uint64_t flash_sz;
    uint8_t cache[512];
} BcmNand;

static uint64_t bcm_nand_read(void *opaque, hwaddr off, unsigned size)
{
    BcmNand *s = opaque;

    if (off == 0x6c) {
        /* The loader and cferam each wait on one of the top four status bits
         * (0x8/4/2/1 << 28) for a command to finish; report all four done. */
        return 0xf0000000u;
    }
    if (off == 0x60) {
        /* Device ID (read by the 0x07 command): the board's S34ML02G100, a
         * 2 Gbit SLC part. cferam needs it to recognise the NAND and skip the
         * uninitialised-board setup. */
        return 0x01da9095u;
    }
    if (off == BCM_NAND_ACC) {
        return s->acc;
    }
    if (off == BCM_NAND_CONFIG) {
        return s->config;
    }
    if (off >= BCM_NAND_SPARE && off < BCM_NAND_SPARE + BCM_NAND_SPARE_SZ) {
        /* Spare (OOB) of the chunk at the byte address, read by the 0x02
         * command. The dump is data-only with no OOB, so synthesise it: erased
         * everywhere, which marks every block good for the bad-block scan, and
         * the cleanmarker on the chunk that opens a block. */
        hwaddr i = off - BCM_NAND_SPARE;

        if (s->addr % BCM_NAND_BLOCK == 0 &&
            i + 4 <= sizeof(bcm_nand_cleanmarker)) {
            return ldl_be_p(bcm_nand_cleanmarker + i);
        }
        return 0xffffffffu;
    }
    if (off >= BCM_NAND_CACHE && off + 4 <= BCM_NAND_CACHE + sizeof(s->cache)) {
        return ldl_be_p(s->cache + (off - BCM_NAND_CACHE));
    }
    return 0;
}

static void bcm_nand_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    BcmNand *s = opaque;

    if (off >= BCM_NAND_CACHE && off + 4 <= BCM_NAND_CACHE + sizeof(s->cache)) {
        stl_be_p(s->cache + (off - BCM_NAND_CACHE), val);
        return;
    }
    switch (off) {
    case 0x0c:
        s->addr = val;
        break;
    case BCM_NAND_ACC:
        s->acc = val;
        break;
    case BCM_NAND_CONFIG:
        s->config = val;
        break;
    case 0x04:
        if (val == 0x07000000u) {
            break;                      /* device-id read: id served from 0x60 */
        }
        if (val == 0x02000000u) {
            break;                      /* spare read: served from the 0x20 window */
        }
        if (val == BCM_NAND_OP_READ) {
            if (!s->sized) {
                /* The loader has sized DRAM; give useg back to user space
                 * (the reset code's aperture). */
                CPUMIPSState *env = &s->cpu->env;

                env->CP0_SegCtl2 = (env->CP0_SegCtl2 & ~0xffff0000ULL) |
                    ((uint64_t)(CP0SC_AM_MUSK << CP0SC_AM) << 16);
                tlb_flush(CPU(s->cpu));
                s->sized = true;
            }
            if (s->addr + sizeof(s->cache) <= s->flash_sz) {
                memcpy(s->cache, s->flash + s->addr, sizeof(s->cache));
            } else {
                memset(s->cache, 0xff, sizeof(s->cache));
            }
        }
        if (val == BCM_NAND_OP_PROGRAM &&
            s->addr + sizeof(s->cache) <= s->flash_sz) {
            /* programming only clears bits, as the part does */
            unsigned i;

            for (i = 0; i < sizeof(s->cache); i++) {
                s->flash[s->addr + i] &= s->cache[i];
            }
        }
        if (val == BCM_NAND_OP_ERASE) {
            uint64_t blk = s->addr & ~(uint64_t)(BCM_NAND_BLOCK - 1);

            if (blk + BCM_NAND_BLOCK <= s->flash_sz) {
                memset(s->flash + blk, 0xff, BCM_NAND_BLOCK);
            }
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps bcm_nand_ops = {
    .read = bcm_nand_read,
    .write = bcm_nand_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * The flash also answers reads straight out of the window at 0x18000000,
 * without the controller: CFE reads the JFFS2 there (0xb8020000) to find the
 * kernel, and the kernel's kerSysEarlyFlashInit() the NVRAM at 0x580. The
 * window is the head of the same image the controller reads and programs, so
 * what the gateway writes is there too; a -device loader image still writes
 * over it, which is how the machine is given an NVRAM block with no
 * $BCM_NAND.
 */
static void bcm_nand_window(MemoryRegion *sysmem, BcmNand *s)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_ram_ptr(mr, NULL, "bcm63268.nand-window",
                               BCM_NAND_WINDOW_SZ, s->flash);
    memory_region_add_subregion(sysmem, BCM_NAND_WINDOW, mr);
}

static void bcm_nand_init(MemoryRegion *sysmem, MIPSCPU *cpu)
{
    BcmNand *s = g_new0(BcmNand, 1);
    const char *path = getenv("BCM_NAND");
    gchar *data = NULL;
    gsize len = 0;
    uint64_t size;

    s->cpu = cpu;
    s->acc = BCM_NAND_ACC_VAL;
    s->config = BCM_NAND_CONFIG_VAL;

    /*
     * The image is read once and kept here: what the gateway programs and
     * erases stays in this copy, the file it came from is not written.
     */
    if (path && !g_file_get_contents(path, &data, &len, NULL)) {
        warn_report("bcm63268: cannot read NAND image %s", path);
    }
    s->flash_sz = len;
    size = MAX(len, BCM_NAND_WINDOW_SZ);
    s->flash = qemu_memalign(qemu_real_host_page_size(), size);
    memset(s->flash, 0xff, size);
    if (data) {
        memcpy(s->flash, data, len);
        g_free(data);
    }
    memory_region_init_io(&s->mr, NULL, &bcm_nand_ops, s, "bcm63268.nand",
                          0x800);
    memory_region_add_subregion_overlap(sysmem, BCM_PERIPH_BASE + BCM_NAND_REGS,
                                         &s->mr, 2);
    bcm_nand_window(sysmem, s);
}

/*
 * The on-chip USB 2.0 host: an EHCI at 0x10002500 and an OHCI at
 * 0x10002600, standard controllers the gateway's ehci-hcd and ohci-hcd
 * drive as the on-chip PCI functions 0000:00:0a.0 and 0000:00:09.0, whose
 * BARs the BSP pins to these addresses. USBH_PRIV at 0x10002700 stays in
 * the peripheral read-back page, which the host's init only writes.
 *
 * The chip is big-endian and the firmware reaches the controllers
 * big-endian, what the USBH_PRIV swap bits set up on the hardware, while
 * QEMU models their registers little-endian: each goes through a
 * big-endian bridge that forwards every access to the controller's own
 * address space at the matching little-endian width. The bridge window is
 * 0x100, so the EHCI's 4 KiB region does not shadow the OHCI or USBH_PRIV.
 *
 * Without a host the gateway's userspace dies in libusb, which finds no
 * bus where the BSP says there is one.
 */
static uint64_t bcm_usb_be_read(void *opaque, hwaddr off, unsigned size)
{
    AddressSpace *as = opaque;

    switch (size) {
    case 1:
        return address_space_ldub(as, off, MEMTXATTRS_UNSPECIFIED, NULL);
    case 2:
        return address_space_lduw_le(as, off, MEMTXATTRS_UNSPECIFIED, NULL);
    default:
        return address_space_ldl_le(as, off, MEMTXATTRS_UNSPECIFIED, NULL);
    }
}

static void bcm_usb_be_write(void *opaque, hwaddr off, uint64_t val,
                             unsigned size)
{
    AddressSpace *as = opaque;

    switch (size) {
    case 1:
        address_space_stb(as, off, val, MEMTXATTRS_UNSPECIFIED, NULL);
        break;
    case 2:
        address_space_stw_le(as, off, val, MEMTXATTRS_UNSPECIFIED, NULL);
        break;
    default:
        address_space_stl_le(as, off, val, MEMTXATTRS_UNSPECIFIED, NULL);
        break;
    }
}

static const MemoryRegionOps bcm_usb_be_ops = {
    .read = bcm_usb_be_read,
    .write = bcm_usb_be_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void bcm_usb_bridge(MemoryRegion *sysmem, hwaddr base, DeviceState *dev,
                           const char *name)
{
    MemoryRegion *ctrl = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);
    AddressSpace *as = g_new0(AddressSpace, 1);
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    address_space_init(as, ctrl, name);
    memory_region_init_io(mr, NULL, &bcm_usb_be_ops, as, name,
                          BCM_USB_WINDOW_SZ);
    memory_region_add_subregion_overlap(sysmem, base, mr, 1);
}

static void bcm63268_usb(MemoryRegion *sysmem, DeviceState *intc)
{
    DeviceState *ehci, *ohci;

    ehci = qdev_new("bcm63xx-ehci");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ehci), &error_fatal);
    bcm_usb_bridge(sysmem, BCM_EHCI, ehci, "bcm63268.ehci");
    sysbus_connect_irq(SYS_BUS_DEVICE(ehci), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_EHCI));

    ohci = qdev_new("sysbus-ohci");
    qdev_prop_set_uint32(ohci, "num-ports", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ohci), &error_fatal);
    bcm_usb_bridge(sysmem, BCM_OHCI, ohci, "bcm63268.ohci");
    sysbus_connect_irq(SYS_BUS_DEVICE(ohci), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_OHCI));
}

static void bcm63268_periph(void *page)
{
    stl_be_p(page + 0x0000, BCM63268_REV_ID);
    stl_be_p(page + (BCM_MISC - BCM_PERIPH_BASE) + 0x14, BCM_STRAP_BUS);
    /* CSEND: 128 MiB */
    stl_be_p(page + (BCM_MEMC - BCM_PERIPH_BASE) + 0x08, 8);
}

/* argv[0] "vmlinux", argv[1] the command line, at the top of RAM */
static uint32_t bcm63268_argv(MachineState *machine, const char *cmdline)
{
    uint32_t argv = machine->ram_size - 4 * KiB;
    uint8_t buf[4 * KiB] = {};
    size_t len = strlen(cmdline) + 1;

    if (len > sizeof(buf) - 32) {
        error_report("bcm63268: command line too long");
        exit(1);
    }
    stl_be_p(buf, 0x80000000 | (argv + 16));
    stl_be_p(buf + 4, 0x80000000 | (argv + 32));
    strcpy((char *)buf + 16, "vmlinux");
    memcpy(buf + 32, cmdline, len);
    rom_add_blob_fixed("bcm63268.argv", buf, sizeof(buf), argv);
    return argv;
}

static uint32_t bcm63268_load(MachineState *machine, uint32_t *argv)
{
    uint64_t entry, high;
    g_autofree char *cmdline = NULL;
    long size;

    if (!machine->kernel_filename) {
        error_report("bcm63268: -kernel vmlinux is needed");
        exit(1);
    }
    size = load_elf(machine->kernel_filename, NULL, cpu_mips_kseg0_to_phys,
                    NULL, &entry, NULL, &high, NULL, 1, EM_MIPS, 1, 0);
    if (size < 0) {
        error_report("bcm63268: could not load '%s'",
                     machine->kernel_filename);
        exit(1);
    }
    cmdline = g_strdup(machine->kernel_cmdline);
    if (machine->initrd_filename) {
        hwaddr initrd = QEMU_ALIGN_UP(cpu_mips_kseg0_to_phys(NULL, high),
                                      64 * KiB);
        long isize = load_image_targphys(machine->initrd_filename, initrd,
                                         machine->ram_size - 4 * KiB -
                                         initrd);

        if (isize < 0) {
            error_report("bcm63268: could not load '%s'",
                         machine->initrd_filename);
            exit(1);
        }
        g_free(cmdline);
        cmdline = g_strdup_printf("%s rd_start=0x%" HWADDR_PRIx
                                  " rd_size=%ld", machine->kernel_cmdline,
                                  0x80000000 | initrd, isize);
    }
    *argv = bcm63268_argv(machine, cmdline);
    return entry;
}


/*
 * The two forwarding processors. Each is a MIPS 4KE of its own, with its
 * memories and a queue manager (DQM) it shares with the host, in a block the
 * host sees twice, at 0x10800000 over UBUS and at 0x10c00000 over the SMI
 * bus, and the core at 0xe0000000 in its own space:
 *
 *   +0x1000   control registers: mailboxes, interrupts, the two DDR
 *             translators, the core's reset
 *   +0x2000   the DQM's MIB counters
 *   +0x4000   QSM, 64 KiB
 *   +0x20000  PSM, 24 KiB; the core also reaches it at physical 0x2000
 *
 * Under the PSM, at physical 0, the core keeps its data scratchpad, where
 * its stack and its variables are; an instruction fetch there is not the
 * scratchpad's but the bus's, so the exception vectors the core takes at
 * 0x80000180 come from the firmware image, which the first translator shows
 * at 0 as well as at the boot address.
 *
 * The driver holds the core in reset, points the translators at the firmware
 * it has put in DDR, writes the mailbox and releases the core through
 * PERF + 0x2c. The firmware's first instruction writes 0x00c0ffee to the
 * mailbox; what the host then waits on is a DQM queue the firmware sets up.
 */
#define BCM_FAP_NUM         2
#define BCM_FAP_UBUS        0x10800000
#define BCM_FAP_SMI         0x10c00000
#define BCM_FAP_STEP        0x200000
#define BCM_FAP_4KE_BLOCK   0xe0000000
#define BCM_FAP_BLOCK_SZ    0x26000
#define BCM_FAP_REGS        0x1000
#define BCM_FAP_REGS_SZ     0x3000
#define BCM_FAP_QSM         0x4000
#define BCM_FAP_QSM_SZ      (64 * KiB)
#define BCM_FAP_PSM         0x20000
#define BCM_FAP_PSM_SZ      (24 * KiB)
#define BCM_FAP_4KE_PSM     0x2000      /* the PSM port wired to the core */
#define BCM_FAP_DSPRAM_SZ   (8 * KiB)   /* the core's data scratchpad */
#define BCM_FAP_4KE_DSPRAM  0xe0100000  /* where the core alone reaches it */
#define BCM_FAP_CONFIG_DSP  (1 << 23)   /* Config: a data scratchpad is there */
#define BCM_FAP_PRID        0x0001916c  /* 4KEp R2 */
#define BCM_FAP_CPU         MIPS_CPU_TYPE_NAME("4KEm")
#define BCM_FAP_HZ          200000000
#define BCM_FAP_RESET       0x2c        /* in PERF: bit 24 + n frees a core */
#define BCM_FAP_RESET_BIT   24

/* control registers, from the block's +0x1000 */
#define FAP_IRQ_4KE_MASK    0x00
#define FAP_IRQ_4KE_STS     0x04
#define FAP_IRQ_MIPS_MASK   0x08
#define FAP_IRQ_MIPS_STS    0x0c
#define FAP_GP_MASK         0x10
#define FAP_GP_STS          0x14
#define FAP_MBOX_IN         0x28        /* the 4KE writes, the host reads */
#define FAP_MBOX_OUT        0x2c        /* the host writes, the 4KE reads */
#define FAP_XLAT            0x6c        /* 2 x { mask, 4KE base, host base } */
#define FAP_XLAT_SZ         24
#define FAP_SOFT_RESETS     0x8c
#define FAP_DQM             0x800
#define FAP_DQM_NE_4KE_MSK  (FAP_DQM + 0x10)
#define FAP_DQM_NE_MIPS_MSK (FAP_DQM + 0x14)
#define FAP_DQM_NE_IRQ_STS  (FAP_DQM + 0x18)
#define FAP_DQM_NE_STS      (FAP_DQM + 0x20)
#define FAP_DQM_QCTRL       0xa00       /* 32 x { size, cfgA, cfgB, sts } */
#define FAP_DQM_QDATA       0xc00       /* 32 x 4 words */

#define FAP_GP_MBOX_IN      (1 << 2)    /* in gp_status: the 4KE wrote */
#define FAP_GP_MBOX_OUT     (1 << 3)    /* in gp_status: the host wrote */
#define FAP_IRQ_DQM         (1 << 3)
#define FAP_IRQ_MBOX_IN     (1 << 4)
#define FAP_IRQ_MBOX_OUT    (1 << 5)

#define FAP_DQM_QUEUES      32
#define FAP_DQM_DEPTH       512

typedef struct {
    uint32_t tok[FAP_DQM_DEPTH][4];
    uint32_t in[4], out[4];
    uint32_t head, tail, count;
} BcmDqmQueue;

typedef struct {
    MIPSCPU *cpu;
    int idx;
    MemoryRegion space;             /* what the core sees */
    MemoryRegion sys;               /* the host's map, under everything */
    MemoryRegion block, regs, qsm, psm, dspram;
    MemoryRegion host[2], blk_4ke, psm_4ke;
    MemoryRegion xlat[2];
    bool xlat_on[2];
    bool running;
    uint32_t reg[BCM_FAP_REGS_SZ / 4];
    BcmDqmQueue q[FAP_DQM_QUEUES];
} BcmFap;

static BcmFap *bcm_faps[BCM_FAP_NUM];

static unsigned bcm_fap_dqm_words(BcmFap *f, int q)
{
    /* token size, the queue's size register bits 1:0, in words */
    return (f->reg[(FAP_DQM_QCTRL + q * 16) / 4] & 3) + 1;
}

static unsigned bcm_fap_dqm_depth(BcmFap *f, int q)
{
    /* number of tokens, the queue's cfgB bits 29:16; 0 until it is set up */
    uint32_t cfgb = f->reg[(FAP_DQM_QCTRL + q * 16 + 8) / 4];

    return MIN((cfgb >> 16) & 0x3fff, FAP_DQM_DEPTH);
}

/* the queues that hold a token */
static uint32_t bcm_fap_dqm_not_empty(BcmFap *f)
{
    uint32_t sts = 0;
    int q;

    for (q = 0; q < FAP_DQM_QUEUES; q++) {
        if (f->q[q].count) {
            sts |= 1u << q;
        }
    }
    return sts;
}

static void bcm_fap_irq(BcmFap *f)
{
    uint32_t gp = f->reg[FAP_GP_STS / 4];
    uint32_t ne = f->reg[FAP_DQM_NE_IRQ_STS / 4];
    uint32_t to_4ke = 0, to_host = 0;

    if (gp & FAP_GP_MBOX_OUT) {
        to_4ke |= FAP_IRQ_MBOX_OUT;
    }
    if (gp & FAP_GP_MBOX_IN) {
        to_host |= FAP_IRQ_MBOX_IN;
    }
    if (ne & f->reg[FAP_DQM_NE_4KE_MSK / 4]) {
        to_4ke |= FAP_IRQ_DQM;
    }
    if (ne & f->reg[FAP_DQM_NE_MIPS_MSK / 4]) {
        to_host |= FAP_IRQ_DQM;
    }
    f->reg[FAP_IRQ_4KE_STS / 4] = to_4ke;
    f->reg[FAP_IRQ_MIPS_STS / 4] = to_host;

    if (f->cpu) {
        qemu_set_irq(f->cpu->env.irq[2],
                     !!(to_4ke & f->reg[FAP_IRQ_4KE_MASK / 4]));
    }
}

static void bcm_fap_dqm_push(BcmFap *f, int q, unsigned word, uint32_t val)
{
    BcmDqmQueue *dq = &f->q[q];
    unsigned words = bcm_fap_dqm_words(f, q);

    dq->in[word] = val;
    if (word + 1 < words) {
        return;
    }
    if (dq->count >= bcm_fap_dqm_depth(f, q)) {
        return;                     /* no space: the token is dropped */
    }
    memcpy(dq->tok[dq->tail], dq->in, sizeof(dq->in));
    dq->tail = (dq->tail + 1) % FAP_DQM_DEPTH;
    dq->count++;
    f->reg[FAP_DQM_NE_IRQ_STS / 4] |= 1u << q;
    bcm_fap_irq(f);
}

static uint32_t bcm_fap_dqm_pop(BcmFap *f, int q, unsigned word)
{
    BcmDqmQueue *dq = &f->q[q];
    unsigned words = bcm_fap_dqm_words(f, q);
    uint32_t val;

    if (word == 0) {
        if (!dq->count) {
            memset(dq->out, 0, sizeof(dq->out));
        } else {
            memcpy(dq->out, dq->tok[dq->head], sizeof(dq->out));
        }
    }
    val = dq->out[word];
    if (word + 1 >= words && dq->count) {
        dq->head = (dq->head + 1) % FAP_DQM_DEPTH;
        dq->count--;
    }
    return val;
}

static void bcm_fap_xlat(BcmFap *f, int w)
{
    uint32_t *r = &f->reg[(FAP_XLAT + w * 12) / 4];
    uint32_t mask = r[0] & 0x1fffffff;      /* bits 31 and 29 are ignored */
    uint32_t from = r[1] & mask;
    uint32_t to = r[2] & mask;
    uint64_t size = (uint64_t)(~mask & 0x1fffffff) + 1;

    memory_region_transaction_begin();
    if (f->xlat_on[w]) {
        memory_region_del_subregion(&f->space, &f->xlat[w]);
        f->xlat_on[w] = false;
    }
    if (mask) {
        memory_region_set_size(&f->xlat[w], size);
        memory_region_set_alias_offset(&f->xlat[w], to);
        memory_region_add_subregion_overlap(&f->space, from, &f->xlat[w], 1);
        f->xlat_on[w] = true;
    }
    memory_region_transaction_commit();
}

static uint64_t bcm_fap_read(void *opaque, hwaddr off, unsigned size)
{
    BcmFap *f = opaque;

    if (off >= FAP_DQM_QDATA && off < FAP_DQM_QDATA + FAP_DQM_QUEUES * 16) {
        hwaddr o = off - FAP_DQM_QDATA;
        return bcm_fap_dqm_pop(f, o / 16, (o % 16) / 4);
    }
    if (off == FAP_DQM_NE_STS) {
        return bcm_fap_dqm_not_empty(f);
    }
    if (off >= FAP_DQM_QCTRL && off < FAP_DQM_QCTRL + FAP_DQM_QUEUES * 16 &&
        (off & 0xc) == 0xc) {
        /* sts: the token space left in the queue */
        int q = (off - FAP_DQM_QCTRL) / 16;

        return bcm_fap_dqm_depth(f, q) - MIN(f->q[q].count,
                                             bcm_fap_dqm_depth(f, q));
    }
    return f->reg[off >> 2];
}

static void bcm_fap_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    BcmFap *f = opaque;

    if (off >= FAP_DQM_QDATA && off < FAP_DQM_QDATA + FAP_DQM_QUEUES * 16) {
        hwaddr o = off - FAP_DQM_QDATA;

        bcm_fap_dqm_push(f, o / 16, (o % 16) / 4, val);
        return;
    }
    if (off >= FAP_XLAT && off < FAP_XLAT + FAP_XLAT_SZ) {
        f->reg[off >> 2] = val;
        bcm_fap_xlat(f, (off - FAP_XLAT) / 12);
        return;
    }
    switch (off) {
    case FAP_GP_STS:                        /* write one to clear */
        f->reg[off >> 2] &= ~(uint32_t)val;
        bcm_fap_irq(f);
        return;
    case FAP_DQM_NE_IRQ_STS:
        f->reg[off >> 2] &= ~(uint32_t)val;
        bcm_fap_irq(f);
        return;
    case FAP_MBOX_IN:
        f->reg[off >> 2] = val;
        f->reg[FAP_GP_STS / 4] |= FAP_GP_MBOX_IN;
        bcm_fap_irq(f);
        return;
    case FAP_MBOX_OUT:
        f->reg[off >> 2] = val;
        f->reg[FAP_GP_STS / 4] |= FAP_GP_MBOX_OUT;
        bcm_fap_irq(f);
        return;
    case FAP_IRQ_4KE_STS:
    case FAP_IRQ_MIPS_STS:
    case FAP_DQM_NE_STS:
        return;                 /* they follow gp_status and the queues */
    }
    f->reg[off >> 2] = val;
    bcm_fap_irq(f);
}

static const MemoryRegionOps bcm_fap_ops = {
    .read = bcm_fap_read,
    .write = bcm_fap_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void bcm_fap_cpu_reset(void *opaque)
{
    BcmFap *f = opaque;
    CPUState *cs = CPU(f->cpu);
    CPUMIPSState *env = &f->cpu->env;

    cpu_reset(cs);
    /*
     * The 4KE has a fixed mapping MMU: kseg2 and kseg3 reach the physical
     * address they name, which is where its own block is, and useg the
     * address plus 1 GiB. QEMU takes every segment from SegCtl whatever the
     * MMU, so say it there: PA 6 and 7 for kseg2 and kseg3, 2 and 3 for
     * useg, none of them mapped.
     */
    env->CP0_SegCtl0 = (0x0c00u << 16) | 0x0e00u;
    env->CP0_SegCtl2 = (0x0400u << 16) | 0x0600u;
    env->CP0_PRid = BCM_FAP_PRID;
    /*
     * The firmware puts its stack in the data scratchpad and looks for it in
     * Config: without the bit it leaves the stack pointer at 0 and takes an
     * address error on its first push. It then maps the scratchpad at 0 with
     * the ErrCtl.SPR tag write (mips-4ke-dspram.patch).
     */
    env->CP0_Config0 |= BCM_FAP_CONFIG_DSP;
    cs->halted = 1;
    f->running = false;
}

static void bcm_fap_run(BcmFap *f, bool run)
{
    CPUState *cs = CPU(f->cpu);

    if (run == f->running) {
        return;
    }
    f->running = run;
    if (run) {
        cs->halted = 0;
        cpu_resume(cs);
    } else {
        cs->halted = 1;
    }
    qemu_cpu_kick(cs);
}

/* PERF + 0x2c: bit 24 + n holds processor n out of reset */
static uint64_t bcm_fap_reset_read(void *opaque, hwaddr off, unsigned size)
{
    return *(uint32_t *)opaque;
}

static void bcm_fap_reset_write(void *opaque, hwaddr off, uint64_t val,
                                unsigned size)
{
    int i;

    *(uint32_t *)opaque = val;
    for (i = 0; i < BCM_FAP_NUM; i++) {
        if (bcm_faps[i]) {
            bcm_fap_run(bcm_faps[i], !!(val & (1u << (BCM_FAP_RESET_BIT + i))));
        }
    }
}

static const MemoryRegionOps bcm_fap_reset_ops = {
    .read = bcm_fap_reset_read,
    .write = bcm_fap_reset_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void bcm_fap_init(MemoryRegion *sysmem, MachineState *machine)
{
    MemoryRegion *rst = g_new0(MemoryRegion, 1);
    int i;

    if (machine->smp.max_cpus < BCM_FAP_NUM + 1) {
        warn_report("bcm63268: -smp %d leaves no room for the forwarding "
                    "processors", machine->smp.max_cpus);
        return;
    }

    for (i = 0; i < BCM_FAP_NUM; i++) {
        BcmFap *f = g_new0(BcmFap, 1);
        g_autofree char *name = g_strdup_printf("bcm63268.fap%d", i);
        hwaddr ubus = BCM_FAP_UBUS + i * BCM_FAP_STEP;
        hwaddr smi = BCM_FAP_SMI + i * BCM_FAP_STEP;
        DeviceState *cpu;
        Clock *clk;
        int w;

        f->idx = i;
        bcm_faps[i] = f;

        memory_region_init(&f->block, NULL, name, BCM_FAP_BLOCK_SZ);
        memory_region_init_io(&f->regs, NULL, &bcm_fap_ops, f, name,
                              BCM_FAP_REGS_SZ);
        memory_region_add_subregion(&f->block, BCM_FAP_REGS, &f->regs);
        memory_region_init_ram(&f->qsm, NULL,
                               g_strdup_printf("%s.qsm", name),
                               BCM_FAP_QSM_SZ, &error_fatal);
        memory_region_add_subregion(&f->block, BCM_FAP_QSM, &f->qsm);
        memory_region_init_ram(&f->psm, NULL,
                               g_strdup_printf("%s.psm", name),
                               BCM_FAP_PSM_SZ, &error_fatal);
        memory_region_add_subregion(&f->block, BCM_FAP_PSM, &f->psm);

        /* the host reaches the block over UBUS and over the SMI bus */
        memory_region_init_alias(&f->host[0], NULL, name, &f->block, 0,
                                 BCM_FAP_BLOCK_SZ);
        memory_region_add_subregion_overlap(sysmem, ubus, &f->host[0], 2);
        memory_region_init_alias(&f->host[1], NULL, name, &f->block, 0,
                                 BCM_FAP_BLOCK_SZ);
        memory_region_add_subregion_overlap(sysmem, smi, &f->host[1], 2);

        /* what the core sees: the host's map, its block, its PSM port */
        memory_region_init(&f->space, NULL, name, UINT64_MAX);
        memory_region_init_alias(&f->sys, NULL, name, sysmem, 0, UINT64_MAX);
        memory_region_add_subregion_overlap(&f->space, 0, &f->sys, 0);
        memory_region_init_alias(&f->blk_4ke, NULL, name, &f->block, 0,
                                 BCM_FAP_BLOCK_SZ);
        memory_region_add_subregion_overlap(&f->space, BCM_FAP_4KE_BLOCK,
                                            &f->blk_4ke, 2);
        memory_region_init_alias(&f->psm_4ke, NULL, name, &f->psm, 0,
                                 BCM_FAP_PSM_SZ);
        memory_region_add_subregion_overlap(&f->space, BCM_FAP_4KE_PSM,
                                            &f->psm_4ke, 2);
        memory_region_init_ram(&f->dspram, NULL,
                               g_strdup_printf("%s.dspram", name),
                               BCM_FAP_DSPRAM_SZ, &error_fatal);
        memory_region_add_subregion(&f->space, BCM_FAP_4KE_DSPRAM, &f->dspram);
        for (w = 0; w < 2; w++) {
            memory_region_init_alias(&f->xlat[w], NULL, name, sysmem, 0,
                                     BCM_FAP_BLOCK_SZ);
        }

        clk = clock_new(OBJECT(machine), name);
        clock_set_hz(clk, BCM_FAP_HZ);
        cpu = DEVICE(object_new(BCM_FAP_CPU));
        object_property_set_link(OBJECT(cpu), "memory", OBJECT(&f->space),
                                 &error_abort);
        qdev_connect_clock_in(cpu, "clk-in", clk);
        qdev_realize(cpu, NULL, &error_abort);
        f->cpu = MIPS_CPU(cpu);
        f->cpu->spram_size = BCM_FAP_DSPRAM_SZ;
        f->cpu->spram_mem = BCM_FAP_4KE_DSPRAM;
        cpu_mips_irq_init_cpu(f->cpu);
        cpu_mips_clock_init(f->cpu);
        qemu_register_reset(bcm_fap_cpu_reset, f);
    }

    memory_region_init_io(rst, NULL, &bcm_fap_reset_ops, g_new0(uint32_t, 1),
                          "bcm63268.fap-reset", 4);
    memory_region_add_subregion_overlap(sysmem, BCM_PERIPH_BASE + BCM_FAP_RESET,
                                        rst, 3);
}

static void bcm63268_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    Clock *cpuclk;
    MIPSCPU *cpu;
    BcmBoot *boot;
    DeviceState *intc, *uart, *pcie;

    if (machine->ram_size != 128 * MiB && machine->ram_size != 256 * MiB) {
        error_report("bcm63268: the board has 128 MiB of RAM "
                     "(use 256 MiB to let the on-flash nandloader size it)");
        exit(1);
    }

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, BCM_CPU_HZ);
    cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk);
    cpu_mips_irq_init_cpu(cpu);
    cpu_mips_clock_init(cpu);

    memory_region_add_subregion(sysmem, 0, machine->ram);
    /*
     * Sizing aperture the nandloader probes through useg (see the reset code).
     * It writes 0xffffffff at each power-of-two offset and watches offset 0 for
     * the alias that marks the wrap, i.e. the size. Back it with a region of
     * its own, apart from physical 0 so the probe never hits loader code, and
     * alias it every 256 MiB across useg's physical span so the probe reads the
     * 256 MiB wrap instead of a bus error off the end.
     */
    MemoryRegion *probe = g_new(MemoryRegion, 1);
    memory_region_init_ram(probe, NULL, "bcm63268.dram-probe", 256 * MiB,
                           &error_fatal);
    for (hwaddr a = 0x40000000; a < 0x80000000; a += 256 * MiB) {
        MemoryRegion *al = g_new(MemoryRegion, 1);
        memory_region_init_alias(al, NULL, "bcm63268.dram-probe.alias", probe,
                                 0, 256 * MiB);
        memory_region_add_subregion(sysmem, a, al);
    }

    create_unimplemented_device("bcm63268.periph", BCM_PERIPH_BASE,
                                16 * MiB);
    /* Boot/NAND/SPI register space the first-stage nandloader and CFE poke
     * (e.g. 0x1fa00000); read back 0 so they don't take a bus error. Only
     * needed to run the on-flash bootloaders, not to boot a -kernel ELF. */
    create_unimplemented_device("bcm63268.boot-regs", 0x1a000000,
                                0x06000000);
    bcm63268_periph(bcm_regs(sysmem, "bcm63268.regs", BCM_PERIPH_BASE,
                             64 * KiB, 0));
    bcm_nand_init(sysmem, cpu);
    bcm_fap_init(sysmem, machine);
    bcm_io(sysmem, &bcm_nand_intr_ops, NULL, "bcm63268.nand-intr",
           BCM_PERIPH_BASE + BCM_NAND_INTR, 4);
    bcm_io(sysmem, &bcm_iudma_ops, g_new0(BcmIudma, 1),
           "bcm63268.iudma", BCM_IUDMA_BASE, 0x1000);
    bcm_io(sysmem, &bcm_ring_osc_ops, g_new0(uint32_t, 2),
           "bcm63268.ring-osc", BCM_RING_OSC, 8);
    bcm_regs(sysmem, "bcm63268.cbr", BCM_CBR, 64 * KiB, 0);
    bcm_regs(sysmem, "bcm63268.cbr-tp", BCM_CBR + 0x10000, 64 * KiB, 0);

    intc = qdev_new(TYPE_BCM63268_INTC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(intc), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, BCM_PERF_IRQ,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(intc), 0), 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(intc), 0, cpu->env.irq[2]);
    sysbus_connect_irq(SYS_BUS_DEVICE(intc), 1, cpu->env.irq[3]);

    uart = qdev_new(TYPE_BCM63XX_UART);
    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    qdev_prop_set_bit(uart, "big-endian", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, BCM_UART0,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0), 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_UART));

    bcm63268_usb(sysmem, intc);

    pcie = qdev_new(TYPE_BCM63268_PCIE_HOST);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(pcie), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, BCM_PCIE_REGS,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(pcie), 0), 1);
    memory_region_add_subregion_overlap(sysmem, BCM63268_PCIE_WINDOW_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(pcie), 1), 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(pcie), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_PCIE_RC));

    boot = g_new0(BcmBoot, 1);
    boot->cpu = cpu;
    boot->entry = bcm63268_load(machine, &boot->argv);
    boot->probe = cpu_mips_kseg0_to_phys(NULL, boot->entry) == 0;
    qemu_register_reset(bcm63268_cpu_reset, boot);
}

static void bcm63268_machine_init(MachineClass *mc)
{
    mc->desc = "Broadcom BCM63268, the Netgear D6220's kernel";
    mc->init = bcm63268_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("4KEcR1");
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "bcm63268.ddr";
    /* the main CPU and the two forwarding processors */
    mc->default_cpus = BCM_FAP_NUM + 1;
    mc->min_cpus = 1;
    mc->max_cpus = BCM_FAP_NUM + 1;
}

DEFINE_MACHINE("bcm63268", bcm63268_machine_init)
