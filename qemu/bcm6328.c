/*
 * Broadcom BCM6328 board, enough of it for the Technicolor TG582n's kernel
 * (linux-2.6.30, firmware 8.4.4.J) to boot from its flash and drive a board
 * on its PCIe port.
 *
 * The CPU is TP0 of the BMIPS4350 as a MIPS32 R1 with its PRId; kseg3 is
 * unmapped onto 0x00000000-0x1fffffff (SegCtl), as the BMIPS leaves its
 * CBR at 0xff400000. The interrupt controller, the timers, the HS SPI
 * controller with its flash, the switch and its MAC, the UART and the
 * PCIe host are models; the peripherals' other registers are a page that reads back
 * what was written, with the values the kernel's clock and memory code
 * reads; the rest of the peripheral space reads 0 (unimplemented-device).
 * The SPI flash's read window at 0x18000000 is its array, which the image
 * fills (-device loader).
 *
 * With -kernel the kernel is loaded from its ELF and started as the Thomson
 * bootloader starts it: a0 argc, a1 argv, a word of -append each, which the
 * kernel adds to its own command line (memsize=, the RAM's size, among
 * them), and the bootloader's parameters, "name=value" strings ending in an
 * empty one, behind the word "BLPM" at 0x0000fff8 and their address at
 * 0x0000fffc (the machine's blparams, space-separated).
 *
 * Without it the CPU starts at its reset vector and the bootloader in the
 * flash runs: the flash answers at 0x1fc00000 as well as in its window, the
 * CBR answers where the BMIPS leaves it at reset as well as where the
 * bootloader moves it, and the DRAM wraps, which is how the bootloader
 * sizes it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include "hw/boards.h"
#include "hw/char/bcm63xx_uart.h"
#include "hw/clock.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "elf.h"
#include "hw/mips/mips.h"
#include "hw/misc/unimp.h"
#include "hw/net/bcm63xx_enetsw.h"
#include "hw/net/mii.h"
#include "hw/pci-host/bcm63268_pcie.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "net/net.h"
#include "sysemu/reset.h"
#include "sysemu/runstate.h"
#include "sysemu/sysemu.h"
#include "exec/address-spaces.h"
#include "cpu.h"

#define BCM_PERIPH_BASE     0x10000000
#define BCM_PERF_IRQ        0x10000020
#define BCM_TIMER           0x10000040
#define BCM_GPIO_DATA       0x1000008c  /* lines 31:0 */
#define BCM_UART0           0x10000100
#define BCM_HSSPI           0x10001000
#define BCM_MISC            0x10001800
#define BCM_EHCI            0x10002500
#define BCM_OHCI            0x10002600
#define BCM_USB_WINDOW_SZ   0x100
#define BCM_MEMC            0x10003000
#define BCM_ENETSW_DMA      0x1000d800
#define BCM_ENETSW_CHAN     0x1000da00
#define BCM_ENETSW_SRAM     0x1000dc00
#define BCM_SWITCH          0x10e00000
#define BCM_PCIE_REGS       0x10e40000
#define BCM_PCIE_WINDOW     0x10f00000
#define BCM_PCIE_WINDOW_SZ  0x00100000
#define BCM_FLASH_WINDOW    0x18000000
#define BCM_FLASH_BOOT      0x1fc00000
#define BCM_FLASH_BOOT_SZ   0x00400000
#define BCM_BOOT_CBR        0x1fa00000
#define BCM_CBR             0x1f400000
/* the memory controller's decode, up to the peripherals */
#define BCM_DRAM_DECODE     0x10000000
#define BCM_BLPM            0x0000fff8

#define BMIPS4350_PRID      0x0002a075
#define BCM6328_REV_ID      (0x6328 << 16 | 0xb0)
/* MISC_STRAP_BUS: the MIPS PLL's divider, 7 (320 MHz) */
#define BCM_STRAP_PLL       (7 << 7)
/* the strap's boot select: the serial flash, not the NAND */
#define BCM_STRAP_SERIAL    (1 << 18)
#define BCM_CPU_HZ          320000000

/* Internal interrupts, the kernel's numbers less INTERNAL_ISR_TABLE_OFFSET */
#define BCM_IRQ_UART        28
#define BCM_IRQ_PCIE_RC     23
/* USB host: kernel irq 49/50 (BCM_6328_{OHCI0,EHCI0}_IRQ), intc line irq - 8 */
#define BCM_IRQ_OHCI        41
#define BCM_IRQ_EHCI        42
/* The switch MAC's IUDMA: a line to each of the first two channel pairs */
#define BCM_IRQ_ENETSW_RX0  32
#define BCM_IRQ_ENETSW_RX1  33
#define BCM_IRQ_ENETSW_TX0  34
#define BCM_IRQ_ENETSW_TX1  35
/* the channel the switch's IMP port delivers a received frame to */
#define BCM_ENETSW_RX_CHAN  0
/* the switch port the backend is the cable of: the one the firmware uses */
#define BCM_ENETSW_PORT     3
#define BCM_IRQS            64

