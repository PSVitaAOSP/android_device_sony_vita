/*
 * Clean IFTU/DSI boot bring-up overriding vita-libbaremetal's display.c.
 *
 * vita-libbaremetal never pulses PERV_RESET + PERV_IFTU (0xE3101088 bit 0),
 * starts DSI0 video before configuring IFTU0, and leaves PERIOD/KICK/INT_* and
 * Plane B's framebuffer address dirty from the Vita OS (observed live: IFTU2
 * +0x58 still held 0x108 from SceIftu). Here we stop both DSI heads, pulse
 * PERV_RESET + PERV_IFTU with its clock gate enabled, configure IFTU in Sony
 * FW 3.65 SceDisplay's exact order and Linux's steady-state CSC/alpha/merge
 * BEFORE starting DSI video, so vita-display can adopt the running head with
 * zero live register mutations.
 */

#include <stdint.h>
#include <baremetal/display.h>
#include <baremetal/dsi.h>
#include <baremetal/hdmi.h>
#include <baremetal/iftu.h>
#include <baremetal/lcd.h>
#include <baremetal/oled.h>
#include <baremetal/pervasive.h>
#include <baremetal/utils.h>
#include "bootloader.h"

#define FB_ADDR			0x20000000

#define PERV_MISC_BASE		0xE3100000
#define PERV_RESET_BASE		0xE3101000
#define PERV_GATE_BASE		0xE3102000
#define PERV_DSI(bus)		(0x80 + (bus) * 4)
#define PERV_IFTU		0x88

#define DSI_BASE(bus)		(0xE5050000 + (bus) * 0x10000)
#define DSI_START		0x000
#define DSI_BUSY		0x048
#define DSI_INT_ENABLE		0x054
#define DSI_PHY_LANES		0x834
#define DSI_PHY_STARTCNTRL	0x804
#define DSI_LANE(n)		(0x940 + 4 * (n))

#define IFTU_PLANE_BASE(bus, p)	(0xE5020000 + (bus) * 0x10000 + (p) * 0x1000)
#define IFTUC_BASE(bus)		(0xE5022000 + (bus) * 0x10000)

#define IFTU_INT_STATUS		0x040
#define IFTU_KICK		0x050
#define IFTU_INT_ENABLE		0x058
#define IFTU_BG0		0x080
#define IFTU_BG1		0x084
#define IFTU_BG2		0x088
#define IFTU_ALPHA		0x08C
#define IFTU_OPAQUE		0x0A0
#define IFTU_CSC_ENABLE		0x100
#define IFTU_PERIOD		0x180
#define IFTU_BANK(n)		(0x200 + (n) * 0x100)

#define BANK_PADDR0		0x00
#define BANK_PADDR1		0x04
#define BANK_PADDR2		0x08
#define BANK_UNK20		0x20
#define BANK_SRC_X		0x24
#define BANK_SRC_Y		0x28
#define BANK_FORMAT		0x40
#define BANK_WIDTH		0x44
#define BANK_HEIGHT		0x48
#define BANK_BLANK		0x4C
#define BANK_LEFTOVER		0x54
#define BANK_CHROMA_ALIGN	0x58
#define BANK_PAD_TOP		0x60
#define BANK_PAD_BOT		0x64
#define BANK_PAD_LEFT		0x68
#define BANK_PAD_RIGHT		0x6C
#define BANK_OUT_FORMAT		0xA0
#define BANK_OUT_WIDTH		0xA4
#define BANK_OUT_HEIGHT		0xA8
#define BANK_SCALE_X		0xC0
#define BANK_SCALE_Y		0xC4
#define BANK_DST_X		0xC8
#define BANK_DST_Y		0xCC
#define BANK_PHASE_X		0xD0
#define BANK_PHASE_Y		0xD4

#define IFTUC_START		0x00
#define IFTUC_CONTROL		0x04
#define IFTUC_SELECT(p)		(0x10 + (p) * 8)
#define IFTUC_MERGE		0x20

#define IFTU_FMT_RGBA		0x10
#define IFTU_OUT_FORMAT		0x2000

/* Exact CSC matrices matching kernel drivers/gpu/drm/vita/vita_display.c */
static const uint32_t oled_csc1[15] = {
	0, 0x202, 0x3ff, 0, 0, 0, 0x200, 0, 0x326, 0x200, 0xfa1, 0xf11, 0x200, 0x3b6, 0,
};

static const uint32_t oled_csc2[15] = {
	0, 0, 0x3ff, 0, 0x3ff, 0, 0x200, 0, 0, 0, 0x200, 0, 0, 0, 0x200,
};

static const uint32_t hdmi_csc1[15] = {
	0x40, 0x202, 0, 0, 0, 0, 0x254, 0, 0x395, 0x254, 0xf93, 0xef0, 0x254, 0x439, 0,
};

