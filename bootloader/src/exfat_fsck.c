/*
 * Bare-metal exFAT/TexFAT allocation bitmap audit and orphan repair.
 *
 * Runs before U-Boot and Linux when no OS holds ux0: mounted. Never reads or
 * writes the inactive TexFAT FAT/bitmap copy (Sony's Vita OS leaves copy 1
 * stale). Only clears orphan bits (1 -> 0) and only when the boot checksum and
 * entire directory tree check clean with zero errors, unknowns, cross-links, or
 * missing bits.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "exfat_fsck.h"

#define SECTOR			512u
#define VOLUME_FLAGS		0x6au
#define FLAG_DIRTY		0x0002u

#define EXFAT_ENTRY_BITMAP	0x81u
#define EXFAT_ENTRY_UPCASE	0x82u
#define EXFAT_ENTRY_LABEL	0x83u
#define EXFAT_ENTRY_FILE	0x85u
#define EXFAT_ENTRY_STREAM	0xc0u
#define EXFAT_ENTRY_NAME	0xc1u
#define EXFAT_ATTR_DIRECTORY	0x10u
#define EXFAT_NO_FAT_CHAIN	0x02u
#define EXFAT_EOC		0xffffffffu
#define EXFAT_BAD		0xfffffff7u

#define FSCK_STACK_DEPTH	4096u
#define FSCK_MAX_FAT_RAM	(24u * 1024u * 1024u)
#define FSCK_MAX_BM_RAM		(4u * 1024u * 1024u)
#define FSCK_CHUNK_SECTORS	64u

struct fsck_vol {
	uint32_t start;
	unsigned clus_shift;
	uint32_t fats[2];
	uint32_t fat_sectors;
	unsigned nr_fats;
	unsigned active;
	uint32_t heap;
	uint32_t clusters;
	uint32_t root;
};

struct fsck_dir {
	uint32_t first_cluster;
	uint64_t length;
	uint8_t no_fat_chain;
	uint8_t depth;
	uint16_t pad;
};

struct fsck_bm {
	int found;
	uint32_t first_cluster;
	uint64_t length;
};

struct fsck_ctx {
	const struct exfat_fsck_ops *ops;
	struct fsck_vol vol;
	uint8_t *io_buf;
	uint32_t io_buf_sectors;
	uint32_t *fat_ram;
	uint32_t fat_ram_entries;
	uint8_t fat_sec[SECTOR];
	uint32_t fat_sec_num;
	uint8_t *seen;
	uint8_t *disk_bm;
	uint32_t bm_bytes;
	uint32_t seen_count;
	uint32_t dirs;
	uint32_t files;
	uint32_t max_depth;
	uint32_t bad_chains;
	uint32_t crosslinks;
	uint32_t bad_entries;
	uint32_t unknown_types;
	uint32_t stack_overflow;
	struct fsck_bm bm[2];
	struct fsck_bm upcase;
};

static inline uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t get_le64(const uint8_t *p)
{
	return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static inline int bm_get(const uint8_t *bm, uint32_t cluster)
{
	uint32_t idx = cluster - 2u;

	return (bm[idx >> 3] >> (idx & 7u)) & 1;
}

static inline void bm_set(uint8_t *bm, uint32_t cluster)
{
	uint32_t idx = cluster - 2u;

	bm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}

static inline int cluster_valid(const struct fsck_vol *vol, uint32_t c)
{
	return c >= 2u && c < vol->clusters + 2u;
}

static inline uint32_t cluster_sector(const struct fsck_vol *vol, uint32_t c)
{
	return vol->heap + ((c - 2u) << vol->clus_shift);
}

static void fsck_progress(const struct exfat_fsck_ops *ops,
			  const char *phase, uint32_t done, uint32_t total)
{
	if (!ops || !ops->progress)
		return;
	if (total && done > total)
		done = total;
	ops->progress(phase, done, total);
}

static void fsck_log(const struct exfat_fsck_ops *ops, const char *fmt, ...)
{
	char line[256];
	va_list ap;

	if (!ops || !ops->log)
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	line[sizeof(line) - 1u] = '\0';
	ops->log(line);
}

static void *arena_alloc(uint8_t **cur, uint32_t *rem, uint32_t size)
{
	uint32_t aligned = (size + 63u) & ~63u;
	void *p;

	if (aligned > *rem)
		return NULL;
	p = *cur;
	*cur += aligned;
	*rem -= aligned;
	memset(p, 0, size);
	return p;
}

static uint32_t fsck_fat_next(struct fsck_ctx *f, uint32_t cluster)
{
	uint32_t sector;

	if (f->fat_ram && cluster < f->fat_ram_entries)
		return f->fat_ram[cluster];
	sector = f->vol.fats[f->vol.active] + cluster / (SECTOR / 4u);
	if (sector != f->fat_sec_num) {
		if (f->ops->read_sectors(sector, f->fat_sec, 1) < 0)
			return EXFAT_EOC;
		f->fat_sec_num = sector;
	}
	return get_le32(f->fat_sec + (cluster % (SECTOR / 4u)) * 4u);
}

static uint32_t fsck_chain_next(struct fsck_ctx *f, uint32_t cluster,
				uint64_t length, int no_fat_chain, uint32_t index)
{
	if (no_fat_chain) {
		uint64_t clus_size = (uint64_t)SECTOR << f->vol.clus_shift;
		uint64_t need = (length + clus_size - 1u) >> (f->vol.clus_shift + 9u);

		return (uint64_t)index + 1u < need ? cluster + 1u : EXFAT_EOC;
	}
	return fsck_fat_next(f, cluster);
}

static int verify_boot_checksum(const struct exfat_fsck_ops *ops, uint32_t vol_start,
				uint8_t *sec_buf)
{
	uint32_t sum = 0;

	for (unsigned s = 0; s < 11u; s++) {
		if (ops->read_sectors(vol_start + s, sec_buf, 1) < 0)
			return -1;
		for (unsigned i = 0; i < SECTOR; i++) {
			if (s == 0 && (i == 0x6au || i == 0x6bu || i == 0x70u))
				continue;
			sum = ((sum & 1u) ? 0x80000000u : 0u) + (sum >> 1) + sec_buf[i];
		}
	}
	if (ops->read_sectors(vol_start + 11u, sec_buf, 1) < 0)
		return -1;
	for (unsigned i = 0; i < SECTOR; i += 4u) {
		if (get_le32(sec_buf + i) != sum)
			return 0;
	}
	return 1;
}

static void format_name(const uint16_t *u16, unsigned len, char *out, unsigned out_sz)
{
	unsigned i = 0;

	while (i < len && i + 1u < out_sz) {
		out[i] = u16[i] < 128u ? (char)u16[i] : '?';
		i++;
	}
	out[i] = '\0';
}

static void mark_chain(struct fsck_ctx *f, uint32_t first, uint64_t length,
		       int no_fat_chain, const char *what, int allow_zero_len)
{
	uint64_t clus_size = (uint64_t)SECTOR << f->vol.clus_shift;
	uint64_t need = length ? (length + clus_size - 1u) >> (f->vol.clus_shift + 9u) : 0;
	uint32_t c = first, steps = 0;

	if (!first || (!length && allow_zero_len))
		return;
	if (!length && !allow_zero_len)
		need = f->vol.clusters;
	if (need > f->vol.clusters) {
		f->bad_chains++;
		if (f->bad_chains <= 4u)
			fsck_log(f->ops, "fsck: bad length on %s (first=%u len=%llu)\n",
				 what, first, (unsigned long long)length);
		return;
	}
	while (c != EXFAT_EOC) {
		if (!cluster_valid(&f->vol, c)) {
			f->bad_chains++;
			if (f->bad_chains <= 4u)
				fsck_log(f->ops, "fsck: bad cluster %u in %s (first=%u step=%u)\n",
					 c, what, first, steps);
			return;
		}
		if (bm_get(f->seen, c)) {
			f->crosslinks++;
			if (f->crosslinks <= 8u)
				fsck_log(f->ops, "fsck: cross-link cluster %u in %s (first=%u step=%u)\n",
					 c, what, first, steps);
			return;
		}
		bm_set(f->seen, c);
		f->seen_count++;
		steps++;
		if (steps > f->vol.clusters) {
			f->bad_chains++;
			return;
		}
		if (no_fat_chain) {
			if (steps >= need)
				break;
			c++;
		} else {
			uint32_t next = fsck_fat_next(f, c);

			if (next == EXFAT_EOC || next == EXFAT_BAD) {
				if (next == EXFAT_BAD)
					f->bad_chains++;
				break;
			}
			c = next;
		}
	}
}

static int read_bitmap(struct fsck_ctx *f, const struct fsck_bm *info, uint8_t *dst)
{
	uint32_t clus_sec = 1u << f->vol.clus_shift;
	uint32_t total = f->bm_bytes;
	uint32_t rem = f->bm_bytes;
	uint32_t off = 0;
	uint32_t c = info->first_cluster;
	uint32_t index = 0;

	if (info->length < f->bm_bytes)
		return -1;
	fsck_progress(f->ops, "Checking bitmap", 0, total);
	while (rem > 0 && cluster_valid(&f->vol, c)) {
		uint32_t base_sec = cluster_sector(&f->vol, c);

		for (uint32_t s = 0; s < clus_sec && rem > 0; ) {
			uint32_t batch = clus_sec - s;
			uint32_t take;

			if (batch > f->io_buf_sectors)
				batch = f->io_buf_sectors;
			if (f->ops->read_sectors(base_sec + s, f->io_buf, batch) < 0)
				return -1;
			take = batch * SECTOR;
			if (take > rem)
				take = rem;
			memcpy(dst + off, f->io_buf, take);
			off += take;
			rem -= take;
			s += batch;
			fsck_progress(f->ops, "Checking bitmap", off, total);
		}
		if (rem == 0)
			break;
		c = fsck_chain_next(f, c, info->length, 0, index++);
	}
	return rem == 0 ? 0 : -1;
}

static int set_volume_dirty(struct fsck_ctx *f, int dirty)
{
	uint16_t flags;

	if (f->ops->read_sectors(f->vol.start, f->io_buf, 1) < 0)
		return -1;
	if (memcmp(f->io_buf + 3, "EXFAT   ", 8) != 0)
		return -1;
	flags = get_le16(f->io_buf + VOLUME_FLAGS);
	flags = dirty ? (uint16_t)(flags | FLAG_DIRTY)
		      : (uint16_t)(flags & ~FLAG_DIRTY);
	f->io_buf[VOLUME_FLAGS] = (uint8_t)flags;
	f->io_buf[VOLUME_FLAGS + 1u] = (uint8_t)(flags >> 8);
	return f->ops->write_sectors(f->vol.start, f->io_buf, 1);
}

static int clear_orphan_bitmap_sectors(struct fsck_ctx *f, uint32_t orphans)
{
	const struct fsck_bm *info = &f->bm[f->vol.active];
	uint32_t clus_sec = 1u << f->vol.clus_shift;
	uint32_t rem = f->bm_bytes;
	uint32_t off = 0;
	uint32_t c = info->first_cluster;
	uint32_t index = 0;
	uint32_t written = 0;
	uint32_t to_write = 0;
	int dirty_set = 0;
	int ret = 0;

	/*
	 * Build repaired bitmap in f->seen: copy active disk bitmap, clearing only
	 * orphan bits (disk=1, seen=0). Trailing bits past ClusterCount stay intact.
	 */
	for (uint32_t i = 0; i < f->bm_bytes; i++) {
		uint32_t bit_base = i * 8u;
		uint8_t keep_mask = 0;

		if (bit_base + 8u > f->vol.clusters) {
			uint32_t valid = f->vol.clusters > bit_base
						 ? (f->vol.clusters - bit_base) : 0;

			keep_mask = (uint8_t)(0xffu << valid);
		}
		f->seen[i] = (uint8_t)((f->seen[i] & ~keep_mask) |
				       (f->disk_bm[i] & keep_mask));
	}
	for (uint32_t i = 0; i < f->bm_bytes; i += SECTOR) {
		uint32_t take = (f->bm_bytes - i) < SECTOR ? (f->bm_bytes - i) : SECTOR;

		if (memcmp(f->disk_bm + i, f->seen + i, take) != 0)
			to_write++;
	}
	fsck_progress(f->ops, "Repairing bitmap", 0, to_write);

	while (rem > 0 && cluster_valid(&f->vol, c)) {
		uint32_t base_sec = cluster_sector(&f->vol, c);

		for (uint32_t s = 0; s < clus_sec && rem > 0; s++) {
			uint32_t take = rem < SECTOR ? rem : SECTOR;

			if (memcmp(f->disk_bm + off, f->seen + off, take) != 0) {
				if (!dirty_set) {
					if (set_volume_dirty(f, 1) < 0) {
						fsck_log(f->ops, "fsck: failed to set dirty flag\n");
						return -1;
					}
					dirty_set = 1;
				}
				if (take < SECTOR) {
					if (f->ops->read_sectors(base_sec + s, f->io_buf, 1) < 0) {
						ret = -1;
						goto done;
					}
					memcpy(f->io_buf, f->seen + off, take);
				} else {
					memcpy(f->io_buf, f->seen + off, SECTOR);
				}
				if (f->ops->write_sectors(base_sec + s, f->io_buf, 1) < 0) {
					ret = -1;
					goto done;
				}
				written++;
				fsck_progress(f->ops, "Repairing bitmap", written, to_write);
			}
			off += take;
			rem -= take;
		}
		if (rem == 0)
			break;
		c = fsck_chain_next(f, c, info->length, 0, index++);
	}
	if (rem != 0)
		ret = -1;

