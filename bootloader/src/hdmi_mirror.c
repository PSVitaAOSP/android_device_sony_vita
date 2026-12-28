/*
 * HDMI output that mirrors the main display (DevKit).
 *
 * The Vita's second display head is IFTU1 -> DSI1 (3 lanes) -> ADV7533
 * DSI-to-HDMI bridge on I2C bus 1 (wiki I2C Registers: main map 0x7A, CEC/DSI
 * map 0x7C). The bootloader keeps driving the OLED from IFTU0 and points
 * IFTU1 at the same 960x544 framebuffer, scaled to 1280x720 the way
 * SceDisplay does it (firmware reverse engineering, the input set up before
 * ksceIftuSetInputFrameBuffer: src_w = ceil(in_w * 0x10000 / out_w), same for
 * the height). vita-display adopts both heads and flips IFTU1 along with the
 * OLED (sony,hdmi-mirror), so whatever Linux shows appears on both outputs.
 *
 * DSI1 is set up with vita-libbaremetal (dsi.c) the way SceDisplay starts
 * its HDMI head on the DevKit. The bridge is programmed as the DevKit's own
 * SceHdmi does it (firmware reverse engineering): power-up, the bridge's
 * timing generator with the 720p timing, then TMDS on and AVMUTE off once the
 * input PLL has locked. That last step matters: the Vita OS leaves the TMDS
 * outputs off and AVMUTE set, which a sink shows as a signal with a black
 * picture. HDCP stays off (SceHdmi skips it on a DevKit too). The bridge's
 * hot plug comes from the CDC HPD input that Syscon 0x886 drives.
 *
 * The CSC tables follow vita-libbaremetal (Copyright xerpi, MIT).
 */

#include <stdint.h>
#include <baremetal/dsi.h>
#include <baremetal/hdmi.h>
#include <baremetal/i2c.h>
#include <baremetal/iftu.h>
#include <baremetal/pervasive.h>
#include <baremetal/utils.h>
#include "bootloader.h"
#include "hdmi_mirror.h"

#define HDMI_I2C_BUS		1
#define ADV_MAIN		0x7A
#define ADV_CEC			0x7C	/* hdmi_init() moves the CEC/DSI map here */

#define ADV_REG_CHIP_REVISION	0x00
#define ADV_REG_PACKET_ENABLE0	0x40
#define ADV_REG_POWER		0x41
#define ADV_POWER_DOWN		(1 << 6)
#define ADV_REG_STATUS		0x42
#define ADV_STATUS_HPD		(1 << 6)
#define ADV_STATUS_MONITOR	(1 << 5)	/* TMDS clock detected: a sink is there */
#define ADV_REG_AVI_INFOFRAME1	0x56
#define ADV_REG_HDCP_HDMI_CFG	0xAF
#define ADV_HDMI_MODE		(1 << 1)
#define ADV_REG_POWER2		0xD6
#define ADV_REG_PLL		0x9E
#define ADV_PLL_LOCKED		(1 << 4)	/* input PLL locked on the DSI clock */
#define ADV_REG_TMDS		0xA1
#define ADV_TMDS_OFF		0x3C		/* bits 5:2: channel power down */
#define ADV_REG_GC		0x4B		/* general control packet */
#define ADV_GC_AVMUTE		0x40
#define ADV_GC_AVMUTE_CLEAR	0x80

#define CEC_REG_DSI_LANES	0x1C
#define CEC_REG_PIXEL_DIV	0x16
#define CEC_REG_TIMING_GEN	0x27
#define CEC_REG_ENABLE		0x03

/* 1280x720p at 59.94 Hz, 3 lanes (vita-libbaremetal dsi.c, SceDsi's table) */
#define HDMI_VIC		0x8600
#define HDMI_WIDTH		1280
#define HDMI_HEIGHT		720
#define HDMI_LANES		3

