/*
 * lights.vita - Android's backlight light on the internal panel
 *
 * vita-display gives the panel's brightness levels (the OLED's gamma rows, the
 * LCD's backlight levels) as 0..max_brightness (/sys/class/backlight/vita-panel);
 * Android's 0..255 maps onto them linearly. The Vita has no other light.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/lights.h>
#include <log/log.h>

#define BACKLIGHT "/sys/class/backlight/vita-panel/"

struct vita_light {
    struct light_device_t dev;
    int fd;
    int max;
    int last_level;
};

static int read_max(void)
{
    char buf[16];
    ssize_t n;
    int fd = open(BACKLIGHT "max_brightness", O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return -errno;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -EIO;
    buf[n] = '\0';
    return atoi(buf);
}

static int vita_set_backlight(struct light_device_t *dev, const struct light_state_t *state)
{
    struct vita_light *l = (struct vita_light *)dev;
    unsigned int c = state->color;
    int brightness = (77 * ((c >> 16) & 0xff) + 150 * ((c >> 8) & 0xff) + 29 * (c & 0xff)) >> 8;
    int level = (brightness * l->max + 127) / 255;
    char buf[16];
    int len;

    if (level == l->last_level)
        return 0;
    len = snprintf(buf, sizeof(buf), "%d\n", level);
    if (pwrite(l->fd, buf, len, 0) != len) {
        ALOGE("writing %s to " BACKLIGHT "brightness: %s", buf, strerror(errno));
        return -errno;
    }
    l->last_level = level;
    return 0;
}

static int vita_close(struct hw_device_t *dev)
{
    struct vita_light *l = (struct vita_light *)dev;

    close(l->fd);
    free(l);
    return 0;
}

static int vita_open(const struct hw_module_t *module, const char *name, struct hw_device_t **device)
{
    struct vita_light *l;
    int max, fd;

    if (strcmp(name, LIGHT_ID_BACKLIGHT))
        return -EINVAL;

    max = read_max();
    if (max <= 0) {
        ALOGE(BACKLIGHT "max_brightness: %s", max ? strerror(-max) : "0");
        return max ? max : -EIO;
    }
    fd = open(BACKLIGHT "brightness", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE(BACKLIGHT "brightness: %s", strerror(errno));
        return -errno;
    }

    l = calloc(1, sizeof(*l));
    if (!l) {
        close(fd);
        return -ENOMEM;
    }
    l->dev.common.tag = HARDWARE_DEVICE_TAG;
    l->dev.common.version = LIGHTS_DEVICE_API_VERSION_1_0;
    l->dev.common.module = (struct hw_module_t *)module;
    l->dev.common.close = vita_close;
    l->dev.set_light = vita_set_backlight;
    l->fd = fd;
    l->max = max;
    l->last_level = -1;
    *device = &l->dev.common;
    return 0;
}

static struct hw_module_methods_t vita_lights_methods = {
    .open = vita_open,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = HARDWARE_HAL_API_VERSION,
    .id = LIGHTS_HARDWARE_MODULE_ID,
    .name = "PlayStation Vita lights (the OLED's brightness)",
    .author = "The LineageOS Vita port",
    .methods = &vita_lights_methods,
};