done:
	if (dirty_set && ret == 0) {
		if (set_volume_dirty(f, 0) < 0) {
			fsck_log(f->ops, "fsck: failed to clear dirty flag\n");
			ret = -1;
		}
	}
	fsck_log(f->ops, "fsck: repair bm[%u]: cleared %u orphans (%u sector(s) written, rc=%d)\n",
		 f->vol.active, orphans, written, ret);
	return ret;
}

int exfat_fsck_is_dirty(uint32_t vol_start, const struct exfat_fsck_ops *ops)
{
	uint8_t boot[SECTOR];

	if (!ops || !ops->read_sectors)
		return -1;
	if (ops->read_sectors(vol_start, boot, 1) < 0)
		return -1;
	if (memcmp(boot + 3, "EXFAT   ", 8) != 0)
		return -1;
	return (get_le16(boot + VOLUME_FLAGS) & FLAG_DIRTY) ? 1 : 0;
}

int exfat_fsck_check(uint32_t vol_start, void *scratch, uint32_t scratch_size,
		     int repair, const struct exfat_fsck_ops *ops)
{
	struct fsck_ctx f;
	uint8_t *cur = scratch;
	uint32_t rem = scratch_size;
	struct fsck_dir *stack;
	uint8_t boot[SECTOR];
	uint16_t vol_flags;
	uint8_t sec_shift, spc_shift;
	uint32_t fat_bytes, fat_off, fat_len;
	uint32_t sp = 0;
	int cksum_ok, act_ok = 0, disk_bm_loaded = 0;
	uint32_t orphans = 0, missing = 0, disk_free = 0, seen_free = 0;
	uint32_t disk_used = 0;
	uint32_t kb_per_clus;

	if (!ops || !ops->read_sectors || !scratch || !scratch_size)
		return -1;
	if (ops->read_sectors(vol_start, boot, 1) < 0) {
		fsck_log(ops, "fsck: failed to read boot sector at %u\n", vol_start);
		return -1;
	}
	if (memcmp(boot + 3, "EXFAT   ", 8) != 0) {
		fsck_log(ops, "fsck: volume at %u is not exFAT\n", vol_start);
		return -1;
	}
	sec_shift = boot[0x6cu];
	spc_shift = boot[0x6du];
	if (sec_shift != 9u || spc_shift > 16u ||
	    (boot[0x6eu] != 1u && boot[0x6eu] != 2u)) {
		fsck_log(ops, "fsck: unsupported exFAT geometry (sec=%u spc=%u fats=%u)\n",
			 sec_shift, spc_shift, boot[0x6eu]);
		return -1;
	}

	memset(&f, 0, sizeof(f));
	f.ops = ops;
	f.fat_sec_num = 0xffffffffu;
	f.io_buf_sectors = FSCK_CHUNK_SECTORS;
	f.vol.start = vol_start;
	f.vol.clus_shift = spc_shift;
	fat_off = get_le32(boot + 0x50u);
	fat_len = get_le32(boot + 0x54u);
	f.vol.fats[0] = vol_start + fat_off;
	f.vol.fats[1] = f.vol.fats[0] + fat_len;
	f.vol.fat_sectors = fat_len;
	f.vol.nr_fats = boot[0x6eu];
	vol_flags = get_le16(boot + VOLUME_FLAGS);
	f.vol.active = (f.vol.nr_fats == 2u) && (vol_flags & 1u);
	f.vol.heap = vol_start + get_le32(boot + 0x58u);
	f.vol.clusters = get_le32(boot + 0x5cu);
	f.vol.root = get_le32(boot + 0x60u);
	f.bm_bytes = (f.vol.clusters + 7u) / 8u;
	fat_bytes = (f.vol.clusters + 2u) * 4u;

	if (!f.vol.clusters || f.bm_bytes > FSCK_MAX_BM_RAM) {
		fsck_log(ops, "fsck: skipped (clusters=%u bm=%u)\n",
			 f.vol.clusters, f.bm_bytes);
		return -1;
	}

	cksum_ok = verify_boot_checksum(ops, vol_start, boot);
	fsck_log(ops, "fsck: vflags=0x%04X active=%u nr_fats=%u boot_cksum=%s clusters=%u\n",
		 vol_flags, f.vol.active, f.vol.nr_fats,
		 cksum_ok == 1 ? "ok" : (cksum_ok == 0 ? "BAD" : "err"),
		 f.vol.clusters);

	f.io_buf = arena_alloc(&cur, &rem, FSCK_CHUNK_SECTORS * SECTOR);
	f.seen = arena_alloc(&cur, &rem, f.bm_bytes);
	f.disk_bm = arena_alloc(&cur, &rem, f.bm_bytes);
	stack = arena_alloc(&cur, &rem, FSCK_STACK_DEPTH * sizeof(*stack));
	if (!f.io_buf || !f.seen || !f.disk_bm || !stack) {
		fsck_log(ops, "fsck: scratch buffer too small (%u bytes)\n", scratch_size);
		return -1;
	}

	if (fat_bytes <= FSCK_MAX_FAT_RAM && f.vol.fat_sectors * SECTOR >= fat_bytes) {
		f.fat_ram = arena_alloc(&cur, &rem, f.vol.fat_sectors * SECTOR);
		if (f.fat_ram) {
			uint32_t left = f.vol.fat_sectors, done = 0;

			fsck_progress(ops, "Loading FAT", 0, f.vol.fat_sectors);
			while (left > 0) {
				uint32_t batch = left < f.io_buf_sectors ? left : f.io_buf_sectors;

				if (ops->read_sectors(f.vol.fats[f.vol.active] + done,
						      (uint8_t *)f.fat_ram + done * SECTOR,
						      batch) < 0) {
					f.fat_ram = NULL;
					break;
				}
				done += batch;
				left -= batch;
				fsck_progress(ops, "Loading FAT", done, f.vol.fat_sectors);
			}
			if (f.fat_ram)
				f.fat_ram_entries = f.vol.clusters + 2u;
		}
	}

	mark_chain(&f, f.vol.root, 0, 0, "root", 0);
	stack[sp++] = (struct fsck_dir){
		.first_cluster = f.vol.root, .length = 0,
		.no_fat_chain = 0, .depth = 0,
	};
	f.dirs++;

	while (sp > 0) {
		struct fsck_dir dcur = stack[--sp];
		uint32_t cluster = dcur.first_cluster, index = 0;
		uint32_t clus_sec = 1u << f.vol.clus_shift;
		int secondaries = 0, cur_is_dir = 0, got_stream = 0, end_dir = 0;
		uint32_t entry_first = 0;
		uint64_t entry_len = 0;
		int entry_nfc = 0;
		uint16_t u16_name[64];
		unsigned name_len = 0, name_have = 0;
		char ascii_name[65];
		int is_root = (dcur.depth == 0);

		while (!end_dir && cluster_valid(&f.vol, cluster)) {
			uint32_t base_sec = cluster_sector(&f.vol, cluster);

			for (uint32_t s = 0; s < clus_sec && !end_dir; ) {
				uint32_t batch = clus_sec - s;

				if (batch > f.io_buf_sectors)
					batch = f.io_buf_sectors;
				if (ops->read_sectors(base_sec + s, f.io_buf, batch) < 0) {
					f.bad_chains++;
					end_dir = 1;
					break;
				}
				for (uint32_t e = 0; e < batch * SECTOR; e += 32u) {
					const uint8_t *d = f.io_buf + e;
					uint8_t type = d[0];

					if (type == 0) {
						end_dir = 1;
						break;
					}
					if (!(type & 0x80u)) {
						secondaries = 0;
						got_stream = 0;
						continue;
					}
					if (type == EXFAT_ENTRY_BITMAP && is_root) {
						unsigned id = d[1] & 1u;

						if (id >= f.vol.nr_fats || f.bm[id].found) {
							f.bad_entries++;
						} else {
							f.bm[id].found = 1;
							f.bm[id].first_cluster = get_le32(d + 20);
							f.bm[id].length = get_le64(d + 24);
							mark_chain(&f, f.bm[id].first_cluster,
								   f.bm[id].length, 0,
								   id ? "bitmap1" : "bitmap0", 0);
						}
						secondaries = 0;
						continue;
					}
					if (type == EXFAT_ENTRY_UPCASE && is_root) {
						f.upcase.found = 1;
						f.upcase.first_cluster = get_le32(d + 20);
						f.upcase.length = get_le64(d + 24);
						mark_chain(&f, f.upcase.first_cluster,
							   f.upcase.length, 0, "upcase", 0);
						secondaries = 0;
						continue;
					}
					if (type == EXFAT_ENTRY_LABEL) {
						secondaries = 0;
						continue;
					}
					if (type == EXFAT_ENTRY_FILE) {
						secondaries = d[1];
						cur_is_dir = !!(get_le16(d + 4) & EXFAT_ATTR_DIRECTORY);
						got_stream = 0;
						entry_first = 0;
						entry_len = 0;
						entry_nfc = 0;
						name_len = name_have = 0;
						if (secondaries < 2)
							f.bad_entries++;
						continue;
					}
					if (!(type & 0x40u)) {
						f.unknown_types++;
						secondaries = 0;
						got_stream = 0;
						continue;
					}
					if (!secondaries)
						continue;
					secondaries--;
					if (type == EXFAT_ENTRY_STREAM) {
						entry_nfc = !!(d[1] & EXFAT_NO_FAT_CHAIN);
						name_len = d[3];
						entry_first = get_le32(d + 20);
						entry_len = get_le64(d + 24);
						got_stream = 1;
					} else if (type == EXFAT_ENTRY_NAME) {
						for (unsigned ci = 0; ci < 15u && name_have < name_len && name_have < 64u; ci++)
							u16_name[name_have++] = get_le16(d + 2u + ci * 2u);
					}
					if (!secondaries && got_stream) {
						got_stream = 0;
						format_name(u16_name, name_have, ascii_name, sizeof(ascii_name));
						if (cur_is_dir) {
							f.dirs++;
							mark_chain(&f, entry_first, entry_len,
								   entry_nfc, ascii_name, 0);
							if (entry_first && cluster_valid(&f.vol, entry_first)) {
								if (sp < FSCK_STACK_DEPTH) {
									uint8_t nd = (uint8_t)(dcur.depth + 1u);

									if (nd > f.max_depth)
										f.max_depth = nd;
									stack[sp++] = (struct fsck_dir){
										.first_cluster = entry_first,
										.length = entry_len,
										.no_fat_chain = (uint8_t)entry_nfc,
										.depth = nd,
									};
								} else {
									f.stack_overflow++;
								}
							}
						} else {
							f.files++;
							mark_chain(&f, entry_first, entry_len,
								   entry_nfc, ascii_name, 1);
						}
					}
				}
				s += batch;
			}
			if (end_dir)
				break;
			cluster = fsck_chain_next(&f, cluster, dcur.length, dcur.no_fat_chain, index++);
		}
		if (is_root && !disk_bm_loaded && f.bm[f.vol.active].found) {
			if (read_bitmap(&f, &f.bm[f.vol.active], f.disk_bm) == 0) {
				disk_bm_loaded = 1;
				for (uint32_t c = 2u; c < f.vol.clusters + 2u; c++)
					if (bm_get(f.disk_bm, c))
						disk_used++;
			}
			fsck_progress(ops, "Scanning files", f.seen_count, disk_used);
		} else if (disk_bm_loaded) {
			fsck_progress(ops, "Scanning files", f.seen_count, disk_used);
		}
	}

	if (disk_bm_loaded)
		act_ok = 1;
	else
		act_ok = f.bm[f.vol.active].found &&
			 read_bitmap(&f, &f.bm[f.vol.active], f.disk_bm) == 0;
	if (!act_ok) {
		fsck_log(ops, "fsck: active bitmap[%u] missing or unreadable\n", f.vol.active);
		return -1;
	}
	fsck_progress(ops, "Scanning files", disk_used ? disk_used : 1u,
		      disk_used ? disk_used : 1u);
	for (uint32_t c = 2u; c < f.vol.clusters + 2u; c++) {
		int s = bm_get(f.seen, c);
		int d = bm_get(f.disk_bm, c);

		if (d && !s)
			orphans++;
		else if (!d && s)
			missing++;
		if (!s)
			seen_free++;
		if (!d)
			disk_free++;
	}

	kb_per_clus = (SECTOR << f.vol.clus_shift) / 1024u;
	fsck_log(ops, "fsck: %u dirs %u files (depth %u ovf %u) bad_chain=%u cross=%u bad_ent=%u unk=%u\n",
		 f.dirs, f.files, f.max_depth, f.stack_overflow,
		 f.bad_chains, f.crosslinks, f.bad_entries, f.unknown_types);
	fsck_log(ops, "fsck: bm[%u]: orphans=%u (%u MiB) missing=%u disk_free=%u MiB seen_free=%u MiB\n",
		 f.vol.active, orphans, (orphans * kb_per_clus) / 1024u, missing,
		 (disk_free * kb_per_clus) / 1024u, (seen_free * kb_per_clus) / 1024u);

	if (repair && orphans > 0) {
		if (!ops->write_sectors) {
			fsck_log(ops, "fsck: repair skipped (no write callback)\n");
			return -1;
		}
		if (cksum_ok == 1 && !f.stack_overflow && !f.bad_chains &&
		    !f.bad_entries && !f.unknown_types && !f.crosslinks &&
		    missing == 0) {
			return clear_orphan_bitmap_sectors(&f, orphans);
		}
		fsck_log(ops, "fsck: repair skipped (cksum=%d ovf=%u bad_chain=%u bad_ent=%u unk=%u cross=%u missing=%u)\n",
			 cksum_ok, f.stack_overflow, f.bad_chains, f.bad_entries,
			 f.unknown_types, f.crosslinks, missing);
	} else if (repair && (vol_flags & FLAG_DIRTY)) {
		if (!ops->write_sectors) {
			fsck_log(ops, "fsck: dirty clear skipped (no write callback)\n");
			return -1;
		}
		if (cksum_ok == 1 && !f.stack_overflow && !f.bad_chains &&
		    !f.bad_entries && !f.unknown_types && !f.crosslinks &&
		    missing == 0) {
			if (set_volume_dirty(&f, 0) < 0) {
				fsck_log(ops, "fsck: failed to clear dirty flag\n");
				return -1;
			}
			fsck_log(ops, "fsck: volume clean, cleared dirty flag\n");
		}
	}
	return 0;
}
