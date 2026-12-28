#
# PlayStation Vita device configuration
#

DEVICE_PATH := device/sony/vita

# Full Treble / VNDK disabled for minimal RAM overhead (legacy flat linker)

# a product overlay: it wins over Lineage's common overlay, a device overlay inherited after it
# (lineage.mk) would lose to it (the WebView provider list, item 42)
PRODUCT_PACKAGE_OVERLAYS += $(DEVICE_PATH)/overlay

# the Vita OS's 20 system languages: aapt keeps only their resources (every language was in
# each resource table: framework-res 16 MB resident in each app process; item 15)
PRODUCT_LOCALES := en_US en_GB ja_JP fr_FR es_ES de_DE it_IT nl_NL pt_PT pt_BR ru_RU ko_KR \
    zh_TW zh_CN fi_FI sv_SE da_DK nb_NO pl_PL tr_TR
PRODUCT_AAPT_CONFIG := normal mdpi hdpi
PRODUCT_AAPT_PREF_CONFIG := mdpi

# ---------------------------------------------------------------------------
# Boot: init scripts, fstab, ueventd
# ---------------------------------------------------------------------------
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/rootdir/init.vita.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.vita.rc \
    $(DEVICE_PATH)/rootdir/init.vita.usb.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.vita.usb.rc \
    $(DEVICE_PATH)/rootdir/init.vita.overlayfs.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.vita.overlayfs.sh \
    $(DEVICE_PATH)/rootdir/init.vita.irq.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.vita.irq.sh \
    $(DEVICE_PATH)/rootdir/fstab.vita:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.vita \
    $(DEVICE_PATH)/rootdir/ueventd.vita.rc:$(TARGET_COPY_OUT_VENDOR)/ueventd.rc

# ---------------------------------------------------------------------------
# Graphics (HIDL passthrough over the legacy HALs)
#   gralloc.vita       - psp2sgx BOs exported as dma-bufs (gralloc/)
#   hwcomposer.vita    - HWC2, GLES composition, an atomic KMS commit a frame (fb0: a copy), vsync from the DSI
#   lib*_mesa          - Mesa with the psp2sgx gallium driver (external/mesa3d
#                        vita-upstream) on the kernel's psp2sgx DRM driver;
#                        GLES 2.0.  The EGL and GLES front libraries in
#                        /vendor/lib/egl, the driver in libgallium_dri.so
#   vulkan.psp2sgx     - sgxv, Mesa's Vulkan 1.0 driver for the SGX
# ---------------------------------------------------------------------------
PRODUCT_PACKAGES += \
    init.prewarm \
    android.hardware.graphics.allocator@2.0-impl \
    android.hardware.graphics.mapper@2.0-impl \
    android.hardware.graphics.composer@2.1-impl \
    gralloc.vita \
    hwcomposer.vita \
    libEGL_mesa \
    libGLESv1_CM_mesa \
    libGLESv2_mesa \
    libgallium_dri \
    vulkan.psp2sgx

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_0_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.compute.xml

PRODUCT_PROPERTY_OVERRIDES += \
    ro.hardware.egl=mesa \
    ro.hardware.hwcomposer=vita \
    ro.hardware.vulkan=psp2sgx \
    ro.opengles.version=196610 \
    ro.sf.lcd_density=160

# No lock screen: SettingsProvider seeds lockscreen.disabled from this on a fresh
# settings database, so the screen comes on without waiting for the keyguard to draw.
PRODUCT_PROPERTY_OVERRIDES += \
    ro.lockscreen.disable.default=true

# Scale the framework's ANR timeouts (ro.hw_timeout_multiplier, backported from
# Android 12 to frameworks/base, frameworks/native and libbase): service start
# 20 s -> 100 s, foreground/background broadcast 10/60 s -> 50/300 s, input
# dispatching 5 s -> 25 s, provider publish and process start 10 s -> 50 s.
# In the emulator SystemUIService took about 45 s to create (scheduled at
# 199.8 s, SystemBars alone 14.7 s, last component up at 244.4 s) and hit the
# 20 s service timeout; TIME_TICK took 10-17 s against the 10 s foreground broadcast
# timeout. On the DevKit SystemUI also missed the 20 s service timeout.
PRODUCT_PROPERTY_OVERRIDES += \
    ro.hw_timeout_multiplier=5