/* IFTU1 planes A and B (firmware reverse engineering) */
#define IFTU1_PLANE(plane)	(0xE5030000 + (plane) * 0x1000)
#define IFTU1_PLANE_CFG(plane, cfg)	(IFTU1_PLANE(plane) + 0x200 + (cfg) * 0x100)
#define IFTU_PLANE_INT_STATUS	0x040	/* the ISR acks with 0 */
#define IFTU_PLANE_KICK		0x050
#define IFTU_PLANE_INT_ENABLE	0x058
#define IFTU_PLANE_BG0		0x080
#define IFTU_PLANE_BG1		0x084
#define IFTU_PLANE_BG2		0x088
#define IFTU_PLANE_ALPHA	0x08C
#define IFTU_PLANE_OPAQUE	0x0A0
#define IFTU_PLANE_180		0x180	/* ksceIftuEnable writes 1 */
#define IFTU_MERGE_ADD		2	/* SceDisplay's merge setting on the HDMI head */
#define IFTU_CFG_PADDR0		0x00
#define IFTU_CFG_PADDR1		0x04
#define IFTU_CFG_PADDR2		0x08
#define IFTU_CFG_UNK20		0x20
#define IFTU_CFG_LEFTOVER	0x54
#define IFTU_CFG_CHROMA_ALIGN	0x58
#define IFTU_CFG_PAD_TOP	0x60
#define IFTU_CFG_PAD_BOT	0x64
#define IFTU_CFG_PAD_LEFT	0x68
#define IFTU_CFG_PAD_RIGHT	0x6C
#define IFTU_CFG_SRC_W		0xC0	/* source step per output pixel, 16.16 */
#define IFTU_CFG_SRC_H		0xC4
#define IFTU_CFG_PHASE_X	0xD0
#define IFTU_CFG_PHASE_Y	0xD4

/* The Vita OS's system time: long-range timer 5, 1 MHz, still running */
#define SYSTIME_LO		0xE20B6000

struct adv_reg {
	uint8_t map, reg, mask, val;	/* mask 0xFF: plain write */
};

static const struct adv_reg power_up[] = {
	{ ADV_CEC,  0x15, 0xFF, 0xD0 }, { ADV_CEC,  0x17, 0xFF, 0xD0 },
	{ ADV_CEC,  0x57, 0xFF, 0x11 }, { ADV_CEC,  0x24, 0xFF, 0x20 },
	{ ADV_MAIN, 0x9A, 0xFF, 0xE0 }, { ADV_MAIN, 0xBA, 0xFF, 0x70 },
	{ ADV_MAIN, 0xDE, 0xFF, 0x82 }, { ADV_MAIN, 0xE5, 0xFF, 0x80 },
	{ ADV_CEC,  0x26, 0xFF, 0x3C },
	{ ADV_CEC,  0x05, 0x30, 0x00 },
	{ ADV_MAIN, 0xE4, 0xC0, 0xC0 },				/* V1P2 = 1.2 V */
	{ ADV_MAIN, ADV_REG_POWER2, 0x40, 0x40 },		/* HPD from CDC HPD (Syscon 0x886) */
	{ ADV_CEC,  0x10, 0xFF, 0xC0 }, { ADV_CEC,  0x11, 0xFF, 0x08 },
	{ ADV_CEC,  0x20, 0xFF, 0x30 },
	{ ADV_MAIN, 0xE7, 0x20, 0x20 },
};

