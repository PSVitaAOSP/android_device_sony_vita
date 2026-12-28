/*
 * audio.primary.vita - Android's primary audio HAL on the kernel's "vita" card
 *
 * Card 0 device 0 is I2S7 into the WM8962 and I2S1 from it, device 1 the SPDIF
 * unit into the DevKit's HDMI bridge: 16-bit stereo at 48 kHz only. Reads and
 * writes block, so the sample clocks pace AudioFlinger; positions come from the
 * driver's hardware pointer (pcm_get_htimestamp). While a TV is on HDMI (the
 * bridge's jack control, which follows the port's hot plug) the speaker's sound
 * goes there and the speaker stays off, as SceAudio's HDMI output mode does;
 * headphones still take the jack. The
 * codec's output gains stay at Sony's top volume step and Android scales the
 * samples. The built-in microphone is the left input, a wired headset's the
 * right (SceCodec's modes 0 and 1); a stream takes the one it is routed to, in
 * each of its channels. A Bluetooth headset's voice (SCO) is system/bt's
 * stream of 16-bit 8 kHz mono PCM on an abstract Unix socket, written and read
 * as the link paces it. The SCO output takes stereo (AudioFlinger mixes into
 * stereo only) and sends the channels' average.
 */

#define LOG_TAG "audio_hw_vita"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <sound/asound.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#define CARD 0
#define CARD_CONTROL "/dev/snd/controlC0"
/* hdmi-codec's jack, named after its device by simple-card's aux jacks */
#define HDMI_JACK_PREFIX "hdmi-audio-codec"
#define DEVICE_CODEC 0
#define DEVICE_HDMI 1
#define RATE 48000
/* SceAudio's 1024-frame period (64 ms total across 3 periods): eliminates AudioFlinger
 * FastMixer and halves writer wakeups and DMAC4 IRQs. Capture stays at 512x4. */
#define OUT_PERIOD_FRAMES 1024
#define OUT_PERIOD_COUNT 3
#define IN_PERIOD_FRAMES 512
#define IN_PERIOD_COUNT 4
#define FRAME_BYTES 4

/* codec.skprx's volume step 30: 0x79 (0 dB) less 3 for headphones, 2 for the speaker */
#define HEADPHONE_VOLUME 118
#define SPEAKER_VOLUME 119
/* The input gains SceAudioIn records the built-in microphone with (R0 0x27, R0x20 4) */
#define MIC_PGA_VOLUME 39
#define MIC_MIXIN_VOLUME 4

/* system/bt's SCO audio (btif/co/bta_dm_co.cc), in the abstract namespace */
#define SCO_SOCKET "bluedroid.sco_audio"
#define SCO_RATE 8000
#define SCO_PERIOD_FRAMES 160
/* The stack takes one SCO payload per packet it receives: a small send buffer paces writes */
#define SCO_SNDBUF 2048

static const struct pcm_config pcm_config_out = {
    .channels = 2,
    .rate = RATE,
    .period_size = OUT_PERIOD_FRAMES,
    .period_count = OUT_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
};

static const struct pcm_config pcm_config_in = {
    .channels = 2,
    .rate = RATE,
    .period_size = IN_PERIOD_FRAMES,
    .period_count = IN_PERIOD_COUNT,
    .format = PCM_FORMAT_S16_LE,
};

struct vita_audio_device {
    struct audio_hw_device device;
    pthread_mutex_t lock;
    struct mixer *mixer;
    bool output_open;
    bool input_open;
    bool sco_output_open;
    bool sco_input_open;
    bool mic_mute;
    bool has_codec;          /* WM8962 present (false on HDMI-only PlayStation TV) */
    bool hdmi;               /* a TV on HDMI: the speaker's sound goes there */
    int sco_fd;              /* the connection to system/bt, -1 until a SCO stream needs it */
    struct vita_stream_out *out; /* the codec or HDMI output while it is open */
    struct mixer_ctl *hdmi_jack; /* NULL without an HDMI port */
    int events_fd;           /* the card's control events, for the HDMI jack */
    int stop_fd[2];          /* ends the HDMI thread */
    pthread_t hdmi_thread;
};

