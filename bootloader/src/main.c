/*
 * PlayStation Vita bare-metal Android bootloader
 *
 * Based on xerpi's vita-baremetal-linux-loader: brings up the UART, the
 * display and the memory card (MSIF authentication) and boots Linux on all
 * four Cortex-A9 cores.
 *
 * It reads no file system. The baremetal loader's Android mode (the Vita emulator
 * baremetal/sgx_probe/loader) hands over, at PAYLOAD_BASE +
 * VITA_HANDOFF_OFFSET, where ux0:<dir>/emmc.img and ux0:<dir>/sdcard lie on
 * the card (handoff.h). The boot image comes from the "boot" or "recovery"
 * partition of emmc.img's GPT, read through those extents (Android boot
 * image v0):
 *   kernel  -> kernel_addr   (zImage, 0x44000000)
 *   ramdisk -> ramdisk_addr  (boot: none, system is the root file system;
 *              recovery: its initramfs, /chosen linux,initrd-start/end)
 *   second  -> the DTBs of all models, concatenated. The one whose root
 *              "compatible" matches the console model is copied to
 *              second_addr (0x4A000000).
 *   cmdline -> /chosen/bootargs, followed by the handoff's cmdline.txt.
 * The boot loader sets up the panel (and the DevKit's HDMI mirror) for its
 * own messages; Linux's vita-display adopts the active head without
 * resetting it (after a resume it brings the head up itself). The PS TV's head (HDMI alone) has no driver in Linux yet: its screen shows
 * the boot loader's last message.
 * Each mapped file becomes a child of the msif node (label, vita,extents):
 * the kernel's vita-msif driver turns them into the disks vitaemmc and
 * vitasdcard, and exposes nothing else of the card. A sparse image's holes
 * (extents at VITA_HANDOFF_HOLE) go along as they are and read as zeros.
 *
 * What boots is U-Boot's choice (ux0:data/android/u-boot.bin, run_uboot()):
 * its vita_pick_boot() takes the restart's reason handed to it, cmdline.txt,
 * the buttons and the misc partition's bootloader message, then its menu.
 * Fastboot is U-Boot's; Android, recovery and a Linux kernel U-Boot loaded
 * are booted from here.
 */

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <baremetal/pervasive.h>
#include <baremetal/cdram.h>
#include <baremetal/gpio.h>
#include <baremetal/i2c.h>
#include <baremetal/syscon.h>
#include <baremetal/sysroot.h>
#include <baremetal/display.h>
#include <baremetal/ctrl.h>
#include <baremetal/msif.h>
#include <baremetal/font.h>
#include <baremetal/uart.h>
#include <baremetal/utils.h>
#include <libfdt.h>
#include "handoff.h"
#include "hdmi_mirror.h"
#include "bootloader.h"
#include "msif_pio.h"
#include "sd_pio.h"
#include "exfat.h"
#include "exfat_fsck.h"

#define PAYLOAD_BASE	0x40300000
#define SECTOR_SIZE	512

/* Scratch area for the DTB list of the boot image */
#define SCRATCH_ADDR	0x4C000000
#define UBOOT_FILE	"u-boot.bin"
#define UBOOT_BASE	0x41000000	/* its CONFIG_TEXT_BASE */
#define UBOOT_MAX	0x01000000
/* exFAT's allocation bitmap while U-Boot is read from ux0: below where U-Boot downloads */
#define EXFAT_BITMAP	((uint8_t *)0x4FE00000)
#define EXFAT_BITMAP_SIZE (1u << 20)
/* Scratch RAM for cold-boot exFAT orphan bitmap audit/repair (below RAM_END 0x60000000) */
#define FSCK_SCRATCH	((uint8_t *)0x50000000)
#define FSCK_SCRATCH_SIZE (40u << 20)
#define CARD_DIR	"data/android/"
/*
 * The lowest the decompressed kernel begins: its page tables at the kernel's
 * PHYS_OFFSET (0x40200000) + TEXT_OFFSET (0xE08000) - 16 KiB, above Venezia's
 * window; the zImage decompresses Linux there, up to below the zImage. While it
 * runs, its .bss, 4 KiB stack and 64 KiB heap follow it.
 */
#define LINUX_PHYS	0x41004000
/* Venezia's image (Linux's venezia-image@40800000): the handoff and its firmware end below */
#define VENEZIA_WINDOW	0x40800000
#define VENEZIA_WINDOW_SIZE 0x400000
#define ZIMAGE_WORK	0x100000
/* Room for /chosen and the msif disks (up to 256 extents) added to the DTB */
#define DTB_EXTRA_SPACE	0x4000
#define DTB_MAX_SIZE	0x100000

/* Linux RAM window of the retail DTs: memory@40200000, 510 MiB */
#define RAM_START	0x40200000
#define RAM_END		0x60000000

#define CPU123_WAIT_BASE 0x1F007F00

/*
 * Clocks (firmware reverse engineering of ScePower/SceLowio 3.65, wiki Pervasive "Base
 * Clock" and "Vid"). ScePervasiveBaseClk: +0x00 ARM multiplier (bits 3:0),
 * +0x04 ARM divisor (16 - ndiv), +0x10 GPU ES4 clock (mp | core << 16).
 * ScePervasiveVid holds the chip's own voltage IDs, per clock level.
 */
#define PERVASIVE_BASECLK	0xE3103000
#define PERVASIVE_VID		0xE3104000
#define ARM_MUL_333		7
#define ARM_MUL_444		14
#define ARM_MUL_500		15
#define GPU_ES4_222_222		0x00070007
/* Syscon 0x088E sets a rail's voltage: [rail, value] */
#define SYSCON_CMD_SET_VOLTAGE	0x088E
#define RAIL_VDD		1	/* bus */
#define RAIL_VDDA		2	/* ARM */
#define RAIL_VDDG		4	/* GPU, GPU crossbar, compat */
/* SMC 0x114 sets a secure-only clock: r0 = which, r1 = level */
#define SMC_SET_CLOCK		0x114
#define SMC_CLOCK_BUS		0
#define SMC_CLOCK_GPU_XBAR	2
#define BUS_LEVEL_222		6
#define GPU_XBAR_LEVEL_166	0
/*
 * PERIPHCLK is CPUCLK / 2: 165.7 MHz was measured with the ARM at
 * multiplier 7 (333 MHz nominal), which puts the reference at
 * 165.7 * 2 / 12 = 27.617 MHz, so multiplier 15 (x18) gives 248.55 MHz.
 */
#define PERIPHCLK_500		248550000

#define BOOT_MAGIC		"ANDROID!"
#define BOOT_MAGIC_SIZE		8
#define BOOT_NAME_SIZE		16
#define BOOT_ARGS_SIZE		512
#define BOOT_EXTRA_ARGS_SIZE	1024

/* bootable/recovery/bootloader_message: struct bootloader_message at misc offset 0 */

/* system/core/mkbootimg/bootimg.h, header v0 */
struct boot_img_hdr {
	uint8_t magic[BOOT_MAGIC_SIZE];
	uint32_t kernel_size;
	uint32_t kernel_addr;
	uint32_t ramdisk_size;
	uint32_t ramdisk_addr;
	uint32_t second_size;
	uint32_t second_addr;
	uint32_t tags_addr;
	uint32_t page_size;
	uint32_t unused;
	uint32_t os_version;
	uint8_t name[BOOT_NAME_SIZE];
	uint8_t cmdline[BOOT_ARGS_SIZE];
	uint32_t id[8];
	uint8_t extra_cmdline[BOOT_EXTRA_ARGS_SIZE];
} __attribute__((packed));

extern unsigned int _bss_start;
extern unsigned int _bss_end;
extern unsigned char _data_start[], _data_end[];

/*
 * Restarts (arch/arm/mach-vita/restart.c): Linux returns here with the MMU and caches off,
 * CPUs 1-3 first (they park in cpu123_wait), then CPU0 with WARM_MAGIC and the reason in r1
 * and r2. Linux keeps off this region (the reserved-memory node of patch_bootloader). A
 * power-off ends here. Any other reason restarts the SoC as the Vita OS's suspend does
 * (restart_through_resume): Sony's resume brings every core back to resume_entry (start.s),
 * which starts this boot loader as the Vita-side loader did, with RESUME_MAGIC in r1. WARM_SAVE
 * keeps .data as it was loaded, the sysroot buffer, the restart's reason and the image's sum.
 */
#define WARM_MAGIC	0x5741524Du	/* "WARM" */
#define RESUME_MAGIC	0x52455355u	/* "RESU", start.s resume_entry */
enum warm_reason { WARM_REBOOT, WARM_RECOVERY, WARM_BOOTLOADER, WARM_POWER_OFF, WARM_SUSPEND };
static const char *const warm_reason_name[] = { "reboot", "reboot into recovery",
						"reboot into the boot loader", "power off",
						"suspend" };
#define WARM_SAVE	(PAYLOAD_BASE + 0xF0000)

struct warm_save {
	uint32_t magic;
	uint32_t reason;	/* the restart's, across the soft reset */
	uint32_t image_sum;	/* image_sum() before it */
	uint32_t resume;	/* WARM_SUSPEND: Linux's cpu_resume, physical */
	struct sysroot_buffer sysroot;
	uint8_t data[];
};

static int restarted;	/* through restart_through_resume */
static enum warm_reason restart_reason;

static const unsigned char msif_key[32] = {
	0xD4, 0x19, 0xA2, 0xEB, 0x9D, 0x61, 0xA5, 0x2F,
	0x4F, 0xA2, 0x8B, 0x27, 0xE3, 0x2F, 0xCD, 0xD7,
	0xE0, 0x04, 0x8D, 0x44, 0x3D, 0x63, 0xC9, 0x2C,
	0x0B, 0x27, 0x13, 0x55, 0x41, 0xD9, 0x2E, 0xC4
};

static struct boot_img_hdr hdr;
static char cmdline[BOOT_ARGS_SIZE + BOOT_EXTRA_ARGS_SIZE + 512];
static const struct vita_handoff *handoff;

static int display_up;		/* display_init() ran: the console can draw */
static uint8_t sector_buf[SECTOR_SIZE] __attribute__((aligned(64)));

/*
 * UART1, the DevKit's line to the CP board (dfcpm opens its ttyS1 at 115200
 * 8N1 and relays it to the PC over the mini-USB port as DECI4p console
 * text).  libbaremetal's uart_init sequence, but every wait is bounded: a
 * console nobody reads must not stop the boot.
 */
#define UART1_REGS	((volatile uint32_t *)0xE2040000)
#define UART1_CLKGEN	((volatile uint32_t *)0xE3105004)
#define UART1_SPINS	100000

static int uart1_ok;

static void uart1_init(void)
{
	volatile uint32_t *r = UART1_REGS;
	int i;

	r[1] = 0;
	*UART1_CLKGEN = 0x1001A;	/* 115200 */
	r[8] = 3;
	r[4] = 1;
	r[0xC] = 0;
	r[0x18] = 0x303;
	r[0x10] = 0;
	r[0x14] = 0;
	r[0x19] = 0x10001;
	r[1] = 1;
	for (i = 0; i < UART1_SPINS; i++)
		if (r[0xA] & 0x200) {
			uart1_ok = 1;
			return;
		}
}

static void uart1_putc(char c)
{
	volatile uint32_t *r = UART1_REGS;
	int i;

	for (i = 0; i < UART1_SPINS && !(r[0xA] & 0x100); i++)
		;
	if (i == UART1_SPINS) {
		uart1_ok = 0;
		return;
	}
	r[0x1C] = c;
}

static void uart1_print(const char *str)
{
	for (; uart1_ok && *str; str++) {
		if (*str == '\n')
			uart1_putc('\r');
		uart1_putc(*str);
	}
}

static int console_y = 200;

/*
 * font_draw_string() does not wrap: past the right edge it returns to the start
 * of the same row and draws over it. Split the text into rows that fit and at
 * each '\n' ourselves.
 */
