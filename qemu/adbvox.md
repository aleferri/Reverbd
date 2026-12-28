# ADB/OpenRG on bcm63268

An ADB/Fastweb gateway, board id `963168VX` (`963168_ADBVOX25`): a BCM63268
running OpenRG with Linux 2.6.21.5 SMP. It reuses the `bcm63268` machine
(`d6220.md`), modelled for the D6220's 3.4 kernel; same SoC, so the UART,
timer, PERF/MISC and intc match. The PLL/BPCM registers answer what the
D6220's kernel waits on, so the 2.6.21 BSP may stall elsewhere: that is the
first thing to read off the console.

## From a NAND dump

    adbvox/extract.py DUMP out

writes `out/vmlinux.bin` (the kernel, gunzipped from the OpenRG UBI
volume's image), `out/nand.bin` (the first NAND block, NVRAM at 0x580,
board id `963168VX`) and `out/mainfs.cramfs` (the OpenRG root). Then

    adbvox/mkelf.py out/vmlinux.bin out/vmlinux.elf

wraps the kernel as an ELF at 0x80010000 for the machine's `load_elf()`.
The absolute refs in the image (a `j` to 0x80016f08, a ref to 0x803a9480)
place the link address there, ~3.8 MiB of kernel before the initramfs.

## Running

    QEMU=.../qemu-system-mips \
        adbvox/run.sh out/vmlinux.elf out/nand.bin out/mainfs.cramfs

The cramfs goes in as the ramdisk root; the kernel's own cramfs driver
reads the Broadcom cramfs-LZMA blocks, which host tools do not. Without the
cramfs the boot stops where the real root would mount. `maxcpus=1`: the
second thread is woken by a software interrupt the one modelled CPU does
not have.

## The kernel

Linux 2.6.21.5 #1 SMP, its OpenRG userspace a built-in initramfs skeleton
whose `/bin`, `/lib` and `/etc` are symlinks into `/mnt/mainfs`, the cramfs
root.

## Open

- The machine is the D6220's: the 2.6.21 kernel's clock/PLL waits are not
  confirmed against its BPCM model.
- OpenRG's init brings up hardware (switch, FAP, NAND) the machine does not
  model; `init=/bin/sh` reaches a shell past it.
