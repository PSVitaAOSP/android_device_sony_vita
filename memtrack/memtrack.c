/*
 * memtrack.vita - PlayStation Vita memtrack HAL: no accounting yet
 *
 * Without a memtrack HAL every memory query (ActivityManager, dumpsys
 * meminfo) looks the HIDL service up again, fails and logs "Couldn't load
 * memtrack module". With no getMemory the HIDL wrapper answers every query
 * with no records. Per-process GPU memory would come from psp2sgx's GEM
 * objects.
 */

#include <hardware/hardware.h>
#include <hardware/memtrack.h>

static int vita_memtrack_init(const struct memtrack_module *module __unused)
{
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
        .name = "PlayStation Vita memtrack (no accounting yet)",
        .author = "The LineageOS Vita port",
        .methods = &vita_memtrack_methods,
    },
    .init = vita_memtrack_init,
};
