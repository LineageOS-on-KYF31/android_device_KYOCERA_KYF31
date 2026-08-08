#include <stdbool.h>
#include <stdint.h>
#include <android/log.h>

#define LOG_TAG "UIMD_SHIM"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// Re-implementation of Qualcomm's qmi_uim_check_service_reg
bool qmi_uim_check_service_reg(uint32_t user_handle) {
    uint32_t conn_id = (user_handle & 0x7FFFFFFF) >> 24;
    uint32_t client_id = (user_handle & 0xFFFFFF) >> 16;

    LOGI("qmi_uim_check_service_reg called (user_handle: 0x%x, conn_id: %u, client_id: %u)",
         user_handle, conn_id, client_id);

    // Returning true tells uimd that the UIM service connection is registered and active
    return true;
}