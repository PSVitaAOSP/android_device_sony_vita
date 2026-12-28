/*
 * camera.vita - the PlayStation Vita's cameras for Android (camera3, device API 3.2)
 *
 * The kernel's vita-camera streams each camera as V4L2 planar YUV 4:2:0 (YU12), 640x480 at
 * 30 fps; the two share the capture SRAM, so one streams at a time (each lists the other as a
 * conflicting device). Opening a camera opens its node; the first request starts the stream,
 * closing stops it. Each request takes the newest frame and fills every buffer from it:
 *
 *   IMPLEMENTATION_DEFINED  gralloc.vita's RGBA_8888, through libyuv
 *   YCbCr_420_888           gralloc.vita's planar layout (lock_ycbcr), copied or scaled
 *   BLOB                    a baseline JPEG (libjpeg-turbo) of the frame turned by
 *                           android.jpeg.orientation, without EXIF
 *
 * 640x480 and 320x240 (scaled with libyuv) are offered in each format. The sensor runs its own
 * exposure and white balance and the lens has a fixed focus, so 3A is reported as converged and
 * the hardware level is LEGACY.
 *
 * The node's buffers are cached (V4L2_MEMORY_FLAG_NON_COHERENT) and synced by the kernel at
 * dequeue, so the conversions read cached memory.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "camera.vita"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <libyuv.h>
#include <log/log.h>
#include <sync/sync.h>
#include <system/camera_metadata.h>

extern "C" {
#include <jpeglib.h>
#include "../media/include/vita-venezia.h"
}

#include "../gralloc/vita_handle.h"

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 480;
constexpr int64_t kFrameNs = 33333333;
constexpr int kNodeBuffers = 4;
constexpr int kFrameTimeoutMs = 1000;
constexpr int kFenceTimeoutMs = 1000;
constexpr int32_t kJpegMaxSize = kWidth * kHeight * 2;
constexpr uint32_t kMaxBuffersPerStream = 4;

struct Size {
    int w, h;
};
const Size kSizes[] = {{640, 480}, {320, 240}};
const int kFormats[] = {
    HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED,
    HAL_PIXEL_FORMAT_YCbCr_420_888,
    HAL_PIXEL_FORMAT_BLOB,
};

const gralloc_module_t *gralloc;

/* ---- metadata ---------------------------------------------------------------------------- */

/* Entries collected, then packed into one camera_metadata_t of exactly their size. */
class Meta {
  public:
    template <typename T>
    void add(uint32_t tag, std::initializer_list<T> v) {
        add(tag, v.begin(), v.size());
    }

    template <typename T>
    void add(uint32_t tag, const T *v, size_t n) {
        int type = get_camera_metadata_tag_type(tag);
        LOG_ALWAYS_FATAL_IF(type < 0 || camera_metadata_type_size[type] != sizeof(T),
                            "tag 0x%x given %zu-byte values", tag, sizeof(T));
        Entry e;
        e.tag = tag;
        e.count = n;
        e.data.assign((const uint8_t *)v, (const uint8_t *)v + n * sizeof(T));
        for (auto &old : entries)
            if (old.tag == tag) {
                old = e;
                return;
            }
        entries.push_back(e);
    }

    /* Every entry of m, for a result that starts from the request's settings */
    void addAll(const camera_metadata_t *m) {
        for (size_t i = 0; i < get_camera_metadata_entry_count(m); i++) {
            camera_metadata_ro_entry_t e;
            get_camera_metadata_ro_entry(m, i, &e);
            Entry n;
            n.tag = e.tag;
            n.count = e.count;
            n.data.assign(e.data.u8, e.data.u8 + e.count * camera_metadata_type_size[e.type]);
            entries.push_back(n);
        }
    }

    std::vector<int32_t> tags() const {
        std::vector<int32_t> t;
        for (auto &e : entries)
            t.push_back(e.tag);
        return t;
    }

    camera_metadata_t *build() const {
        size_t data = 0;
        for (auto &e : entries)
            data += calculate_camera_metadata_entry_data_size(
                    get_camera_metadata_tag_type(e.tag), e.count);
        camera_metadata_t *m = allocate_camera_metadata(entries.size(), data);
        LOG_ALWAYS_FATAL_IF(!m, "metadata of %zu entries", entries.size());
        for (auto &e : entries)
            LOG_ALWAYS_FATAL_IF(add_camera_metadata_entry(m, e.tag, e.data.data(), e.count),
                                "adding tag 0x%x", e.tag);
        sort_camera_metadata(m);
        return m;
    }

  private:
    struct Entry {
        uint32_t tag;
        size_t count;
        std::vector<uint8_t> data;
    };
    std::vector<Entry> entries;
};

