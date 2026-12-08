/*
 * hwcomposer.vita - HWC2 for the PlayStation Vita display
 *
 * Every layer is composed by SurfaceFlinger with GLES (Mesa's psp2sgx on the
 * SGX543MP4) into the client target, which the kernel's vita-display driver
 * (KMS) puts on the OLED or LCD head. The client target itself is scanned
 * out: its dma-buf (a CDRAM object of psp2sgx, physically contiguous) is
 * imported into the display driver once, so nothing is copied. A frame is one
 * nonblocking atomic commit, as Sony's display queue: the composition's fence
 * goes in as the plane's IN_FENCE_FD (the display waits for the GPU, not the
 * CPU) and presentDisplay returns at once with the commit's OUT_FENCE_PTR as
 * the present fence, which SurfaceFlinger frees the target before it with.
 * VSYNC is the DSI's frame interrupt through DRM_IOCTL_WAIT_VBLANK, a timer at
 * the panel's 59.94 Hz (16683350 ns, the DSI frame period) while the head is
 * off. Blanking turns the head off (display off, sleep in, link down) with
 * SETCRTC.
 *
 * The module is HWC2: HWC2On1Adapter takes an HWC1 retire fence for the
 * present fence of the frame after it, so with a fence that signals when its
 * own frame reaches the screen the framebuffer target still being scanned out
 * was released, and SurfaceFlinger composed the next frame into it (tiles of
 * two frames on screen, DevKit tbk41).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "hwcomposer.vita"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer2.h>
#include <log/log.h>
#include <sync/sync.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include <unordered_map>

#include "vita_handle.h"

#define VITA_VSYNC_PERIOD_NS 16683350LL
#define VITA_DISPLAY 1          /* the one display's hwc2_display_t */
#define VITA_CONFIG 1           /* its one configuration */
#define VITA_KMS_DRIVER "vita-display"
/* a plane's "type" property: Overlay 0, Primary 1, Cursor 2 (the kernel's drm_plane_type) */
#define VITA_PLANE_TYPE_PRIMARY 1

struct vita_kms_buffer {
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint8_t *map;
};

/* A framebuffer target imported for scanout: FramebufferSurface has two or three */
struct vita_kms_target {
    uint32_t gem, fb_id;
};

struct vita_kms {
    int fd;
    uint32_t crtc_id, connector_id;
    struct drm_mode_modeinfo mode;
    struct vita_kms_buffer buf[2];     /* the screen until SurfaceFlinger's first frame */
    int front;
    struct vita_kms_target targets[4];
    unsigned int ntargets;
    uint32_t front_fb;          /* the framebuffer on screen, or queued to be */
    uint32_t plane_id;          /* the CRTC's primary plane */
    uint32_t prop_fb_id, prop_in_fence, prop_out_fence;
    int last_present;           /* the last commit's out fence, or -1 */
    bool crtc_on;
};

struct vita_hwc_context {
    hwc2_device_t device;

    const gralloc_module_t *gralloc;

    struct vita_kms kms;

    uint32_t width, height, stride;
    uint32_t xdpi, ydpi;

    pthread_t vsync_thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool vsync_enabled;
    bool blanked;
    bool quit;

    /* under lock */
    HWC2_PFN_VSYNC vsync_cb;
    hwc2_callback_data_t vsync_data;

    /* the composer's calls: the layers' requested composition types */
    std::unordered_map<hwc2_layer_t, int32_t> layers;
    hwc2_layer_t next_layer;
    buffer_handle_t client_target;
    int client_fence;
    bool validated;
};

/* ---- KMS ---- */

static int kms_ioctl(int fd, unsigned long request, void *arg)
{
    int ret;

    do {
        ret = ioctl(fd, request, arg);
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret ? -errno : 0;
}

/* /dev/dri/cardN of the vita-display driver, or -1 */
static int kms_open_card(void)
{
    for (int i = 0; i < 8; i++) {
        char path[32], name[32] = "";
        struct drm_version version = {};
        int fd;

        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        version.name = name;
        version.name_len = sizeof(name) - 1;
        if (!kms_ioctl(fd, DRM_IOCTL_VERSION, &version) && !strcmp(name, VITA_KMS_DRIVER)) {
            ALOGI("KMS: %s (%s)", path, name);
            return fd;
        }
        close(fd);
    }
    return -1;
}

/*
 * Waits for the last commit's frame to reach the screen, at most @timeout_ms:
 * a nonblocking commit is refused (EBUSY) while the one before is pending.
 * Returns false if it did not.
 */
static bool kms_wait_present(struct vita_kms *kms, int timeout_ms)
{
    if (kms->last_present < 0)
        return true;
    if (sync_wait(kms->last_present, timeout_ms)) {
        ALOGE("KMS: the last frame is not on screen after %d ms: %s", timeout_ms,
              strerror(errno));
        return false;
    }
    close(kms->last_present);
    kms->last_present = -1;
    return true;
}

/* The id of property @name of KMS object @id (@type DRM_MODE_OBJECT_*), or 0 */
static uint32_t kms_prop_id(int fd, uint32_t id, uint32_t type, const char *name)
{
    struct drm_mode_obj_get_properties props = {};
    uint32_t ids[32];
    uint64_t values[32];

    props.obj_id = id;
    props.obj_type = type;
    if (kms_ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) || props.count_props > 32)
        return 0;
    props.props_ptr = (uintptr_t)ids;
    props.prop_values_ptr = (uintptr_t)values;
    if (kms_ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props))
        return 0;
    for (uint32_t i = 0; i < props.count_props; i++) {
        struct drm_mode_get_property prop = {};

        prop.prop_id = ids[i];
        if (!kms_ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) && !strcmp(prop.name, name))
            return ids[i];
    }
    return 0;
}

