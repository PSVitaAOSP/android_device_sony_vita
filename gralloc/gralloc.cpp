/*
 * gralloc.vita - gralloc0 for the PlayStation Vita: buffers the SGX can use
 *
 * Every buffer is a psp2sgx GEM object (DRM_IOCTL_PSP2SGX_BO_CREATE on the
 * render node, general heap) exported as a dma-buf. The handle carries that
 * dma-buf fd first, as Mesa's Android EGL platform expects
 * (platform_android.c get_native_buffer_fd), so the psp2sgx gallium driver
 * imports window buffers with resource_from_handle(FD) and renders straight
 * into them. The CPU maps the same dma-buf (lock), bracketed by
 * DMA_BUF_IOCTL_SYNC.
 *
 * Layout: linear, rows aligned to 8 pixels (PSP2SGX_LINEAR_ALIGN_TEXELS, the
 * PBE wants an even stride), 4 KiB-rounded size. YUV rows are aligned to 32
 * pixels, so chroma rows, half as long, are of 16 bytes, as the VIP's IFTU2
 * writes them. YCbCr_420_888 (the camera's flexible YUV and the VIP decoder's
 * output) is planar Y, Cb, Cr with chroma rows half as long, handed out by
 * lock_ycbcr. YV12 (the software video decoders' output) is Android's fixed
 * layout: Y, then Cr and Cb with rows of ALIGN(stride / 2, 16), here half the
 * stride; lock_ycbcr hands it out too
 * (Mesa's EGL import takes the planes from there). There is no framebuffer
 * device: hwcomposer.vita scans SurfaceFlinger's client target out of its
 * dma-buf (vita-display imports it).
 *
 * Placement: every buffer is a CDRAM object, whatever its usage (the
 * kernel puts every psp2sgx object there): the Vita's LPDDR leaves Android
 * about 365 MiB, and each buffer in CDRAM is main memory kept. The CPU's
 * mappings are write-combined either way. When CDRAM is full the
 * allocation fails.
 *
 * No libdrm: the mapper runs inside every app (sphal namespace), so only
 * VNDK-SP / LL-NDK libraries are linked and the ioctls come from the
 * kernel's UAPI (include/uapi/drm/psp2sgx_drm.h, mirrored below).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "gralloc.vita"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/drm.h>
#include <linux/dma-buf.h>

#include <cutils/native_handle.h>
#include <cutils/properties.h>
#include <hardware/gralloc.h>
#include <log/log.h>

/* include/uapi/drm/psp2sgx_drm.h (the same in UAPI versions 2 and 3) */
#define DRM_PSP2SGX_GET_PARAM   0x00
#define DRM_PSP2SGX_BO_CREATE   0x01
#define DRM_PSP2SGX_PARAM_CDRAM_SIZE 12
#define PSP2SGX_BO_HEAP_GENERAL 0
#define PSP2SGX_BO_CDRAM        (1 << 4)

struct drm_psp2sgx_get_param {
    __u32 param;
    __u32 pad;
    __u64 value;
};

struct drm_psp2sgx_bo_create {
    __u64 size;
    __u32 flags;
    __u32 handle;
    __u32 gpu_va;
    __u32 placement;
};

#define DRM_IOCTL_PSP2SGX_GET_PARAM \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_PSP2SGX_GET_PARAM, struct drm_psp2sgx_get_param)
#define DRM_IOCTL_PSP2SGX_BO_CREATE \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_PSP2SGX_BO_CREATE, struct drm_psp2sgx_bo_create)

#define RENDER_NODE     "/dev/dri/renderD128"
#define ALIGN_PIXELS    8
#define YUV_ALIGN_PIXELS 32
#include "vita_handle.h"

static pthread_mutex_t drm_lock = PTHREAD_MUTEX_INITIALIZER;
static int drm_fd = -1;
static bool drm_cdram;          /* the kernel has CDRAM for buffer objects */

