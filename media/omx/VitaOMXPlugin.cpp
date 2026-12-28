/*
 * libstagefrighthw: the Vita's own OMX components, which the OMX service loads beside
 * Google's (OMXMaster's vendor plugin): OMX.sony.vita.avc.decoder on the VIP,
 * OMX.sony.vita.mp3.decoder and OMX.sony.vita.aac.decoder on Venezia.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "VitaOMXPlugin"
#include <utils/Log.h>

#include <string.h>

#include <media/hardware/OMXPluginBase.h>
#include <media/stagefright/foundation/ADebug.h>

#include "VipAvcDecoder.h"
#include "VnzAudioDecoder.h"
#include "VnzAvcEncoder.h"

namespace android {

struct VitaOMXPlugin : public OMXPluginBase {
    virtual OMX_ERRORTYPE makeComponentInstance(
            const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
            OMX_COMPONENTTYPE **component) {
        if (!strcmp(name, VnzAudioDecoder::kMp3Name) || !strcmp(name, VnzAudioDecoder::kAacName)) {
            sp<VnzAudioDecoder> codec = new VnzAudioDecoder(name, callbacks, appData, component);
            OMX_ERRORTYPE err = codec->initCheck();
            if (err != OMX_ErrorNone) {
                return err;
            }
            codec->incStrong(this);
            return OMX_ErrorNone;
        }
        if (!strcmp(name, kVnzAvcEncoderName)) {
            OMX_ERRORTYPE err = OMX_ErrorNone;
            sp<SoftOMXComponent> codec =
                createVnzAvcEncoder(name, callbacks, appData, component, &err);
            if (err != OMX_ErrorNone || codec == NULL) {
                return err != OMX_ErrorNone ? err : OMX_ErrorUndefined;
            }
            codec->incStrong(this);
            return OMX_ErrorNone;
        }
        if (strcmp(name, VipAvcDecoder::kName)) {
            return OMX_ErrorInvalidComponentName;
        }
        sp<VipAvcDecoder> codec = new VipAvcDecoder(name, callbacks, appData, component);
        OMX_ERRORTYPE err = codec->initCheck();
        if (err != OMX_ErrorNone) {
            return err;
        }
        codec->incStrong(this);
        return OMX_ErrorNone;
    }

    virtual OMX_ERRORTYPE destroyComponentInstance(OMX_COMPONENTTYPE *component) {
        SoftOMXComponent *me = (SoftOMXComponent *)component->pComponentPrivate;

        me->prepareForDestruction();
        CHECK_EQ(me->getStrongCount(), 1);
        me->decStrong(this);
        return OMX_ErrorNone;
    }

    virtual OMX_ERRORTYPE enumerateComponents(OMX_STRING name, size_t size, OMX_U32 index) {
        static const char *const kNames[] = {
            VipAvcDecoder::kName, VnzAudioDecoder::kMp3Name, VnzAudioDecoder::kAacName,
            kVnzAvcEncoderName,
        };
        if (index >= sizeof(kNames) / sizeof(kNames[0])) {
            return OMX_ErrorNoMore;
        }
        strlcpy(name, kNames[index], size);
        return OMX_ErrorNone;
    }

    virtual OMX_ERRORTYPE getRolesOfComponent(const char *name, Vector<String8> *roles) {
        roles->clear();
        if (!strcmp(name, VipAvcDecoder::kName)) {
            roles->push(String8(VipAvcDecoder::kRole));
        } else if (!strcmp(name, VnzAudioDecoder::kMp3Name)) {
            roles->push(String8(VnzAudioDecoder::kMp3Role));
        } else if (!strcmp(name, VnzAudioDecoder::kAacName)) {
            roles->push(String8(VnzAudioDecoder::kAacRole));
        } else if (!strcmp(name, kVnzAvcEncoderName)) {
            roles->push(String8(kVnzAvcEncoderRole));
        } else {
            return OMX_ErrorInvalidComponentName;
        }
        return OMX_ErrorNone;
    }
};

}  // namespace android

extern "C" android::OMXPluginBase *createOMXPlugin() {
    return new android::VitaOMXPlugin;
}

extern "C" void destroyOMXPlugin(android::OMXPluginBase *plugin) {
    delete plugin;
}
