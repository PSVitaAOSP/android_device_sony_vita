#
# Chromium (README items 29, 42): our 138.0.7204.310 Monochrome build, the browser and the
# system WebView in one APK, in place of Jelly and the prebuilt WebView. PRESIGNED keeps its
# signature and its stored, page-aligned libmonochrome.so, which the browser and the WebView
# load from the APK (8.1 extracts no libraries of system apps). The APK is not in git: see
# chromium/README.
#

LOCAL_PATH := $(call my-dir)

ifeq ($(wildcard $(LOCAL_PATH)/MonochromePublic.apk),)
$(error $(LOCAL_PATH)/MonochromePublic.apk is missing: copy in the Chromium build's \
out/Vita-PGO/apks/MonochromePublic.apk (chromium/README))
endif

include $(CLEAR_VARS)
LOCAL_MODULE := VitaChromium
LOCAL_MODULE_CLASS := APPS
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := MonochromePublic.apk
LOCAL_CERTIFICATE := PRESIGNED
LOCAL_MULTILIB := 32
LOCAL_MODULE_TARGET_ARCH := arm
LOCAL_OVERRIDES_PACKAGES := webview Jelly
LOCAL_REQUIRED_MODULES := libwebviewchromium_loader libwebviewchromium_plat_support
LOCAL_DEX_PREOPT_GENERATE_PROFILE := true
LOCAL_DEX_PREOPT_PROFILE_CLASS_LISTING := $(LOCAL_PATH)/VitaChromium.prof.txt
LOCAL_DEX_PREOPT_FLAGS := --compiler-filter=space-profile
include $(BUILD_PREBUILT)