static int render_node(void)
{
    pthread_mutex_lock(&drm_lock);
    if (drm_fd < 0) {
        drm_fd = open(RENDER_NODE, O_RDWR | O_CLOEXEC);
        if (drm_fd < 0) {
            ALOGE("cannot open %s: %s", RENDER_NODE, strerror(errno));
        } else {
            /* kernels without CDRAM support fail the parameter */
            struct drm_psp2sgx_get_param param = {};
            param.param = DRM_PSP2SGX_PARAM_CDRAM_SIZE;
            drm_cdram = !ioctl(drm_fd, DRM_IOCTL_PSP2SGX_GET_PARAM, &param) && param.value;
            ALOGI("CDRAM for buffers: %llu KiB",
                  drm_cdram ? (unsigned long long)param.value >> 10 : 0ull);
        }
    }
    pthread_mutex_unlock(&drm_lock);
    return drm_fd;
}

/* YV12's chroma row length (Android's YV12 definition) */
static size_t yv12_cstride(int stride)
{
    return ((size_t)stride / 2 + 15) & ~(size_t)15;
}

/* Bytes per pixel of the formats Mesa and the framework render to; 0 else. */
static int format_bpp(int format)
{
    switch (format) {
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
    case HAL_PIXEL_FORMAT_BGRA_8888:
        return 4;
    case HAL_PIXEL_FORMAT_RGB_888:
        return 3;
    case HAL_PIXEL_FORMAT_RGB_565:
        return 2;
    case HAL_PIXEL_FORMAT_BLOB:
        return 1;
    default:
        return 0;
    }
}

static int map_buffer(struct vita_handle *vh)
{
    if (vh->map_base && vh->pid == getpid())
        return 0;

    void *p = mmap(NULL, vh->size, PROT_READ | PROT_WRITE, MAP_SHARED, vh->fd, 0);
    if (p == MAP_FAILED) {
        ALOGE("cannot map buffer: %s", strerror(errno));
        return -errno;
    }
    vh->map_base = (uintptr_t)p;
    vh->pid = getpid();
    return 0;
}

static void unmap_buffer(struct vita_handle *vh)
{
    if (vh->map_base && vh->pid == getpid())
        munmap((void *)(uintptr_t)vh->map_base, vh->size);
    vh->map_base = 0;
    vh->pid = 0;
}

static int dmabuf_sync(struct vita_handle *vh, uint64_t flags)
{
    struct dma_buf_sync sync = { .flags = flags };

    return ioctl(vh->fd, DMA_BUF_IOCTL_SYNC, &sync) ? -errno : 0;
}