struct vita_stream_in {
    struct audio_stream_in stream;
    struct vita_audio_device *adev;
    pthread_mutex_t lock;
    struct pcm *pcm;         /* NULL in standby */
    struct pcm_config config;
    audio_channel_mask_t channel_mask;
    int16_t stereo[IN_PERIOD_FRAMES * 2];
    uint64_t read;           /* frames since the stream opened */
    bool sco;
    int sco_fd;              /* this stream's copy of the SCO connection, -1 in standby */
    int channel;             /* the codec channel the routed microphone is on: 0 or 1 */
};

struct vita_stream_out {
    struct audio_stream_out stream;
    struct vita_audio_device *adev;
    pthread_mutex_t lock;
    struct pcm *pcm;         /* NULL in standby */
    struct pcm_config config; /* pcm_open refines it in place */
    uint64_t written;        /* frames since the stream opened */
    audio_devices_t devices;
    unsigned int pcm_device; /* the card device the routed output plays on */
    bool sco;
    int sco_fd;              /* this stream's copy of the SCO connection, -1 in standby */
    int16_t mono[SCO_PERIOD_FRAMES * 4];
};

/* Call with adev->lock held: a descriptor of the SCO connection for one stream */
static int sco_open_locked(struct vita_audio_device *adev)
{
    int fd;

    if (adev->sco_fd < 0) {
        struct sockaddr_un addr;
        socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(SCO_SOCKET);
        int sndbuf = SCO_SNDBUF;

        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        memcpy(addr.sun_path + 1, SCO_SOCKET, strlen(SCO_SOCKET));
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -errno;
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) ||
            connect(fd, (struct sockaddr *)&addr, len)) {
            int err = -errno;

            if (errno != ECONNREFUSED)
                ALOGE("@%s: %s", SCO_SOCKET, strerror(errno));
            close(fd);
            return err;
        }
        adev->sco_fd = fd;
    }
    fd = fcntl(adev->sco_fd, F_DUPFD_CLOEXEC, 0);
    return fd < 0 ? -errno : fd;
}

/* The stack closed the connection: the next SCO stream connects anew */
static void sco_lost(struct vita_audio_device *adev)
{
    pthread_mutex_lock(&adev->lock);
    if (adev->sco_fd >= 0)
        close(adev->sco_fd);
    adev->sco_fd = -1;
    pthread_mutex_unlock(&adev->lock);
}

static int sco_stream_fd(struct vita_audio_device *adev, int *fd)
{
    if (*fd < 0) {
        pthread_mutex_lock(&adev->lock);
        *fd = sco_open_locked(adev);
        pthread_mutex_unlock(&adev->lock);
    }
    return *fd;
}

/*
 * AudioFlinger keeps a SCO stream open around the link: before the stack has it up and after it
 * ends, frames pass in real time with no link to carry them
 */
static void sco_no_link(size_t frames)
{
    usleep(frames * 1000000 / SCO_RATE);
}

static int set_ctl(struct mixer *mixer, const char *name, int value)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);
    unsigned int i;

    if (!ctl) {
        ALOGE("no mixer control '%s'", name);
        return -ENODEV;
    }
    for (i = 0; i < mixer_ctl_get_num_values(ctl); i++) {
        int ret = mixer_ctl_set_value(ctl, i, value);

        if (ret) {
            ALOGE("'%s' = %d: %d", name, value, ret);
            return ret;
        }
    }
    return 0;
}

static bool out_headphones(audio_devices_t devices)
{
    return devices & (AUDIO_DEVICE_OUT_WIRED_HEADPHONE | AUDIO_DEVICE_OUT_WIRED_HEADSET);
}

/* HDMI for the speaker while a TV is there; on HDMI-only PS TV SPDIF is device 0 */
static unsigned int out_pcm_device(const struct vita_audio_device *adev, audio_devices_t devices)
{
    if (!adev->has_codec)
        return 0;
    return adev->hdmi && !out_headphones(devices) ? DEVICE_HDMI : DEVICE_CODEC;
}

/* Call with adev->lock held: speaker unless a wired headphone or headset is routed, or HDMI
 * takes its sound */
static int route_output_locked(struct vita_audio_device *adev, audio_devices_t devices)
{
    bool headphones = out_headphones(devices);
    int ret;

    if (!adev->has_codec)
        return 0;
    ret = set_ctl(adev->mixer, "Speaker Switch", !headphones && !adev->hdmi);
    if (!ret)
        ret = set_ctl(adev->mixer, "Headphone Switch", headphones);
    return ret;
}

