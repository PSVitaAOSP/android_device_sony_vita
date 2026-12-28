/*
 * OMX.sony.vita.avc.decoder: see VipAvcDecoder.h.
 *
 * The component's looper does all V4L2 work; a poll thread only watches the device and posts a
 * driver event, then waits for the looper to have handled it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
//#define LOG_NDEBUG 0
#define LOG_TAG "VipAvcDecoder"
#include <utils/Log.h>

#include "VipAvcDecoder.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include <hardware/gralloc.h>
#include <media/hardware/HardwareAPI.h>
#include <media/stagefright/foundation/ADebug.h>
#include <system/graphics.h>

#include "vita_handle.h"

namespace android {

const char VipAvcDecoder::kName[] = "OMX.sony.vita.avc.decoder";
const char VipAvcDecoder::kRole[] = "video_decoder.avc";

// The VIP decodes up to 1920x1088 with the frame memory of a level 4.1 DPB there
static const CodecProfileLevel kProfileLevels[] = {
    { OMX_VIDEO_AVCProfileConstrainedBaseline, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileBaseline, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileMain, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileConstrainedHigh, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileHigh, OMX_VIDEO_AVCLevel41 },
};

static const uint32_t kNumInputBuffers = 4;
static const uint32_t kInputBufferSize = 512 * 1024;
// the units keep their own references: graphic buffers (CDRAM) three for ping-pong headroom,
// byte buffers four
static const uint32_t kNumGraphicBuffers = 4;
static const uint32_t kNumOutputBuffers = 4;
static const uint32_t kNumDriverOutput = 4;      // V4L2 OUTPUT buffers
static const uint32_t kNumByteCapture = 3;       // V4L2 CAPTURE buffers for byte buffers (CMA)

template<class T>
static void InitOMXParams(T *params) {
    params->nSize = sizeof(T);
    params->nVersion.s.nVersionMajor = 1;
    params->nVersion.s.nVersionMinor = 0;
    params->nVersion.s.nRevision = 0;
    params->nVersion.s.nStep = 0;
}

static int openVip() {
    static int sCachedIndex = -1;
    char path[64], name[32];

    if (sCachedIndex >= 0) {
        snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", sCachedIndex);
        int f = open(path, O_RDONLY | O_CLOEXEC);
        if (f >= 0) {
            ssize_t n = read(f, name, sizeof(name) - 1);
            close(f);
            if (n >= 8 && !strncmp(name, "vita-vip", 8)) {
                snprintf(path, sizeof(path), "/dev/video%d", sCachedIndex);
                int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
                if (fd >= 0) {
                    return fd;
                }
            }
        }
        sCachedIndex = -1;
    }

    for (int i = 0; i < 16; i++) {
        snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
        int f = open(path, O_RDONLY | O_CLOEXEC);
        if (f < 0) {
            continue;
        }
        ssize_t n = read(f, name, sizeof(name) - 1);
        close(f);
        if (n < 8 || strncmp(name, "vita-vip", 8)) {
            continue;
        }
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            ALOGE("%s: %s", path, strerror(errno));
        } else {
            sCachedIndex = i;
        }
        return fd;
    }
    ALOGE("no vita-vip video device");
    return -1;
}

VipAvcDecoder::VipAvcDecoder(
        const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
        OMX_COMPONENTTYPE **component)
    : VipVideoDecoder(name, kRole, OMX_VIDEO_CodingAVC, kProfileLevels,
                      NELEM(kProfileLevels), 320, 240, callbacks, appData, component),
      mFd(-1),
      mNative(false),
      mError(false),
      mHeader(false),
      mOutputOn(false),
      mCaptureOn(false),
      mCapDone(false),
      mInputEos(false),
      mOutputEos(false),
      mLastPending(false),
      mSourceChange(false),
      mOutQueued(0),
      mOutQueuedMask(0),
      mCapQueued(0),
      mCapStride(0),
      mThreadStarted(false),
      mPollExit(false),
      mPollIdle(false),
      mEventPending(false),
      mPollEvents(POLLPRI),
      mGeneration(0) {
    mWake[0] = mWake[1] = -1;
    initPorts(1, kNumInputBuffers, kInputBufferSize, 2, kNumOutputBuffers,
              "video/avc");
    pthread_mutex_init(&mPollLock, NULL);
    pthread_cond_init(&mPollCond, NULL);

    mFd = openVip();
    if (mFd < 0) {
        return;
    }
    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    if (!xioctl(VIDIOC_SUBSCRIBE_EVENT, &sub, "SUBSCRIBE source change")) {
        return;
    }
    sub.type = V4L2_EVENT_EOS;
    if (!xioctl(VIDIOC_SUBSCRIBE_EVENT, &sub, "SUBSCRIBE EOS")) {
        return;
    }
    if (pipe2(mWake, O_CLOEXEC | O_NONBLOCK) || pthread_create(&mThread, NULL, pollThread, this)) {
        ALOGE("poll thread: %s", strerror(errno));
        return;
    }
    mThreadStarted = true;
}

VipAvcDecoder::~VipAvcDecoder() {
    if (mThreadStarted) {
        pthread_mutex_lock(&mPollLock);
        mPollExit = true;
        pthread_cond_signal(&mPollCond);
        pthread_mutex_unlock(&mPollLock);
        wake();
        pthread_join(mThread, NULL);
    }
    if (mFd >= 0) {
        stopOutput();
        stopCapture();
        freeCapture();
        for (size_t i = 0; i < mOutMaps.size(); i++) {
            munmap(mOutMaps[i].ptr, mOutMaps[i].len);
        }
        close(mFd);
    }
    for (int i = 0; i < 2; i++) {
        if (mWake[i] >= 0) {
            close(mWake[i]);
        }
    }
    pthread_cond_destroy(&mPollCond);
    pthread_mutex_destroy(&mPollLock);
}

OMX_ERRORTYPE VipAvcDecoder::initCheck() const {
    return mFd >= 0 && mThreadStarted ? OMX_ErrorNone : OMX_ErrorInsufficientResources;
}

bool VipAvcDecoder::xioctl(unsigned long request, void *arg, const char *what) {
    if (ioctl(mFd, request, arg) < 0) {
        ALOGE("%s: %s", what, strerror(errno));
        return false;
    }
    return true;
}

void VipAvcDecoder::fail(const char *what) {
    ALOGE("stopped: %s", what);
    mError = true;
    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
}

/* ---- the poll thread ---- */

