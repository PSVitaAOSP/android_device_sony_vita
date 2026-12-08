/* The test cards' ux0: the SCE master block's partition of code 8, type 7 (exFAT), as the
 * loader finds it on a memory card; 0 when there is none. Uses the test's card_read(). */
#ifndef SCE_UX0_H
#define SCE_UX0_H

#include <stdint.h>
#include <string.h>

int card_read(uint32_t sector, void *buf, uint32_t count);

static uint32_t sce_ux0_start(void)
{
	uint8_t b[512];

	if (card_read(0, b, 1) || memcmp(b, "Sony Computer Entertainment Inc.", 32) ||
	    b[510] != 0x55 || b[511] != 0xaa)
		return 0;
	for (int i = 0; i < 16; i++) {
		const uint8_t *p = b + 0x50 + i * 17;

		if (p[8] == 8 && p[9] == 7)
			return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
	}
	return 0;
}

#endif
