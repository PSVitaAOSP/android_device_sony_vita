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
 * One layer that covers the screen opaque, untransformed and in RGB8888 (an
 * immersive app, or Chromium with the system UI hidden) is scanned out
 * directly (HWC2_COMPOSITION_DEVICE): SurfaceFlinger's GLES composition pass
 * is skipped. debug.hwc.vita.device_bypass=0 turns the fast path off at
 * runtime. Its buffer is released behind a sw_sync fence that a worker
 * thread signals once the next commit's out fence has fired: the frame after
 * it has reached the screen, so this one is off it. Fullscreen RGB8888 and
 * scaled YUV420 (I420) layers are scanned out directly on IFTU primary plane A.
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
#include <sys/resource.h>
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

#include <algorithm>
#include <unordered_map>
#include <vector>

#include "vita_handle.h"

#define VITA_VSYNC_PERIOD_NS 16683350LL
#define VITA_DISPLAY 1          /* the one display's hwc2_display_t */
#define VITA_CONFIG 1           /* its one configuration */
#define VITA_KMS_DRIVER "vita-display"
/* a plane's "type" property: Overlay 0, Primary 1, Cursor 2 (the kernel's drm_plane_type) */
#define VITA_PLANE_TYPE_OVERLAY 0
#define VITA_PLANE_TYPE_PRIMARY 1
/* kernel drm_blend.h DRM_MODE_BLEND_* enum values */
#define VITA_DRM_BLEND_PREMULTI   0
#define VITA_DRM_BLEND_COVERAGE   1
#define VITA_DRM_BLEND_PIXEL_NONE 2

struct vita_kms_buffer {
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint8_t *map;
};

struct vita_fb_pair {
    uint32_t xbgr_fb = 0;       /* Plane A (XBGR8888 / YUV420) */
    uint32_t abgr_fb = 0;       /* Plane B (ABGR8888 with alpha) */
    uint64_t last_used = 0;     /* fb_seq of last reference for LRU/idle eviction */
};

struct vita_plane_a {
    uint32_t src_w, src_h;
    int32_t crtc_x, crtc_y;
    uint32_t crtc_w, crtc_h;
};

struct vita_plane_b {
    const struct vita_handle *vh;
    uint32_t fb_id;
    int acquire_fence;
    uint64_t blend_mode;
    uint16_t alpha;
    uint32_t src_w, src_h;
    int32_t crtc_x, crtc_y;
    uint32_t crtc_w, crtc_h;
};

struct vita_kms {
    int fd;
    uint32_t crtc_id, connector_id;
    struct drm_mode_modeinfo mode;
    struct vita_kms_buffer buf[2];     /* the screen until SurfaceFlinger's first frame */
    int front;
    /* dma-bufs imported for scanout, by GEM handle: the framebuffer targets
     * (two or three) and the buffers of DEVICE-composed layers. One map entry
     * per GEM handle because PRIME_FD_TO_HANDLE reuses handles without refcount. */
    std::unordered_map<uint32_t, vita_fb_pair> fbs;
    uint64_t fb_seq;            /* monotonic present counter for FB cache LRU */
    uint32_t front_fb;          /* the framebuffer on Plane A, or queued to be */
    uint32_t plane2_fb;         /* the framebuffer on Plane B, or 0 when blank */
    uint32_t plane_id;          /* the CRTC's primary plane (IFTU Plane A) */
    uint32_t prop_fb_id, prop_src_x, prop_src_y, prop_src_w, prop_src_h;
    uint32_t prop_crtc_x, prop_crtc_y, prop_crtc_w, prop_crtc_h;
    uint32_t prop_in_fence, prop_out_fence;
    uint32_t plane2_id;         /* optional overlay plane (IFTU Plane B), or 0 */
    uint32_t p2_fb, p2_crtc_id, p2_src_x, p2_src_y, p2_src_w, p2_src_h;
    uint32_t p2_crtc_x, p2_crtc_y, p2_crtc_w, p2_crtc_h, p2_in_fence, p2_blend, p2_alpha;
    int last_present;           /* the last commit's out fence, or -1 */
    bool crtc_on;
};

/* One layer's state: what SurfaceFlinger asked for and what a frame sets */
struct vita_layer {
    int32_t requested = HWC2_COMPOSITION_CLIENT;
    int32_t accepted = HWC2_COMPOSITION_CLIENT;
    buffer_handle_t buffer = nullptr;
    int acquire_fence = -1;
    hwc_rect_t display_frame = {0, 0, 0, 0};
    hwc_frect_t source_crop = {0.0f, 0.0f, 0.0f, 0.0f};
    int32_t transform = 0;
    int32_t blend = HWC2_BLEND_MODE_INVALID;
    float plane_alpha = 1.0f;
    int32_t dataspace = HAL_DATASPACE_UNKNOWN;
    uint32_t z_order = 0;
    hwc_color_t color = {0, 0, 0, 0};
    std::vector<hwc_rect_t> visible;   /* copied: SF's rects live only during the call */
    /* SF sets the visible region only for layers it composes this frame: a layer
     * hidden since keeps its old rects, so validate counts updated layers only */
    bool updated = false;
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

    /* the composer's calls: the layers' state and composition types */
    std::unordered_map<hwc2_layer_t, vita_layer> layers;
    hwc2_layer_t next_layer;
    buffer_handle_t client_target;
    int client_fence;
    bool validated;
    bool device_bypass;
    bool overlay_bypass;
    bool hybrid_client;
    bool validated_hybrid;
    bool color_transform;
    const struct vita_handle *validated_vh;
    uint32_t validated_fb;
    const struct vita_handle *validated_vh2;
    uint32_t validated_fb2;

