/*
 * Loader -> payload handoff for the Android boot (the Vita emulator
 * baremetal/sgx_probe/loader/android.c).
 *
 * The loader appends it to the payload at VITA_HANDOFF_OFFSET; the payload
 * bootstrap copies both to the payload address, so the payload finds it at
 * PAYLOAD_PADDR + VITA_HANDOFF_OFFSET, clear of its own image and .bss.
 * The loader's copy is the baremetal loader; keep
 * them equal.
 *
 * Each disk is one or more files on ux0 given as extents of the card that holds
 * ux0 (card: the memory card, or an SD card in the game card slot, which an
 * SD2Vita adapter holds): 512-byte card sectors, in disk order. An extent whose start is
 * VITA_HANDOFF_HOLE has no card sectors: its count sectors read as zeros and
 * cannot be written (the DONT_CARE chunks of a sparse image). The payload
 * exposes nothing else of the card and reads no file itself: cmdline.txt
 * comes along in the handoff.
 *
 * Sony's firmware for the devices Linux drives (Venezia, the VIP, the WLAN/BT
 * module) comes along too: the loader has the Vita OS's firmware loader
 * (SceSblFwLoader) decrypt each module's data segment from os0:kd, as Sony's
 * drivers do, and places it from VITA_HANDOFF_FIRMWARE_OFFSET on; nothing of
 * Sony's is in any image we build. Linux gets them under the names its
 * drivers request (/chosen vita,firmware and vita,firmware-names).
 */
#ifndef VITA_HANDOFF_H
#define VITA_HANDOFF_H

#include <stdint.h>

#define VITA_HANDOFF_MAGIC	0x4f484156	/* "VAHO" */
#define VITA_HANDOFF_VERSION	4
#define VITA_HANDOFF_OFFSET	0x100000
#define VITA_HANDOFF_MAX_DISKS	4
#define VITA_HANDOFF_MAX_EXTENTS 256
#define VITA_HANDOFF_MAX_FIRMWARE 4
/* the first firmware image, from the handoff's start: past the extents */
#define VITA_HANDOFF_FIRMWARE_OFFSET 0x1000

/* The card the extents address */
#define VITA_HANDOFF_CARD_MEMORY	0	/* the memory card (SceMsif) */
#define VITA_HANDOFF_CARD_SD		1	/* an SD card in the game card slot (SceSdif1) */

/* An extent at VITA_HANDOFF_HOLE has no card sectors: a sparse image's hole, zeros */
#define VITA_HANDOFF_HOLE	0xffffffffu

struct vita_handoff_extent {
	uint32_t start;
	uint32_t count;
};

struct vita_handoff_disk {
	char label[16];			/* "emmc", "sdcard" */
	uint32_t first_extent;		/* index into extents[] */
	uint32_t nr_extents;
};

struct vita_handoff_firmware {
	char name[32];			/* as Linux's drivers request it: "vita/vnzimg.bin" */
	uint32_t offset;		/* from the handoff's start, 4 KiB aligned */
	uint32_t size;
};

struct vita_handoff {
	uint32_t magic;
	uint32_t version;
	uint32_t size;			/* bytes, extents and firmware included */
	char cmdline[256];		/* <dir>/cmdline.txt, appended to the kernel's */
	uint32_t nr_disks;
	struct vita_handoff_disk disks[VITA_HANDOFF_MAX_DISKS];
	uint32_t nr_firmware;
	struct vita_handoff_firmware firmware[VITA_HANDOFF_MAX_FIRMWARE];
	uint32_t card;			/* VITA_HANDOFF_CARD_* */
	uint32_t ux0;			/* the card sector ux0's exFAT volume starts at */
	uint32_t nr_extents;
	struct vita_handoff_extent extents[];
};

#endif
