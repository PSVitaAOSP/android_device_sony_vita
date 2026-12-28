/*
 * OMX.sony.vita.avc.encoder: H.264 video encoding on Venezia through
 * /dev/vita-venezia (VITA_VNZ_IOC_AVCENC_OPEN / VITA_VNZ_IOC_AVCENC_ENCODE).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "VnzAvcEncoder"
#include <utils/Log.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <deque>
#include <vector>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_Video.h>
#include <OMX_IndexExt.h>
#include <OMX_VideoExt.h>
#include <hardware/gralloc.h>
#include <libyuv.h>
#include <media/hardware/HardwareAPI.h>
#include <media/stagefright/foundation/ADebug.h>
#include <media/stagefright/omx/SoftVideoEncoderOMXComponent.h>
#include <nativebase/nativebase.h>
#include <ui/Fence.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>

#include "vita-venezia.h"
#include "VnzAvcEncoder.h"

namespace android {

const char kVnzAvcEncoderName[] = "OMX.sony.vita.avc.encoder";
const char kVnzAvcEncoderRole[] = "video_encoder.avc";

struct VnzAvcEncoder : public SoftVideoEncoderOMXComponent {
    VnzAvcEncoder(const char *name, const OMX_CALLBACKTYPE *callbacks,
                  OMX_PTR appData, OMX_COMPONENTTYPE **component);

    OMX_ERRORTYPE initCheck() const;

protected:
    virtual ~VnzAvcEncoder();

    virtual OMX_ERRORTYPE internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params);
    virtual OMX_ERRORTYPE internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params);
    virtual OMX_ERRORTYPE setConfig(OMX_INDEXTYPE index, const OMX_PTR params);
    virtual void onQueueFilled(OMX_U32 portIndex);
    virtual void onReset();

private:
    enum {
        kNumBuffers = 4,
    };

    int mFd;
    OMX_ERRORTYPE mInitCheck;
    bool mStarted;
    bool mCsdSent;
    bool mSawInputEos;
    bool mSawOutputEos;
    bool mSignalledError;
    bool mRequestKeyFrame;
    bool mBitrateDirty;

    uint8_t mProfileIdc;
    uint8_t mLevelIdc;
    uint8_t mEntropyMode;
    uint32_t mIdrInterval;

    std::vector<uint8_t> mCsd;
    std::vector<uint8_t> mConvBuf;
    std::deque<int64_t> mPendingTimestamps;

    bool startEncoder();
    void stopEncoder();
    const uint8_t *extractMetaFrame(uint8_t *dst, size_t dstSize,
                                    const uint8_t *src, size_t srcSize);

    DISALLOW_EVIL_CONSTRUCTORS(VnzAvcEncoder);
};

static const CodecProfileLevel kProfileLevels[] = {
    { OMX_VIDEO_AVCProfileConstrainedBaseline, OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileBaseline,            OMX_VIDEO_AVCLevel41 },
    { OMX_VIDEO_AVCProfileMain,                OMX_VIDEO_AVCLevel41 },
};

static uint8_t omxLevelToIdc(OMX_VIDEO_AVCLEVELTYPE lvl) {
    switch (lvl) {
        case OMX_VIDEO_AVCLevel1:  return 10;
        case OMX_VIDEO_AVCLevel11: return 11;
        case OMX_VIDEO_AVCLevel12: return 12;
        case OMX_VIDEO_AVCLevel13: return 13;
        case OMX_VIDEO_AVCLevel2:  return 20;
        case OMX_VIDEO_AVCLevel21: return 21;
        case OMX_VIDEO_AVCLevel22: return 22;
        case OMX_VIDEO_AVCLevel3:  return 30;
        case OMX_VIDEO_AVCLevel31: return 31;
        case OMX_VIDEO_AVCLevel32: return 32;
        case OMX_VIDEO_AVCLevel4:  return 40;
        case OMX_VIDEO_AVCLevel41: return 41;
        case OMX_VIDEO_AVCLevel42: return 42;
        default: return 0; /* auto */
    }
}

