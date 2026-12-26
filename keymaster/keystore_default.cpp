/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * keystore.default: the AOSP software keymaster as a keymaster2 HAL module.
 *
 * KYT33 selects it with ro.hardware.keystore=default instead of the
 * TrustZone keymaster (keystore.msm8953), which does not work on this unit.
 */

#include <errno.h>
#include <string.h>

#include <hardware/hardware.h>
#include <hardware/keymaster2.h>
#include <keymaster/soft_keymaster_device.h>

namespace {

int keystore_default_open(const hw_module_t* /* module */, const char* name,
                          hw_device_t** device) {
    if (strcmp(name, KEYSTORE_KEYMASTER) != 0) return -EINVAL;

    // The device keeps pointing at the soft keymaster module: its close()
    // dispatches on that module's API version and frees the device.
    auto* soft = new (std::nothrow) keymaster::SoftKeymasterDevice();
    if (!soft) return -ENOMEM;

    *device = &soft->keymaster2_device()->common;
    return 0;
}

hw_module_methods_t keystore_default_methods = {
    .open = keystore_default_open,
};

}  // namespace

extern "C" __attribute__((visibility("default"))) struct keystore_module HAL_MODULE_INFO_SYM = {
    .common =
        {
            .tag = HARDWARE_MODULE_TAG,
            .module_api_version = KEYMASTER_MODULE_API_VERSION_2_0,
            .hal_api_version = HARDWARE_HAL_API_VERSION,
            .id = KEYSTORE_HARDWARE_MODULE_ID,
            .name = "Software keymaster",
            .author = "The Android Open Source Project",
            .methods = &keystore_default_methods,
        },
};