static int route_output(struct vita_audio_device *adev, audio_devices_t devices)
{
    int ret;

    pthread_mutex_lock(&adev->lock);
    ret = route_output_locked(adev, devices);
    pthread_mutex_unlock(&adev->lock);
    return ret;
}

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct vita_stream_out *)stream)->sco ? SCO_RATE : RATE;
}

static int out_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return rate == out_get_sample_rate(stream) ? 0 : -EINVAL;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    return (((const struct vita_stream_out *)stream)->sco ? SCO_PERIOD_FRAMES : OUT_PERIOD_FRAMES) *
           FRAME_BYTES;
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream)
{
    return AUDIO_CHANNEL_OUT_STEREO;
}

static audio_format_t out_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int out_set_format(struct audio_stream *stream, audio_format_t format)
{
    return format == AUDIO_FORMAT_PCM_16_BIT ? 0 : -EINVAL;
}

/* Call with out->lock held */
static void do_out_standby(struct vita_stream_out *out)
{
    if (out->pcm) {
        pcm_close(out->pcm);
        out->pcm = NULL;
    }
    if (out->sco_fd >= 0) {
        close(out->sco_fd);
        out->sco_fd = -1;
    }
}

/* A TV came or left: the open output moves to its card device at the next write */
static void hdmi_set(struct vita_audio_device *adev, bool tv)
{
    struct vita_stream_out *out;
    audio_devices_t devices;

    pthread_mutex_lock(&adev->lock);
    if (adev->hdmi == tv) {
        pthread_mutex_unlock(&adev->lock);
        return;
    }
    ALOGI("HDMI: %s", tv ? "a TV is on the port" : "the TV left");
    adev->hdmi = tv;
    out = adev->out;
    if (out) {
        pthread_mutex_lock(&out->lock);
        devices = out->devices;
        if (out_pcm_device(adev, devices) != out->pcm_device) {
            do_out_standby(out);
            out->pcm_device = out_pcm_device(adev, devices);
        }
        pthread_mutex_unlock(&out->lock);
        route_output_locked(adev, devices);
    }
    pthread_mutex_unlock(&adev->lock);
}

static void *hdmi_thread(void *arg)
{
    struct vita_audio_device *adev = arg;
    const char *jack = mixer_ctl_get_name(adev->hdmi_jack);
    struct pollfd fds[2] = {
        { .fd = adev->events_fd, .events = POLLIN },
        { .fd = adev->stop_fd[0], .events = POLLIN },
    };
    struct snd_ctl_event event;

    for (;;) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            ALOGE("HDMI jack: poll: %s", strerror(errno));
            return NULL;
        }
        if (fds[1].revents)
            return NULL;
        if (read(adev->events_fd, &event, sizeof(event)) != sizeof(event)) {
            ALOGE("HDMI jack: read: %s", strerror(errno));
            return NULL;
        }
        if (event.type == SNDRV_CTL_EVENT_ELEM &&
            (event.data.elem.mask & SNDRV_CTL_EVENT_MASK_VALUE) &&
            !strcmp((const char *)event.data.elem.id.name, jack))
            hdmi_set(adev, mixer_ctl_get_value(adev->hdmi_jack, 0) > 0);
    }
}

static struct mixer_ctl *find_hdmi_jack(struct mixer *mixer)
{
    unsigned int i, n = mixer_get_num_ctls(mixer);

    for (i = 0; i < n; i++) {
        struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
        const char *name = mixer_ctl_get_name(ctl);
        size_t len = strlen(name);

        if (!strncmp(name, HDMI_JACK_PREFIX, strlen(HDMI_JACK_PREFIX)) && len > 5 &&
            !strcmp(name + len - 5, " Jack"))
            return ctl;
    }
    return NULL;
}

