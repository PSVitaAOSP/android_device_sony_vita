# PlayStation Vita bare-metal Android bootloader

Derived from xerpi's [vita-baremetal-linux-loader](https://github.com/xerpi/vita-baremetal-linux-loader)
(imported unmodified in the first commit that touches this directory).

It runs as the payload of `vita-baremetal-loader` in Android
mode (the BMLD00001 VPK), which passes it the handoff (`src/handoff.h`) at
payload + 1 MiB: the card that holds ux0 (Sony's memory card or an SD card in
the game card slot), the extents of `ux0:data/android/emmc.img` (or of the files
`emmc.parts` lists, chained into the same disk) and `ux0:data/android/sdcard`,
Sony's firmware for the codec processor, the VIP and the Wi-Fi/Bluetooth module, and
the contents of `cmdline.txt` from the same directory. It then:

1. on the DevKit, mirrors the display on the HDMI port: IFTU1 scales the
   same framebuffer to 1280x720 for DSI1 and the ADV7533 bridge
   (`src/hdmi_mirror.c`), and `sony,hdmi-mirror` (the scaler steps) in the
   display node hands the running head to `vita-display`, which drives it
   as its HDMI CRTC on the kernel's adv7511 bridge, on and off with the
   port's hot plug;
2. turns on the Wi-Fi/BT module's clock and SceSdif2's 1.8 V I/O select,
   raises the clocks to PSVshell's limits (ARM 500, GPU 222, bus 222, GPU
   crossbar 166 MHz) and brings the card up: it authenticates Sony's memory card, or
   powers the game card slot and initialises the SD card there;
3. starts U-Boot (`ux0:data/android/u-boot.bin`, below), which picks what boots and
   hands it back; a restart's reason (Linux's `reboot bootloader` and `reboot recovery`,
   below) goes to it. Without the file the boot loader stops and says where it goes;
4. reads that partition of `emmc.img` (GPT) through its extents, an
   Android boot image v0 built by `device/sony/vita/bootimg.mk`, puts
   the kernel at `kernel_addr` (0x44000000) and the ramdisk, if any, at
   `ramdisk_addr`, and refuses an image whose pieces overlap each other or
   the loader's own buffers;
5. picks the DTB for the console out of the image's second-stage area (root
   `compatible` = `sony,pch-1000` / `sony,pch-2000` / `sony,vte-1000` /
   `sony,vita-devkit`, the last for sysroot product code 0x101);
6. sets the DTB's memory node from the KBL param's DRAM base and size,
   adds one child per mapped file (`emmc`, `sdcard`: `label` and `vita,extents`)
   under the card's node (`msif`, or the game card slot's `card@0`), reserves its own region and the
   handoff (`reserved-memory`), and writes `/chosen/bootargs` (boot.img
   cmdline + extra cmdline + `cmdline.txt`), `vita,bootloader-entry` and
   `rng-seed` (64 bytes from DMAC5's random number generator, which the
   kernel credits: a word that is zero or repeats stops the boot);
7. jumps to the kernel with r0 = 0, r1 = 0, r2 = DTB (0x4A000000) while CPUs
   1-3 wait for Linux's secondary startup.

It reads no file system and addresses no card sector outside the extents
(authentication is a handshake with the card, not a read). Without a
handoff it stops with an error.

## Memory

Linux gets the DRAM from 0x40200000, above the secure world's 2 MiB, to the end of the
retail 512 MiB (the kernel's PHYS_OFFSET is 0x40200000). This boot loader stays at
0x40300000: its image, the restart save at +0xF0000 and the handoff at +0x100000 are a
reserved-memory node (`bootloader@40300000`). The kernel is linked to run at 0x41008000
(TEXT_OFFSET 0xE08000, `arch/arm/Makefile`), above Venezia's firmware window at
0x40800000, which its driver reserves; the zImage at 0x44000000 decompresses it there
(`LINUX_PHYS` is where its page tables begin), and the RAM below and around it is Linux's.

The node is reserved, not `no-map`: the kernel's first mapping runs from PHYS_OFFSET to its
end and covers it anyway, and a hole there leaves the RAM below it a memblock range inside
the kernel's sections, which `map_lowmem` maps with a negative length (the kernel stopped
right after earlyfb). 0xE08000 does not encode as one ARM immediate (an 8-bit field
rotated), so `head.S` adds TEXT_OFFSET in two.

## Restarts

Linux returns here to restart or power off (`arch/arm/mach-vita/restart.c`):
CPUs 1-3 enter `_start` again and wait, CPU0 brings the reason. A power-off
is Syscon 0x00C0 mode 0. Any other reason restarts the SoC the way the Vita
OS's suspend does, so this boot loader starts again from the top with every
device reset and the Vita OS left out:

