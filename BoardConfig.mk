#
# PlayStation Vita board configuration (LineageOS 15.1 / Android 8.1)
#
# SoC: Sony CXD5315GG "Kermit", 4x ARM Cortex-A9 MPCore r2p10 with
# VFPv3-D32 + NEON, 2 MiB PL310 L2, 512 MiB LPDDR2 (1 GiB on the DevKit),
# PowerVR SGX543MP4+ (psp2sgx: kernel DRM driver + Mesa gallium driver).
#

DEVICE_PATH := device/sony/vita

# ---------------------------------------------------------------------------
# Architecture: ARMv7-A, Thumb-2 by default (LOCAL_ARM_MODE unset = thumb),
# NEON, -mcpu=cortex-a9 (build/soong cc/config/arm_device.go "cortex-a9").
# ---------------------------------------------------------------------------
TARGET_ARCH := arm
TARGET_ARCH_VARIANT := armv7-a-neon
TARGET_CPU_VARIANT := cortex-a9
TARGET_CPU_ABI := armeabi-v7a
TARGET_CPU_ABI2 := armeabi
TARGET_CPU_SMP := true

# jemalloc with one arena and no thread caches (external/jemalloc/Android.bp: "to save PSS")
MALLOC_SVELTE := true

# 32-bit only board, but the Linux binder ABI is always the 64-bit one on
# modern kernels (CONFIG_ANDROID_BINDER_IPC_32BIT is gone).
TARGET_USES_64_BIT_BINDER := true

TARGET_BOARD_PLATFORM := vita
TARGET_BOOTLOADER_BOARD_NAME := vita
TARGET_NO_BOOTLOADER := true
TARGET_NO_RADIOIMAGE := true
# Recovery: TWRP (bootable/recovery-twrp, TeamWin's android-8.1 branch) on its own partition,
# which the boot loader starts on vita.recovery, Up held, or misc's boot-recovery.
TARGET_NO_RECOVERY := false
# The boot image has no ramdisk, so imgdiff cannot make the recovery-from-boot patch the
# system image's size check asks for: bsdiff does.
TARGET_NOT_USE_GZIP_RECOVERY_RAMDISK := true
RECOVERY_VARIANT := twrp
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 33554432
TARGET_RECOVERY_FSTAB := device/sony/vita/recovery/root/etc/twrp.fstab
TW_THEME := landscape_mdpi
# the fbdev emulation's XRGB8888: B, G, R, X in memory
TARGET_RECOVERY_PIXEL_FORMAT := "BGRA_8888"
TW_BRIGHTNESS_PATH := "/sys/class/backlight/vita-panel/brightness"
TW_MAX_BRIGHTNESS := 16
TW_DEFAULT_BRIGHTNESS := 10
# TWRP blanks through the brightness, not FBIOBLANK: its start-up blank and unblank
# otherwise takes the head the boot loader handed over down, and the panel stays dark
# after the kernel's own head enable (HDMI keeps showing, the framebuffer is drawn)
TW_NO_SCREEN_BLANK := true
# adb over configfs and FunctionFS: init.recovery.vita.rc, not TWRP's android_usb one
TW_EXCLUDE_DEFAULT_USB_INIT := true
TW_USE_TOOLBOX := true
TW_EXCLUDE_MTP := true
TW_EXCLUDE_SUPERSU := true
TW_INCLUDE_CRYPTO := false
RECOVERY_SDCARD_ON_DATA := true
TW_NO_USB_STORAGE := true
BOARD_HAS_NO_REAL_SDCARD := true
# userdata is f2fs (fstab.vita): TWRP gets mkfs.f2fs and fsck.f2fs
TARGET_USERIMAGES_USE_F2FS := true