/* Follow the HDMI jack: its state now, then its changes on a thread of its own */
static int hdmi_start(struct vita_audio_device *adev)
{
    int subscribe = 1, ret;

    adev->events_fd = -1;
    adev->stop_fd[0] = adev->stop_fd[1] = -1;
    adev->hdmi_jack = find_hdmi_jack(adev->mixer);
    if (!adev->hdmi_jack)
        return 0;
    adev->events_fd = open(CARD_CONTROL, O_RDONLY | O_CLOEXEC);
    if (adev->events_fd < 0) {
        ALOGE("%s: %s", CARD_CONTROL, strerror(errno));
        return -errno;
    }
    if (ioctl(adev->events_fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe) < 0 ||
        pipe2(adev->stop_fd, O_CLOEXEC) < 0) {
        ret = -errno;
        ALOGE("HDMI jack events: %s", strerror(errno));
        return ret;
    }
    adev->hdmi = mixer_ctl_get_value(adev->hdmi_jack, 0) > 0;
    ret = -pthread_create(&adev->hdmi_thread, NULL, hdmi_thread, adev);
    if (ret)
        ALOGE("HDMI jack thread: %s", strerror(-ret));
    return ret;
}

static void hdmi_stop(struct vita_audio_device *adev)
{
    if (adev->stop_fd[1] >= 0) {
        if (write(adev->stop_fd[1], "", 1) == 1)
            pthread_join(adev->hdmi_thread, NULL);
        close(adev->stop_fd[0]);
        close(adev->stop_fd[1]);
    }
    if (adev->events_fd >= 0)
        close(adev->events_fd);
}

static int out_standby(struct audio_stream *stream)
{
    struct vita_stream_out *out = (struct vita_stream_out *)stream;

    pthread_mutex_lock(&out->lock);
    do_out_standby(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct vita_stream_out *out = (struct vita_stream_out *)stream;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    int value, ret = 0;

    if (!parms)
        return -ENOMEM;
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &value) >= 0 && value) {
        pthread_mutex_lock(&out->lock);
        out->devices = value;
        if (!out->sco && out_pcm_device(out->adev, value) != out->pcm_device) {
            /* The next write opens the other card device */
            do_out_standby(out);
            out->pcm_device = out_pcm_device(out->adev, value);
        }
        pthread_mutex_unlock(&out->lock);
        if (!out->sco)
            ret = route_output(out->adev, value);
    }
    str_parms_destroy(parms);
    return ret;
}

static char *out_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    /* SCO: what the send buffer holds */
    return ((const struct vita_stream_out *)stream)->sco ? SCO_SNDBUF * 2 * 1000 / (SCO_RATE * 2)
                                                          : OUT_PERIOD_FRAMES * OUT_PERIOD_COUNT * 1000 / RATE;
}

static ssize_t sco_write(struct vita_stream_out *out, const void *buffer, size_t bytes)
{
    const int16_t *in = buffer;
    size_t frames = bytes / FRAME_BYTES;
    const uint8_t *p = (const uint8_t *)out->mono;
    size_t done = 0, i;

    if (frames > SCO_PERIOD_FRAMES * 4)
        frames = SCO_PERIOD_FRAMES * 4;
    if (sco_stream_fd(out->adev, &out->sco_fd) < 0) {
        sco_no_link(frames);
        out->written += frames;
        return frames * FRAME_BYTES;
    }
    for (i = 0; i < frames; i++)
        out->mono[i] = (in[2 * i] + in[2 * i + 1]) / 2;
    while (done < frames * sizeof(int16_t)) {
        ssize_t n = write(out->sco_fd, p + done, frames * sizeof(int16_t) - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(out->sco_fd);
            out->sco_fd = -1;
            sco_lost(out->adev);
            return -EIO;
        }
        done += n;
    }
    out->written += frames;
    return frames * FRAME_BYTES;
}

static int out_set_volume(struct audio_stream_out *stream, float left, float right)
{
    return -ENOSYS;
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct vita_stream_out *out = (struct vita_stream_out *)stream;
    int ret;

    pthread_mutex_lock(&out->lock);
    if (out->sco) {
        ssize_t n = sco_write(out, buffer, bytes);

        pthread_mutex_unlock(&out->lock);
        return n;
    }
    if (!out->pcm) {
        out->config = pcm_config_out;
        out->pcm = pcm_open(CARD, out->pcm_device, PCM_OUT | PCM_MONOTONIC, &out->config);
        if (!pcm_is_ready(out->pcm)) {
            ALOGE("pcm_open: %s", pcm_get_error(out->pcm));
            pcm_close(out->pcm);
            out->pcm = NULL;
            pthread_mutex_unlock(&out->lock);
            return -ENODEV;
        }
    }
    ret = pcm_write(out->pcm, buffer, bytes);
    if (ret) {
        ALOGE("pcm_write: %s", pcm_get_error(out->pcm));
        do_out_standby(out);
    } else {
        out->written += bytes / FRAME_BYTES;
    }
    pthread_mutex_unlock(&out->lock);
    return ret ? ret : (ssize_t)bytes;
}

