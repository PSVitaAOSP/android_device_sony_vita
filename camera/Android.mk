LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := camera.vita
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_VENDOR_MODULE := true
LOCAL_SRC_FILES := VitaCamera.cpp
LOCAL_HEADER_LIBRARIES := libhardware_headers
LOCAL_SHARED_LIBRARIES := libcamera_metadata libhardware libjpeg liblog libsync libyuv
# camera_common.h includes system/camera_vendor_tags.h
LOCAL_C_INCLUDES := system/media/camera/include external/libyuv/files/include
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_SHARED_LIBRARY)
