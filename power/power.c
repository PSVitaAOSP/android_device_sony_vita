/*
 * power.vita - the PlayStation Vita's power HAL: clock floors while the UI is in use
 *
 * schedutil and the GPU's devfreq follow load measured after the fact, over windows longer
 * than a UI frame: with both scaling, the launcher's drawer drew 30 ms frames, 76% of them
 * janky; with both held at their highest, 9.5 ms and 4% (DevKit prof45b). Sony's ScePower
 * runs every title at fixed clocks. Here a touch (INTERACTION, sent by PowerManagerService
 * at most every 100 ms) or an app's launch (LAUNCH 1 until LAUNCH 0) raises the lowest
 * clock of the CPUs' policy and of the GPU until BOOST_MS after the last such hint; past
 * that, both scale with the load again.
 */
#define LOG_TAG "power.vita"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/power.h>
#include <log/log.h>

#define CPU_MIN "/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq"
#define CPU_LOWEST "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq"
#define GPU_MIN "/sys/class/devfreq/e8400000.gpu/min_freq"

/* the launcher's drawer (DevKit prof45c): 4.5% of frames janky, as at 497 and 222 MHz;
 * Sony's default 333 and 111 MHz, 13 to 17% */
#define CPU_FLOOR_KHZ "497088"
#define CPU_SUSTAINED_KHZ "331392"
#define CPU_IDLE_SCREEN_ON_KHZ "220928"
#define GPU_FLOOR_HZ "222000000"
#define GPU_SUSTAINED_HZ "166000000"
#define BOOST_MS 1500
#define LAUNCH_MAX_MS 5000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static int cpu_fd = -1, gpu_fd = -1;
static char cpu_lowest[16];
static uint64_t until_ns, launch_until_ns;
static bool raised;
static bool interactive = true;
static bool sustained = false;

static uint64_t now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void put(int fd, const char *path, const char *value)
{
    const ssize_t n = pwrite(fd, value, strlen(value), 0);

    LOG_ALWAYS_FATAL_IF(n != (ssize_t)strlen(value), "writing %s to %s: %s", value, path,
                        strerror(errno));
}

/* called with the lock held */
static void apply_idle_floors(void)
{
    if (!interactive) {
        put(cpu_fd, CPU_MIN, cpu_lowest);
        put(gpu_fd, GPU_MIN, "0");
    } else if (sustained) {
        put(cpu_fd, CPU_MIN, CPU_SUSTAINED_KHZ);
        put(gpu_fd, GPU_MIN, GPU_SUSTAINED_HZ);
    } else {
        put(cpu_fd, CPU_MIN, CPU_IDLE_SCREEN_ON_KHZ);
        put(gpu_fd, GPU_MIN, "0");
    }
}

static void set_floors(bool up)
{
    if (up == raised)
        return;
    if (up) {
        put(cpu_fd, CPU_MIN, CPU_FLOOR_KHZ);
        put(gpu_fd, GPU_MIN, GPU_FLOOR_HZ);
    } else {
        apply_idle_floors();
    }
    raised = up;
}

static void *lower_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        const uint64_t end = until_ns > launch_until_ns ? until_ns : launch_until_ns;

        if (raised && now_ns() >= end)
            set_floors(false);
        if (raised) {
            const struct timespec t = { (time_t)(end / 1000000000ull), (long)(end % 1000000000ull) };

            pthread_cond_timedwait(&wake, &lock, &t);
        } else {
            pthread_cond_wait(&wake, &lock);
        }
    }
    return NULL;
}

static int open_node(const char *path)
{
    const int fd = open(path, O_WRONLY | O_CLOEXEC);

    LOG_ALWAYS_FATAL_IF(fd < 0, "opening %s: %s", path, strerror(errno));
    return fd;
}

static void vita_power_init(struct power_module *module)
{
    pthread_condattr_t attr;
    pthread_t thread;
    FILE *f;

    (void)module;
    f = fopen(CPU_LOWEST, "re");
    LOG_ALWAYS_FATAL_IF(!f || !fgets(cpu_lowest, sizeof(cpu_lowest), f), "reading %s",
                        CPU_LOWEST);
    fclose(f);
    cpu_fd = open_node(CPU_MIN);
    gpu_fd = open_node(GPU_MIN);
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&wake, &attr);
    LOG_ALWAYS_FATAL_IF(pthread_create(&thread, NULL, lower_thread, NULL) != 0,
                        "no thread to lower the floors");
    pthread_detach(thread);
}

static void vita_set_interactive(struct power_module *module, int on)
{
    (void)module;
    pthread_mutex_lock(&lock);
    interactive = on != 0;
    if (interactive) {
        if (!raised)
            apply_idle_floors();
    } else {
        until_ns = launch_until_ns = 0;
        if (raised) {
            set_floors(false);
        } else {
            apply_idle_floors();
        }
    }
    pthread_mutex_unlock(&lock);
}

static void vita_power_hint(struct power_module *module, power_hint_t hint, void *data)
{
    const uint64_t now = now_ns();

    (void)module;
    if (hint == POWER_HINT_SUSTAINED_PERFORMANCE) {
        pthread_mutex_lock(&lock);
        sustained = data && *(int32_t *)data != 0;
        if (!raised)
            apply_idle_floors();
        pthread_mutex_unlock(&lock);
        return;
    }
    if (hint != POWER_HINT_INTERACTION && hint != POWER_HINT_LAUNCH)
        return;
    pthread_mutex_lock(&lock);
    const bool was_raised = raised;
    const uint64_t prev_end = until_ns > launch_until_ns ? until_ns : launch_until_ns;
    if (hint == POWER_HINT_LAUNCH && data && *(int32_t *)data) {
        launch_until_ns = now + LAUNCH_MAX_MS * 1000000ull;
    } else {
        if (hint == POWER_HINT_LAUNCH)
            launch_until_ns = 0;
        until_ns = now + BOOST_MS * 1000000ull;
    }
    const uint64_t new_end = until_ns > launch_until_ns ? until_ns : launch_until_ns;
    set_floors(true);
    if (!was_raised || new_end < prev_end)
        pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
}

static struct hw_module_methods_t vita_power_methods = {
    .open = NULL,
};

struct power_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = POWER_MODULE_API_VERSION_0_2,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = POWER_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita power HAL",
        .author = "The LineageOS Vita port",
        .methods = &vita_power_methods,
    },
    .init = vita_power_init,
    .setInteractive = vita_set_interactive,
    .powerHint = vita_power_hint,
};
