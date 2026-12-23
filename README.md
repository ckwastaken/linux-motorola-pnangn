⚠️ DISCLAIMER: this port was made using AI... it seems to work fine though
# Mainline Linux 7.3.7 for Motorola Moto G 5G (2023) (`pnangn`)

Non-destructive `fastboot boot` mainline Linux 7.3.7 kernel images for the **Motorola Moto G 5G (2023)** (XT2313, codename `pnangn`, Qualcomm Snapdragon 480+ / SM4350-AC `"holi"`), with **microSD card rootfs auto-detection** and a **built-in initramfs** containing all compact signed Qualcomm/Motorola firmware blobs (extracted from `PNANGN_G_U1TPNS34.26-78-17`). Large `modem.*`/`adsp.*`/`cdsp.*`/`mannar/qdsp6m.qdb` blobs are symlinked read-only from the phone's untouched internal `modem_a`/`modem_b` partition at boot.

**Nothing is flashed to your phone's internal storage** — booting happens strictly in RAM via `fastboot boot`. Rebooting normally returns straight to Android.

---

## 1. Identify Your Display Panel Variant

`pnangn` ships with two 6.53" 720×1600 120 Hz video-mode panels. Put your phone into bootloader/fastboot mode (`Power + Volume Down`) and run:

```powershell
fastboot getvar primary-display
```

| `primary-display` output contains | Boot Image to Use |
| :--- | :--- |
| `csot` or `ft8057` | `out\boot-pnangn-csot-ft8057.img` |
| `djn` or `nt36528` | `out\boot-pnangn-djn-nt36528.img` |

*(If unsure, booting the wrong image temporarily is safe — it only loads into RAM; simply reboot to fastboot and try the other one.)*

---

## 2. Boot Without Flashing (`fastboot boot`)

Ensure your bootloader is unlocked, insert a microSD card containing an ARM64 Linux root filesystem, then run:

```powershell
# CSOT FT8057 panel variant:
fastboot boot out\boot-pnangn-csot-ft8057.img

# OR DJN NT36528 panel variant:
fastboot boot out\boot-pnangn-djn-nt36528.img
```

