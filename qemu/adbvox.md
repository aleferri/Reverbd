# ADB/OpenRG on bcm63268

An ADB/Fastweb gateway, board id `963168VX` (`963168_ADBVOX25`): a BCM63268
running OpenRG with Linux 2.6.21.5 SMP. It reuses the `bcm63268` machine
(`d6220.md`), modelled for the D6220's 3.4 kernel; same SoC, so the UART,
timer, PERF/MISC and intc match, and the PLL/BPCM registers answer the
2.6.21 BSP as well. It boots either from the dump alone, through the
gateway's own loaders, or with the kernel handed to the machine.

## From a NAND dump

    adbvox/extract.py DUMP out

The OpenRG UBI volume holds two images, a gzipped kernel and the root
after it; the last is the one the gateway boots. extract.py writes that
image's `out/vmlinux.bin` and `out/mainfs.cramfs`, plus `out/nand.bin`
(the first NAND block, NVRAM at 0x580, board id `963168VX`), and prints
the root's offset and size inside the volume:

    image 1 of 2: kernel at 0x01F40F4F, root at 0x024C531F,15138816

Then

    adbvox/mkelf.py out/vmlinux.bin out/vmlinux.elf 0x80010000 0x803d0000

wraps the kernel as an ELF for the machine's `load_elf()`. It is linked at
0x80010000 but starts at its `kernel_entry` well inside, 0x803d0000 here
and 0x801f3000 for the RGLoader in the flash's JFFS2; there is data, not
code, at the link address.

## Running

    QEMU=.../qemu-system-mips \
        adbvox/run.sh out/vmlinux.elf DUMP 0x024C531F,15138816

The dump goes in as the flash (`$BCM_NAND`), and the kernel reads its root
from it the way it does on the gateway: UBI attaches, the root's offset
and size become the `mainfs` partition inside the OpenRG volume and
`/rdinit` mounts it from `/dev/mtdblock6`. There is no `-initrd`.

The machine leaves RGLoader's seal in a3, without which this kernel keeps
to the command line in its own text and `-append` never reaches it, nor
does `maxcpus=1`, which it needs: TP1 is woken by a software interrupt the
one modelled CPU does not have, and `__cpu_up()` waits for it without a
timeout.

What runs then is the gateway's own userspace: `/rdinit` and the Jungo and
Broadcom modules it loads, klog, pppoa and pppos, BPM, ingress QoS, and
OpenRG's `one_module` with the operator's licence key. The FAP driver
leaves its firmware in DDR, points a forwarding processor's address
translators at it and releases the core, and the firmware answers on the
mailbox and brings its queues up; the Ethernet driver then gets its
buffer descriptors out of the PSM and both channels come up. The switch,
`wl`, the ATM and DSL drivers, the voice stack and IPsec load after it,
the UBIFS volumes mount and the network interfaces are configured.

Userspace then stays up: the bridges and VLAN interfaces, the switch API,
the ATM/PTM driver, and the operator's own VSAF framework, which loads its
units one after another, `apps_mng`, `access_ctrl`, `wifi_qoe_mng`,
`tr_plugin`, `message_bus` and the MQTT broker it starts as `mosquitto`.
It runs until VSAF's watchdog kills SAF, the voice stack having answered
no keepalive: the voice module's `insmod` oopses the kernel on the way up,
waking a thread its DSP never started, and `wl` finds no card unless one
is given on `bus=pcie0`.

## The forwarding processors

Each FAP is a 4KE of its own, modelled in `bcm63268.c`: the block the
host sees over UBUS and over the SMI bus, QSM and PSM, the control
registers (mailboxes, interrupts, the two DDR address translators, the
soft resets) and the DQM, the 32 hardware queues the two sides pass
tokens through.

The core's data scratchpad is the one thing the machine cannot keep to
itself. The firmware maps it at 0 with the ErrCtl.SPR tag write and puts
its stack there, while an instruction fetch at the same addresses is the
bus's and reaches the firmware image, which the low translator shows at 0
as well as at the boot address: that is where the exception vectors it
takes at 0x80000180 come from. QEMU has no scratchpad, so
`mips-4ke-dspram.patch` gives the MIPS core one the board sizes and
places, and the TLB fill sends data to it and leaves the fetch alone.
Without it the firmware runs until the first interrupt and then takes a
reserved instruction on the 0xdeadbeef it wrote over its own vectors.