/* The atomic interface: the CRTC's primary plane and the properties a frame sets */
static int kms_init_atomic(struct vita_kms *kms, int crtc_index)
{
    struct drm_set_client_cap cap = {};
    struct drm_mode_get_plane_res res = {};
    uint32_t planes[8];
    int ret;

    cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    cap.value = 1;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
    if (!ret) {
        cap.capability = DRM_CLIENT_CAP_ATOMIC;
        ret = kms_ioctl(kms->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
    }
    if (ret) {
        ALOGE("KMS: the display driver refuses atomic modesetting: %s", strerror(-ret));
        return ret;
    }
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res);
    if (ret)
        return ret;
    res.count_planes = res.count_planes > 8 ? 8 : res.count_planes;
    res.plane_id_ptr = (uintptr_t)planes;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < res.count_planes && !kms->plane_id; i++) {
        struct drm_mode_get_plane plane = {};
        struct drm_mode_obj_get_properties props = {};
        uint32_t type_id = kms_prop_id(kms->fd, planes[i], DRM_MODE_OBJECT_PLANE, "type");
        uint32_t ids[32];
        uint64_t values[32];

        plane.plane_id = planes[i];
        if (kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETPLANE, &plane) ||
            !(plane.possible_crtcs & (1u << crtc_index)) || !type_id)
            continue;
        props.obj_id = planes[i];
        props.obj_type = DRM_MODE_OBJECT_PLANE;
        props.props_ptr = (uintptr_t)ids;
        props.prop_values_ptr = (uintptr_t)values;
        props.count_props = 32;
        if (kms_ioctl(kms->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props))
            continue;
        for (uint32_t k = 0; k < props.count_props && k < 32; k++)
            if (ids[k] == type_id && values[k] == VITA_PLANE_TYPE_PRIMARY)
                kms->plane_id = planes[i];
    }
    kms->prop_fb_id = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
    kms->prop_in_fence = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE,
                                     "IN_FENCE_FD");
    kms->prop_out_fence = kms_prop_id(kms->fd, kms->crtc_id, DRM_MODE_OBJECT_CRTC,
                                      "OUT_FENCE_PTR");
    if (!kms->plane_id || !kms->prop_fb_id || !kms->prop_in_fence || !kms->prop_out_fence) {
        ALOGE("KMS: no primary plane with FB_ID and IN_FENCE_FD, or no OUT_FENCE_PTR "
              "(plane %u, properties %u %u %u)", kms->plane_id, kms->prop_fb_id,
              kms->prop_in_fence, kms->prop_out_fence);
        return -ENOENT;
    }
    return 0;
}

static int kms_set_crtc(struct vita_kms *kms, bool on)
{
    struct drm_mode_crtc crtc = {};
    int ret;

    crtc.crtc_id = kms->crtc_id;
    if (on) {
        crtc.fb_id = kms->front_fb ? kms->front_fb : kms->buf[kms->front].fb_id;
        crtc.set_connectors_ptr = (uintptr_t)&kms->connector_id;
        crtc.count_connectors = 1;
        crtc.mode = kms->mode;
        crtc.mode_valid = 1;
    }
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
    if (ret)
        ALOGE("KMS: SETCRTC %s failed: %s", on ? "on" : "off", strerror(-ret));
    else
        kms->crtc_on = on;
    return ret;
}

static int kms_create_buffer(struct vita_kms *kms, struct vita_kms_buffer *b)
{
    struct drm_mode_create_dumb create = {};
    struct drm_mode_fb_cmd2 fb = {};
    struct drm_mode_map_dumb map = {};
    int ret;

    create.width = kms->mode.hdisplay;
    create.height = kms->mode.vdisplay;
    create.bpp = 32;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create);
    if (ret)
        return ret;
    b->handle = create.handle;
    b->pitch = create.pitch;
    b->size = create.size;

    /* R,G,B,X in memory: Android's RGBA_8888, the IFTU's format 0x10 */
    fb.width = kms->mode.hdisplay;
    fb.height = kms->mode.vdisplay;
    fb.pixel_format = DRM_FORMAT_XBGR8888;
    fb.handles[0] = b->handle;
    fb.pitches[0] = b->pitch;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_ADDFB2, &fb);
    if (ret)
        return ret;
    b->fb_id = fb.fb_id;

    map.handle = b->handle;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_MAP_DUMB, &map);
    if (ret)
        return ret;
    b->map = (uint8_t *)mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, kms->fd,
                             map.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        return -errno;
    }
    memset(b->map, 0, b->size);
    return 0;
}