static OMX_VIDEO_AVCLEVELTYPE idcToOmxLevel(uint8_t idc) {
    switch (idc) {
        case 10: return OMX_VIDEO_AVCLevel1;
        case 11: return OMX_VIDEO_AVCLevel11;
        case 12: return OMX_VIDEO_AVCLevel12;
        case 13: return OMX_VIDEO_AVCLevel13;
        case 20: return OMX_VIDEO_AVCLevel2;
        case 21: return OMX_VIDEO_AVCLevel21;
        case 22: return OMX_VIDEO_AVCLevel22;
        case 30: return OMX_VIDEO_AVCLevel3;
        case 31: return OMX_VIDEO_AVCLevel31;
        case 32: return OMX_VIDEO_AVCLevel32;
        case 40: return OMX_VIDEO_AVCLevel4;
        case 41: return OMX_VIDEO_AVCLevel41;
        case 42: return OMX_VIDEO_AVCLevel42;
        default: return OMX_VIDEO_AVCLevel31;
    }
}

VnzAvcEncoder::VnzAvcEncoder(
        const char *name, const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData, OMX_COMPONENTTYPE **component)
    : SoftVideoEncoderOMXComponent(
            name, kVnzAvcEncoderRole, OMX_VIDEO_CodingAVC,
            kProfileLevels, sizeof(kProfileLevels) / sizeof(kProfileLevels[0]),
            640 /* width */, 480 /* height */,
            callbacks, appData, component),
      mFd(-1),
      mInitCheck(OMX_ErrorNone),
      mStarted(false),
      mCsdSent(false),
      mSawInputEos(false),
      mSawOutputEos(false),
      mSignalledError(false),
      mRequestKeyFrame(false),
      mBitrateDirty(false),
      mProfileIdc(VITA_VNZ_AVC_PROFILE_BASELINE),
      mLevelIdc(0),
      mEntropyMode(0),
      mIdrInterval(30) {
    initPorts(kNumBuffers, kNumBuffers, (mWidth * mHeight * 3) >> 1,
              "video/avc", 2);

    int fd = open("/dev/vita-venezia", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("open /dev/vita-venezia failed: %s", strerror(errno));
        mInitCheck = OMX_ErrorHardware;
    } else {
        close(fd);
    }
}

VnzAvcEncoder::~VnzAvcEncoder() {
    stopEncoder();
}

OMX_ERRORTYPE VnzAvcEncoder::initCheck() const {
    return mInitCheck;
}

void VnzAvcEncoder::stopEncoder() {
    if (mFd >= 0) {
        close(mFd);
        mFd = -1;
    }
    mStarted = false;
    mCsdSent = false;
    mSawInputEos = false;
    mSawOutputEos = false;
    mSignalledError = false;
    mRequestKeyFrame = false;
    mBitrateDirty = false;
    mCsd.clear();
    mConvBuf.clear();
    mPendingTimestamps.clear();
}

void VnzAvcEncoder::onReset() {
    stopEncoder();
    SoftVideoEncoderOMXComponent::onReset();
}