void *VipAvcDecoder::pollThread(void *me) {
    static_cast<VipAvcDecoder *>(me)->pollLoop();
    return NULL;
}

/*
 * Waits on the driver for what the looper asked (pollEvents), posts what it saw and waits for
 * the looper to have handled it. With nothing queued the driver's poll reports only an error:
 * then it waits for the queues to change first.
 */
void VipAvcDecoder::pollLoop() {
    unsigned idleAt = 0;

    pthread_mutex_lock(&mPollLock);
    for (;;) {
        while (!mPollExit && (mEventPending || (mPollIdle && idleAt == mGeneration))) {
            pthread_cond_wait(&mPollCond, &mPollLock);
        }
        if (mPollExit) {
            break;
        }
        mPollIdle = false;
        unsigned generation = mGeneration;
        struct pollfd p[2] = {
            { mFd, mPollEvents, 0 },
            { mWake[0], POLLIN, 0 },
        };
        pthread_mutex_unlock(&mPollLock);

        int n = poll(p, 2, -1);

        pthread_mutex_lock(&mPollLock);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ALOGE("poll: %s", strerror(errno));
            break;
        }
        if (p[1].revents) {
            char v[16];
            while (read(mWake[0], v, sizeof(v)) > 0) {
            }
        }
        if (p[0].revents & (POLLIN | POLLOUT | POLLPRI)) {
            mEventPending = true;
            postDriverEvent();
        } else if (p[0].revents & POLLERR) {
            mPollIdle = true;
            idleAt = generation;
        }
    }
    pthread_mutex_unlock(&mPollLock);
}

