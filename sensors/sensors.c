/*
 * sensors.vita - PlayStation Vita sensors HAL: the accelerometer and the gyroscope
 *
 * vita-motion (kernel) streams the Barkley MCU's raw counts through two IIO
 * devices, vita-motion-accel (100 Hz) and vita-motion-gyro (500 Hz); this HAL
 * (system, its sysfs controls from ueventd.vita.rc) enables every channel with
 * boottime stamps and turns each buffer on while its sensor is. The counts
 * become units as Sony's libMotion makes them (driver_us.suprx 3.65):
 *  - calibration block 0 holds 20-byte records: kind (0 accelerometer, 1
 *    gyroscope), axis (0-2: counts with a reference applied along that axis,
 *    the reference's sign picking the side; 4: the gyroscope at rest), the
 *    reference, then the counts X, Y and Z (0x8100a8d0, 0x8100aa24);
 *  - each axis has a neutral count (the gyroscope's at rest; the
 *    accelerometer's the mean of that axis under the other axes' references)
 *    and a gain on each side of it: reference / (count - neutral);
 *  - the board's hardware byte swaps the axes (0x8100a478, 0x8100a52c).
 * libMotion's units are g and degrees a second.
 */

#define LOG_TAG "sensors.vita"
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/sensors.h>
#include <log/log.h>

#define IIO_DEVICES "/sys/bus/iio/devices"
#define BLOCK_MAX 0x200
#define RECORD 20

/* A vita-motion device's scan: X Y Z (u16), a boottime stamp (s64) */
struct scan {
    uint16_t c[3];
    uint16_t pad;
    int64_t timestamp;
};

enum { HANDLE_ACCEL = 1, HANDLE_GYRO = 2, HANDLE_MAG = 3, NUM_SENSORS = 3 };

/* Each sensor's device and sample period (the MCU's 2 ms; the DevKit measured 2.003) */
static const struct {
    const char *name, *channels[3];
    int sample_us;
} devices[NUM_SENSORS + 1] = {
    [HANDLE_ACCEL] = { "vita-motion-accel", { "in_accel_x", "in_accel_y", "in_accel_z" }, 10000 },
    [HANDLE_GYRO] = { "vita-motion-gyro", { "in_anglvel_x", "in_anglvel_y", "in_anglvel_z" }, 2000 },
    [HANDLE_MAG] = { "vita-motion-mag", { "in_magn_x", "in_magn_y", "in_magn_z" }, 10000 },
};

struct axis_cal {
    float neutral[3], pos[3], neg[3];
};

struct mag_cal {
    float offset[3], scale[3];
    bool valid;
};

/* One sensor's IIO device */
struct device_state {
    char dir[96];
    int fd;
    struct scan buf[64];
    int buf_n, buf_pos;
};

struct vita_sensors {
    struct sensors_poll_device_1 dev;
    pthread_mutex_t lock;
    struct device_state d[NUM_SENSORS + 1];
    int wake[2];
    unsigned int hardware;
    struct axis_cal acc, gyr;
    struct mag_cal mag;
    unsigned int enabled;
    int64_t period_ns[NUM_SENSORS + 1];
    int64_t next_ns[NUM_SENSORS + 1];
};

/* Models without vita-motion (Barkley IDs from 0x2000) list no sensors */
static int num_sensors;

static struct sensor_t vita_sensor_list[NUM_SENSORS] = {
    {
        .name = "Vita accelerometer",
        .vendor = "Sony (Barkley)",
        .version = 1,
        .handle = HANDLE_ACCEL,
        .type = SENSOR_TYPE_ACCELEROMETER,
        .power = 0.25f,
        .minDelay = 10000,
        .stringType = SENSOR_STRING_TYPE_ACCELEROMETER,
        .maxDelay = 1000000,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
    },
    {
        .name = "Vita gyroscope",
        .vendor = "Sony (Barkley)",
        .version = 1,
        .handle = HANDLE_GYRO,
        .type = SENSOR_TYPE_GYROSCOPE,
        .power = 6.0f,
        .minDelay = 2000,
        .stringType = SENSOR_STRING_TYPE_GYROSCOPE,
        .maxDelay = 1000000,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
    },
    {
        .name = "Vita magnetometer",
        .vendor = "Sony (AKM)",
        .version = 1,
        .handle = HANDLE_MAG,
        .type = SENSOR_TYPE_MAGNETIC_FIELD,
        .maxRange = 4900.0f,
        .resolution = 0.15f,
        .power = 0.35f,
        .minDelay = 10000,
        .stringType = SENSOR_STRING_TYPE_MAGNETIC_FIELD,
        .maxDelay = 1000000,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
    },
};