/*
 * nmon's button table (dipsw_read()), each low while pressed; linux_appl
 * turns the WLAN on or off with /dev/nmon/button/wifi_pair, 2 s down for
 * off, and starts WPS with wifi_ext
 */
#define BCM_GPIO_WLAN       15
#define BCM_GPIO_RESET      23
#define BCM_GPIO_WPS        24
#define BCM_PRESS_MS        500

#define TYPE_BCM6328_INTC "bcm6328-intc"
OBJECT_DECLARE_SIMPLE_TYPE(Bcm6328IntcState, BCM6328_INTC)

/*
 * PERF IrqControl[0..1] at 0x20 and 0x30: IrqMask and IrqStatus, 64 bits
 * each, high word first. Output n is IrqControl[n] pending.
 */
struct Bcm6328IntcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out[2];
    uint64_t status;
    uint64_t mask[2];
};

static void bcm6328_intc_update(Bcm6328IntcState *s)
{
    int n;

    for (n = 0; n < 2; n++) {
        qemu_set_irq(s->out[n], (s->status & s->mask[n]) != 0);
    }
}

static void bcm6328_intc_set_irq(void *opaque, int irq, int level)
{
    Bcm6328IntcState *s = opaque;

    s->status = deposit64(s->status, irq, 1, level != 0);
    bcm6328_intc_update(s);
}

static uint64_t bcm6328_intc_read(void *opaque, hwaddr off, unsigned size)
{
    Bcm6328IntcState *s = opaque;
    uint64_t v = off % 0x10 < 8 ? s->mask[off / 0x10] : s->status;

    return off & 4 ? (uint32_t)v : v >> 32;
}

static void bcm6328_intc_write(void *opaque, hwaddr off, uint64_t val,
                               unsigned size)
{
    Bcm6328IntcState *s = opaque;
    uint64_t *mask = &s->mask[off / 0x10];

    if (off % 0x10 >= 8) {
        return;
    }
    *mask = deposit64(*mask, off & 4 ? 0 : 32, 32, val);
    bcm6328_intc_update(s);
}

static const MemoryRegionOps bcm6328_intc_ops = {
    .read = bcm6328_intc_read,
    .write = bcm6328_intc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void bcm6328_intc_init(Object *obj)
{
    Bcm6328IntcState *s = BCM6328_INTC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    int n;

    memory_region_init_io(&s->iomem, obj, &bcm6328_intc_ops, s,
                          TYPE_BCM6328_INTC, 0x20);
    sysbus_init_mmio(sbd, &s->iomem);
    for (n = 0; n < 2; n++) {
        sysbus_init_irq(sbd, &s->out[n]);
    }
    qdev_init_gpio_in(DEVICE(obj), bcm6328_intc_set_irq, BCM_IRQS);
}

static const TypeInfo bcm6328_intc_info = {
    .name = TYPE_BCM6328_INTC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Bcm6328IntcState),
    .instance_init = bcm6328_intc_init,
};

static void bcm6328_register_types(void)
{
    type_register_static(&bcm6328_intc_info);
}

type_init(bcm6328_register_types)

/*
 * PERF timers 0-2 at 0x10000040: TimerCtl (0x04 + 4n) enables (bit 31) a
 * count of the 50 MHz peripheral clock up to its limit (bits 29:0), read in
 * TimerCnt (0x10 + 4n) from the virtual clock. The kernel's tick sets the
 * CP0 count from timer 1's every time (3.2 counts a tick), so the count
 * must move. The timers' interrupts are not modelled: unmasking one is
 * logged. Bit 0 of SoftReset (0x28) resets the chip.
 */
#define TIMER_MASK          0x02
#define TIMER_CTL(n)        (0x04 + 4 * (n))
#define TIMER_CNT(n)        (0x10 + 4 * (n))
#define TIMER_SOFT_RESET    0x28
#define TIMER_EN            (1u << 31)
#define TIMER_LIMIT         0x3fffffff
#define TIMER_HZ            50000000

typedef struct BcmTimers {
    uint32_t regs[0x2c / 4];
    int64_t start[3];
} BcmTimers;

static uint32_t bcm_timer_count(BcmTimers *s, int n)
{
    uint32_t ctl = s->regs[TIMER_CTL(n) / 4];
    uint64_t ticks;

    if (!(ctl & TIMER_EN)) {
        return 0;
    }
    ticks = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->start[n],
                     TIMER_HZ, NANOSECONDS_PER_SECOND);
    return ticks % ((uint64_t)(ctl & TIMER_LIMIT) + 1);
}

static uint64_t bcm_timer_read(void *opaque, hwaddr off, unsigned size)
{
    BcmTimers *s = opaque;
    uint32_t word = s->regs[off / 4];

    if (off >= TIMER_CNT(0) && off < TIMER_CNT(3)) {
        word = bcm_timer_count(s, (off - TIMER_CNT(0)) / 4);
    }
    return extract32(word, (4 - size - (off & 3)) * 8, size * 8);
}