/*
 * What the driver can still report: OUTPUT buffers back only when all are queued
 * (reclaimOutput() already drains completed OUTPUT buffers on onQueueFilled() and POLLIN),
 * pictures until CAPTURE's LAST buffer (V4L2 reports POLLIN for good after it), events always.
 */
short VipAvcDecoder::pollEvents() const {
    short events = POLLPRI;

    if (mOutQueued && mOutFree.isEmpty()) {
        events |= POLLOUT;
    }
    if (mCaptureOn && !mCapDone) {
        events |= POLLIN;
    }
    return events;
}

/* the queues may have changed: wake the poll thread only if its mask changed or it went idle */
void VipAvcDecoder::rearm() {
    pthread_mutex_lock(&mPollLock);
    short ev = pollEvents();
    bool needWake = (ev != mPollEvents) || mPollIdle;
    mPollEvents = ev;
    mGeneration++;
    if (needWake) {
        pthread_cond_signal(&mPollCond);
    }
    pthread_mutex_unlock(&mPollLock);
    if (needWake) {
        wake();
    }
}

/* the poll thread leaves poll(); a full pipe has a wake pending already */
void VipAvcDecoder::wake() {
    char one = 1;

    if (write(mWake[1], &one, 1) != 1 && errno != EAGAIN) {
        ALOGE("wake: %s", strerror(errno));
    }
}

/* ---- OUTPUT: the input port's access units ---- */

bool VipAvcDecoder::setupOutput() {
    struct v4l2_format f;
    memset(&f, 0, sizeof(f));
    f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    f.fmt.pix.width = mWidth;
    f.fmt.pix.height = mHeight;
    f.fmt.pix.sizeimage = editPortInfo(kInputPortIndex)->mDef.nBufferSize;
    if (!xioctl(VIDIOC_S_FMT, &f, "S_FMT OUTPUT")) {
        return false;
    }
    if (f.fmt.pix.sizeimage < editPortInfo(kInputPortIndex)->mDef.nBufferSize) {
        ALOGE("OUTPUT buffers of %u bytes for input buffers of %u", f.fmt.pix.sizeimage,
              editPortInfo(kInputPortIndex)->mDef.nBufferSize);
        return false;
    }

    struct v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    rb.memory = V4L2_MEMORY_MMAP;
    rb.count = kNumDriverOutput;
    if (!xioctl(VIDIOC_REQBUFS, &rb, "REQBUFS OUTPUT")) {
        return false;
    }
    for (uint32_t i = 0; i < rb.count; i++) {
        struct v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (!xioctl(VIDIOC_QUERYBUF, &b, "QUERYBUF OUTPUT")) {
            return false;
        }
        Mapping m;
        m.len = b.length;
        m.ptr = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, mFd, b.m.offset);
        if (m.ptr == MAP_FAILED) {
            ALOGE("mmap OUTPUT: %s", strerror(errno));
            return false;
        }
        mOutMaps.push(m);
        mOutFree.push(i);
    }
    return startOutput();
}

bool VipAvcDecoder::startOutput() {
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;

    mOutputOn = xioctl(VIDIOC_STREAMON, &type, "STREAMON OUTPUT");
    return mOutputOn;
}

/* a seek: the driver drops the units' stream; the buffers are all ours again */
void VipAvcDecoder::stopOutput() {
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;

    if (mOutMaps.isEmpty()) {
        return;
    }
    xioctl(VIDIOC_STREAMOFF, &type, "STREAMOFF OUTPUT");
    mOutputOn = false;
    mOutFree.clear();
    for (size_t i = 0; i < mOutMaps.size(); i++) {
        mOutFree.push(i);
    }
    mOutQueued = 0;
    mOutQueuedMask = 0;
    mInputEos = false;
}

