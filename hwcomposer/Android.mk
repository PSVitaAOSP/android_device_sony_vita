LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := hwcomposer.vita
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_VENDOR_MODULE := true
LOCAL_SRC_FILES := hwcomposer.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/../gralloc
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libsync
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_SHARED_LIBRARY)