# ---------------------------------------------------------------------------
# Audio: the kernel's "vita" card (I2S7 into the WM8962) under
# audio.primary.vita (audio/): the speaker, HDMI and the microphones; Bluetooth
# audio through system/bt's A2DP and SCO.
# ---------------------------------------------------------------------------
PRODUCT_PACKAGES += \
    android.hardware.audio@2.0-impl \
    android.hardware.audio.effect@2.0-impl \
    audio.primary.vita \
    audio.a2dp.default \
    audio.r_submix.default

USE_XML_AUDIO_POLICY_CONF := 1
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/a2dp_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/a2dp_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/media/libeffects/data/audio_effects.conf:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.conf

# ---------------------------------------------------------------------------
# Other HALs the 8.1 framework expects (software implementations)
# ---------------------------------------------------------------------------
PRODUCT_PACKAGES += \
    android.hardware.gatekeeper@1.0-impl \
    gatekeeper.vita \
    android.hardware.media.omx@1.0-service \
    libstagefrighthw \
    android.hardware.keymaster@3.0-impl \
    android.hardware.power@1.0-impl \
    power.vita \
    android.hardware.drm@1.0-impl

# The cameras: camera.vita over vita-camera's V4L2 nodes (camera/), with
# camcorder profiles for both
PRODUCT_PACKAGES += \
    android.hardware.camera.provider@2.4-impl \
    android.hardware.camera.provider@2.4-service \
    camera.vita
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/camera/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    $(DEVICE_PATH)/media/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_audio.xml \
    frameworks/native/data/etc/android.hardware.camera.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml

# Placeholder: memtrack accounts nothing (memtrack/)
PRODUCT_PACKAGES += \
    android.hardware.memtrack@1.0-impl \
    memtrack.vita

# The accelerometer and the gyroscope: the kernel's vita-motion IIO buffer,
# converted as Sony's libMotion does (sensors/)
PRODUCT_PACKAGES += \
    android.hardware.sensors@1.0-impl \
    sensors.vita

# The brightness slider: the OLED's gamma rows through vita-display's backlight (lights/)
PRODUCT_PACKAGES += \
    android.hardware.light@2.0-impl \
    lights.vita

# HDMI-CEC over ADV7533 /dev/cec0 (PS TV & DevKit; passthrough, idle on handhelds)
PRODUCT_PACKAGES += \
    android.hardware.tv.cec@1.0-impl \
    hdmi_cec.vita

# ---------------------------------------------------------------------------
# Features
# ---------------------------------------------------------------------------
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.ethernet.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.ethernet.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.hardware.hdmi.cec.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.hdmi.cec.xml

PRODUCT_PROPERTY_OVERRIDES += \
    ro.hdmi.device_type=4

# ---------------------------------------------------------------------------
# Low RAM (512 MiB): zram swap, small heaps. The 7.3 kernel has no
# in-kernel lowmemorykiller, so the 8.1 lmkd uses memcg v1 pressure events
# (/dev/memcg, CONFIG_MEMCG_V1) with the go_defaults_512 thresholds.
# ---------------------------------------------------------------------------
# heapmaxfree is also ART's native-allocation GC watermark (Heap::NativeAllocationGcWatermark),
# times the foreground growth multiplier: 8m x 2 let 16 MiB of dropped bitmaps wait for a GC
# (docs/devkit.md, SystemUI's wallpaper copies). phone-hdpi-512-dalvik-heap.mk's 2m.
# The cached-process limit stays ActivityManagerConstants' 32 (ro.vendor.qti.sys.fw.bg_apps_limit
# unset): at 8, ActivityManager killed background apps with ~30 MB in zram (DevKit zr1); at 32 six
# apps stayed alive under 160 MiB of pressure, 110 MB in zram at 4.5:1, no kills, warm starts
# 2-8x faster than cold (z33s). lmkd decides the kills by pressure.
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.heapstartsize=4m \
    dalvik.vm.heaptargetutilization=0.75 \
    dalvik.vm.heapminfree=512k \
    dalvik.vm.heapmaxfree=2m