void VipAvcDecoder::reclaimOutput() {
    struct v4l2_buffer b;

    for (;;) {
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        b.memory = V4L2_MEMORY_MMAP;
        if (ioctl(mFd, VIDIOC_DQBUF, &b) < 0) {
            if (errno != EAGAIN && errno != EINVAL) {
                fail("DQBUF OUTPUT");
            }
            return;
        }
        if (b.index >= mOutMaps.size() || b.index >= 32 ||
            !(mOutQueuedMask & (1u << b.index))) {
            continue;
        }
        mOutQueuedMask &= ~(1u << b.index);
        mOutFree.push(b.index);
        mOutQueued--;
    }
}

void VipAvcDecoder::feedInput() {
    List<BufferInfo *> &inQueue = getPortQueue(kInputPortIndex);

    if (mOutMaps.isEmpty() && !inQueue.empty() && !setupOutput()) {
        fail("OUTPUT setup");
        return;
    }
    if (!mOutMaps.isEmpty() && !mOutputOn && !inQueue.empty() && !startOutput()) {
        fail("STREAMON OUTPUT");
        return;
    }
    while (!mError && !inQueue.empty() && !mOutFree.isEmpty() && !mInputEos) {
        BufferInfo *info = *inQueue.begin();
        OMX_BUFFERHEADERTYPE *header = info->mHeader;

        if (header->nFilledLen) {
            int index = mOutFree.top();
            struct v4l2_buffer b;

            if (header->nOffset > header->nAllocLen ||
                header->nFilledLen > header->nAllocLen - header->nOffset ||
                header->nFilledLen > mOutMaps[index].len) {
                fail("an access unit past the OUTPUT buffer");
                return;
            }
            memcpy(mOutMaps[index].ptr, header->pBuffer + header->nOffset, header->nFilledLen);
            memset(&b, 0, sizeof(b));
            b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = index;
            b.bytesused = header->nFilledLen;
            b.timestamp.tv_sec = header->nTimeStamp / 1000000;
            b.timestamp.tv_usec = header->nTimeStamp % 1000000;
            if (!xioctl(VIDIOC_QBUF, &b, "QBUF OUTPUT")) {
                fail("QBUF OUTPUT");
                return;
            }
            mOutFree.pop();
            if (index >= 0 && index < 32) {
                mOutQueuedMask |= (1u << index);
            }
            mOutQueued++;
        }
        bool eos = header->nFlags & OMX_BUFFERFLAG_EOS;
        inQueue.erase(inQueue.begin());
        info->mOwnedByUs = false;
        notifyEmptyBufferDone(header);
        if (eos) {
            mInputEos = true;
            if (!mHeader || !mCaptureOn) {
                // nothing decoded yet: no LAST buffer will come
                mLastPending = true;
            } else {
                struct v4l2_decoder_cmd cmd;
                memset(&cmd, 0, sizeof(cmd));
                cmd.cmd = V4L2_DEC_CMD_STOP;
                if (!xioctl(VIDIOC_DECODER_CMD, &cmd, "DECODER_CMD STOP")) {
                    fail("DECODER_CMD STOP");
                }
            }
        }
    }
}

/* ---- CAPTURE ---- */

/*
 * At the stream's size: graphic buffers take I420, each output buffer one CAPTURE index; byte
 * buffers I420 in our own cached buffers.
 */