static const struct adv_reg mode_720p[] = {
	/* timing generator: htotal 1650, hsync 40, hfp 110, hbp 220, vtotal 750, 5/5/20 */
	{ ADV_CEC, 0x25, 0xFF, 0x12 },
	{ ADV_CEC, 0x28, 0xFF, 0x67 }, { ADV_CEC, 0x29, 0xFF, 0x20 },
	{ ADV_CEC, 0x2A, 0xFF, 0x02 }, { ADV_CEC, 0x2B, 0xFF, 0x80 },
	{ ADV_CEC, 0x2C, 0xFF, 0x06 }, { ADV_CEC, 0x2D, 0xFF, 0xE0 },
	{ ADV_CEC, 0x2E, 0xFF, 0x0D }, { ADV_CEC, 0x2F, 0xFF, 0xC0 },
	{ ADV_CEC, 0x30, 0xFF, 0x2E }, { ADV_CEC, 0x31, 0xFF, 0xE0 },
	{ ADV_CEC, 0x32, 0xFF, 0x00 }, { ADV_CEC, 0x33, 0xFF, 0x50 },
	{ ADV_CEC, 0x34, 0xFF, 0x00 }, { ADV_CEC, 0x35, 0xFF, 0x50 },
	{ ADV_CEC, 0x36, 0xFF, 0x01 }, { ADV_CEC, 0x37, 0xFF, 0x40 },
	{ ADV_CEC, CEC_REG_TIMING_GEN, 0xFF, 0x90 },
	{ ADV_CEC, CEC_REG_TIMING_GEN, 0xFF, 0xD0 },
	{ ADV_CEC, 0x26, 0xFF, 0x1C }, { ADV_CEC, 0x26, 0xFF, 0x3C },
	{ ADV_MAIN, 0x0A, 0xFF, 0x41 },
	{ ADV_MAIN, 0x15, 0xFF, 0x20 },				/* input ID 0: RGB 4:4:4 */
	{ ADV_CEC, 0x07, 0xFF, 0x80 },
	/* video input/output: VIC 4, no pixel repetition, 16:9, positive syncs */
	{ ADV_MAIN, 0x3B, 0x7E, 0x40 },
	{ ADV_MAIN, 0x3C, 0xFF, 0x04 },
	{ ADV_MAIN, 0x17, 0x62, 0x02 },
	{ ADV_MAIN, 0x16, 0x81, 0x00 },				/* 4:4:4 out, RGB */
	{ ADV_MAIN, 0x18, 0x80, 0x00 },				/* CSC off: RGB in, RGB out */
	{ ADV_MAIN, 0x4C, 0x0F, 0x04 },				/* 24 bits per pixel */
	{ ADV_MAIN, 0x49, 0xFF, 0x00 },
	/* AVI infoframe: RGB, 16:9, same as picture */
	{ ADV_MAIN, 0x55, 0x60, 0x00 },
	{ ADV_MAIN, ADV_REG_AVI_INFOFRAME1, 0x3F, 0x2A },
	/* HDMI mode, HDCP and frame encryption off */
	{ ADV_MAIN, ADV_REG_HDCP_HDMI_CFG, 0x92, ADV_HDMI_MODE },
	/* the Vita OS sets these when it turns its HDMI head off */
	{ ADV_MAIN, 0xD5, 0x01, 0x00 },				/* black image off */
	{ ADV_MAIN, 0x0D, 0x40, 0x00 },
	/* packets: general control (AVMUTE) and AVI infoframe */
	{ ADV_MAIN, ADV_REG_PACKET_ENABLE0, 0xFF, 0x80 },
	{ ADV_MAIN, 0x44, 0x10, 0x10 },
};

/*
 * Sound as SceAudio sends it in its HDMI output mode: S/PDIF from the SoC's SPDIF unit at
 * 48 kHz. SceHdmi's audio set-up (0x8100662C) for an S/PDIF source: N, 0x0A-0x0D under its
 * masks; the bridge measures CTS itself. The packets as the ADV7511 family enables them.
 */
static const struct adv_reg audio_spdif_48k[] = {
	{ ADV_MAIN, 0x01, 0xFF, 0x00 },				/* N = 6144 */
	{ ADV_MAIN, 0x02, 0xFF, 0x18 },
	{ ADV_MAIN, 0x03, 0xFF, 0x00 },
	{ ADV_MAIN, 0x0A, 0x1F, 0x10 },				/* S/PDIF in */
	{ ADV_MAIN, 0x0B, 0xC0, 0xC0 },
	{ ADV_MAIN, 0x0C, 0xC7, 0x80 },				/* the rate from 0x15: 48 kHz */
	{ ADV_MAIN, 0x0D, 0x1F, 0x18 },
	{ ADV_MAIN, 0x44, 0x68, 0x68 },		/* N/CTS, audio samples, audio infoframe */
};

