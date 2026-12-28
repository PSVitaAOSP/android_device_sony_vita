/*
 * hdmi_cec.vita - Android HDMI-CEC HAL over Linux /dev/cec0 (ADV7533)
 *
 * Bridges Linux CEC core ioctls (<linux/cec.h>) to Android's hdmi_cec_device_t
 * for PlayStation TV and DevKit HDMI ports. On handheld models without
 * /dev/cec0, open() returns -ENODEV cleanly so HdmiControlService stays idle.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "hdmi_cec.vita"
#include <log/log.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/cec.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/hdmi_cec.h>

namespace {

constexpr const char *kCecDevPath = "/dev/cec0";
constexpr uint32_t kSonyVendorId = 0x080046;
constexpr int kPortId = 1;

struct VitaCecDevice {
    hdmi_cec_device_t dev;
    int fd;
    int stop_fd;
    pthread_mutex_t lock;
    pthread_t thread;
    bool thread_started;
    bool cec_enabled;
    bool system_control;
    uint16_t phys_addr;
    event_callback_t callback;
    void *callback_arg;
    hdmi_port_info_t port;
};

static VitaCecDevice *to_vita(const hdmi_cec_device_t *d) {
    return reinterpret_cast<VitaCecDevice *>(const_cast<hdmi_cec_device_t *>(d));
}

static uint8_t logical_addr_to_type(cec_logical_address_t addr) {
    switch (addr) {
    case CEC_ADDR_TV:
        return CEC_LOG_ADDR_TYPE_TV;
    case CEC_ADDR_RECORDER_1:
    case CEC_ADDR_RECORDER_2:
    case CEC_ADDR_RECORDER_3:
        return CEC_LOG_ADDR_TYPE_RECORD;
    case CEC_ADDR_TUNER_1:
    case CEC_ADDR_TUNER_2:
    case CEC_ADDR_TUNER_3:
    case CEC_ADDR_TUNER_4:
        return CEC_LOG_ADDR_TYPE_TUNER;
    case CEC_ADDR_PLAYBACK_1:
    case CEC_ADDR_PLAYBACK_2:
    case CEC_ADDR_PLAYBACK_3:
        return CEC_LOG_ADDR_TYPE_PLAYBACK;
    case CEC_ADDR_AUDIO_SYSTEM:
        return CEC_LOG_ADDR_TYPE_AUDIOSYSTEM;
    case CEC_ADDR_FREE_USE:
        return CEC_LOG_ADDR_TYPE_SPECIFIC;
    default:
        return CEC_LOG_ADDR_TYPE_UNREGISTERED;
    }
}

static uint8_t logical_addr_to_primary(cec_logical_address_t addr) {
    switch (addr) {
    case CEC_ADDR_TV:
        return CEC_OP_PRIM_DEVTYPE_TV;
    case CEC_ADDR_RECORDER_1:
    case CEC_ADDR_RECORDER_2:
    case CEC_ADDR_RECORDER_3:
        return CEC_OP_PRIM_DEVTYPE_RECORD;
    case CEC_ADDR_TUNER_1:
    case CEC_ADDR_TUNER_2:
    case CEC_ADDR_TUNER_3:
    case CEC_ADDR_TUNER_4:
        return CEC_OP_PRIM_DEVTYPE_TUNER;
    case CEC_ADDR_AUDIO_SYSTEM:
        return CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM;
    default:
        return CEC_OP_PRIM_DEVTYPE_PLAYBACK;
    }
}

static int cec_add_logical_address(const hdmi_cec_device_t *dev, cec_logical_address_t addr) {
    VitaCecDevice *v = to_vita(dev);
    pthread_mutex_lock(&v->lock);

    struct cec_log_addrs laddrs;
    memset(&laddrs, 0, sizeof(laddrs));
    if (ioctl(v->fd, CEC_ADAP_G_LOG_ADDRS, &laddrs) < 0) {
        int err = -errno;
        pthread_mutex_unlock(&v->lock);
        return err;
    }

    if (laddrs.num_log_addrs >= CEC_MAX_LOG_ADDRS) {
        pthread_mutex_unlock(&v->lock);
        return -EBUSY;
    }

    uint8_t idx = laddrs.num_log_addrs;
    laddrs.cec_version = CEC_OP_CEC_VERSION_1_4;
    laddrs.vendor_id = kSonyVendorId;
    strncpy(laddrs.osd_name, "PlayStation", sizeof(laddrs.osd_name) - 1);
    laddrs.osd_name[sizeof(laddrs.osd_name) - 1] = '\0';
    laddrs.log_addr_type[idx] = logical_addr_to_type(addr);
    laddrs.primary_device_type[idx] = logical_addr_to_primary(addr);
    laddrs.all_device_types[idx] = CEC_OP_ALL_DEVTYPE_PLAYBACK;
    laddrs.flags = CEC_LOG_ADDRS_FL_ALLOW_UNREG_FALLBACK;
    laddrs.num_log_addrs = idx + 1;

    int ret = ioctl(v->fd, CEC_ADAP_S_LOG_ADDRS, &laddrs) < 0 ? -errno : 0;
    pthread_mutex_unlock(&v->lock);
    return ret;
}

static void cec_clear_logical_address(const hdmi_cec_device_t *dev) {
    VitaCecDevice *v = to_vita(dev);
    pthread_mutex_lock(&v->lock);
    struct cec_log_addrs laddrs;
    memset(&laddrs, 0, sizeof(laddrs));
    if (ioctl(v->fd, CEC_ADAP_S_LOG_ADDRS, &laddrs) < 0) {
        ALOGW("CEC_ADAP_S_LOG_ADDRS(clear) failed: %s", strerror(errno));
    }
    pthread_mutex_unlock(&v->lock);
}

static int cec_get_physical_address(const hdmi_cec_device_t *dev, uint16_t *addr) {
    VitaCecDevice *v = to_vita(dev);
    if (!addr) {
        return -EINVAL;
    }
    uint16_t pa = CEC_PHYS_ADDR_INVALID;
    if (ioctl(v->fd, CEC_ADAP_G_PHYS_ADDR, &pa) < 0) {
        return -errno;
    }
    pthread_mutex_lock(&v->lock);
    v->phys_addr = pa;
    v->port.physical_address = pa;
    pthread_mutex_unlock(&v->lock);
    *addr = pa;
    return pa == CEC_PHYS_ADDR_INVALID ? -ENODEV : 0;
}

static int cec_send_message(const hdmi_cec_device_t *dev, const cec_message_t *msg) {
    VitaCecDevice *v = to_vita(dev);
    if (!msg || msg->length > CEC_MESSAGE_BODY_MAX_LENGTH - 1) {
        return HDMI_RESULT_FAIL;
    }

    pthread_mutex_lock(&v->lock);
    bool enabled = v->cec_enabled;
    uint16_t phys_addr = v->phys_addr;
    pthread_mutex_unlock(&v->lock);
    if (!enabled || phys_addr == CEC_PHYS_ADDR_INVALID) {
        return HDMI_RESULT_FAIL;
    }

    struct cec_msg kmsg;
    memset(&kmsg, 0, sizeof(kmsg));
    kmsg.len = static_cast<__u32>(msg->length + 1);
    kmsg.msg[0] = static_cast<__u8>(((msg->initiator & 0x0f) << 4) | (msg->destination & 0x0f));
    if (msg->length > 0) {
        memcpy(&kmsg.msg[1], msg->body, msg->length);
    }

    if (ioctl(v->fd, CEC_TRANSMIT, &kmsg) < 0) {
        if (errno == EBUSY) {
            return HDMI_RESULT_BUSY;
        }
        return HDMI_RESULT_FAIL;
    }

    if (kmsg.tx_status & CEC_TX_STATUS_OK) {
        return HDMI_RESULT_SUCCESS;
    }
    if (kmsg.tx_status & CEC_TX_STATUS_NACK) {
        return HDMI_RESULT_NACK;
    }
    if (kmsg.tx_status & (CEC_TX_STATUS_ARB_LOST | CEC_TX_STATUS_LOW_DRIVE)) {
        return HDMI_RESULT_BUSY;
    }
    return HDMI_RESULT_FAIL;
}

static void *cec_event_loop(void *arg) {
    VitaCecDevice *v = static_cast<VitaCecDevice *>(arg);
    struct pollfd pfds[2];
    pfds[0].fd = v->fd;
    pfds[0].events = POLLIN | POLLPRI;
    pfds[1].fd = v->stop_fd;
    pfds[1].events = POLLIN;

    while (true) {
        int rc = poll(pfds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfds[1].revents & POLLIN) {
            break;
        }

        if (pfds[0].revents & POLLPRI) {
            struct cec_event ev;
            memset(&ev, 0, sizeof(ev));
            if (ioctl(v->fd, CEC_DQEVENT, &ev) == 0 && ev.event == CEC_EVENT_STATE_CHANGE) {
                uint16_t new_pa = ev.state_change.phys_addr;
                event_callback_t cb = nullptr;
                void *cb_arg = nullptr;
                bool changed = false;

                pthread_mutex_lock(&v->lock);
                changed = (new_pa != v->phys_addr);
                v->phys_addr = new_pa;
                v->port.physical_address = new_pa;
                cb = v->callback;
                cb_arg = v->callback_arg;
                pthread_mutex_unlock(&v->lock);

                if (changed && cb) {
                    hdmi_event_t hev;
                    memset(&hev, 0, sizeof(hev));
                    hev.type = HDMI_EVENT_HOT_PLUG;
                    hev.dev = &v->dev;
                    hev.hotplug.connected = (new_pa != CEC_PHYS_ADDR_INVALID)
                                                ? HDMI_CONNECTED
                                                : HDMI_NOT_CONNECTED;
                    hev.hotplug.port_id = kPortId;
                    cb(&hev, cb_arg);
                }
            }
        }

        if (pfds[0].revents & POLLIN) {
            struct cec_msg kmsg;
            memset(&kmsg, 0, sizeof(kmsg));
            if (ioctl(v->fd, CEC_RECEIVE, &kmsg) == 0 && kmsg.len >= 1 &&
                (kmsg.rx_status & CEC_RX_STATUS_OK)) {
                event_callback_t cb = nullptr;
                void *cb_arg = nullptr;
                bool deliver = false;

                pthread_mutex_lock(&v->lock);
                deliver = v->cec_enabled && v->system_control && v->callback != nullptr;
                cb = v->callback;
                cb_arg = v->callback_arg;
                pthread_mutex_unlock(&v->lock);

                if (deliver) {
                    hdmi_event_t hev;
                    memset(&hev, 0, sizeof(hev));
                    hev.type = HDMI_EVENT_CEC_MESSAGE;
                    hev.dev = &v->dev;
                    hev.cec.initiator = static_cast<cec_logical_address_t>((kmsg.msg[0] >> 4) & 0x0f);
                    hev.cec.destination = static_cast<cec_logical_address_t>(kmsg.msg[0] & 0x0f);
                    size_t body_len = kmsg.len > 1 ? static_cast<size_t>(kmsg.len - 1) : 0;
                    if (body_len > CEC_MESSAGE_BODY_MAX_LENGTH) {
                        body_len = CEC_MESSAGE_BODY_MAX_LENGTH;
                    }
                    hev.cec.length = body_len;
                    if (body_len > 0) {
                        memcpy(hev.cec.body, &kmsg.msg[1], body_len);
                    }
                    cb(&hev, cb_arg);
                }
            }
        }
    }
    return nullptr;
}

static void cec_register_event_callback(const hdmi_cec_device_t *dev,
                                        event_callback_t callback, void *arg) {
    VitaCecDevice *v = to_vita(dev);
    pthread_mutex_lock(&v->lock);
    v->callback = callback;
    v->callback_arg = arg;
    if (callback && !v->thread_started) {
        if (pthread_create(&v->thread, nullptr, cec_event_loop, v) == 0) {
            v->thread_started = true;
        } else {
            ALOGE("pthread_create failed: %s", strerror(errno));
        }
    }
    pthread_mutex_unlock(&v->lock);
}

static void cec_get_version(const hdmi_cec_device_t * /*dev*/, int *version) {
    if (version) {
        *version = CEC_OP_CEC_VERSION_1_4;
    }
}