static int gralloc_alloc(alloc_device_t * /*dev*/, int w, int h, int format, int usage,
                         buffer_handle_t *out, int *out_stride)
{
    if (format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED)
        format = HAL_PIXEL_FORMAT_RGBA_8888;

    int stride;
    uint64_t bytes;
    if (format == HAL_PIXEL_FORMAT_YCbCr_420_888 && w > 0 && h > 0) {
        stride = (w + YUV_ALIGN_PIXELS - 1) & ~(YUV_ALIGN_PIXELS - 1);
        bytes = (uint64_t)stride * h + (uint64_t)stride * ((h + 1) / 2);
    } else if (format == HAL_PIXEL_FORMAT_YV12 && w > 0 && h > 0) {
        stride = (w + YUV_ALIGN_PIXELS - 1) & ~(YUV_ALIGN_PIXELS - 1);
        bytes = (uint64_t)stride * h + 2ull * yv12_cstride(stride) * ((h + 1) / 2);
    } else {
        int bpp = format_bpp(format);
        if (!bpp || w <= 0 || h <= 0) {
            ALOGE("unsupported buffer %dx%d format 0x%x", w, h, format);
            return -EINVAL;
        }
        stride = format == HAL_PIXEL_FORMAT_BLOB ? w : (w + ALIGN_PIXELS - 1) & ~(ALIGN_PIXELS - 1);
        bytes = (uint64_t)stride * bpp * h;
    }
    uint64_t size = (bytes + 4095) & ~4095ull;
    if (size > INT32_MAX)
        return -EINVAL;

    int node = render_node();
    if (node < 0)
        return -ENODEV;

    struct drm_psp2sgx_bo_create create = {};
    create.size = size;
    /* Kernel psp2sgx_ioctl_bo_create prefers CDRAM first and spills to shmem
     * only when CDRAM is full; require CDRAM strictly only for scanout/camera/
     * video-DMA surfaces so heavy GPU workloads don't fail with -ENOMEM. */
    create.flags = PSP2SGX_BO_HEAP_GENERAL;
    const bool need_cdram =
        (usage & (GRALLOC_USAGE_HW_FB | GRALLOC_USAGE_HW_CAMERA_MASK |
                  GRALLOC_USAGE_HW_VIDEO_ENCODER)) ||
        format == HAL_PIXEL_FORMAT_YCbCr_420_888;
    if (drm_cdram && need_cdram)
        create.flags |= PSP2SGX_BO_CDRAM;
    if (ioctl(node, DRM_IOCTL_PSP2SGX_BO_CREATE, &create)) {
        int err = -errno;
        ALOGE("BO_CREATE %llu bytes: %s", (unsigned long long)size, strerror(errno));
        return err;
    }

    struct drm_prime_handle prime = {};
    prime.handle = create.handle;
    prime.flags = DRM_CLOEXEC | DRM_RDWR;
    int err = ioctl(node, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) ? -errno : 0;

    /* The dma-buf keeps the object alive; this file's handle is not needed. */
    struct drm_gem_close gem_close = {};
    gem_close.handle = create.handle;
    ioctl(node, DRM_IOCTL_GEM_CLOSE, &gem_close);
    if (err) {
        ALOGE("PRIME export: %s", strerror(-err));
        return err;
    }

    struct vita_handle *vh =
        (struct vita_handle *)native_handle_create(HANDLE_NUM_FDS, HANDLE_NUM_INTS);
    if (!vh) {
        close(prime.fd);
        return -ENOMEM;
    }
    vh->fd = prime.fd;
    vh->magic = HANDLE_MAGIC;
    vh->width = w;
    vh->height = h;
    vh->format = format;
    vh->stride = stride;
    vh->size = (int)size;
    vh->usage = usage;
    vh->pid = 0;
    vh->map_base = 0;

    *out = &vh->nh;
    *out_stride = stride;
    return 0;
}

static int gralloc_free(alloc_device_t * /*dev*/, buffer_handle_t handle)
{
    struct vita_handle *vh = vita_handle(handle);

    if (!vh)
        return -EINVAL;
    unmap_buffer(vh);
    native_handle_close(&vh->nh);
    native_handle_delete(&vh->nh);
    return 0;
}

static int gralloc_register(gralloc_module_t const * /*module*/, buffer_handle_t handle)
{
    struct vita_handle *vh = vita_handle(handle);

    if (!vh)
        return -EINVAL;
    /* A mapping made in another process means nothing here. */
    if (vh->pid != getpid()) {
        vh->map_base = 0;
        vh->pid = 0;
    }
    return 0;
}

static int gralloc_unregister(gralloc_module_t const * /*module*/, buffer_handle_t handle)
{
    struct vita_handle *vh = vita_handle(handle);

    if (!vh)
        return -EINVAL;
    unmap_buffer(vh);
    return 0;
}

static int gralloc_lock(gralloc_module_t const * /*module*/, buffer_handle_t handle, int usage,
                        int /*l*/, int /*t*/, int /*w*/, int /*h*/, void **vaddr)
{
    struct vita_handle *vh = vita_handle(handle);
    uint64_t flags = 0;
    int err;

    if (!vh)
        return -EINVAL;
    err = map_buffer(vh);
    if (err)
        return err;

    if (usage & (GRALLOC_USAGE_SW_READ_MASK))
        flags |= DMA_BUF_SYNC_READ;
    if (usage & (GRALLOC_USAGE_SW_WRITE_MASK))
        flags |= DMA_BUF_SYNC_WRITE;
    if (flags)
        dmabuf_sync(vh, DMA_BUF_SYNC_START | flags);
    vh->usage = usage;

    *vaddr = (void *)(uintptr_t)vh->map_base;
    return 0;
}