bool VnzAvcEncoder::startEncoder() {
    if (mStarted) {
        return true;
    }
    if (mWidth < 64 || mWidth > 1920 || (mWidth & 1) ||
        mHeight < 64 || mHeight > 1088 || (mHeight & 1)) {
        ALOGE("unsupported size %dx%d", mWidth, mHeight);
        return false;
    }

    mFd = open("/dev/vita-venezia", O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        ALOGE("open /dev/vita-venezia failed: %s", strerror(errno));
        return false;
    }

    uint8_t pixFmt = VITA_VNZ_AVC_FMT_YUV420P;
    if (!mInputDataIsMeta && mColorFormat == OMX_COLOR_FormatYUV420SemiPlanar) {
        pixFmt = VITA_VNZ_AVC_FMT_NV12;
    }

    uint32_t fps = (mFramerate >> 16);
    if (fps < 1 || fps > 60) {
        fps = 30;
    }

    uint8_t csdTmp[256];
    struct vita_vnz_avcenc_open req;
    memset(&req, 0, sizeof(req));
    req.width = static_cast<uint16_t>(mWidth);
    req.height = static_cast<uint16_t>(mHeight);
    req.profile_idc = mProfileIdc;
    req.level_idc = mLevelIdc;
    req.entropy_mode = (mProfileIdc == VITA_VNZ_AVC_PROFILE_MAIN) ? mEntropyMode : 0;
    req.pixel_format = pixFmt;
    req.time_scale = 240000;
    req.num_units_in_tick = 120000 / fps;
    req.target_bitrate = mBitrate ? mBitrate : 2000000u;
    req.idr_interval = mIdrInterval ? mIdrInterval : 30u;
    req.csd_buf = reinterpret_cast<uintptr_t>(csdTmp);
    req.csd_size = sizeof(csdTmp);

    if (ioctl(mFd, VITA_VNZ_IOC_AVCENC_OPEN, &req) < 0) {
        ALOGE("VITA_VNZ_IOC_AVCENC_OPEN (%dx%d @ %u fps, br=%u) failed: %s",
              mWidth, mHeight, fps, req.target_bitrate, strerror(errno));
        close(mFd);
        mFd = -1;
        return false;
    }

    mCsd.assign(csdTmp, csdTmp + req.csd_size);
    mStarted = true;
    mCsdSent = false;
    mBitrateDirty = false;
    mPendingTimestamps.clear();
    ALOGI("started %dx%d fmt=%u fps=%u br=%u csd=%zuB es_max=%uB",
          mWidth, mHeight, pixFmt, fps, req.target_bitrate,
          mCsd.size(), req.es_max_size);
    return true;
}

const uint8_t *VnzAvcEncoder::extractMetaFrame(
        uint8_t *dst, size_t dstSize, const uint8_t *src, size_t srcSize) {
    if (srcSize >= sizeof(VideoNativeMetadata)) {
        MetadataBufferType type = *reinterpret_cast<const MetadataBufferType *>(src);
        if (type == kMetadataBufferTypeANWBuffer) {
            VideoNativeMetadata *meta =
                const_cast<VideoNativeMetadata *>(reinterpret_cast<const VideoNativeMetadata *>(src));
            ANativeWindowBuffer *buf = meta->pBuffer;
            if (buf && (buf->format == HAL_PIXEL_FORMAT_RGBA_8888 ||
                        buf->format == HAL_PIXEL_FORMAT_RGBX_8888 ||
                        buf->format == HAL_PIXEL_FORMAT_BGRA_8888)) {
                if (meta->nFenceFd >= 0) {
                    sp<Fence> fence = new Fence(meta->nFenceFd);
                    meta->nFenceFd = -1;
                    if (fence->wait(1000) != OK) {
                        ALOGE("Timed out waiting on input fence");
                        return NULL;
                    }
                }
                if (static_cast<int>(buf->width) < mWidth ||
                    static_cast<int>(buf->height) < mHeight) {
                    ALOGE("input GraphicBuffer too small (%dx%d < %dx%d)",
                          buf->width, buf->height, mWidth, mHeight);
                    return NULL;
                }
                void *bits = NULL;
                auto &mapper = GraphicBufferMapper::get();
                status_t err = mapper.lock(
                        buf->handle,
                        GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_NEVER,
                        Rect(mWidth, mHeight), &bits);
                if (err != OK || !bits) {
                    ALOGE("GraphicBufferMapper::lock failed: %d", err);
                    return NULL;
                }
                const int w = mWidth;
                const int h = mHeight;
                const int srcStride = buf->stride * 4;
                uint8_t *dstY = dst;
                uint8_t *dstU = dstY + w * h;
                uint8_t *dstV = dstU + (w / 2) * (h / 2);
                int conv = (buf->format == HAL_PIXEL_FORMAT_BGRA_8888)
                    ? libyuv::ARGBToI420(static_cast<const uint8_t *>(bits), srcStride,
                                         dstY, w, dstU, w / 2, dstV, w / 2, w, h)
                    : libyuv::ABGRToI420(static_cast<const uint8_t *>(bits), srcStride,
                                         dstY, w, dstU, w / 2, dstV, w / 2, w, h);
                mapper.unlock(buf->handle);
                if (conv != 0) {
                    ALOGE("libyuv RGB->I420 failed: %d", conv);
                    return NULL;
                }
                return dst;
            }
        }
    }
    return extractGraphicBuffer(dst, dstSize, src, srcSize, mWidth, mHeight);
}