static void console_draw(const char *s)
{
	char row[128];
	int cols, n, brk;

	if (!display_up)
		return;
	cols = (display_get_current_config()->width - 10) / 16 - 1;
	if (cols > (int)sizeof(row) - 1)
		cols = sizeof(row) - 1;
	while (*s) {
		for (n = 0; n < cols && s[n] && s[n] != '\n'; n++)
			;
		/* a full row breaks after its last space, if it has one */
		brk = n;
		if (n == cols && s[n] && s[n] != '\n' && s[n] != ' ')
			while (brk > 0 && s[brk - 1] != ' ')
				brk--;
		if (!brk)
			brk = n;
		memcpy(row, s, brk);
		row[brk] = '\0';
		font_draw_string(10, console_y += 20, WHITE, row);
		s += brk;
		while (*s == ' ')
			s++;
		if (*s == '\n')
			s++;
	}
}

void LOG(const char *str, ...)
{
	char buf[512];	/* longer messages are cut; the kernel command line goes to the UARTs whole */
	va_list argptr;

	va_start(argptr, str);
	vsnprintf(buf, sizeof(buf), str, argptr);
	va_end(argptr);

	uart_print(0, buf);
	uart1_print(buf);
	console_draw(buf);
}

void wait_us(uint32_t us)
{
	const uint32_t systime = 0xE20B6000;
	uint32_t start = read32(systime);

	while (read32(systime) - start < us)
		;
}

/*
 * start.s's vectors: what was taken and where, then a stop. lr is the exception's:
 * an undefined instruction + 4 (+ 2 in Thumb), a data abort + 8.
 */
void __attribute__((noreturn)) exception_report(uint32_t kind, uint32_t lr, uint32_t spsr);

void exception_report(uint32_t kind, uint32_t lr, uint32_t spsr)
{
	static const char *const name[] = {
		"reset", "undefined instruction", "SVC", "prefetch abort", "data abort",
		"hypervisor trap", "IRQ", "FIQ",
	};
	uint32_t dfsr, dfar, ifsr, ifar;

	asm volatile("mrc p15, 0, %0, c5, c0, 0" : "=r"(dfsr));
	asm volatile("mrc p15, 0, %0, c6, c0, 0" : "=r"(dfar));
	asm volatile("mrc p15, 0, %0, c5, c0, 1" : "=r"(ifsr));
	asm volatile("mrc p15, 0, %0, c6, c0, 2" : "=r"(ifar));
	LOG("Exception on CPU%u: %s, lr %08X spsr %08X, DFSR %08X DFAR %08X IFSR %08X IFAR %08X\n",
	    get_cpu_id(), name[kind & 7], lr, spsr, dfsr, dfar, ifsr, ifar);
	while (1)
		wfe();
}

static uint32_t smc2(uint32_t cmd, uint32_t arg0, uint32_t arg1)
{
	register uint32_t r0 asm("r0") = arg0;
	register uint32_t r1 asm("r1") = arg1;
	register uint32_t r12 asm("r12") = cmd;

	asm volatile("smc #0" : "+r"(r0), "+r"(r1) : "r"(r12) : "r2", "r3", "memory");
	return r0;
}

static uint32_t smc4(uint32_t cmd, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
	register uint32_t r0 asm("r0") = a0;
	register uint32_t r1 asm("r1") = a1;
	register uint32_t r2 asm("r2") = a2;
	register uint32_t r3 asm("r3") = a3;
	register uint32_t r12 asm("r12") = cmd;

	asm volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) : "r"(r12) : "memory");
	return r0;
}

static volatile uint32_t power_parked[4];

/* CPUs 1-3's part of ScePower's standby: SMC 0x10F as its other cores make it, then a WFE until
 * the power goes */
static void park_for_power_change(void)
{
	uint32_t cpu = get_cpu_id();

	smc4(0x10F, 0, 0xdeadbeef, 0x40000000, 0xdeadbeef);
	power_parked[cpu] = 1;
	dsb();
	while (1)
		wfe();
}

static uint32_t vid(uint32_t offset)
{
	return read32(PERVASIVE_VID + offset);
}

/*
 * SceSysconForDriver_7F198FA2 as ScePower calls it with 0x8A - vid: boards
 * whose Syscon hardware info byte 2 is below 0x60 or is 0x70 take 0x8C
 * minus that value, and only 0x4D..0x8C.
 */
static void set_voltage(int rail, uint32_t vid)
{
	uint32_t value = 0x8A - vid;
	uint32_t hw = syscon_get_hardware_info() & 0xFF0000;

	if (value >= 0x40 && (hw < 0x600000 || hw == 0x700000)) {
		if (value - 0x4D > 0x3F) {
			LOG("Voltage for rail %d out of range (vid 0x%X)\n", rail, vid);
			return;
		}
		value = 0x8C - value;
	}
	syscon_short_command_write(SYSCON_CMD_SET_VOLTAGE, rail | value << 8, 2);
}

static uint32_t min3(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t m = a < b ? a : b;

	return m < c ? m : c;
}

/*
 * The highest clocks PSVshell offers: ARM 500 MHz, GPU ES4 222 MHz, bus
 * 222 MHz, GPU crossbar 166 MHz. As ScePower does, each rail is raised
 * first, to the lowest vid (highest voltage) any of its clocks needs.
 * ScePower stops at ARM 444 MHz (multiplier 14); 500 MHz is multiplier 15
 * at the 444 MHz voltage, as PSVshell runs it. The GPU is still powered off
 * here, so its clock register is written directly, as the firmware's
 * resume path does before SMC 0x110.
 * Returns PERIPHCLK in Hz, or 0 if the ARM clock was left alone.
 */
static uint32_t clocks_max(void)
{
	uint32_t xbar = vid(0x4C), mul;
	uint32_t soc = pervasive_get_soc_revision();

	/* ScePower's GPU crossbar 166 MHz vid: +0x44 on early SoCs or if +0x4C is 0 */
	if (((soc & 0x1FF00) == 0 && (soc & 0xFF) < 0x42) || !xbar)
		xbar = vid(0x44);

	set_voltage(RAIL_VDD, vid(0xA4));
	set_voltage(RAIL_VDDA, vid(0x04));
	set_voltage(RAIL_VDDG, min3(vid(0x40), xbar, vid(0x48)));

	smc2(SMC_SET_CLOCK, SMC_CLOCK_BUS, BUS_LEVEL_222);
	smc2(SMC_SET_CLOCK, SMC_CLOCK_GPU_XBAR, GPU_XBAR_LEVEL_166);
	write32(GPU_ES4_222_222, PERVASIVE_BASECLK + 0x10);

	/*
	 * SceLowio's transition table steps 7 -> 15 and 14 -> 15 in one write;
	 * from any other multiplier it takes intermediate steps not known here.
	 */
	mul = read32(PERVASIVE_BASECLK) & 0xF;
	if (mul != ARM_MUL_333 && mul != ARM_MUL_444 && mul != ARM_MUL_500) {
		LOG("ARM multiplier %u: clock left alone\n", mul);
		return 0;
	}
	write32((read32(PERVASIVE_BASECLK) & ~0xFu) | ARM_MUL_500, PERVASIVE_BASECLK);
	dmb();
	write32(0, PERVASIVE_BASECLK + 0x04);
	dmb();

	LOG("Clocks: ARM 500, GPU 222, bus 222, GPU crossbar 166 MHz\n");
	return PERIPHCLK_500;
}

#define MSIF_CONFIG		0xE09000A0

/*
 * The card controller's configuration word, which its reset clears. SceMsif
 * writes it before it brings a card up (msif.skprx 3.65 at 0x44E0), by SoC
 * revision: below 0x100, bits 14:8 = 3, or 0 on a PS TV; at 0x100, bits 23:16
 * and 3:0 by the Syscon hardware info.
 */
static void msif_config(void)
{
	uint32_t soc = pervasive_get_soc_revision() & 0x1FF00;
	uint32_t config = read32(MSIF_CONFIG);

	if (soc == 0)
		config = (config & ~0x7F00u) | (sysroot_model_is_dolce() ? 0 : 0x300);
	else if (soc == 0x100)
		config = (config & ~0xFF000Fu) |
			 ((syscon_get_hardware_info() & 0xFF0000) < 0x800000 ? 0x35000C : 0x7000A);
	write32(config, MSIF_CONFIG);
}

/*
 * Linux (arch/arm/mach-vita/platsmp.c) writes each secondary's entry to
 * CPU123_WAIT_BASE + 4 * cpu and sends an event. The slot holds whatever the
 * scratchpad had before, and WFE can return without an event (TCG treats it
 * as a hint), so each CPU clears its own slot first; CPU0's stack sits below
 * the slots.
 */
/*
 * WLAN/BT module (Robin, a Marvell 88W8787 on SceSdif2). Linux powers and
 * resets it through the Syscon (pwrseq_vita_wlanbt) and drives the SDHCI,
 * but it cannot reach the two things SceWlanBt and SceSdif set up first:
 *  - the module's 27 MHz clock, bit 7 of register 1 of the clock generator
 *    at 0xD2 on I2C bus 0. sceClockgenWlanBtClkEnableForDriver (clockgen.skprx
 *    3.65, 0x81000708) sets it only when register 0 (vendor/revision) reads
 *    0x2F, writing [0x81, reg1 | 0x80]; registers are read by writing
 *    0x80 + n and reading one byte (sceClockgenInitForDriver).
 *  - the host's 1.8 V I/O select, ScePervasiveMisc +0x124 bit 2 (SceSdif;
 *    libbaremetal's sdif_reset does the same), and its clock gate.
 * The Vita OS leaves all of this off when Wi-Fi was off before the loader ran.
 */
#define CLOCKGEN_I2C_BUS	0
#define CLOCKGEN_I2C_ADDR	0xD2
#define CLOCKGEN_REG(n)		(0x80 + (n))
#define CLOCKGEN_VENDOR_2F	0x2F
#define CLOCKGEN_WLANBT_CLK	0x80
#define SDIF_HOST_WLANBT	2

static void wlanbt_prepare(void)
{
	uint8_t reg, val[2];

	pervasive_clock_enable_i2c(CLOCKGEN_I2C_BUS);
	pervasive_reset_exit_i2c(CLOCKGEN_I2C_BUS);
	i2c_init_bus(CLOCKGEN_I2C_BUS);

	reg = CLOCKGEN_REG(0);
	i2c_transfer_write_read(CLOCKGEN_I2C_BUS, CLOCKGEN_I2C_ADDR, &reg, 1,
				CLOCKGEN_I2C_ADDR, &val[0], 1);
	reg = CLOCKGEN_REG(1);
	i2c_transfer_write_read(CLOCKGEN_I2C_BUS, CLOCKGEN_I2C_ADDR, &reg, 1,
				CLOCKGEN_I2C_ADDR, &val[1], 1);

	if (val[0] == CLOCKGEN_VENDOR_2F && !(val[1] & CLOCKGEN_WLANBT_CLK)) {
		uint8_t cmd[2] = { CLOCKGEN_REG(1), val[1] | CLOCKGEN_WLANBT_CLK };

		i2c_transfer_write(CLOCKGEN_I2C_BUS, CLOCKGEN_I2C_ADDR, cmd, sizeof(cmd));
	}
	LOG("Clockgen 0x%02X, register 1 0x%02X: WLAN/BT clock on\n", val[0], val[1]);

	pervasive_sdif_misc_0x124(SDIF_HOST_WLANBT, 1);
	pervasive_clock_enable_sdif(SDIF_HOST_WLANBT);
}

static void cpu123_wait(unsigned int cpu_id)
{
	volatile unsigned int val, *base = (unsigned int *)CPU123_WAIT_BASE;

	base[cpu_id] = 0;
	dsb();
	while (1) {
		wfe();
		val = base[cpu_id];
		if (val)
			((void (*)())val)();
	}
}

