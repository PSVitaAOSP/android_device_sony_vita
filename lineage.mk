#
# LineageOS 15.1 (Android 8.1, Go edition) for the PlayStation Vita
#

# Outside user builds adb is on from the first boot and needs no
# authorization: there is no working UI yet to accept a host key. adb
# alone binds the gadget as soon as adbd is up; mtp,adb would wait for
# system_server's MtpServer (sys.usb.ffs.mtp.ready), which UsbDeviceManager
# switches to once the framework runs. The
# values go to /system/etc/prop.default, where the first definition of a
# property wins; set here, they come ahead of the inherited products'
# (vendor/lineage/config/common.mk sets ro.adb.secure=1).
# adbd also starts as root (lineage.service.adb.root, read by
# should_drop_privileges()), and "adb root" after an "adb unroot" is allowed:
# Lineage's restart_root_service() wants bit 1 of persist.sys.root_access
# (2 = ADB only, the Developer options "Root access" setting).
ifneq ($(TARGET_BUILD_VARIANT),user)
PRODUCT_SYSTEM_DEFAULT_PROPERTIES += \
    ro.adb.secure=0 \
    persist.sys.usb.config=adb \
    persist.sys.root_access=2 \
    lineage.service.adb.root=1
endif

# Wi-Fi only tablet-style product: the 3G modem of the PCH-1100 has no driver.
$(call inherit-product, $(SRC_TARGET_DIR)/product/generic_no_telephony.mk)

# LineageOS "mini" (no heavy apps) for Wi-Fi only devices
$(call inherit-product, vendor/lineage/config/common_mini_tablet_wifionly.mk)

# Device
$(call inherit-product, device/sony/vita/device.mk)

PRODUCT_NAME := lineage_vita
PRODUCT_DEVICE := vita
PRODUCT_BRAND := Sony
PRODUCT_MODEL := PlayStation Vita
PRODUCT_MANUFACTURER := Sony
PRODUCT_CHARACTERISTICS := tablet

# Boot animation size (PCH-1000/2000 panel; the PSTV scales it)
TARGET_SCREEN_WIDTH := 960
TARGET_SCREEN_HEIGHT := 544
