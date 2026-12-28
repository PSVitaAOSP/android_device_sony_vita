/*
 * The SD card in the game card slot (an SD2Vita adapter's microSD), on SceSdif1: a standard SD
 * host (SD Host Controller Specification 2.00, vendor version 0x89) at 0xE0C00000.
 *
 * The bring-up is Sony's: SceSdstor powers the slot (ksceSysconCtrlSdPower(1): Syscon 0x0888)
 * and clears ScePervasiveMisc +0x194 bit 0 (ScePervasiveForDriver_E6728E30) before SceSdif sets
 * the host's pads, resets and clocks it and selects 3.3 V signalling (as libbaremetal's
 * sdif_reset copies it). The card is then identified as the SD specification gives it (CMD0,
 * CMD8, ACMD41, CMD2, CMD3, CMD9, CMD7, ACMD6) and runs on the 4-bit bus at 24 MHz, the clock
 * SceSdif sets for 25 MHz cards. Reads are PIO, a whole run of sectors per CMD18 (the host
 * sends CMD12). Every wait has a timeout; an error fails the transfer.
 */

#include <stdint.h>
#include <string.h>
#include <baremetal/mmc.h>
#include <baremetal/pervasive.h>
#include <baremetal/sdhci.h>
#include <baremetal/syscon.h>
#include <baremetal/sysroot.h>
#include <baremetal/utils.h>
#include "bootloader.h"
#include "sd_pio.h"

#define SD_BASE			SD_HOST_BASE
#define SD_HOST			1
#define MISC_GAME_CARD		0xE3100194	/* ScePervasiveMisc +0x194 */
#define SYSCON_SD_POWER		0x0888
#define SYSTIME_LO		0xE20B6000	/* long-range timer 5, 1 MHz */
#define TIMEOUT_US		1000000
#define SECTOR			512
#define MAX_BLOCKS		0xFFFF		/* the block count register */
#define SD_CLOCK_DIV_INIT	0x80		/* 48 MHz / 256: identification */
#define SD_CLOCK_DIV_25MHZ	0x01		/* 48 MHz / 2 */
#define SD_OCR_VDD		0x00300000	/* 3.2 to 3.4 V */
#define SD_CMD_APP_SEND_SCR	51

static struct sd_card_info card;

static uint8_t rd8(uint32_t reg) { return read8(SD_BASE + reg); }
static uint16_t rd16(uint32_t reg) { return read16(SD_BASE + reg); }
static uint32_t rd32(uint32_t reg) { return read32(SD_BASE + reg); }
static void wr8(uint8_t v, uint32_t reg) { write8(v, SD_BASE + reg); }
static void wr16(uint16_t v, uint32_t reg) { write16(v, SD_BASE + reg); }
static void wr32(uint32_t v, uint32_t reg) { write32(v, SD_BASE + reg); }

static int timed_out(uint32_t start)
{
	return read32(SYSTIME_LO) - start > TIMEOUT_US;
}