/* The CSC settings vita-libbaremetal's display.c gives every plane */
static const struct iftu_csc_params csc0 = {
	0x40, 0x202, 0x3FF,
	0, 0, 0,
	{
		{ 0x254,     0, 0x395 },
		{ 0x254, 0xF93, 0xEF0 },
		{ 0x254, 0x439,     0 },
	}
};

static const struct iftu_csc_params csc1_a = {
	0, 0, 0x3AC,
	0, 0x3AC, 0,
	{
		{ 0x1B7,     0,     0 },
		{     0, 0x1B7,     0 },
		{     0,     0, 0x1B7 },
	}
};

static const struct iftu_csc_params csc1_b = {
	0x40,  0x40, 0x3AC,
	0x40, 0x3AC,  0x40,
	{
		{ 0x1B7,     0,     0 },
		{     0, 0x1B7,     0 },
		{     0,     0, 0x1B7 },
	}
};

static void adv_write(uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };

	i2c_transfer_write(HDMI_I2C_BUS, addr, buf, sizeof(buf));
}

static uint8_t adv_read(uint8_t addr, uint8_t reg)
{
	uint8_t val = 0;

	i2c_transfer_write_read(HDMI_I2C_BUS, addr, &reg, 1, addr, &val, 1);
	return val;
}

static void adv_update(uint8_t addr, uint8_t reg, uint8_t mask, uint8_t val)
{
	adv_write(addr, reg, (adv_read(addr, reg) & ~mask) | (val & mask));
}

static void adv_write_table(const struct adv_reg *table, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++) {
		const struct adv_reg *w = &table[i];

		if (w->mask == 0xFF)
			adv_write(w->map, w->reg, w->val);
		else
			adv_update(w->map, w->reg, w->mask, w->val);
	}
}

/* SceHdmi's bridge power-up (hdmi.skprx 0x8100590C), write for write */
static void adv_power_up(void)
{
	adv_write(ADV_MAIN, ADV_REG_POWER, 0x10);
	adv_write(ADV_CEC, CEC_REG_ENABLE, 0x89);		/* DSI receiver on */
	adv_write_table(power_up, ARRAY_SIZE(power_up));
}

/*
 * SceHdmi's mode set for VIC 4 (0x81000148, 0x810063A4): the bridge's own
 * timing generator runs with the CEA 720p timing, RGB 4:4:4 in and out.
 */
static void adv_set_mode(void)
{
	adv_write_table(mode_720p, ARRAY_SIZE(mode_720p));
	adv_write_table(audio_spdif_48k, ARRAY_SIZE(audio_spdif_48k));
}

