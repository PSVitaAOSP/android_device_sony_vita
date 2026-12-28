#ifndef HDMI_MIRROR_H
#define HDMI_MIRROR_H

#include <stdint.h>

struct hdmi_mirror_info {
	uint8_t revision;	/* ADV7533 register 0x00 */
	uint8_t status;		/* register 0x42: bit 6 hot plug, bit 5 sink clock */
	uint8_t power;		/* register 0x41: bit 6 powered down */
	uint8_t pll;		/* register 0x9E: bit 4 input PLL locked (DSI clock seen) */
	uint8_t vic;		/* register 0x3E bits 7:2: the VIC the bridge detected */
	uint32_t id;		/* CEC map 0x00..0x02: 75 33 01 or 75 33 03 */
	uint8_t os_tmds, os_avmute, os_black;	/* 0xA1, 0x4B, 0xD5 as the Vita OS left them */
	uint8_t tmds, avmute, hdcp;	/* 0xA1, 0x4B, 0xAF at the end */
	int pll_wait;		/* 0: PLL locked within 500 ms */
	uint32_t step_x, step_y;	/* IFTU1 scaler steps, 16.16 */
};

/*
 * Mirrors the @width x @height framebuffer at @fb on HDMI at 1280x720.
 * Returns -1, with @info->revision read, when no ADV7533 answers.
 */
int hdmi_mirror_init(uint32_t fb, uint32_t width, uint32_t height,
		     struct hdmi_mirror_info *info);

/* Prints the HDMI path's registers, "HDMIREG <block> <offset>: <words>" lines. */

#endif