1. the card powered off, for a new handshake after the restart;
2. a resume context (Sony's 0x68 bytes) whose function is `resume_entry`
   (`src/start.s`), its address in Syscon scratchpad +0x0C;
3. Syscon 0x00C0 mode 0x11, suspend and resume at once: Ernie cuts the power
   and brings it back, the secure kernel loader resumes and calls
   `resume_entry` on every core, which turns the MMU and caches off, empties
   L1 and L2 and enters `_start`;
4. the reason, saved beside the image, picks what to boot.

Sony puts CDRAM and DRAM in self refresh first, from the secure world; that is
out of reach here (the Vita hardware notes, Power), so the image's code and
data are summed before the restart and checked after it. U-Boot's Restart and
fastboot's `reboot` restart the same way, unless fastboot rewrote a partition's file:
then the card goes off and a cold reset starts the Vita OS, whose loader maps the new
file.

## The boot menu (U-Boot)

U-Boot (LineageOS `bootable/u-boot`, branch `vita`: `make vita_defconfig`,
`CROSS_COMPILE=arm-linux-gnueabihf-`) is the second stage. This boot loader loads
`ux0:data/android/u-boot.bin` to 0x41000000 and calls it with r2 = a small device
tree: the DRAM U-Boot may use, the display set up here, `cmdline.txt`, a restart's
reason and where U-Boot hands back (`src/start.s`, `uboot_return`).

U-Boot picks what boots, first match wins (`vita_pick_boot()`): a restart's reason;
fastboot for `vita.fastboot` in `cmdline.txt` (the first start only), Down held or
`bootonce-bootloader` in the `misc` partition's bootloader message (cleared when
fastboot starts); recovery for `vita.recovery` (the first start only) or Up held; the
menu for Triangle held; recovery for `boot-recovery` there. Otherwise Android starts at
once.
The menu (Android, Android recovery, Fastboot, Linux) shows on the screen and the UART
with Triangle held or when a start fails; Up, Down and Cross choose, and there is no way
out to U-Boot's prompt. Android and recovery come back here and boot as if this boot
loader had picked them.
Nothing is set up twice: this boot loader's image and handoff are reserved in U-Boot's
device tree, its stack is in the scratchpad, and CPUs 1-3 stay parked.

The menu's Linux entry boots a distribution: U-Boot reads the card that holds ux0 (read
only: its own PIO driver, the SCE partition table, exFAT through the active FAT) and runs
`ux0:data/linux/extlinux.conf`, whose paths are relative to that directory:

    label linux
        kernel zImage
        initrd initrd.img
        fdt vita-devkit.dtb
        append console=ttyS1,115200 ...

The zImage, its DTB and the initrd come back here where U-Boot loaded them (kernel
0x44000000, DTB 0x4A000000, initrd 0x4C000000), are checked as a boot image's pieces,
and the DTB gets the same patches as Android's: memory, this boot loader's region and
entry, the disks, the display. The command line is the entry's `append` alone
(`cmdline.txt` is Android's). The DTB must be one of the LineageOS kernel's (vita.dtsi:
the msif and display nodes), and restarts come back here as Android's do. U-Boot reads the
card at 2.4 MiB/s (caches on), as this boot loader does.

## fastboot

U-Boot's (`vitafastboot`, its Vita UDC driver), protocol 0.4 on the multi-connector
port, Google's ID 18d1:4ee0, `androidboot.serialno` from `cmdline.txt` as its serial.
Downloads go to 0x50000000 (up to 192 MiB). `flash` and `erase` write emmc
partitions that are whole files on the card in place; a partition kept as a file that
does not fill it (boot, system, vendor, recovery: sparse, or raw with the rest a hole)
is rewritten in ux0 (U-Boot's `board/sony/vita/exfat.c` and `sparse_store.c`; host
tests: `test/run.sh`), after which `continue` and `boot` are refused and `reboot`
restarts through the Vita OS. Circle leaves fastboot for the menu. This boot loader
reads ux0 only to load U-Boot (`src/exfat.c`) and never writes the card.

## Building

Needs VitaSDK with [PSVitaAOSP/vita-libbaremetal](https://github.com/PSVitaAOSP/vita-libbaremetal)
installed into it, and libfdt from the LineageOS tree:

    make                      # LIBFDT defaults to ../../../../external/dtc/libfdt

`vita-android-bootloader.bin` is packaged as the payload of the `BMLD00001` VPK
using [PSVitaAOSP/vita-baremetal-loader](https://github.com/PSVitaAOSP/vita-baremetal-loader)
(`BAREMETAL_PAYLOAD`).

Linux drives the display with vita-display (KMS) on every model; there is no
simple-framebuffer. The boot loader shows its progress, then vita-display adopts
the running head (OLED, LCD, or the PS TV's HDMI) without resetting it.

## Debugging

Everything is logged on UART0 (115200 8N1), on UART1 (on a DevKit, the CP
board's mini-USB port; every wait is bounded, so a missing CP board does not
stop the boot) and on the screen.