bool VipAvcDecoder::setupCapture() {
    PortInfo *port = editPortInfo(kOutputPortIndex);
    struct v4l2_format f;
    struct v4l2_requestbuffers rb;
    const struct vita_handle *h = NULL;

    freeCapture();
    memset(&f, 0, sizeof(f));
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (!xioctl(VIDIOC_G_FMT, &f, "G_FMT CAPTURE")) {
        return false;
    }
    memset(&rb, 0, sizeof(rb));
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (mNative) {
        if (port->mBuffers.isEmpty()) {
            return true;    // once the port has its buffers
        }
        h = vita_handle((buffer_handle_t)port->mBuffers[0].mHeader->pBuffer);
        if (!h) {
            ALOGE("output buffer 0: not a vita gralloc buffer");
            return false;
        }
        if (h->format != HAL_PIXEL_FORMAT_YCbCr_420_888) {
            ALOGE("output buffers: format %#x, not YCbCr_420_888", h->format);
            return false;
        }
        f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
        f.fmt.pix.bytesperline = h->stride;
        rb.memory = V4L2_MEMORY_DMABUF;
        rb.count = port->mBuffers.size();
    } else {
        f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
        f.fmt.pix.bytesperline = 0;
        rb.memory = V4L2_MEMORY_MMAP;
        rb.count = kNumByteCapture;
        // cached, synced at each dequeue: copied out by the CPU (V4L2_MEMORY_FLAG_NON_COHERENT)
        reinterpret_cast<uint8_t *>(&rb.reserved[1])[0] = 1;
    }
    if (!xioctl(VIDIOC_S_FMT, &f, "S_FMT CAPTURE")) {
        return false;
    }
    // the driver's rows (a multiple of 32 pixels: IFTU2's chroma rows of 16 bytes) are gralloc's
    if (h && f.fmt.pix.bytesperline != (uint32_t)h->stride) {
        ALOGE("output buffers of %u pixels a row: the driver writes %u", h->stride,
              f.fmt.pix.bytesperline);
        return false;
    }
    mCapStride = f.fmt.pix.bytesperline;
    if (!xioctl(VIDIOC_REQBUFS, &rb, "REQBUFS CAPTURE")) {
        return false;
    }
    if (mNative) {
        if (rb.count != port->mBuffers.size()) {
            ALOGE("%u CAPTURE buffers for %zu output buffers", rb.count, port->mBuffers.size());
            return false;
        }
        mCapInfo.clear();
        for (size_t i = 0; i < port->mBuffers.size(); i++) {
            mCapInfo.push(&port->mBuffers.editItemAt(i));
        }
    } else {
        for (uint32_t i = 0; i < rb.count; i++) {
            struct v4l2_buffer b;
            memset(&b, 0, sizeof(b));
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            if (!xioctl(VIDIOC_QUERYBUF, &b, "QUERYBUF CAPTURE")) {
                return false;
            }
            Mapping m;
            m.len = b.length;
            m.ptr = mmap(NULL, b.length, PROT_READ, MAP_SHARED, mFd, b.m.offset);
            if (m.ptr == MAP_FAILED) {
                ALOGE("mmap CAPTURE: %s", strerror(errno));
                return false;
            }
            mCapMaps.push(m);
            if (!xioctl(VIDIOC_QBUF, &b, "QBUF CAPTURE")) {
                return false;
            }
            mCapQueued++;
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (!xioctl(VIDIOC_STREAMON, &type, "STREAMON CAPTURE")) {
        return false;
    }
    mCaptureOn = true;
    ALOGV("CAPTURE I420 (%s), %u bytes a line", mNative ? "graphic" : "bytes", mCapStride);
    return true;
}

/* every CAPTURE buffer back from the driver */
void VipAvcDecoder::stopCapture() {
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    if (!mCaptureOn) {
        return;
    }
    xioctl(VIDIOC_STREAMOFF, &type, "STREAMOFF CAPTURE");
    mCaptureOn = false;
    mCapDone = false;
    mCapQueued = 0;
    mCapReady.clear();
    mCapTimes.clear();
    if (mNative) {
        // the driver's graphic buffers are still ours: back to the port's queue
        List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);
        for (size_t i = 0; i < mCapInfo.size(); i++) {
            BufferInfo *info = mCapInfo[i];
            bool queued = false;
            for (List<BufferInfo *>::iterator it = outQueue.begin(); it != outQueue.end(); ++it) {
                queued |= *it == info;
            }
            if (info->mOwnedByUs && !queued) {
                outQueue.push_back(info);
            }
        }
    }
}

void VipAvcDecoder::freeCapture() {
    struct v4l2_requestbuffers rb;

    stopCapture();
    for (size_t i = 0; i < mCapMaps.size(); i++) {
        munmap(mCapMaps[i].ptr, mCapMaps[i].len);
    }
    mCapMaps.clear();
    mCapInfo.clear();
    memset(&rb, 0, sizeof(rb));
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = mNative ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
    ioctl(mFd, VIDIOC_REQBUFS, &rb);
}

/* graphic buffers the client handed us go to the driver */
void VipAvcDecoder::queueGraphicBuffers() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);

    if (!mCaptureOn) {
        return;
    }
    while (!outQueue.empty()) {
        BufferInfo *info = *outQueue.begin();
        const struct vita_handle *h = vita_handle((buffer_handle_t)info->mHeader->pBuffer);
        struct v4l2_buffer b;
        size_t index;

        for (index = 0; index < mCapInfo.size() && mCapInfo[index] != info; index++) {
        }
        if (!h || index == mCapInfo.size()) {
            fail("an output buffer the CAPTURE queue does not know");
            return;
        }
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_DMABUF;
        b.index = index;
        b.m.fd = h->fd;
        b.length = h->size;
        if (!xioctl(VIDIOC_QBUF, &b, "QBUF CAPTURE")) {
            fail("QBUF CAPTURE");
            return;
        }
        outQueue.erase(outQueue.begin());   // the driver's now; still ours to the client
        mCapQueued++;
    }
}