/* Frames presented; call with out->lock held */
static int out_presented(struct vita_stream_out *out, uint64_t *frames, struct timespec *ts)
{
    unsigned int avail;
    uint64_t queued;

    if (!out->pcm || pcm_get_htimestamp(out->pcm, &avail, ts))
        return -ENODATA;
    queued = pcm_get_buffer_size(out->pcm) - avail;
    if (queued > out->written)
        return -ENODATA;
    *frames = out->written - queued;
    return 0;
}

static int out_get_render_position(const struct audio_stream_out *stream, uint32_t *dsp_frames)
{
    struct vita_stream_out *out = (struct vita_stream_out *)stream;
    struct timespec ts;
    uint64_t frames;
    int ret;

    pthread_mutex_lock(&out->lock);
    ret = out_presented(out, &frames, &ts);
    pthread_mutex_unlock(&out->lock);
    if (!ret)
        *dsp_frames = (uint32_t)frames;
    return ret;
}

static int out_get_presentation_position(const struct audio_stream_out *stream,
                                         uint64_t *frames, struct timespec *timestamp)
{
    struct vita_stream_out *out = (struct vita_stream_out *)stream;
    int ret;

    pthread_mutex_lock(&out->lock);
    ret = out_presented(out, frames, timestamp);
    pthread_mutex_unlock(&out->lock);
    return ret;
}

static int out_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream,
                                        int64_t *timestamp)
{
    return -ENOSYS;
}

static int adev_open_output_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                   audio_devices_t devices, audio_output_flags_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out,
                                   const char *address)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;
    bool sco = devices & AUDIO_DEVICE_OUT_ALL_SCO;
    uint32_t rate = sco ? SCO_RATE : RATE;
    audio_channel_mask_t channels = AUDIO_CHANNEL_OUT_STEREO;
    struct vita_stream_out *out;
    bool *open;
    int ret;

    if (config->sample_rate != rate || config->channel_mask != channels ||
        config->format != AUDIO_FORMAT_PCM_16_BIT) {
        config->sample_rate = rate;
        config->channel_mask = channels;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        return -EINVAL;
    }

    open = sco ? &adev->sco_output_open : &adev->output_open;
    pthread_mutex_lock(&adev->lock);
    if (*open) {
        pthread_mutex_unlock(&adev->lock);
        return -EBUSY;
    }
    *open = true;
    pthread_mutex_unlock(&adev->lock);

    out = calloc(1, sizeof(*out));
    if (!out) {
        ret = -ENOMEM;
        goto err;
    }
    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.get_presentation_position = out_get_presentation_position;
    out->adev = adev;
    out->devices = devices;
    out->pcm_device = out_pcm_device(adev, devices);
    out->sco = sco;
    out->sco_fd = -1;
    pthread_mutex_init(&out->lock, NULL);

    ret = sco ? 0 : route_output(adev, devices);
    if (ret) {
        free(out);
        goto err;
    }
    if (!sco) {
        pthread_mutex_lock(&adev->lock);
        adev->out = out;
        pthread_mutex_unlock(&adev->lock);
    }
    *stream_out = &out->stream;
    return 0;

err:
    pthread_mutex_lock(&adev->lock);
    *open = false;
    pthread_mutex_unlock(&adev->lock);
    return ret;
}

static void adev_close_output_stream(struct audio_hw_device *dev, struct audio_stream_out *stream)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;
    struct vita_stream_out *out = (struct vita_stream_out *)stream;
    bool sco = out->sco;

    pthread_mutex_lock(&adev->lock);
    if (adev->out == out)
        adev->out = NULL;
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    do_out_standby(out);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_destroy(&out->lock);
    free(out);

    pthread_mutex_lock(&adev->lock);
    if (sco)
        adev->sco_output_open = false;
    else
        adev->output_open = false;
    pthread_mutex_unlock(&adev->lock);
}

static size_t in_frame_size(const struct vita_stream_in *in)
{
    return audio_channel_count_from_in_mask(in->channel_mask) * sizeof(int16_t);
}

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    return ((const struct vita_stream_in *)stream)->sco ? SCO_RATE : RATE;
}