/* The request and result keys, besides the result-only ones in resultOnlyKeys */
const int32_t kRequestKeys[] = {
    ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
    ANDROID_CONTROL_AE_ANTIBANDING_MODE,
    ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
    ANDROID_CONTROL_AE_LOCK,
    ANDROID_CONTROL_AE_MODE,
    ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
    ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
    ANDROID_CONTROL_AF_MODE,
    ANDROID_CONTROL_AF_TRIGGER,
    ANDROID_CONTROL_AWB_LOCK,
    ANDROID_CONTROL_AWB_MODE,
    ANDROID_CONTROL_CAPTURE_INTENT,
    ANDROID_CONTROL_EFFECT_MODE,
    ANDROID_CONTROL_MODE,
    ANDROID_CONTROL_SCENE_MODE,
    ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
    ANDROID_FLASH_MODE,
    ANDROID_JPEG_ORIENTATION,
    ANDROID_JPEG_QUALITY,
    ANDROID_JPEG_THUMBNAIL_QUALITY,
    ANDROID_JPEG_THUMBNAIL_SIZE,
    ANDROID_LENS_APERTURE,
    ANDROID_LENS_FILTER_DENSITY,
    ANDROID_LENS_FOCAL_LENGTH,
    ANDROID_LENS_FOCUS_DISTANCE,
    ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
    ANDROID_NOISE_REDUCTION_MODE,
    ANDROID_SCALER_CROP_REGION,
    ANDROID_STATISTICS_FACE_DETECT_MODE,
};
const int32_t kResultOnlyKeys[] = {
    ANDROID_CONTROL_AE_STATE,
    ANDROID_CONTROL_AF_STATE,
    ANDROID_CONTROL_AWB_STATE,
    ANDROID_FLASH_STATE,
    ANDROID_LENS_STATE,
    ANDROID_REQUEST_PIPELINE_DEPTH,
    ANDROID_SENSOR_FRAME_DURATION,
    ANDROID_SENSOR_TIMESTAMP,
};

