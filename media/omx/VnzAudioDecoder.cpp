/*
 * OMX.sony.vita.mp3.decoder and OMX.sony.vita.aac.decoder: Venezia's MP3 and AAC decoders
 * (kernel vita-venezia, /dev/vita-venezia), in place of Google's software ones. The ports and
 * the buffer handling follow SoftMP3; each input frame is one request to Venezia.
 *
 * MP3 frames go as they come. AAC is decoded from ADTS frames, the form Sony's own decodes were
 * traced with: raw frames (MP4) get a header made from the stream's AudioSpecificConfig.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "VnzAudioDecoder"
#include <utils/Log.h>

#include "VnzAudioDecoder.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <media/stagefright/foundation/ADebug.h>

#include "vita-venezia.h"

namespace android {

const char VnzAudioDecoder::kMp3Name[] = "OMX.sony.vita.mp3.decoder";
const char VnzAudioDecoder::kAacName[] = "OMX.sony.vita.aac.decoder";
const char VnzAudioDecoder::kMp3Role[] = "audio_decoder.mp3";
const char VnzAudioDecoder::kAacRole[] = "audio_decoder.aac";

static const char kDevice[] = "/dev/vita-venezia";
static const uint32_t kMp3EsMax = 0x5a1;   // the driver's (SceAvcodec's) limits
static const uint32_t kAacEsMax = 0x700;

static const int32_t kAacRates[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 0,
};

template <class T>
static void InitOMXParams(T *params) {
    params->nSize = sizeof(T);
    params->nVersion.s.nVersionMajor = 1;
    params->nVersion.s.nVersionMinor = 0;
    params->nVersion.s.nRevision = 0;
    params->nVersion.s.nStep = 0;
}

// a decoder for this codec opens, then goes: Venezia and its firmware are there
static bool probe(bool aac) {
    struct vita_vnz_open op;
    memset(&op, 0, sizeof(op));
    if (aac) {
        op.codec = VITA_VNZ_CODEC_AAC;
        op.info[0] = 1;
        op.info[1] = 2;
        op.info[2] = 44100;
    } else {
        op.codec = VITA_VNZ_CODEC_MP3;
        op.info[0] = 2;
        op.info[1] = 3;
    }
    int fd = open(kDevice, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("%s: %s", kDevice, strerror(errno));
        return false;
    }
    bool ok = ioctl(fd, VITA_VNZ_IOC_OPEN, &op) == 0;
    if (!ok) {
        ALOGW("no %s decoder on Venezia: %s", aac ? "AAC" : "MP3", strerror(errno));
    }
    close(fd);
    return ok;
}

VnzAudioDecoder::VnzAudioDecoder(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                 OMX_PTR appData, OMX_COMPONENTTYPE **component)
    : VipSimpleComponent(name, callbacks, appData, component),
      mAac(!strcmp(name, kAacName)),
      mFd(-1),
      mOpen(false),
      mAdtsInput(false),
      mAscProfile(2),
      mAscRateIndex(4),
      mAscChannels(2),
      mHaveConfig(false),
      mSbr(0),
      mAnchorTimeUs(0),
      mNumFramesOutput(0),
      mNumChannels(2),
      mSamplingRate(44100),
      mIsFirst(true),
      mSignalledError(false),
      mSawInputEos(false),
      mSignalledOutputEos(false),
      mOutputPortSettingsChange(NONE),
      mInitCheck(OMX_ErrorNone) {
    memset(mInfo, 0, sizeof(mInfo));
    initPorts();
    if (!probe(mAac)) {
        mInitCheck = OMX_ErrorUndefined;
    }
}

VnzAudioDecoder::~VnzAudioDecoder() {
    closeDecoder();
}

OMX_ERRORTYPE VnzAudioDecoder::initCheck() const {
    return mInitCheck;
}

void VnzAudioDecoder::initPorts() {
    OMX_PARAM_PORTDEFINITIONTYPE def;
    InitOMXParams(&def);

    def.nPortIndex = 0;
    def.eDir = OMX_DirInput;
    def.nBufferCountMin = kNumBuffers;
    def.nBufferCountActual = def.nBufferCountMin;
    def.nBufferSize = 8192;
    def.bEnabled = OMX_TRUE;
    def.bPopulated = OMX_FALSE;
    def.eDomain = OMX_PortDomainAudio;
    def.bBuffersContiguous = OMX_FALSE;
    def.nBufferAlignment = 1;
    def.format.audio.cMIMEType =
            const_cast<char *>(mAac ? "audio/mp4a-latm" : "audio/mpeg");
    def.format.audio.pNativeRender = NULL;
    def.format.audio.bFlagErrorConcealment = OMX_FALSE;
    def.format.audio.eEncoding = mAac ? OMX_AUDIO_CodingAAC : OMX_AUDIO_CodingMP3;
    addPort(def);

    def.nPortIndex = 1;
    def.eDir = OMX_DirOutput;
    def.nBufferCountMin = kNumBuffers;
    def.nBufferCountActual = def.nBufferCountMin;
    def.nBufferSize = kOutputBufferSize;
    def.bEnabled = OMX_TRUE;
    def.bPopulated = OMX_FALSE;
    def.eDomain = OMX_PortDomainAudio;
    def.bBuffersContiguous = OMX_FALSE;
    def.nBufferAlignment = 2;
    def.format.audio.cMIMEType = const_cast<char *>("audio/raw");
    def.format.audio.pNativeRender = NULL;
    def.format.audio.bFlagErrorConcealment = OMX_FALSE;
    def.format.audio.eEncoding = OMX_AUDIO_CodingPCM;
    addPort(def);
}

bool VnzAudioDecoder::openDecoder(const uint32_t info[4]) {
    closeDecoder();
    mFd = open(kDevice, O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        ALOGE("%s: %s", kDevice, strerror(errno));
        return false;
    }
    struct vita_vnz_open op;
    memset(&op, 0, sizeof(op));
    op.codec = mAac ? VITA_VNZ_CODEC_AAC : VITA_VNZ_CODEC_MP3;
    memcpy(op.info, info, sizeof(op.info));
    if (ioctl(mFd, VITA_VNZ_IOC_OPEN, &op)) {
        ALOGE("open %#x (%u %u %u %u): %s", op.codec, info[0], info[1], info[2], info[3],
              strerror(errno));
        closeDecoder();
        return false;
    }
    memcpy(mInfo, info, sizeof(mInfo));
    mOpen = true;
    return true;
}

void VnzAudioDecoder::closeDecoder() {
    if (mFd >= 0) {
        close(mFd);
    }
    mFd = -1;
    mOpen = false;
}

bool VnzAudioDecoder::parseMp3(const uint8_t *h, size_t size, uint32_t info[4], int32_t *rate,
                               size_t *frameSize) {
    static const int32_t kRates[4][3] = {
        {11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}, {44100, 48000, 32000},
    };
    static const int32_t kKbps1[16] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0,
    };
    static const int32_t kKbps2[16] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0,
    };
    if (size < 4 || h[0] != 0xff || (h[1] & 0xe0) != 0xe0) {
        return false;
    }
    uint32_t version = h[1] >> 3 & 3, layer = h[1] >> 1 & 3;
    uint32_t bitrate = h[2] >> 4, rateIndex = h[2] >> 2 & 3;
    if (version == 1 || layer != 1 || bitrate == 0 || bitrate == 15 || rateIndex == 3) {
        return false;   // layer III only; free format has no length to find
    }
    *rate = kRates[version][rateIndex];
    int32_t kbps = version == 3 ? kKbps1[bitrate] : kKbps2[bitrate];
    *frameSize = (version == 3 ? 144 : 72) * kbps * 1000 / *rate + (h[2] >> 1 & 1);
    memset(info, 0, 4 * sizeof(uint32_t));
    info[0] = (h[3] >> 6) == 3 ? 1 : 2;
    info[1] = version;
    return true;
}

// AudioSpecificConfig: the object type, the core's rate and the channels (ISO 14496-3 1.6.2.1)
bool VnzAudioDecoder::parseAsc(const uint8_t *data, size_t size) {
    if (size < 2) {
        return false;
    }
    uint32_t bits = data[0] << 8 | data[1];
    uint8_t aot = bits >> 11;
    uint8_t rateIndex = bits >> 7 & 15;
    uint8_t channels = bits >> 3 & 15;
    if (rateIndex == 15 || channels < 1 || channels > 2) {
        ALOGE("AudioSpecificConfig %02x %02x: rate index %u, %u channels: not decoded", data[0],
              data[1], rateIndex, channels);
        return false;
    }
    if (aot == 5 || aot == 29) {
        // explicit SBR: the core's rate first, the extension's after; the core is AAC-LC
        mSbr = 1;
        aot = 2;
    } else {
        mSbr = 0;
    }
    if (aot != 2) {
        ALOGE("audio object type %u: only AAC-LC (and SBR over it)", aot);
        return false;
    }
    mAscProfile = aot;
    mAscRateIndex = rateIndex;
    mAscChannels = channels;
    mHaveConfig = true;
    return true;
}

void VnzAudioDecoder::resetState() {
    mIsFirst = true;
    mSignalledError = false;
    mSawInputEos = false;
    mSignalledOutputEos = false;
    mAnchorTimeUs = 0;
    mNumFramesOutput = 0;
}

OMX_ERRORTYPE VnzAudioDecoder::internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params) {
    switch ((int)index) {
        case OMX_IndexParamAudioPortFormat: {
            OMX_AUDIO_PARAM_PORTFORMATTYPE *formatParams =
                    (OMX_AUDIO_PARAM_PORTFORMATTYPE *)params;
            if (!isValidOMXParam(formatParams)) {
                return OMX_ErrorBadParameter;
            }
            if (formatParams->nPortIndex > 1) {
                return OMX_ErrorUndefined;
            }
            if (formatParams->nIndex > 0) {
                return OMX_ErrorNoMore;
            }
            formatParams->eEncoding =
                    formatParams->nPortIndex == 0
                            ? (mAac ? OMX_AUDIO_CodingAAC : OMX_AUDIO_CodingMP3)
                            : OMX_AUDIO_CodingPCM;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioPcm: {
            OMX_AUDIO_PARAM_PCMMODETYPE *pcmParams = (OMX_AUDIO_PARAM_PCMMODETYPE *)params;
            if (!isValidOMXParam(pcmParams)) {
                return OMX_ErrorBadParameter;
            }
            if (pcmParams->nPortIndex > 1) {
                return OMX_ErrorUndefined;
            }
            pcmParams->eNumData = OMX_NumericalDataSigned;
            pcmParams->eEndian = OMX_EndianBig;
            pcmParams->bInterleaved = OMX_TRUE;
            pcmParams->nBitPerSample = 16;
            pcmParams->ePCMMode = OMX_AUDIO_PCMModeLinear;
            pcmParams->eChannelMapping[0] = OMX_AUDIO_ChannelLF;
            pcmParams->eChannelMapping[1] = OMX_AUDIO_ChannelRF;
            pcmParams->nChannels = mNumChannels;
            pcmParams->nSamplingRate = mSamplingRate;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioMp3: {
            OMX_AUDIO_PARAM_MP3TYPE *mp3Params = (OMX_AUDIO_PARAM_MP3TYPE *)params;
            if (mAac || !isValidOMXParam(mp3Params)) {
                return OMX_ErrorBadParameter;
            }
            if (mp3Params->nPortIndex > 1) {
                return OMX_ErrorUndefined;
            }
            mp3Params->nChannels = mNumChannels;
            mp3Params->nBitRate = 0;
            mp3Params->nSampleRate = mSamplingRate;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioAac: {
            OMX_AUDIO_PARAM_AACPROFILETYPE *aacParams = (OMX_AUDIO_PARAM_AACPROFILETYPE *)params;
            if (!mAac || !isValidOMXParam(aacParams)) {
                return OMX_ErrorBadParameter;
            }
            if (aacParams->nPortIndex != 0) {
                return OMX_ErrorUndefined;
            }
            aacParams->nBitRate = 0;
            aacParams->nAudioBandWidth = 0;
            aacParams->nAACtools = 0;
            aacParams->nAACERtools = 0;
            aacParams->eAACProfile = OMX_AUDIO_AACObjectLC;
            aacParams->eAACStreamFormat =
                    mAdtsInput ? OMX_AUDIO_AACStreamFormatMP4ADTS : OMX_AUDIO_AACStreamFormatMP4FF;
            aacParams->eChannelMode = OMX_AUDIO_ChannelModeStereo;
            aacParams->nChannels = mNumChannels;
            aacParams->nSampleRate = mSamplingRate;
            aacParams->nFrameLength = 0;
            return OMX_ErrorNone;
        }
        default:
            return VipSimpleComponent::internalGetParameter(index, params);
    }
}

OMX_ERRORTYPE VnzAudioDecoder::internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params) {
    switch ((int)index) {
        case OMX_IndexParamStandardComponentRole: {
            const OMX_PARAM_COMPONENTROLETYPE *roleParams =
                    (const OMX_PARAM_COMPONENTROLETYPE *)params;
            if (!isValidOMXParam(roleParams)) {
                return OMX_ErrorBadParameter;
            }
            if (strncmp((const char *)roleParams->cRole, mAac ? kAacRole : kMp3Role,
                        OMX_MAX_STRINGNAME_SIZE - 1)) {
                return OMX_ErrorUndefined;
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioPortFormat: {
            const OMX_AUDIO_PARAM_PORTFORMATTYPE *formatParams =
                    (const OMX_AUDIO_PARAM_PORTFORMATTYPE *)params;
            if (!isValidOMXParam(formatParams)) {
                return OMX_ErrorBadParameter;
            }
            if (formatParams->nPortIndex > 1) {
                return OMX_ErrorUndefined;
            }
            OMX_AUDIO_CODINGTYPE in = mAac ? OMX_AUDIO_CodingAAC : OMX_AUDIO_CodingMP3;
            if ((formatParams->nPortIndex == 0 && formatParams->eEncoding != in) ||
                (formatParams->nPortIndex == 1 &&
                 formatParams->eEncoding != OMX_AUDIO_CodingPCM)) {
                return OMX_ErrorUndefined;
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioPcm: {
            const OMX_AUDIO_PARAM_PCMMODETYPE *pcmParams =
                    (const OMX_AUDIO_PARAM_PCMMODETYPE *)params;
            if (!isValidOMXParam(pcmParams)) {
                return OMX_ErrorBadParameter;
            }
            if (pcmParams->nPortIndex != 1) {
                return OMX_ErrorUndefined;
            }
            mNumChannels = pcmParams->nChannels;
            mSamplingRate = pcmParams->nSamplingRate;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioAac: {
            const OMX_AUDIO_PARAM_AACPROFILETYPE *aacParams =
                    (const OMX_AUDIO_PARAM_AACPROFILETYPE *)params;
            if (!mAac || !isValidOMXParam(aacParams)) {
                return OMX_ErrorBadParameter;
            }
            if (aacParams->nPortIndex != 0) {
                return OMX_ErrorUndefined;
            }
            if (aacParams->eAACStreamFormat == OMX_AUDIO_AACStreamFormatMP4FF) {
                mAdtsInput = false;
            } else if (aacParams->eAACStreamFormat == OMX_AUDIO_AACStreamFormatMP4ADTS) {
                mAdtsInput = true;
            } else {
                return OMX_ErrorUndefined;
            }
            return OMX_ErrorNone;
        }
        default:
            return VipSimpleComponent::internalSetParameter(index, params);
    }
}

void VnzAudioDecoder::onQueueFilled(OMX_U32 /* portIndex */) {
    if (mSignalledError || mOutputPortSettingsChange != NONE) {
        return;
    }
    List<BufferInfo *> &inQueue = getPortQueue(0);
    List<BufferInfo *> &outQueue = getPortQueue(1);

    while ((!inQueue.empty() || (mSawInputEos && !mSignalledOutputEos)) && !outQueue.empty()) {
        BufferInfo *inInfo = inQueue.empty() ? NULL : *inQueue.begin();
        OMX_BUFFERHEADERTYPE *inHeader = inInfo ? inInfo->mHeader : NULL;
        BufferInfo *outInfo = *outQueue.begin();
        OMX_BUFFERHEADERTYPE *outHeader = outInfo->mHeader;

        if (inHeader) {
            if (inHeader->nOffset == 0 && inHeader->nFilledLen) {
                mAnchorTimeUs = inHeader->nTimeStamp;
                mNumFramesOutput = 0;
            }
            if (inHeader->nFlags & OMX_BUFFERFLAG_EOS) {
                mSawInputEos = true;
            }
            if (mAac && (inHeader->nFlags & OMX_BUFFERFLAG_CODECCONFIG)) {
                if (!parseAsc(inHeader->pBuffer + inHeader->nOffset, inHeader->nFilledLen)) {
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    mSignalledError = true;
                    return;
                }
                inHeader->nFilledLen = 0;
            }
        }

        if (!inHeader || inHeader->nFilledLen == 0) {
            if (inHeader) {
                inInfo->mOwnedByUs = false;
                inQueue.erase(inQueue.begin());
                notifyEmptyBufferDone(inHeader);
            }
            if (mSawInputEos && !mSignalledOutputEos && inQueue.empty()) {
                // MP3: the delay trimmed at the start comes back as silence at the end
                size_t pad = !mAac && !mIsFirst ? kMp3Delay * mNumChannels * sizeof(int16_t) : 0;
                if (pad > outHeader->nAllocLen) {
                    pad = 0;
                }
                memset(outHeader->pBuffer, 0, pad);
                outHeader->nOffset = 0;
                outHeader->nFilledLen = pad;
                outHeader->nFlags = OMX_BUFFERFLAG_EOS;
                outHeader->nTimeStamp =
                        mAnchorTimeUs + (mNumFramesOutput * 1000000ll) / mSamplingRate;
                mSignalledOutputEos = true;
                outInfo->mOwnedByUs = false;
                outQueue.erase(outQueue.begin());
                notifyFillBufferDone(outHeader);
            }
            continue;
        }

        if (inHeader->nOffset > inHeader->nAllocLen ||
            inHeader->nFilledLen > inHeader->nAllocLen - inHeader->nOffset) {
            ALOGE("input buffer bounds invalid (off=%u len=%u alloc=%u)",
                  inHeader->nOffset, inHeader->nFilledLen, inHeader->nAllocLen);
            inHeader->nFilledLen = 0;
            inInfo->mOwnedByUs = false;
            inQueue.erase(inQueue.begin());
            notifyEmptyBufferDone(inHeader);
            continue;
        }
        const uint8_t *data = inHeader->pBuffer + inHeader->nOffset;
        size_t size = inHeader->nFilledLen, consume = 0;
        uint32_t info[4];
        int32_t rate = 0, channels = 0, frameSamples = 0;
        struct vita_vnz_decode d;
        memset(&d, 0, sizeof(d));

        if (!mAac) {
            size_t frameSize;
            if (!parseMp3(data, size, info, &rate, &frameSize) || frameSize > size ||
                frameSize > kMp3EsMax) {
                // not a frame (an extractor hands whole ones): dropped, as SoftMP3 plays
                // silence for what it cannot decode
                ALOGW("%zu bytes are not an MP3 frame (%02x %02x %02x %02x): dropped", size,
                      data[0], size > 1 ? data[1] : 0, size > 2 ? data[2] : 0,
                      size > 3 ? data[3] : 0);
                inHeader->nFilledLen = 0;
                continue;
            }
            d.es = (uintptr_t)data;
            d.es_size = frameSize;
            consume = frameSize;
            channels = info[0];
            frameSamples = info[1] == 3 ? 1152 : 576;
        } else {
            info[0] = 1;
            if (mAdtsInput) {
                if (size < 7 || data[0] != 0xff || (data[1] & 0xf6) != 0xf0) {
                    ALOGE("AAC frame without an ADTS header");
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    mSignalledError = true;
                    return;
                }
                size_t len = (data[3] & 3) << 11 | data[4] << 3 | data[5] >> 5;
                if (len > size || len > kAacEsMax) {
                    ALOGE("ADTS frame of %zu bytes in %zu", len, size);
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    mSignalledError = true;
                    return;
                }
                info[1] = (data[2] & 1) << 2 | data[3] >> 6;
                info[2] = kAacRates[data[2] >> 2 & 15];
                info[3] = mSbr;
                d.es = (uintptr_t)data;
                d.es_size = len;
                consume = len;
            } else {
                if (!mHaveConfig || size + 7 > kAacEsMax) {
                    ALOGE("AAC frame of %zu bytes%s", size,
                          mHaveConfig ? "" : " before any AudioSpecificConfig");
                    notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                    mSignalledError = true;
                    return;
                }
                size_t len = size + 7;
                mEs[0] = 0xff;
                mEs[1] = 0xf1;      // MPEG-4, layer 0, no CRC
                mEs[2] = (mAscProfile - 1) << 6 | mAscRateIndex << 2 | mAscChannels >> 2;
                mEs[3] = (mAscChannels & 3) << 6 | len >> 11;
                mEs[4] = len >> 3 & 0xff;
                mEs[5] = (len & 7) << 5 | 0x1f;
                mEs[6] = 0xfc;
                memcpy(mEs + 7, data, size);
                info[1] = mAscChannels;
                info[2] = kAacRates[mAscRateIndex];
                info[3] = mSbr;
                d.es = (uintptr_t)mEs;
                d.es_size = len;
                consume = size;
            }
            channels = info[1];
            rate = info[2];
            frameSamples = 1024;
            if (info[3]) {
                rate *= 2;
                frameSamples = 2048;
            }
        }

        if (!mOpen || memcmp(info, mInfo, sizeof(mInfo))) {
            if (!openDecoder(info)) {
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                mSignalledError = true;
                return;
            }
        }
        d.pcm = (uintptr_t)outHeader->pBuffer;
        d.pcm_size = outHeader->nAllocLen;
        if (ioctl(mFd, VITA_VNZ_IOC_DECODE, &d)) {
            ALOGE("decode of %u bytes: %s", (unsigned)d.es_size, strerror(errno));
            notify(OMX_EventError, OMX_ErrorUndefined, errno, NULL);
            mSignalledError = true;
            return;
        }
        // mono may come out as two channels: the PCM's size says
        if (d.pcm_size == (uint32_t)frameSamples * 2 * sizeof(int16_t)) {
            channels = 2;
        } else if (d.pcm_size != (uint32_t)(frameSamples * channels) * sizeof(int16_t)) {
            ALOGE("%u PCM bytes for %d samples of %d channels", d.pcm_size, frameSamples,
                  channels);
            notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
            mSignalledError = true;
            return;
        }
        if (rate != mSamplingRate || channels != mNumChannels) {
            // decoded again once the port has the new format
            mSamplingRate = rate;
            mNumChannels = channels;
            notify(OMX_EventPortSettingsChanged, 1, 0, NULL);
            mOutputPortSettingsChange = AWAITING_DISABLED;
            return;
        }

        outHeader->nFlags = 0;
        if (mIsFirst && !mAac) {
            outHeader->nOffset = kMp3Delay * mNumChannels * sizeof(int16_t);
            outHeader->nFilledLen = d.pcm_size - outHeader->nOffset;
        } else {
            outHeader->nOffset = 0;
            outHeader->nFilledLen = d.pcm_size;
        }
        mIsFirst = false;
        outHeader->nTimeStamp = mAnchorTimeUs + (mNumFramesOutput * 1000000ll) / mSamplingRate;
        mNumFramesOutput += frameSamples;

        inHeader->nOffset += consume;
        inHeader->nFilledLen -= consume;
        if (inHeader->nFilledLen == 0) {
            inInfo->mOwnedByUs = false;
            inQueue.erase(inQueue.begin());
            notifyEmptyBufferDone(inHeader);
        }
        outInfo->mOwnedByUs = false;
        outQueue.erase(outQueue.begin());
        notifyFillBufferDone(outHeader);
    }
}

void VnzAudioDecoder::onPortFlushCompleted(OMX_U32 portIndex) {
    if (portIndex == 0) {
        // a seek: the next frame decodes without the last ones' state
        closeDecoder();
        resetState();
    }
}

void VnzAudioDecoder::onPortEnableCompleted(OMX_U32 portIndex, bool enabled) {
    if (portIndex != 1) {
        return;
    }
    switch (mOutputPortSettingsChange) {
        case NONE:
            break;
        case AWAITING_DISABLED:
            CHECK(!enabled);
            mOutputPortSettingsChange = AWAITING_ENABLED;
            break;
        default:
            CHECK_EQ((int)mOutputPortSettingsChange, (int)AWAITING_ENABLED);
            CHECK(enabled);
            mOutputPortSettingsChange = NONE;
            break;
    }
}

void VnzAudioDecoder::onReset() {
    closeDecoder();
    resetState();
    mOutputPortSettingsChange = NONE;
}

}  // namespace android