bool VipAvcDecoder::sendOutputEos() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);

    if (mOutputEos) {
        return true;
    }
    if (outQueue.empty()) {
        return false;
    }
    BufferInfo *info = *outQueue.begin();
    outQueue.erase(outQueue.begin());
    info->mHeader->nFilledLen = 0;
    info->mHeader->nOffset = 0;
    info->mHeader->nTimeStamp = 0;
    info->mHeader->nFlags = OMX_BUFFERFLAG_EOS;
    info->mOwnedByUs = false;
    notifyFillBufferDone(info->mHeader);
    mOutputEos = true;
    return true;
}

/* the driver's pictures: graphic buffers straight back, byte buffers copied out */
void VipAvcDecoder::deliverPictures() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);
    struct v4l2_buffer b;

    while (mCaptureOn && !mError) {
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = mNative ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
        if (ioctl(mFd, VIDIOC_DQBUF, &b) < 0) {
            if (errno == EPIPE) {
                mCapDone = true;
            } else if (errno != EAGAIN) {
                fail("DQBUF CAPTURE");
            }
            break;
        }
        mCapQueued--;
        int64_t ts = (int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec;
        bool last = b.flags & V4L2_BUF_FLAG_LAST;
        bool picture = b.bytesused && !(b.flags & V4L2_BUF_FLAG_ERROR);

        if (last) {
            mCapDone = true;
        }

        if (mNative && last && !mInputEos) {
            // a new size's: the old stream's end, not the client's; the buffer stays ours
            getPortQueue(kOutputPortIndex).push_back(mCapInfo[b.index]);
        } else if (mNative) {
            BufferInfo *info = mCapInfo[b.index];
            OMX_BUFFERHEADERTYPE *header = info->mHeader;

            header->nOffset = 0;
            header->nFilledLen = picture ? editPortInfo(kOutputPortIndex)->mDef.nBufferSize : 0;
            header->nTimeStamp = picture ? ts : 0;
            header->nFlags = last ? OMX_BUFFERFLAG_EOS : 0;
            info->mOwnedByUs = false;
            notifyFillBufferDone(header);
            if (last) {
                mOutputEos = true;
            }
        } else {
            if (picture) {
                mCapReady.push(b.index);
                mCapTimes.push(ts);
            } else if (!xioctl(VIDIOC_QBUF, &b, "QBUF CAPTURE again")) {
                fail("QBUF CAPTURE");
                return;
            } else {
                mCapQueued++;
            }
            if (last && mInputEos) {
                mLastPending = true;
            }
        }
    }

    // byte buffers: each picture copied into an output buffer, in order
    while (!mNative && !mCapReady.isEmpty() && !outQueue.empty() && !mError) {
        int index = mCapReady[0];
        const uint8_t *y = (const uint8_t *)mCapMaps[index].ptr;
        size_t ySize = mCapStride * mHeight;
        BufferInfo *info = *outQueue.begin();
        OMX_BUFFERHEADERTYPE *header = info->mHeader;

        copyYV12FrameToOutputBuffer(header->pBuffer, y, y + ySize, y + ySize + ySize / 4,
                                    mCapStride, mCapStride / 2, mCapStride / 2);
        header->nOffset = 0;
        header->nFilledLen = outputBufferWidth() * outputBufferHeight() * 3 / 2;
        header->nTimeStamp = mCapTimes[0];
        header->nFlags = 0;
        outQueue.erase(outQueue.begin());
        info->mOwnedByUs = false;
        notifyFillBufferDone(header);
        mCapReady.removeAt(0);
        mCapTimes.removeAt(0);

        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = index;
        if (!xioctl(VIDIOC_QBUF, &b, "QBUF CAPTURE again")) {
            fail("QBUF CAPTURE");
            return;
        }
        mCapQueued++;
    }
    if (mLastPending && mCapReady.isEmpty() && sendOutputEos()) {
        mLastPending = false;
    }
}

