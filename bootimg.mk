#
# PlayStation Vita boot.img (BOARD_CUSTOM_BOOTIMG_MK)
#
# With BOARD_BUILD_SYSTEM_ROOT_IMAGE there is no ramdisk: the kernel mounts
# the system partition as / (root=PARTLABEL=system) and runs its /init. The
# boot image (v0 header) holds:
#   kernel  zImage (kernel/sony/vita, built by kernel.mk)
#   second  the DTBs of all models, concatenated; the loader
#           (device/sony/vita/bootloader) picks the one whose root
#           "compatible" matches the console model
#   cmdline BOARD_KERNEL_CMDLINE + buildvariant
#

VITA_DTB_BLOB := $(PRODUCT_OUT)/vita_dtbs.img
VITA_KERNEL_DTB_DIR := $(TARGET_OUT_INTERMEDIATES)/KERNEL_OBJ/arch/arm/boot/dts/sony

# The DTBs are built together with the zImage (kernel.mk "dtbs").
$(VITA_DTB_BLOB): $(INSTALLED_KERNEL_TARGET)
	$(call pretty,"Vita DTBs: $@")
	$(hide) cat $(foreach d,$(VITA_DTBS),$(VITA_KERNEL_DTB_DIR)/$(d).dtb) > $@
	$(hide) mkdir -p $(PRODUCT_OUT)/dtbs
	$(hide) cp $(foreach d,$(VITA_DTBS),$(VITA_KERNEL_DTB_DIR)/$(d).dtb) $(PRODUCT_OUT)/dtbs/

VITA_BOOTIMAGE_ARGS := \
	--kernel $(INSTALLED_KERNEL_TARGET) \
	--second $(VITA_DTB_BLOB) \
	--cmdline "$(INTERNAL_KERNEL_CMDLINE)" \
	--base $(BOARD_KERNEL_BASE) \
	--pagesize $(BOARD_KERNEL_PAGESIZE) \
	--kernel_offset $(BOARD_KERNEL_OFFSET) \
	--ramdisk_offset $(BOARD_RAMDISK_OFFSET) \
	--second_offset $(BOARD_SECOND_OFFSET) \
	--tags_offset $(BOARD_KERNEL_TAGS_OFFSET) \
	--board vita

$(INSTALLED_BOOTIMAGE_TARGET): $(MKBOOTIMG) $(INSTALLED_KERNEL_TARGET) $(VITA_DTB_BLOB)
	$(call pretty,"Target boot image: $@")
	$(hide) $(MKBOOTIMG) $(VITA_BOOTIMAGE_ARGS) $(INTERNAL_MKBOOTIMG_VERSION_ARGS) --output $@

.PHONY: bootimage-nodeps
bootimage-nodeps: $(MKBOOTIMG)
	@echo "make $@: ignoring dependencies"
	$(hide) $(MKBOOTIMG) $(VITA_BOOTIMAGE_ARGS) $(INTERNAL_MKBOOTIMG_VERSION_ARGS) --output $(INSTALLED_BOOTIMAGE_TARGET)

# recovery.img: the same kernel, DTBs and offsets with TWRP's ramdisk (the standard
# recovery ramdisk rules), which the loader hands to Linux as the initramfs.
ifneq ($(INSTALLED_RECOVERYIMAGE_TARGET),)
$(INSTALLED_RECOVERYIMAGE_TARGET): $(MKBOOTIMG) $(recovery_ramdisk) $(INSTALLED_KERNEL_TARGET) $(VITA_DTB_BLOB)
	$(call pretty,"Target recovery image: $@")
	$(hide) $(MKBOOTIMG) $(VITA_BOOTIMAGE_ARGS) --ramdisk $(recovery_ramdisk) $(INTERNAL_MKBOOTIMG_VERSION_ARGS) --output $@
endif
