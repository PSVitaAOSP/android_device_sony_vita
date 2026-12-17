/*
 * memtrack.vita - PlayStation Vita memtrack HAL
 *
 * Reads per-PID GPU (GL) and dma-buf (GRAPHICS) allocations in CDRAM
 * (MEMTRACK_FLAG_DEDICATED) and system shmem (MEMTRACK_FLAG_SYSTEM) from
 * psp2sgx's /sys/devices/platform/soc/e8400000.gpu/memtrack.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <hardware/hardware.h>
#include <hardware/memtrack.h>

#define PSP2SGX_MEMTRACK_PATH "/sys/devices/platform/soc/e8400000.gpu/memtrack"

static const struct memtrack_record vita_record_templates[4] = {
    { 0, MEMTRACK_FLAG_SMAPS_UNACCOUNTED | MEMTRACK_FLAG_PRIVATE | MEMTRACK_FLAG_DEDICATED | MEMTRACK_FLAG_NONSECURE },
    { 0, MEMTRACK_FLAG_SMAPS_UNACCOUNTED | MEMTRACK_FLAG_SHARED  | MEMTRACK_FLAG_DEDICATED | MEMTRACK_FLAG_NONSECURE },
    { 0, MEMTRACK_FLAG_SMAPS_UNACCOUNTED | MEMTRACK_FLAG_PRIVATE | MEMTRACK_FLAG_SYSTEM    | MEMTRACK_FLAG_NONSECURE },
    { 0, MEMTRACK_FLAG_SMAPS_UNACCOUNTED | MEMTRACK_FLAG_SHARED  | MEMTRACK_FLAG_SYSTEM    | MEMTRACK_FLAG_NONSECURE },
};

static int vita_memtrack_init(const struct memtrack_module *module __unused)
{
    return 0;
}

static int vita_memtrack_get_memory(const struct memtrack_module *module __unused,
                                    pid_t pid,
                                    int type,
                                    struct memtrack_record *records,
                                    size_t *num_records)
{
    size_t allocated = *num_records;
    FILE *fp;
    char line[256];
    unsigned long long cd_p = 0, cd_s = 0, sy_p = 0, sy_s = 0;

    if (type != MEMTRACK_TYPE_GL && type != MEMTRACK_TYPE_GRAPHICS)
        return -ENODEV;

    *num_records = 4;
    if (allocated == 0 || !records)
        return 0;

    for (size_t i = 0; i < allocated && i < 4; i++)
        records[i] = vita_record_templates[i];

    fp = fopen(PSP2SGX_MEMTRACK_PATH, "re");
    if (!fp)
        return 0;

    while (fgets(line, sizeof(line), fp)) {
        int line_pid = 0;
        unsigned long long gl_cp, gl_cs, gl_sp, gl_ss;
        unsigned long long gx_cp, gx_cs, gx_sp, gx_ss;

        if (sscanf(line, "%d %llu %llu %llu %llu %llu %llu %llu %llu",
                   &line_pid, &gl_cp, &gl_cs, &gl_sp, &gl_ss,
                   &gx_cp, &gx_cs, &gx_sp, &gx_ss) != 9)
            continue;
        if (line_pid != (int)pid)
            continue;
        if (type == MEMTRACK_TYPE_GL) {
            cd_p += gl_cp; cd_s += gl_cs; sy_p += gl_sp; sy_s += gl_ss;
        } else {
            cd_p += gx_cp; cd_s += gx_cs; sy_p += gx_sp; sy_s += gx_ss;
        }
    }
    fclose(fp);

    if (allocated > 0) records[0].size_in_bytes = (size_t)cd_p;
    if (allocated > 1) records[1].size_in_bytes = (size_t)cd_s;
    if (allocated > 2) records[2].size_in_bytes = (size_t)sy_p;
    if (allocated > 3) records[3].size_in_bytes = (size_t)sy_s;
    return 0;
}

static struct hw_module_methods_t vita_memtrack_methods = {
    .open = NULL,
};

struct memtrack_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = MEMTRACK_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = MEMTRACK_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita memtrack (psp2sgx CDRAM & shmem)",
        .author = "The LineageOS Vita port",
        .methods = &vita_memtrack_methods,
    },
    .init = vita_memtrack_init,
    .getMemory = vita_memtrack_get_memory,
};
