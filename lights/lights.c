/*
 * lights.vita - PlayStation Vita lights HAL
 *
 * - LIGHT_ID_BACKLIGHT: /sys/class/backlight/vita-panel (OLED gamma / LCD backlight)
 * - LIGHT_ID_NOTIFICATIONS / LIGHT_ID_ATTENTION: PS button blue LED
 *   (/sys/class/leds/gpio-led-ps-button-blue + optional Ernie PWM breathing)
 * - LIGHT_ID_BATTERY: Syscon charge/status LED (/sys/class/leds/vita-charge)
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

#define BACKLIGHT       "/sys/class/backlight/vita-panel/"
#define LED_PS_BLUE     "/sys/class/leds/gpio-led-ps-button-blue/brightness"
#define LED_PS_PWM      "/sys/class/leds/vita-ps-pwm/brightness"
#define LED_CHARGE      "/sys/class/leds/vita-charge/brightness"

enum vita_light_kind {
    VITA_LIGHT_BACKLIGHT,
    VITA_LIGHT_NOTIFY,
    VITA_LIGHT_BATTERY,
};

struct vita_light {
    struct light_device_t dev;
    enum vita_light_kind kind;
    int fd;
    int pwm_fd;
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

static int write_int(int fd, int val)
{
    char buf[16];
    int len = snprintf(buf, sizeof(buf), "%d\n", val);

    if (fd < 0)
        return 0;
    if (pwrite(fd, buf, len, 0) != len)
        return -errno;
    return 0;
}

static int vita_set_backlight(struct light_device_t *dev, const struct light_state_t *state)
{
    struct vita_light *l = (struct vita_light *)dev;
    unsigned int c = state->color;
    int brightness = (77 * ((c >> 16) & 0xff) + 150 * ((c >> 8) & 0xff) + 29 * (c & 0xff)) >> 8;
    int level = (brightness * l->max + 127) / 255;
    int ret;

    if (level == l->last_level)
        return 0;
    ret = write_int(l->fd, level);
    if (ret) {
        ALOGE("writing %d to " BACKLIGHT "brightness: %s", level, strerror(-ret));
        return ret;
    }
    l->last_level = level;
    return 0;
}

static int vita_set_notify(struct light_device_t *dev, const struct light_state_t *state)
{
    struct vita_light *l = (struct vita_light *)dev;
    int on = (state->color & 0x00ffffffu) != 0;
    int level = !on ? 0 : (state->flashMode == LIGHT_FLASH_TIMED ? 2 : 1);

    if (level == l->last_level)
        return 0;
    write_int(l->fd, on ? 1 : 0);
    if (l->pwm_fd >= 0)
        write_int(l->pwm_fd, level);
    l->last_level = level;
    return 0;
}

static int vita_set_battery(struct light_device_t *dev, const struct light_state_t *state)
{
    struct vita_light *l = (struct vita_light *)dev;
    int on = (state->color & 0x00ffffffu) != 0;
    int level = !on ? 0 : (state->flashMode == LIGHT_FLASH_TIMED ? 2 : 1);

    if (level == l->last_level)
        return 0;
    write_int(l->fd, level);
    l->last_level = level;
    return 0;
}

static int vita_close(struct hw_device_t *dev)
{
    struct vita_light *l = (struct vita_light *)dev;

    if (l->fd >= 0)
        close(l->fd);
    if (l->pwm_fd >= 0)
        close(l->pwm_fd);
    free(l);
    return 0;
}

static int vita_open(const struct hw_module_t *module, const char *name, struct hw_device_t **device)
{
    struct vita_light *l;
    enum vita_light_kind kind;
    int (*setter)(struct light_device_t *, const struct light_state_t *);
    int max = 1, fd = -1, pwm_fd = -1;

    if (!strcmp(name, LIGHT_ID_BACKLIGHT)) {
        kind = VITA_LIGHT_BACKLIGHT;
        setter = vita_set_backlight;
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
    } else if (!strcmp(name, LIGHT_ID_NOTIFICATIONS) || !strcmp(name, LIGHT_ID_ATTENTION)) {
        kind = VITA_LIGHT_NOTIFY;
        setter = vita_set_notify;
        fd = open(LED_PS_BLUE, O_WRONLY | O_CLOEXEC);
        pwm_fd = open(LED_PS_PWM, O_WRONLY | O_CLOEXEC);
        if (fd < 0 && pwm_fd < 0)
            return -EINVAL;
    } else if (!strcmp(name, LIGHT_ID_BATTERY)) {
        kind = VITA_LIGHT_BATTERY;
        setter = vita_set_battery;
        fd = open(LED_CHARGE, O_WRONLY | O_CLOEXEC);
        if (fd < 0)
            return -EINVAL;
    } else {
        return -EINVAL;
    }

    l = calloc(1, sizeof(*l));
    if (!l) {
        if (fd >= 0) close(fd);
        if (pwm_fd >= 0) close(pwm_fd);
        return -ENOMEM;
    }
    l->dev.common.tag = HARDWARE_DEVICE_TAG;
    l->dev.common.version = LIGHTS_DEVICE_API_VERSION_1_0;
    l->dev.common.module = (struct hw_module_t *)module;
    l->dev.common.close = vita_close;
    l->dev.set_light = setter;
    l->kind = kind;
    l->fd = fd;
    l->pwm_fd = pwm_fd;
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
    .name = "PlayStation Vita lights (panel, PS button & charge LEDs)",
    .author = "The LineageOS Vita port",
    .methods = &vita_lights_methods,
};