static int read_file(const char *path, void *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return -errno;
    n = read(fd, buf, size);
    close(fd);
    return n < 0 ? -errno : (int)n;
}

static int write_attr(const char *dir, const char *attr, const char *value)
{
    char path[160];
    int fd, ret = 0;

    snprintf(path, sizeof(path), "%s/%s", dir, attr);
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    if (write(fd, value, strlen(value)) < 0)
        ret = -errno;
    close(fd);
    if (ret)
        ALOGE("%s: %s", path, strerror(-ret));
    return ret;
}

static float le_float(const uint8_t *p)
{
    uint32_t u = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    float f;

    memcpy(&f, &u, sizeof(f));
    return f;
}

static float record_value(const uint8_t *r, int i)
{
    const uint8_t *p = r + 8 + 4 * i;

    /* format 0 is a float, any other an unsigned count */
    return r[3] ? (float)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24) : le_float(p);
}

static int gains(struct axis_cal *c, float ref[2][3][4], const char *what)
{
    for (int a = 0; a < 3; a++) {
        float dp = ref[0][a][1 + a] - c->neutral[a], dn = ref[1][a][1 + a] - c->neutral[a];

        if (dp == 0.0f || dn == 0.0f || ref[0][a][0] == 0.0f || ref[1][a][0] == 0.0f) {
            ALOGE("%s axis %d: no reference on each side", what, a);
            return -EINVAL;
        }
        c->pos[a] = ref[0][a][0] / dp;
        c->neg[a] = ref[1][a][0] / dn;
    }
    return 0;
}

static int parse_calibration(struct vita_sensors *s, const uint8_t *b, int len)
{
    float acc[2][3][4] = {}, gyr[2][3][4] = {};
    bool have_neutral = false;
    int count;

    if (len < 12)
        return -EINVAL;
    count = b[10] | b[11] << 8;
    if (count < 1 || count > 25 || len != 12 + count * RECORD) {
        ALOGE("calibration: %d bytes, %d records", len, count);
        return -EINVAL;
    }
    for (int i = 0; i < count; i++) {
        const uint8_t *r = b + 12 + i * RECORD;
        unsigned int kind = r[1], axis = r[2];
        float ref = le_float(r + 4);

        if (kind == 1 && axis == 4) {
            for (int a = 0; a < 3; a++)
                s->gyr.neutral[a] = record_value(r, a);
            have_neutral = true;
        } else if (kind <= 1 && axis < 3) {
            float *e = (kind ? gyr : acc)[ref < 0.0f][axis];

            e[0] = ref;
            for (int a = 0; a < 3; a++)
                e[1 + a] = record_value(r, a);
        }
    }
    if (!have_neutral) {
        ALOGE("calibration: no gyroscope neutral record");
        return -EINVAL;
    }
    s->acc.neutral[0] = (acc[0][1][1] + acc[0][2][1] + acc[1][1][1] + acc[1][2][1]) / 4;
    s->acc.neutral[1] = (acc[0][0][2] + acc[0][2][2] + acc[1][0][2] + acc[1][2][2]) / 4;
    s->acc.neutral[2] = (acc[0][0][3] + acc[0][1][3] + acc[1][0][3] + acc[1][1][3]) / 4;
    return gains(&s->acc, acc, "accelerometer") ?: gains(&s->gyr, gyr, "gyroscope");
}

static void apply(const struct axis_cal *c, const uint16_t *raw, float v[3])
{
    for (int a = 0; a < 3; a++) {
        float d = raw[a] - c->neutral[a];

        v[a] = d * (d >= 0 ? c->pos[a] : c->neg[a]);
    }
}

/*
 * libMotion's axes (0x8100a478, 0x8100a52c), then Android's: libMotion's
 * acceleration is gravity's direction (Android's is the reaction to it), in g.
 */