static void cec_get_vendor_id(const hdmi_cec_device_t * /*dev*/, uint32_t *vendor_id) {
    if (vendor_id) {
        *vendor_id = kSonyVendorId;
    }
}

static void cec_get_port_info(const hdmi_cec_device_t *dev,
                              hdmi_port_info_t *list[], int *total) {
    VitaCecDevice *v = to_vita(dev);
    uint16_t pa = CEC_PHYS_ADDR_INVALID;
    if (ioctl(v->fd, CEC_ADAP_G_PHYS_ADDR, &pa) == 0) {
        pthread_mutex_lock(&v->lock);
        v->phys_addr = pa;
        v->port.physical_address = pa;
        pthread_mutex_unlock(&v->lock);
    }
    if (list) {
        *list = &v->port;
    }
    if (total) {
        *total = 1;
    }
}

static void cec_set_option(const hdmi_cec_device_t *dev, int flag, int value) {
    VitaCecDevice *v = to_vita(dev);
    pthread_mutex_lock(&v->lock);
    switch (flag) {
    case HDMI_OPTION_ENABLE_CEC:
        v->cec_enabled = (value != 0);
        break;
    case HDMI_OPTION_SYSTEM_CEC_CONTROL:
        v->system_control = (value != 0);
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&v->lock);
}