void VipAvcDecoder::handleEvents() {
    struct v4l2_event ev;

    while (!mError && ioctl(mFd, VIDIOC_DQEVENT, &ev) == 0) {
        if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
            mSourceChange = true;
        }
    }
}

/* the stream's (new) size: CAPTURE again, the port reconfigured if its buffers do not fit */
void VipAvcDecoder::applySourceChange() {
    {
        struct v4l2_format f;
        struct v4l2_selection sel;
        memset(&f, 0, sizeof(f));
        f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        memset(&sel, 0, sizeof(sel));
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        if (!xioctl(VIDIOC_G_FMT, &f, "G_FMT CAPTURE") ||
                !xioctl(VIDIOC_G_SELECTION, &sel, "G_SELECTION")) {
            fail("the stream's size");
            return;
        }
        ALOGI("stream %ux%u, visible %ux%u at %d,%d", f.fmt.pix.width, f.fmt.pix.height,
              sel.r.width, sel.r.height, sel.r.left, sel.r.top);
        freeCapture();
        mHeader = true;
        bool cropChanged = (uint32_t)sel.r.left != mCropLeft || (uint32_t)sel.r.top != mCropTop
                || sel.r.width != mCropWidth || sel.r.height != mCropHeight;
        mCropLeft = sel.r.left;
        mCropTop = sel.r.top;
        mCropWidth = sel.r.width;
        mCropHeight = sel.r.height;
        bool portWillReset = false;
        handlePortSettingsChange(&portWillReset, f.fmt.pix.width, f.fmt.pix.height,
                                 cropChanged ? kCropChanged : kCropSet);
        if (!portWillReset && !setupCapture()) {
            fail("CAPTURE setup");
            return;
        }
        // else: once the port has its new buffers
    }
}

/* ---- the component's work ---- */

void VipAvcDecoder::process() {
    if (mError) {
        return;
    }
    if (!mOutMaps.isEmpty()) {
        reclaimOutput();
    }
    if (!mError && mOutputPortSettingsChange == NONE) {
        if (mNative) {
            queueGraphicBuffers();
        }
        deliverPictures();
    }
    if (!mError) {
        handleEvents();
    }
    // the pictures before a new size go out first
    if (!mError && mSourceChange && mCapReady.isEmpty()) {
        mSourceChange = false;
        applySourceChange();
    }
    if (!mError) {
        feedInput();
    }
}

void VipAvcDecoder::onQueueFilled(OMX_U32 /* portIndex */) {
    if (mOutputEos) {
        // a new stream after EOS starts with a flush; nothing until then
        return;
    }
    process();
    rearm();
}

void VipAvcDecoder::onDriverEvent() {
    if (state() == OMX_StateExecuting) {
        process();
    } else {
        handleEvents();     // taken, or the poll thread sees them again
    }
    pthread_mutex_lock(&mPollLock);
    mEventPending = false;
    mPollEvents = pollEvents();
    mGeneration++;
    pthread_cond_signal(&mPollCond);
    pthread_mutex_unlock(&mPollLock);
}

