LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := init.prewarm
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := prewarm_art.c
LOCAL_CFLAGS := -Wall -Wextra -Werror -O2
include $(BUILD_EXECUTABLE)