static void cec_set_audio_return_channel(const hdmi_cec_device_t * /*dev*/,
                                         int /*port_id*/, int /*flag*/) {
    /* ADV7533 on Vita/PS TV has no ARC receiver */
}

static int cec_is_connected(const hdmi_cec_device_t *dev, int port_id) {
    if (port_id != kPortId) {
        return HDMI_NOT_CONNECTED;
    }
    VitaCecDevice *v = to_vita(dev);
    uint16_t pa = CEC_PHYS_ADDR_INVALID;
    if (ioctl(v->fd, CEC_ADAP_G_PHYS_ADDR, &pa) < 0) {
        return HDMI_NOT_CONNECTED;
    }
    return pa != CEC_PHYS_ADDR_INVALID ? HDMI_CONNECTED : HDMI_NOT_CONNECTED;
}

static int cec_close(hw_device_t *dev) {
    VitaCecDevice *v = reinterpret_cast<VitaCecDevice *>(dev);
    if (!v) {
        return 0;
    }
    if (v->thread_started) {
        uint64_t one = 1;
        ssize_t ignored = write(v->stop_fd, &one, sizeof(one));
        (void)ignored;
        pthread_join(v->thread, nullptr);
        v->thread_started = false;
    }
    if (v->stop_fd >= 0) {
        close(v->stop_fd);
    }
    if (v->fd >= 0) {
        close(v->fd);
    }
    pthread_mutex_destroy(&v->lock);
    free(v);
    return 0;
}

