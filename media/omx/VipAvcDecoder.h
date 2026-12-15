/*
 * OMX.sony.vita.avc.decoder: H.264 on the Vita's VIP through vita-vip's V4L2 stateful
 * decoder. Graphic buffers (a surface): IFTU2 converts each picture into the gralloc buffer
 * itself, YCbCr_420_888 (gralloc's I420, its rows the driver's), no copy; the GPU turns it into
 * RGB where it samples it (RGBA took 2.7 times the CDRAM: 1080p's buffers did not fit, omx2).
 * Byte buffers: I420 copied out of the driver's buffers.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIP_AVC_DECODER_H_
#define VIP_AVC_DECODER_H_

#include <pthread.h>

#include <utils/Vector.h>

#include "VipVideoDecoder.h"

namespace android {

struct VipAvcDecoder : public VipVideoDecoder {
    static const char kName[];
    static const char kRole[];

    VipAvcDecoder(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                  OMX_COMPONENTTYPE **component);

    virtual OMX_ERRORTYPE initCheck() const;

protected:
    virtual ~VipAvcDecoder();

    virtual void onQueueFilled(OMX_U32 portIndex);
    virtual void onDriverEvent();
    virtual void onPortReturning(OMX_U32 portIndex);
    virtual void onPortFlushCompleted(OMX_U32 portIndex);
    virtual void onPortEnableCompleted(OMX_U32 portIndex, bool enabled);
    virtual void onReset();

    virtual OMX_ERRORTYPE internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params);
    virtual OMX_ERRORTYPE internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params);
    virtual OMX_ERRORTYPE getExtensionIndex(const char *name, OMX_INDEXTYPE *index);

private:
    enum {
        kEnableNativeBuffersIndex = kDescribeColorAspectsIndex + 1,
        kUseNativeBuffer2Index,
        kNativeBufferUsageIndex,
    };

    struct Mapping {
        void *ptr;
        size_t len;
    };

    int mFd;
    bool mNative;               // output in graphic buffers
    bool mError;
    bool mHeader;               // the driver has the stream's size
    bool mOutputOn;             // OUTPUT streaming
    bool mCaptureOn;            // CAPTURE streaming
    bool mCapDone;              // CAPTURE's LAST buffer out: nothing more until it restarts
    bool mInputEos;             // the input's EOS taken (DEC_CMD_STOP sent if decoding)
    bool mOutputEos;            // the EOS buffer went out
    bool mLastPending;          // an EOS buffer is due once an output buffer comes
    bool mSourceChange;         // a new size, applied once the pictures before it are out

    // OUTPUT: USERPTR buffers pointing directly at input OMX buffers (zero copy)
    Vector<BufferInfo *> mOutPending;
    Vector<int> mOutFree;
    size_t mOutQueued;

    // CAPTURE: byte buffers' own MMAP buffers, or the output port's graphic buffers by index
    Vector<Mapping> mCapMaps;
    Vector<int> mCapReady;      // byte buffers: pictures waiting for an output buffer
    Vector<int64_t> mCapTimes;  // and their timestamps
    Vector<BufferInfo *> mCapInfo;   // graphic buffers: CAPTURE index -> output buffer
    size_t mCapQueued;
    uint32_t mCapStride;        // bytes a line

    // the poll thread: it waits on the driver, then on the component to handle what it saw
    pthread_t mThread;
    bool mThreadStarted;
    pthread_mutex_t mPollLock;
    pthread_cond_t mPollCond;
    bool mPollExit;
    bool mEventPending;
    short mPollEvents;          // what the poll thread waits for
    unsigned mGeneration;       // the queues changed
    int mWake[2];               // a pipe: leave poll() for a new state (the codec service's
                                // seccomp policy has no eventfd)

    static void *pollThread(void *me);
    void pollLoop();
    void rearm();
    void wake();
    short pollEvents() const;

    void process();
    void fail(const char *what);
    bool xioctl(unsigned long request, void *arg, const char *what);
    bool setupOutput();
    bool startOutput();
    void stopOutput(bool notify = true);
    bool setupCapture();
    void stopCapture();
    void freeCapture();
    void handleEvents();
    void applySourceChange();
    void reclaimOutput();
    void feedInput();
    void queueGraphicBuffers();
    void deliverPictures();
    bool sendOutputEos();

    DISALLOW_EVIL_CONSTRUCTORS(VipAvcDecoder);
};

}  // namespace android

#endif  // VIP_AVC_DECODER_H_
