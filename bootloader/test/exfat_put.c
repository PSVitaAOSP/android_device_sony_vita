/* exfat_put VOL op...: mkdir PATH | put PATH HOSTFILE | rm PATH, through fuse-exfat's
 * libexfat (test volumes for the boot loader's exFAT writer) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <exfat.h>

int main(int argc, char **argv)
{
	struct exfat ef;
	int i;

	if (argc < 2 || exfat_mount(&ef, argv[1], "") != 0)
		return 2;
	for (i = 2; i < argc; i++) {
		struct exfat_node *node;

		if (!strcmp(argv[i], "mkdir") && i + 1 < argc) {
			if (exfat_mkdir(&ef, argv[++i]))
				return 3;
		} else if (!strcmp(argv[i], "put") && i + 2 < argc) {
			const char *path = argv[++i], *host = argv[++i];
			FILE *f = fopen(host, "rb");
			char buf[65536];
			size_t n;
			off_t at = 0;

			if (!f || exfat_mknod(&ef, path) || exfat_lookup(&ef, &node, path))
				return 4;
			while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
				if (exfat_generic_pwrite(&ef, node, buf, n, at) != (ssize_t)n)
					return 5;
				at += n;
			}
			fclose(f);
			if (exfat_flush_node(&ef, node))
				return 6;
			exfat_put_node(&ef, node);
		} else if (!strcmp(argv[i], "rm") && i + 1 < argc) {
			if (exfat_lookup(&ef, &node, argv[++i]) || exfat_unlink(&ef, node))
				return 7;
			exfat_put_node(&ef, node);
			if (exfat_cleanup_node(&ef, node))
				return 8;
		} else {
			return 9;
		}
	}
	exfat_unmount(&ef);
	return 0;
}