# Everything is compiled "speed" ahead of time: no JIT (its thread, code and data caches
# and ProfilingInfo in every process)
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.usejit=false

# system_server services the Vita has no hardware or use for (SystemServer.java's
# config.disable_* switches)
PRODUCT_PROPERTY_OVERRIDES += \
    config.disable_consumerir=true \
    config.disable_vrmanager=true \
    config.disable_serial=true \
    config.disable_rtt=true \
    config.disable_otadexopt=true

# Features dropped from tablet_core_hardware.xml and Lineage's sdk features: their
# system_server services do not start (SystemConfig <unavailable-feature>)
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/vita-unavailable-features.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/vita-unavailable-features.xml

# Android Go's 512 MiB memory settings (go_defaults_512.mk), without its
# compilation policy, which leaves most Java code to the interpreter and
# the JIT: four in-order Cortex-A9s have no headroom for that. SystemUI,
# built "quicken", took more than its 20 s service timeout to start on the DevKit.
# lmkd computes mem_pressure = mem_usage * 100 / memsw_usage; with 256 MiB zram
# on 512 MiB RAM, mem_pressure stays >= 64% even with swap full, so Android's
# default downgrade_pressure=60 / upgrade_pressure=40 never triggered kills.
# Start reaping cached processes (adj >= 700) around ~65 MiB in swap (85%) and
# upgrade to critical around ~140 MiB in swap (72%) to avoid swap thrashing.
PRODUCT_PROPERTY_OVERRIDES += \
    ro.config.low_ram=true \
    ro.lmk.critical_upgrade=true \
    ro.lmk.downgrade_pressure=85 \
    ro.lmk.upgrade_pressure=72 \
    ro.lmk.medium=700 \
    dalvik.vm.heapgrowthlimit=96m \
    dalvik.vm.heapsize=160m \
    persist.sys.ui.hw=true \
    ro.zygote.disable_gl_preload=true \
    ro.logd.size=64K \
    ro.logd.size.main=64K \
    ro.logd.size.system=64K \
    ro.logd.size.events=64K \
    ro.netd.no_accounting=1

# Compile all Java code ahead of time: every app and jar with "space" (AOT native code
# optimized for smaller .odex size to cut SD2Vita read I/O and page-cache pressure),
# the whole boot classpath into the boot image, and every runtime dexopt reason
# (installs, updates, background and shared-library dexopt) with "space".
# No profiles are needed for that, so the runtime keeps none.
PRODUCT_DEX_PREOPT_DEFAULT_FLAGS := --compiler-filter=space
PRODUCT_ART_USE_READ_BARRIER := false
PRODUCT_DEX_PREOPT_MODULE_CONFIGS += \
    SystemUI=--compiler-filter=speed \
    Trebuchet=--compiler-filter=speed \
    SettingsProvider=--compiler-filter=speed \
    services=--compiler-filter=speed
PRODUCT_SYSTEM_SERVER_COMPILER_FILTER := speed
PRODUCT_DEX_PREOPT_BOOT_IMAGE_COMPILE_ALL := true
PRODUCT_PROPERTY_OVERRIDES += \
    ro.audio.flinger_standbytime_ms=1000 \
    af.resampler.quality=5 \
    ro.input.noresample=1 \
    pm.dexopt.first-boot=space \
    pm.dexopt.boot=space \
    pm.dexopt.install=space \
    pm.dexopt.bg-dexopt=space \
    pm.dexopt.ab-ota=space \
    pm.dexopt.inactive=space \
    pm.dexopt.shared=space \
    dalvik.vm.usejitprofiles=false

# dex2oat's watchdog stops a compile after 570 s; on the A9 "speed" takes Phonesky 627 s and
# GMS 1616 s (DevKit f2fs3), so neither was ever compiled and each boot's post-boot dexopt
# ran them again into the limit. Without it they finish once (system_server's watchdog did
# not fire in 37 minutes of it).
# (dalvik.vm.dex2oat-flags and dalvik.vm.extra-opts live in system.prop so spaces are preserved.)

