#ifndef EXFAT_FSCK_H
#define EXFAT_FSCK_H

#include <stdint.h>

struct exfat_fsck_ops {
	int (*read_sectors)(uint32_t sector, void *buf, uint32_t count);
	int (*write_sectors)(uint32_t sector, const void *buf, uint32_t count);
	void (*log)(const char *msg);
	void (*progress)(const char *phase, uint32_t done, uint32_t total);
};

/*
 * Checks whether the exFAT volume at vol_start has VolumeDirty (0x0002) set.
 * Reads only the boot sector. Returns 1 if dirty, 0 if clean, -1 on I/O or
 * signature error.
 */
int exfat_fsck_is_dirty(uint32_t vol_start, const struct exfat_fsck_ops *ops);

/*
 * Audits ux0's active TexFAT/exFAT allocation bitmap directly against the live
 * directory tree (never reads or writes the stale secondary TexFAT copy).
 * Uses caller-supplied scratch memory (no static BSS buffers).
 * When repair != 0 and the volume is structurally clean except for orphan
 * bitmap bits (boot checksum ok, ovf=0, bad_chain=0, bad_ent=0, unk=0,
 * cross=0, missing=0), clears only those orphan bits in the active bitmap
 * (wrapping the changed sector writes with VolumeDirty). If VolumeDirty is set
 * and the volume checks clean with zero orphans, clears VolumeDirty.
 *
 * Returns 0 on completion (clean, repaired, or read-only audit), -1 on I/O or
 * validation error.
 */
int exfat_fsck_check(uint32_t vol_start, void *scratch, uint32_t scratch_size,
		     int repair, const struct exfat_fsck_ops *ops);

#endif