static const uint32_t hdmi_csc2_a[15] = {
	0, 0, 0x3ac, 0, 0x3ac, 0, 0x1b7, 0, 0, 0, 0x1b7, 0, 0, 0, 0x1b7,
};

static const uint32_t hdmi_csc2_b[15] = {
	0x40, 0x40, 0x3ac, 0x40, 0x3ac, 0x40, 0x1b7, 0, 0, 0, 0x1b7, 0, 0, 0, 0x1b7,
};

static struct display_config current_config;

static void stop_dsi_head(int bus, int lanes)
{
	uintptr_t dsi = DSI_BASE(bus);
	uintptr_t gate = PERV_GATE_BASE + PERV_DSI(bus);
	uintptr_t reset = PERV_RESET_BASE + PERV_DSI(bus);
	uintptr_t misc = PERV_MISC_BASE + (bus ? 0x148 : 0x140);
	int i;

	if (!(read32(gate) & 0xFu))
		return;
	write32(0, dsi + DSI_INT_ENABLE);
	write32(0, dsi + DSI_START);
	for (i = 0; i < 5000; i++) {
		if (!(read32(dsi + DSI_BUSY) & 0xFu))
			break;
		wait_us(10);
	}
	for (i = 0; i <= lanes; i++)
		write32(1, dsi + DSI_LANE(i));
	write32(0, dsi + DSI_PHY_LANES);
	write32(1, dsi + DSI_PHY_STARTCNTRL);
	read32(dsi + 0x410);
	write32(1, misc);
	write32(read32(gate) & ~0xFu, gate);
	read32(gate);
	write32(read32(reset) | 7u, reset);
	read32(reset);
}

static void reset_iftu_block(void)
{
	uintptr_t gate = PERV_GATE_BASE + PERV_IFTU;
	uintptr_t reset = PERV_RESET_BASE + PERV_IFTU;

	/* Stop both DSI heads first so neither issues requests during reset. */
	stop_dsi_head(0, 2);
	stop_dsi_head(1, 3);

	/* Keep clock gate enabled so the reset pulse clears synchronous state. */
	write32(read32(gate) | 1u, gate);
	read32(gate);
	write32(read32(reset) | 1u, reset);
	read32(reset);
	wait_us(20);
	write32(read32(reset) & ~1u, reset);
	read32(reset);
	wait_us(20);
	/* PERV_IFTU bit 0 leaves IFTU2 INT_ENABLE at 0x108; clear it explicitly. */
	write32(0, 0xE5040058);
	dmb();
}

static void iftu_set_csc(uintptr_t p, const uint32_t *csc1, const uint32_t *csc2)
{
	int i;

	write32(csc1[0], p + 0x104);
	write32(csc1[1], p + 0x108);
	for (i = 0; i < 9; i++)
		write32(csc1[6 + i], p + 0x10C + 4 * i);
	write32(csc2[0], p + 0x130);
	write32(csc2[1], p + 0x134);
	for (i = 0; i < 9; i++)
		write32(csc2[6 + i], p + 0x138 + 4 * i);
	for (i = 0; i < 4; i++)
		write32(csc2[2 + i], p + 0x15C + 4 * i);
	write32(1, p + IFTU_CSC_ENABLE);
}

static void iftu_init_plane(uintptr_t p, const uint32_t *csc1, const uint32_t *csc2,
			    uint32_t alpha, uint32_t fb, uint32_t w, uint32_t h)
{
	int b;

	write32(0, p + IFTU_INT_ENABLE);
	write32(0, p + IFTU_KICK);
	write32(0, p + IFTU_INT_STATUS);
	write32(1, p + IFTU_PERIOD);
	iftu_set_csc(p, csc1, csc2);
	write32(0, p + IFTU_BG0);
	write32(0, p + IFTU_BG1);
	write32(0, p + IFTU_BG2);
	if (alpha == 0x100u) {
		write32(0, p + IFTU_ALPHA);
		write32(1, p + IFTU_OPAQUE);
	} else {
		write32(alpha, p + IFTU_ALPHA);
		write32(0, p + IFTU_OPAQUE);
	}
	for (b = 0; b < 2; b++) {
		uintptr_t bank = p + IFTU_BANK(b);

		write32(fb, bank + BANK_PADDR0);
		write32(0, bank + BANK_PADDR1);
		write32(0, bank + BANK_PADDR2);
		write32(0, bank + BANK_UNK20);
		write32(0, bank + BANK_SRC_X);
		write32(0, bank + BANK_SRC_Y);
		write32(IFTU_FMT_RGBA, bank + BANK_FORMAT);
		write32(w, bank + BANK_WIDTH);
		write32(h, bank + BANK_HEIGHT);
		write32(fb ? 0 : 1, bank + BANK_BLANK);
		write32(0, bank + BANK_LEFTOVER);
		write32(0, bank + BANK_CHROMA_ALIGN);
		write32(0, bank + BANK_PAD_TOP);
		write32(0, bank + BANK_PAD_BOT);
		write32(0, bank + BANK_PAD_LEFT);
		write32(0, bank + BANK_PAD_RIGHT);
		write32(IFTU_OUT_FORMAT, bank + BANK_OUT_FORMAT);
		write32(w, bank + BANK_OUT_WIDTH);
		write32(h, bank + BANK_OUT_HEIGHT);
		write32(0x10000, bank + BANK_SCALE_X);
		write32(0x10000, bank + BANK_SCALE_Y);
		write32(0, bank + BANK_DST_X);
		write32(0, bank + BANK_DST_Y);
		write32(0, bank + BANK_PHASE_X);
		write32(0, bank + BANK_PHASE_Y);
	}
}