/* before the port's buffers go back to the client: the driver lets go of them */
void VipAvcDecoder::onPortReturning(OMX_U32 portIndex) {
    if (portIndex == kInputPortIndex) {
        stopOutput();
    } else {
        stopCapture();
        mLastPending = false;
    }
    rearm();
}

void VipAvcDecoder::onPortFlushCompleted(OMX_U32 portIndex) {
    if (portIndex == kInputPortIndex) {
        // a seek: the next access units start a new stream position
        if (!mOutMaps.isEmpty() && !startOutput()) {
            fail("STREAMON OUTPUT");
        }
        mOutputEos = false;
    } else if (mHeader && !setupCapture()) {
        fail("CAPTURE setup");
    }
    rearm();
}

void VipAvcDecoder::onPortEnableCompleted(OMX_U32 portIndex, bool enabled) {
    VipVideoDecoder::onPortEnableCompleted(portIndex, enabled);
    if (portIndex == kOutputPortIndex && enabled && mHeader && !setupCapture()) {
        fail("CAPTURE setup");
    }
    rearm();
}

void VipAvcDecoder::onReset() {
    VipVideoDecoder::onReset();
    stopOutput();
    freeCapture();
    mHeader = false;
    mOutputEos = false;
    mLastPending = false;
    mSourceChange = false;
    mError = false;
    rearm();
}

/* ---- graphic buffers (OMXNodeInstance's useGraphicBuffer2 path) ---- */

OMX_ERRORTYPE VipAvcDecoder::getExtensionIndex(const char *name, OMX_INDEXTYPE *index) {
    if (!strcmp(name, "OMX.google.android.index.enableAndroidNativeBuffers")) {
        *(int32_t *)index = kEnableNativeBuffersIndex;
        return OMX_ErrorNone;
    }
    if (!strcmp(name, "OMX.google.android.index.useAndroidNativeBuffer2")) {
        *(int32_t *)index = kUseNativeBuffer2Index;
        return OMX_ErrorNone;
    }
    if (!strcmp(name, "OMX.google.android.index.getAndroidNativeBufferUsage")) {
        *(int32_t *)index = kNativeBufferUsageIndex;
        return OMX_ErrorNone;
    }
    return VipVideoDecoder::getExtensionIndex(name, index);
}

OMX_ERRORTYPE VipAvcDecoder::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params) {
    const int32_t indexFull = index;

    if (indexFull == kNativeBufferUsageIndex) {
        GetAndroidNativeBufferUsageParams *p = (GetAndroidNativeBufferUsageParams *)params;
        if (!isValidOMXParam(p) || p->nPortIndex != kOutputPortIndex) {
            return OMX_ErrorBadParameter;
        }
        // IFTU2 writes them; every vita gralloc buffer is device memory already
        p->nUsage = GRALLOC_USAGE_HW_TEXTURE;
        return OMX_ErrorNone;
    }
    return VipVideoDecoder::internalGetParameter(index, params);
}

OMX_ERRORTYPE VipAvcDecoder::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params) {
    const int32_t indexFull = index;

    if (indexFull == kEnableNativeBuffersIndex) {
        const EnableAndroidNativeBuffersParams *p =
                (const EnableAndroidNativeBuffersParams *)params;
        if (!isValidOMXParam(p) || p->nPortIndex != kOutputPortIndex) {
            return OMX_ErrorBadParameter;
        }
        mNative = p->enable;
        mOutputColorFormat = mNative ? (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_YCbCr_420_888
                                     : OMX_COLOR_FormatYUV420Planar;
        OMX_PARAM_PORTDEFINITIONTYPE *def = &editPortInfo(kOutputPortIndex)->mDef;
        def->nBufferCountMin = def->nBufferCountActual =
                mNative ? kNumGraphicBuffers : kNumOutputBuffers;
        updatePortDefinitions(false /* updateCrop */);
        return OMX_ErrorNone;
    }
    if (indexFull == kUseNativeBuffer2Index) {
        // OMX_UseBuffer takes the handle itself
        return OMX_ErrorNone;
    }
    return VipVideoDecoder::internalSetParameter(index, params);
}

}  // namespace android
