/*
 * OMX.sony.vita.mp3.decoder and OMX.sony.vita.aac.decoder: MP3 and AAC frames decoded on
 * Venezia through /dev/vita-venezia (kernel vita-venezia), one frame a request.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VNZ_AUDIO_DECODER_H_
#define VNZ_AUDIO_DECODER_H_

#include "VipSimpleComponent.h"

namespace android {

struct VnzAudioDecoder : public VipSimpleComponent {
    static const char kMp3Name[];
    static const char kAacName[];
    static const char kMp3Role[];
    static const char kAacRole[];

    VnzAudioDecoder(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
                    OMX_COMPONENTTYPE **component);

    // the device opens and Venezia decodes for this codec (its firmware is there)
    OMX_ERRORTYPE initCheck() const;

protected:
    virtual ~VnzAudioDecoder();

    virtual OMX_ERRORTYPE internalGetParameter(OMX_INDEXTYPE index, OMX_PTR params);
    virtual OMX_ERRORTYPE internalSetParameter(OMX_INDEXTYPE index, const OMX_PTR params);
    virtual void onQueueFilled(OMX_U32 portIndex);
    virtual void onPortFlushCompleted(OMX_U32 portIndex);
    virtual void onPortEnableCompleted(OMX_U32 portIndex, bool enabled);
    virtual void onReset();

private:
    enum { kNumBuffers = 4, kOutputBufferSize = 0x4000 };
    // samples the MP3 decoder's synthesis lags by, trimmed at the start as SoftMP3 does
    enum { kMp3Delay = 529 };

    bool mAac;
    int mFd;
    bool mOpen;                 // a decoder exists on mFd for mInfo
    uint32_t mInfo[4];          // the stream as /dev/vita-venezia takes it
    bool mAdtsInput;            // AAC: frames come with ADTS headers already
    uint8_t mAscProfile, mAscRateIndex, mAscChannels;
    bool mHaveConfig;
    uint32_t mSbr;              // AAC: 1 for SBR (HE-AAC) signalled in the config
    uint8_t mEs[0x800];
    int64_t mAnchorTimeUs;
    int64_t mNumFramesOutput;
    int32_t mNumChannels;
    int32_t mSamplingRate;
    bool mIsFirst;
    bool mSignalledError;
    bool mSawInputEos;
    bool mSignalledOutputEos;
    enum { NONE, AWAITING_DISABLED, AWAITING_ENABLED } mOutputPortSettingsChange;
    OMX_ERRORTYPE mInitCheck;

    void initPorts();
    bool openDecoder(const uint32_t info[4]);
    void closeDecoder();
    // the stream words and the PCM format of one frame; false if it is not a frame
    bool parseMp3(const uint8_t *data, size_t size, uint32_t info[4], int32_t *rate,
                  size_t *frameSize);
    bool parseAsc(const uint8_t *data, size_t size);
    void resetState();

    DISALLOW_EVIL_CONSTRUCTORS(VnzAudioDecoder);
};

}  // namespace android

#endif