static void accel_event(const struct vita_sensors *s, const uint16_t *raw, float out[3])
{
    float v[3], m[3];

    apply(&s->acc, raw, v);
    if (s->hardware > 4) {
        m[0] = v[1]; m[1] = v[0]; m[2] = v[2];
    } else {
        m[0] = -v[1]; m[1] = v[0]; m[2] = -v[2];
    }
    for (int a = 0; a < 3; a++)
        out[a] = -m[a] * GRAVITY_EARTH;
}

static void gyro_event(const struct vita_sensors *s, const uint16_t *raw, float out[3])
{
    float v[3], m[3];

    apply(&s->gyr, raw, v);
    if (s->hardware == 6) {
        m[0] = v[1]; m[1] = -v[0]; m[2] = -v[2];
    } else if (s->hardware == 5 || s->hardware >= 7) {
        m[0] = -v[1]; m[1] = -v[0]; m[2] = -v[2];
    } else {
        m[0] = v[1]; m[1] = -v[0]; m[2] = v[2];
    }
    for (int a = 0; a < 3; a++)
        out[a] = m[a] * (float)M_PI / 180.0f;
}

/*
 * Parse Barkley calibration block 1 (class 2: axis 4 offset, axis 6 scale).
 * Falls back to raw AK8975 << 3 scaling (0.0375 uT/LSB) when block 1 has no
 * valid class-2 records.
 */
static void parse_mag_calibration(struct vita_sensors *s, const uint8_t *b, int len)
{
    bool have_off = false, have_scale = false;

    for (int a = 0; a < 3; a++) {
        s->mag.offset[a] = 0.0f;
        s->mag.scale[a] = 0.375f; /* 0.375 / 10 = 0.0375 uT/LSB for AK8975 << 3 */
    }
    s->mag.valid = false;
    if (len < 12)
        return;
    int count = b[10] | (b[11] << 8);
    if (count < 1 || count > 25 || len != 12 + count * RECORD)
        return;
    for (int i = 0; i < count; i++) {
        const uint8_t *r = b + 12 + i * RECORD;
        unsigned int kind = r[1], axis = r[2];

        if (kind != 2 || (r[0] & 1))
            continue;
        if (axis == 4) {
            for (int a = 0; a < 3; a++)
                s->mag.offset[a] = record_value(r, a);
            have_off = true;
        } else if (axis == 6) {
            for (int a = 0; a < 3; a++)
                s->mag.scale[a] = record_value(r, a);
            have_scale = true;
        }
    }
    if (have_off && have_scale)
        s->mag.valid = true;
}

/* libMotion FUN_8100a5fc: (scale * (raw_s16 - off)) / 10.0, then board axis swap */
static void mag_event(const struct vita_sensors *s, const uint16_t *raw, float out[3])
{
    float v[3];

    for (int a = 0; a < 3; a++)
        v[a] = s->mag.scale[a] * ((float)(int16_t)raw[a] - s->mag.offset[a]) / 10.0f;
    if (s->hardware > 5) {
        out[0] = -v[1]; out[1] = -v[0]; out[2] = -v[2];
    } else if (s->hardware == 5) {
        out[0] = -v[1]; out[1] = v[0]; out[2] = v[2];
    } else {
        out[0] = -v[0]; out[1] = v[1]; out[2] = v[2];
    }
}

/* The range every axis reaches from its neutral count, and one count's step */
static void ranges(const struct axis_cal *c, float scale, struct sensor_t *t)
{
    float range = INFINITY, step = INFINITY;

    for (int a = 0; a < 3; a++) {
        range = fminf(range, fminf(c->neutral[a] * fabsf(c->neg[a]),
                                   (65535.0f - c->neutral[a]) * fabsf(c->pos[a])));
        step = fminf(step, fminf(fabsf(c->neg[a]), fabsf(c->pos[a])));
    }
    t->maxRange = range * scale;
    t->resolution = step * scale;
}