static void bcm_timer_write(void *opaque, hwaddr off, uint64_t val,
                            unsigned size)
{
    BcmTimers *s = opaque;
    uint32_t *reg = &s->regs[off / 4];
    uint32_t old = *reg;

    *reg = deposit32(*reg, (4 - size - (off & 3)) * 8, size * 8, val);
    if ((off & ~3) == TIMER_SOFT_RESET && (*reg & 1)) {
        *reg = 0;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else if (off >= TIMER_CTL(0) && off < TIMER_CTL(3)) {
        int n = (off - TIMER_CTL(0)) / 4;

        bool restart = !(old & TIMER_EN) ||
                       (*reg & TIMER_LIMIT) != (old & TIMER_LIMIT);

        if ((*reg & TIMER_EN) && restart) {
            s->start[n] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
    } else if ((off & ~3) == 0 && extract32(*reg, 8, 8)) {
        qemu_log_mask(LOG_UNIMP, "bcm6328: timer interrupts 0x%x unmasked\n",
                      extract32(*reg, 8, 8));
    }
}

static const MemoryRegionOps bcm_timer_ops = {
    .read = bcm_timer_read,
    .write = bcm_timer_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * The HS SPI controller with the SPI flash on its chip select 0, as the
 * kernel's spiflash.c drives it through bcmHsSpi.c: a transfer is the
 * 16-bit opcode word at the head of ping-pong 0's FIFO (0x200), the bytes
 * after it, and the profile's prepend count (mode control bits 26:24); it
 * runs when the command register's start bit is written and is over before
 * the status is read. READ sends the prepend bytes and reads its length
 * into the FIFO from its head; WRITE sends its length; READ_WRITE sends and
 * reads at once. The flash is a Macronix MX25L6405D (C2 20 17, 64 KiB
 * sectors), its array the read window's memory.
 */
#define HSSPI_PING0_CMD     0x080
#define HSSPI_PROFILE_MODE  0x108
#define HSSPI_FIFO          0x200
#define HSSPI_FIFO_SIZE     0x200
#define HSSPI_OP_READ_WRITE 1
#define HSSPI_OP_WRITE      2
#define HSSPI_OP_READ       3

#define FLASH_SIZE          (8 * MiB)
#define FLASH_SR_WIP        0x01
#define FLASH_SR_WEL        0x02

typedef struct BcmHsSpi {
    uint8_t *flash;
    uint32_t regs[0x200 / 4];
    uint8_t fifo[HSSPI_FIFO_SIZE];
    uint8_t sr;
} BcmHsSpi;

static uint32_t bcm_flash_addr(const uint8_t *cmd)
{
    return (cmd[1] << 16 | cmd[2] << 8 | cmd[3]) % FLASH_SIZE;
}

/*
 * One chip select: OUT the bytes sent, IN the bytes clocked back after
 * them (READ) or at the same time (READ_WRITE, in may be out)
 */
static void bcm_flash_xfer(BcmHsSpi *s, const uint8_t *out, unsigned nout,
                           uint8_t *in, unsigned nin)
{
    static const uint8_t jedec[] = { 0xc2, 0x20, 0x17 };
    static const uint8_t rems[] = { 0xc2, 0x16 };
    uint8_t cmd[5] = {};
    uint32_t addr, i;
    unsigned head = MIN(nout, sizeof(cmd));
    const uint8_t *src = NULL;
    unsigned nsrc = 0, skip = 0;

    memcpy(cmd, out, head);
    if (!nout) {
        return;
    }
    switch (cmd[0]) {
    case 0x03:
    case 0x0b:
        addr = bcm_flash_addr(cmd);
        skip = cmd[0] == 0x03 ? 4 : 5;
        for (i = 0; i < nin; i++) {
            uint32_t pos = i + (in == out ? 0 : nout);

            in[i] = pos < skip ? 0xff :
                s->flash[(addr + pos - skip) % FLASH_SIZE];
        }
        return;
    case 0x05:
        src = &s->sr;
        nsrc = 1;
        skip = 1;
        break;
    case 0x9f:
        src = jedec;
        nsrc = sizeof(jedec);
        skip = 1;
        break;
    case 0x90:
        src = rems;
        nsrc = sizeof(rems);
        skip = 4;
        break;
    case 0x06:
        s->sr |= FLASH_SR_WEL;
        break;
    case 0x04:
        s->sr &= ~FLASH_SR_WEL;
        break;
    case 0x02:
        if (s->sr & FLASH_SR_WEL && nout > 4) {
            addr = bcm_flash_addr(cmd);
            for (i = 4; i < nout; i++) {
                uint32_t a = (addr & ~0xff) | ((addr + i - 4) & 0xff);

                s->flash[a] &= out[i];
            }
        }
        s->sr &= ~FLASH_SR_WEL;
        break;
    case 0x20:
    case 0xd8:
        if (s->sr & FLASH_SR_WEL && nout >= 4) {
            uint32_t size = cmd[0] == 0x20 ? 4 * KiB : 64 * KiB;

            memset(s->flash + (bcm_flash_addr(cmd) & ~(size - 1)), 0xff,
                   size);
        }
        s->sr &= ~FLASH_SR_WEL;
        break;
    case 0x60:
    case 0xc7:
        if (s->sr & FLASH_SR_WEL) {
            memset(s->flash, 0xff, FLASH_SIZE);
        }
        s->sr &= ~FLASH_SR_WEL;
        break;
    }
    for (i = 0; i < nin; i++) {
        uint32_t pos = i + (in == out ? 0 : nout);

        in[i] = pos >= skip && pos - skip < nsrc ? src[pos - skip] : 0xff;
    }
}

static void bcm_hsspi_start(BcmHsSpi *s, uint32_t cmd)
{
    unsigned profile = extract32(cmd, 8, 3);
    uint32_t mode = s->regs[(HSSPI_PROFILE_MODE + profile * 0x20) / 4];
    unsigned prepend = extract32(mode, 24, 3);
    uint16_t op = lduw_be_p(s->fifo);
    unsigned len = op & 0x7ff;
    uint8_t buf[HSSPI_FIFO_SIZE];

    switch (op >> 13) {
    case HSSPI_OP_READ:
        memcpy(buf, s->fifo + 2, prepend);
        bcm_flash_xfer(s, buf, prepend, s->fifo, MIN(len, HSSPI_FIFO_SIZE));
        break;
    case HSSPI_OP_WRITE:
        len = MIN(len, HSSPI_FIFO_SIZE - 2);
        memcpy(buf, s->fifo + 2, len);
        bcm_flash_xfer(s, buf, len, NULL, 0);
        break;
    case HSSPI_OP_READ_WRITE:
        len = MIN(len, HSSPI_FIFO_SIZE - 2);
        memcpy(buf, s->fifo + 2, len);
        bcm_flash_xfer(s, buf, len, buf, len);
        memcpy(s->fifo, buf, len);
        break;
    }
}

static uint64_t bcm_hsspi_read(void *opaque, hwaddr off, unsigned size)
{
    BcmHsSpi *s = opaque;

    if (off >= HSSPI_FIFO && off < HSSPI_FIFO + HSSPI_FIFO_SIZE) {
        return ldn_be_p(s->fifo + off - HSSPI_FIFO, size);
    }
    if (off >= sizeof(s->regs)) {
        return 0;
    }
    return extract32(s->regs[off / 4], (4 - size - (off & 3)) * 8,
                     size * 8);
}

static void bcm_hsspi_write(void *opaque, hwaddr off, uint64_t val,
                            unsigned size)
{
    BcmHsSpi *s = opaque;
    uint32_t *reg;

    if (off >= HSSPI_FIFO && off < HSSPI_FIFO + HSSPI_FIFO_SIZE) {
        stn_be_p(s->fifo + off - HSSPI_FIFO, size, val);
        return;
    }
    if (off >= sizeof(s->regs)) {
        return;
    }
    reg = &s->regs[off / 4];
    *reg = deposit32(*reg, (4 - size - (off & 3)) * 8, size * 8, val);
    if ((off & ~3) == HSSPI_PING0_CMD && (*reg & 1)) {
        *reg &= ~1;
        bcm_hsspi_start(s, *reg);
    }
}

static const MemoryRegionOps bcm_hsspi_ops = {
    .read = bcm_hsspi_read,
    .write = bcm_hsspi_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

#define TYPE_BCM6328_MACHINE MACHINE_TYPE_NAME("bcm6328")
OBJECT_DECLARE_SIMPLE_TYPE(Bcm6328MachineState, BCM6328_MACHINE)

struct Bcm6328MachineState {
    MachineState parent_obj;

    char *blparams;
    char *press;
};

typedef struct BcmBoot {
    MIPSCPU *cpu;
    uint32_t entry;
    uint32_t argc;
    uint32_t argv;
} BcmBoot;

static void bcm6328_cpu_reset(void *opaque)
{
    BcmBoot *boot = opaque;
    CPUMIPSState *env = &boot->cpu->env;

    cpu_reset(CPU(boot->cpu));
    env->CP0_PRid = BMIPS4350_PRID;
    /* kseg3 unmapped, physical 0 */
    env->CP0_SegCtl0 &= ~0xffffULL;
    if (!boot->entry) {
        /* the flash's bootloader: the CPU starts at its reset vector */
        return;
    }
    env->active_tc.PC = (int32_t)boot->entry;
    env->active_tc.gpr[4] = boot->argc;
    env->active_tc.gpr[5] = (int32_t)(0x80000000 | boot->argv);
}

static MemoryRegion *bcm_ram(MemoryRegion *sysmem, const char *name,
                             hwaddr base, uint64_t size, int prio)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion_overlap(sysmem, base, mr, prio);
    return mr;
}

static void *bcm_regs(MemoryRegion *sysmem, const char *name, hwaddr base,
                      uint64_t size, int prio)
{
    return memory_region_get_ram_ptr(bcm_ram(sysmem, name, base, size, prio));
}

/*
 * The boot flash answers at the CPU's reset vector as well as in its
 * window: the bootloader's first three instructions run there and jump into
 * the window, where the rest of it runs.
 */
static void bcm_flash_boot(MemoryRegion *sysmem, MemoryRegion *flash)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_alias(mr, NULL, "bcm6328.flash-boot", flash, 0,
                             BCM_FLASH_BOOT_SZ);
    memory_region_add_subregion_overlap(sysmem, BCM_FLASH_BOOT, mr, 1);
}

/*
 * The DRAM answers across the controller's decode, wrapping every ram_size.
 * The bootloader's memory configurations are a table of four, each with its
 * CSEND; it takes the first whose size it can confirm, by writing at every
 * power of two from 256 bytes up to half that size and watching address 0
 * for the wrap that says the part is smaller. Without the wrap it would
 * take the largest, 256 MiB, whatever the machine has.
 */
static void bcm_dram_wrap(MemoryRegion *sysmem, MemoryRegion *ram)
{
    uint64_t size = memory_region_size(ram);
    hwaddr at;

    for (at = size; at + size <= BCM_DRAM_DECODE; at += size) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);

        memory_region_init_alias(mr, NULL, "bcm6328.ddr-wrap", ram, 0, size);
        memory_region_add_subregion(sysmem, at, mr);
    }
}