# ---------------------------------------------------------------------------
# Kernel: built by vendor/lineage/build/tasks/kernel.mk from kernel/sony/vita
# with the AOSP clang in prebuilts/clang/host/linux-arm64 (LLVM=1, integrated
# assembler, ld.lld). The kernel is Thumb-2 with KERNEL_MODE_NEON.
# ---------------------------------------------------------------------------
TARGET_KERNEL_SOURCE := kernel/sony/vita
TARGET_KERNEL_CONFIG := vita_android_defconfig
TARGET_KERNEL_ARCH := arm
BOARD_KERNEL_IMAGE_NAME := zImage
TARGET_KERNEL_CLANG_COMPILE := true
# The platform's clang (AOSP's clang-r536225, clang 19, built for arm64 by
# build-env/build-aosp-clang.sh with ld.lld and the llvm binutils): the
# kernel and the platform use one toolchain. Not clang 22 or newer, which
# miscompiles 32-bit NEON (build-env/README). The kernel needs >= 17.0.1.
# Overridable from the environment.
VITA_KERNEL_CLANG_VERSION ?= clang-r536225
TARGET_KERNEL_CLANG_PATH := $(ANDROID_BUILD_TOP)/prebuilts/clang/host/linux-arm64/$(VITA_KERNEL_CLANG_VERSION)/bin
# kernel.mk only passes CC=; LLVM=<prefix>/ selects clang, ld.lld and the
# llvm binutils for everything (HOSTCC included). CROSS_COMPILE only gives
# clang its --target.
TARGET_KERNEL_CROSS_COMPILE_PREFIX := arm-linux-gnueabi-
KERNEL_CC := CC=$(TARGET_KERNEL_CLANG_PATH)/clang LLVM=$(TARGET_KERNEL_CLANG_PATH)/ LLVM_IAS=1
KERNEL_CLANG_TRIPLE :=

# The loader (device/sony/vita/bootloader) takes boot.img from the boot
# partition of ux0:data/android/emmc.img, keeps the kernel command line below and
# patches /chosen of the DTB it picks from the boot image's second stage
# area. There is no ramdisk: system is the root file system.
BOARD_KERNEL_BASE := 0x40200000
BOARD_KERNEL_PAGESIZE := 4096
BOARD_KERNEL_OFFSET := 0x03e00000
BOARD_RAMDISK_OFFSET := 0x08e00000
BOARD_SECOND_OFFSET := 0x09e00000
BOARD_KERNEL_TAGS_OFFSET := 0x00000100
# The serial console comes from ux0:data/android/cmdline.txt, which the loader
# appends: one struct console serves only one ttyS, the first one named, so the
# base line names none.  console=ttyS0 is UART0 (the emulator's uart.log);
# console=ttyS1,115200 is UART1, which on a DevKit reaches the PC through the
# CP board's mini-USB port (the host console tool).  console=tty0
# (the kernel log on the panel through fbcon) is there too, so a boot without it
# needs only an edit on the card: fbcon redraws the screen in the uncached
# framebuffer for every line.
BOARD_KERNEL_CMDLINE := androidboot.hardware=vita
BOARD_KERNEL_CMDLINE += androidboot.selinux=permissive audit=0 printk.devkmsg=on psi=1
BOARD_KERNEL_CMDLINE += mwifiex.disable_auto_ds=1
BOARD_KERNEL_CMDLINE += root=PARTLABEL=system rootfstype=erofs ro rootwait init=/init
BOARD_CUSTOM_BOOTIMG_MK := $(DEVICE_PATH)/bootimg.mk
VITA_DTBS := vita1000 vita2000 pstv vita-devkit

# ---------------------------------------------------------------------------
# Partitions: GPT partitions of ux0:data/android/emmc.img, a file on the memory
# card that the boot loader maps to the disk vitaemmc
# (device/sony/vita/tools/mkemmc.py builds it from the raw, non-sparse
# images below). ux0:data/android/sdcard is the external storage.
# ---------------------------------------------------------------------------
BOARD_BUILD_SYSTEM_ROOT_IMAGE := true
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_SPARSE_EXT_DISABLED := true
TARGET_USES_MKE2FS := true
BOARD_FLASH_BLOCK_SIZE := 131072
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 1610612736
BOARD_USERDATAIMAGE_PARTITION_SIZE := 2147483648
BOARD_CACHEIMAGE_PARTITION_SIZE := 16777216
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
TARGET_COPY_OUT_VENDOR := vendor
BOARD_VENDORIMAGE_PARTITION_SIZE := 268435456
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_ROOT_EXTRA_FOLDERS := odm