/* The command and data lines back to idle after an error */
static void reset_lines(void)
{
	uint32_t start = read32(SYSTIME_LO);

	wr8(SDHCI_RESET_CMD | SDHCI_RESET_DATA, SDHCI_SOFTWARE_RESET);
	while (rd8(SDHCI_SOFTWARE_RESET) & (SDHCI_RESET_CMD | SDHCI_RESET_DATA))
		if (timed_out(start))
			break;
	wr32(SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
}

/* Waits for all of @bits in the interrupt status and clears them; -1 on an error or timeout. */
static int wait_int(uint32_t bits)
{
	uint32_t start = read32(SYSTIME_LO), s;

	do {
		s = rd32(SDHCI_INT_STATUS);
		if (s & SDHCI_INT_ERROR) {
			LOG("SD card: error status 0x%08X\n", s);
			reset_lines();
			return -1;
		}
		if (timed_out(start)) {
			LOG("SD card: no status 0x%08X (0x%08X)\n", bits, s);
			reset_lines();
			return -1;
		}
	} while ((s & bits) != bits);
	wr32(bits, SDHCI_INT_STATUS);
	return 0;
}

/*
 * A command, with @blocks sectors to read after it when @blocks is not 0. The response in r
 * (four words for a long one, one otherwise):
 * r[0] the short one, or the long one's bits 127:96 to 31:0 (the host strips the CRC byte).
 */
static int sd_cmd_rw(uint8_t idx, uint32_t arg, uint32_t rsp, uint32_t blocks,
		     int write, uint32_t *r)
{
	uint32_t start = read32(SYSTIME_LO), flags, mask = SDHCI_CMD_INHIBIT;

	if (blocks)
		mask |= SDHCI_DATA_INHIBIT;
	while (rd32(SDHCI_PRESENT_STATE) & mask) {
		if (timed_out(start)) {
			LOG("SD card: the lines stay busy (0x%08X)\n", rd32(SDHCI_PRESENT_STATE));
			reset_lines();
			return -1;
		}
	}
	if (!(rsp & MMC_RSP_PRESENT))
		flags = SDHCI_CMD_RESP_NONE;
	else if (rsp & MMC_RSP_136)
		flags = SDHCI_CMD_RESP_LONG;
	else if (rsp & MMC_RSP_BUSY)
		flags = SDHCI_CMD_RESP_SHORT_BUSY;
	else
		flags = SDHCI_CMD_RESP_SHORT;
	if (rsp & MMC_RSP_CRC)
		flags |= SDHCI_CMD_CRC;
	if (rsp & MMC_RSP_OPCODE)
		flags |= SDHCI_CMD_INDEX;
	if (blocks) {
		flags |= SDHCI_CMD_DATA;
		wr16(SDHCI_MAKE_BLKSZ(0, SECTOR), SDHCI_BLOCK_SIZE);
		wr16((uint16_t)blocks, SDHCI_BLOCK_COUNT);
		wr16((write ? 0 : SDHCI_TRNS_READ) |
		     (blocks > 1 ? SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN |
				   SDHCI_TRNS_ACMD12 : 0), SDHCI_TRANSFER_MODE);
	}
	wr32(SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
	wr32(arg, SDHCI_ARGUMENT);
	wr16(SDHCI_MAKE_CMD(idx, flags), SDHCI_COMMAND);
	if (wait_int(SDHCI_INT_RESPONSE)) {
		LOG("SD card: CMD%u failed\n", idx);
		return -1;
	}
	if (rsp & MMC_RSP_136) {
		for (int i = 0; i < 4; i++) {
			r[i] = rd32(SDHCI_RESPONSE + (3 - i) * 4) << 8;
			if (i != 3)
				r[i] |= rd8(SDHCI_RESPONSE + (3 - i) * 4 - 1);
		}
	} else if (r) {
		r[0] = rd32(SDHCI_RESPONSE);
	}
	if ((rsp & MMC_RSP_BUSY) && wait_int(SDHCI_INT_DATA_END))
		return -1;
	return 0;
}

static int sd_cmd(uint8_t idx, uint32_t arg, uint32_t rsp, uint32_t blocks, uint32_t *r)
{
	return sd_cmd_rw(idx, arg, rsp, blocks, 0, r);
}

/* CMD13 until the card is ready for data again: it has programmed what it took */
static int sd_wait_programmed(void)
{
	uint32_t start = read32(SYSTIME_LO), status;

	do {
		if (sd_cmd(MMC_CMD_SEND_STATUS, (uint32_t)card.rca << 16,
			   MMC_RSP_R1, 0, &status))
			return -1;
		if (status & MMC_STATUS_MASK) {
			LOG("SD card: status 0x%08X after a write\n", status);
			return -1;
		}
		if (timed_out(start))
			return -1;
	} while (!(status & MMC_STATUS_RDY_FOR_DATA) ||
		 (status & MMC_STATUS_CURR_STATE) == MMC_STATE_PRG);
	return 0;
}

static int sd_app_cmd(uint8_t idx, uint32_t arg, uint32_t rsp, uint32_t *r)
{
	uint32_t status;

	if (sd_cmd(MMC_CMD_APP_CMD, (uint32_t)card.rca << 16, MMC_RSP_R1, 0, &status))
		return -1;
	return sd_cmd(idx, arg, rsp, 0, r);
}

static int set_clock(uint16_t div)
{
	uint32_t start = read32(SYSTIME_LO);

	wr16(0, SDHCI_CLOCK_CONTROL);
	wr16(SDHCI_CLOCK_INT_EN | (div & SDHCI_DIV_MASK) << SDHCI_DIVIDER_SHIFT,
	     SDHCI_CLOCK_CONTROL);
	while (!(rd16(SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE)) {
		if (timed_out(start)) {
			LOG("SD card: the host's clock does not settle\n");
			return -1;
		}
	}
	wr16(rd16(SDHCI_CLOCK_CONTROL) | SDHCI_CLOCK_CARD_EN, SDHCI_CLOCK_CONTROL);
	return 0;
}

/* Bits [start, start + len) of a long response (r[0] holds bits 127:96) */
static uint32_t rsp_bits(const uint32_t r[4], unsigned start, unsigned len)
{
	unsigned word = 3 - start / 32, shift = start % 32;
	uint64_t v = r[word] >> shift;

	if (shift + len > 32)
		v |= (uint64_t)r[word - 1] << (32 - shift);
	return (uint32_t)(v & ((1ull << len) - 1));
}

/* Sony's host bring-up for the game card slot: pads, reset, clock gate, 3.3 V signalling */
static void host_bring_up(void)
{
	uint32_t soc = pervasive_get_soc_revision();

	if ((soc & 0x1ff00) == 0)
		pervasive_sdif_misc_0x110_0x11C(SD_HOST, sysroot_model_is_dolce() ? 0 : 0x200);
	else if ((soc & 0x1ff00) == 0x100)
		pervasive_sdif_misc_0x310(SD_HOST,
					  (syscon_get_hardware_info() & 0xff0000) < 0x800000 ? 2 : 3);
	pervasive_reset_enter_sdif(SD_HOST);
	pervasive_reset_exit_sdif(SD_HOST);
	pervasive_clock_enable_sdif(SD_HOST);
	pervasive_sdif_misc_0x124(SD_HOST, 0);
}

int sd_init(void)
{
	uint32_t r[4], ocr, start, csd_structure, pstate;
	uint8_t cd_test = 0;
	int v2;

	memset(&card, 0, sizeof(card));
	syscon_short_command_write(SYSCON_SD_POWER, 1, 1);
	write32(read32(MISC_GAME_CARD) & ~1u, MISC_GAME_CARD);
	dmb();
	wait_us(50000);	/* let the 3.3 V slot rail and card-detect switch settle */
	host_bring_up();

	start = read32(SYSTIME_LO);
	wr8(SDHCI_RESET_ALL, SDHCI_SOFTWARE_RESET);
	while (rd8(SDHCI_SOFTWARE_RESET) & SDHCI_RESET_ALL) {
		if (timed_out(start)) {
			LOG("SD card: the host does not leave its reset\n");
			return -1;
		}
	}
	wr8(14, SDHCI_TIMEOUT_CONTROL);
	start = read32(SYSTIME_LO);
	do {
		pstate = rd32(SDHCI_PRESENT_STATE);
		if ((pstate & (SDHCI_CARD_STATE_STABLE | SDHCI_CARD_PRESENT)) ==
		    (SDHCI_CARD_STATE_STABLE | SDHCI_CARD_PRESENT))
			break;
	} while (!timed_out(start));
	if (!(pstate & SDHCI_CARD_PRESENT)) {
		LOG("SD card: PRESENT_STATE 0x%08X (no CD, forcing CD test)\n", pstate);
		cd_test = SDHCI_CTRL_CD_TEST_INS | SDHCI_CTRL_CD_TEST;
	}
	/* status bits without interrupts: this loader polls */
	wr32(0, SDHCI_SIGNAL_ENABLE);
	wr32(SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END | SDHCI_INT_DATA_AVAIL |
	     SDHCI_INT_SPACE_AVAIL | SDHCI_INT_ERROR_MASK, SDHCI_INT_ENABLE);
	wr32(SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);

	wr8(cd_test, SDHCI_HOST_CONTROL);
	wr8(SDHCI_POWER_330, SDHCI_POWER_CONTROL);
	wr8(SDHCI_POWER_330 | SDHCI_POWER_ON, SDHCI_POWER_CONTROL);
	if (set_clock(SD_CLOCK_DIV_INIT))
		return -1;
	wait_us(10000);	/* power-up ramp and >=74 clocks */

	if (sd_cmd(MMC_CMD_GO_IDLE_STATE, 0, MMC_RSP_NONE, 0, NULL))
		return -1;
	/* an SD 2.00 card echoes the check pattern: it takes HCS */
	v2 = sd_cmd(SD_CMD_SEND_IF_COND, 0x1AA, MMC_RSP_R7, 0, r) == 0 && (r[0] & 0xFFF) == 0x1AA;
	start = read32(SYSTIME_LO);
	do {
		if (sd_app_cmd(SD_CMD_APP_SEND_OP_COND, (v2 ? OCR_HCS : 0) | SD_OCR_VDD,
			       MMC_RSP_R3, &ocr))
			return -1;
		if (timed_out(start)) {
			LOG("SD card: still busy after ACMD41 (OCR 0x%08X)\n", ocr);
			return -1;
		}
	} while (!(ocr & OCR_BUSY));
	card.block_addressing = v2 && (ocr & OCR_HCS);

	if (sd_cmd(MMC_CMD_ALL_SEND_CID, 0, MMC_RSP_R2, 0, r) ||
	    sd_cmd(SD_CMD_SEND_RELATIVE_ADDR, 0, MMC_RSP_R6, 0, r))
		return -1;
	card.rca = (uint16_t)(r[0] >> 16);
	if (sd_cmd(MMC_CMD_SEND_CSD, (uint32_t)card.rca << 16, MMC_RSP_R2, 0, r))
		return -1;
	csd_structure = rsp_bits(r, 126, 2);
	if (csd_structure == 1) {
		card.sectors = (rsp_bits(r, 48, 22) + 1) * 1024;
	} else if (csd_structure == 0) {
		uint32_t c_size = rsp_bits(r, 62, 12), mult = rsp_bits(r, 47, 3);
		uint32_t bl_len = rsp_bits(r, 80, 4);

		card.sectors = ((c_size + 1) << (mult + 2)) << bl_len >> 9;
	} else {
		LOG("SD card: CSD structure %u\n", csd_structure);
		return -1;
	}
	if (sd_cmd(MMC_CMD_SELECT_CARD, (uint32_t)card.rca << 16, MMC_RSP_R1b, 0, r) ||
	    sd_app_cmd(SD_CMD_APP_SET_BUS_WIDTH, 2, MMC_RSP_R1, r))
		return -1;
	wr8(rd8(SDHCI_HOST_CONTROL) | SDHCI_CTRL_4BITBUS, SDHCI_HOST_CONTROL);
	if (!card.block_addressing && sd_cmd(MMC_CMD_SET_BLOCKLEN, SECTOR, MMC_RSP_R1, 0, r))
		return -1;
	if (set_clock(SD_CLOCK_DIV_25MHZ))
		return -1;
	LOG("SD card: %u MiB, %s, RCA 0x%04X, 4-bit bus at 24 MHz\n", card.sectors >> 11,
	    card.block_addressing ? "SDHC/SDXC" : "SDSC", card.rca);
	return 0;
}

static int sd_rw(int write, uint32_t sector, void *buf, uint32_t count)
{
	uint8_t *ptr = buf;

	if (!card.sectors || sector >= card.sectors || count > card.sectors - sector) {
		LOG("SD card: sectors %u+%u past the card (%u)\n", sector, count, card.sectors);
		return -1;
	}
	while (count) {
		uint32_t n = count > MAX_BLOCKS ? MAX_BLOCKS : count, status;
		uint8_t idx = write
			? (n > 1 ? MMC_CMD_WRITE_MULTIPLE_BLOCK : MMC_CMD_WRITE_SINGLE_BLOCK)
			: (n > 1 ? MMC_CMD_READ_MULTIPLE_BLOCK : MMC_CMD_READ_SINGLE_BLOCK);

		if (sd_cmd_rw(idx, card.block_addressing ? sector : sector * SECTOR,
			      MMC_RSP_R1, n, write, &status))
			return -1;
		for (uint32_t b = 0; b < n; b++, ptr += SECTOR) {
			if (wait_int(write ? SDHCI_INT_SPACE_AVAIL : SDHCI_INT_DATA_AVAIL))
				return -1;
			for (unsigned w = 0; w < SECTOR; w += 4) {
				uint32_t v;

				if (write) {
					memcpy(&v, ptr + w, 4);
					wr32(v, SDHCI_BUFFER);
				} else {
					v = rd32(SDHCI_BUFFER);
					memcpy(ptr + w, &v, 4);
				}
			}
		}
		if (wait_int(SDHCI_INT_DATA_END))
			return -1;
		if (write && sd_wait_programmed())
			return -1;
		sector += n;
		count -= n;
	}
	return 0;
}

int sd_read_sectors(uint32_t sector, void *buf, uint32_t count)
{
	return sd_rw(0, sector, buf, count);
}

int sd_write_sectors(uint32_t sector, const void *buf, uint32_t count)
{
	return sd_rw(1, sector, (void *)buf, count);
}

const struct sd_card_info *sd_card(void)
{
	return &card;
}

void sd_power_off(void)
{
	wr8(0, SDHCI_POWER_CONTROL);
	syscon_short_command_write(SYSCON_SD_POWER, 0, 1);
}