static int in_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return rate == in_get_sample_rate(stream) ? 0 : -EINVAL;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    const struct vita_stream_in *in = (const struct vita_stream_in *)stream;

    return (in->sco ? SCO_PERIOD_FRAMES : IN_PERIOD_FRAMES) * in_frame_size(in);
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    return ((const struct vita_stream_in *)stream)->channel_mask;
}

static audio_format_t in_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int in_set_format(struct audio_stream *stream, audio_format_t format)
{
    return format == AUDIO_FORMAT_PCM_16_BIT ? 0 : -EINVAL;
}

/* Call with in->lock held */
static void do_in_standby(struct vita_stream_in *in)
{
    if (in->pcm) {
        pcm_close(in->pcm);
        in->pcm = NULL;
    }
    if (in->sco_fd >= 0) {
        close(in->sco_fd);
        in->sco_fd = -1;
    }
}

static int sco_read(struct vita_stream_in *in, void *buffer, size_t bytes)
{
    uint8_t *p = buffer;
    size_t done = 0;

    if (sco_stream_fd(in->adev, &in->sco_fd) < 0) {
        memset(buffer, 0, bytes);
        sco_no_link(bytes / sizeof(int16_t));
        return 0;
    }
    while (done < bytes) {
        ssize_t n = read(in->sco_fd, p + done, bytes - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(in->sco_fd);
            in->sco_fd = -1;
            sco_lost(in->adev);
            return -EIO;
        }
        done += n;
    }
    return 0;
}

static int in_standby(struct audio_stream *stream)
{
    struct vita_stream_in *in = (struct vita_stream_in *)stream;

    pthread_mutex_lock(&in->lock);
    do_in_standby(in);
    pthread_mutex_unlock(&in->lock);
    return 0;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int in_channel(audio_devices_t devices)
{
    return devices == AUDIO_DEVICE_IN_WIRED_HEADSET ? 1 : 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct vita_stream_in *in = (struct vita_stream_in *)stream;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    int value;

    if (!parms)
        return -ENOMEM;
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &value) >= 0 && value) {
        pthread_mutex_lock(&in->lock);
        in->channel = in_channel(value);
        pthread_mutex_unlock(&in->lock);
    }
    str_parms_destroy(parms);
    return 0;
}

static char *in_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static int in_set_gain(struct audio_stream_in *stream, float gain)
{
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
    struct vita_stream_in *in = (struct vita_stream_in *)stream;
    size_t frames = bytes / in_frame_size(in);
    bool mono = audio_channel_count_from_in_mask(in->channel_mask) == 1;
    bool mute;
    int ret = 0;

    pthread_mutex_lock(&in->lock);
    if (in->sco) {
        ret = sco_read(in, buffer, bytes);
        if (ret) {
            pthread_mutex_unlock(&in->lock);
            return ret;
        }
        in->read += frames;
        pthread_mutex_unlock(&in->lock);
        goto mute;
    }
    if (!in->pcm) {
        in->config = pcm_config_in;
        in->pcm = pcm_open(CARD, DEVICE_CODEC, PCM_IN | PCM_MONOTONIC, &in->config);
        if (!pcm_is_ready(in->pcm)) {
            ALOGE("pcm_open(in): %s", pcm_get_error(in->pcm));
            pcm_close(in->pcm);
            in->pcm = NULL;
            pthread_mutex_unlock(&in->lock);
            return -ENODEV;
        }
    }
    {
        int16_t *out = buffer;
        size_t done = 0;

        while (!ret && done < frames) {
            size_t n = frames - done < IN_PERIOD_FRAMES ? frames - done : IN_PERIOD_FRAMES;
            size_t i;

            ret = pcm_read(in->pcm, in->stereo, n * 4);
            for (i = 0; !ret && i < n; i++) {
                int16_t v = in->stereo[2 * i + in->channel];

                if (mono) {
                    out[done + i] = v;
                } else {
                    out[2 * (done + i)] = v;
                    out[2 * (done + i) + 1] = v;
                }
            }
            done += n;
        }
    }
    if (ret) {
        ALOGE("pcm_read: %s", pcm_get_error(in->pcm));
        do_in_standby(in);
        pthread_mutex_unlock(&in->lock);
        return ret;
    }
    in->read += frames;
    pthread_mutex_unlock(&in->lock);

mute:
    pthread_mutex_lock(&in->adev->lock);
    mute = in->adev->mic_mute;
    pthread_mutex_unlock(&in->adev->lock);
    if (mute)
        memset(buffer, 0, bytes);
    return bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream)
{
    return 0;
}