/* The handoff the loader appended to this payload, or NULL. */
static const struct vita_handoff *find_handoff(void)
{
	const struct vita_handoff *h = (const void *)(PAYLOAD_BASE + VITA_HANDOFF_OFFSET);

	if (h->magic != VITA_HANDOFF_MAGIC || h->version != VITA_HANDOFF_VERSION ||
	    h->nr_disks > VITA_HANDOFF_MAX_DISKS || h->nr_extents > VITA_HANDOFF_MAX_EXTENTS)
		return NULL;
	for (uint32_t i = 0; i < h->nr_disks; i++)
		if (h->disks[i].first_extent + h->disks[i].nr_extents > h->nr_extents)
			return NULL;
	if (h->card != VITA_HANDOFF_CARD_MEMORY && h->card != VITA_HANDOFF_CARD_SD)
		return NULL;
	if (h->nr_firmware > VITA_HANDOFF_MAX_FIRMWARE ||
	    h->size > VENEZIA_WINDOW - PAYLOAD_BASE - VITA_HANDOFF_OFFSET ||
	    h->size < sizeof(*h) + h->nr_extents * sizeof(h->extents[0]))
		return NULL;
	for (uint32_t i = 0; i < h->nr_firmware; i++) {
		const struct vita_handoff_firmware *f = &h->firmware[i];

		if (!memchr(f->name, 0, sizeof(f->name)) || f->offset & 0xFFF ||
		    f->offset < VITA_HANDOFF_FIRMWARE_OFFSET || f->offset > h->size ||
		    !f->size || f->size > h->size - f->offset)
			return NULL;
	}
	return h;
}

static const struct vita_handoff_disk *find_disk(const char *label)
{
	for (uint32_t i = 0; i < handoff->nr_disks; i++)
		if (!strncmp(handoff->disks[i].label, label, sizeof(handoff->disks[i].label)))
			return &handoff->disks[i];
	return NULL;
}

/* Reads sector n of a mapped file: only its extents are ever read; holes read as zeros. */
static int disk_read_sector(const struct vita_handoff_disk *d, uint32_t n, void *buf)
{
	const struct vita_handoff_extent *e = &handoff->extents[d->first_extent];

	for (uint32_t i = 0; i < d->nr_extents; i++, e++) {
		if (n < e->count) {
			if (e->start == VITA_HANDOFF_HOLE) {
				memset(buf, 0, SECTOR_SIZE);
				return 0;
			}
			return card_read(e->start + n, buf, 1);
		}
		n -= e->count;
	}
	return -1;
}

/* Reads size bytes at byte offset off of a mapped file to addr. */
static int disk_read(const struct vita_handoff_disk *d, uint64_t off, uintptr_t addr,
		     uint32_t size)
{
	uint8_t *dst = (uint8_t *)addr;

	while (size) {
		uint32_t n = off / SECTOR_SIZE, skip = off % SECTOR_SIZE;
		uint32_t chunk = SECTOR_SIZE - skip;

		if (chunk > size)
			chunk = size;
		if (!skip && size >= SECTOR_SIZE) {
			/* whole sectors: one card command for as far as the extent goes */
			const struct vita_handoff_extent *e = &handoff->extents[d->first_extent];
			uint32_t i, rel = n, run;

			for (i = 0; i < d->nr_extents && rel >= e->count; i++, e++)
				rel -= e->count;
			if (i == d->nr_extents)
				return -1;
			run = e->count - rel;
			if (run > size / SECTOR_SIZE)
				run = size / SECTOR_SIZE;
			chunk = run * SECTOR_SIZE;
			if (e->start == VITA_HANDOFF_HOLE)
				memset(dst, 0, chunk);
			else if (card_read(e->start + rel, dst, run))
				return -1;
		} else {
			if (disk_read_sector(d, n, sector_buf))
				return -1;
			memcpy(dst, sector_buf + skip, chunk);
		}
		dst += chunk;
		off += chunk;
		size -= chunk;
	}
	return 0;
}

/* Finds the GPT partition @name of @d: byte offset and size. */
static int gpt_find(const struct vita_handoff_disk *d, const char *name, uint64_t *off,
		    uint64_t *size)
{
	uint8_t gpt[92];
	uint64_t entries_lba, first, last;
	uint32_t count, entry_size;

	if (disk_read(d, SECTOR_SIZE, (uintptr_t)gpt, sizeof(gpt)) ||
	    memcmp(gpt, "EFI PART", 8)) {
		LOG("%s: no GPT\n", d->label);
		return -1;
	}
	memcpy(&entries_lba, gpt + 0x48, 8);
	memcpy(&count, gpt + 0x50, 4);
	memcpy(&entry_size, gpt + 0x54, 4);
	if (entry_size < 128 || count > 256)
		return -1;

	for (uint32_t i = 0; i < count; i++) {
		uint8_t e[128];
		unsigned c;

		if (disk_read(d, entries_lba * SECTOR_SIZE + (uint64_t)i * entry_size,
			      (uintptr_t)e, sizeof(e)))
			return -1;
		for (c = 0; name[c]; c++)
			if (e[0x38 + c * 2] != (uint8_t)name[c] || e[0x39 + c * 2])
				break;
		if (name[c] || e[0x38 + c * 2] || e[0x39 + c * 2])
			continue;
		memcpy(&first, e + 0x20, 8);
		memcpy(&last, e + 0x28, 8);
		*off = first * SECTOR_SIZE;
		*size = (last - first + 1) * SECTOR_SIZE;
		return 0;
	}
	LOG("%s: no partition '%s'\n", d->label, name);
	return -1;
}

static int range_ok(const char *what, uint32_t addr, uint32_t size)
{
	if (addr < RAM_START || addr >= RAM_END || size > RAM_END - addr) {
		LOG("%s at 0x%08X (+0x%X) is outside RAM\n", what, addr, size);
		return 0;
	}
	return 1;
}

struct region {
	const char *name;
	uint32_t start, size;
};

/* 1 when no two of the regions share a byte */
static int regions_apart(const struct region *r, int n)
{
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++) {
			uint64_t ai = r[i].start, ae = ai + r[i].size;
			uint64_t bi = r[j].start, be = bi + r[j].size;

			if (!r[i].size || !r[j].size || ae <= bi || be <= ai)
				continue;
			LOG("Overlap: %s at 0x%08X-0x%08X and %s at 0x%08X-0x%08X; "
			    "move them apart in the boot image header (mkbootimg offsets)\n",
			    r[i].name, (uint32_t)ai, (uint32_t)(ae - 1), r[j].name,
			    (uint32_t)bi, (uint32_t)(be - 1));
			return 0;
		}
	return 1;
}

/* Product code 0x101: IsTool, the DevKit (SceSblAIMgr) */
static int is_devkit(const struct sysroot_buffer *sysroot)
{
	return __builtin_bswap16(sysroot->device_type) == 0x101 && !sysroot_model_is_dolce();
}

/*
 * The DevKit's HDMI port shows the OLED's framebuffer too (hdmi_mirror.c);
 * the PS TV's only output is HDMI and display_init() has set it up already.
 */
static char hdmi_result[384];
static int hdmi_up;			/* the mirror runs: Linux's vita-display moves it along */
static uint32_t hdmi_step[2];		/* IFTU1's scaler steps, 16.16 */

static void hdmi_mirror(void)
{
	const struct display_config *fb = display_get_current_config();
	struct hdmi_mirror_info info;

	int ret = hdmi_mirror_init(fb->addr, fb->width, fb->height, &info);

	if (ret) {
		snprintf(hdmi_result, sizeof(hdmi_result),
			 "HDMI: no ADV7533 on I2C1 (revision 0x%02X), not mirrored\n", info.revision);
	} else {
		hdmi_up = 1;
		hdmi_step[0] = info.step_x;
		hdmi_step[1] = info.step_y;
		snprintf(hdmi_result, sizeof(hdmi_result),
			 "HDMI: ADV7533 revision 0x%02X id %06X, 1280x720 mirror of %ux%u; OS left "
			 "TMDS 0x%02X GC 0x%02X D5 0x%02X; status 0x%02X (%s), power 0x%02X, "
			 "DSI input PLL 0x%02X (%s%s), VIC %u, TMDS 0x%02X GC 0x%02X AF 0x%02X\n", info.revision, info.id,
			 fb->width, fb->height, info.os_tmds, info.os_avmute, info.os_black,
			 info.status, info.status & 0x40 ? "TV" : "no TV", info.power, info.pll,
			 info.pll & 0x10 ? "locked" : "not locked",
			 info.pll_wait ? ", timed out" : "", info.vic, info.tmds, info.avmute, info.hdcp);
	}
	LOG("%s", hdmi_result);
}

/*
 * sysroot_model_is_vita() holds for every handheld (its device type range is the
 * region's product code), so the PCH-2000's hardware info goes first.
 */
static const char *model_compatible(const struct sysroot_buffer *sysroot)
{
	if (is_devkit(sysroot))
		return "sony,vita-devkit";
	if (sysroot_model_is_vita2k())
		return "sony,pch-2000";
	if (sysroot_model_is_vita())
		return "sony,pch-1000";
	if (sysroot_model_is_dolce())
		return "sony,vte-1000";
	return NULL;
}

/*
 * Picks the DTB for this model out of @list, the DTBs as bootimg.mk
 * concatenates them (cat: no padding, so most start unaligned). Each one is
 * copied to the aligned @dst before libfdt looks at it; the match stays there.
 */
static void *select_dtb(const struct sysroot_buffer *sysroot, const uint8_t *list,
			uint32_t size, void *dst)
{
	const char *compat = model_compatible(sysroot);
	const uint8_t *p = list, *end = list + size;

	if (!compat) {
		LOG("Unknown Vita model\n");
		return NULL;
	}

	while ((uint32_t)(end - p) >= sizeof(struct fdt_header)) {
		struct fdt_header hdr;
		uint32_t total;
		const char *model;

		memcpy(&hdr, p, sizeof(hdr));
		total = fdt32_to_cpu(hdr.totalsize);
		if (fdt32_to_cpu(hdr.magic) != FDT_MAGIC || total < sizeof(hdr) ||
		    total > (uint32_t)(end - p) || total + DTB_EXTRA_SPACE > DTB_MAX_SIZE)
			break;
		memcpy(dst, p, total);
		if (fdt_check_header(dst) == 0 && fdt_node_check_compatible(dst, 0, compat) == 0) {
			model = fdt_getprop(dst, 0, "model", NULL);
			LOG("DTB for %s: %s\n", compat, model ? model : "?");
			return dst;
		}
		p += total;
	}

	LOG("No DTB for %s in boot.img\n", compat);
	return NULL;
}

/* Appends the handoff's cmdline.txt to the command line. */
static void append_cmdline_txt(void)
{
	size_t len = strlen(cmdline), extra = strnlen(handoff->cmdline, sizeof(handoff->cmdline));

	if (!extra || len + 1 + extra >= sizeof(cmdline))
		return;
	cmdline[len] = ' ';
	memcpy(cmdline + len + 1, handoff->cmdline, extra);
	cmdline[len + 1 + extra] = '\0';
}

/* One child of the parent node per mapped file: the kernel makes it the disk vita<label>. */
static int add_disk_nodes(void *fdt, int parent)
{
	static fdt32_t cells[2 * VITA_HANDOFF_MAX_EXTENTS];

	for (uint32_t i = 0; i < handoff->nr_disks; i++) {
		const struct vita_handoff_disk *d = &handoff->disks[i];
		char label[sizeof(d->label) + 1];
		int node, err;

		memcpy(label, d->label, sizeof(d->label));
		label[sizeof(d->label)] = '\0';
		for (uint32_t e = 0; e < d->nr_extents; e++) {
			cells[2 * e] = cpu_to_fdt32(handoff->extents[d->first_extent + e].start);
			cells[2 * e + 1] = cpu_to_fdt32(handoff->extents[d->first_extent + e].count);
		}
		node = fdt_add_subnode(fdt, parent, label);
		if (node < 0)
			return node;
		err = fdt_setprop_string(fdt, node, "label", label);
		if (!err)
			err = fdt_setprop(fdt, node, "vita,extents", cells,
					  d->nr_extents * 2 * sizeof(fdt32_t));
		if (err)
			return err;
	}
	return 0;
}

