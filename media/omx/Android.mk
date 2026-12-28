LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := libstagefrighthw
LOCAL_VENDOR_MODULE := true
LOCAL_SRC_FILES := \
    VitaOMXPlugin.cpp \
    VipAvcDecoder.cpp \
    VipVideoDecoder.cpp \
    VipSimpleComponent.cpp \
    VnzAudioDecoder.cpp \
    VnzAvcEncoder.cpp
LOCAL_C_INCLUDES := \
    $(LOCAL_PATH)/../../gralloc \
    $(LOCAL_PATH)/../include \
    external/libyuv/files/include \
    frameworks/native/include/media/openmax \
    frameworks/native/include/media/hardware
LOCAL_HEADER_LIBRARIES := media_plugin_headers
LOCAL_SHARED_LIBRARIES := \
    libstagefright_omx \
    libstagefright_foundation \
    libui \
    libyuv \
    libutils \
    libcutils \
    liblog
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_SHARED_LIBRARY)
