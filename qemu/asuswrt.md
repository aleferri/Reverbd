# The RT-AC56U's own firmware on the bcm4708 board

ASUSWRT 3.0.0.4.382_51641 for the RT-AC56U, unmodified but for its command
line and nvram: its kernel (2.6.36.4brcmarm) and its `wl` 6.37.14.126
(r561982) on the `bcm4708` machine of `northstar.md`, the virtual 43217 behind
PCIe 0. It is the router's own driver for the chip, the one ASUS ships, as
the D6220 host is the D6220's.

Sources read: the RT-AC56U GPL tree as asuswrt-merlin has it,
`release/src-rt-6.x.4708/linux/linux-2.6.36/arch/arm/plat-brcm/nvram_linux.c`
and `release/src-rt-6.x.4708/shared/bcmutils.c`.

## Where it is

- The kernel boots on the machine as DD-WRT's does: the CPU, the clocks,
  the UART; `PCIE1 link=1`, the 43217 at 0001:01:00.0, BAR0
  0x08000000-0x08003fff. NAND and serial flash find no device.
- `insmod emf igs dpsta wl`: the attach makes `eth0`, `Broadcom BCMa8db
  802.11 Wireless Controller 6.37.14.126 (r561982)`.
- `ap 1`, `chanspec 5l`, `up`, `ssid`, `bss up`: on 0x1807, ucode
  0x38b0083 (907.131) in the virtual chip, 38 beacons in 10 s.

## The firmware

`RT-AC56U_3.0.0.4_382_51641-g46d2311.trx` (md5
b32190074e2133b8f6d779f3d6c779ef): a TRX of the kernel, LZMA, and a
squashfs root. `trx.py` takes them apart into `Image` and `rootfs/`.

The kernel's command line is built in (`root=/dev/mtdblock2 ...`) and it
takes no ATAGs from QEMU, so `-initrd` is not seen. `kernel.py` writes
`initrd=0x02000000,0x00800000 ... rdinit=/init` over it, and `run.sh`
loads the initramfs at 32 MB with QEMU's `loader` device.

## Nvram

`early_nvram_init()` takes the nvram from `ram_nvram_buf` when it holds a
header with a good CRC, before any flash (`Sourcing NVRAM from ram`), as
DD-WRT's kernel does: `kernel.py` writes it there with
`../northstar/nvram-image.py`. The symbol is at 0xc0029000 in this build
(`/proc/kallsyms`; `_text` 0xc0008000). With no flash the kernel registers
no `/dev/nvram`: what `wl` reads is what the image has.

Beyond the chip's `0:` variables and `devpath0`, `boardrev` and `boardtype`,
`wl.ko`'s module init dereferences two variables it does not find:
`wl_ifnames` and `wl0_igs`. They were found by a breakpoint on the kernel's
`nvram_get` (0xc004db78), logging the names asked for from the module's
addresses.

## The initramfs

`initramfs.sh` takes from the root the firmware's busybox, `wl`,
`epi_ttcp` (Broadcom's ttcp, the TCP sink on port 5001), the uClibc
libraries they need, and `emf.ko`, `igs.ko`, `dpsta.ko`, which `wl.ko`
depends on. `init` marks its steps on BAR0 0x3f00 + 4 * N as
`northstar/init.c` does.

## Running it

    # QEMU with the board: README.md
    export QEMU=.../qemu-system-arm
    asuswrt/trx.py RT-AC56U_3.0.0.4_382_51641-g46d2311.trx OUT
    asuswrt/kernel.py OUT ac56u c0029000 bcmutils.c nvram.txt \
        boardrev=0x1100 boardtype=0x0646 devpath0=pci/1/1 \
        0:macaddr=02:00:00:43:21:01 wl_ifnames=eth0 wl0_igs=0
    asuswrt/initramfs.sh OUT CHANSPEC=5l WAIT=10
    northstar/wmt2mmiotrace.py attach-spinq-2g6l-40.bin.gz 0x08000000 0x4000 > attach.mmiotrace
    asuswrt/run.sh OUT/uImage.ac56u OUT/initramfs.gz RUN attach.mmiotrace \
        --bus ../reverbd/chips/bcm43217-rev0/bus.txt

`nvram.txt` is the RT-AC56U's in the traces. The capture is of `wl`
7.14.164.18's attach: it answers what the models leave.
