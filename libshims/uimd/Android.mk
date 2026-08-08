LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := libuimd_shim
LOCAL_SRC_FILES := uimd_shim.c
LOCAL_SHARED_LIBRARIES := liblog
LOCAL_VENDOR_MODULE := true
LOCAL_32_BIT_ONLY := true
include $(BUILD_SHARED_LIBRARY)