    /* HWC2 release fences for the prior frame's DEVICE layers: dup(out_fence) of
     * the commit that replaced them on screen (hwcomposer2.h: getReleaseFences). */
    int device_release[2];
    int n_device;
    hwc2_layer_t device_layer[2];
    int prev_n_device;
    hwc2_layer_t prev_device_layer[2];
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
    for (uint32_t i = 0; i < res.count_planes; i++) {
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
        for (uint32_t k = 0; k < props.count_props && k < 32; k++) {
            if (ids[k] == type_id && values[k] == VITA_PLANE_TYPE_PRIMARY && !kms->plane_id)
                kms->plane_id = planes[i];
            else if (ids[k] == type_id && values[k] == VITA_PLANE_TYPE_OVERLAY && !kms->plane2_id)
                kms->plane2_id = planes[i];
        }
    }
    kms->prop_fb_id = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
    kms->prop_src_x = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
    kms->prop_src_y = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    kms->prop_src_w = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
    kms->prop_src_h = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
    kms->prop_crtc_x = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    kms->prop_crtc_y = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    kms->prop_crtc_w = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    kms->prop_crtc_h = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
    kms->prop_in_fence = kms_prop_id(kms->fd, kms->plane_id, DRM_MODE_OBJECT_PLANE,
                                     "IN_FENCE_FD");
    kms->prop_out_fence = kms_prop_id(kms->fd, kms->crtc_id, DRM_MODE_OBJECT_CRTC,
                                      "OUT_FENCE_PTR");
    if (!kms->plane_id || !kms->prop_fb_id || !kms->prop_src_w || !kms->prop_src_h ||
        !kms->prop_in_fence || !kms->prop_out_fence) {
        ALOGE("KMS: no primary plane with FB_ID and IN_FENCE_FD, or no OUT_FENCE_PTR "
              "(plane %u, properties %u %u %u)", kms->plane_id, kms->prop_fb_id,
              kms->prop_in_fence, kms->prop_out_fence);
        return -ENOENT;
    }
    if (kms->plane2_id) {
        kms->p2_fb = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
        kms->p2_crtc_id = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        kms->p2_src_x = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
        kms->p2_src_y = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        kms->p2_src_w = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
        kms->p2_src_h = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
        kms->p2_crtc_x = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        kms->p2_crtc_y = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        kms->p2_crtc_w = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        kms->p2_crtc_h = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        kms->p2_in_fence = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE,
                                       "IN_FENCE_FD");
        kms->p2_blend = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE,
                                    "pixel blend mode");
        kms->p2_alpha = kms_prop_id(kms->fd, kms->plane2_id, DRM_MODE_OBJECT_PLANE, "alpha");
        if (!kms->p2_fb || !kms->p2_crtc_id || !kms->p2_src_x || !kms->p2_src_y ||
            !kms->p2_src_w || !kms->p2_src_h || !kms->p2_crtc_x || !kms->p2_crtc_y ||
            !kms->p2_crtc_w || !kms->p2_crtc_h || !kms->p2_in_fence) {
            ALOGW("KMS: overlay plane %u missing required atomic properties; disabling 2-layer bypass",
                  kms->plane2_id);
            kms->plane2_id = 0;
        } else {
            ALOGI("KMS: overlay plane %u ready (blend prop %u)", kms->plane2_id, kms->p2_blend);
        }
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
    else {
        kms->crtc_on = on;
        if (!on)
            kms->plane2_fb = 0;
    }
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

    ret = kms_create_buffer(kms, &kms->buf[0]);
    if (ret) {
        ALOGE("KMS: cannot create a scanout buffer: %s", strerror(-ret));
        goto fail;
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

/*
 * Evict stale imported framebuffers from kms->fbs so dead app swapchains do
 * not pin Vita CDRAM (128 MiB total; each 960x544 RGBA buffer is ~2 MiB).
 * Never evicts anything currently on screen or validated for the pending frame.
 */
static void kms_evict_fbs(struct vita_hwc_context *ctx, uint32_t keep_fb,
                          size_t max_entries, uint64_t max_age)
{
    struct vita_kms *kms = &ctx->kms;
    auto fb_in_use = [&](uint32_t id) -> bool {
        return id && (id == kms->front_fb || id == kms->plane2_fb ||
                      id == ctx->validated_fb || id == ctx->validated_fb2 ||
                      id == keep_fb);
    };
    auto release_entry = [&](std::unordered_map<uint32_t, vita_fb_pair>::iterator it) {
        uint32_t gem = it->first;
        struct drm_gem_close close = {};
        if (it->second.xbgr_fb) {
            uint32_t old_fb = it->second.xbgr_fb;
            kms_ioctl(kms->fd, DRM_IOCTL_MODE_RMFB, &old_fb);
        }
        if (it->second.abgr_fb) {
            uint32_t old_fb = it->second.abgr_fb;
            kms_ioctl(kms->fd, DRM_IOCTL_MODE_RMFB, &old_fb);
        }
        close.handle = gem;
        kms_ioctl(kms->fd, DRM_IOCTL_GEM_CLOSE, &close);
        return kms->fbs.erase(it);
    };

    if (max_age > 0) {
        for (auto it = kms->fbs.begin(); it != kms->fbs.end();) {
            if (!fb_in_use(it->second.xbgr_fb) && !fb_in_use(it->second.abgr_fb) &&
                kms->fb_seq > it->second.last_used &&
                (kms->fb_seq - it->second.last_used) > max_age) {
                it = release_entry(it);
            } else {
                ++it;
            }
        }
    }
    while (kms->fbs.size() > max_entries) {
        auto victim = kms->fbs.end();
        for (auto it = kms->fbs.begin(); it != kms->fbs.end(); ++it) {
            if (fb_in_use(it->second.xbgr_fb) || fb_in_use(it->second.abgr_fb))
                continue;
            if (victim == kms->fbs.end() || it->second.last_used < victim->second.last_used)
                victim = it;
        }
        if (victim == kms->fbs.end())
            break;
        release_entry(victim);
    }
}

/*
 * The display driver's framebuffer for a scanout buffer @vh (a framebuffer
 * target or a DEVICE layer's), imported on first use and cached by GEM handle.
 * Past 10 entries (or after 60 idle presents) the cache evicts oldest unused FBs
 * so closed apps release their CDRAM immediately.
 */
static uint32_t kms_buffer_fb(struct vita_hwc_context *ctx, const struct vita_handle *vh,
                              bool alpha = false)
{
    struct vita_kms *kms = &ctx->kms;
    struct drm_prime_handle prime = {};
    struct drm_mode_fb_cmd2 fb = {};
    int ret;

    prime.fd = vh->fd;
    ret = kms_ioctl(kms->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
    if (ret) {
        ALOGV("KMS: cannot import the scanout buffer (not in CDRAM?): %s", strerror(-ret));
        return 0;
    }
    auto cached = kms->fbs.find(prime.handle);
    bool have_entry = (cached != kms->fbs.end());
    if (have_entry) {
        cached->second.last_used = kms->fb_seq;
        uint32_t existing = alpha ? cached->second.abgr_fb : cached->second.xbgr_fb;
        if (existing)
            return existing;
    }

    if (!alpha && vh->format == HAL_PIXEL_FORMAT_YCbCr_420_888) {
        uint32_t y_stride = vh->stride;
        uint32_t c_stride = y_stride / 2;
        uint32_t cb_off = y_stride * vh->height;
        uint32_t cr_off = cb_off + c_stride * ((vh->height + 1) / 2);

        fb.width = vh->width;
        fb.height = vh->height;
        fb.pixel_format = DRM_FORMAT_YUV420;
        fb.handles[0] = prime.handle;
        fb.handles[1] = prime.handle;
        fb.handles[2] = prime.handle;
        fb.pitches[0] = y_stride;
        fb.pitches[1] = c_stride;
        fb.pitches[2] = c_stride;
        fb.offsets[0] = 0;
        fb.offsets[1] = cb_off;
        fb.offsets[2] = cr_off;
    } else {
        /* R,G,B,A in memory: XBGR8888/ABGR8888 (RGBA/RGBX) or XRGB8888/ARGB8888 (BGRA) */
        bool bgra = (vh->format == HAL_PIXEL_FORMAT_BGRA_8888);
        fb.width = vh->width;
        fb.height = vh->height;
        if (bgra)
            fb.pixel_format = alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
        else
            fb.pixel_format = alpha ? DRM_FORMAT_ABGR8888 : DRM_FORMAT_XBGR8888;
        fb.handles[0] = prime.handle;
        fb.pitches[0] = vh->stride * 4;
    }
    ret = kms_ioctl(kms->fd, DRM_IOCTL_MODE_ADDFB2, &fb);
    if (ret) {
        ALOGE("KMS: ADDFB2 of a %dx%d buffer, pitch %u: %s", vh->width, vh->height,
              fb.pitches[0], strerror(-ret));
        if (!have_entry) {
            struct drm_gem_close close = {};
            close.handle = prime.handle;
            kms_ioctl(kms->fd, DRM_IOCTL_GEM_CLOSE, &close);
        }
        return 0;
    }
    auto &pair = kms->fbs[prime.handle];
    if (alpha)
        pair.abgr_fb = fb.fb_id;
    else
        pair.xbgr_fb = fb.fb_id;
    pair.last_used = kms->fb_seq;
    kms_evict_fbs(ctx, fb.fb_id, 10, 0);
    return fb.fb_id;
}

static void kms_destroy_boot_buffers(struct vita_kms *kms)
{
    for (int i = 0; i < 2; i++) {
        struct vita_kms_buffer *b = &kms->buf[i];
        if (b->map) {
            munmap(b->map, b->size);
            b->map = nullptr;
        }
        if (b->fb_id) {
            kms_ioctl(kms->fd, DRM_IOCTL_MODE_RMFB, &b->fb_id);
            b->fb_id = 0;
        }
        if (b->handle) {
            struct drm_mode_destroy_dumb destroy = {};
            destroy.handle = b->handle;
            kms_ioctl(kms->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
            b->handle = 0;
        }
        b->size = 0;
    }
}

/*
 * One frame: a nonblocking commit of the target, shown once @acquire_fence
 * (the composition's, or -1) has signalled. Returns the commit's out fence,
 * signalled when the frame is on screen, or -1 if nothing was committed.
 */
static int kms_present(struct vita_hwc_context *ctx, const struct vita_handle *vh,
                       int acquire_fence, const struct vita_plane_a *plane_a = nullptr,
                       const struct vita_plane_b *plane_b = nullptr)
{
    struct vita_kms *kms = &ctx->kms;
    struct drm_mode_atomic atomic = {};
    uint32_t fb_id = (ctx->validated_vh == vh && ctx->validated_fb) ?
                     ctx->validated_fb : kms_buffer_fb(ctx, vh, false);
    ctx->validated_vh = nullptr;
    ctx->validated_fb = 0;
    ctx->validated_vh2 = nullptr;
    ctx->validated_fb2 = 0;
    uint32_t objs[3];
    uint32_t count_props[3];
    uint32_t props[32];
    uint64_t values[32];
    int32_t out_fence = -1;
    unsigned int nobjs = 0, n = 0;
    int ret;

    if (!fb_id || !kms_wait_present(kms, 100))
        return -1;
    if (kms->front_fb && (kms->buf[0].handle || kms->buf[1].handle))
        kms_destroy_boot_buffers(kms);

    /* Object 0: Primary plane (Plane A) */
    uint32_t a_sw = (plane_a && plane_a->src_w) ? plane_a->src_w : (uint32_t)vh->width;
    uint32_t a_sh = (plane_a && plane_a->src_h) ? plane_a->src_h : (uint32_t)vh->height;
    int32_t a_cx = plane_a ? plane_a->crtc_x : 0;
    int32_t a_cy = plane_a ? plane_a->crtc_y : 0;
    uint32_t a_cw = (plane_a && plane_a->crtc_w) ? plane_a->crtc_w : ctx->width;
    uint32_t a_ch = (plane_a && plane_a->crtc_h) ? plane_a->crtc_h : ctx->height;
    unsigned int p0_start = n;
    props[n] = kms->prop_fb_id;
    values[n++] = fb_id;
    if (kms->prop_src_x) {
        props[n] = kms->prop_src_x;
        values[n++] = 0;
    }
    if (kms->prop_src_y) {
        props[n] = kms->prop_src_y;
        values[n++] = 0;
    }
    props[n] = kms->prop_src_w;
    values[n++] = (uint64_t)a_sw << 16;
    props[n] = kms->prop_src_h;
    values[n++] = (uint64_t)a_sh << 16;
    if (kms->prop_crtc_x && kms->prop_crtc_y && kms->prop_crtc_w && kms->prop_crtc_h) {
        props[n] = kms->prop_crtc_x;
        values[n++] = (uint64_t)a_cx;
        props[n] = kms->prop_crtc_y;
        values[n++] = (uint64_t)a_cy;
        props[n] = kms->prop_crtc_w;
        values[n++] = (uint64_t)a_cw;
        props[n] = kms->prop_crtc_h;
        values[n++] = (uint64_t)a_ch;
    }
    if (acquire_fence >= 0) {
        props[n] = kms->prop_in_fence;
        values[n++] = (uint64_t)acquire_fence;
    }
    objs[nobjs] = kms->plane_id;
    count_props[nobjs++] = n - p0_start;

    /* Optional Object 1: Overlay plane (Plane B) when active or blanking */
    bool active_b = kms->plane2_id && plane_b && plane_b->fb_id;
    if (active_b) {
        uint32_t b_sw = plane_b->src_w ? plane_b->src_w : (uint32_t)plane_b->vh->width;
        uint32_t b_sh = plane_b->src_h ? plane_b->src_h : (uint32_t)plane_b->vh->height;
        unsigned int p1_start = n;
        props[n] = kms->p2_fb;
        values[n++] = plane_b->fb_id;
        props[n] = kms->p2_crtc_id;
        values[n++] = kms->crtc_id;
        props[n] = kms->p2_src_x;
        values[n++] = 0;
        props[n] = kms->p2_src_y;
        values[n++] = 0;
        props[n] = kms->p2_src_w;
        values[n++] = (uint64_t)b_sw << 16;
        props[n] = kms->p2_src_h;
        values[n++] = (uint64_t)b_sh << 16;
        props[n] = kms->p2_crtc_x;
        values[n++] = (uint64_t)plane_b->crtc_x;
        props[n] = kms->p2_crtc_y;
        values[n++] = (uint64_t)plane_b->crtc_y;
        props[n] = kms->p2_crtc_w;
        values[n++] = plane_b->crtc_w ? plane_b->crtc_w : ctx->width;
        props[n] = kms->p2_crtc_h;
        values[n++] = plane_b->crtc_h ? plane_b->crtc_h : ctx->height;
        if (kms->p2_blend) {
            props[n] = kms->p2_blend;
            values[n++] = plane_b->blend_mode;
        }
        if (kms->p2_alpha) {
            props[n] = kms->p2_alpha;
            values[n++] = (uint64_t)plane_b->alpha;
        }
        if (plane_b->acquire_fence >= 0) {
            props[n] = kms->p2_in_fence;
            values[n++] = (uint64_t)plane_b->acquire_fence;
        }
        objs[nobjs] = kms->plane2_id;
        count_props[nobjs++] = n - p1_start;
    } else if (kms->plane2_id && kms->plane2_fb) {
        unsigned int p1_start = n;
        props[n] = kms->p2_fb;
        values[n++] = 0;
        props[n] = kms->p2_crtc_id;
        values[n++] = 0;
        objs[nobjs] = kms->plane2_id;
        count_props[nobjs++] = n - p1_start;
    }

    /* Final object: CRTC out fence */
    props[n] = kms->prop_out_fence;
    values[n++] = (uintptr_t)&out_fence;
    objs[nobjs] = kms->crtc_id;
    count_props[nobjs++] = 1;

    atomic.flags = DRM_MODE_ATOMIC_NONBLOCK;
    atomic.count_objs = nobjs;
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
    kms->plane2_fb = active_b ? plane_b->fb_id : 0;
    kms->last_present = dup(out_fence);
    kms->fb_seq++;
    if ((kms->fb_seq & 15) == 0 && kms->fbs.size() > 4)
        kms_evict_fbs(ctx, 0, 10, 60);
    return out_fence;
}

static void clear_device_releases(struct vita_hwc_context *ctx)
{
    for (int i = 0; i < 2; i++) {
        if (ctx->device_release[i] >= 0) {
            close(ctx->device_release[i]);
            ctx->device_release[i] = -1;
        }
    }
    ctx->n_device = 0;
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

    setpriority(PRIO_PROCESS, 0, -8);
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
                       "hwcomposer.vita: %ux%u, KMS (atomic), %zu layers, %s, vsync %s, "
                       "device composition %s\n",
                       ctx->width, ctx->height, ctx->layers.size(), ctx->blanked ? "off" : "on",
                       ctx->vsync_enabled ? "on" : "off",
                       ctx->device_bypass ? "available" : "disabled");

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
        l.second.requested = l.second.accepted;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_create_layer(hwc2_device_t *dev, hwc2_display_t display,
                                 hwc2_layer_t *outLayer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    *outLayer = ++ctx->next_layer;
    ctx->layers[*outLayer] = vita_layer();
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_destroy_layer(hwc2_device_t *dev, hwc2_display_t display, hwc2_layer_t layer)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    auto it = ctx->layers.find(layer);
    if (it == ctx->layers.end())
        return HWC2_ERROR_BAD_LAYER;
    if (it->second.acquire_fence >= 0)
        close(it->second.acquire_fence);
    ctx->layers.erase(it);
    for (int i = 0; i < ctx->prev_n_device; ) {
        if (ctx->prev_device_layer[i] == layer) {
            for (int j = i + 1; j < ctx->prev_n_device; j++)
                ctx->prev_device_layer[j - 1] = ctx->prev_device_layer[j];
            ctx->prev_n_device--;
        } else {
            i++;
        }
    }
    for (int i = 0; i < ctx->n_device; ) {
        if (ctx->device_layer[i] == layer) {
            if (ctx->device_release[i] >= 0)
                close(ctx->device_release[i]);
            for (int j = i + 1; j < ctx->n_device; j++) {
                ctx->device_layer[j - 1] = ctx->device_layer[j];
                ctx->device_release[j - 1] = ctx->device_release[j];
            }
            ctx->device_release[ctx->n_device - 1] = -1;
            ctx->n_device--;
        } else {
            i++;
        }
    }
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_get_active_config(hwc2_device_t * /*dev*/, hwc2_display_t display,
                                      hwc2_config_t *outConfig)
{
    CHECK_DISPLAY(display);
    *outConfig = VITA_CONFIG;
    return HWC2_ERROR_NONE;
}

/* Every layer validate did not accept as the composer asked becomes a client layer */
static int32_t hwc2_get_changed_composition_types(hwc2_device_t *dev, hwc2_display_t display,
                                                  uint32_t *outNumElements,
                                                  hwc2_layer_t *outLayers, int32_t *outTypes)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    uint32_t n = 0;

    CHECK_DISPLAY(display);
    for (const auto &l : ctx->layers) {
        if (!l.second.updated || l.second.accepted == l.second.requested)
            continue;
        if (outLayers && outTypes) {
            if (n == *outNumElements)
                break;
            outLayers[n] = l.first;
            outTypes[n] = l.second.accepted;
        }
        n++;
    }
    *outNumElements = n;
    return HWC2_ERROR_NONE;
}

static bool dataspace_srgb_ok(int32_t ds)
{
    return ds == HAL_DATASPACE_UNKNOWN ||
           ds == HAL_DATASPACE_SRGB ||
           ds == HAL_DATASPACE_SRGB_LINEAR ||
           ds == HAL_DATASPACE_V0_SRGB ||
           ds == HAL_DATASPACE_V0_SRGB_LINEAR;
}

static int32_t hwc2_get_client_target_support(hwc2_device_t *dev, hwc2_display_t display,
                                              uint32_t width, uint32_t height, int32_t format,
                                              int32_t dataspace)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    if (width == ctx->width && height == ctx->height && format == HAL_PIXEL_FORMAT_RGBA_8888 &&
        dataspace_srgb_ok(dataspace))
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

/*
 * Client layers: SurfaceFlinger releases them behind its composition's fence.
 * The one DEVICE layer: behind the release fence of the frame presented, which
 * signals once the next commit has taken its buffer off the screen.
 */
static int32_t hwc2_get_release_fences(hwc2_device_t *dev, hwc2_display_t display,
                                       uint32_t *outNumElements, hwc2_layer_t *outLayers,
                                       int32_t *outFences)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    if (ctx->n_device <= 0) {
        *outNumElements = 0;
        return HWC2_ERROR_NONE;
    }
    if (outLayers && outFences) {
        uint32_t count = *outNumElements < (uint32_t)ctx->n_device ?
                         *outNumElements : (uint32_t)ctx->n_device;
        for (uint32_t i = 0; i < count; i++) {
            outLayers[i] = ctx->device_layer[i];
            outFences[i] = dup(ctx->device_release[i]);
        }
        *outNumElements = count;
    } else {
        *outNumElements = (uint32_t)ctx->n_device;
    }
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_present_display(hwc2_device_t *dev, hwc2_display_t display,
                                    int32_t *outPresentFence)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    buffer_handle_t buf = nullptr;
    int fence = -1;
    buffer_handle_t buf2 = nullptr;
    int fence2 = -1;
    uint64_t blend2 = VITA_DRM_BLEND_PREMULTI;
    int n_dev = 0;
    hwc2_layer_t dev_layers[2] = {0, 0};
    struct vita_layer *devs[2] = {nullptr, nullptr};

    CHECK_DISPLAY(display);
    if (!ctx->validated)
        return HWC2_ERROR_NOT_VALIDATED;
    ctx->validated = false;
    *outPresentFence = -1;

    /* collect accepted DEVICE layers (1 or 2), ordered bottom (Plane A) then top (Plane B) */
    for (auto &l : ctx->layers) {
        if (l.second.accepted == HWC2_COMPOSITION_DEVICE && l.second.buffer && n_dev < 2) {
            dev_layers[n_dev] = l.first;
            devs[n_dev] = &l.second;
            n_dev++;
        }
    }
    if (n_dev == 2 && devs[0]->z_order > devs[1]->z_order) {
        std::swap(devs[0], devs[1]);
        std::swap(dev_layers[0], dev_layers[1]);
    }
    if (n_dev >= 1) {
        buf = devs[0]->buffer;
        fence = devs[0]->acquire_fence;
        devs[0]->acquire_fence = -1;
        if (n_dev == 2) {
            buf2 = devs[1]->buffer;
            fence2 = devs[1]->acquire_fence;
            devs[1]->acquire_fence = -1;
            if (devs[1]->blend == HWC2_BLEND_MODE_NONE)
                blend2 = VITA_DRM_BLEND_PIXEL_NONE;
            else if (devs[1]->blend == HWC2_BLEND_MODE_COVERAGE)
                blend2 = VITA_DRM_BLEND_COVERAGE;
            else
                blend2 = VITA_DRM_BLEND_PREMULTI;
        } else if (ctx->validated_hybrid && ctx->client_target) {
            buf2 = ctx->client_target;
            fence2 = ctx->client_fence;
            ctx->client_fence = -1;
            blend2 = VITA_DRM_BLEND_PREMULTI;
        }
    } else if (ctx->client_target) {
        buf = ctx->client_target;
        fence = ctx->client_fence;
        ctx->client_fence = -1;
    }

    if (buf && !ctx->blanked) {
        const struct vita_handle *vh = vita_handle(buf);
        struct vita_plane_b pb = {};
        const struct vita_plane_b *pb_ptr = nullptr;

        if (!vh) {
            ALOGE("the scanout buffer is not a gralloc.vita buffer");
        } else {
            struct vita_plane_a pa = {};
            const struct vita_plane_a *pa_ptr = nullptr;
            if (n_dev >= 1 && devs[0]) {
                pa.src_w = (uint32_t)devs[0]->source_crop.right;
                pa.src_h = (uint32_t)devs[0]->source_crop.bottom;
                pa.crtc_x = devs[0]->display_frame.left;
                pa.crtc_y = devs[0]->display_frame.top;
                pa.crtc_w = (uint32_t)(devs[0]->display_frame.right -
                                       devs[0]->display_frame.left);
                pa.crtc_h = (uint32_t)(devs[0]->display_frame.bottom -
                                       devs[0]->display_frame.top);
                pa_ptr = &pa;
            }
            if (buf2) {
                const struct vita_handle *vh2 = vita_handle(buf2);
                if (vh2) {
                    bool need_alpha2 = (vh2->format != HAL_PIXEL_FORMAT_RGBX_8888);
                    uint32_t fb2 = (ctx->validated_vh2 == vh2 && ctx->validated_fb2) ?
                                   ctx->validated_fb2 : kms_buffer_fb(ctx, vh2, need_alpha2);
                    if (fb2) {
                        pb.vh = vh2;
                        pb.fb_id = fb2;
                        pb.acquire_fence = fence2;
                        pb.blend_mode = blend2;
                        pb.alpha = 0xffff;
                        if (n_dev == 2 && devs[1]) {
                            float a = devs[1]->plane_alpha;
                            if (a < 0.0f) a = 0.0f;
                            if (a > 1.0f) a = 1.0f;
                            pb.alpha = (uint16_t)(a * 65535.0f + 0.5f);
                            pb.src_w = (uint32_t)devs[1]->source_crop.right;
                            pb.src_h = (uint32_t)devs[1]->source_crop.bottom;
                            pb.crtc_x = devs[1]->display_frame.left;
                            pb.crtc_y = devs[1]->display_frame.top;
                            pb.crtc_w = (uint32_t)(devs[1]->display_frame.right -
                                                   devs[1]->display_frame.left);
                            pb.crtc_h = (uint32_t)(devs[1]->display_frame.bottom -
                                                   devs[1]->display_frame.top);
                        } else {
                            pb.src_w = ctx->width;
                            pb.src_h = ctx->height;
                            pb.crtc_x = 0;
                            pb.crtc_y = 0;
                            pb.crtc_w = ctx->width;
                            pb.crtc_h = ctx->height;
                        }
                        pb_ptr = &pb;
                    }
                }
            }
            clear_device_releases(ctx);
            int out = kms_present(ctx, vh, fence, pa_ptr, pb_ptr);

            if (out >= 0) {
                *outPresentFence = out;
                /* HWC2 getReleaseFences: signals when this commit latches and
                 * takes Frame N-1's DEVICE buffers off the display. */
                for (int i = 0; i < ctx->prev_n_device; i++) {
                    ctx->device_release[i] = dup(out);
                    ctx->device_layer[i] = ctx->prev_device_layer[i];
                }
                ctx->n_device = ctx->prev_n_device;
                for (int i = 0; i < n_dev; i++)
                    ctx->prev_device_layer[i] = dev_layers[i];
                ctx->prev_n_device = n_dev;
            } else {
                ctx->prev_n_device = 0;
            }
        }
    } else {
        clear_device_releases(ctx);
        ctx->prev_n_device = 0;
    }
    if (fence >= 0)
        close(fence);
    if (fence2 >= 0)
        close(fence2);
    /* client layers' fences: SurfaceFlinger waited on its own copies */
    for (auto &l : ctx->layers) {
        if (l.second.accepted != HWC2_COMPOSITION_DEVICE && l.second.acquire_fence >= 0) {
            close(l.second.acquire_fence);
            l.second.acquire_fence = -1;
        }
    }
    /* the next frame's setPerFrameData marks the layers it composes again */
    for (auto &l : ctx->layers)
        l.second.updated = false;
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

/* SurfaceFlinger applies it while composing: disable DEVICE bypass when active */
static int32_t hwc2_set_color_transform(hwc2_device_t *dev, hwc2_display_t display,
                                        const float * /*matrix*/, int32_t hint)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    ctx->color_transform = (hint != HAL_COLOR_TRANSFORM_IDENTITY);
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
    if (blank) {
        int ret = ctx->kms.crtc_on ? kms_set_crtc(&ctx->kms, false) : 0;

        clear_device_releases(ctx);
        ctx->prev_n_device = 0;
        return ret ? HWC2_ERROR_NO_RESOURCES : HWC2_ERROR_NONE;
    }
    if (ctx->kms.crtc_on)
        return HWC2_ERROR_NONE;
    return kms_set_crtc(&ctx->kms, true) ? HWC2_ERROR_NO_RESOURCES : HWC2_ERROR_NONE;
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

/* The layer's visible region covers its display_frame (unclipped by anything else) */
static bool visible_covers_rect(const struct vita_layer *l, const hwc_rect_t &rect)
{
    int32_t left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
    int64_t area = 0;

    for (const hwc_rect_t &r : l->visible) {
        if (r.left < left) left = r.left;
        if (r.top < top) top = r.top;
        if (r.right > right) right = r.right;
        if (r.bottom > bottom) bottom = r.bottom;
        area += (int64_t)(r.right - r.left) * (r.bottom - r.top);
    }
    return left == rect.left && top == rect.top &&
           right == rect.right && bottom == rect.bottom &&
           area == (int64_t)(rect.right - rect.left) * (rect.bottom - rect.top);
}

static bool is_black_solid(const struct vita_layer *l)
{
    return l->requested == HWC2_COMPOSITION_SOLID_COLOR &&
           l->color.r == 0 && l->color.g == 0 && l->color.b == 0;
}

/* Extract integer (0, 0, sw, sh) source crop within [vh->width, vh->height] */
static bool layer_source_crop_ok(const struct vita_layer *layer, const struct vita_handle *vh,
                                 int32_t *out_sw, int32_t *out_sh)
{
    if (layer->source_crop.left != 0.0f || layer->source_crop.top != 0.0f)
        return false;
    int32_t sw = (int32_t)layer->source_crop.right;
    int32_t sh = (int32_t)layer->source_crop.bottom;
    if ((float)sw != layer->source_crop.right || (float)sh != layer->source_crop.bottom ||
        sw <= 0 || sh <= 0 || sw > vh->width || sh > vh->height)
        return false;
    *out_sw = sw;
    *out_sh = sh;
    return true;
}

/*
 * Bottom layer for IFTU primary Plane A: full-screen or letterboxed over black,
 * RGB (RGBA/RGBX/BGRA, 1/4x..4x scaled) or YUV420 (cropped/scaled), with NONE
 * or PREMULTIPLIED blend (premultiplied over black is bit-exact: src + (1-a)*0 = src).
 */
static bool plane_a_layer_ok(struct vita_hwc_context *ctx, const struct vita_layer *layer,
                             const struct vita_handle **out_vh)
{
    if (!layer->buffer || layer->requested != HWC2_COMPOSITION_DEVICE ||
        (layer->blend != HWC2_BLEND_MODE_NONE &&
         layer->blend != HWC2_BLEND_MODE_PREMULTIPLIED) ||
        layer->plane_alpha != 1.0f || layer->transform != 0 ||
        layer->display_frame.left < 0 || layer->display_frame.top < 0 ||
        layer->display_frame.right > (int32_t)ctx->width ||
        layer->display_frame.bottom > (int32_t)ctx->height)
        return false;

    const int32_t dw = layer->display_frame.right - layer->display_frame.left;
    const int32_t dh = layer->display_frame.bottom - layer->display_frame.top;
    if (dw < 16 || dh < 8)
        return false;

    const struct vita_handle *vh = vita_handle(layer->buffer);
    int32_t sw = 0, sh = 0;
    if (!vh || !layer_source_crop_ok(layer, vh, &sw, &sh))
        return false;
    if (dw > sw * 4 || sw > dw * 4 || dh > sh * 4 || sh > dh * 4)
        return false;

    bool rgb_ok =
        (vh->format == HAL_PIXEL_FORMAT_RGBA_8888 ||
         vh->format == HAL_PIXEL_FORMAT_RGBX_8888 ||
         vh->format == HAL_PIXEL_FORMAT_BGRA_8888) &&
        dataspace_srgb_ok(layer->dataspace) &&
        sw >= 16 && sh >= 8 && (sw & 15) == 0 && (sh & 7) == 0 &&
        vh->stride >= sw && ((vh->stride * 4) & 255) == 0;
    bool yuv_ok =
        vh->format == HAL_PIXEL_FORMAT_YCbCr_420_888 &&
        sw >= 16 && sh >= 16 && (sw & 15) == 0 && (sh & 1) == 0 &&
        vh->stride >= sw && (vh->stride % 32) == 0;

    if (!(rgb_ok || yuv_ok))
        return false;

    *out_vh = vh;
    return true;
}

static bool plane_b_layer_ok(struct vita_hwc_context *ctx, const struct vita_layer *layer,
                             const struct vita_handle **out_vh)
{
    bool alpha_ok = (layer->plane_alpha == 1.0f) ||
                    (layer->blend == HWC2_BLEND_MODE_NONE && ctx->kms.p2_alpha != 0 &&
                     layer->plane_alpha >= 0.0f && layer->plane_alpha <= 1.0f);
    if (!layer->buffer || layer->requested != HWC2_COMPOSITION_DEVICE ||
        (layer->blend != HWC2_BLEND_MODE_NONE &&
         layer->blend != HWC2_BLEND_MODE_PREMULTIPLIED &&
         layer->blend != HWC2_BLEND_MODE_COVERAGE) ||
        !alpha_ok || layer->transform != 0 ||
        layer->display_frame.left < 0 || layer->display_frame.top < 0 ||
        layer->display_frame.right > (int32_t)ctx->width ||
        layer->display_frame.bottom > (int32_t)ctx->height ||
        !dataspace_srgb_ok(layer->dataspace))
        return false;

    const int32_t dw = layer->display_frame.right - layer->display_frame.left;
    const int32_t dh = layer->display_frame.bottom - layer->display_frame.top;
    const struct vita_handle *vh = vita_handle(layer->buffer);
    int32_t sw = 0, sh = 0;
    if (!vh || !layer_source_crop_ok(layer, vh, &sw, &sh))
        return false;

    bool fmt_ok = (vh->format == HAL_PIXEL_FORMAT_RGBA_8888 ||
                   vh->format == HAL_PIXEL_FORMAT_BGRA_8888 ||
                   (vh->format == HAL_PIXEL_FORMAT_RGBX_8888 &&
                    layer->blend == HWC2_BLEND_MODE_NONE));
    if (!fmt_ok ||
        dw < 16 || dh < 8 ||
        sw < 16 || sh < 8 ||
        (sw & 15) != 0 || (sh & 7) != 0 ||
        vh->stride < sw || ((vh->stride * 4) & 255) != 0 ||
        dw > sw * 4 || sw > dw * 4 ||
        dh > sh * 4 || sh > dh * 4)
        return false;

    *out_vh = vh;
    return true;
}

static int32_t hwc2_validate_display(hwc2_device_t *dev, hwc2_display_t display,
                                     uint32_t *outNumTypes, uint32_t *outNumRequests)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);
    uint32_t changes = 0;

    CHECK_DISPLAY(display);
    ctx->validated_hybrid = false;
    ctx->validated_vh = nullptr;
    ctx->validated_fb = 0;
    ctx->validated_vh2 = nullptr;
    ctx->validated_fb2 = 0;

    std::vector<struct vita_layer *> all_vis;
    for (auto &l : ctx->layers) {
        l.second.accepted = HWC2_COMPOSITION_CLIENT;
        if (l.second.updated && !l.second.visible.empty())
            all_vis.push_back(&l.second);
    }
    std::sort(all_vis.begin(), all_vis.end(),
              [](const struct vita_layer *a, const struct vita_layer *b) {
                  return a->z_order < b->z_order;
              });

    /* Strip bottom black SOLID_COLOR layers (Plane A's background is already black) */
    size_t first_content = 0;
    while (first_content < all_vis.size() && is_black_solid(all_vis[first_content]))
        first_content++;
    const size_t ncontent = all_vis.size() - first_content;
    bool bypass_used = false;

    const bool allow_bypass = !ctx->blanked && !ctx->color_transform && ctx->device_bypass;
    if (ncontent == 1 && allow_bypass) {
        struct vita_layer *l0 = all_vis[first_content];
        const struct vita_handle *vh = nullptr;
        if (visible_covers_rect(l0, l0->display_frame) && plane_a_layer_ok(ctx, l0, &vh)) {
            uint32_t fb_id = kms_buffer_fb(ctx, vh, false);
            if (fb_id) {
                l0->accepted = HWC2_COMPOSITION_DEVICE;
                ctx->validated_vh = vh;
                ctx->validated_fb = fb_id;
                bypass_used = true;
            }
        }
    } else if (ncontent >= 2 && allow_bypass && ctx->overlay_bypass && ctx->kms.plane2_id) {
        struct vita_layer *bot = all_vis[first_content];
        bool done_two_layer = false;
        if (ncontent == 2) {
            struct vita_layer *top = all_vis[first_content + 1];
            const struct vita_handle *vh_a = nullptr, *vh_b = nullptr;
            if (plane_a_layer_ok(ctx, bot, &vh_a) &&
                visible_covers_rect(top, top->display_frame) &&
                plane_b_layer_ok(ctx, top, &vh_b)) {
                uint32_t fb_a = kms_buffer_fb(ctx, vh_a, false);
                if (fb_a) {
                    ctx->validated_vh = vh_a;
                    ctx->validated_fb = fb_a;
                    bool need_alpha_b = (vh_b->format != HAL_PIXEL_FORMAT_RGBX_8888);
                    uint32_t fb_b = kms_buffer_fb(ctx, vh_b, need_alpha_b);
                    if (fb_b) {
                        bot->accepted = HWC2_COMPOSITION_DEVICE;
                        top->accepted = HWC2_COMPOSITION_DEVICE;
                        ctx->validated_vh2 = vh_b;
                        ctx->validated_fb2 = fb_b;
                        done_two_layer = true;
                        bypass_used = true;
                    } else {
                        ctx->validated_vh = nullptr;
                        ctx->validated_fb = 0;
                    }
                }
            }
        }
        /*
         * Hybrid Plane A + Plane B client compositing: scan the bottom layer
         * directly on Plane A and let SurfaceFlinger compose only the top
         * overlays (StatusBar, NavBar, toasts) into client_target on Plane B
         * with premultiplied per-pixel alpha.
         */
        if (!done_two_layer && ctx->hybrid_client) {
            const struct vita_handle *vh_a = nullptr;
            if (plane_a_layer_ok(ctx, bot, &vh_a)) {
                uint32_t fb_a = kms_buffer_fb(ctx, vh_a, false);
                if (fb_a) {
                    bot->accepted = HWC2_COMPOSITION_DEVICE;
                    ctx->validated_vh = vh_a;
                    ctx->validated_fb = fb_a;
                    ctx->validated_hybrid = true;
                    bypass_used = true;
                }
            }
        }
    }
    if (bypass_used) {
        for (size_t i = 0; i < first_content; i++)
            all_vis[i]->accepted = HWC2_COMPOSITION_SOLID_COLOR;
    }
    for (const auto &l : ctx->layers)
        if (l.second.updated && l.second.accepted != l.second.requested)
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
                                     hwc2_layer_t layer, buffer_handle_t buffer,
                                     int32_t acquireFence)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    if (display != VITA_DISPLAY || !ctx->layers.count(layer)) {
        if (acquireFence >= 0)
            close(acquireFence);
        return display != VITA_DISPLAY ? HWC2_ERROR_BAD_DISPLAY : HWC2_ERROR_BAD_LAYER;
    }
    struct vita_layer &l = ctx->layers[layer];
    if (l.acquire_fence >= 0)
        close(l.acquire_fence);
    l.buffer = buffer;
    l.acquire_fence = acquireFence;
    ctx->validated_vh = nullptr;
    ctx->validated_fb = 0;
    return HWC2_ERROR_NONE;
}