static int kms_init(struct vita_hwc_context *ctx)
{
    struct vita_kms *kms = &ctx->kms;
    struct drm_mode_card_res res = {};
    struct drm_mode_get_connector conn = {};
    uint32_t crtcs[4], connectors[4], encoders[4];
    struct drm_mode_modeinfo modes[8];
    int ret;

    kms->fd = kms_open_card();
    if (kms->fd < 0)
        return -ENODEV;

    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
    if (ret || !res.count_crtcs || !res.count_connectors)
        goto fail;
    res.count_crtcs = res.count_crtcs > 4 ? 4 : res.count_crtcs;
    res.count_connectors = res.count_connectors > 4 ? 4 : res.count_connectors;
    res.count_encoders = res.count_encoders > 4 ? 4 : res.count_encoders;
    res.count_fbs = 0;
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.connector_id_ptr = (uintptr_t)connectors;
    res.encoder_id_ptr = (uintptr_t)encoders;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
    if (ret)
        goto fail;
    kms->crtc_id = crtcs[0];
    kms->connector_id = connectors[0];
    kms->last_present = -1;

    conn.connector_id = kms->connector_id;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn);
    if (ret || !conn.count_modes)
        goto fail;
    conn.count_modes = conn.count_modes > 8 ? 8 : conn.count_modes;
    conn.count_props = 0;
    conn.count_encoders = 0;
    conn.modes_ptr = (uintptr_t)modes;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn);
    if (ret)
        goto fail;
    kms->mode = modes[0];
    for (uint32_t i = 0; i < conn.count_modes; i++)
        if (modes[i].type & DRM_MODE_TYPE_PREFERRED)
            kms->mode = modes[i];

    for (int i = 0; i < 2; i++) {
        ret = kms_create_buffer(kms, &kms->buf[i]);
        if (ret) {
            ALOGE("KMS: cannot create a scanout buffer: %s", strerror(-ret));
            goto fail;
        }
    }
    kms->front = 0;
    ret = kms_set_crtc(kms, true);
    if (ret)
        goto fail;
    ret = kms_init_atomic(kms, 0);
    if (ret)
        goto fail;

    ctx->width = kms->mode.hdisplay;
    ctx->height = kms->mode.vdisplay;
    ctx->stride = kms->buf[0].pitch;
    if (conn.mm_width && conn.mm_height) {
        ctx->xdpi = ctx->width * 254 / (conn.mm_width * 10);
        ctx->ydpi = ctx->height * 254 / (conn.mm_height * 10);
    } else {
        ctx->xdpi = ctx->ydpi = property_get_int32("ro.sf.lcd_density", 240);
    }
    ALOGI("KMS: %ux%u@%u, stride %u, %u dpi, CRTC %u connector %u", ctx->width, ctx->height,
          kms->mode.vrefresh, ctx->stride, ctx->xdpi, kms->crtc_id, kms->connector_id);
    return 0;

fail:
    ALOGE("KMS: setup failed (%d)", ret);
    for (int i = 0; i < 2; i++)
        if (kms->buf[i].map)
            munmap(kms->buf[i].map, kms->buf[i].size);
    close(kms->fd);
    memset(kms, 0, sizeof(*kms));
    kms->fd = -1;
    return ret ? ret : -ENODEV;
}

/* The display driver's framebuffer for framebuffer target @vh, imported on first use */
static uint32_t kms_target_fb(struct vita_hwc_context *ctx, const struct vita_handle *vh)
{
    struct vita_kms *kms = &ctx->kms;
    struct drm_prime_handle prime = {};
    struct drm_mode_fb_cmd2 fb = {};
    int ret;

    prime.fd = vh->fd;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
    if (ret) {
        ALOGE("KMS: cannot import the framebuffer target (not in CDRAM?): %s", strerror(-ret));
        return 0;
    }
    for (unsigned int i = 0; i < kms->ntargets; i++)
        if (kms->targets[i].gem == prime.handle)
            return kms->targets[i].fb_id;
    if (kms->ntargets == sizeof(kms->targets) / sizeof(kms->targets[0])) {
        ALOGE("KMS: more than %u framebuffer targets", kms->ntargets);
        return 0;
    }

    /* R,G,B,A in memory: the IFTU's format 0x10 with the alpha ignored */
    fb.width = ctx->width;
    fb.height = ctx->height;
    fb.pixel_format = DRM_FORMAT_XBGR8888;
    fb.handles[0] = prime.handle;
    fb.pitches[0] = vh->stride * 4;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_ADDFB2, &fb);
    if (ret) {
        ALOGE("KMS: ADDFB2 of a %dx%d target, pitch %u: %s", vh->width, vh->height,
              fb.pitches[0], strerror(-ret));
        return 0;
    }
    kms->targets[kms->ntargets].gem = prime.handle;
    kms->targets[kms->ntargets].fb_id = fb.fb_id;
    kms->ntargets++;
    ALOGI("KMS: scanning out framebuffer target %u (fb %u)", kms->ntargets, fb.fb_id);
    return fb.fb_id;
}

