/*
 * U-Boot's exFAT writer (bootable/u-boot board/sony/vita/exfat.c) on the host, over a card image:
 *   exfat_test CARD replace PATH FILE   PATH's contents become FILE's (a new allocation)
 *   exfat_test CARD append PATH FILE    FILE after PATH's contents (PATH's length a whole
 *                                       number of sectors)
 * The card image as test/cardtool.py makes it (an SCE master block, ux0 exFAT).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "exfat.h"
#include "sce_ux0.h"

static FILE *card;

int card_read(uint32_t sector, void *buf, uint32_t count)
{
	return fseeko(card, (off_t)sector * 512, SEEK_SET) || fread(buf, 512, count, card) != count;
}

int card_write(uint32_t sector, const void *buf, uint32_t count)
{
	return fseeko(card, (off_t)sector * 512, SEEK_SET) || fwrite(buf, 512, count, card) != count;
}

static uint8_t *load(const char *path, uint64_t *len)
{
	struct stat st;
	FILE *f = fopen(path, "rb");
	uint8_t *buf;

	if (!f || fstat(fileno(f), &st))
		exit(2);
	*len = st.st_size;
	buf = calloc(1, (st.st_size + 511) / 512 * 512 + 512);
	if (fread(buf, 1, st.st_size, f) != (size_t)st.st_size)
		exit(2);
	fclose(f);
	return buf;
}

int main(int argc, char **argv)
{
	static uint8_t bitmap[1 << 20];
	struct exfat_file f, n;
	uint64_t len;
	uint8_t *data;

	if (argc != 5 || !(card = fopen(argv[1], "r+b")))
		return 2;
	if (exfat_mount(sce_ux0_start(), bitmap, sizeof(bitmap))) {
		fprintf(stderr, "mount failed\n");
		return 3;
	}
	if (exfat_lookup(argv[3], &f)) {
		fprintf(stderr, "%s: not found\n", argv[3]);
		return 4;
	}
	data = load(argv[4], &len);
	if (exfat_set_dirty(1))
		return 5;
	if (!strcmp(argv[2], "replace")) {
		if (exfat_allocate(len, &n) ||
		    exfat_file_write(&n, 0, data, (uint32_t)((len + 511) / 512))) {
			fprintf(stderr, "allocate or write failed\n");
			return 6;
		}
		if (exfat_commit(&f, &n))
			return 7;
		printf("%s: %llu bytes at cluster %u, %s\n", argv[3], (unsigned long long)len,
		       f.first_cluster, f.no_fat_chain ? "contiguous" : "FAT chain");
	} else if (!strcmp(argv[2], "append")) {
		uint64_t at = f.length;

		if (at % 512 || exfat_extend(&f, at + len) ||
		    exfat_file_write(&f, at / 512, data, (uint32_t)((len + 511) / 512))) {
			fprintf(stderr, "extend or write failed\n");
			return 8;
		}
		n = f;
		if (exfat_commit(&f, &n))
			return 9;
		printf("%s: %llu bytes, %s\n", argv[3], (unsigned long long)f.length,
		       f.no_fat_chain ? "contiguous" : "FAT chain");
	} else {
		return 2;
	}
	if (exfat_set_dirty(0))
		return 10;
	fclose(card);
	free(data);
	return 0;
}