OMX_ERRORTYPE VnzAvcEncoder::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params) {
    switch (index) {
        case OMX_IndexParamVideoBitrate: {
            OMX_VIDEO_PARAM_BITRATETYPE *bitRate =
                static_cast<OMX_VIDEO_PARAM_BITRATETYPE *>(params);
            if (!isValidOMXParam(bitRate)) {
                return OMX_ErrorBadParameter;
            }
            if (bitRate->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorUndefined;
            }
            bitRate->eControlRate = OMX_Video_ControlRateVariable;
            bitRate->nTargetBitrate = mBitrate;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoAvc: {
            OMX_VIDEO_PARAM_AVCTYPE *avc =
                static_cast<OMX_VIDEO_PARAM_AVCTYPE *>(params);
            if (!isValidOMXParam(avc)) {
                return OMX_ErrorBadParameter;
            }
            if (avc->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorUndefined;
            }
            avc->eProfile = (mProfileIdc == VITA_VNZ_AVC_PROFILE_MAIN)
                ? OMX_VIDEO_AVCProfileMain
                : OMX_VIDEO_AVCProfileBaseline;
            avc->eLevel = idcToOmxLevel(mLevelIdc ? mLevelIdc : 31);
            avc->nRefFrames = 1;
            avc->nBFrames = 0;
            avc->nPFrames = (mIdrInterval > 0) ? (mIdrInterval - 1) : 29;
            avc->bUseHadamard = OMX_TRUE;
            avc->nAllowedPictureTypes = OMX_VIDEO_PictureTypeI | OMX_VIDEO_PictureTypeP;
            avc->nRefIdx10ActiveMinus1 = 0;
            avc->nRefIdx11ActiveMinus1 = 0;
            avc->bWeightedPPrediction = OMX_FALSE;
            avc->bEntropyCodingCABAC = mEntropyMode ? OMX_TRUE : OMX_FALSE;
            avc->bconstIpred = OMX_FALSE;
            avc->bDirect8x8Inference = OMX_FALSE;
            avc->bDirectSpatialTemporal = OMX_FALSE;
            avc->nCabacInitIdc = 0;
            avc->eLoopFilterMode = OMX_VIDEO_AVCLoopFilterEnable;
            return OMX_ErrorNone;
        }
        default:
            return SoftVideoEncoderOMXComponent::internalGetParameter(index, params);
    }
}

OMX_ERRORTYPE VnzAvcEncoder::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params) {
    switch (index) {
        case OMX_IndexParamVideoBitrate: {
            const OMX_VIDEO_PARAM_BITRATETYPE *bitRate =
                static_cast<const OMX_VIDEO_PARAM_BITRATETYPE *>(params);
            if (!isValidOMXParam(bitRate)) {
                return OMX_ErrorBadParameter;
            }
            if (bitRate->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorUnsupportedIndex;
            }
            mBitrate = bitRate->nTargetBitrate;
            mBitrateDirty = true;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoAvc: {
            const OMX_VIDEO_PARAM_AVCTYPE *avc =
                static_cast<const OMX_VIDEO_PARAM_AVCTYPE *>(params);
            if (!isValidOMXParam(avc)) {
                return OMX_ErrorBadParameter;
            }
            if (avc->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorUndefined;
            }
            uint32_t oldProfile = mProfileIdc;
            uint32_t oldEntropy = mEntropyMode;
            uint32_t oldLevel = mLevelIdc;
            uint32_t oldIdr = mIdrInterval;
            if (avc->eProfile == OMX_VIDEO_AVCProfileMain) {
                mProfileIdc = VITA_VNZ_AVC_PROFILE_MAIN;
                mEntropyMode = (avc->bEntropyCodingCABAC == OMX_TRUE) ? 1 : 0;
            } else {
                mProfileIdc = VITA_VNZ_AVC_PROFILE_BASELINE;
                mEntropyMode = 0;
            }
            mLevelIdc = omxLevelToIdc(avc->eLevel);
            if (avc->nPFrames < 240) {
                mIdrInterval = avc->nPFrames + 1;
            } else {
                mIdrInterval = 240;
            }
            if (mStarted && (mProfileIdc != oldProfile || mEntropyMode != oldEntropy ||
                             mLevelIdc != oldLevel || mIdrInterval != oldIdr)) {
                stopEncoder();
            }
            return OMX_ErrorNone;
        }
        default: {
            int32_t oldW = mWidth, oldH = mHeight;
            OMX_COLOR_FORMATTYPE oldFmt = mColorFormat;
            bool oldMeta = mInputDataIsMeta;
            OMX_ERRORTYPE err = SoftVideoEncoderOMXComponent::internalSetParameter(index, params);
            if (err == OMX_ErrorNone && mStarted &&
                (mWidth != oldW || mHeight != oldH ||
                 mColorFormat != oldFmt || mInputDataIsMeta != oldMeta)) {
                stopEncoder();
            }
            return err;
        }
    }
}

OMX_ERRORTYPE VnzAvcEncoder::setConfig(OMX_INDEXTYPE index, const OMX_PTR params) {
    switch (static_cast<int>(index)) {
        case OMX_IndexConfigVideoIntraVOPRefresh: {
            const OMX_CONFIG_INTRAREFRESHVOPTYPE *cfg =
                static_cast<const OMX_CONFIG_INTRAREFRESHVOPTYPE *>(params);
            if (!isValidOMXParam(cfg)) {
                return OMX_ErrorBadParameter;
            }
            if (cfg->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorBadPortIndex;
            }
            if (cfg->IntraRefreshVOP) {
                mRequestKeyFrame = true;
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexConfigVideoBitrate: {
            const OMX_VIDEO_CONFIG_BITRATETYPE *cfg =
                static_cast<const OMX_VIDEO_CONFIG_BITRATETYPE *>(params);
            if (!isValidOMXParam(cfg)) {
                return OMX_ErrorBadParameter;
            }
            if (cfg->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorBadPortIndex;
            }
            if (mBitrate != cfg->nEncodeBitrate) {
                mBitrate = cfg->nEncodeBitrate;
                mBitrateDirty = true;
            }
            return OMX_ErrorNone;
        }
        default:
            return SimpleSoftOMXComponent::setConfig(index, params);
    }
}

void VnzAvcEncoder::onQueueFilled(OMX_U32 /* portIndex */) {
    if (mSignalledError || mSawOutputEos) {
        return;
    }

    List<BufferInfo *> &inQueue = getPortQueue(kInputPortIndex);
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);

    if (!mStarted) {
        if (inQueue.empty() || outQueue.empty()) {
            return;
        }
        if (!startEncoder()) {
            mSignalledError = true;
            notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
            return;
        }
    }

    if (!mCsdSent && !mCsd.empty()) {
        if (outQueue.empty()) {
            return;
        }
        BufferInfo *outInfo = *outQueue.begin();
        OMX_BUFFERHEADERTYPE *outHeader = outInfo->mHeader;
        if (outHeader->nAllocLen < mCsd.size()) {
            mSignalledError = true;
            notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
            return;
        }
        memcpy(outHeader->pBuffer, mCsd.data(), mCsd.size());
        outHeader->nOffset = 0;
        outHeader->nFilledLen = mCsd.size();
        outHeader->nTimeStamp = 0;
        outHeader->nFlags = OMX_BUFFERFLAG_CODECCONFIG | OMX_BUFFERFLAG_ENDOFFRAME;
        outQueue.erase(outQueue.begin());
        outInfo->mOwnedByUs = false;
        notifyFillBufferDone(outHeader);
        mCsdSent = true;
    }

    while (!outQueue.empty() && (!inQueue.empty() || mSawInputEos)) {
        BufferInfo *outInfo = *outQueue.begin();
        OMX_BUFFERHEADERTYPE *outHeader = outInfo->mHeader;

        if (mSawInputEos) {
            if (!mPendingTimestamps.empty()) {
                struct vita_vnz_avcenc_frame fr;
                memset(&fr, 0, sizeof(fr));
                fr.flags = VITA_VNZ_AVC_FLAG_FLUSH;
                fr.out_buf = reinterpret_cast<uintptr_t>(outHeader->pBuffer);
                fr.out_size = outHeader->nAllocLen;

                int64_t ts = mPendingTimestamps.front();
                mPendingTimestamps.pop_front();

                if (ioctl(mFd, VITA_VNZ_IOC_AVCENC_ENCODE, &fr) < 0) {
                    ALOGE("VITA_VNZ_IOC_AVCENC_ENCODE (flush) failed: %s", strerror(errno));
                    mSignalledError = true;
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    return;
                }
                if (fr.out_flags & VITA_VNZ_AVC_OUT_HAS_AU) {
                    outHeader->nOffset = 0;
                    outHeader->nFilledLen = fr.out_size;
                    outHeader->nTimeStamp = ts;
                    outHeader->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
                    if (fr.out_flags & VITA_VNZ_AVC_OUT_KEYFRAME) {
                        outHeader->nFlags |= OMX_BUFFERFLAG_SYNCFRAME;
                    }
                    if (mPendingTimestamps.empty()) {
                        outHeader->nFlags |= OMX_BUFFERFLAG_EOS;
                        mSawOutputEos = true;
                    }
                    outQueue.erase(outQueue.begin());
                    outInfo->mOwnedByUs = false;
                    notifyFillBufferDone(outHeader);
                    continue;
                }
            }
            outHeader->nOffset = 0;
            outHeader->nFilledLen = 0;
            outHeader->nTimeStamp = 0;
            outHeader->nFlags = OMX_BUFFERFLAG_EOS;
            outQueue.erase(outQueue.begin());
            outInfo->mOwnedByUs = false;
            notifyFillBufferDone(outHeader);
            mSawOutputEos = true;
            return;
        }

        BufferInfo *inInfo = *inQueue.begin();
        OMX_BUFFERHEADERTYPE *inHeader = inInfo->mHeader;

        if (inHeader->nFlags & OMX_BUFFERFLAG_EOS) {
            mSawInputEos = true;
        }

        if (inHeader->nFilledLen == 0) {
            inQueue.erase(inQueue.begin());
            inInfo->mOwnedByUs = false;
            notifyEmptyBufferDone(inHeader);
            continue;
        }

        if (inHeader->nOffset > inHeader->nAllocLen ||
            inHeader->nFilledLen > inHeader->nAllocLen - inHeader->nOffset) {
            ALOGE("input buffer bounds invalid (off=%u len=%u alloc=%u)",
                  inHeader->nOffset, inHeader->nFilledLen, inHeader->nAllocLen);
            mSignalledError = true;
            notify(OMX_EventError, OMX_ErrorBadParameter, 0, NULL);
            return;
        }
        const size_t yuvSize = static_cast<size_t>(mWidth) * mHeight * 3 / 2;
        const uint8_t *src = inHeader->pBuffer + inHeader->nOffset;
        size_t srcSize = inHeader->nFilledLen;

        if (mInputDataIsMeta) {
            if (mConvBuf.size() < yuvSize) {
                mConvBuf.resize(yuvSize);
            }
            src = extractMetaFrame(mConvBuf.data(), yuvSize, src, srcSize);
            if (!src) {
                ALOGE("extractMetaFrame failed");
                mSignalledError = true;
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                return;
            }
            srcSize = yuvSize;
        } else {
            const OMX_VIDEO_PORTDEFINITIONTYPE &def =
                editPortInfo(kInputPortIndex)->mDef.format.video;
            int32_t stride = def.nStride > mWidth ? def.nStride : mWidth;
            int32_t sliceH = static_cast<int32_t>(def.nSliceHeight) > mHeight ?
                             static_cast<int32_t>(def.nSliceHeight) : mHeight;

            if (stride > mWidth || sliceH > mHeight) {
                const bool nv12 = (mColorFormat == OMX_COLOR_FormatYUV420SemiPlanar);
                const size_t yPlane = static_cast<size_t>(stride) * sliceH;
                const size_t uvRow = nv12 ? static_cast<size_t>(stride) :
                                            static_cast<size_t>(stride / 2);
                const size_t uvH = static_cast<size_t>(mHeight / 2);
                const size_t uvSliceH = static_cast<size_t>(sliceH / 2);
                const size_t needed = nv12 ? (yPlane + uvRow * uvH) :
                                             (yPlane + uvRow * uvSliceH + uvRow * uvH);
                if (srcSize < needed) {
                    ALOGE("padded input buffer too small: %zu < %zu (%dx%d stride=%d sliceH=%d)",
                          srcSize, needed, mWidth, mHeight, stride, sliceH);
                    mSignalledError = true;
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    return;
                }
                if (mConvBuf.size() < yuvSize) {
                    mConvBuf.resize(yuvSize);
                }
                uint8_t *dst = mConvBuf.data();
                for (int32_t y = 0; y < mHeight; y++) {
                    memcpy(dst + static_cast<size_t>(y) * mWidth,
                           src + static_cast<size_t>(y) * stride, mWidth);
                }
                uint8_t *dstUV = dst + static_cast<size_t>(mWidth) * mHeight;
                const uint8_t *srcUV = src + yPlane;
                if (nv12) {
                    for (size_t y = 0; y < uvH; y++) {
                        memcpy(dstUV + y * mWidth, srcUV + y * stride, mWidth);
                    }
                } else {
                    const size_t cw = static_cast<size_t>(mWidth / 2);
                    const uint8_t *srcV = srcUV + uvRow * uvSliceH;
                    uint8_t *dstV = dstUV + cw * uvH;
                    for (size_t y = 0; y < uvH; y++) {
                        memcpy(dstUV + y * cw, srcUV + y * uvRow, cw);
                        memcpy(dstV + y * cw, srcV + y * uvRow, cw);
                    }
                }
                src = dst;
                srcSize = yuvSize;
            } else if (srcSize < yuvSize) {
                ALOGE("input buffer too small: %zu < %zu", srcSize, yuvSize);
                mSignalledError = true;
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                return;
            }
        }

        struct vita_vnz_avcenc_frame fr;
        memset(&fr, 0, sizeof(fr));
        fr.in_buf = reinterpret_cast<uintptr_t>(src);
        fr.in_size = static_cast<uint32_t>(srcSize);
        if (mRequestKeyFrame) {
            fr.flags |= VITA_VNZ_AVC_FLAG_FORCE_IDR;
            mRequestKeyFrame = false;
        }
        if (mBitrateDirty && mBitrate) {
            fr.target_bitrate = mBitrate;
            mBitrateDirty = false;
        }
        fr.out_buf = reinterpret_cast<uintptr_t>(outHeader->pBuffer);
        fr.out_size = outHeader->nAllocLen;

        mPendingTimestamps.push_back(inHeader->nTimeStamp);

        int ret = ioctl(mFd, VITA_VNZ_IOC_AVCENC_ENCODE, &fr);

        inQueue.erase(inQueue.begin());
        inInfo->mOwnedByUs = false;
        notifyEmptyBufferDone(inHeader);

        if (ret < 0) {
            ALOGE("VITA_VNZ_IOC_AVCENC_ENCODE failed: %s", strerror(errno));
            mSignalledError = true;
            notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
            return;
        }

        if (fr.out_flags & VITA_VNZ_AVC_OUT_HAS_AU) {
            int64_t outTs = 0;
            if (!mPendingTimestamps.empty()) {
                outTs = mPendingTimestamps.front();
                mPendingTimestamps.pop_front();
            }
            outHeader->nOffset = 0;
            outHeader->nFilledLen = fr.out_size;
            outHeader->nTimeStamp = outTs;
            outHeader->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
            if (fr.out_flags & VITA_VNZ_AVC_OUT_KEYFRAME) {
                outHeader->nFlags |= OMX_BUFFERFLAG_SYNCFRAME;
            }
            outQueue.erase(outQueue.begin());
            outInfo->mOwnedByUs = false;
            notifyFillBufferDone(outHeader);
        }
    }
}

sp<SoftOMXComponent> createVnzAvcEncoder(
        const char *name, const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData, OMX_COMPONENTTYPE **component,
        OMX_ERRORTYPE *err) {
    sp<VnzAvcEncoder> codec = new VnzAvcEncoder(name, callbacks, appData, component);
    *err = codec->initCheck();
    if (*err != OMX_ErrorNone) {
        return NULL;
    }
    return codec;
}

}  // namespace android