static int in_get_capture_position(const struct audio_stream_in *stream, int64_t *frames,
                                   int64_t *time)
{
    struct vita_stream_in *in = (struct vita_stream_in *)stream;
    unsigned int avail;
    struct timespec ts;
    int ret = -ENOSYS;

    pthread_mutex_lock(&in->lock);
    if (in->pcm && !pcm_get_htimestamp(in->pcm, &avail, &ts)) {
        *frames = in->read + avail;
        *time = ts.tv_sec * 1000000000LL + ts.tv_nsec;
        ret = 0;
    }
    pthread_mutex_unlock(&in->lock);
    return ret;
}

static int in_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return 0;
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    return 0;
}

static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys)
{
    return strdup("");
}

static int adev_init_check(const struct audio_hw_device *dev)
{
    return 0;
}

static int adev_set_voice_volume(struct audio_hw_device *dev, float volume)
{
    return -ENOSYS;
}

static int adev_set_master_volume(struct audio_hw_device *dev, float volume)
{
    return -ENOSYS;
}

static int adev_get_master_volume(struct audio_hw_device *dev, float *volume)
{
    return -ENOSYS;
}

static int adev_set_master_mute(struct audio_hw_device *dev, bool muted)
{
    return -ENOSYS;
}

static int adev_get_master_mute(struct audio_hw_device *dev, bool *muted)
{
    return -ENOSYS;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    adev->mic_mute = state;
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    *state = adev->mic_mute;
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static bool input_config_supported(const struct audio_config *config)
{
    if (config->format != AUDIO_FORMAT_PCM_16_BIT)
        return false;
    if (config->sample_rate == SCO_RATE)
        return config->channel_mask == AUDIO_CHANNEL_IN_MONO;
    return config->sample_rate == RATE && (config->channel_mask == AUDIO_CHANNEL_IN_MONO ||
                                           config->channel_mask == AUDIO_CHANNEL_IN_STEREO);
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev,
                                         const struct audio_config *config)
{
    if (!input_config_supported(config))
        return 0;
    return (config->sample_rate == SCO_RATE ? SCO_PERIOD_FRAMES : IN_PERIOD_FRAMES) *
           audio_channel_count_from_in_mask(config->channel_mask) * sizeof(int16_t);
}

static int adev_open_input_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                  audio_devices_t devices, struct audio_config *config,
                                  struct audio_stream_in **stream_in,
                                  audio_input_flags_t flags, const char *address,
                                  audio_source_t source)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;
    bool sco = (devices & ~AUDIO_DEVICE_BIT_IN) &
               (AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET & ~AUDIO_DEVICE_BIT_IN);
    struct vita_stream_in *in;
    bool *open;

    if (!sco && !adev->has_codec)
        return -ENODEV;

    if (!input_config_supported(config) || sco != (config->sample_rate == SCO_RATE)) {
        config->sample_rate = sco ? SCO_RATE : RATE;
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        return -EINVAL;
    }

    open = sco ? &adev->sco_input_open : &adev->input_open;
    pthread_mutex_lock(&adev->lock);
    if (*open) {
        pthread_mutex_unlock(&adev->lock);
        return -EBUSY;
    }
    *open = true;
    pthread_mutex_unlock(&adev->lock);

    in = calloc(1, sizeof(*in));
    if (!in) {
        pthread_mutex_lock(&adev->lock);
        *open = false;
        pthread_mutex_unlock(&adev->lock);
        return -ENOMEM;
    }
    in->sco = sco;
    in->sco_fd = -1;
    in->channel = in_channel(devices);
    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;
    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    in->stream.get_capture_position = in_get_capture_position;
    in->adev = adev;
    in->channel_mask = config->channel_mask;
    pthread_mutex_init(&in->lock, NULL);
    *stream_in = &in->stream;
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev, struct audio_stream_in *stream)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)dev;
    struct vita_stream_in *in = (struct vita_stream_in *)stream;

    bool sco = in->sco;

    pthread_mutex_lock(&in->lock);
    do_in_standby(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);

    pthread_mutex_lock(&adev->lock);
    if (sco)
        adev->sco_input_open = false;
    else
        adev->input_open = false;
    pthread_mutex_unlock(&adev->lock);
}