/* SceSdif1's node, the game card slot's host */
static int game_card_slot_node(void *fdt)
{
	int node = -1;

	while ((node = fdt_node_offset_by_compatible(fdt, node, "vita,sdhci")) >= 0) {
		const fdt32_t *reg = fdt_getprop(fdt, node, "reg", NULL);

		if (reg && fdt32_to_cpu(reg[0]) == SD_HOST_BASE)
			return node;
	}
	return node;
}

/*
 * The kernel's disks: under the msif node for the memory card, under the game card slot's
 * card (card@0 of SceSdif1's node, vita,sd-disks) for an SD card. The other card's node is
 * disabled: Linux sees no more of either card than these files. (Offsets move as nodes grow:
 * each is looked up again after a change.)
 */
static int add_card_disks(void *fdt)
{
	int msif = fdt_node_offset_by_compatible(fdt, -1, "vita,msif");
	int slot = game_card_slot_node(fdt), card, err;

	if (msif < 0 || slot < 0) {
		LOG("No msif or game card slot node in the DTB\n");
		return -FDT_ERR_NOTFOUND;
	}
	if (handoff->card != VITA_HANDOFF_CARD_SD) {
		err = fdt_setprop_string(fdt, slot, "status", "disabled");
		return err ? err : add_disk_nodes(fdt,
				fdt_node_offset_by_compatible(fdt, -1, "vita,msif"));
	}
	err = fdt_setprop_string(fdt, msif, "status", "disabled");
	slot = game_card_slot_node(fdt);
	err = err ? err : fdt_setprop_string(fdt, slot, "status", "okay");
	err = err ? err : fdt_setprop_u32(fdt, game_card_slot_node(fdt), "#address-cells", 1);
	err = err ? err : fdt_setprop_u32(fdt, game_card_slot_node(fdt), "#size-cells", 0);
	if (err)
		return err;
	card = fdt_add_subnode(fdt, game_card_slot_node(fdt), "card@0");
	if (card < 0)
		return card;
	err = fdt_setprop_string(fdt, card, "compatible", "vita,sd-disks");
	err = err ? err : fdt_setprop_u32(fdt, card, "reg", 0);
	return err ? err : add_disk_nodes(fdt, card);
}

/*
 * U-Boot's disks: the boot information's /msif children, the card they are on, ux0's sector
 * and, for an SD card, the card as sd_init left it
 */
static int add_info_disks(void *fdt)
{
	const struct sd_card_info *sd = sd_card();
	int sd_slot = handoff->card == VITA_HANDOFF_CARD_SD;
	int err = fdt_setprop_string(fdt, fdt_path_offset(fdt, "/msif"), "vita,card",
				     sd_slot ? "sd" : "memory-card");

	err = err ? err : fdt_setprop_u32(fdt, fdt_path_offset(fdt, "/msif"), "vita,ux0",
					  handoff->ux0);
	if (sd_slot) {
		err = err ? err : fdt_setprop_u32(fdt, fdt_path_offset(fdt, "/msif"),
						  "vita,sd-sectors", sd->sectors);
		err = err ? err : fdt_setprop_u32(fdt, fdt_path_offset(fdt, "/msif"),
						  "vita,sd-rca", sd->rca);
		if (sd->block_addressing)
			err = err ? err : fdt_setprop_empty(fdt, fdt_path_offset(fdt, "/msif"),
							    "vita,sd-block-addressing");
	}
	return err ? err : add_disk_nodes(fdt, fdt_path_offset(fdt, "/msif"));
}

/*
 * The memory node from the KBL param (+0x60 DRAM base, +0x64 size) rather
 * than the DT: a DevKit has 1 GiB only in DevKit Memory Size mode (a DIP
 * switch) and otherwise the retail 512 MiB, with nothing usable at
 * 0x60000000 [WIKI KBL_Param].  Linux gets it from 0x40200000, above the
 * secure world's 2 MiB, as the Vita OS does; the copy the loader hands over
 * (the resumed kernel's) already starts there (0x40200000 + 1022 MiB on the
 * emulated DevKit).
 */
static int patch_memory(void *fdt, const struct sysroot_buffer *sysroot)
{
	uint32_t base = sysroot->dram_base_paddr, size = sysroot->dram_size;
	uint32_t end = base + size;
	fdt32_t reg[2];
	int node;

	/* The resumed kernel's copy gives the non-secure part: 0x40200000 on. */
	LOG("DRAM: %u MiB at 0x%08X\n", size >> 20, base);
	if ((base != 0x40000000 && base != RAM_START) ||
	    (end != 0x60000000 && end != 0x80000000)) {
		LOG("Unexpected DRAM layout: the DTB's memory node is kept\n");
		return 0;
	}
	node = fdt_node_offset_by_prop_value(fdt, -1, "device_type", "memory",
					     sizeof("memory"));
	if (node < 0) {
		LOG("No memory node in the DTB\n");
		return node;
	}
	reg[0] = cpu_to_fdt32(RAM_START);
	reg[1] = cpu_to_fdt32(end - RAM_START);
	return fdt_setprop(fdt, node, "reg", reg, sizeof(reg));
}

/*
 * With the HDMI mirror up, sony,hdmi-mirror tells vita-display to flip IFTU1
 * along with the panel. Without it vita-display has no DSI1 host for the
 * ADV7533's driver, which would defer its probe for ever, so the bridge's
 * node goes off. The PS TV's HDMI head is its display: its bridge stays.
 */
static int patch_display(void *fdt)
{
	fdt32_t steps[2] = { cpu_to_fdt32(hdmi_step[0]), cpu_to_fdt32(hdmi_step[1]) };
	int node, err;

	node = fdt_node_offset_by_compatible(fdt, -1, "sony,vita-display");
	if (node >= 0 && display_up) {
		err = fdt_setprop(fdt, node, "sony,iftu-clean", NULL, 0);
		if (err)
			return err;
	}
	if (sysroot_model_is_dolce())
		return 0;
	if (!hdmi_up) {
		node = fdt_node_offset_by_compatible(fdt, -1, "adi,adv7533");
		return node < 0 ? 0 : fdt_setprop_string(fdt, node, "status", "disabled");
	}
	if (node < 0)
		return node;
	return fdt_setprop(fdt, node, "sony,hdmi-mirror", steps, sizeof(steps));
}

/*
 * 64 bytes from DMAC5's true random number generator for /chosen's rng-seed: the kernel
 * credits it, so init's getrandom() does not wait for the pool (about 1 s without). The
 * generator's output is DMAC5's +0x3C, a new word on every read, with DMAC5 as the Vita OS
 * leaves it (clock selector 0, no gate SMC). Its one-shot RNG operation does not start from
 * here (SceSblSsMgr runs it as a DMA chain), and SMC 0x113, the secure clock gate, answers 1.
 */
#define DMAC5_TRNG		0xE041003C
#define RNG_SEED_WORDS		16

static int dmac5_rng(uint32_t seed[RNG_SEED_WORDS])
{
	for (unsigned i = 0; i < RNG_SEED_WORDS; i++) {
		unsigned j = 0;

		seed[i] = read32(DMAC5_TRNG);
		while (j < i && seed[j] != seed[i])
			j++;
		if (!seed[i] || j < i) {
			LOG("DMAC5's random number generator repeats or reads zero\n");
			return -1;
		}
	}
	return 0;
}

static int add_rng_seed(void *fdt, int chosen)
{
	uint32_t seed[RNG_SEED_WORDS];

	if (dmac5_rng(seed))
		return -FDT_ERR_INTERNAL;
	return fdt_setprop(fdt, chosen, "rng-seed", seed, sizeof(seed));
}

/*
 * This boot loader stays in memory under Linux, which returns to it to restart: its region
 * and the handoff after it reserved, its entry in /chosen (arch/arm/mach-vita/vita.c).
 * Reserved, not no-map: the kernel's first mapping runs from PHYS_OFFSET (0x40200000) to
 * its end and covers the region anyway, and a no-map hole there leaves the RAM below it a
 * memblock range inside the kernel's sections, which map_lowmem maps with a length below
 * zero (the kernel stopped after earlyfb). Linux never writes the region; it cleans and
 * empties the caches before it jumps here with the MMU off.
 */
static int patch_bootloader(void *fdt, int chosen)
{
	uint32_t size = (VITA_HANDOFF_OFFSET + handoff->size + 0xFFF) & ~0xFFFu;
	fdt32_t reg[2] = { cpu_to_fdt32(PAYLOAD_BASE), cpu_to_fdt32(size) };
	int rm, node, err;

	rm = fdt_path_offset(fdt, "/reserved-memory");
	if (rm < 0)
		return rm;
	node = fdt_add_subnode(fdt, rm, "bootloader@40300000");
	if (node < 0)
		return node;
	err = fdt_setprop(fdt, node, "reg", reg, sizeof(reg));
	if (!err)
		err = fdt_setprop_u32(fdt, chosen, "vita,bootloader-entry", PAYLOAD_BASE);
	return err;
}

/*
 * Sony's firmware the loader had the Vita OS decrypt (handoff.h), in the boot loader's
 * reserved region: /chosen vita,firmware (address, size) and vita,firmware-names, which
 * Linux serves as built-in firmware (arch/arm/mach-vita/firmware.c).
 */
static int patch_firmware(void *fdt, int chosen)
{
	fdt32_t reg[2 * VITA_HANDOFF_MAX_FIRMWARE];
	char names[VITA_HANDOFF_MAX_FIRMWARE * sizeof(handoff->firmware[0].name)];
	uint32_t i, len = 0;
	int err;

	if (!handoff->nr_firmware)
		return 0;
	for (i = 0; i < handoff->nr_firmware; i++) {
		const struct vita_handoff_firmware *f = &handoff->firmware[i];
		uint32_t n = strlen(f->name) + 1;

		reg[2 * i] = cpu_to_fdt32(PAYLOAD_BASE + VITA_HANDOFF_OFFSET + f->offset);
		reg[2 * i + 1] = cpu_to_fdt32(f->size);
		memcpy(names + len, f->name, n);
		len += n;
		LOG("Firmware: %s, %u bytes\n", f->name, f->size);
	}
	err = fdt_setprop(fdt, chosen, "vita,firmware", reg, 8 * handoff->nr_firmware);
	return err ? err : fdt_setprop(fdt, chosen, "vita,firmware-names", names, len);
}

