#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from sm8850-common
$(call inherit-product, device/xiaomi/sm8850-common/common.mk)

# Inherit the proprietary files
$(call inherit-product, vendor/xiaomi/pudding/pudding-vendor.mk)

# Prebuilt Kernel
PRODUCT_COPY_FILES += \
    device/xiaomi/pudding-kernel/kernel:kernel
$(call inherit-product-if-exists, device/xiaomi/pudding-kernel/pudding-kernel.mk)

# Camera
$(call inherit-product-if-exists, device/xiaomi/miuicamera-pudding/miuicamera.mk)

# Dolby
$(call inherit-product-if-exists, hardware/hellodolby/hellodolby.mk)

# Optional XiaomiParts
$(call inherit-product-if-exists, device/xiaomi/pudding-parts/parts.mk)

# Display
PRODUCT_PACKAGES += \
    display_id_4630946555188253075.xml \
    display_id_4630947230830355603.xml

# Fingerprint
PRODUCT_PACKAGES += \
    init.fingerprint.pudding.rc \
    vendor.qti.hardware.fingerprint.pudding.xml

# KeyMint
PRODUCT_PACKAGES += \
    android.hardware.security.keymint-V3-ndk

# Overlays
PRODUCT_PACKAGES += \
    FrameworksResPudding \
    PuddingEuiccOverlay \
    SettingsProviderResPudding \
    SettingsResPudding \
    SystemUIResPudding \
    WifiResPudding

# Vibrator
PRODUCT_PACKAGES += \
    vibratorfeature-wrapper

# Touch
PRODUCT_PACKAGES += \
    NVTCapacitiveTouchScreen.kl \
    Xiaomi_Touch_Input_0.kl

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Vendor variants of libraries required by stock blobs with DISABLE_DEPS
PRODUCT_PACKAGES += \
    android.hardware.biometrics.common.thread.vendor \
    android.hardware.biometrics.common.util.vendor \
    android.hardware.biometrics.face-V4-ndk.vendor \
    android.hardware.camera.device-V3-ndk.vendor \
    android.hardware.camera.metadata-V3-ndk.vendor \
    android.hardware.camera.provider-V3-ndk.vendor \
    android.hardware.light-V2-ndk.vendor \
    android.hardware.security.keymint-V3-ndk.vendor \
    android.hardware.security.keymint-V4-ndk.vendor \
    android.hardware.security.rkp-V3-ndk.vendor \
    android.hardware.security.sharedsecret-V1-ndk.vendor \
    android.hardware.vibrator-V2-ndk.vendor \
    android.hardware.weaver-V2-ndk.vendor \
    android.se.omapi-V1-ndk.vendor \
    lib_android_keymaster_keymint_utils_V3.vendor \
    libcppbor_external.vendor \
    libkeymaster_messages.vendor \
    libkeymaster_portable.vendor \
    libkeymint_support.vendor \
    libsoft_attestation_cert.vendor \
    vendor.qti.hardware.camera.offlinecamera-V2-ndk.vendor