static int vita_activate(struct sensors_poll_device_t *dev, int handle, int enabled)
{
    struct vita_sensors *s = (struct vita_sensors *)dev;
    unsigned int bit = 1u << handle;
    int ret = 0;

    if (handle < 1 || handle > num_sensors)
        return -EINVAL;
    pthread_mutex_lock(&s->lock);
    if (!enabled != !(s->enabled & bit)) {
        ret = write_attr(s->d[handle].dir, "buffer/enable", enabled ? "1" : "0");
        if (!ret) {
            s->enabled ^= bit;
            s->next_ns[handle] = 0;
            s->d[handle].buf_n = s->d[handle].buf_pos = 0;
        }
    }
    pthread_mutex_unlock(&s->lock);
    if (!ret)
        write(s->wake[1], "", 1);
    return ret;
}

static int vita_batch(struct sensors_poll_device_1 *dev, int handle, int flags __unused,
                      int64_t period_ns, int64_t timeout __unused)
{
    struct vita_sensors *s = (struct vita_sensors *)dev;
    int64_t min_ns, uhz;
    char freq[32];
    int ret;

    if (handle < 1 || handle > num_sensors)
        return -EINVAL;
    min_ns = devices[handle].sample_us * 1000LL;
    if (period_ns < min_ns)
        period_ns = min_ns;
    /* vita-motion polls the MCU at the fastest rate asked and pushes only the due samples */
    uhz = 1000000000000000LL / period_ns;
    snprintf(freq, sizeof(freq), "%lld.%06lld", uhz / 1000000, uhz % 1000000);
    pthread_mutex_lock(&s->lock);
    ret = write_attr(s->d[handle].dir, "sampling_frequency", freq);
    if (!ret)
        s->period_ns[handle] = period_ns;
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int vita_set_delay(struct sensors_poll_device_t *dev, int handle, int64_t ns)
{
    return vita_batch((struct sensors_poll_device_1 *)dev, handle, 0, ns, 0);
}

static int vita_flush(struct sensors_poll_device_1 *dev, int handle)
{
    struct vita_sensors *s = (struct vita_sensors *)dev;
    char h = handle;
    uint32_t enabled;

    if (handle < 1 || handle > num_sensors)
        return -EINVAL;
    pthread_mutex_lock(&s->lock);
    enabled = s->enabled;
    pthread_mutex_unlock(&s->lock);
    if (!(enabled & (1u << handle)))
        return -EINVAL;
    return write(s->wake[1], &h, 1) == 1 ? 0 : -errno;
}

/*
 * A sensor's buffered scans as events, as many as fit, at its requested rate: a scan
 * within half a sample of its due time; one later than half a period starts the
 * schedule again.
 */
static int emit(struct vita_sensors *s, int h, sensors_event_t *ev, int count)
{
    struct device_state *d = &s->d[h];
    int64_t half = devices[h].sample_us * 500LL;
    int n = 0;

    for (; d->buf_pos < d->buf_n && n < count; d->buf_pos++) {
        const struct scan *sc = &d->buf[d->buf_pos];

        if (sc->timestamp + half < s->next_ns[h])
            continue;
        s->next_ns[h] = s->next_ns[h] && sc->timestamp - s->next_ns[h] < s->period_ns[h] / 2
                            ? s->next_ns[h] + s->period_ns[h]
                            : sc->timestamp + s->period_ns[h];
        memset(&ev[n], 0, sizeof(ev[n]));
        ev[n].version = sizeof(ev[n]);
        ev[n].sensor = h;
        ev[n].timestamp = sc->timestamp;
        if (h == HANDLE_ACCEL) {
            ev[n].type = SENSOR_TYPE_ACCELEROMETER;
            accel_event(s, sc->c, ev[n].acceleration.v);
            ev[n].acceleration.status = SENSOR_STATUS_ACCURACY_HIGH;
        } else if (h == HANDLE_GYRO) {
            ev[n].type = SENSOR_TYPE_GYROSCOPE;
            gyro_event(s, sc->c, ev[n].gyro.v);
            ev[n].gyro.status = SENSOR_STATUS_ACCURACY_HIGH;
        } else {
            ev[n].type = SENSOR_TYPE_MAGNETIC_FIELD;
            mag_event(s, sc->c, ev[n].magnetic.v);
            ev[n].magnetic.status = s->mag.valid ? SENSOR_STATUS_ACCURACY_HIGH
                                                 : SENSOR_STATUS_ACCURACY_MEDIUM;
        }
        n++;
    }
    return n;
}

static int vita_poll(struct sensors_poll_device_t *dev, sensors_event_t *ev, int count)
{
    struct vita_sensors *s = (struct vita_sensors *)dev;
    int n = 0;

    if (count <= 0)
        return 0;
    while (!n) {
        struct pollfd p[NUM_SENSORS + 1] = { { s->wake[0], POLLIN, 0 } };
        int handle[NUM_SENSORS + 1], np = 1;
        char h[16];
        ssize_t r;

        pthread_mutex_lock(&s->lock);
        for (int k = 1; k <= num_sensors; k++) {
            if (!(s->enabled & (1u << k)))
                continue;
            n += emit(s, k, ev + n, count - n);
            /* read a device again only once its scans are out */
            if (s->d[k].buf_pos == s->d[k].buf_n) {
                p[np].fd = s->d[k].fd;
                p[np].events = POLLIN;
                handle[np++] = k;
            }
        }
        pthread_mutex_unlock(&s->lock);
        if (n)
            break;
        if (poll(p, np, -1) < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (p[0].revents & POLLIN) {
            size_t max_r = (size_t)(count - n);
            if (max_r > sizeof(h))
                max_r = sizeof(h);
            r = read(s->wake[0], h, max_r);
            for (ssize_t i = 0; i < r && n < count; i++) {
                if (!h[i])
                    continue;
                memset(&ev[n], 0, sizeof(ev[n]));
                ev[n].version = META_DATA_VERSION;
                ev[n].type = SENSOR_TYPE_META_DATA;
                ev[n].meta_data.what = META_DATA_FLUSH_COMPLETE;
                ev[n].meta_data.sensor = h[i];
                n++;
            }
        }
        for (int i = 1; i < np; i++) {
            struct device_state *d = &s->d[handle[i]];

            if (!(p[i].revents & POLLIN))
                continue;
            pthread_mutex_lock(&s->lock);
            r = read(d->fd, d->buf, sizeof(d->buf));
            d->buf_n = r > 0 ? r / (ssize_t)sizeof(d->buf[0]) : 0;
            d->buf_pos = 0;
            pthread_mutex_unlock(&s->lock);
            if (r < 0 && errno != EAGAIN)
                ALOGE("reading %s: %s", devices[handle[i]].name, strerror(errno));
        }
    }
    return n;
}

static int vita_close(struct hw_device_t *dev)
{
    struct vita_sensors *s = (struct vita_sensors *)dev;

    for (int h = 1; h <= NUM_SENSORS; h++) {
        if (s->enabled & (1u << h))
            write_attr(s->d[h].dir, "buffer/enable", "0");
        if (s->d[h].fd >= 0)
            close(s->d[h].fd);
    }
    close(s->wake[0]);
    close(s->wake[1]);
    free(s);
    return 0;
}

/* The IIO device named @name: its directory, and its character device opened */
static int find_device(const char *name, struct device_state *d)
{
    DIR *dir = opendir(IIO_DEVICES);
    struct dirent *e;
    char path[160], text[32];
    size_t len = strlen(name);
    int n, ret = -ENODEV;

    if (!dir)
        return -errno;
    while ((e = readdir(dir))) {
        if (strncmp(e->d_name, "iio:device", 10))
            continue;
        snprintf(path, sizeof(path), IIO_DEVICES "/%s/name", e->d_name);
        n = read_file(path, text, sizeof(text) - 1);
        if (n == (int)len + 1 && !strncmp(text, name, len) && text[len] == '\n') {
            snprintf(d->dir, sizeof(d->dir), IIO_DEVICES "/%s", e->d_name);
            snprintf(path, sizeof(path), "/dev/%s", e->d_name);
            d->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            ret = d->fd < 0 ? -errno : 0;
            break;
        }
    }
    closedir(dir);
    return ret;
}

/* Every channel and boottime stamps; the buffer off */
static int setup_device(int h, struct device_state *d)
{
    char attr[64];
    int ret;

    ret = find_device(devices[h].name, d);
    if (ret)
        return ret;
    ret = write_attr(d->dir, "buffer/enable", "0") ?:
          write_attr(d->dir, "current_timestamp_clock", "boottime") ?:
          write_attr(d->dir, "scan_elements/in_timestamp_en", "1") ?:
          write_attr(d->dir, "buffer/length", "512");
    for (int a = 0; !ret && a < 3; a++) {
        snprintf(attr, sizeof(attr), "scan_elements/%s_en", devices[h].channels[a]);
        ret = write_attr(d->dir, attr, "1");
    }
    return ret;
}

static int setup(struct vita_sensors *s)
{
    uint8_t block[BLOCK_MAX];
    char path[160], text[16];
    int ret, n;

    for (int h = 1; h <= HANDLE_GYRO; h++) {
        ret = setup_device(h, &s->d[h]);
        if (ret)
            return ret;
    }

    snprintf(path, sizeof(path), "%s/../hardware", s->d[HANDLE_GYRO].dir);
    n = read_file(path, text, sizeof(text) - 1);
    if (n <= 0)
        return n < 0 ? n : -EIO;
    text[n] = '\0';
    s->hardware = strtoul(text, NULL, 0);

    snprintf(path, sizeof(path), "%s/../calibration", s->d[HANDLE_GYRO].dir);
    n = read_file(path, block, sizeof(block));
    if (n < 0)
        return n;
    ret = parse_calibration(s, block, n);
    if (ret)
        return ret;
    ranges(&s->acc, GRAVITY_EARTH, &vita_sensor_list[0]);
    ranges(&s->gyr, (float)M_PI / 180.0f, &vita_sensor_list[1]);

    if (setup_device(HANDLE_MAG, &s->d[HANDLE_MAG]) == 0) {
        snprintf(path, sizeof(path), "%s/../calibration_mag", s->d[HANDLE_GYRO].dir);
        n = read_file(path, block, sizeof(block));
        parse_mag_calibration(s, block, n > 0 ? n : 0);
        num_sensors = NUM_SENSORS;
        ALOGI("hardware %u; accel +-%.1f m/s^2, gyro +-%.1f rad/s, mag cal=%d",
              s->hardware, vita_sensor_list[0].maxRange, vita_sensor_list[1].maxRange,
              s->mag.valid);
    } else {
        num_sensors = HANDLE_GYRO;
        ALOGI("hardware %u; accel +-%.1f m/s^2, gyro +-%.1f rad/s (no magnetometer)",
              s->hardware, vita_sensor_list[0].maxRange, vita_sensor_list[1].maxRange);
    }
    return 0;
}

static int vita_get_list(struct sensors_module_t *module __unused, struct sensor_t const **list)
{
    *list = vita_sensor_list;
    return num_sensors;
}

static int vita_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
    struct vita_sensors *s;
    int ret;

    if (strcmp(id, SENSORS_HARDWARE_POLL))
        return -EINVAL;
    s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    for (int h = 1; h <= NUM_SENSORS; h++)
        s->d[h].fd = -1;
    pthread_mutex_init(&s->lock, NULL);
    if (pipe2(s->wake, O_CLOEXEC | O_NONBLOCK)) {
        ret = -errno;
        free(s);
        return ret;
    }
    ret = setup(s);
    if (ret == -ENODEV)
        ALOGI("no vita-motion devices: no sensors");
    else if (ret)
        ALOGE("vita-motion: %s; no sensors", strerror(-ret));
    for (int h = 1; h <= NUM_SENSORS; h++)
        s->period_ns[h] = 200000000;

    s->dev.common.tag = HARDWARE_DEVICE_TAG;
    s->dev.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    s->dev.common.module = (struct hw_module_t *)module;
    s->dev.common.close = vita_close;
    s->dev.activate = vita_activate;
    s->dev.setDelay = vita_set_delay;
    s->dev.poll = vita_poll;
    s->dev.batch = vita_batch;
    s->dev.flush = vita_flush;
    *device = &s->dev.common;
    return 0;
}

static struct hw_module_methods_t vita_sensors_methods = {
    .open = vita_open,
};

struct sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita sensors",
        .author = "The LineageOS Vita port",
        .methods = &vita_sensors_methods,
    },
    .get_sensors_list = vita_get_list,
};