static int patch_chosen(void *fdt, const struct sysroot_buffer *sysroot,
			uint32_t initrd_start, uint32_t initrd_size, uint32_t periphclk)
{
	int chosen, node, err;

	err = fdt_open_into(fdt, fdt, fdt_totalsize(fdt) + DTB_EXTRA_SPACE);
	if (err) {
		LOG("fdt_open_into: %s\n", fdt_strerror(err));
		return err;
	}

	chosen = fdt_path_offset(fdt, "/chosen");
	if (chosen < 0)
		chosen = fdt_add_subnode(fdt, 0, "chosen");
	if (chosen < 0) {
		LOG("/chosen: %s\n", fdt_strerror(chosen));
		return chosen;
	}

	err = fdt_setprop_string(fdt, chosen, "bootargs", cmdline);
	if (!err && initrd_size) {
		err = fdt_setprop_u32(fdt, chosen, "linux,initrd-start", initrd_start);
		if (!err)
			err = fdt_setprop_u32(fdt, chosen, "linux,initrd-end",
					      initrd_start + initrd_size);
	}
	if (err) {
		LOG("/chosen properties: %s\n", fdt_strerror(err));
		return err;
	}

	err = patch_memory(fdt, sysroot);
	if (err) {
		LOG("memory node: %s\n", fdt_strerror(err));
		return err;
	}
	err = patch_bootloader(fdt, chosen);
	if (err) {
		LOG("the boot loader's reserved memory: %s\n", fdt_strerror(err));
		return err;
	}
	err = patch_firmware(fdt, chosen);
	if (err) {
		LOG("/chosen firmware: %s\n", fdt_strerror(err));
		return err;
	}
	err = add_rng_seed(fdt, chosen);
	if (err) {
		LOG("/chosen rng-seed: %s\n", fdt_strerror(err));
		return err;
	}

	err = add_card_disks(fdt);
	if (err) {
		LOG("card disks: %s\n", fdt_strerror(err));
		return err;
	}

	/* The MPCore timers' clock follows the ARM clock */
	err = patch_display(fdt);
	if (err) {
		LOG("display node: %s\n", fdt_strerror(err));
		return err;
	}

	node = fdt_path_offset(fdt, "/periphclk");
	if (periphclk && node >= 0) {
		err = fdt_setprop_u32(fdt, node, "clock-frequency", periphclk);
		if (err) {
			LOG("/periphclk: %s\n", fdt_strerror(err));
			return err;
		}
	}

	return fdt_pack(fdt);
}

static uint32_t periphclk;

/* A boot image: a partition of the card's emmc.img */
struct boot_src {
	const struct vita_handoff_disk *disk;
	uint64_t base, size;
};

static int src_read(const struct boot_src *s, uint64_t off, uintptr_t addr, uint32_t len)
{
	if (off > s->size || len > s->size - off)
		return -1;
	return disk_read(s->disk, s->base + off, addr, len);
}

/* A boot image partition of the card (boot, recovery) as a boot source */
static int card_boot_src(struct boot_src *src, const char *part)
{
	src->disk = find_disk("emmc");
	if (!src->disk) {
		LOG("The handoff maps no emmc.img\n");
		return -1;
	}
	if (gpt_find(src->disk, part, &src->base, &src->size))
		return -1;
	LOG("Partition %s: %u KiB at %u KiB\n", part, (unsigned)(src->size >> 10),
	    (unsigned)(src->base >> 10));
	return 0;
}

/* androidboot.serialno= from cmdline.txt (Android's and TWRP's gadget use it too) */
static const char *board_serial(void)
{
	static const char key[] = "androidboot.serialno=";
	static char serial[32];
	const char *c = handoff->cmdline, *end = c + strnlen(c, sizeof(handoff->cmdline));

	if (serial[0])
		return serial;
	for (const char *p = c; p + sizeof(key) - 1 <= end; p++) {
		size_t n = 0;

		if ((p != c && p[-1] != ' ') || strncmp(p, key, sizeof(key) - 1))
			continue;
		p += sizeof(key) - 1;
		while (p + n < end && p[n] != ' ' && p[n] != '\n' && p[n] != '\r' &&
		       n < sizeof(serial) - 1)
			n++;
		memcpy(serial, p, n);
		serial[n] = 0;
		break;
	}
	if (!serial[0])
		snprintf(serial, sizeof(serial), "vita%08x", (unsigned)sysroot_get_hw_info());
	return serial;
}

static void append_default_serial(char *buf, size_t cap)
{
	static const char key[] = "androidboot.serialno=";
	size_t len = strlen(buf), klen = sizeof(key) - 1;

	for (size_t i = 0; i + klen <= len; i++) {
		if ((i == 0 || buf[i - 1] == ' ') && !strncmp(buf + i, key, klen))
			return;
	}
	snprintf(buf + len, cap - len, "%s%s%s",
		 len && buf[len - 1] != ' ' ? " " : "", key, board_serial());
}

/*
 * The partition files (emmc.parts) are mapped one after another, so a file
 * that is not its partition's size moves every partition after it: the
 * GPT's backup header must be the mapped disk's last sector.
 */
static int check_emmc_size(void)
{
	const struct vita_handoff_disk *emmc = find_disk("emmc");
	const struct vita_handoff_extent *e;
	uint64_t sectors = 0, backup;
	uint8_t gpt[92];

	if (!emmc) {
		LOG("The handoff maps no emmc.img\n");
		return -1;
	}
	e = &handoff->extents[emmc->first_extent];
	for (uint32_t i = 0; i < emmc->nr_extents; i++)
		sectors += e[i].count;
	if (disk_read(emmc, SECTOR_SIZE, (uintptr_t)gpt, sizeof(gpt)) ||
	    memcmp(gpt, "EFI PART", 8)) {
		LOG("emmc: no GPT\n");
		return -1;
	}
	memcpy(&backup, gpt + 0x20, 8);
	if (backup + 1 != sectors) {
		LOG("emmc maps %u sectors where its GPT has %u: a partition file in "
		    "ux0:data/android is not its partition's size (a raw image copied "
		    "over a splitemmc.py piece?). Copy the set's pieces again.\n",
		    (unsigned)sectors, (unsigned)(backup + 1));
		return -1;
	}
	return 0;
}

/*
 * The card the handoff's extents address, the memory card or the SD card in the game card
 * slot; exfat.c's too. The boot loader only reads it (U-Boot's fastboot writes).
 */
int card_read(uint32_t sector, void *buf, uint32_t count)
{
	if (handoff->card == VITA_HANDOFF_CARD_SD)
		return sd_read_sectors(sector, buf, count);
	return msif_read_sectors(sector, buf, count);
}

int card_write(uint32_t sector, const void *buf, uint32_t count)
{
	LOG("The boot loader does not write the card (sector %u)\n", (unsigned)sector);
	return -1;
}

static int fsck_write_sectors(uint32_t sector, const void *buf, uint32_t count)
{
	if (handoff->card == VITA_HANDOFF_CARD_SD)
		return sd_write_sectors(sector, buf, count);
	return msif_write_sectors(sector, buf, count);
}

static void fsck_log_msg(const char *msg)
{
	LOG("%s", msg);
}

struct fsck_bar_state {
	int active;
	int y;
	int last_fill;
	const char *last_phase;
	uint32_t last_us;
};

static struct fsck_bar_state fsck_bar;

static void fb_fill_rect(int x, int y, int w, int h, uint32_t color)
{
	const struct display_config *cfg = display_get_current_config();
	uint32_t *fb;

	if (!display_up || !cfg || !cfg->addr || w <= 0 || h <= 0)
		return;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x >= (int)cfg->width || y >= (int)cfg->height)
		return;
	if (x + w > (int)cfg->width)
		w = (int)cfg->width - x;
	if (y + h > (int)cfg->height)
		h = (int)cfg->height - y;
	fb = (uint32_t *)cfg->addr;
	for (int row = 0; row < h; row++) {
		uint32_t *p = fb + (y + row) * cfg->pitch + x;

		for (int col = 0; col < w; col++)
			p[col] = color;
	}
}

static void fsck_progress_cb(const char *phase, uint32_t done, uint32_t total)
{
	const uint32_t systime = 0xE20B6000;
	const uint32_t color_bg = 0xFF000000u;
	const uint32_t color_border = 0xFFAAAAAAu;
	const uint32_t color_track = 0xFF222222u;
	const uint32_t color_fill = 0xFF66CC33u;	/* RGBA8(0x33, 0xCC, 0x66, 0xFF) */
	const struct display_config *cfg;
	int bar_x = 10, bar_w, bar_h = 20, inner_w, fill = 0, pct = 0;
	uint32_t now;
	char label[64];

	if (!display_up)
		return;
	cfg = display_get_current_config();
	if (!cfg || !cfg->width)
		return;
	bar_w = (int)cfg->width - 20;
	if (bar_w < 64)
		return;
	inner_w = bar_w - 4;
	if (total > 0) {
		if (done > total)
			done = total;
		fill = (int)(((uint64_t)done * (uint64_t)inner_w) / (uint64_t)total);
		pct = (int)(((uint64_t)done * 100u) / (uint64_t)total);
	}
	now = read32(systime);
	if (fsck_bar.active && phase == fsck_bar.last_phase &&
	    fill == fsck_bar.last_fill && done != total &&
	    (now - fsck_bar.last_us) < 100000u)
		return;
	if (!fsck_bar.active) {
		fsck_bar.active = 1;
		fsck_bar.y = console_y + 20;
		if (fsck_bar.y + 42 > (int)cfg->height)
			fsck_bar.y = (int)cfg->height - 44;
		else
			console_y = fsck_bar.y + 40;
		fsck_bar.last_fill = -1;
	}
	fsck_bar.last_phase = phase;
	fsck_bar.last_fill = fill;
	fsck_bar.last_us = now;

	if (total > 0)
		snprintf(label, sizeof(label), "%s: %d%%", phase, pct);
	else
		snprintf(label, sizeof(label), "%s...", phase);

	fb_fill_rect(bar_x, fsck_bar.y, bar_w, 18, color_bg);
	font_draw_string(bar_x, fsck_bar.y, WHITE, label);
	fb_fill_rect(bar_x, fsck_bar.y + 22, bar_w, bar_h, color_border);
	fb_fill_rect(bar_x + 2, fsck_bar.y + 24, inner_w, bar_h - 4, color_track);
	if (fill > 0)
		fb_fill_rect(bar_x + 2, fsck_bar.y + 24, fill, bar_h - 4, color_fill);
}

static const struct exfat_fsck_ops fsck_ops = {
	.read_sectors = card_read,
	.write_sectors = fsck_write_sectors,
	.log = fsck_log_msg,
	.progress = fsck_progress_cb,
};

/*
 * Reads ux0:data/android/<name> to dst, whole sectors, max bytes at most: 0 and its length
 * in *len, 1 when there is no such file, -1 on errors (logged)
 */
static int card_file_load(const char *name, void *dst, uint32_t max, uint32_t *len)
{
	char path[64];
	struct exfat_file f;
	int err;

	if (strlen(CARD_DIR) + strlen(name) + 1 > sizeof(path)) {
		LOG("ux0:%s%s: the name is too long\n", CARD_DIR, name);
		return -1;
	}
	if (exfat_mount(handoff->ux0, EXFAT_BITMAP, EXFAT_BITMAP_SIZE)) {
		LOG("Cannot read the card's ux0 exFAT volume\n");
		return -1;
	}
	memcpy(path, CARD_DIR, strlen(CARD_DIR));
	memcpy(path + strlen(CARD_DIR), name, strlen(name) + 1);
	err = exfat_lookup(path, &f);
	if (err > 0)
		return 1;
	if (err) {
		LOG("ux0:%s: reading the card failed\n", path);
		return -1;
	}
	if (f.directory || !f.length || f.length > max - (SECTOR_SIZE - 1)) {
		LOG("ux0:%s: not a file of 1 to %u bytes\n", path, max - (SECTOR_SIZE - 1));
		return -1;
	}
	if (exfat_file_read(&f, 0, dst, (uint32_t)(f.length + SECTOR_SIZE - 1) / SECTOR_SIZE)) {
		LOG("ux0:%s: reading the card failed\n", path);
		return -1;
	}
	*len = (uint32_t)f.length;
	return 0;
}

enum boot_mode { BOOT_NORMAL, BOOT_RECOVERY, BOOT_UBOOT_LINUX };

static int run_uboot(const struct sysroot_buffer *sysroot, enum boot_mode *mode);

/* U-Boot picks what boots; a restart's reason goes to it (uboot_info_build) */
static int boot_mode(const struct sysroot_buffer *sysroot, enum boot_mode *mode)
{
	int err = run_uboot(sysroot, mode);

	if (err > 0)
		LOG("ux0:data/android/%s is missing: copy U-Boot there (u-boot.bin from "
		    "bootable/u-boot, the vita defconfig). It picks what boots.\n", UBOOT_FILE);
	if (err)
		return -1;
	LOG("Boot mode: %s (U-Boot)\n", *mode == BOOT_RECOVERY ? "recovery" :
	    *mode == BOOT_UBOOT_LINUX ? "U-Boot's kernel" : "boot");
	return 0;
}