## The kernel

Linux 2.6.21.5 #1 SMP, its OpenRG userspace a built-in initramfs skeleton
whose `/bin`, `/lib` and `/etc` are symlinks into `/mnt/mainfs`, the cramfs
root.

## From the real CFE

The dump alone boots the gateway the way it boots itself, with nothing
taken out of it first. The chip's ROM copies the NAND's first block to RAM
and runs it; the machine does that with `load_elf()`, and serves the dump
as the flash, both through the NAND controller and in the window at
0x18000000:

    adbvox/bootline.py DUMP nand-boot.bin d=1 s=0
    QEMU=.../qemu-system-mips adbvox/cfe.sh nand-boot.bin RUN

`cfe.sh` cuts the first block out of the dump, wraps it at 0x80000000
(`mkelf.py`) and runs it with `$BCM_NAND` set to the dump. The gateway's
own boot line is `d=0 s=1`: a boot delay of 0 is the CFE prompt that waits
forever, and silent serial keeps CFE and the kernel off the console, so
`bootline.py` turns both around for a run that boots and prints.

What runs is then the firmware, in its own order:

- the first-stage nandloader in block 0: cache and DRAM init, its sizing
  and relocation, and the cferam file read out of the JFFS2 that starts at
  block 1. Its marks are on the console, `JELO` to `NAN5`.
- cferam, `CFE version 1.0.38-114.185 for BCM963268`: the board's NVRAM and
  switch, the boot line, the countdown. `vmlinux.lz` comes out of the same
  JFFS2, LZMA-decompressed to 0x80010000 and started at 0x801f3000.
- that image is not the gateway's kernel but Jungo's `RGLoader
  5.4.8.1.160.12.39`, a Linux of its own with a 1.2 MiB cramfs built in at
  0x20a000. It finds the system in the UBI volume (`MainFS in 'OpenRG' mtd
  device`), uncompresses the kernel from it and boots that.
- `Linux version 2.6.21.5 #1 SMP`, the kernel `extract.py` pulls out of the
  UBI volume, on its console: `963168VX prom init`, the CPU revision, the
  memory map, its command line, the caches and the TLB handlers.

It stops there, in `__cpu_up()`, waiting for TP1 to answer in
`cpu_callin_map`: the machine has one CPU, and nothing on this path passes
the `maxcpus=1` that `run.sh` gives the same kernel. ESC at RGLoader's
`Press ESC to enter BOOT MENU mode` reaches an `OpenRG boot>` shell
(`help`) which boots, reads and writes the flash and the configuration,
and is where a command line would have to come from.

For this boot the machine holds the NAND controller's geometry and ECC
registers (the part's 128 KiB blocks and 2 KiB pages, Hamming ECC) and
synthesises the spare the data-only dump has not got, the JFFS2 cleanmarker
CFE reads back after every block included (`bcm63268.c`).

## Open

- The machine is the D6220's: the 2.6.21 kernel's clock/PLL waits are not
  confirmed against its BPCM model.
- The FAP's own DMA engine and its DMA status register are not modelled,
  so the firmware's result-FIFO waits fall through on nothing. The queues
  carry tokens, which is as far as the Ethernet path has been taken.
- The voice DSP is not modelled; its module oopses the kernel and the
  voice stack never answers, which is what VSAF's watchdog ends on.
- Interface teardown can hang on a netdevice whose count never falls.
- From the real CFE the boot ends in `__cpu_up()`: TP1 is not modelled
  and the command line that would say `maxcpus=1` is RGLoader's, not CFE's,
  so the chain cannot be told to skip it from outside.
- The NAND controller reads, programs and erases, but its spare area is
  synthesised: the cleanmarker CFE wants and erased bytes everywhere else.
  What the gateway writes to a spare is dropped, and what it programs is
  kept in memory, not in the dump.