/*
 * One frame: a nonblocking commit of the target, shown once @acquire_fence
 * (the composition's, or -1) has signalled. Returns the commit's out fence,
 * signalled when the frame is on screen, or -1 if nothing was committed.
 */
static int kms_present(struct vita_hwc_context *ctx, const struct vita_handle *vh,
                       int acquire_fence)
{
    struct vita_kms *kms = &ctx->kms;
    struct drm_mode_atomic atomic = {};
    uint32_t fb_id = kms_target_fb(ctx, vh);
    uint32_t objs[2] = { kms->plane_id, kms->crtc_id };
    uint32_t count_props[2] = { acquire_fence >= 0 ? 2u : 1u, 1 };
    uint32_t props[3];
    uint64_t values[3];
    int32_t out_fence = -1;
    unsigned int n = 0;
    int ret;

    if (!fb_id || !kms_wait_present(kms, 100))
        return -1;
    props[n] = kms->prop_fb_id;
    values[n++] = fb_id;
    if (acquire_fence >= 0) {
        props[n] = kms->prop_in_fence;
        values[n++] = (uint64_t)acquire_fence;
    }
    props[n] = kms->prop_out_fence;
    values[n++] = (uintptr_t)&out_fence;
    atomic.flags = DRM_MODE_ATOMIC_NONBLOCK;
    atomic.count_objs = 2;
    atomic.objs_ptr = (uintptr_t)objs;
    atomic.count_props_ptr = (uintptr_t)count_props;
    atomic.props_ptr = (uintptr_t)props;
    atomic.prop_values_ptr = (uintptr_t)values;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_ATOMIC, &atomic);
    if (ret) {
        ALOGE("KMS: the frame's commit failed: %s", strerror(-ret));
        return -1;
    }
    kms->front_fb = fb_id;
    kms->last_present = dup(out_fence);
    return out_fence;
}

/* ---- HWC2 ---- */

static struct vita_hwc_context *hwc_ctx(hwc2_device_t *dev)
{
    return (struct vita_hwc_context *)dev;
}

static void vsync_report(struct vita_hwc_context *ctx, int64_t ts)
{
    pthread_mutex_lock(&ctx->lock);
    HWC2_PFN_VSYNC cb = ctx->vsync_cb;
    hwc2_callback_data_t data = ctx->vsync_data;
    pthread_mutex_unlock(&ctx->lock);
    if (cb)
        cb(data, VITA_DISPLAY, ts);
}

