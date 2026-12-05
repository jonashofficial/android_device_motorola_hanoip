#
# Copyright (C) 2017-2020 The LineageOS Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)
TARGET_SUPPORTS_OMX_SERVICE := false

# Inherit from hanoip device
$(call inherit-product, device/motorola/hanoip/device.mk)

# Inherit some common Lineage stuff.
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# Lunaris flags
WITH_GMS := true
WITH_PIXEL_LAUNCHER := false
USE_REALITY_ENGINE := true
SURFACE_FLINGER_BOOST := true
TARGET_OPTIMIZED_DEXOPT := true
TARGET_BOOT_ANIMATION_RES := 1080
TARGET_SUPPORTED_REFRESH_RATES := 60,90,120
# Optional GMS toggles:
# WITH_GMS_COMMS_SUITE := false
# TARGET_USE_MAPS := true
# TARGET_USE_FILES := true
# TARGET_USE_GPHOTOS := false
# TARGET_USE_WALLPAPERS := false
PRODUCT_GMS_CLIENTID_BASE := android-google

TARGET_INIT_VENDOR_LIB := //device/motorola/hanoip/libinit:init_hanoip
TARGET_RECOVERY_DEVICE_MODULES := init_hanoip

# Device identifier. This must come after all inclusions.
PRODUCT_NAME := lineage_hanoip
PRODUCT_DEVICE := hanoip
PRODUCT_BRAND := motorola
PRODUCT_MODEL := moto g(60)
PRODUCT_MANUFACTURER := motorola

PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xxhdpi

# Boot animation
TARGET_SCREEN_HEIGHT := 2460
TARGET_SCREEN_WIDTH := 1080

# Build info
PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildDesc="hanoip_retail-user 12 S2RI32.32-20-9-9-2 1591b release-keys" \
    BuildFingerprint=motorola/hanoip_retail/hanoip:12/S2RI32.32-20-9-9-2/1591b:user/release-keys \
    DeviceProduct=hanoip_retail