typedef struct BcmButton {
    void *data;
    uint32_t line;
    QEMUTimer *timer;
    bool pressed;
} BcmButton;

static void bcm_button_tick(void *opaque)
{
    BcmButton *b = opaque;
    uint32_t v = ldl_be_p(b->data);

    b->pressed = !b->pressed;
    stl_be_p(b->data, b->pressed ? v & ~b->line : v | b->line);
    if (b->pressed) {
        timer_mod(b->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            BCM_PRESS_MS);
    }
}

/* The buttons' lines, released; press is "LINE@SECONDS" of virtual time */
static void bcm6328_buttons(void *data, const char *press)
{
    unsigned line, seconds;
    BcmButton *b;

    stl_be_p(data, 1u << BCM_GPIO_WLAN | 1u << BCM_GPIO_RESET |
                   1u << BCM_GPIO_WPS);
    if (!press) {
        return;
    }
    if (sscanf(press, "%u@%u", &line, &seconds) != 2 || line > 31) {
        error_report("press: LINE@SECONDS, not '%s'", press);
        exit(1);
    }
    b = g_new0(BcmButton, 1);
    b->data = data;
    b->line = 1u << line;
    b->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, bcm_button_tick, b);
    timer_mod(b->timer, seconds * 1000LL);
}

static void bcm6328_periph(void *page, uint64_t ram_size, const char *press)
{
    bcm6328_buttons(page + (BCM_GPIO_DATA - BCM_PERIPH_BASE), press);
    stl_be_p(page + 0x0000, BCM6328_REV_ID);
    stl_be_p(page + (BCM_MISC - BCM_PERIPH_BASE) + 0x240,
             BCM_STRAP_PLL | BCM_STRAP_SERIAL);
    /*
     * The OTP's bit 9 says TP1 is fused off, as it is on the gateway: its
     * bootloader prints "Multicore disable" and its kernel comes up SMP=0.
     * Clear, a CFE's boot ROM starts TP1 through CP0 22 sel 2 and waits on
     * CP0 31 for it
     */
    stl_be_p(page + 0x062c, 1 << 9);
    /* CSEND: the RAM's end in 16 MiB */
    stl_be_p(page + (BCM_MEMC - BCM_PERIPH_BASE) + 0x08, ram_size >> 24);
}