static void iftu1_mirror(uint32_t fb, uint32_t width, uint32_t height)
{
	const struct iftu_plane_fb_config fb_cfg = {
		.paddr = fb,
		.pixelformat = IFTU_FB_PIXELFORMAT_A8B8G8R8,
		.width = width,
		.height = height,
	};
	uint32_t step_x = (width * 0x10000 + HDMI_WIDTH - 1) / HDMI_WIDTH;
	uint32_t step_y = (height * 0x10000 + HDMI_HEIGHT - 1) / HDMI_HEIGHT;
	int cfg, plane;

	/*
	 * Both planes get a full description, plane B blanked, as the OLED
	 * head (libbaremetal) and SceDisplay's HDMI head have it.  With plane
	 * B all zero apart from its blank flag (no output format or size),
	 * the DevKit's IFTU1 scanned one frame and stopped: status 0, line
	 * counter at 544, plane B interrupt status 0x200 (2026-09-24).
	 */
	for (plane = IFTU_PLANE_A; plane <= IFTU_PLANE_B; plane++) {
		uintptr_t p = IFTU1_PLANE(plane);

		write32(0, p + IFTU_PLANE_INT_ENABLE);
		write32(0, p + IFTU_PLANE_KICK);
		write32(0, p + IFTU_PLANE_INT_STATUS);
		write32(1, p + IFTU_PLANE_180);
		iftu_plane_set_csc0(IFTU_BUS_HDMI, plane, &csc0);
		iftu_plane_set_csc1(IFTU_BUS_HDMI, plane, plane == IFTU_PLANE_A ? &csc1_a : &csc1_b);
		iftu_plane_set_csc_enabled(IFTU_BUS_HDMI, plane, true);
		write32(0, p + IFTU_PLANE_BG0);
		write32(0, p + IFTU_PLANE_BG1);
		write32(0, p + IFTU_PLANE_BG2);
		for (cfg = IFTU_PLANE_CONFIG_0; cfg <= IFTU_PLANE_CONFIG_1; cfg++) {
			uintptr_t c = IFTU1_PLANE_CFG(plane, cfg);

			/* output 1280x720 at 0,0; then the scaler step for 960x544 */
			iftu_plane_config_set_config(IFTU_BUS_HDMI, plane, cfg, &fb_cfg,
						     0, 0, HDMI_WIDTH, HDMI_HEIGHT);
			write32(0, c + IFTU_CFG_PADDR1);
			write32(0, c + IFTU_CFG_PADDR2);
			write32(0, c + IFTU_CFG_UNK20);
			write32(0, c + IFTU_CFG_LEFTOVER);
			write32(0, c + IFTU_CFG_CHROMA_ALIGN);
			write32(0, c + IFTU_CFG_PAD_TOP);
			write32(0, c + IFTU_CFG_PAD_BOT);
			write32(0, c + IFTU_CFG_PAD_LEFT);
			write32(0, c + IFTU_CFG_PAD_RIGHT);
			write32(step_x, c + IFTU_CFG_SRC_W);
			write32(step_y, c + IFTU_CFG_SRC_H);
			write32(0, c + IFTU_CFG_PHASE_X);
			write32(0, c + IFTU_CFG_PHASE_Y);
			if (plane == IFTU_PLANE_B) {
				write32(0, c + IFTU_CFG_PADDR0);
				iftu_plane_config_set_enabled(IFTU_BUS_HDMI, plane, cfg, false);
			}
		}
	}
	dmb();

	iftu_bus_plane_config_select(IFTU_BUS_HDMI, IFTU_PLANE_A, IFTU_PLANE_CONFIG_0);
	iftu_bus_plane_config_select(IFTU_BUS_HDMI, IFTU_PLANE_B, IFTU_PLANE_CONFIG_0);
	/*
	 * Blending as SceDisplay leaves the HDMI head (the Vita OS's own bring-up,
	 * traced in the Vita QEMU emulator): plane A alpha 0xFF, plane B opaque and
	 * blank, merge setting 2, which adds the blank plane's black to plane A.
	 * With vita-libbaremetal's merge setting 0 and plane A opaque, the DevKit
	 * put out a black 720p picture.
	 */
	write32(0xFF, IFTU1_PLANE(0) + IFTU_PLANE_ALPHA);
	write32(0, IFTU1_PLANE(0) + IFTU_PLANE_OPAQUE);
	write32(0, IFTU1_PLANE(1) + IFTU_PLANE_ALPHA);
	write32(1, IFTU1_PLANE(1) + IFTU_PLANE_OPAQUE);
	iftu_bus_alpha_blending_control(IFTU_BUS_HDMI, IFTU_MERGE_ADD);
	iftu_bus_enable(IFTU_BUS_HDMI);
	/*
	 * Ack the planes' interrupt status as SceIftu's ISR does every frame
	 * (+0x40 = 0).  On the DevKit IFTU1 was left with 0x400/0x200 pending
	 * and its status word at 0, where the OS reads 0x103/0x3.
	 */
	write32(0, IFTU1_PLANE(0) + IFTU_PLANE_INT_STATUS);
	write32(0, IFTU1_PLANE(1) + IFTU_PLANE_INT_STATUS);
	dmb();
}

static int wait_pll_lock(uint32_t timeout_us)
{
	uint32_t start = read32(SYSTIME_LO);

	while (!(adv_read(ADV_MAIN, ADV_REG_PLL) & ADV_PLL_LOCKED)) {
		if (read32(SYSTIME_LO) - start >= timeout_us)
			return -1;
	}
	return 0;
}

