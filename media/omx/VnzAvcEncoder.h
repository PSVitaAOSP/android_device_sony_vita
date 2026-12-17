/*
 * OMX.sony.vita.avc.encoder: H.264 video encoding on Venezia through
 * /dev/vita-venezia (VITA_VNZ_IOC_AVCENC_OPEN / VITA_VNZ_IOC_AVCENC_ENCODE).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VNZ_AVC_ENCODER_H_
#define VNZ_AVC_ENCODER_H_

#include <media/stagefright/omx/SoftOMXComponent.h>

namespace android {

extern const char kVnzAvcEncoderName[];
extern const char kVnzAvcEncoderRole[];

sp<SoftOMXComponent> createVnzAvcEncoder(
        const char *name, const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData, OMX_COMPONENTTYPE **component,
        OMX_ERRORTYPE *err);

}  // namespace android

#endif  // VNZ_AVC_ENCODER_H_