### Boot Image Internals
- **Format:** Android Boot Image **Header v3** (`header_version = 3`, `os_version = 0x160001a4` → `11.0.0`, patch level `2026-04`), matching Motorola UEFI ABL requirements verified from stock `boot.img`.
- **Entry stub (`scripts/swap.S`):** Prepends a 1.5 MiB (`0x180000`) pad so the mainline ARM64 `Image` lands 2 MiB-aligned at runtime while handing Linux the embedded mainline DTB (stored at offset `0x1000` with masked magic so ABL's DTB scanner ignores it).
- **Early console:** `simple-framebuffer` at `0x85200000` (`720x1600`, `a8r8g8b8`) provides immediate kernel boot logs on screen before `drm/msm` takes over.

---

## 3. Preparing a microSD Card Root Filesystem

The initramfs (`scripts/initramfs-init.sh`) automatically waits up to 15 s for `/dev/mmcblk0` and finds your Linux rootfs:

- **Supported filesystems (built-in):** `ext4`, `f2fs`, `btrfs`, `ext3`, `ext2` (plus `vfat`, `exfat`, `overlay`, `squashfs`).
- **Auto-detection priority:**
  1. Explicit `root=` kernel cmdline argument (`/dev/mmcblk0pX`, `LABEL=...`, `UUID=...`, `PARTLABEL=...`, `PARTUUID=...`)
  2. Partitions labeled `pmOS_root`, `rootfs`, `root`, `linux`, or `nixos`
  3. Partition scan order: `p2`, `p3`, `p1`, `p4`, then remaining `/dev/mmcblk*p*` (so 2-partition mobile Linux images with `/boot` on `p1` and `/` on `p2` work automatically)
- **Init detection:** `/sbin/init` → `/usr/lib/systemd/systemd` → `/lib/systemd/systemd` → `/bin/sh` (override with `init=/path`).
- **Firmware injection:** At boot, all 58 compact bundled firmware blobs (GPU, Wi-Fi, BT, Venus 6.0.52, IPA, Touch FT8057 & NT36528, AW88261, `.jsn`, `Data.msc`) are staged into `/run/pnangn-firmware` (matched by `firmware_class.path=/run/pnangn-firmware`). The phone's untouched internal `modem_a`/`modem_b` partition is mounted **read-only** at `/run/pnangn-modem-ro` to symlink `modem.*`/`adsp.*`/`cdsp.*`/`mannar/qdsp6m.qdb` without bloating `boot.img`. `/run/pnangn-firmware` is then mounted via a **read-only `overlay`** onto your SD card rootfs's `/lib/firmware` (or `/usr/lib/firmware` if `/lib` is a symlink). Neither Android nor your SD card is modified.

### Custom Cmdline Overrides
If you need a specific partition, init, or recovery shell, re-pack in seconds with:

```bash
python3 scripts/pack-pnangn-boot.py \
  --image out/Image \
  --dtb out/sm4350-motorola-pnangn-csot.dtb \
  --ramdisk out/dummy-ramdisk.cpio.gz \
  --swap-s scripts/swap.S \
  --out out/boot-pnangn-csot-custom.img \
  --cmdline "console=tty0 loglevel=7 panic=0 clk_ignore_unused pd_ignore_unused rdinit=/init firmware_class.path=/run/pnangn-firmware root=/dev/mmcblk0p2"
```

Pass `pnangn.shell=1` on the cmdline (or boot without an SD card) to drop into an interactive root shell on both the phone screen (`tty1`) and USB serial (`ttyACM0`).

*(Note: If your `pnangn` unit is a 6 GB RAM SKU, pass `--ram-gb 6` to `pack-pnangn-boot.py`.)*

---

## 4. Bundled Hardware Support & Firmware

| Subsystem | Mainline Driver | Firmware Bundled in Initramfs |
| :--- | :--- | :--- |
| **SoC / Clocks / Pinctrl** | `gcc-sm4350`, `dispcc-sm4350`, `gpucc-sm4350`, `pinctrl-sm4350`, `clk-smd-rpm` | — |
| **Display (720×1600 @ 120 Hz)** | `drm/msm` + `panel-motorola-pnangn` (CSOT FT8057 & DJN NT36528) | — |
| **Touchscreen (SPI 0flash)** | `focaltech-ft8057-spi` / `novatek-nt36xxx-spi` (NT36528) | `focaltech-csot-ft8057-07-0000-pnangn.bin`, `djn_novatek_ts_fw.bin` |
| **GPU HW Accel (Adreno 619)** | `drm/msm` (`a619_holi`, GMU wrapper, `VDDGX` rail, `adreno-smmu`) | `qcom/a630_sqe.fw`, `qcom/a619_gmu.bin`, `qcom/a615_zap.{mdt,b00-b02}` |
| **Video Decode** | `qcom-venus` (Venus 6.0.52 from `pnangn` `radio.img`) | `venus.{mdt,b00-b10,b19}` |
| **Wi-Fi (WCN3990)** | `ath10k_snoc` (6 rails incl. `vdd-smps`) + `wlan-pd-notifier` + `qcom_pd_mapper` | `ath10k/WCN3990/hw1.0/{firmware-5.bin,board.bin}` (`bdwlan_pnangn_epa.bin`), `wlanmdsp.mbn`, `*.jsn` |
| **Bluetooth (WCN3990)** | `hci_qca` over `uart1` (`hsuart0`) | `qca/crbtfw*.tlv`, `qca/crnv*.bin`, `apbtfw*.tlv`, `apnv*.bin` |
| **Remoteprocs / Modem / IPA** | `qcom_q6v5_mss`, `qcom_q6v5_pas`, `qcom_ipa` | `modem.*`, `adsp.*`, `cdsp.*`, `ipa_fws.*`, `mannar/qdsp6m.qdb`, `Data.msc` |
| **Audio** | `wcd937x` (SoundWire) + 2× `aw88261` (`i2c10@0x34/0x35`) + LPASS macros | `aw88261_acf.bin` (`aw882xx_pid_2113_acf.bin`) |
| **Storage** | `sdhci_msm` (`sdhc_2` microSD, `cd-gpio tlmm 94`) + `ufshcd` (UFS) | — |
| **Power / Charging / USB-C** | `cw2217`, `sgm41542`, `bq25890`, `tusb320` (SGM7220@`0x67`), `rt1711h` | — |
| **USB Gadget Debug** | DWC3 OTG + ConfigFS ACM serial + CDC-NCM Ethernet | — |

---

## 5. Userspace Checklist (on Your SD Card Rootfs)

For full feature bring-up on Arch Linux ARM, Debian/Mobian, postmarketOS, or Fedora:

- **Wi-Fi / Modem:** Install and enable `rmtfs` (with `-r -s` if you want read-only EFS serving from the untouched Android `modemst1`/`modemst2`/`fsg_a`/`fsc` partitions), `tqftpserv` (serves `wlanmdsp.mbn` & `*.jsn` to the modem), and `NetworkManager` or `iwd`. *(Note: QRTR nameserver is in-kernel; do not run a conflicting `qrtr-ns` daemon if using a kernel with in-kernel ns.)*
- **Bluetooth:** Enable `bluetoothd` (`bluez`); `hci0` attaches automatically over `ttyHS0` using `qca/crbtfw21.tlv` / `crnv21.bin`.
- **Hardware Acceleration (OpenGL ES / Vulkan):** Install `mesa` with Freedreno (`gallium-drivers=freedreno`) and Turnip (`vulkan-drivers=freedreno`). Verify with `glxinfo` / `eglinfo` / `vulkaninfo` against `/dev/dri/renderD128`.
- **Hardware Video Decode:** V4L2 M2M stateful decoder exposed by `qcom-venus` (works with GStreamer `v4l2h264dec` / FFmpeg `h264_v4l2m2m`).
- **Audio:** Install PipeWire + WirePlumber + ALSA UCM configs for WCD937x + dual AW88261 (`SECONDARY_MI2S_RX` speakers, `RX_CODEC_DMA_RX_0` headphones, `TX_CODEC_DMA_TX_3` mic).
- **USB Debug Console:**
  - Serial shell: `/dev/ttyACM0` (Linux) or COM port (Windows) at any baud rate (USB CDC-ACM).
  - USB Ethernet (CDC-NCM): phone is `172.16.42.1/24`; assign `172.16.42.2/24` on your PC's USB network interface.

---

## 6. Repository Contents

- `out/boot-pnangn-csot-ft8057.img` — ready-to-boot image (`20.88 MiB`) for CSOT FT8057 units
- `out/boot-pnangn-djn-nt36528.img` — ready-to-boot image (`20.88 MiB`) for DJN NT36528 units
- `out/Image` — mainline Linux 7.3.7 ARM64 kernel binary (`50.00 MiB`, built-in initramfs + compact firmware)
- `out/sm4350-motorola-pnangn-{csot,djn}.dtb` — compiled mainline device tree blobs
- `out/initramfs-pnangn-builtin.cpio` — uncompressed built-in initramfs (`8.53 MiB`: static ARM64 busybox + `/init` + 58 compact firmware blobs)
- `out/dummy-ramdisk.cpio.gz` — tiny 69-byte v3 `--ramdisk` placeholder for Motorola ABL
- `patches/` — `pnangn` panel driver, FocalTech FT8057 SPI 0flash driver, DTS/DTSI files, and `pnangn.fragment`
- `scripts/` — `initramfs-init.sh`, `build-initramfs.py`, `swap.S`, and `pack-pnangn-boot.py`

> **Credits:** Built on top of the vanilla Linux 7.3.7 tree and the SM4350 (`holi`) mainline bring-up patches from `motog62-kernel` (`slopcode.blog`), audited against the user's stock `pnangn` Android 14 firmware dump and Motorola's GPL touchscreen reference drivers.
