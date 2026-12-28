#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK_BYTES     (256u * 1024u)
#define CHECK_INTERVAL  (8u * 1024u * 1024u)
#define MAX_TOTAL_BYTES (80u * 1024u * 1024u)
#define MIN_START_KB    (180u * 1024u)
#define MIN_KEEP_KB     (110u * 1024u)

static size_t g_total_bytes = 0;
static size_t g_since_check = 0;
static bool g_stop = false;

static unsigned long read_mem_available_kb(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    unsigned long kb = 0;

    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1)
            break;
    }
    fclose(f);
    return kb;
}

static void prewarm_file(const char *path)
{
    int fd;
    struct stat st;
    off_t off = 0;

    if (g_stop)
        return;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return;
    }
    while (!g_stop && off < st.st_size) {
        size_t rem = (size_t)(st.st_size - off);
        size_t chunk = rem < CHUNK_BYTES ? rem : CHUNK_BYTES;
        if (g_total_bytes + chunk > MAX_TOTAL_BYTES) {
            chunk = MAX_TOTAL_BYTES - g_total_bytes;
            if (chunk == 0) {
                g_stop = true;
                break;
            }
        }
        if (readahead(fd, off, chunk) < 0)
            break;
        off += (off_t)chunk;
        g_total_bytes += chunk;
        if (g_total_bytes >= MAX_TOTAL_BYTES) {
            g_stop = true;
            break;
        }
        g_since_check += chunk;
        if (g_since_check >= CHECK_INTERVAL) {
            g_since_check = 0;
            if (read_mem_available_kb() < MIN_KEEP_KB) {
                g_stop = true;
                break;
            }
        }
    }
    close(fd);
}

static void pin_low_prio(int cpu)
{
    cpu_set_t set;
    struct sched_param sp = { .sched_priority = 0 };

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
    setpriority(PRIO_PROCESS, 0, 19);
    sched_setscheduler(0, SCHED_IDLE, &sp);
}

static bool has_suffix(const char *s, const char *suf)
{
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcmp(s + sl - sufl, suf) == 0;
}

static int mount_system_overlayfs(void)
{
    DIR *d = opendir("/data/overlayfs/system/upper");
    if (!d)
        return 0;

    bool has_entries = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
            continue;
        has_entries = true;
        break;
    }
    closedir(d);
    if (!has_entries)
        return 0;

    if (mount("overlay", "/system", "overlay", MS_RDONLY,
              "lowerdir=/system,upperdir=/data/overlayfs/system/upper,"
              "workdir=/data/overlayfs/system/work") != 0) {
        int kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        if (kmsg >= 0) {
            char msg[128];
            int n = snprintf(msg, sizeof(msg),
                             "<3>overlayfs: mounting /data/overlayfs/system over /system failed: %s\n",
                             strerror(errno));
            if (n > 0)
                (void)write(kmsg, msg, (size_t)n);
            close(kmsg);
        }
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--overlayfs") == 0)
        return mount_system_overlayfs();

    if (read_mem_available_kb() < MIN_START_KB)
        return 0;

    /* Single low-priority thread keeps SD/MSIF I/O sequential with zero
     * copy_to_user() bounce buffers; EROFS pcpu_kthread decompresses across CPUs. */
    pin_low_prio(2);

    static const char *const libs[] = {
        "/system/lib/libart.so",
        "/system/lib/libandroid_runtime.so",
        "/system/lib/libskia.so",
        "/system/lib/libicuuc.so",
        "/system/lib/libicui18n.so",
        "/system/lib/libhwui.so",
        "/system/lib/libgui.so",
        "/system/lib/libbinder.so",
        "/system/framework/arm/boot.art",
        "/system/framework/arm/boot-framework.art",
        "/system/framework/arm/boot.oat",
        "/system/framework/arm/boot-framework.oat",
        "/system/framework/oat/arm/services.odex",
    };
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]) && !g_stop; i++)
        prewarm_file(libs[i]);

    static const char *const suffixes[] = { ".art", ".oat" };
    for (size_t s = 0; s < sizeof(suffixes) / sizeof(suffixes[0]) && !g_stop; s++) {
        DIR *d = opendir("/system/framework/arm");
        if (!d)
            break;
        struct dirent *de;
        while (!g_stop && (de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "boot", 4) != 0 || !has_suffix(de->d_name, suffixes[s]))
                continue;
            if (strcmp(de->d_name, "boot.art") == 0 ||
                strcmp(de->d_name, "boot-framework.art") == 0 ||
                strcmp(de->d_name, "boot.oat") == 0 ||
                strcmp(de->d_name, "boot-framework.oat") == 0)
                continue;
            char path[256];
            snprintf(path, sizeof(path), "/system/framework/arm/%s", de->d_name);
            prewarm_file(path);
        }
        closedir(d);
    }
    return 0;
}