static int gralloc_lock_ycbcr(gralloc_module_t const *module, buffer_handle_t handle, int usage,
                              int l, int t, int w, int h, struct android_ycbcr *ycbcr)
{
    struct vita_handle *vh = vita_handle(handle);
    void *base;
    int err;

    if (!vh || (vh->format != HAL_PIXEL_FORMAT_YCbCr_420_888 &&
                vh->format != HAL_PIXEL_FORMAT_YV12))
        return -EINVAL;
    if (!(usage & (GRALLOC_USAGE_SW_READ_MASK | GRALLOC_USAGE_SW_WRITE_MASK))) {
        /* no CPU access: the planes as offsets from NULL (gralloc0's
         * convention; Mesa's EGL import reads the planes this way) */
        base = nullptr;
        vh->usage = 0;
    } else {
        err = gralloc_lock(module, handle, usage, l, t, w, h, &base);
        if (err)
            return err;
    }
    uint8_t *y = (uint8_t *)base;
    const bool yv12 = vh->format == HAL_PIXEL_FORMAT_YV12;
    size_t cstride = yv12 ? yv12_cstride(vh->stride) : vh->stride / 2;
    uint8_t *first = y + (size_t)vh->stride * vh->height;
    uint8_t *second = first + cstride * ((vh->height + 1) / 2);
    memset(ycbcr, 0, sizeof(*ycbcr));
    ycbcr->y = y;
    ycbcr->cb = yv12 ? second : first;
    ycbcr->cr = yv12 ? first : second;
    ycbcr->ystride = vh->stride;
    ycbcr->cstride = cstride;
    ycbcr->chroma_step = 1;
    return 0;
}

static int gralloc_unlock(gralloc_module_t const * /*module*/, buffer_handle_t handle)
{
    struct vita_handle *vh = vita_handle(handle);
    uint64_t flags = 0;

    if (!vh)
        return -EINVAL;
    if (vh->usage & GRALLOC_USAGE_SW_READ_MASK)
        flags |= DMA_BUF_SYNC_READ;
    if (vh->usage & GRALLOC_USAGE_SW_WRITE_MASK)
        flags |= DMA_BUF_SYNC_WRITE;
    if (flags)
        dmabuf_sync(vh, DMA_BUF_SYNC_END | flags);
    return 0;
}

static int gralloc_close(struct hw_device_t *dev)
{
    free(dev);
    return 0;
}

static int gralloc_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    if (strcmp(name, GRALLOC_HARDWARE_GPU0))
        return -EINVAL;

    alloc_device_t *dev = (alloc_device_t *)calloc(1, sizeof(*dev));
    if (!dev)
        return -ENOMEM;
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = 0;
    dev->common.module = const_cast<hw_module_t *>(module);
    dev->common.close = gralloc_close;
    dev->alloc = gralloc_alloc;
    dev->free = gralloc_free;

    *device = &dev->common;
    return 0;
}

static struct hw_module_methods_t gralloc_methods = {
    .open = gralloc_open,
};

extern "C" {
__attribute__((visibility("default")))
struct private_module_t {
    gralloc_module_t base;
} HAL_MODULE_INFO_SYM = {
    .base = {
        .common = {
            .tag = HARDWARE_MODULE_TAG,
            .module_api_version = GRALLOC_MODULE_API_VERSION_0_2,
            .hal_api_version = HARDWARE_HAL_API_VERSION,
            .id = GRALLOC_HARDWARE_MODULE_ID,
            .name = "PlayStation Vita psp2sgx gralloc",
            .author = "LineageOS vita",
            .methods = &gralloc_methods,
            .dso = nullptr,
            .reserved = {},
        },
        .registerBuffer = gralloc_register,
        .unregisterBuffer = gralloc_unregister,
        .lock = gralloc_lock,
        .unlock = gralloc_unlock,
        .perform = nullptr,
        .lock_ycbcr = gralloc_lock_ycbcr,
    },
};
}