/* Loads a boot image. Returns the kernel entry, or 0. */
static uintptr_t load_android(const struct sysroot_buffer *sysroot, const struct boot_src *src,
			      uintptr_t *dtb_out)
{
	uint64_t size = src->size, off;
	uint32_t page;
	void *dtb_dst = NULL;

	if (src_read(src, 0, (uintptr_t)&hdr, sizeof(hdr)) ||
	    memcmp(hdr.magic, BOOT_MAGIC, BOOT_MAGIC_SIZE)) {
		LOG("The %s holds no Android boot image\n", src->disk ? "partition" : "download");
		return 0;
	}

	LOG("Boot image header: kernel %u at 0x%08X, ramdisk %u, second %u, page %u\n",
	    hdr.kernel_size, hdr.kernel_addr, hdr.ramdisk_size, hdr.second_size, hdr.page_size);
	page = hdr.page_size;
	if (page < 2048 || (page & (page - 1))) {
		LOG("Bad page size %u\n", page);
		return 0;
	}
	/* the header page, then each part rounded up to whole pages */
	if (page + (((uint64_t)hdr.kernel_size + page - 1) / page +
		    ((uint64_t)hdr.ramdisk_size + page - 1) / page +
		    ((uint64_t)hdr.second_size + page - 1) / page) * page > size) {
		LOG("The boot image is larger than its %s\n", src->disk ? "partition" : "download");
		return 0;
	}

	if (!range_ok("kernel", hdr.kernel_addr, hdr.kernel_size + ZIMAGE_WORK) ||
	    !range_ok("ramdisk", hdr.ramdisk_addr, hdr.ramdisk_size) ||
	    !range_ok("DTB", hdr.second_addr, DTB_MAX_SIZE) ||
	    !range_ok("DTB list", SCRATCH_ADDR, hdr.second_size + DTB_MAX_SIZE))
		return 0;
	if (hdr.kernel_addr < LINUX_PHYS) {
		LOG("zImage at 0x%08X is below the decompressed kernel at 0x%08X\n",
		    hdr.kernel_addr, LINUX_PHYS);
		return 0;
	}

	{
		const struct region r[] = {
			{ "the boot loader and handoff", PAYLOAD_BASE,
			  VITA_HANDOFF_OFFSET + handoff->size },
			{ "Venezia's image window", VENEZIA_WINDOW, VENEZIA_WINDOW_SIZE },
			{ "the decompressed kernel", LINUX_PHYS, hdr.kernel_addr - LINUX_PHYS },
			{ "the zImage", hdr.kernel_addr, hdr.kernel_size + ZIMAGE_WORK },
			{ "the ramdisk", hdr.ramdisk_addr, hdr.ramdisk_size },
			{ "the DTB", hdr.second_addr, DTB_MAX_SIZE },
			{ "the DTB list", SCRATCH_ADDR, hdr.second_size },
		};

		if (!regions_apart(r, sizeof(r) / sizeof(r[0])))
			return 0;
	}

	/* kernel */
	off = page;
	if (src_read(src, off, hdr.kernel_addr, hdr.kernel_size)) {
		LOG("Reading the kernel failed\n");
		return 0;
	}
	LOG("Kernel: %dKiB at 0x%08X\n", hdr.kernel_size / 1024, hdr.kernel_addr);

	/* ramdisk (none with system as root) */
	off += (hdr.kernel_size + page - 1) / page * page;
	if (hdr.ramdisk_size) {
		if (src_read(src, off, hdr.ramdisk_addr, hdr.ramdisk_size)) {
			LOG("Reading the ramdisk failed\n");
			return 0;
		}
		LOG("Ramdisk: %dKiB at 0x%08X\n", hdr.ramdisk_size / 1024, hdr.ramdisk_addr);
	}

	/* second: the DTB list */
	off += (hdr.ramdisk_size + page - 1) / page * page;
	if (hdr.second_size) {
		if (src_read(src, off, SCRATCH_ADDR, hdr.second_size)) {
			LOG("Reading the DTB list failed\n");
			return 0;
		}
		dtb_dst = select_dtb(sysroot, (const void *)SCRATCH_ADDR, hdr.second_size,
				     (void *)hdr.second_addr);
	}
	if (!dtb_dst)
		return 0;

	/* kernel command line: cmdline + extra_cmdline + cmdline.txt */
	memcpy(cmdline, hdr.cmdline, BOOT_ARGS_SIZE);
	cmdline[BOOT_ARGS_SIZE - 1] = '\0';
	if (hdr.extra_cmdline[0]) {
		size_t len = strlen(cmdline);

		memcpy(cmdline + len, hdr.extra_cmdline, BOOT_EXTRA_ARGS_SIZE);
		cmdline[len + BOOT_EXTRA_ARGS_SIZE - 1] = '\0';
	}
	append_cmdline_txt();
	append_default_serial(cmdline, sizeof(cmdline));
	LOG("cmdline: see UART\n");
	uart_print(0, cmdline);
	uart_print(0, "\n");
	uart1_print(cmdline);
	uart1_print("\n");

	if (patch_chosen(dtb_dst, sysroot, hdr.ramdisk_addr, hdr.ramdisk_size, periphclk))
		return 0;

	*dtb_out = (uintptr_t)dtb_dst;

	return hdr.kernel_addr;
}

/* The card's power off, the one the handoff names (the memory card without one) */
static void card_power_off(void)
{
	if (handoff && handoff->card == VITA_HANDOFF_CARD_SD)
		sd_power_off();
	else
		syscon_msif_set_power(0);
}

static void syscon_set_power_mode(uint8_t mode, uint32_t wake_mask);
static void __attribute__((noreturn)) sony_power_mode(uint8_t mode);

/*
 * A cold reset into the Vita OS. The card goes off first: the reset leaves its power on,
 * and a card this loader authenticated and runs on the 4-bit bus at 60 MHz was not one the
 * Vita OS could take up again (no ux0 after a fastboot reboot, DevKit tbk118).
 */
static void restart_vita_os(void)
{
	card_power_off();
	wait_us(100000);
	syscon_set_power_mode(SYSCON_RESET_TYPE_COLD_RESET, 0);
	sony_power_mode(SYSCON_RESET_TYPE_COLD_RESET);
}

/*
 * ScePower's resume context, 0x68 bytes (docs/syscon.md, Power): Sony's resume trampoline
 * loads TTBR0, TTBCR, VBAR and CONTEXTIDR from it and calls func on every core.
 */
struct resume_context {
	uint32_t size, unk04, buff, func;
	uint32_t sctlr, actlr, cpacr, ttbr0, ttbr1, ttbcr, dacr, prrr, nmrr, vbar;
	uint32_t contextidr, tpidrurw, tpidruro, tpidrprw;
	uint32_t unk48[6];
	uint64_t time;
};

extern void resume_entry(void);
extern uint32_t resume_sync[3];
extern unsigned char vectors[];

static uint32_t resume_table[4096] __attribute__((aligned(16384)));
static struct resume_context resume_ctx __attribute__((aligned(64)));
static uint32_t resume_buff[32];

#define SYSCON_CMD_POWER_MODE	0x00C0
#define POWER_MODE_OFF		0x00
#define POWER_MODE_STANDBY	0x01
#define POWER_MODE_SOFT_RESET	0x11	/* suspend and resume at once */
#define POWER_WAKE_MASK		0x8002u	/* ScePower's; the packet carries its complement */
#define SECTION_NORMAL_NC	0x91402u	/* the trampoline's own entries */
#define SECTION_STRONG		0x90402u

/*
 * A restart, or a suspend to RAM, as the Vita OS's suspend goes: the context's address in
 * Syscon scratchpad +0x0C, then ScePower's secure calls (sony_power_mode): SMC 0x11A puts CDRAM
 * and the DRAM in self refresh and sends Ernie the power change, mode 0x11 (off and on at once)
 * or standby (off until the power button). The secure kernel loader resumes, and its trampoline
 * enters resume_entry on every core through the identity table here, which also maps what the
 * trampoline itself runs from (0x80000000 and 0 to the scratchpad, 0xE2000000). This boot loader
 * starts again as from the Vita-side loader, every device reset; image_sum() checks it came back
 * whole. A suspend then goes back to Linux (main: WARM_SUSPEND).
 */
/* The code, read-only data and .data as loaded: what a restart runs again from the DRAM */
static uint32_t image_sum(const uint8_t *data)
{
	const uint32_t *w = (const uint32_t *)PAYLOAD_BASE;
	uint32_t i, sum = 0, n = (uint32_t)(_data_start - (unsigned char *)PAYLOAD_BASE) / 4;

	for (i = 0; i < n; i++)
		sum = (sum << 1 | sum >> 31) ^ w[i];
	for (i = 0; i < (uint32_t)(_data_end - _data_start); i++)
		sum = (sum << 1 | sum >> 31) ^ data[i];
	return sum;
}

/*
 * Syscon 0x00C0, the power-state change ScePower ends a suspend or power-off with, sent
 * through this loader's Syscon driver. Ernie answers, then acts within a few milliseconds.
 * Mode 0 with no wake source is kscePowerRequestShutdown's power-off.
 */
static void syscon_set_power_mode(uint8_t mode, uint32_t wake_mask)
{
	uint8_t tx[SYSCON_TX_HEADER_SIZE + 4] = {
		SYSCON_CMD_POWER_MODE & 0xFF, SYSCON_CMD_POWER_MODE >> 8, 5, mode,
		~wake_mask & 0xFF, ~wake_mask >> 8 & 0xFF, ~wake_mask >> 16 & 0xFF
	};
	uint8_t rx[32] = { 0 };

	syscon_transfer(tx, sizeof(tx), rx, sizeof(rx));
	wait_us(1000000);
	LOG("Syscon power mode 0x%02X: answered %02X %02X, result 0x%02X, and the power stayed\n",
	    mode, rx[SYSCON_RX_STATUS_LO], rx[SYSCON_RX_STATUS_HI], rx[SYSCON_RX_RESULT]);
}

/*
 * ScePower's power change, as retail 3.60 makes it (traced in the Vita QEMU emulator; the Vita emulator
 * docs/syscon.md, Power): SMC 0x13C with r0 4 (the secure kernel's command 0x401, the Cmep's
 * module suspend), SMC 0x110 stopping buses 1 and 0 (the GPU), CPUs 1-3 each through SMC 0x10F,
 * then SMC 0x11A from this core. Without the first three, SMC 0x11A never took effect from
 * here (DevKit tbk135-143, smc1-6); with them it did (smc7, smc8).
 */
static void __attribute__((noreturn)) sony_power_mode(uint8_t mode)
{
	volatile uint32_t *slot = (uint32_t *)CPU123_WAIT_BASE;
	uint32_t i, r;

	r = smc4(0x13C, 4, 0, 0, 0);
	if (r)
		LOG("SMC 0x13C(4): 0x%08X\n", r);
	smc4(0x110, 1, 0, 0, 0);
	smc4(0x110, 0, 0, 0, 0);
	for (i = 1; i < 4; i++)
		slot[i] = (uint32_t)park_for_power_change;
	dsb();
	asm volatile("sev");
	for (i = 0; i < 1000 && !(power_parked[1] && power_parked[2] && power_parked[3]); i++)
		wait_us(1000);
	if (i == 1000)
		LOG("CPUs 1-3 through SMC 0x10F: %u %u %u\n", power_parked[1], power_parked[2],
		    power_parked[3]);
	smc4(0x11A, mode, POWER_WAKE_MASK, 0, 0);
	LOG("SMC 0x11A mode 0x%02X returned\n", mode);
	while (1)
		wfe();
}