/*
 * The integrated switch's registers, page << 8 | register, as memory but
 * for the model ID (page 2, 0x30), the BCM5397's that nmon's b97e_init()
 * wants, and the MDIO master: a command at 0xb0, read (bit 30) or write
 * (bit 31) of PHY bits 29:25, register 24:20, data 15:0, the data read at
 * 0xb4. Every PHY is an internal EPHY (0362:5e80); the port with a cable
 * has its link up and its autonegotiation over, which is what the
 * firmware's switch driver polls for (BMSR, then ANAR and ANLPAR, on PHYs
 * 1 to 4, the four EPHYs of ports 0 to 3). The
 * ARL and VLAN tables' commands (page 5: 0x00, 0x08, 0x18, the search at
 * 0x30, 0x60) are done as soon as they start (bit 7), with nothing found.
 */
#define SW_MODEL_ID         0x0230
#define SW_MDIO_CMD         0x00b0
#define SW_MDIO_DATA        0x00b4
#define SW_SIZE             0x10000
#define SW_START            0x80
#define SW_SEARCH_VALID     0x01
/* the EPHY of the port the network backend is the cable of */
#define SW_PHY_LAN          (BCM_ENETSW_PORT + 1)

static bool bcm_switch_command(hwaddr off)
{
    switch (off) {
    case 0x0500:
    case 0x0508:
    case 0x0518:
    case 0x0530:
    case 0x0560:
        return true;
    }
    return false;
}

typedef struct BcmSwitch {
    uint8_t regs[SW_SIZE];
    uint16_t phy[32][32];
} BcmSwitch;

