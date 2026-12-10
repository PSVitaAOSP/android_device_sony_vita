# LineageOS 15.1 Device Tree for PlayStation Vita

Device configuration for Sony PlayStation Vita (`PCH-1000`, `PCH-2000`, `VTE-1000` PlayStation TV, and DevKit) running LineageOS 15.1 (Android 8.1 Go).

## Hardware

| Component | Details |
|---|---|
| SoC | Sony CXD5315GG ("Kermit"), 4x ARM Cortex-A9 MPCore (NEON, 2 MiB PL310 L2) |
| RAM | 512 MiB LPDDR2 (1 GiB on DevKit) |
| GPU | PowerVR SGX543MP4+ (`psp2sgx` DRM + Mesa OpenGL ES 3.2 / `sgxv` Vulkan) |
| Display | 960x544 OLED / LCD (`vita-display` KMS), 1280x720 HDMI on PS TV & DevKit |
| Audio | WM8962 I2S + HDMI S/PDIF (`vita-audio`), Bluetooth A2DP/SCO |
| Media | Hardware H.264 decode (`vita-vip`), MP3/AAC decode (`vita-venezia`) |
| Storage | `ux0:data/android/` disk images (`emmc.img` / `emmc.parts` + `sdcard`) |
| Recovery | TWRP 3.2.3 + U-Boot fastboot |

## Building

See the [PSVitaAOSP manifest README](https://github.com/PSVitaAOSP/android) for `repo sync` and Docker build instructions:

```bash
source build/envsetup.sh
lunch lineage_vita-userdebug
m -j"$(nproc)"
```

## Packaging Disk Images

After building, convert `system.img` and `vendor.img` to F2FS, build the GPT disk image + virtual SD card, and split into sparse per-partition files for `ux0:data/android/`:

```bash
m make_f2fs sload_f2fs fsck.f2fs
python3 device/sony/vita/tools/mkf2fs.py out/target/product/vita/system.img out/target/product/vita/system.f2fs.img -t /
python3 device/sony/vita/tools/mkf2fs.py out/target/product/vita/vendor.img out/target/product/vita/vendor.f2fs.img -t /vendor
python3 device/sony/vita/tools/mkemmc.py out/target/product/vita out/target/product/vita/emmc.img --sdcard out/target/product/vita/sdcard
python3 device/sony/vita/tools/splitemmc.py --sparse out/target/product/vita/emmc.img out/target/product/vita/android-parts
```
