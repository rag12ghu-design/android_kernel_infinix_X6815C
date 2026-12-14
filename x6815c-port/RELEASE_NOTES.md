# Infinix Zero 5G 2023 (X6815C / MT6877) Underground Kernel - Build #53 Universal Release

**Device Codename**: `X6815C` / `pearl` / `CY-X6815C-H777` (MediaTek Dimensity 920 MT6877)  
**Linux Kernel Version**: `4.19.191+ #53 SMP PREEMPT Mon Dec 14 19:34:15 CST 2026`  
**Compatibility**: Stock XOS 12 / XOS 13, LineageOS 20/21/22, HyperOS (Android 15 port), AOSP (Android 11–16)  
**Root Method**: In-tree native KernelSU v0.9.5 (#11872) + APatch compatible  
**SELinux Policy**: Enforcing (with selective in-kernel dmabuf & cameraserver exemptions)

---

## What Changed in Build #53 Universal (Cross-Device Fixes)

Build #53 resolves 7 critical cross-device compatibility bugs discovered when flashing Build #52 on other users' `X6815C` hardware revisions and ROMs:

1. **Universal AnyKernel3 Packaging (Native DTB/DTBO Preserved)**
   - Removed the personal pre-merged `AnyKernel3/dtb` blob that previously overwrote every user's native device tree.
   - `AnyKernel3-X6815C-Underground-Universal.zip` now injects **only** `Image.gz` (`4.19.191+`), preserving each device's native `dtb`, `dtbo`, `ramdisk`, `fstab`, and `cmdline`.
2. **Novatek NT36xxx SPI Touchscreen Hardening (`nt36xxx_spi.c`)**
   - **Stock 8 MHz SPI Clock**: Dropped the hardcoded 12 MHz SPI overclock back to stock 8 MHz (respecting DT `spi-max-frequency` capped at 8 MHz), fixing SPI packet checksum errors on units with tighter signal margins.
   - **Strict `-EPROBE_DEFER` Propagation**: Stopped swallowing `-EPROBE_DEFER` from GPIOs, pinctrl, and `vtouch` regulator (no longer silently falls back to hardcoded GPIOs before `pinctrl-mt6877` finishes probing).
   - **Real Running-FW SRAM Check**: Added `nvt_check_fw_running()` verifying `EVENT_MAP_RESET_COMPLETE` (`0x21C11`) and `EVENT_MAP_FWINFO` (`0x21C78`) checksum instead of relying solely on ROM trim ID (`nvt_check_chip_id()`).
   - **Userspace `/vendor/firmware/` Priority**: Renamed the built-in kernel fallback to `novatek_ts_fw_builtin.bin` so Linux `request_firmware()` loads each user's native `/vendor/firmware/novatek_ts_fw.bin` (with fallback to `novatek_ts_fw_01.bin` -> `novatek_ts_mp.bin` -> built-in cache) instead of being permanently shadowed by built-in firmware.
   - **Generic Header Parser & RAM Resume Cache**: Accepts any valid Novatek ILM/DLM header layout across panel batches and caches the loaded firmware in RAM (`vmalloc`) so PM resume re-streams SRAM in ~40 ms without calling `request_firmware()` while userspace is frozen.
   - **Balanced IRQ/Wake & DT Compatibles**: Fixed unbalanced `enable_irq_wake()` calls, made DT2W opt-in (`/sys/android_touch/double_tap2wake`), honored DT `tpd-resolution`, and expanded `of_match_table`.
3. **Tianma NT36672C LCD Panel Stability (`panel-tianma-nt36672c-vdo-120hz.c`)**
   - Restored stock LFR (`.lfr_enable = 1`, `.lfr_minimum_fps = 60`) across 60 Hz / 90 Hz / 120 Hz modes.
   - Added non-sticky 3-retry `tianma_dcs_write()`, persistent optional `reset`/`bias` GPIOs with `-EPROBE_DEFER` propagation, 120 ms sleep-out delay, 35 ms DSI HS enable guard, fixed `tianma_prepare()` failure state handling, and expanded DT compatible strings.
4. **Stock MT6877 Cortex-A78 Voltages (`mtk_cpufreq_opp_pv_table.h`)**
   - Reverted `-20 mV / -25 mV` peak-clock undervolting back to stock OPP voltages (`168 / 160 / 152 / 144 / 142`) to eliminate silicon-lottery random reboots on other devices.
5. **Safe Universal Runtime Defaults (`fs/sync.c`, `kernel/power/wakelock.c`)**
   - Changed `dyn_fsync_active` default to `0` (opt-in via `/sys/kernel/dyn_fsync/Dyn_fsync_active`) to prevent filesystem corruption on unexpected power loss.
   - Changed `blocked_wakelocks` default to empty `""` (opt-in via `/sys/module/wakelock/parameters/blocked_wakelocks`) to prevent Wi-Fi drops and delayed push notifications on stock ROMs.
6. **Verified `4.19.191+` Vermagic & Stock Vendor `.ko` Module Compatibility**
   - Built strictly on the `4.19.191+` kernel tree (never mixed with the `4.19.236+` ColorOS branch) with `# CONFIG_SHADOW_CALL_STACK is not set` and relaxed vendor CRC/vermagic compatibility in `kernel/module.c` — zero missing symbols across all stock Wi-Fi (`wlan_drv_gen4m.ko`, `wmt_chrdev_wifi.ko`), Bluetooth (`bt_drv_6877.ko`), ConnInfra (`conninfra.ko`, `connfem.ko`), GPS (`gps_drv.ko`), FM (`fmradio_drv_connac2x.ko`), and FPSGO (`fpsgo.ko`) vendor modules.

---

## Known Limitations (Transparent Hardware Notes)

- **Side-Mounted Fingerprint (`tran_fp` / Silead / Chipone / CDFinger)**: Transsion's closed-source OEM fingerprint kernel driver source (`tran_fp`) is absent from the public kernel source dump. Stock fingerprint unlock may not work on devices that rely on the proprietary in-kernel `tran_fp` driver.
- **Direct Fastboot Boot Image (`boot_x6815c.img`)**: Packed specifically with the Android 12 (`231008V281`) Slot A ramdisk and DTB. **Do NOT flash `boot_x6815c.img` onto Android 13 / XOS 13 or other ROMs** — always use **`AnyKernel3-X6815C-Underground-Universal.zip`** in recovery (or patch your own stock `boot.img` with `Image.gz`).

---

## Release Artifacts & Verification Checksums

| Artifact | Size | SHA-256 Checksum | Target / Purpose |
| :--- | :--- | :--- | :--- |
| **`AnyKernel3-X6815C-Underground-Universal.zip`** | **16,219,426 bytes** | `4b3b6f951c27520f44f9733f1236073048f6a73c675885a02df9f0eb452a472c` | **Recommended Universal Recovery Zip**: Flash via TWRP / OrangeFox on any X6815C ROM (XOS 12/13, LineageOS, HyperOS, AOSP). Preserves native DTB, DTBO, ramdisk & fstab. |
| **`Image.gz`** | **13,216,291 bytes** | `2be95894d0c7df27fa88dc7ec1541b7ef7a2b2df6be6db678ea3e5d6b5286661` | **Raw Compressed Kernel**: Linux `4.19.191+ #53` ARM64 kernel image (for manual `magiskboot` / `repack-boot.py` injection). |
| **`boot_x6815c.img`** / **`boot_a_custom.img`** | **41,943,040 bytes** | `39860243d3911d8a9c056511c0eb42066176aa9b2d9fa29030a3da2a208b7bab` | **Android 12 (`231008V281`) Slot A Fastboot Image ONLY**: AVB 1.0 signed boot image with Android 12 ramdisk & grounded DTB. Do **not** flash on XOS 13 / Android 13+. |

---

## Flashing & Installation Instructions

### Method 1: Universal Recovery Zip (Recommended for All Users & ROMs)
1. Back up your current `boot` partition in TWRP or OrangeFox recovery.
2. Copy `AnyKernel3-X6815C-Underground-Universal.zip` to internal storage or USB-OTG.
3. In TWRP / OrangeFox, select **Install** -> choose `AnyKernel3-X6815C-Underground-Universal.zip` -> **Swipe to Flash**.
4. AnyKernel3 unpacks your local boot image, replaces **only** `Image.gz` with Linux `4.19.191+ #53` (preserving your native DTB, DTBO, ramdisk, and fstab), repacks, and flashes your active slot.
5. Reboot System.

### Method 2: Fastboot CLI (Android 12 `231008V281` Stock/Matching Ramdisk Only)
```bash
adb reboot bootloader
fastboot flash boot_a boot_x6815c.img
fastboot reboot
```