static int cec_open(const hw_module_t *module, const char *name, hw_device_t **device) {
    if (strcmp(name, HDMI_CEC_HARDWARE_INTERFACE) != 0) {
        return -EINVAL;
    }

    int fd = open(kCecDevPath, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGI("no %s (%s); HDMI-CEC unavailable on this model", kCecDevPath, strerror(errno));
        return -ENODEV;
    }

    uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_EXCL_FOLLOWER_PASSTHRU;
    if (ioctl(fd, CEC_S_MODE, &mode) < 0) {
        /* Fallback to shared follower if exclusive passthrough is unavailable */
        mode = CEC_MODE_INITIATOR | CEC_MODE_FOLLOWER;
        if (ioctl(fd, CEC_S_MODE, &mode) < 0) {
            ALOGW("CEC_S_MODE failed: %s", strerror(errno));
        }
    }

    int stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (stop_fd < 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    VitaCecDevice *v = static_cast<VitaCecDevice *>(calloc(1, sizeof(*v)));
    if (!v) {
        close(stop_fd);
        close(fd);
        return -ENOMEM;
    }

    pthread_mutex_init(&v->lock, nullptr);
    v->fd = fd;
    v->stop_fd = stop_fd;
    v->cec_enabled = true;
    v->system_control = true;
    v->phys_addr = CEC_PHYS_ADDR_INVALID;
    (void)ioctl(fd, CEC_ADAP_G_PHYS_ADDR, &v->phys_addr);

    v->port.type = HDMI_OUTPUT;
    v->port.port_id = kPortId;
    v->port.cec_supported = 1;
    v->port.arc_supported = 0;
    v->port.physical_address = v->phys_addr;

    v->dev.common.tag = HARDWARE_DEVICE_TAG;
    v->dev.common.version = HDMI_CEC_DEVICE_API_VERSION_1_0;
    v->dev.common.module = const_cast<hw_module_t *>(module);
    v->dev.common.close = cec_close;

    v->dev.add_logical_address = cec_add_logical_address;
    v->dev.clear_logical_address = cec_clear_logical_address;
    v->dev.get_physical_address = cec_get_physical_address;
    v->dev.send_message = cec_send_message;
    v->dev.register_event_callback = cec_register_event_callback;
    v->dev.get_version = cec_get_version;
    v->dev.get_vendor_id = cec_get_vendor_id;
    v->dev.get_port_info = cec_get_port_info;
    v->dev.set_option = cec_set_option;
    v->dev.set_audio_return_channel = cec_set_audio_return_channel;
    v->dev.is_connected = cec_is_connected;

    *device = &v->dev.common;
    ALOGI("opened %s (phys_addr=0x%04x)", kCecDevPath, v->phys_addr);
    return 0;
}

static hw_module_methods_t kCecMethods = {
    .open = cec_open,
};

}  // namespace

hdmi_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HDMI_CEC_MODULE_API_VERSION_1_0,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HDMI_CEC_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita HDMI-CEC HAL",
        .author = "PlayStation Vita Android",
        .methods = &kCecMethods,
        .dso = nullptr,
        .reserved = {},
    },
};