# No telephony; disable LocationManagerService (Vita has no GPS)
PRODUCT_PROPERTY_OVERRIDES += \
    ro.radio.noril=yes \
    config.disable_location=true

# SELinux runs permissive; disable logd's audit listener to match audit=0 on the kernel cmdline
PRODUCT_PROPERTY_OVERRIDES += \
    ro.logd.auditd=false

# Drops the inherited packages the Vita cannot run (removed-packages/)
PRODUCT_PACKAGES += \
    VitaRemovedPackages \
    VitaRemovedExecutables

# Our Chromium, the browser and the WebView, in place of Jelly and the prebuilt WebView
# (chromium/; the provider list in overlay/.../xml/config_webview_packages.xml)
PRODUCT_PACKAGES += \
    VitaChromium

# ---------------------------------------------------------------------------
# Wi-Fi and Bluetooth: "Robin", a Marvell 88W8787 on SceSdif2, driven by the
# kernel's mwifiex_sdio (WLAN, interface mlan0) and btmrvl_sdio (hci0). Both
# load mrvl/sd8787_uapsta.bin (the Vita OS's, below), when the Vita OS did not
# leave the chip running it.
#   Wi-Fi: wificond + wpa_supplicant (nl80211, HIDL) + hostapd, no vendor
#          Wi-Fi HAL (8.1's framework runs without IWifi).
#   Bluetooth: the btlinux HAL over hci0's HCI user channel. The 8787 is a
#          Bluetooth 3.0 controller without LE (HCI version 4, LMP features
#          byte 4 bit 6 clear): no android.hardware.bluetooth_le.
# ---------------------------------------------------------------------------
# Sony's firmware (Robin's 14.65.9.p223, the VIP's vipimg, Venezia's vnzimg) is never in an
# image: the Vita-side loader has the Vita OS decrypt it from os0:kd at every boot and the
# kernel serves it as built-in firmware (arch/arm/mach-vita/firmware.c).

# tinyalsa's tools for the audio tests (userdebug)
PRODUCT_PACKAGES_DEBUG += \
    tinyplay \
    tinymix \
    tinycap

PRODUCT_PACKAGES += \
    android.hardware.bluetooth@1.0-service.btlinux \
    wpa_supplicant \
    wpa_cli \
    hostapd \
    hostapd_cli

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/wifi/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    $(DEVICE_PATH)/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml

PRODUCT_PROPERTY_OVERRIDES += \
    wifi.interface=mlan0 \
    wifi.supplicant_scan_interval=120 \
    testing.mediascanner.skiplist=/storage/emulated/0/Android/data/,/storage/emulated/0/Android/obb/

# ---------------------------------------------------------------------------
# Input: Syscon buttons/sticks and the front (touch screen) and rear (pointer
# touch pad) panels, see input/ and the kernel's vita-buttons/vita-syscon-ts.
# ---------------------------------------------------------------------------
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/input/Vita_Buttons.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vita_Buttons.kl \
    $(DEVICE_PATH)/input/Vita_Buttons.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vita_Buttons.idc \
    $(DEVICE_PATH)/input/Vita_Front_Touchscreen.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vita_Front_Touchscreen.idc \
    $(DEVICE_PATH)/input/Vita_Rear_Touchpad.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vita_Rear_Touchpad.idc \
    $(DEVICE_PATH)/input/Vendor_054c_Product_05c4.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_054c_Product_05c4.kl \
    $(DEVICE_PATH)/input/Vendor_054c_Product_09cc.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_054c_Product_09cc.kl \
    $(DEVICE_PATH)/input/Vendor_054c_Product_0ce6.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_054c_Product_0ce6.kl

# adb and MTP run over FunctionFS on the multi-connector (init.vita.usb.rc).
# The adb defaults are set in lineage.mk, ahead of vendor/lineage's.

# TWRP's ramdisk: the device's ueventd rules (by-name links, permissions)
PRODUCT_COPY_FILES += \
    device/sony/vita/rootdir/ueventd.vita.rc:recovery/root/ueventd.vita.rc