static int32_t hwc2_set_layer_composition_type(hwc2_device_t *dev, hwc2_display_t display,
                                               hwc2_layer_t layer, int32_t type)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    CHECK_LAYER(ctx, layer);
    ctx->layers[layer].requested = type;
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

/* The state the DEVICE fast path decides on */
#define LAYER_STATE_SETTER(fn, arg, field) \
    static int32_t fn(hwc2_device_t *dev, hwc2_display_t display, hwc2_layer_t layer, \
                      arg value) \
    { \
        struct vita_hwc_context *ctx = hwc_ctx(dev); \
        CHECK_DISPLAY(display); \
        CHECK_LAYER(ctx, layer); \
        ctx->layers[layer].field = value; \
        return HWC2_ERROR_NONE; \
    }

LAYER_STATE_SETTER(hwc2_set_layer_blend_mode, int32_t, blend)
LAYER_STATE_SETTER(hwc2_set_layer_color, hwc_color_t, color)
LAYER_STATE_SETTER(hwc2_set_layer_dataspace, int32_t, dataspace)
LAYER_STATE_SETTER(hwc2_set_layer_display_frame, hwc_rect_t, display_frame)
LAYER_STATE_SETTER(hwc2_set_layer_plane_alpha, float, plane_alpha)
LAYER_STATE_SETTER(hwc2_set_layer_source_crop, hwc_frect_t, source_crop)
LAYER_STATE_SETTER(hwc2_set_layer_transform, int32_t, transform)
LAYER_STATE_SETTER(hwc2_set_layer_z_order, uint32_t, z_order)

static int32_t hwc2_set_layer_visible_region(hwc2_device_t *dev, hwc2_display_t display,
                                             hwc2_layer_t layer, hwc_region_t region)
{
    struct vita_hwc_context *ctx = hwc_ctx(dev);

    CHECK_DISPLAY(display);
    CHECK_LAYER(ctx, layer);
    ctx->layers[layer].visible.assign(region.rects, region.rects + region.numRects);
    ctx->layers[layer].updated = true;
    return HWC2_ERROR_NONE;
}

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
    clear_device_releases(ctx);
    for (auto &l : ctx->layers)
        if (l.second.acquire_fence >= 0)
            close(l.second.acquire_fence);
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
    ctx->device_release[0] = ctx->device_release[1] = -1;
    ctx->device_bypass = property_get_bool("debug.hwc.vita.device_bypass", true);
    ctx->overlay_bypass = property_get_bool("debug.hwc.vita.overlay_bypass", true);
    ctx->hybrid_client = property_get_bool("debug.hwc.vita.hybrid_client", true);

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