static void __attribute__((noreturn)) restart_through_resume(enum warm_reason reason)
{
	struct warm_save *save = (struct warm_save *)WARM_SAVE;
	uint32_t ctx = (uint32_t)&resume_ctx, i;

	for (i = 0; i < 4096; i++)
		resume_table[i] = 0;
	for (i = 0x400; i < 0x800; i++)	/* DRAM */
		resume_table[i] = i << 20 | SECTION_NORMAL_NC;
	resume_table[0x000] = 0x00000000 | SECTION_NORMAL_NC;
	resume_table[0x1F0] = 0x1F000000 | SECTION_NORMAL_NC;
	resume_table[0x800] = 0x1F000000 | SECTION_NORMAL_NC;
	resume_table[0xE20] = 0xE2000000 | SECTION_STRONG;

	memset(&resume_ctx, 0, sizeof(resume_ctx));
	resume_ctx.size = sizeof(resume_ctx);
	resume_ctx.buff = (uint32_t)resume_buff;
	resume_ctx.func = (uint32_t)resume_entry;
	resume_ctx.sctlr = 0x00C5187D;	/* MMU, caches, branch prediction; ARM, low vectors */
	asm volatile("mrc p15, 0, %0, c1, c0, 1" : "=r"(resume_ctx.actlr));
	resume_ctx.cpacr = 0x00F00000;
	resume_ctx.ttbr0 = (uint32_t)resume_table;
	resume_ctx.ttbr1 = (uint32_t)resume_table;
	resume_ctx.dacr = 0x55555555;
	resume_ctx.vbar = (uint32_t)vectors;
	for (i = 0; i < 3; i++)
		resume_sync[i] = 0;
	save->reason = reason;
	save->image_sum = image_sum(save->data);
	dsb();

	LOG("Restarting for %s: resume context at 0x%08X\n", warm_reason_name[reason], ctx);
	/* The card off first, as restart_vita_os: the restarted loader brings it up again */
	card_power_off();
	wait_us(100000);
	syscon_scratchpad_write(0x0C, &ctx, sizeof(ctx));
	if ((sysroot_get_hw_info() & 0xFF0000) >= 0x400000)
		syscon_short_command_write(0x89E, 1, 1);
	/* the last line out before the power goes */
	wait_us(20000);
	sony_power_mode(reason == WARM_SUSPEND ? POWER_MODE_STANDBY : POWER_MODE_SOFT_RESET);
}

/*
 * U-Boot, the boot menu (LineageOS bootable/u-boot, board/sony/vita), from
 * ux0:data/android/u-boot.bin. It is called with r2 = the boot information, a device
 * tree: /memory reg, the DRAM it may use; /chosen vita,return, where it hands back
 * (start.s uboot_return) with its choice; /framebuffer, the display set up here, if one
 * is. For booting Linux itself it also has the kernel's /msif children and the reserved
 * region (as add_msif_disks and patch_bootloader make them) and, in /chosen,
 * cmdline.txt, the model, the serial, the MPCore timers' clock, the HDMI mirror's
 * steps and a restart's reason. This boot loader's image and handoff are reserved in
 * U-Boot's own device tree;
 * its stack is in the scratchpad. A kernel U-Boot loaded (extlinux) comes back as
 * UBOOT_LINUX with struct uboot_linux (U-Boot's board/sony/vita/vita.c) and boots from
 * here, as Android does.
 */
/* UBOOT_RESTART_OS: U-Boot's fastboot rewrote a card file, so the handoff's map is stale */
enum uboot_choice { UBOOT_ANDROID, UBOOT_RECOVERY, UBOOT_FASTBOOT, UBOOT_REBOOT,
		    UBOOT_POWER_OFF, UBOOT_LINUX, UBOOT_RESTART_OS };

/* Where U-Boot loaded a kernel: the zImage, its DTB (bootargs in /chosen), the initrd */
struct uboot_linux {
	uint32_t entry, fdt, initrd_start, initrd_end;
};

static struct uboot_linux uboot_linux;

/* r0 = the choice (low word), r1 = UBOOT_LINUX's struct uboot_linux (high word) */
extern uint64_t uboot_call(uint32_t entry, const void *info);
extern void uboot_return(int choice, const struct uboot_linux *linux_image);

/* The handoff's 256 extents take 2 KiB of cells */
static uint8_t uboot_info[0x4000] __attribute__((aligned(8)));

/* vita,restart: the restart's reason as U-Boot's boot selection names it */
static const char *const warm_reason_key[] = { "reboot", "recovery", "bootloader" };

static int uboot_info_build(const struct sysroot_buffer *sysroot, uint32_t ram_base,
			    uint32_t ram_size)
{
	void *fdt = uboot_info;
	fdt32_t reg[2] = { cpu_to_fdt32(ram_base), cpu_to_fdt32(ram_size) };
	const char *compat = model_compatible(sysroot);
	char text[sizeof(handoff->cmdline) + 64];
	size_t text_len = strnlen(handoff->cmdline, sizeof(handoff->cmdline));
	int err, chosen;

	memcpy(text, handoff->cmdline, text_len);
	text[text_len] = '\0';
	append_default_serial(text, sizeof(text));

	err = fdt_create(fdt, sizeof(uboot_info));
	err = err ? err : fdt_finish_reservemap(fdt);
	err = err ? err : fdt_begin_node(fdt, "");
	err = err ? err : fdt_property_u32(fdt, "#address-cells", 1);
	err = err ? err : fdt_property_u32(fdt, "#size-cells", 1);
	err = err ? err : fdt_begin_node(fdt, "memory");
	err = err ? err : fdt_property_string(fdt, "device_type", "memory");
	err = err ? err : fdt_property(fdt, "reg", reg, sizeof(reg));
	err = err ? err : fdt_end_node(fdt);
	err = err ? err : fdt_begin_node(fdt, "chosen");
	err = err ? err : fdt_property_u32(fdt, "vita,return", (uint32_t)uboot_return);
	err = err ? err : fdt_property_string(fdt, "vita,cmdline", text);
	err = err ? err : fdt_property_string(fdt, "vita,serial", board_serial());
	if (compat)
		err = err ? err : fdt_property_string(fdt, "vita,compatible", compat);
	if (periphclk)
		err = err ? err : fdt_property_u32(fdt, "vita,periphclk", periphclk);
	if (display_up)
		err = err ? err : fdt_property(fdt, "vita,iftu-clean", NULL, 0);
	if (hdmi_up) {
		fdt32_t steps[2] = { cpu_to_fdt32(hdmi_step[0]), cpu_to_fdt32(hdmi_step[1]) };

		err = err ? err : fdt_property(fdt, "vita,hdmi-mirror", steps, sizeof(steps));
	}
	if (restarted && restart_reason <= WARM_BOOTLOADER)
		err = err ? err : fdt_property_string(fdt, "vita,restart",
						      warm_reason_key[restart_reason]);
	err = err ? err : fdt_end_node(fdt);
	if (display_up) {
		const struct display_config *fb = display_get_current_config();
		fdt32_t fb_reg[2] = { cpu_to_fdt32(fb->addr),
				      cpu_to_fdt32(fb->pitch * fb->height * 4) };

		err = err ? err : fdt_begin_node(fdt, "framebuffer");
		err = err ? err : fdt_property_string(fdt, "compatible", "simple-framebuffer");
		err = err ? err : fdt_property(fdt, "reg", fb_reg, sizeof(fb_reg));
		err = err ? err : fdt_property_u32(fdt, "width", fb->width);
		err = err ? err : fdt_property_u32(fdt, "height", fb->height);
		err = err ? err : fdt_property_u32(fdt, "stride", fb->pitch * 4);
		err = err ? err : fdt_property_string(fdt, "format", "a8b8g8r8");
		err = err ? err : fdt_end_node(fdt);
	}
	/* after /chosen, so that their children leave its offset alone */
	err = err ? err : fdt_begin_node(fdt, "reserved-memory");
	err = err ? err : fdt_property_u32(fdt, "#address-cells", 1);
	err = err ? err : fdt_property_u32(fdt, "#size-cells", 1);
	err = err ? err : fdt_property(fdt, "ranges", NULL, 0);
	err = err ? err : fdt_end_node(fdt);
	err = err ? err : fdt_begin_node(fdt, "msif");
	err = err ? err : fdt_property_string(fdt, "compatible", "vita,msif");
	err = err ? err : fdt_end_node(fdt);
	err = err ? err : fdt_end_node(fdt);
	err = err ? err : fdt_finish(fdt);
	err = err ? err : fdt_open_into(fdt, fdt, sizeof(uboot_info));
	chosen = err ? err : fdt_path_offset(fdt, "/chosen");
	err = chosen < 0 ? chosen : patch_bootloader(fdt, chosen);
	err = err ? err : patch_firmware(fdt, chosen);
	err = err ? err : add_info_disks(fdt);
	err = err ? err : fdt_pack(fdt);
	if (err)
		LOG("U-Boot's boot information: %s\n", fdt_strerror(err));
	return err;
}

/* 0: the menu picked *mode; 1: the card has no U-Boot; -1: an error (logged) */
static int run_uboot(const struct sysroot_buffer *sysroot, enum boot_mode *mode)
{
	static const char *const choice_name[] = { "Android", "recovery", "fastboot",
						   "reboot", "power off", "Linux",
						   "restart through the Vita OS" };
	uint32_t len, end = sysroot->dram_base_paddr + sysroot->dram_size;
	uint64_t ret;
	int err, choice;

	err = card_file_load(UBOOT_FILE, (void *)UBOOT_BASE, UBOOT_MAX, &len);
	if (err)
		return err;
	if ((sysroot->dram_base_paddr != 0x40000000 && sysroot->dram_base_paddr != RAM_START) ||
	    (end != 0x60000000 && end != 0x80000000)) {
		LOG("Unexpected DRAM: %u MiB at 0x%08X\n", sysroot->dram_size >> 20,
		    sysroot->dram_base_paddr);
		return -1;
	}
	if (uboot_info_build(sysroot, RAM_START, end - RAM_START))
		return -1;

	LOG("U-Boot: ux0:data/android/%s, %u KiB, the boot menu\n", UBOOT_FILE, len >> 10);
	ret = uboot_call(UBOOT_BASE, uboot_info);
	choice = (int)(uint32_t)ret;
	if (choice < UBOOT_ANDROID || choice > UBOOT_RESTART_OS) {
		LOG("U-Boot handed back an unknown choice %d\n", choice);
		return -1;
	}
	LOG("Back from U-Boot: %s\n", choice_name[choice]);
	switch (choice) {
	case UBOOT_RESTART_OS:
		/* the Vita-side loader maps the rewritten files again */
		restart_vita_os();
		return -1;
	case UBOOT_REBOOT:
		restart_through_resume(WARM_REBOOT);
	case UBOOT_POWER_OFF:
		syscon_set_power_mode(POWER_MODE_OFF, 0);
		return -1;
	case UBOOT_RECOVERY:
		*mode = BOOT_RECOVERY;
		break;
	case UBOOT_FASTBOOT:
		LOG("U-Boot handed back fastboot, which the boot loader no longer has: copy a "
		    "newer u-boot.bin (its fastboot is its own)\n");
		return -1;
	case UBOOT_LINUX:
		/* U-Boot's memory is free from here on: the copy first */
		memcpy(&uboot_linux, (const void *)(uint32_t)(ret >> 32), sizeof(uboot_linux));
		LOG("U-Boot's kernel at 0x%08X, DTB at 0x%08X, initrd 0x%08X-0x%08X\n",
		    uboot_linux.entry, uboot_linux.fdt, uboot_linux.initrd_start,
		    uboot_linux.initrd_end);
		*mode = BOOT_UBOOT_LINUX;
		break;
	default:
		*mode = BOOT_NORMAL;
		break;
	}
	return 0;
}

