/*
 * Multi-sector PIO reads and writes. libbaremetal reads one sector per card command
 * (msif_read_sector, vita-libbaremetal src/msif.c, xerpi, MIT), about 0.5 ms each; one
 * EX_SET_CMD for a whole run, then for each BREQ one READ_LONG_DATA or WRITE_LONG_DATA
 * TPC of 512 bytes, CED after the last. Every wait has a timeout; a card error or
 * timeout fails the transfer.
 */

#include <stdint.h>
#include <string.h>
#include <baremetal/utils.h>
#include "msif_pio.h"

#define MSIF_BASE		0xE0900000
#define MSIF_COMMAND		(MSIF_BASE + 0x30)
#define MSIF_DATA		(MSIF_BASE + 0x34)
#define MSIF_STATUS		(MSIF_BASE + 0x38)
#define STATUS_TIMEOUT		0x0100
#define STATUS_CRC_ERROR	0x0200
#define STATUS_READY		0x1000
#define STATUS_UNK1		0x2000
#define STATUS_FIFO_RW		0x4000

#define TPC_GET_INT		0x7000
#define TPC_READ_LONG_DATA	0x2000
#define TPC_EX_SET_CMD		0x9000
#define TPC_WRITE_LONG_DATA	0xD000
#define INT_CMDNK		0x01
#define INT_BREQ		0x20
#define INT_ERR			0x40
#define INT_CED			0x80
#define CMD_READ_DATA		0x20
#define CMD_WRITE_DATA		0x21

#define SYSTIME_LO		0xE20B6000	/* long-range timer 5, 1 MHz */
#define TIMEOUT_US		1000000

static int wait_status(uint16_t bits)
{
	uint32_t start = read32(SYSTIME_LO);
	uint16_t s;

	do {
		s = read16(MSIF_STATUS);
		if (s & (STATUS_TIMEOUT | STATUS_CRC_ERROR))
			return -1;
		if (read32(SYSTIME_LO) - start > TIMEOUT_US)
			return -1;
	} while (!(s & bits));
	return 0;
}

static void tpc(uint16_t t, uint16_t size)
{
	write16(t | (size & 0x7FF), MSIF_COMMAND);
}

static int fifo_write(const void *buf, uint32_t size)
{
	uint32_t w[2];

	for (uint32_t off = 0; off < size; off += 8) {
		uint32_t n = size - off < 8 ? size - off : 8;

		memset(w, 0, sizeof(w));
		memcpy(w, (const uint8_t *)buf + off, n);
		if (wait_status(STATUS_FIFO_RW))
			return -1;
		write32(w[0], MSIF_DATA);
		write32(w[1], MSIF_DATA);
	}
	return 0;
}

static int fifo_read(void *buf, uint32_t size)
{
	uint32_t w[2];

	for (uint32_t off = 0; off < size; off += 8) {
		uint32_t n = size - off < 8 ? size - off : 8;

		if (wait_status(STATUS_FIFO_RW))
			return -1;
		w[0] = read32(MSIF_DATA);
		w[1] = read32(MSIF_DATA);
		memcpy((uint8_t *)buf + off, w, n);
	}
	return 0;
}

/* The card's INT register until one of @want; ERR or CMDNK fail. */
static int wait_int(uint8_t want)
{
	uint32_t start = read32(SYSTIME_LO);

	for (;;) {
		uint32_t w[2];

		tpc(TPC_GET_INT, 1);
		if (wait_status(STATUS_FIFO_RW))
			return -1;
		w[0] = read32(MSIF_DATA);
		w[1] = read32(MSIF_DATA);
		if (wait_status(STATUS_READY))
			return -1;
		if ((uint8_t)w[0] & (INT_ERR | INT_CMDNK))
			return -1;
		if ((uint8_t)w[0] & want)
			return 0;
		if (read32(SYSTIME_LO) - start > TIMEOUT_US)
			return -1;
	}
}

static int msif_rw(int write, uint32_t sector, void *buf, uint32_t count)
{
	while (count) {
		uint32_t n = count > 0x100 ? 0x100 : count;
		uint8_t cmd[7] = {
			write ? CMD_WRITE_DATA : CMD_READ_DATA,
			n >> 8, n, sector >> 24, sector >> 16, sector >> 8, sector,
		};

		tpc(TPC_EX_SET_CMD, sizeof(cmd));
		if (fifo_write(cmd, sizeof(cmd)) || wait_status(STATUS_READY) ||
		    wait_status(STATUS_UNK1))
			return -1;
		for (uint32_t i = 0; i < n; i++) {
			if (wait_int(INT_BREQ))
				return -1;
			tpc(write ? TPC_WRITE_LONG_DATA : TPC_READ_LONG_DATA, 512);
			if ((write ? fifo_write(buf, 512) : fifo_read(buf, 512)) ||
			    wait_status(STATUS_READY) || wait_status(STATUS_UNK1))
				return -1;
			buf = (uint8_t *)buf + 512;
		}
		if (wait_int(INT_CED))
			return -1;
		sector += n;
		count -= n;
	}
	return 0;
}

int msif_read_sectors(uint32_t sector, void *buf, uint32_t count)
{
	return msif_rw(0, sector, buf, count);
}

int msif_write_sectors(uint32_t sector, const void *buf, uint32_t count)
{
	return msif_rw(1, sector, (void *)buf, count);
}
