/*
 * A fastboot session's card writes replayed on a whole-card image (docs/devkit.md), the image
 * read-only, the writes into an overlay file and its sector map (OVERLAY.map):
 *   card_replay IMAGE OVERLAY RECOVERY_DOWNLOAD VENDOR_DOWNLOAD...
 * flashes recovery and then each vendor download (host fastboot's pieces) through the boot
 * loader's lookup, the mapping check (against the mapping the loader made of the files before
 * any write) and the sparse store, as fastboot.c's flash_file does.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "exfat.h"
#include "sce_ux0.h"
#include "sparse_store.h"

#define SECTOR 512
#define SPARSE_MAGIC 0xED26FF3Au
#define CHUNK_RAW 0xCAC1

static int img, ovl;
static uint8_t *written;

int card_read(uint32_t sector, void *buf, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t s = sector + i;
		int fd = written[s >> 3] >> (s & 7) & 1 ? ovl : img;

		if (pread(fd, (uint8_t *)buf + i * SECTOR, SECTOR, (off_t)s * SECTOR) != SECTOR)
			return -1;
	}
	return 0;
}

int card_write(uint32_t sector, const void *buf, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t s = sector + i;

		if (pwrite(ovl, (const uint8_t *)buf + i * SECTOR, SECTOR, (off_t)s * SECTOR) != SECTOR)
			return -1;
		written[s >> 3] |= 1 << (s & 7);
	}
	return 0;
}

/* the loader's mapping: the partition's first data sector and its offset in the partition */
static int first_data(const struct exfat_file *f, uint64_t *rel, uint32_t *sector)
{
	uint8_t s[SECTOR];
	uint64_t pos = SECTOR, disk = 0;

	if (exfat_file_read(f, 0, s, 1))
		return -1;
	if (*(uint32_t *)s != SPARSE_MAGIC) {
		*rel = 0;
		*sector = exfat_file_card_sector(f, 0);
		return 0;
	}
	uint32_t blk = *(uint32_t *)(s + 12), chunks = *(uint32_t *)(s + 20);
	for (uint32_t i = 0; i < chunks; i++) {
		if (exfat_file_read(f, pos / SECTOR, s, 1))
			return -1;
		if (*(uint16_t *)s == CHUNK_RAW) {
			*rel = disk;
			*sector = exfat_file_card_sector(f, (pos + SECTOR) / SECTOR);
			return 0;
		}
		disk += (uint64_t)*(uint32_t *)(s + 4) * blk;
		pos += *(uint32_t *)(s + 8);
	}
	return -1;
}

static uint8_t *load(const char *path, uint32_t *size)
{
	struct stat st;
	FILE *d = fopen(path, "rb");
	uint8_t *b;

	if (!d || fstat(fileno(d), &st))
		exit(4);
	b = malloc(st.st_size + 1);
	if (fread(b, 1, st.st_size, d) != (size_t)st.st_size)
		exit(4);
	fclose(d);
	*size = st.st_size;
	return b;
}

static int flash(const char *path, const char *part, uint64_t part_bytes, const char *dlpath)
{
	static uint8_t work[SPARSE_WORK];
	struct exfat_file f;
	const char *why = "";
	uint32_t size;
	uint8_t *dl = load(dlpath, &size);

	if (exfat_lookup(path, &f)) {
		printf("%s: lookup failed\n", path);
		return -1;
	}
	if (exfat_set_dirty(1) || sparse_flash(&f, part, part_bytes, dl, size, work, &why) ||
	    exfat_set_dirty(0)) {
		printf("%s: %s failed: %s\n", path, dlpath, why);
		return -1;
	}
	printf("%s: %s: file %llu bytes, %s\n", path, dlpath, (unsigned long long)f.length,
	       f.no_fat_chain ? "contiguous" : "FAT chain");
	free(dl);
	return 0;
}

int main(int argc, char **argv)
{
	static uint8_t bitmap[1 << 20];
	struct exfat_file rec, ven;
	uint64_t rrel, vrel;
	uint32_t rsec, vsec;
	struct stat st;

	if (argc < 5 || (img = open(argv[1], O_RDONLY)) < 0 || fstat(img, &st) ||
	    (ovl = open(argv[2], O_RDWR | O_CREAT | O_TRUNC, 0644)) < 0)
		return 2;
	written = calloc(st.st_size / SECTOR / 8 + 1, 1);
	if (exfat_mount(sce_ux0_start(), bitmap, sizeof(bitmap)))
		return 3;
	if (exfat_lookup("data/android/recovery.img", &rec) || exfat_lookup("data/android/vendor.img", &ven))
		return 6;
	if (first_data(&rec, &rrel, &rsec) || first_data(&ven, &vrel, &vsec))
		return 7;
	printf("mapping: recovery %llu -> %u, vendor %llu -> %u\n", (unsigned long long)rrel, rsec,
	       (unsigned long long)vrel, vsec);
	printf("recovery mapped: %d\n", sparse_file_maps(&rec, rrel, rsec));
	if (flash("data/android/recovery.img", "recovery", 32u << 20, argv[3]))
		return 5;
	if (exfat_lookup("data/android/vendor.img", &ven)) {
		printf("vendor lookup after recovery failed\n");
		return 5;
	}
	printf("vendor mapped: %d\n", sparse_file_maps(&ven, vrel, vsec));
	fflush(stdout);
	for (int i = 4; i < argc; i++)
		if (flash("data/android/vendor.img", "vendor", 256u << 20, argv[i]))
			return 5;
	{	/* the written sectors, for a merged image */
		char map[4096];
		FILE *m;

		snprintf(map, sizeof(map), "%s.map", argv[2]);
		if (!(m = fopen(map, "wb")) ||
		    fwrite(written, 1, st.st_size / SECTOR / 8 + 1, m) != (size_t)(st.st_size / SECTOR / 8 + 1))
			return 8;
		fclose(m);
	}
	return 0;
}