static void *vsync_loop(void *arg)
{
    struct vita_hwc_context *ctx = (struct vita_hwc_context *)arg;
    struct timespec next;

    clock_gettime(CLOCK_MONOTONIC, &next);

    for (;;) {
        pthread_mutex_lock(&ctx->lock);
        while (!ctx->quit && (!ctx->vsync_enabled || ctx->blanked))
            pthread_cond_wait(&ctx->cond, &ctx->lock);
        bool quit = ctx->quit;
        pthread_mutex_unlock(&ctx->lock);
        if (quit)
            break;

        {
            union drm_wait_vblank vbl = {};

            vbl.request.type = _DRM_VBLANK_RELATIVE;
            vbl.request.sequence = 1;
            if (!kms_ioctl(ctx->kms.fd, DRM_IOCTL_WAIT_VBLANK, &vbl)) {
                vsync_report(ctx, vbl.reply.tval_sec * 1000000000LL +
                                  vbl.reply.tval_usec * 1000LL);
                continue;
            }
            /* the head is off: the timer for this period */
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t now_ns = now.tv_sec * 1000000000LL + now.tv_nsec;
        int64_t next_ns = next.tv_sec * 1000000000LL + next.tv_nsec;

        /* Re-phase after an idle period */
        if (next_ns <= now_ns - VITA_VSYNC_PERIOD_NS)
            next_ns = now_ns + VITA_VSYNC_PERIOD_NS;
        else
            next_ns += VITA_VSYNC_PERIOD_NS;
        next.tv_sec = next_ns / 1000000000LL;
        next.tv_nsec = next_ns % 1000000000LL;

        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
            ;

        vsync_report(ctx, next_ns);
    }

    return NULL;
}


static void hwc2_get_capabilities(hwc2_device_t * /*dev*/, uint32_t *outCount,
                                  int32_t * /*outCapabilities*/)
{
    *outCount = 0;
}

static int32_t hwc2_register_callback(hwc2_device_t *dev, int32_t descriptor,
                                      hwc2_callback_data_t data, hwc2_function_pointer_t pointer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    switch (descriptor) {
    case HWC2_CALLBACK_HOTPLUG:
        /* the display is there from the start: reported on registration */
        if (pointer)
            ((HWC2_PFN_HOTPLUG)pointer)(data, VITA_DISPLAY, HWC2_CONNECTION_CONNECTED);
        return HWC2_ERROR_NONE;
    case HWC2_CALLBACK_REFRESH:
        return HWC2_ERROR_NONE;
    case HWC2_CALLBACK_VSYNC:
        pthread_mutex_lock(&ctx->lock);
        ctx->vsync_cb = (HWC2_PFN_VSYNC)pointer;
        ctx->vsync_data = data;
        pthread_mutex_unlock(&ctx->lock);
        return HWC2_ERROR_NONE;
    default:
        return HWC2_ERROR_BAD_PARAMETER;
    }
}

static int32_t hwc2_create_virtual_display(hwc2_device_t * /*dev*/, uint32_t, uint32_t,
                                           int32_t *, hwc2_display_t *)
{
    return HWC2_ERROR_NO_RESOURCES;
}

static int32_t hwc2_destroy_virtual_display(hwc2_device_t * /*dev*/, hwc2_display_t)
{
    return HWC2_ERROR_BAD_DISPLAY;
}

static uint32_t hwc2_get_max_virtual_display_count(hwc2_device_t * /*dev*/)
{
    return 0;
}

static void hwc2_dump(hwc2_device_t *dev, uint32_t *outSize, char *outBuffer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    char text[256];
    int len = snprintf(text, sizeof(text),
                       "hwcomposer.vita: %ux%u, KMS (atomic), %zu layers, %s, vsync %s\n",
                       ctx->width, ctx->height, ctx->layers.size(), ctx->blanked ? "off" : "on",
                       ctx->vsync_enabled ? "on" : "off");

    if (!outBuffer) {
        *outSize = (uint32_t)len;
        return;
    }
    if (*outSize > (uint32_t)len)
        *outSize = (uint32_t)len;
    memcpy(outBuffer, text, *outSize);
}

#define CHECK_DISPLAY(d) \
    do { \
        if ((d) != VITA_DISPLAY) \
            return HWC2_ERROR_BAD_DISPLAY; \
    } while (0)

#define CHECK_LAYER(ctx, l) \
    do { \
        if (!(ctx)->layers.count(l)) \
            return HWC2_ERROR_BAD_LAYER; \
    } while (0)

static int32_t hwc2_accept_display_changes(hwc2_device_t *dev, hwc2_display_t display)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    for (auto &l : ctx->layers)
        l.second = HWC2_COMPOSITION_CLIENT;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_create_layer(hwc2_device_t *dev, hwc2_display_t display,
                                 hwc2_layer_t *outLayer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    *outLayer = ++ctx->next_layer;
    ctx->layers[*outLayer] = HWC2_COMPOSITION_CLIENT;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_destroy_layer(hwc2_device_t *dev, hwc2_display_t display, hwc2_layer_t layer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    return ctx->layers.erase(layer) ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_LAYER;
}

static int32_t hwc2_get_active_config(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                      hwc2_config_t *outConfig)
{
    CHECK_DISPLAY(display);
    *outConfig = VITA_CONFIG;
    return HWC2_ERROR_NONE;
}

/* Every layer the composer asked for otherwise becomes a client layer */
static int32_t hwc2_get_changed_composition_types(hwc2_device_t *dev, hwc2_display_t display,
                                                  uint32_t *outNumElements,
                                                  hwc2_layer_t *outLayers, int32_t *outTypes)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    uint32_t n = 0;

    CHECK_DISPLAY(display);
    for (const auto &l : ctx->layers) {
        if (l.second == HWC2_COMPOSITION_CLIENT)
            continue;
        if (outLayers && outTypes) {
            if (n == *outNumElements)
                break;
            outLayers[n] = l.first;
            outTypes[n] = HWC2_COMPOSITION_CLIENT;
        }
        n++;
    }
    *outNumElements = n;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_client_target_support(hwc2_device_t *dev, hwc2_display_t display,
                                              uint32_t width, uint32_t height, int32_t format,
                                              int32_t dataspace)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    if (width == ctx->width && height == ctx->height && format == HAL_PIXEL_FORMAT_RGBA_8888 &&
        (dataspace == HAL_DATASPACE_UNKNOWN || dataspace == HAL_DATASPACE_SRGB))
        return HWC2_ERROR_NONE;
    return HWC2_ERROR_UNSUPPORTED;
}

static int32_t hwc2_get_color_modes(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                    uint32_t *outNumModes, int32_t *outModes)
{
    CHECK_DISPLAY(display);
    if (outModes && *outNumModes)
        outModes[0] = HAL_COLOR_MODE_NATIVE;
    *outNumModes = 1;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_display_attribute(hwc2_device_t *dev, hwc2_display_t display,
                                          hwc2_config_t config, int32_t attribute,
                                          int32_t *outValue)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    if (config != VITA_CONFIG)
        return HWC2_ERROR_BAD_CONFIG;
    switch (attribute) {
    case HWC2_ATTRIBUTE_WIDTH:
        *outValue = (int32_t)ctx->width;
        break;
    case HWC2_ATTRIBUTE_HEIGHT:
        *outValue = (int32_t)ctx->height;
        break;
    case HWC2_ATTRIBUTE_VSYNC_PERIOD:
        *outValue = (int32_t)VITA_VSYNC_PERIOD_NS;
        break;
    case HWC2_ATTRIBUTE_DPI_X:  /* dots per thousand inches */
        *outValue = (int32_t)ctx->xdpi * 1000;
        break;
    case HWC2_ATTRIBUTE_DPI_Y:
        *outValue = (int32_t)ctx->ydpi * 1000;
        break;
    default:
        *outValue = -1;
        break;
    }
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_display_configs(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                        uint32_t *outNumConfigs, hwc2_config_t *outConfigs)
{
    CHECK_DISPLAY(display);
    if (outConfigs && *outNumConfigs)
        outConfigs[0] = VITA_CONFIG;
    *outNumConfigs = 1;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_display_name(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                     uint32_t *outSize, char *outName)
{
    static const char name[] = "PlayStation Vita display";

    CHECK_DISPLAY(display);
    if (!outName) {
        *outSize = sizeof(name) - 1;
        return HWC2_ERROR_NONE;
    }
    if (*outSize > sizeof(name) - 1)
        *outSize = sizeof(name) - 1;
    memcpy(outName, name, *outSize);
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_display_requests(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                         int32_t *outDisplayRequests, uint32_t *outNumElements,
                                         hwc2_layer_t * /*outLayers*/,
                                         int32_t * /*outLayerRequests*/)
{
    CHECK_DISPLAY(display);
    *outDisplayRequests = 0;
    *outNumElements = 0;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_display_type(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                     int32_t *outType)
{
    CHECK_DISPLAY(display);
    *outType = HWC2_DISPLAY_TYPE_PHYSICAL;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_doze_support(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                     int32_t *outSupport)
{
    CHECK_DISPLAY(display);
    *outSupport = 0;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_hdr_capabilities(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                         uint32_t *outNumTypes, int32_t * /*outTypes*/,
                                         float * /*outMaxLuminance*/,
                                         float * /*outMaxAverageLuminance*/,
                                         float * /*outMinLuminance*/)
{
    CHECK_DISPLAY(display);
    *outNumTypes = 0;
    return HWC2_ERROR_NONE;
}

/* Client layers only: SurfaceFlinger releases them behind its composition */
static int32_t hwc2_get_release_fences(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                       uint32_t *outNumElements, hwc2_layer_t * /*outLayers*/,
                                       int32_t * /*outFences*/)
{
    CHECK_DISPLAY(display);
    *outNumElements = 0;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_present_display(hwc2_device_t *dev, hwc2_display_t display,
                                    int32_t *outPresentFence)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    buffer_handle_t target = ctx->client_target;
    int fence = ctx->client_fence;

    CHECK_DISPLAY(display);
    if (!ctx->validated)
        return HWC2_ERROR_NOT_VALIDATED;
    ctx->validated = false;
    ctx->client_fence = -1;
    *outPresentFence = -1;

    if (target && !ctx->blanked) {
        const struct vita_handle *vh = vita_handle(target);

        /* the display waits for the composition; the kernel keeps its own
         * reference to the fence */
        if (!vh)
            ALOGE("the client target is not a gralloc.vita buffer");
        else
            *outPresentFence = kms_present(ctx, vh, fence);
    }
    if (fence >= 0)
        close(fence);
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_set_active_config(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                      hwc2_config_t config)
{
    CHECK_DISPLAY(display);
    return config == VITA_CONFIG ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_CONFIG;
}

static int32_t hwc2_set_client_target(hwc2_device_t *dev, hwc2_display_t display,
                                      buffer_handle_t target, int32_t acquireFence,
                                      int32_t /*dataspace*/, hwc_region_t /*damage*/)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    if (display != VITA_DISPLAY) {
        if (acquireFence >= 0)
            close(acquireFence);
        return HWC2_ERROR_BAD_DISPLAY;
    }
    if (ctx->client_fence >= 0)
        close(ctx->client_fence);
    ctx->client_target = target;
    ctx->client_fence = acquireFence;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_set_color_mode(hwc2_device_t * /*dev*/, hwc2_display_t display, int32_t mode)
{
    CHECK_DISPLAY(display);
    return mode == HAL_COLOR_MODE_NATIVE ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}

/* SurfaceFlinger applies it while composing: every layer is a client layer */
static int32_t hwc2_set_color_transform(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                        const float * /*matrix*/, int32_t /*hint*/)
{
    CHECK_DISPLAY(display);
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_set_output_buffer(hwc2_device_t * /*dev*/, hwc2_display_t /*display*/,
                                      buffer_handle_t /*buffer*/, int32_t releaseFence)
{
    if (releaseFence >= 0)
        close(releaseFence);
    return HWC2_ERROR_UNSUPPORTED;
}

static int32_t hwc2_set_power_mode(hwc2_device_t *dev, hwc2_display_t display, int32_t mode)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    bool blank;

    CHECK_DISPLAY(display);
    if (mode == HWC2_POWER_MODE_OFF)
        blank = true;
    else if (mode == HWC2_POWER_MODE_ON)
        blank = false;
    else
        return HWC2_ERROR_UNSUPPORTED;      /* no doze (getDozeSupport) */

    pthread_mutex_lock(&ctx->lock);
    ctx->blanked = blank;
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);

    /* off: display off, sleep in, the head down; on: the whole bring-up */
    kms_wait_present(&ctx->kms, 100);
    if (ctx->kms.crtc_on == !blank)
        return HWC2_ERROR_NONE;
    return kms_set_crtc(&ctx->kms, !blank) ? HWC2_ERROR_NO_RESOURCES : HWC2_ERROR_NONE;
}

static int32_t hwc2_set_vsync_enabled(hwc2_device_t *dev, hwc2_display_t display, int32_t enabled)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    if (enabled != HWC2_VSYNC_ENABLE && enabled != HWC2_VSYNC_DISABLE)
        return HWC2_ERROR_BAD_PARAMETER;
    pthread_mutex_lock(&ctx->lock);
    ctx->vsync_enabled = enabled == HWC2_VSYNC_ENABLE;
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_validate_display(hwc2_device_t *dev, hwc2_display_t display,
                                     uint32_t *outNumTypes, uint32_t *outNumRequests)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    uint32_t changes = 0;

    CHECK_DISPLAY(display);
    for (const auto &l : ctx->layers)
        if (l.second != HWC2_COMPOSITION_CLIENT)
            changes++;
    *outNumTypes = changes;
    *outNumRequests = 0;
    ctx->validated = true;
    return changes ? HWC2_ERROR_HAS_CHANGES : HWC2_ERROR_NONE;
}

/* No cursor layers: validateDisplay makes every layer a client layer */
static int32_t hwc2_set_cursor_position(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                        hwc2_layer_t /*layer*/, int32_t, int32_t)
{
    CHECK_DISPLAY(display);
    return HWC2_ERROR_BAD_LAYER;
}

static int32_t hwc2_set_layer_buffer(hwc2_device_t *dev, hwc2_display_t display,
                                     hwc2_layer_t layer, buffer_handle_t /*buffer*/,
                                     int32_t acquireFence)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    /* a client layer's buffer is SurfaceFlinger's to compose */
    if (acquireFence >= 0)
        close(acquireFence);
    CHECK_DISPLAY(display);
    CHECK_LAYER(ctx, layer);
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_set_layer_composition_type(hwc2_device_t *dev, hwc2_display_t display,
                                               hwc2_layer_t layer, int32_t type)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    CHECK_LAYER(ctx, layer);
    ctx->layers[layer] = type;
    return HWC2_ERROR_NONE;
}

/* The layer state a client composition does not need */
#define LAYER_SETTER(fn, ...) \
    static int32_t fn(hwc2_device_t *dev, hwc2_display_t display, hwc2_layer_t layer, \
                      __VA_ARGS__) \
    { \
        struct vita_hwc_context *ctx = hwc_ctx(dev); \
        CHECK_DISPLAY(display); \
        CHECK_LAYER(ctx, layer); \
        return HWC2_ERROR_NONE; \
    }

LAYER_SETTER(hwc2_set_layer_surface_damage, hwc_region_t)
LAYER_SETTER(hwc2_set_layer_blend_mode, int32_t)
LAYER_SETTER(hwc2_set_layer_color, hwc_color_t)
LAYER_SETTER(hwc2_set_layer_dataspace, int32_t)
LAYER_SETTER(hwc2_set_layer_display_frame, hwc_rect_t)
LAYER_SETTER(hwc2_set_layer_plane_alpha, float)
LAYER_SETTER(hwc2_set_layer_source_crop, hwc_frect_t)
LAYER_SETTER(hwc2_set_layer_transform, int32_t)
LAYER_SETTER(hwc2_set_layer_visible_region, hwc_region_t)
LAYER_SETTER(hwc2_set_layer_z_order, uint32_t)

static hwc2_function_pointer_t hwc2_get_function(hwc2_device_t * /*dev*/, int32_t descriptor)
{
#define FN(d, f) \
    case HWC2_FUNCTION_##d: \
        return (hwc2_function_pointer_t)(f)
    switch (descriptor) {
    FN(ACCEPT_DISPLAY_CHANGES, hwc2_accept_display_changes);
    FN(CREATE_LAYER, hwc2_create_layer);
    FN(CREATE_VIRTUAL_DISPLAY, hwc2_create_virtual_display);
    FN(DESTROY_LAYER, hwc2_destroy_layer);
    FN(DESTROY_VIRTUAL_DISPLAY, hwc2_destroy_virtual_display);
    FN(DUMP, hwc2_dump);
    FN(GET_ACTIVE_CONFIG, hwc2_get_active_config);
    FN(GET_CHANGED_COMPOSITION_TYPES, hwc2_get_changed_composition_types);
    FN(GET_CLIENT_TARGET_SUPPORT, hwc2_get_client_target_support);
    FN(GET_COLOR_MODES, hwc2_get_color_modes);
    FN(GET_DISPLAY_ATTRIBUTE, hwc2_get_display_attribute);
    FN(GET_DISPLAY_CONFIGS, hwc2_get_display_configs);
    FN(GET_DISPLAY_NAME, hwc2_get_display_name);
    FN(GET_DISPLAY_REQUESTS, hwc2_get_display_requests);
    FN(GET_DISPLAY_TYPE, hwc2_get_display_type);
    FN(GET_DOZE_SUPPORT, hwc2_get_doze_support);
    FN(GET_HDR_CAPABILITIES, hwc2_get_hdr_capabilities);
    FN(GET_MAX_VIRTUAL_DISPLAY_COUNT, hwc2_get_max_virtual_display_count);
    FN(GET_RELEASE_FENCES, hwc2_get_release_fences);
    FN(PRESENT_DISPLAY, hwc2_present_display);
    FN(REGISTER_CALLBACK, hwc2_register_callback);
    FN(SET_ACTIVE_CONFIG, hwc2_set_active_config);
    FN(SET_CLIENT_TARGET, hwc2_set_client_target);
    FN(SET_COLOR_MODE, hwc2_set_color_mode);
    FN(SET_COLOR_TRANSFORM, hwc2_set_color_transform);
    FN(SET_CURSOR_POSITION, hwc2_set_cursor_position);
    FN(SET_LAYER_BLEND_MODE, hwc2_set_layer_blend_mode);
    FN(SET_LAYER_BUFFER, hwc2_set_layer_buffer);
    FN(SET_LAYER_COLOR, hwc2_set_layer_color);
    FN(SET_LAYER_COMPOSITION_TYPE, hwc2_set_layer_composition_type);
    FN(SET_LAYER_DATASPACE, hwc2_set_layer_dataspace);
    FN(SET_LAYER_DISPLAY_FRAME, hwc2_set_layer_display_frame);
    FN(SET_LAYER_PLANE_ALPHA, hwc2_set_layer_plane_alpha);
    FN(SET_LAYER_SOURCE_CROP, hwc2_set_layer_source_crop);
    FN(SET_LAYER_SURFACE_DAMAGE, hwc2_set_layer_surface_damage);
    FN(SET_LAYER_TRANSFORM, hwc2_set_layer_transform);
    FN(SET_LAYER_VISIBLE_REGION, hwc2_set_layer_visible_region);
    FN(SET_LAYER_Z_ORDER, hwc2_set_layer_z_order);
    FN(SET_OUTPUT_BUFFER, hwc2_set_output_buffer);
    FN(SET_POWER_MODE, hwc2_set_power_mode);
    FN(SET_VSYNC_ENABLED, hwc2_set_vsync_enabled);
    FN(VALIDATE_DISPLAY, hwc2_validate_display);
    default:
        return NULL;
    }
#undef FN
}

static void hwc_free(struct vita_hwc_context *ctx)
{
    if (ctx->kms.fd >= 0) {
        for (int i = 0; i < 2; i++)
            if (ctx->kms.buf[i].map)
                munmap(ctx->kms.buf[i].map, ctx->kms.buf[i].size);
        if (ctx->kms.last_present >= 0)
            close(ctx->kms.last_present);
        close(ctx->kms.fd);
    }
    if (ctx->client_fence >= 0)
        close(ctx->client_fence);
    delete ctx;
}

static int hwc_device_close(struct hw_device_t *dev)
{
    struct vita_hwc_context *ctx = (struct vita_hwc_context *)dev;

    pthread_mutex_lock(&ctx->lock);
    ctx->quit = true;
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    pthread_join(ctx->vsync_thread, NULL);
    hwc_free(ctx);
    return 0;
}

static int hwc_device_open(const struct hw_module_t *module, const char *name,
                           struct hw_device_t **device)
{
    struct vita_hwc_context *ctx;
    int err;

    if (strcmp(name, HWC_HARDWARE_COMPOSER))
        return -EINVAL;

    ctx = new vita_hwc_context();
    ctx->kms.fd = -1;
    ctx->kms.last_present = -1;
    ctx->client_fence = -1;

    err = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, (const hw_module_t **)&ctx->gralloc);
    if (err) {
        ALOGE("cannot load gralloc: %d", err);
        hwc_free(ctx);
        return err;
    }

    err = kms_init(ctx);
    if (err) {
        hwc_free(ctx);
        return err;
    }

    pthread_mutex_init(&ctx->lock, NULL);
    pthread_cond_init(&ctx->cond, NULL);

    ctx->device.common.tag = HARDWARE_DEVICE_TAG;
    ctx->device.common.version = HWC_DEVICE_API_VERSION_2_0;
    ctx->device.common.module = const_cast<hw_module_t *>(module);
    ctx->device.common.close = hwc_device_close;
    ctx->device.getCapabilities = hwc2_get_capabilities;
    ctx->device.getFunction = hwc2_get_function;

    err = pthread_create(&ctx->vsync_thread, NULL, vsync_loop, ctx);
    if (err) {
        ALOGE("cannot start the vsync thread: %d", err);
        hwc_free(ctx);
        return -err;
    }

    *device = &ctx->device.common;
    return 0;
}

static struct hw_module_methods_t hwc_module_methods = {
    .open = hwc_device_open,
};

hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = HARDWARE_MODULE_API_VERSION(1, 0),
    .hal_api_version = HARDWARE_HAL_API_VERSION,
    .id = HWC_HARDWARE_MODULE_ID,
    .name = "PlayStation Vita hwcomposer (HWC2)",
    .author = "The LineageOS Vita port",
    .methods = &hwc_module_methods,
};