static void bcm_switch_mdio(BcmSwitch *s, uint32_t cmd)
{
    uint16_t *reg = &s->phy[extract32(cmd, 25, 5)][extract32(cmd, 20, 5)];

    if (cmd & (1u << 31)) {
        *reg = cmd;
        if (reg == &s->phy[extract32(cmd, 25, 5)][MII_BMCR]) {
            *reg &= ~MII_BMCR_RESET;
        }
    } else if (cmd & (1u << 30)) {
        stw_be_p(s->regs + SW_MDIO_DATA, *reg);
    }
}

static uint64_t bcm_switch_read(void *opaque, hwaddr off, unsigned size)
{
    BcmSwitch *s = opaque;

    return ldn_be_p(s->regs + off, size);
}

static void bcm_switch_write(void *opaque, hwaddr off, uint64_t val,
                             unsigned size)
{
    BcmSwitch *s = opaque;

    stn_be_p(s->regs + off, size, val);
    if (off == SW_MDIO_CMD && size == 4) {
        bcm_switch_mdio(s, val);
    } else if (size == 1 && bcm_switch_command(off)) {
        s->regs[off] &= ~(SW_START | (off == 0x0530 ? SW_SEARCH_VALID : 0));
    }
}

static const MemoryRegionOps bcm_switch_ops = {
    .read = bcm_switch_read,
    .write = bcm_switch_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static BcmSwitch *bcm_switch_new(bool link)
{
    BcmSwitch *s = g_new0(BcmSwitch, 1);
    int n;

    s->regs[SW_MODEL_ID] = 0x97;
    for (n = 0; n < 32; n++) {
        s->phy[n][MII_BMCR] = MII_BMCR_AUTOEN | MII_BMCR_SPEED100 |
                              MII_BMCR_FD;
        s->phy[n][MII_BMSR] = MII_BMSR_100TX_FD | MII_BMSR_100TX_HD |
                              MII_BMSR_10T_FD | MII_BMSR_10T_HD |
                              MII_BMSR_MFPS | MII_BMSR_AUTONEG |
                              MII_BMSR_EXTCAP;
        s->phy[n][MII_PHYID1] = 0x0362;
        s->phy[n][MII_PHYID2] = 0x5e80;
        s->phy[n][MII_ANAR] = 0x01e1;
    }
    if (link) {
        uint16_t *phy = s->phy[SW_PHY_LAN];

        phy[MII_BMSR] |= MII_BMSR_LINK_ST | MII_BMSR_AN_COMP;
        phy[MII_ANLPAR] = MII_ANLPAR_TXFD | MII_ANLPAR_TX |
                          MII_ANLPAR_10FD | MII_ANLPAR_10 |
                          MII_ANLPAR_CSMACD;
    }
    return s;
}

/*
 * argv[0] "vmlinux", then a word of the command line each, at the top of
 * RAM: the kernel looks for "memsize=" at the start of a word
 */
static uint32_t bcm6328_argv(MachineState *machine, uint32_t *argc)
{
    uint32_t argv = machine->ram_size - 4 * KiB;
    uint8_t buf[4 * KiB] = {};
    g_auto(GStrv) words = g_strsplit(machine->kernel_cmdline, " ", -1);
    size_t pos = 256;
    uint32_t n = 0;
    int i;

    for (i = -1; i < 0 || words[i]; i++) {
        const char *w = i < 0 ? "vmlinux" : words[i];
        size_t len = strlen(w) + 1;

        if (len == 1) {
            continue;
        }
        if (n == 64 || pos + len > sizeof(buf)) {
            error_report("bcm6328: command line too long");
            exit(1);
        }
        stl_be_p(buf + 4 * n++, 0x80000000 | (argv + pos));
        memcpy(buf + pos, w, len);
        pos += len;
    }
    rom_add_blob_fixed("bcm6328.argv", buf, sizeof(buf), argv);
    *argc = n;
    return argv;
}

/* The bootloader's parameters below its "BLPM" word */
static void bcm6328_blparams(const char *params)
{
    uint8_t buf[4 * KiB] = {};
    g_auto(GStrv) words = g_strsplit(params ? params : "", " ", -1);
    size_t pos = 0;
    int i;

    for (i = 0; words[i]; i++) {
        size_t len = strlen(words[i]);

        if (!len) {
            continue;
        }
        if (pos + len + 2 > sizeof(buf) - 8) {
            error_report("bcm6328: blparams too long");
            exit(1);
        }
        memcpy(buf + pos, words[i], len);
        pos += len + 1;
    }
    stl_be_p(buf + sizeof(buf) - 8, 0x424c504d);
    stl_be_p(buf + sizeof(buf) - 4,
             0x80000000 | (BCM_BLPM + 8 - sizeof(buf)));
    rom_add_blob_fixed("bcm6328.blparams", buf, sizeof(buf),
                       BCM_BLPM + 8 - sizeof(buf));
}

static uint32_t bcm6328_load(MachineState *machine)
{
    uint64_t entry;
    long size;

    if (!machine->kernel_filename) {
        return 0;
    }
    size = load_elf(machine->kernel_filename, NULL, cpu_mips_kseg0_to_phys,
                    NULL, &entry, NULL, NULL, NULL, 1, EM_MIPS, 1, 0);
    if (size < 0) {
        error_report("bcm6328: could not load '%s'",
                     machine->kernel_filename);
        exit(1);
    }
    return entry;
}

/*
 * The on-chip USB 2.0 host: an EHCI at 0x10002500 and an OHCI at
 * 0x10002600, standard controllers the firmware's ehci-hcd and ohci-hcd
 * drive (as the on-chip PCI functions 0000:00:0a.0 and 0000:00:09.0, whose
 * BARs the kernel pins to these addresses). USBH_PRIV at 0x10002700 stays
 * in the peripheral read-back page, which the host's init only writes.
 *
 * The TG582n is big-endian and the firmware accesses the host controllers
 * big-endian (what the USBH_PRIV swap bits set up on the hardware), but
 * QEMU's EHCI and OHCI model their registers little-endian. Each controller
 * is reached through a big-endian bridge that forwards every access to the
 * controller's own address space at the matching little-endian width, so
 * register values are presented in the CPU's order and not byte-swapped.
 * The bridge window is 0x100, so the EHCI's 4 KiB region does not shadow the
 * OHCI or USBH_PRIV. A usb-storage device given on the command line
 * enumerates on the EHCI at high speed.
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

static void bcm6328_usb(MemoryRegion *sysmem, DeviceState *intc)
{
    DeviceState *ehci, *ohci;

    ehci = qdev_new("bcm63xx-ehci");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ehci), &error_fatal);
    bcm_usb_bridge(sysmem, BCM_EHCI, ehci, "bcm6328.ehci");
    sysbus_connect_irq(SYS_BUS_DEVICE(ehci), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_EHCI));

    ohci = qdev_new("sysbus-ohci");
    qdev_prop_set_uint32(ohci, "num-ports", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ohci), &error_fatal);
    bcm_usb_bridge(sysmem, BCM_OHCI, ohci, "bcm6328.ohci");
    sysbus_connect_irq(SYS_BUS_DEVICE(ohci), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_OHCI));
}

/*
 * The switch's MAC, the IUDMA at 0x1000d800 whose three register files the
 * peripheral page would otherwise swallow. Its channels come in pairs, one
 * receiving and one transmitting, and the BCM6328 has a line for each of
 * the first two pairs; the firmware sets up all eight, takes what comes in
 * on the first channel and sends on the fourth and the eighth.
 */
static void bcm6328_enetsw(MemoryRegion *sysmem, DeviceState *intc)
{
    static const hwaddr base[] = { BCM_ENETSW_DMA, BCM_ENETSW_CHAN,
                                   BCM_ENETSW_SRAM };
    static const int line[] = { BCM_IRQ_ENETSW_RX0, BCM_IRQ_ENETSW_TX0,
                                BCM_IRQ_ENETSW_RX1, BCM_IRQ_ENETSW_TX1 };
    DeviceState *enetsw = qdev_new(TYPE_BCM63XX_ENETSW);
    SysBusDevice *sbd = SYS_BUS_DEVICE(enetsw);
    int n;

    qdev_prop_set_uint32(enetsw, "rx-chan", BCM_ENETSW_RX_CHAN);
    qdev_prop_set_uint32(enetsw, "port", BCM_ENETSW_PORT);
    if (nd_table[0].used) {
        qemu_check_nic_model(&nd_table[0], TYPE_BCM63XX_ENETSW);
        qdev_set_nic_properties(enetsw, &nd_table[0]);
    }
    sysbus_realize_and_unref(sbd, &error_fatal);
    for (n = 0; n < ARRAY_SIZE(base); n++) {
        memory_region_add_subregion_overlap(sysmem, base[n],
                                            sysbus_mmio_get_region(sbd, n), 1);
    }
    for (n = 0; n < ARRAY_SIZE(line); n++) {
        sysbus_connect_irq(sbd, n, qdev_get_gpio_in(intc, line[n]));
    }
}

static void bcm6328_init(MachineState *machine)
{
    Bcm6328MachineState *bms = BCM6328_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    Clock *cpuclk;
    MIPSCPU *cpu;
    BcmBoot *boot;
    DeviceState *intc, *uart, *pcie;
    MemoryRegion *hsspi_mr, *timers_mr, *switch_mr, *flash;
    BcmHsSpi *hsspi;

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, BCM_CPU_HZ);
    cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk);
    cpu_mips_irq_init_cpu(cpu);
    cpu_mips_clock_init(cpu);

    memory_region_add_subregion(sysmem, 0, machine->ram);
    bcm_dram_wrap(sysmem, machine->ram);

    create_unimplemented_device("bcm6328.periph", BCM_PERIPH_BASE,
                                16 * MiB);
    bcm6328_periph(bcm_regs(sysmem, "bcm6328.regs", BCM_PERIPH_BASE,
                            64 * KiB, 0), machine->ram_size, bms->press);
    hsspi = g_new0(BcmHsSpi, 1);
    flash = bcm_ram(sysmem, "bcm6328.flash-window", BCM_FLASH_WINDOW,
                    FLASH_SIZE, 0);
    hsspi->flash = memory_region_get_ram_ptr(flash);
    bcm_flash_boot(sysmem, flash);
    hsspi_mr = g_new(MemoryRegion, 1);
    memory_region_init_io(hsspi_mr, NULL, &bcm_hsspi_ops, hsspi,
                          "bcm6328.hsspi", BCM_MISC - BCM_HSSPI);
    memory_region_add_subregion_overlap(sysmem, BCM_HSSPI, hsspi_mr, 1);
    /*
     * The CBR where the BMIPS leaves it at reset: the bootloader reads and
     * writes it there before it moves the CBR to 0xff400000
     */
    bcm_regs(sysmem, "bcm6328.boot-cbr", BCM_BOOT_CBR, 64 * KiB, 0);
    bcm_regs(sysmem, "bcm6328.cbr", BCM_CBR, 64 * KiB, 0);
    /*
     * The second CBR page: the kernel's BcmPwrMngt (linux_appl's power
     * manager) waits on the clock divider's state, bits 22:16 of 0x40, for
     * one of its settled values; 0x40 is the undivided clock
     */
    stl_be_p(bcm_regs(sysmem, "bcm6328.cbr-tp", BCM_CBR + 0x10000, 64 * KiB, 0)
             + 0x40, 0x40 << 16);
    switch_mr = g_new(MemoryRegion, 1);
    memory_region_init_io(switch_mr, NULL, &bcm_switch_ops,
                          bcm_switch_new(nd_table[0].used),
                          "bcm6328.switch", SW_SIZE);
    memory_region_add_subregion_overlap(sysmem, BCM_SWITCH, switch_mr, 1);
    timers_mr = g_new(MemoryRegion, 1);
    memory_region_init_io(timers_mr, NULL, &bcm_timer_ops,
                          g_new0(BcmTimers, 1), "bcm6328.timers", 0x2c);
    memory_region_add_subregion_overlap(sysmem, BCM_TIMER, timers_mr, 1);

    intc = qdev_new(TYPE_BCM6328_INTC);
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

    pcie = qdev_new(TYPE_BCM63268_PCIE_HOST);
    qdev_prop_set_uint32(pcie, "window-base", BCM_PCIE_WINDOW);
    qdev_prop_set_uint32(pcie, "window-size", BCM_PCIE_WINDOW_SZ);
    /* neither the kernel nor nmon sets it: the bootloader leaves it so */
    qdev_prop_set_bit(pcie, "bar0-swap", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(pcie), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, BCM_PCIE_REGS,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(pcie), 0), 1);
    memory_region_add_subregion_overlap(sysmem, BCM_PCIE_WINDOW,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(pcie), 1), 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(pcie), 0,
                       qdev_get_gpio_in(intc, BCM_IRQ_PCIE_RC));

    bcm6328_usb(sysmem, intc);
    bcm6328_enetsw(sysmem, intc);

    boot = g_new0(BcmBoot, 1);
    boot->cpu = cpu;
    boot->entry = bcm6328_load(machine);
    if (boot->entry) {
        boot->argv = bcm6328_argv(machine, &boot->argc);
        bcm6328_blparams(bms->blparams);
    }
    qemu_register_reset(bcm6328_cpu_reset, boot);
}

