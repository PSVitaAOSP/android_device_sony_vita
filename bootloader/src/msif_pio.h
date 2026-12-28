#ifndef MSIF_PIO_H
#define MSIF_PIO_H

#include <stdint.h>

/* Reads count 512-byte sectors from sector on; 0, or -1 on a card error or timeout. */
int msif_read_sectors(uint32_t sector, void *buf, uint32_t count);
/* Writes count 512-byte sectors from sector on; 0, or -1 on a card error or timeout. */
int msif_write_sectors(uint32_t sector, const void *buf, uint32_t count);

#endif