# ---------------------------------------------------------------------------
# Treble (Android 8.1 launch rules): split /vendor, VNDK enforced, split
# properties and sepolicy, HIDL HALs listed in the vendor manifest.
# ---------------------------------------------------------------------------
BOARD_VNDK_VERSION := current
BOARD_VNDK_RUNTIME_DISABLE := true
BOARD_PROPERTY_OVERRIDES_SPLIT_ENABLED := true
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/manifest.xml
DEVICE_MATRIX_FILE := $(DEVICE_PATH)/compatibility_matrix.xml

# ---------------------------------------------------------------------------
# Graphics: vita-display (KMS) + gralloc.vita + hwcomposer.vita (HWC2) +
# Mesa's psp2sgx gallium driver on the SGX543MP4+.
# ---------------------------------------------------------------------------
# Mesa (external/mesa3d, vita-upstream) is built by its own meson build
# through android/Android.mk; the build container provides meson and mako.
BOARD_MESA3D_USES_MESON_BUILD := true
BOARD_MESA3D_GALLIUM_DRIVERS := psp2sgx
# sgxv, the Vulkan driver (src/sony/vulkan; README item 14)
BOARD_MESA3D_VULKAN_DRIVERS := psp2sgx

# The disk shader cache's driver id: a hash of the psp2sgx driver's and the
# SGX compiler's sources, so a change to either invalidates the cached
# variants (android/Android.mk passes BOARD_MESA3D_CFLAGS to the Mesa build)
PSP2SGX_BUILD_ID := $(shell find external/mesa3d/src/sony/compiler external/mesa3d/src/gallium/drivers/psp2sgx -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' \) | sort | xargs cat | sha1sum | cut -c1-16)
BOARD_MESA3D_CFLAGS += -DPSP2SGX_BUILD_ID=$(PSP2SGX_BUILD_ID) -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
TARGET_USES_HWC2 := true
NUM_FRAMEBUFFER_SURFACE_BUFFERS := 3
VSYNC_EVENT_PHASE_OFFSET_NS := 2000000
SF_VSYNC_EVENT_PHASE_OFFSET_NS := 6000000
USE_OPENGL_RENDERER := true
TARGET_RUNNING_WITHOUT_SYNC_FRAMEWORK := false

# ---------------------------------------------------------------------------
# Wi-Fi / Bluetooth: Marvell 88W8787 on SceSdif2 (kernel mwifiex_sdio and
# btmrvl_sdio). wpa_supplicant and hostapd over nl80211 without a vendor
# driver library (ANDROID_LIB_STUB); no vendor Wi-Fi HAL library either
# (libwifi-hal-mrvl is not in 8.1), so the IWifi HAL is not built.
# Bluetooth uses the Linux HCI user channel HAL (btlinux); its policy is in
# sepolicy/ (system/bt's copy predates the Treble vendor_file_type rule).
# ---------------------------------------------------------------------------
BOARD_WLAN_DEVICE := mrvl
WPA_SUPPLICANT_VERSION := VER_0_8_X
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_HOSTAPD_DRIVER := NL80211
BOARD_HAVE_BLUETOOTH := true
BOARD_BLUETOOTH_BDROID_BUILDCFG_INCLUDE_DIR := $(DEVICE_PATH)/bluetooth

# ---------------------------------------------------------------------------
# No drivers yet
# ---------------------------------------------------------------------------
USE_CAMERA_STUB := true

# ---------------------------------------------------------------------------
# SELinux: the policy is built and loaded, the kernel command line makes it
# permissive (userdebug/eng only).
# ---------------------------------------------------------------------------
BOARD_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy

# Low RAM: dexpreopt everything on the host. Non-user builds otherwise preopt only the boot
# image and system_server (build/make/core/dex_preopt.mk), and the Vita then compiles every
# app with dex2oat on its first boot.
ifeq ($(HOST_OS),linux)
  ifeq ($(WITH_DEXPREOPT),)
    WITH_DEXPREOPT := true
  endif
  WITH_DEXPREOPT_BOOT_IMG_AND_SYSTEM_SERVER_ONLY := false
endif