static int adev_dump(const audio_hw_device_t *device, int fd)
{
    return 0;
}

static int adev_close(hw_device_t *device)
{
    struct vita_audio_device *adev = (struct vita_audio_device *)device;

    hdmi_stop(adev);
    mixer_close(adev->mixer);
    if (adev->sco_fd >= 0)
        close(adev->sco_fd);
    pthread_mutex_destroy(&adev->lock);
    free(adev);
    return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    struct vita_audio_device *adev;
    int ret;

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE))
        return -EINVAL;

    adev = calloc(1, sizeof(*adev));
    if (!adev)
        return -ENOMEM;
    adev->mixer = mixer_open(CARD);
    if (!adev->mixer) {
        ALOGE("no mixer on card %d", CARD);
        free(adev);
        return -ENODEV;
    }
    adev->has_codec = mixer_get_ctl_by_name(adev->mixer, "Speaker Switch") != NULL;
    ret = 0;
    if (adev->has_codec) {
        ret = set_ctl(adev->mixer, "Speaker Volume", SPEAKER_VOLUME);
        if (!ret)
            ret = set_ctl(adev->mixer, "Headphone Volume", HEADPHONE_VOLUME);
        /* The built-in microphone's path; DAPM powers it while a capture runs */
        if (!ret)
            ret = set_ctl(adev->mixer, "INPGAL IN1L Switch", 1);
        if (!ret)
            ret = set_ctl(adev->mixer, "MIXINL PGA Switch", 1);
        if (!ret)
            ret = set_ctl(adev->mixer, "Capture Volume", MIC_PGA_VOLUME);
        if (!ret)
            ret = set_ctl(adev->mixer, "Capture Switch", 1);
        if (!ret)
            ret = set_ctl(adev->mixer, "MIXINL PGA Volume", MIC_MIXIN_VOLUME);
        /* A wired headset's microphone, the same gains on the right (SceCodec's mode 1) */
        if (!ret)
            ret = set_ctl(adev->mixer, "INPGAR IN1R Switch", 1);
        if (!ret)
            ret = set_ctl(adev->mixer, "MIXINR PGA Switch", 1);
        if (!ret)
            ret = set_ctl(adev->mixer, "MIXINR PGA Volume", MIC_MIXIN_VOLUME);
    } else {
        ALOGI("no WM8962 codec on card %d; using HDMI SPDIF output only", CARD);
    }
    if (ret) {
        mixer_close(adev->mixer);
        free(adev);
        return ret;
    }
    pthread_mutex_init(&adev->lock, NULL);
    adev->sco_fd = -1;
    ret = hdmi_start(adev);
    if (ret) {
        hdmi_stop(adev);
        mixer_close(adev->mixer);
        pthread_mutex_destroy(&adev->lock);
        free(adev);
        return ret;
    }

    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->device.common.module = (struct hw_module_t *)module;
    adev->device.common.close = adev_close;
    adev->device.init_check = adev_init_check;
    adev->device.set_voice_volume = adev_set_voice_volume;
    adev->device.set_master_volume = adev_set_master_volume;
    adev->device.get_master_volume = adev_get_master_volume;
    adev->device.set_master_mute = adev_set_master_mute;
    adev->device.get_master_mute = adev_get_master_mute;
    adev->device.set_mode = adev_set_mode;
    adev->device.set_mic_mute = adev_set_mic_mute;
    adev->device.get_mic_mute = adev_get_mic_mute;
    adev->device.set_parameters = adev_set_parameters;
    adev->device.get_parameters = adev_get_parameters;
    adev->device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->device.open_output_stream = adev_open_output_stream;
    adev->device.close_output_stream = adev_close_output_stream;
    adev->device.open_input_stream = adev_open_input_stream;
    adev->device.close_input_stream = adev_close_input_stream;
    adev->device.dump = adev_dump;

    *device = &adev->device.common;
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita audio HAL",
        .author = "The LineageOS Vita port",
        .methods = &hal_module_methods,
    },
};