int hdmi_mirror_init(uint32_t fb, uint32_t width, uint32_t height,
		     struct hdmi_mirror_info *info)
{
	uint32_t pixelclock;

	/* the bridge first: without it, leave DSI1 and IFTU1 off */
	hdmi_init();	/* HDMI clock, Syscon CDC HPD, bridge GPIO low, CEC map at 0x7C */
	info->revision = adv_read(ADV_MAIN, ADV_REG_CHIP_REVISION);
	info->id = adv_read(ADV_CEC, 0x00) << 16 | adv_read(ADV_CEC, 0x01) << 8 |
		   adv_read(ADV_CEC, 0x02);
	if (info->revision == 0x00 || info->revision == 0xFF)
		return -1;
	/* what the Vita OS left: TMDS outputs, AVMUTE, black image */
	info->os_tmds = adv_read(ADV_MAIN, ADV_REG_TMDS);
	info->os_avmute = adv_read(ADV_MAIN, ADV_REG_GC);
	info->os_black = adv_read(ADV_MAIN, 0xD5);

	/* as SceHdmiInit: interrupts off, lanes and pixel divider */
	for (uint8_t reg = 0x92; reg <= 0x97; reg++)
		adv_write(ADV_MAIN, reg, 0);
	adv_write(ADV_CEC, CEC_REG_PIXEL_DIV, 0x20);		/* 3 lanes: divider 4 */
	adv_write(ADV_CEC, CEC_REG_DSI_LANES, HDMI_LANES << 4);
	adv_write(ADV_CEC, 0x20, 0x30);
	/* TMDS off and AVMUTE on until the input is there, as the state machine does */
	adv_update(ADV_MAIN, ADV_REG_TMDS, ADV_TMDS_OFF, ADV_TMDS_OFF);
	adv_update(ADV_MAIN, ADV_REG_GC, 0xC0, ADV_GC_AVMUTE);
	adv_power_up();

	/* SceDisplay's HDMI head on the DevKit: DSI1 panel type 2, StartDisplay(1, 1) */
	dsi_get_pixelclock_for_vic(HDMI_VIC, 24, &pixelclock);
	pervasive_dsi_set_pixelclock(1, pixelclock);
	pervasive_clock_enable_dsi(1, 0xF);
	pervasive_reset_exit_dsi(1, 7);
	dsi_init();
	dsi_start_master(DSI_BUS_HDMI, HDMI_VIC);
	iftu1_mirror(fb, width, height);
	dsi_start_display(DSI_BUS_HDMI, HDMI_VIC, 1);

	adv_set_mode();

	/* state 5: PLL lock, 200 ms, TMDS on, 500 ms, AVMUTE off */
	info->pll_wait = wait_pll_lock(500000);
	if (info->pll_wait == 0) {
		wait_us(200000);
		adv_update(ADV_MAIN, ADV_REG_TMDS, ADV_TMDS_OFF, 0);
		wait_us(500000);
		adv_update(ADV_MAIN, ADV_REG_GC, 0xC0, ADV_GC_AVMUTE_CLEAR);
	}

	info->status = adv_read(ADV_MAIN, ADV_REG_STATUS);
	info->power = adv_read(ADV_MAIN, ADV_REG_POWER);
	info->pll = adv_read(ADV_MAIN, ADV_REG_PLL);
	info->vic = adv_read(ADV_MAIN, 0x3E) >> 2;
	info->tmds = adv_read(ADV_MAIN, ADV_REG_TMDS);
	info->avmute = adv_read(ADV_MAIN, ADV_REG_GC);
	info->hdcp = adv_read(ADV_MAIN, ADV_REG_HDCP_HDMI_CFG);
	info->step_x = (width * 0x10000 + HDMI_WIDTH - 1) / HDMI_WIDTH;
	info->step_y = (height * 0x10000 + HDMI_HEIGHT - 1) / HDMI_HEIGHT;
	return 0;
}

