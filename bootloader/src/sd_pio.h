#ifndef SD_PIO_H
#define SD_PIO_H

#include <stdint.h>

#define SD_HOST_BASE	0xE0C00000	/* SceSdif1, the game card slot's host */

/* Powers the game card slot and brings its SD card up; 0, or -1 (logged) */
int sd_init(void);
/* Reads count 512-byte sectors from sector on; 0, or -1 on a card error or timeout. */
int sd_read_sectors(uint32_t sector, void *buf, uint32_t count);
/* Writes count 512-byte sectors from sector on; 0, or -1 on a card error or timeout. */
int sd_write_sectors(uint32_t sector, const void *buf, uint32_t count);
/* The slot off, as before a restart */
void sd_power_off(void);

/* The card as sd_init left it (selected, 4-bit bus), for U-Boot to go on with */
struct sd_card_info {
	uint32_t sectors;
	uint16_t rca;
	int block_addressing;	/* SDHC and SDXC: arguments in sectors, not bytes */
};
const struct sd_card_info *sd_card(void);

#endif