camera_metadata_t *staticInfo(bool front) {
    Meta m;
    m.add<uint8_t>(ANDROID_LENS_FACING,
                   {(uint8_t)(front ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK)});
    m.add<int32_t>(ANDROID_SENSOR_ORIENTATION, {0});
    m.add<uint8_t>(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
                   {ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY});
    m.add<uint8_t>(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
                   {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
    m.add<int32_t>(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1});
    m.add<int32_t>(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    m.add<uint8_t>(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {4});
    m.add<int32_t>(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    m.add<int32_t>(ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});

    m.add<int32_t>(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0, 0, kWidth, kHeight});
    m.add<int32_t>(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
                   {0, 0, kWidth, kHeight});
    m.add<int32_t>(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {kWidth, kHeight});
    /* 640 x 480 pixels of 3.6 um */
    m.add<float>(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {2.304f, 1.728f});
    m.add<int64_t>(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {kFrameNs * 2});
    m.add<uint8_t>(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
                   {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN});
    m.add<int32_t>(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
                   {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});

    m.add<float>(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {2.5f});
    m.add<float>(ANDROID_LENS_INFO_AVAILABLE_APERTURES, {2.8f});
    m.add<float>(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0.0f});
    m.add<uint8_t>(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
                   {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    m.add<float>(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {0.0f});
    m.add<float>(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.0f});
    m.add<int32_t>(ANDROID_LENS_INFO_SHADING_MAP_SIZE, {1, 1});
    m.add<uint8_t>(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
                   {ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED});
    m.add<uint8_t>(ANDROID_FLASH_INFO_AVAILABLE, {ANDROID_FLASH_INFO_AVAILABLE_FALSE});

    std::vector<int32_t> configs;
    std::vector<int64_t> durations, stalls;
    for (int f : kFormats)
        for (const Size &s : kSizes) {
            configs.insert(configs.end(), {f, s.w, s.h,
                    ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            durations.insert(durations.end(), {f, s.w, s.h, kFrameNs});
            stalls.insert(stalls.end(), {f, s.w, s.h, f == HAL_PIXEL_FORMAT_BLOB ? kFrameNs : 0});
        }
    m.add(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configs.data(), configs.size());
    m.add(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations.data(), durations.size());
    m.add(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stalls.data(), stalls.size());
    m.add<float>(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {1.0f});
    m.add<uint8_t>(ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY});

    m.add<int32_t>(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0, 160, 120});
    m.add<int32_t>(ANDROID_JPEG_MAX_SIZE, {kJpegMaxSize});

    m.add<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                   {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    m.add<int32_t>(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {0});
    m.add<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
                   {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    m.add<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
                   {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});

    m.add<uint8_t>(ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_AUTO});
    m.add<uint8_t>(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
                   {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    m.add<uint8_t>(ANDROID_CONTROL_AE_AVAILABLE_MODES, {ANDROID_CONTROL_AE_MODE_ON});
    m.add<int32_t>(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {15, 30, 30, 30});
    m.add<int32_t>(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {0, 0});
    m.add<camera_metadata_rational_t>(ANDROID_CONTROL_AE_COMPENSATION_STEP, {{1, 1}});
    m.add<uint8_t>(ANDROID_CONTROL_AE_LOCK_AVAILABLE, {ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE});
    m.add<uint8_t>(ANDROID_CONTROL_AF_AVAILABLE_MODES, {ANDROID_CONTROL_AF_MODE_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_AWB_AVAILABLE_MODES, {ANDROID_CONTROL_AWB_MODE_AUTO});
    m.add<uint8_t>(ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
                   {ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE});
    m.add<uint8_t>(ANDROID_CONTROL_AVAILABLE_EFFECTS, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    m.add<uint8_t>(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                   {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    m.add<int32_t>(ANDROID_CONTROL_MAX_REGIONS, {0, 0, 0});
    m.add<uint8_t>(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
                   {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF});
    m.add<uint8_t>(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                   {ANDROID_NOISE_REDUCTION_MODE_OFF});

    std::vector<int32_t> requestKeys(std::begin(kRequestKeys), std::end(kRequestKeys));
    std::vector<int32_t> resultKeys = requestKeys;
    resultKeys.insert(resultKeys.end(), std::begin(kResultOnlyKeys), std::end(kResultOnlyKeys));
    m.add(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys.data(), requestKeys.size());
    m.add(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys.data(), resultKeys.size());
    m.add<int32_t>(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, {0});
    std::vector<int32_t> characteristics = m.tags();
    m.add(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, characteristics.data(),
          characteristics.size());
    return m.build();
}

camera_metadata_t *requestTemplate(int type) {
    uint8_t intent;
    switch (type) {
    case CAMERA3_TEMPLATE_PREVIEW:
        intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        break;
    case CAMERA3_TEMPLATE_STILL_CAPTURE:
        intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        break;
    case CAMERA3_TEMPLATE_VIDEO_RECORD:
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
        break;
    case CAMERA3_TEMPLATE_VIDEO_SNAPSHOT:
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
        break;
    case CAMERA3_TEMPLATE_ZERO_SHUTTER_LAG:
        intent = ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG;
        break;
    default:
        return nullptr;     /* MANUAL: no manual sensor control */
    }
    bool video = type == CAMERA3_TEMPLATE_VIDEO_RECORD || type == CAMERA3_TEMPLATE_VIDEO_SNAPSHOT;
    Meta m;
    m.add<uint8_t>(ANDROID_CONTROL_CAPTURE_INTENT, {intent});
    m.add<uint8_t>(ANDROID_CONTROL_MODE, {ANDROID_CONTROL_MODE_AUTO});
    m.add<uint8_t>(ANDROID_CONTROL_AE_MODE, {ANDROID_CONTROL_AE_MODE_ON});
    m.add<uint8_t>(ANDROID_CONTROL_AE_LOCK, {ANDROID_CONTROL_AE_LOCK_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_AE_ANTIBANDING_MODE, {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    m.add<int32_t>(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    m.add<int32_t>(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {video ? 30 : 15, 30});
    m.add<uint8_t>(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                   {ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE});
    m.add<uint8_t>(ANDROID_CONTROL_AF_MODE, {ANDROID_CONTROL_AF_MODE_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_AF_TRIGGER, {ANDROID_CONTROL_AF_TRIGGER_IDLE});
    m.add<uint8_t>(ANDROID_CONTROL_AWB_MODE, {ANDROID_CONTROL_AWB_MODE_AUTO});
    m.add<uint8_t>(ANDROID_CONTROL_AWB_LOCK, {ANDROID_CONTROL_AWB_LOCK_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    m.add<uint8_t>(ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    m.add<uint8_t>(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                   {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    m.add<uint8_t>(ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});
    m.add<uint8_t>(ANDROID_JPEG_QUALITY, {90});
    m.add<uint8_t>(ANDROID_JPEG_THUMBNAIL_QUALITY, {90});
    m.add<int32_t>(ANDROID_JPEG_THUMBNAIL_SIZE, {0, 0});
    m.add<int32_t>(ANDROID_JPEG_ORIENTATION, {0});
    m.add<float>(ANDROID_LENS_APERTURE, {2.8f});
    m.add<float>(ANDROID_LENS_FOCAL_LENGTH, {2.5f});
    m.add<float>(ANDROID_LENS_FILTER_DENSITY, {0.0f});
    m.add<float>(ANDROID_LENS_FOCUS_DISTANCE, {0.0f});
    m.add<uint8_t>(ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
                   {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    m.add<uint8_t>(ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
                   {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF});
    m.add<uint8_t>(ANDROID_NOISE_REDUCTION_MODE, {ANDROID_NOISE_REDUCTION_MODE_OFF});
    m.add<int32_t>(ANDROID_SCALER_CROP_REGION, {0, 0, kWidth, kHeight});
    m.add<uint8_t>(ANDROID_STATISTICS_FACE_DETECT_MODE, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    return m.build();
}

/* ---- the V4L2 node ----------------------------------------------------------------------- */

struct Frame {
    int index = -1;
    int64_t timestamp = 0;
    const uint8_t *y = nullptr, *u = nullptr, *v = nullptr;
};

class Node {
  public:
    ~Node() { close(); }

    int open(const char *path) {
        fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            return -errno;
        struct v4l2_format fmt = {};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width = kWidth;
        fmt.fmt.pix.height = kHeight;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) || fmt.fmt.pix.width != kWidth ||
            fmt.fmt.pix.height != kHeight || fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUV420 ||
            fmt.fmt.pix.bytesperline != kWidth) {
            ALOGE("%s: no YU12 %dx%d", path, kWidth, kHeight);
            return -ENODEV;
        }
        struct v4l2_requestbuffers req = {};
        req.count = kNodeBuffers;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        /* the flags byte (V4L2_MEMORY_FLAG_NON_COHERENT) postdates bionic's uapi headers */
        req.reserved[1] = 1;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) || req.count < 2) {
            ALOGE("%s: REQBUFS: %s", path, strerror(errno));
            return -ENODEV;
        }
        for (unsigned i = 0; i < req.count; i++) {
            struct v4l2_buffer b = {};
            b.index = i;
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            if (ioctl(fd, VIDIOC_QUERYBUF, &b))
                return -errno;
            void *p = mmap(nullptr, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
            if (p == MAP_FAILED)
                return -errno;
            maps.push_back({(uint8_t *)p, b.length});
        }
        return 0;
    }

    void close() {
        stop();
        for (auto &m : maps)
            munmap(m.p, m.len);
        maps.clear();
        if (fd >= 0)
            ::close(fd);
        fd = -1;
    }

    int start() {
        if (streaming)
            return 0;
        for (unsigned i = 0; i < maps.size(); i++) {
            int err = queue(i);
            if (err)
                return err;
        }
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMON, &type)) {
            ALOGE("STREAMON: %s", strerror(errno));
            return -errno;
        }
        streaming = true;
        return 0;
    }

    void stop() {
        if (!streaming)
            return;
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        streaming = false;
    }

    /* The newest frame: waits for one, then takes the last of those ready */
    int grab(Frame *f) {
        struct pollfd p = {fd, POLLIN, 0};
        int n = poll(&p, 1, kFrameTimeoutMs);
        if (n <= 0) {
            ALOGE("no frame within %d ms", kFrameTimeoutMs);
            return n < 0 ? -errno : -ETIMEDOUT;
        }
        f->index = -1;
        for (;;) {
            struct v4l2_buffer b = {};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            if (ioctl(fd, VIDIOC_DQBUF, &b)) {
                if (errno == EAGAIN && f->index >= 0)
                    break;
                ALOGE("DQBUF: %s", strerror(errno));
                return -errno;
            }
            if (b.index >= maps.size()) {
                ALOGE("DQBUF bad index %u (maps=%zu)", b.index, maps.size());
                return -EIO;
            }
            if (f->index >= 0)
                queue(f->index);
            f->index = b.index;
            f->timestamp = b.timestamp.tv_sec * 1000000000LL + b.timestamp.tv_usec * 1000LL;
        }
        const uint8_t *base = maps[f->index].p;
        f->y = base;
        f->u = base + kWidth * kHeight;
        f->v = f->u + kWidth * kHeight / 4;
        return 0;
    }

    int queue(int index) {
        struct v4l2_buffer b = {};
        b.index = index;
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_QBUF, &b)) {
            ALOGE("QBUF %d: %s", index, strerror(errno));
            return -errno;
        }
        return 0;
    }

  private:
    struct Map {
        uint8_t *p;
        size_t len;
    };
    int fd = -1;
    bool streaming = false;
    std::vector<Map> maps;
};

/* ---- conversions ------------------------------------------------------------------------- */

/* I420 planes and strides */
struct Planes {
    const uint8_t *y, *u, *v;
    int ys, cs, w, h;
};

class Scratch {
  public:
    /* the frame at w x h: itself, or scaled into a buffer kept for the size */
    Planes at(const Frame &f, int w, int h) {
        Planes full = {f.y, f.u, f.v, kWidth, kWidth / 2, kWidth, kHeight};
        if (w == kWidth && h == kHeight)
            return full;
        std::vector<uint8_t> &b = scaled[w];
        b.resize(w * h * 3 / 2);
        uint8_t *y = b.data(), *u = y + w * h, *v = u + w * h / 4;
        libyuv::I420Scale(f.y, kWidth, f.u, kWidth / 2, f.v, kWidth / 2, kWidth, kHeight,
                          y, w, u, w / 2, v, w / 2, w, h, libyuv::kFilterBox);
        return {y, u, v, w, w / 2, w, h};
    }

    std::vector<uint8_t> &buffer(int which, size_t size) {
        std::vector<uint8_t> &b = work[which];
        b.resize(size);
        return b;
    }

  private:
    std::map<int, std::vector<uint8_t>> scaled;     /* by width */
    std::vector<uint8_t> work[2];
};

int fillRgba(buffer_handle_t handle, const Planes &p) {
    struct vita_handle *vh = vita_handle(handle);
    void *base;
    if (!vh || vh->format != HAL_PIXEL_FORMAT_RGBA_8888 || vh->width != p.w ||
        vh->height != p.h) {
        ALOGE("RGBA buffer does not match %dx%d", p.w, p.h);
        return -EINVAL;
    }
    int err = gralloc->lock(gralloc, handle, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0, p.w, p.h, &base);
    if (err)
        return err;
    /* libyuv's ABGR is R, G, B, A in memory */
    libyuv::I420ToABGR(p.y, p.ys, p.u, p.cs, p.v, p.cs, (uint8_t *)base, vh->stride * 4, p.w,
                       p.h);
    return gralloc->unlock(gralloc, handle);
}

int fillYuv(buffer_handle_t handle, const Planes &p) {
    struct android_ycbcr ycbcr;
    int err = gralloc->lock_ycbcr(gralloc, handle, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0, p.w, p.h,
                                  &ycbcr);
    if (err)
        return err;
    if (ycbcr.chroma_step != 1) {
        ALOGE("YCbCr buffer with chroma step %zu", ycbcr.chroma_step);
        gralloc->unlock(gralloc, handle);
        return -EINVAL;
    }
    libyuv::I420Copy(p.y, p.ys, p.u, p.cs, p.v, p.cs, (uint8_t *)ycbcr.y, ycbcr.ystride,
                     (uint8_t *)ycbcr.cb, ycbcr.cstride, (uint8_t *)ycbcr.cr, ycbcr.cstride, p.w,
                     p.h);
    return gralloc->unlock(gralloc, handle);
}

struct JpegError {
    struct jpeg_error_mgr mgr;
    jmp_buf jump;
};

void jpegErrorExit(j_common_ptr c) {
    char msg[JMSG_LENGTH_MAX];
    c->err->format_message(c, msg);
    ALOGE("JPEG: %s", msg);
    longjmp(((JpegError *)c->err)->jump, 1);
}

/* p (BT.601 limited range) as a JFIF JPEG, full range, into out; its size or a negative error */
long encodeJpeg(const Planes &p, int quality, uint8_t *out, size_t outSize, Scratch &s) {
    /* JFIF's YCbCr is full range: stretch the planes through tables */
    static uint8_t yLut[256], cLut[256];
    if (!yLut[255]) {
        for (int i = 0; i < 256; i++) {
            int y = ((i - 16) * 255 + 109) / 219, c = ((i - 128) * 255 + 112) / 224 + 128;
            yLut[i] = y < 0 ? 0 : y > 255 ? 255 : y;
            cLut[i] = c < 0 ? 0 : c > 255 ? 255 : c;
        }
    }
    std::vector<uint8_t> &full = s.buffer(1, p.w * p.h * 3 / 2);
    uint8_t *y = full.data(), *u = y + p.w * p.h, *v = u + p.w * p.h / 4;
    for (int r = 0; r < p.h; r++)
        for (int c = 0; c < p.w; c++)
            y[r * p.w + c] = yLut[p.y[r * p.ys + c]];
    for (int r = 0; r < p.h / 2; r++)
        for (int c = 0; c < p.w / 2; c++) {
            u[r * p.w / 2 + c] = cLut[p.u[r * p.cs + c]];
            v[r * p.w / 2 + c] = cLut[p.v[r * p.cs + c]];
        }

    /* Try Venezia hardware JPEG encoder (0x1c5) for 16-aligned frames */
    if ((p.w & 15) == 0 && (p.h & 15) == 0 && outSize >= 256) {
        int vfd = open("/dev/vita-venezia", O_RDWR | O_CLOEXEC);
        if (vfd >= 0) {
            int comp = 256 - (quality * 2);
            if (comp < 16) comp = 16;
            if (comp > 240) comp = 240;
            struct vita_vnz_jpeg_encode enc = {};
            enc.in_buf = (uintptr_t)full.data();
            enc.in_size = (uint32_t)full.size();
            enc.valid_w = (uint16_t)p.w;
            enc.valid_h = (uint16_t)p.h;
            enc.frame_w = (uint16_t)p.w;
            enc.frame_h = (uint16_t)p.h;
            enc.pixel_format = VITA_VNZ_JPEG_FMT_YUV420;
            enc.compression = (uint8_t)comp;
            enc.header_mode = 0;
            enc.out_buf = (uintptr_t)out;
            enc.out_size = (uint32_t)(outSize & ~255u);
            int rc = ioctl(vfd, VITA_VNZ_IOC_JPEG_ENCODE, &enc);
            close(vfd);
            if (rc == 0 && enc.out_size > 2 && out[0] == 0xff && out[1] == 0xd8)
                return (long)enc.out_size;
        }
    }

    struct jpeg_compress_struct c;
    JpegError err;
    unsigned char *mem = nullptr;
    unsigned long memSize = 0;
    c.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = jpegErrorExit;
    if (setjmp(err.jump)) {
        jpeg_destroy_compress(&c);
        free(mem);
        return -EIO;
    }
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &mem, &memSize);
    c.image_width = p.w;
    c.image_height = p.h;
    c.input_components = 3;
    c.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&c);
    jpeg_set_colorspace(&c, JCS_YCbCr);
    jpeg_set_quality(&c, quality, TRUE);
    c.raw_data_in = TRUE;
    c.dct_method = JDCT_IFAST;
    c.comp_info[0].h_samp_factor = 2;
    c.comp_info[0].v_samp_factor = 2;
    for (int i = 1; i < 3; i++) {
        c.comp_info[i].h_samp_factor = 1;
        c.comp_info[i].v_samp_factor = 1;
    }
    jpeg_start_compress(&c, TRUE);
    JSAMPROW yRows[16], uRows[8], vRows[8];
    JSAMPARRAY planes[3] = {yRows, uRows, vRows};
    while (c.next_scanline < c.image_height) {
        int top = c.next_scanline;
        for (int i = 0; i < 16; i++)
            yRows[i] = y + std::min(top + i, p.h - 1) * p.w;
        for (int i = 0; i < 8; i++) {
            int r = std::min(top / 2 + i, p.h / 2 - 1);
            uRows[i] = u + r * p.w / 2;
            vRows[i] = v + r * p.w / 2;
        }
        jpeg_write_raw_data(&c, planes, 16);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);

    long size = memSize;
    if (memSize > outSize) {
        ALOGE("JPEG of %lu bytes over the buffer's %zu", memSize, outSize);
        size = -ENOSPC;
    } else {
        memcpy(out, mem, memSize);
    }
    free(mem);
    return size;
}

int fillJpeg(buffer_handle_t handle, const Planes &frame, int quality, int orientation,
             Scratch &s) {
    struct vita_handle *vh = vita_handle(handle);
    if (!vh || vh->format != HAL_PIXEL_FORMAT_BLOB || vh->width < (int)sizeof(camera3_jpeg_blob)) {
        ALOGE("not a BLOB buffer");
        return -EINVAL;
    }
    Planes p = frame;
    libyuv::RotationMode mode = orientation == 90 ? libyuv::kRotate90 :
                                orientation == 180 ? libyuv::kRotate180 :
                                orientation == 270 ? libyuv::kRotate270 : libyuv::kRotate0;
    if (mode != libyuv::kRotate0) {
        int w = mode == libyuv::kRotate180 ? p.w : p.h, h = mode == libyuv::kRotate180 ? p.h : p.w;
        std::vector<uint8_t> &b = s.buffer(0, w * h * 3 / 2);
        uint8_t *y = b.data(), *u = y + w * h, *v = u + w * h / 4;
        libyuv::I420Rotate(p.y, p.ys, p.u, p.cs, p.v, p.cs, y, w, u, w / 2, v, w / 2, p.w, p.h,
                           mode);
        p = {y, u, v, w, w / 2, w, h};
    }
    void *base;
    int err = gralloc->lock(gralloc, handle, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0, vh->width, 1,
                            &base);
    if (err)
        return err;
    size_t room = vh->width - sizeof(camera3_jpeg_blob);
    long size = encodeJpeg(p, quality, (uint8_t *)base, room, s);
    if (size >= 0) {
        camera3_jpeg_blob blob = {CAMERA3_JPEG_BLOB_ID, (uint32_t)size};
        memcpy((uint8_t *)base + room, &blob, sizeof(blob));
    }
    gralloc->unlock(gralloc, handle);
    return size < 0 ? (int)size : 0;
}

/* ---- the device -------------------------------------------------------------------------- */

struct Request {
    uint32_t frame;
    camera_metadata_t *settings;
    std::vector<camera3_stream_buffer_t> buffers;
};

class Camera;

struct CameraInfo {
    std::string path;
    bool front;
    camera_metadata_t *info;
    Camera *open;
};
std::vector<CameraInfo> cameras;
std::mutex camerasLock;

class Camera {
  public:
    camera3_device_t dev;

    Camera(int id) : id(id) {
        memset(&dev, 0, sizeof(dev));
        dev.common.tag = HARDWARE_DEVICE_TAG;
        dev.common.version = CAMERA_DEVICE_API_VERSION_3_2;
        dev.common.close = closeDevice;
        dev.ops = &kOps;
        dev.priv = this;
    }

    ~Camera() {
        for (auto t : templates)
            if (t)
                free_camera_metadata(t);
        if (lastSettings)
            free_camera_metadata(lastSettings);
    }

    int open() { return node.open(cameras[id].path.c_str()); }

  private:
    static Camera *of(const camera3_device_t *d) { return (Camera *)d->priv; }

    static int initialize(const camera3_device_t *d, const camera3_callback_ops_t *cb) {
        Camera *c = of(d);
        c->callbacks = cb;
        c->worker = std::thread(&Camera::run, c);
        return 0;
    }

    static int configureStreams(const camera3_device_t *d, camera3_stream_configuration_t *list) {
        if (!list || !list->streams || !list->num_streams)
            return -EINVAL;
        for (uint32_t i = 0; i < list->num_streams; i++) {
            camera3_stream_t *s = list->streams[i];
            bool size = false, format = false;
            for (const Size &z : kSizes)
                size |= (int)s->width == z.w && (int)s->height == z.h;
            for (int f : kFormats)
                format |= s->format == f;
            if (s->stream_type != CAMERA3_STREAM_OUTPUT || !size || !format) {
                ALOGE("stream %u: type %d format 0x%x %ux%u not offered", i, s->stream_type,
                      s->format, s->width, s->height);
                return -EINVAL;
            }
        }
        for (uint32_t i = 0; i < list->num_streams; i++) {
            camera3_stream_t *s = list->streams[i];
            s->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
            s->max_buffers = kMaxBuffersPerStream;
        }
        (void)d;
        return 0;
    }

    static const camera_metadata_t *defaultSettings(const camera3_device_t *d, int type) {
        Camera *c = of(d);
        if (type < 1 || type >= CAMERA3_TEMPLATE_COUNT)
            return nullptr;
        std::lock_guard<std::mutex> l(c->lock);
        if (!c->templates[type])
            c->templates[type] = requestTemplate(type);
        return c->templates[type];
    }

    static int processCaptureRequest(const camera3_device_t *d, camera3_capture_request_t *r) {
        Camera *c = of(d);
        if (!r || !r->num_output_buffers || !r->output_buffers || r->input_buffer)
            return -EINVAL;
        std::lock_guard<std::mutex> l(c->lock);
        if (r->settings) {
            if (c->lastSettings)
                free_camera_metadata(c->lastSettings);
            c->lastSettings = clone_camera_metadata(r->settings);
        } else if (!c->lastSettings) {
            ALOGE("request %u: no settings, none before", r->frame_number);
            return -EINVAL;
        }
        Request q;
        q.frame = r->frame_number;
        q.settings = clone_camera_metadata(c->lastSettings);
        q.buffers.assign(r->output_buffers, r->output_buffers + r->num_output_buffers);
        c->queue.push_back(q);
        c->cv.notify_all();
        return 0;
    }

    static void dump(const camera3_device_t *d, int fd) {
        Camera *c = of(d);
        std::lock_guard<std::mutex> l(c->lock);
        dprintf(fd, "camera %d (%s): %zu queued, %u done, %u failed\n", c->id,
                cameras[c->id].front ? "front" : "back", c->queue.size(), c->done, c->failed);
    }

    static int flush(const camera3_device_t *d) {
        Camera *c = of(d);
        std::unique_lock<std::mutex> l(c->lock);
        std::deque<Request> pending;
        pending.swap(c->queue);
        l.unlock();
        for (auto &q : pending)
            c->fail(q, CAMERA3_MSG_ERROR_REQUEST);
        l.lock();
        c->cv.wait(l, [c] { return !c->busy; });
        return 0;
    }

    static int closeDevice(hw_device_t *d) {
        Camera *c = of((camera3_device_t *)d);
        {
            std::lock_guard<std::mutex> l(c->lock);
            c->stopping = true;
            c->cv.notify_all();
        }
        if (c->worker.joinable())
            c->worker.join();
        for (auto &q : c->queue)
            c->fail(q, CAMERA3_MSG_ERROR_REQUEST);
        c->node.close();
        {
            std::lock_guard<std::mutex> l(camerasLock);
            cameras[c->id].open = nullptr;
        }
        delete c;
        return 0;
    }

    void run() {
        Scratch scratch;
        for (;;) {
            Request q;
            {
                std::unique_lock<std::mutex> l(lock);
                cv.wait(l, [this] { return stopping || !queue.empty(); });
                if (stopping)
                    return;
                q = queue.front();
                queue.pop_front();
                busy = true;
            }
            process(q, scratch);
            std::lock_guard<std::mutex> l(lock);
            busy = false;
            cv.notify_all();
        }
    }

    void process(Request &q, Scratch &scratch) {
        Frame f;
        int err = node.start();
        if (!err)
            err = node.grab(&f);
        if (err) {
            fail(q, CAMERA3_MSG_ERROR_REQUEST);
            return;
        }

        camera3_notify_msg_t shutter = {};
        shutter.type = CAMERA3_MSG_SHUTTER;
        shutter.message.shutter.frame_number = q.frame;
        shutter.message.shutter.timestamp = f.timestamp;
        callbacks->notify(callbacks, &shutter);

        camera_metadata_ro_entry_t e;
        int quality = 90, orientation = 0;
        if (!find_camera_metadata_ro_entry(q.settings, ANDROID_JPEG_QUALITY, &e) && e.count)
            quality = e.data.u8[0];
        if (!find_camera_metadata_ro_entry(q.settings, ANDROID_JPEG_ORIENTATION, &e) && e.count)
            orientation = ((e.data.i32[0] % 360) + 360) % 360;

        for (auto &b : q.buffers) {
            int r = waitFence(b);
            if (!r) {
                Planes p = scratch.at(f, b.stream->width, b.stream->height);
                switch (b.stream->format) {
                case HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED:
                    r = fillRgba(*b.buffer, p);
                    break;
                case HAL_PIXEL_FORMAT_YCbCr_420_888:
                    r = fillYuv(*b.buffer, p);
                    break;
                case HAL_PIXEL_FORMAT_BLOB:
                    r = fillJpeg(*b.buffer, p, quality, orientation, scratch);
                    break;
                default:
                    r = -EINVAL;
                }
            }
            if (r) {
                ALOGE("request %u: buffer of format 0x%x: %d", q.frame, b.stream->format, r);
                notifyError(q.frame, b.stream, CAMERA3_MSG_ERROR_BUFFER);
            }
            b.status = r ? CAMERA3_BUFFER_STATUS_ERROR : CAMERA3_BUFFER_STATUS_OK;
            b.release_fence = -1;
        }
        node.queue(f.index);

        Meta m;
        m.addAll(q.settings);
        m.add<int64_t>(ANDROID_SENSOR_TIMESTAMP, {f.timestamp});
        m.add<int64_t>(ANDROID_SENSOR_FRAME_DURATION, {kFrameNs});
        m.add<uint8_t>(ANDROID_CONTROL_AE_STATE, {ANDROID_CONTROL_AE_STATE_CONVERGED});
        m.add<uint8_t>(ANDROID_CONTROL_AF_STATE, {ANDROID_CONTROL_AF_STATE_INACTIVE});
        m.add<uint8_t>(ANDROID_CONTROL_AWB_STATE, {ANDROID_CONTROL_AWB_STATE_CONVERGED});
        m.add<uint8_t>(ANDROID_FLASH_STATE, {ANDROID_FLASH_STATE_UNAVAILABLE});
        m.add<uint8_t>(ANDROID_LENS_STATE, {ANDROID_LENS_STATE_STATIONARY});
        m.add<uint8_t>(ANDROID_REQUEST_PIPELINE_DEPTH, {2});
        camera_metadata_t *result = m.build();

        camera3_capture_result_t r = {};
        r.frame_number = q.frame;
        r.result = result;
        r.num_output_buffers = q.buffers.size();
        r.output_buffers = q.buffers.data();
        r.partial_result = 1;
        callbacks->process_capture_result(callbacks, &r);
        free_camera_metadata(result);
        free_camera_metadata(q.settings);
        std::lock_guard<std::mutex> l(lock);
        done++;
    }

    int waitFence(camera3_stream_buffer_t &b) {
        if (b.acquire_fence < 0)
            return 0;
        int r = sync_wait(b.acquire_fence, kFenceTimeoutMs);
        close(b.acquire_fence);
        b.acquire_fence = -1;
        if (r)
            ALOGE("acquire fence: %s", strerror(errno));
        return r ? -ETIMEDOUT : 0;
    }

    void notifyError(uint32_t frame, camera3_stream_t *stream, int code) {
        camera3_notify_msg_t m = {};
        m.type = CAMERA3_MSG_ERROR;
        m.message.error.frame_number = frame;
        m.message.error.error_stream = stream;
        m.message.error.error_code = code;
        callbacks->notify(callbacks, &m);
    }

    /* The request ends without a result; its buffers go back unfilled */
    void fail(Request &q, int code) {
        notifyError(q.frame, nullptr, code);
        for (auto &b : q.buffers) {
            b.status = CAMERA3_BUFFER_STATUS_ERROR;
            b.release_fence = b.acquire_fence;
            b.acquire_fence = -1;
        }
        camera3_capture_result_t r = {};
        r.frame_number = q.frame;
        r.num_output_buffers = q.buffers.size();
        r.output_buffers = q.buffers.data();
        callbacks->process_capture_result(callbacks, &r);
        free_camera_metadata(q.settings);
        std::lock_guard<std::mutex> l(lock);
        failed++;
    }

    static camera3_device_ops_t kOps;

    int id;
    Node node;
    const camera3_callback_ops_t *callbacks = nullptr;
    std::thread worker;
    std::mutex lock;
    std::condition_variable cv;
    std::deque<Request> queue;
    bool busy = false, stopping = false;
    camera_metadata_t *templates[CAMERA3_TEMPLATE_COUNT] = {};
    camera_metadata_t *lastSettings = nullptr;
    unsigned done = 0, failed = 0;
};

camera3_device_ops_t Camera::kOps = {
    .initialize = Camera::initialize,
    .configure_streams = Camera::configureStreams,
    .register_stream_buffers = nullptr,
    .construct_default_request_settings = Camera::defaultSettings,
    .process_capture_request = Camera::processCaptureRequest,
    .get_metadata_vendor_tag_ops = nullptr,
    .dump = Camera::dump,
    .flush = Camera::flush,
    .reserved = {},
};

/* ---- the module -------------------------------------------------------------------------- */

/* The vita-camera nodes, back camera first */
void findCameras() {
    static std::once_flag once;
    std::call_once(once, [] {
        const hw_module_t *m;
        LOG_ALWAYS_FATAL_IF(hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &m), "no gralloc");
        gralloc = (const gralloc_module_t *)m;
        LOG_ALWAYS_FATAL_IF(!gralloc->lock_ycbcr, "gralloc without lock_ycbcr");

        for (int back = 1; back >= 0; back--)
            for (int n = 0; n < 8; n++) {
                char path[32];
                snprintf(path, sizeof(path), "/dev/video%d", n);
                int fd = open(path, O_RDWR | O_CLOEXEC);
                if (fd < 0)
                    continue;
                struct v4l2_capability cap = {};
                bool match = !ioctl(fd, VIDIOC_QUERYCAP, &cap) &&
                             !strcmp((char *)cap.driver, "vita-camera") &&
                             !strcmp((char *)cap.card,
                                     back ? "vita-camera-back" : "vita-camera-front");
                close(fd);
                if (match)
                    cameras.push_back({path, !back, staticInfo(!back), nullptr});
            }
        ALOGI("%zu cameras", cameras.size());
    });
}

int getNumberOfCameras() {
    findCameras();
    return cameras.size();
}

int getCameraInfo(int id, struct camera_info *info) {
    findCameras();
    if (id < 0 || id >= (int)cameras.size() || !info)
        return -EINVAL;
    static char ids[2][2] = {"0", "1"};
    static char *conflicts[2][1] = {{ids[1]}, {ids[0]}};
    memset(info, 0, sizeof(*info));
    info->facing = cameras[id].front ? CAMERA_FACING_FRONT : CAMERA_FACING_BACK;
    info->orientation = 0;
    info->device_version = CAMERA_DEVICE_API_VERSION_3_2;
    info->static_camera_characteristics = cameras[id].info;
    /* both cameras capture into one SRAM: one at a time */
    info->resource_cost = 100;
    info->conflicting_devices = cameras.size() > 1 ? conflicts[id] : nullptr;
    info->conflicting_devices_length = cameras.size() > 1 ? 1 : 0;
    return 0;
}

int setCallbacks(const camera_module_callbacks_t *) {
    return 0;
}

int setTorchMode(const char *, bool) {
    return -ENOSYS;
}

int openCamera(const hw_module_t *module, const char *name, hw_device_t **device) {
    findCameras();
    char *end;
    long id = strtol(name, &end, 10);
    if (*end || id < 0 || id >= (long)cameras.size())
        return -EINVAL;
    std::lock_guard<std::mutex> l(camerasLock);
    if (cameras[id].open)
        return -EBUSY;
    Camera *c = new Camera(id);
    int err = c->open();
    if (err) {
        ALOGE("camera %ld: %s", id, strerror(-err));
        delete c;
        return err;
    }
    c->dev.common.module = const_cast<hw_module_t *>(module);
    cameras[id].open = c;
    *device = &c->dev.common;
    return 0;
}

hw_module_methods_t methods = {
    .open = openCamera,
};

}  // namespace

extern "C" {
__attribute__((visibility("default"))) camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "PlayStation Vita cameras",
        .author = "The LineageOS Vita port",
        .methods = &methods,
        .dso = nullptr,
        .reserved = {},
    },
    .get_number_of_cameras = getNumberOfCameras,
    .get_camera_info = getCameraInfo,
    .set_callbacks = setCallbacks,
    .get_vendor_tag_ops = nullptr,
    .open_legacy = nullptr,
    .set_torch_mode = setTorchMode,
    .init = nullptr,
    .reserved = {},
};
}