static char *bcm6328_get_blparams(Object *obj, Error **errp)
{
    return g_strdup(BCM6328_MACHINE(obj)->blparams);
}

static void bcm6328_set_blparams(Object *obj, const char *value, Error **errp)
{
    Bcm6328MachineState *bms = BCM6328_MACHINE(obj);

    g_free(bms->blparams);
    bms->blparams = g_strdup(value);
}

static char *bcm6328_get_press(Object *obj, Error **errp)
{
    return g_strdup(BCM6328_MACHINE(obj)->press);
}

static void bcm6328_set_press(Object *obj, const char *value, Error **errp)
{
    Bcm6328MachineState *bms = BCM6328_MACHINE(obj);

    g_free(bms->press);
    bms->press = g_strdup(value);
}

static void bcm6328_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Broadcom BCM6328, the Technicolor TG582n's kernel";
    mc->init = bcm6328_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("4KEcR1");
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "bcm6328.ddr";
    object_class_property_add_str(oc, "blparams", bcm6328_get_blparams,
                                  bcm6328_set_blparams);
    object_class_property_set_description(oc, "blparams",
        "The bootloader's parameters, name=value, space-separated");
    object_class_property_add_str(oc, "press", bcm6328_get_press,
                                  bcm6328_set_press);
    object_class_property_set_description(oc, "press",
        "A button's GPIO line and when it is pressed, LINE@SECONDS");
}

static const TypeInfo bcm6328_machine_info = {
    .name = TYPE_BCM6328_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Bcm6328MachineState),
    .class_init = bcm6328_class_init,
};

static void bcm6328_machine_register_types(void)
{
    type_register_static(&bcm6328_machine_info);
}

type_init(bcm6328_machine_register_types)