static void setup_iftu_clean(enum display_type type, uint32_t fb, uint32_t w, uint32_t h)
{
	int bus = (type == DISPLAY_TYPE_HDMI) ? IFTU_BUS_1 : IFTU_BUS_0;
	uintptr_t pa = IFTU_PLANE_BASE(bus, IFTU_PLANE_A);
	uintptr_t pb = IFTU_PLANE_BASE(bus, IFTU_PLANE_B);
	uintptr_t ctl = IFTUC_BASE(bus);

	if (type == DISPLAY_TYPE_HDMI) {
		iftu_init_plane(pa, hdmi_csc1, hdmi_csc2_a, 0xFF, fb, w, h);
		write32(0, ctl + IFTUC_SELECT(IFTU_PLANE_A));
		write32(0, ctl + IFTUC_CONTROL);
		write32(1, ctl + IFTUC_START);
		dmb();
		iftu_init_plane(pb, hdmi_csc1, hdmi_csc2_b, 0x100, 0, w, h);
	} else {
		iftu_init_plane(pa, hdmi_csc1, oled_csc2, 0xFF, fb, w, h);
		write32(0, ctl + IFTUC_SELECT(IFTU_PLANE_A));
		write32(0, ctl + IFTUC_CONTROL);
		write32(1, ctl + IFTUC_START);
		dmb();
		iftu_init_plane(pb, oled_csc1, oled_csc2, 0x100, 0, w, h);
	}
	write32(2, ctl + IFTUC_MERGE);
	write32(0, ctl + IFTUC_SELECT(IFTU_PLANE_B));
	write32(1, ctl + IFTUC_CONTROL);
	write32(1, ctl + IFTUC_START);
	read32(ctl + IFTUC_START);
	write32(0, pa + IFTU_INT_STATUS);
	write32(0, pb + IFTU_INT_STATUS);
	dmb();
}

void display_init(enum display_type type)
{
	uint32_t vic = (type == DISPLAY_TYPE_HDMI) ? 0x8600u : 0u;
	uint32_t w = (type == DISPLAY_TYPE_HDMI) ? 1280u : 960u;
	uint32_t h = (type == DISPLAY_TYPE_HDMI) ? 720u : 544u;
	int bus = (type == DISPLAY_TYPE_HDMI) ? DSI_BUS_1 : DSI_BUS_0;
	uintptr_t pa = IFTU_PLANE_BASE(bus, IFTU_PLANE_A);
	uintptr_t pb = IFTU_PLANE_BASE(bus, IFTU_PLANE_B);
	uint32_t pixelclock;

	reset_iftu_block();

	if (type == DISPLAY_TYPE_LCD)
		dsi_set_lcd();
	dsi_get_pixelclock_for_vic(vic, 24, &pixelclock);
	pervasive_dsi_set_pixelclock(bus, pixelclock);
	pervasive_clock_enable_dsi(bus, 0xF);
	pervasive_reset_exit_dsi(bus, 7);
	pervasive_dsi_misc_unk_enable(bus);

	dsi_init();
	dsi_start_master(bus, vic);

	/* Configure and start IFTU BEFORE DSI begins streaming video (SceDisplay order). */
	setup_iftu_clean(type, FB_ADDR, w, h);
	dsi_start_display(bus, vic, type == DISPLAY_TYPE_HDMI ? 0 : 1);

	if (type == DISPLAY_TYPE_OLED) {
		oled_init();
	} else if (type == DISPLAY_TYPE_LCD) {
		lcd_init();
	} else {
		hdmi_init();
		if (hdmi_get_hpd_state())
			hdmi_connect();
	}

	/*
	 * Clear the one-time startup status latch (0x900/0x100) raised on
	 * IFTU0 during oled_init(); steady-state scanout stays at 0x0/0x0.
	 */
	write32(0, pa + IFTU_INT_STATUS);
	write32(0, pb + IFTU_INT_STATUS);
	read32(pa + IFTU_INT_STATUS);
	read32(pb + IFTU_INT_STATUS);
	dmb();

	current_config.addr = FB_ADDR;
	current_config.pitch = w;
	current_config.width = w;
	current_config.height = h;
}

const struct display_config *display_get_current_config(void)
{
	return &current_config;
}
