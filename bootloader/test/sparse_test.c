/*
 * U-Boot's sparse store (bootable/u-boot board/sony/vita/sparse_store.c) on the host:
 *   sparse_test CARD PATH PART_BYTES DOWNLOAD...
 * flashes each DOWNLOAD (sparse or raw) into the card file PATH in turn, as one fastboot
 * session flashing the pieces host fastboot sends.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "exfat.h"
#include "sce_ux0.h"
#include "sparse_store.h"

static FILE *card;

int card_read(uint32_t sector, void *buf, uint32_t count)
{
	return fseeko(card, (off_t)sector * 512, SEEK_SET) || fread(buf, 512, count, card) != count;
}

int card_write(uint32_t sector, const void *buf, uint32_t count)
{
	return fseeko(card, (off_t)sector * 512, SEEK_SET) || fwrite(buf, 512, count, card) != count;
}

int main(int argc, char **argv)
{
	static uint8_t bitmap[1 << 20], work[SPARSE_WORK];
	struct exfat_file f;
	const char *why = "";

	if (argc < 5 || !(card = fopen(argv[1], "r+b")))
		return 2;
	if (exfat_mount(sce_ux0_start(), bitmap, sizeof(bitmap)) || exfat_lookup(argv[2], &f))
		return 3;
	for (int i = 4; i < argc; i++) {
		struct stat st;
		FILE *d = fopen(argv[i], "rb");
		uint8_t *dl;

		if (!d || fstat(fileno(d), &st))
			return 4;
		dl = malloc(st.st_size + 1);
		if (fread(dl, 1, st.st_size, d) != (size_t)st.st_size)
			return 4;
		fclose(d);
		if (exfat_set_dirty(1) ||
		    sparse_flash(&f, "system", strtoull(argv[3], NULL, 0), dl, (uint32_t)st.st_size,
				 work, &why) ||
		    exfat_set_dirty(0)) {
			fprintf(stderr, "%s: %s\n", argv[i], why);
			return 5;
		}
		printf("%s: file %llu bytes, %s\n", argv[i], (unsigned long long)f.length,
		       f.no_fat_chain ? "contiguous" : "FAT chain");
		free(dl);
	}
	fclose(card);
	return 0;
}