#define ZIMAGE_MAGIC	0x016F2818

/*
 * The kernel U-Boot loaded (an extlinux entry), where U-Boot put it: a zImage, its DTB
 * with the entry's bootargs in /chosen, an initrd if any. Checked as a boot image's
 * pieces, and the DTB patched as Android's (patch_chosen). Returns the kernel entry, or 0.
 */
static uintptr_t load_uboot_linux(const struct sysroot_buffer *sysroot, uintptr_t *dtb_out)
{
	const struct uboot_linux *l = &uboot_linux;
	uint32_t initrd_size = l->initrd_end - l->initrd_start;
	const volatile uint32_t *zimage = (const uint32_t *)l->entry;
	void *fdt = (void *)l->fdt;
	uint32_t zsize;
	const char *args;
	int chosen, len;

	if (l->initrd_end < l->initrd_start || !range_ok("kernel", l->entry, 0x30) ||
	    !range_ok("DTB", l->fdt, DTB_MAX_SIZE) ||
	    (initrd_size && !range_ok("initrd", l->initrd_start, initrd_size)))
		return 0;
	if (zimage[9] != ZIMAGE_MAGIC || zimage[11] < zimage[10]) {
		LOG("U-Boot's kernel at 0x%08X is no zImage\n", l->entry);
		return 0;
	}
	zsize = zimage[11] - zimage[10];
	if (!range_ok("zImage", l->entry, zsize + ZIMAGE_WORK))
		return 0;
	if (l->entry < LINUX_PHYS) {
		LOG("zImage at 0x%08X is below the decompressed kernel at 0x%08X\n", l->entry,
		    LINUX_PHYS);
		return 0;
	}
	{
		const struct region r[] = {
			{ "the boot loader and handoff", PAYLOAD_BASE,
			  VITA_HANDOFF_OFFSET + handoff->size },
			{ "Venezia's image window", VENEZIA_WINDOW, VENEZIA_WINDOW_SIZE },
			{ "the decompressed kernel", LINUX_PHYS, l->entry - LINUX_PHYS },
			{ "the zImage", l->entry, zsize + ZIMAGE_WORK },
			{ "the initrd", l->initrd_start, initrd_size },
			{ "the DTB", l->fdt, DTB_MAX_SIZE },
		};

		if (!regions_apart(r, sizeof(r) / sizeof(r[0])))
			return 0;
	}
	if (fdt_check_header(fdt) || fdt_totalsize(fdt) + DTB_EXTRA_SPACE > DTB_MAX_SIZE) {
		LOG("U-Boot's DTB at 0x%08X is no device tree, or over %u KiB\n", l->fdt,
		    (DTB_MAX_SIZE - DTB_EXTRA_SPACE) >> 10);
		return 0;
	}
	LOG("Kernel: %dKiB at 0x%08X (U-Boot)\n", zsize / 1024, l->entry);
	if (initrd_size)
		LOG("Ramdisk: %dKiB at 0x%08X (U-Boot)\n", initrd_size / 1024, l->initrd_start);

	/* the command line is the entry's: cmdline.txt is Android's */
	chosen = fdt_path_offset(fdt, "/chosen");
	args = chosen < 0 ? NULL : fdt_getprop(fdt, chosen, "bootargs", &len);
	if (!args)
		len = 0;
	if (len > (int)sizeof(cmdline)) {
		LOG("U-Boot's bootargs are over %u bytes\n", (unsigned)sizeof(cmdline));
		return 0;
	}
	cmdline[0] = '\0';
	if (len) {
		memcpy(cmdline, args, len);
		cmdline[len - 1] = '\0';
	}
	LOG("cmdline: see UART\n");
	uart_print(0, cmdline);
	uart_print(0, "\n");
	uart1_print(cmdline);
	uart1_print("\n");

	if (patch_chosen(fdt, sysroot, l->initrd_start, initrd_size, periphclk))
		return 0;
	*dtb_out = l->fdt;
	return l->entry;
}

int main(struct sysroot_buffer *sysroot, uint32_t magic, uint32_t reason, uint32_t resume)
{
	struct warm_save *save = (struct warm_save *)WARM_SAVE;
	unsigned int *bss;
	unsigned int cpu_id = get_cpu_id();
	uintptr_t entry, dtb = 0;
	struct boot_src src;
	enum boot_mode mode;
	uint32_t i, data_size = _data_end - _data_start;
	int from_linux, resumed;

	/* CPUs 1-3 wait for Linux secondary startup */
	if (cpu_id != 0)
		cpu123_wait(cpu_id);

	from_linux = magic == WARM_MAGIC && save->magic == WARM_MAGIC && reason <= WARM_SUSPEND;
	resumed = magic == RESUME_MAGIC && save->magic == WARM_MAGIC &&
		  save->reason <= WARM_SUSPEND && save->reason != WARM_POWER_OFF;
	if (from_linux || resumed) {
		for (i = 0; i < data_size; i++)
			_data_start[i] = save->data[i];
	} else {
		for (i = 0; i < data_size; i++)
			save->data[i] = _data_start[i];
		for (i = 0; i < sizeof(*sysroot); i++)
			((uint8_t *)&save->sysroot)[i] = ((const uint8_t *)sysroot)[i];
		save->magic = WARM_MAGIC;
	}
	sysroot = &save->sysroot;

	/* Clear BSS */
	for (bss = &_bss_start; bss < &_bss_end; bss++)
		*bss = 0;
	restarted = resumed;
	restart_reason = resumed ? save->reason : WARM_REBOOT;

	sysroot_init(sysroot);

	pervasive_clock_enable_gpio();
	pervasive_reset_exit_gpio();
	pervasive_clock_enable_uart(0);
	pervasive_reset_exit_uart(0);
	/*
	 * UART1 is the DevKit's line to the CP board, whose dfcpm relays it to
	 * the PC over the mini-USB port as DECI4p console text (115200 8N1, as
	 * dfcpm opens its ttyS1); the kernel's console=ttyS1 goes there too.
	 */
	pervasive_clock_enable_uart(1);
	pervasive_reset_exit_uart(1);
	pervasive_clock_enable_i2c(1);
	pervasive_reset_exit_i2c(1);

	uart_init(0, 115200);
	uart1_init();

	if (!from_linux)
		cdram_enable();
	i2c_init_bus(1);
	syscon_init();

	if (from_linux) {
		LOG("Back from Linux: %s\n", warm_reason_name[reason]);
		save->resume = resume;
		if (reason != WARM_POWER_OFF)
			restart_through_resume(reason);
		/* SMC 0x11A's power-off stopped here as its soft reset did (tbk143) */
		syscon_set_power_mode(POWER_MODE_OFF, 0);
		goto fatal_error;
	}
	if (restarted) {
		LOG("Restarted for %s, through the soft reset\n", warm_reason_name[restart_reason]);
		if (image_sum(save->data) != save->image_sum) {
			LOG("This boot loader's image changed while the SoC was off (DRAM without "
			    "refresh): hold the power button to turn the console off, then on\n");
			goto fatal_error;
		}
	}

	/*
	 * A resume from suspend leaves the display alone: Linux turned the head off and turns
	 * it on again itself, and the framebuffer at CDRAM's start is the GPU driver's memory by
	 * then (psp2sgx takes it once the display scans out something else). The log goes to the
	 * UARTs only.
	 */
	if (!(restarted && restart_reason == WARM_SUSPEND)) {
		if (sysroot_model_is_dolce())
			display_init(DISPLAY_TYPE_HDMI);
		else if (sysroot_model_is_vita2k())
			display_init(DISPLAY_TYPE_LCD);
		else
			display_init(DISPLAY_TYPE_OLED);
		display_up = 1;
	}

	LOG("Vita bare-metal Android bootloader started!\n");

	if (display_up && is_devkit(sysroot))
		hdmi_mirror();

	wlanbt_prepare();

	/*
	 * Back on: the DevKit's random early stops were the PL310 L2 (the
	 * decompressor now flushes it), not the clocks.
	 */
	LOG("Clocks as the Vita OS left them: ARM multiplier %u\n",
	    read32(PERVASIVE_BASECLK) & 0xF);
	periphclk = clocks_max();

	handoff = find_handoff();
	if (!handoff) {
		LOG("No handoff: start this payload through the baremetal loader's Android mode\n");
		goto fatal_error;
	}

	if (handoff->card == VITA_HANDOFF_CARD_SD) {
		/* an SD card needs no authentication; Linux takes it up again */
		if (sd_init())
			goto fatal_error;
	} else {
		if (!pervasive_msif_get_card_insert_state()) {
			LOG("Memory card not inserted.\n");
			goto fatal_error;
		}

		msif_init();
		msif_config();
		syscon_msif_set_power(1);
		msif_setup(msif_key);
		/*
		 * 60 MHz on the 4-bit bus, where SceMsif runs 40 (it keeps 60 for the
		 * 8-bit mode, which this card has no pins for): 19.7 against 14.4 MB/s.
		 */
		pervasive_msif_set_clock(6);

		/* Linux has no card key: it takes over the authenticated card */
		LOG("Memory card authenticated! Controller configuration 0x%X\n",
		    read32(MSIF_CONFIG));
	}

	/* the devices are set up as at the first start: Linux resumes (arch/arm/mach-vita/pm.c) */
	if (restarted && restart_reason == WARM_SUSPEND) {
		uint8_t r[SYSCON_RX_HEADER_SIZE + 4];

		/* Ernie's wakeup factor (Syscon 0x0010): what brought the SoC back */
		syscon_command_read(0x0010, r, sizeof(r));
		LOG("Resuming Linux at 0x%08X, wakeup factor 0x%04X\n", save->resume,
		    r[SYSCON_RX_DATA] | r[SYSCON_RX_DATA + 1] << 8);
		((void (*)(void))save->resume)();
		goto fatal_error;
	}

	if (!restarted) {
		struct ctrl_data ctrl;
		int force_fsck, dirty;

		ctrl_read(&ctrl);
		force_fsck = !!CTRL_BUTTON_HELD(ctrl.buttons, CTRL_SELECT);
		dirty = exfat_fsck_is_dirty(handoff->ux0, &fsck_ops);
		if (force_fsck || dirty == 1) {
			LOG("fsck: %s, checking ux0...\n",
			    force_fsck ? "forced by SELECT button" : "VolumeDirty flag set");
			memset(&fsck_bar, 0, sizeof(fsck_bar));
			exfat_fsck_check(handoff->ux0, FSCK_SCRATCH, FSCK_SCRATCH_SIZE, 1,
					 &fsck_ops);
		} else if (dirty == 0) {
			LOG("fsck: ux0 clean (skipped; hold SELECT to force)\n");
		} else {
			LOG("fsck: failed to inspect ux0 boot sector (skipped)\n");
		}
	}

	if (check_emmc_size() || boot_mode(sysroot, &mode))
		goto fatal_error;

	if (mode != BOOT_UBOOT_LINUX &&
	    card_boot_src(&src, mode == BOOT_RECOVERY ? "recovery" : "boot")) {
		goto fatal_error;
	}

	if (mode == BOOT_UBOOT_LINUX)
		entry = load_uboot_linux(sysroot, &dtb);
	else
		entry = load_android(sysroot, &src, &dtb);
	if (!entry)
		goto fatal_error;

	/* again, for a console attached after the bootloader started */
	if (hdmi_result[0])
		LOG("%s", hdmi_result);
	LOG("Jumping to Linux at 0x%08X, DTB at 0x%08X!\n", entry, dtb);

	((void (*)(int, int, uintptr_t))entry)(0, 0, dtb);

fatal_error:
	LOG("\nPress X to restart.\n");

	while (1) {
		struct ctrl_data ctrl;
		ctrl_read(&ctrl);
		if (CTRL_BUTTON_HELD(ctrl.buttons, CTRL_CROSS))
			break;
	}

	restart_vita_os();

	return 0;
}
