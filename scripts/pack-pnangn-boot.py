#!/usr/bin/env python3
"""
Pack a mainline Linux ARM64 Image + mainline DTB + initramfs into a Motorola
UEFI ABL-compatible Android boot image (header version 3) for `fastboot boot`.

Matches stock pnangn boot.img header v3 parameters exactly:
  - header_version = 3
  - os_version     = 0x160001a4 (11.0.0, patch level 2026-04)
  - page_size      = 4096
"""

import argparse
import gzip
import os
import shutil
import struct
import subprocess
import tempfile

BOOT_MAGIC = b"ANDROID!"
PAGE_SIZE = 4096
HDR_SIZE_V3 = 1580
PAD_SIZE = 0x180000
DTB_OFFSET = 0x1000

# Stock pnangn boot.img os_version verified from U1TPNS34.26-78-17 dump
DEFAULT_OS_VERSION = 0x160001A4

# 4 GB LPDDR4x memory map (matching SM4350 holi / Motorola ABL)
MEM_MAP_4G = "0 0x80000000 0 0x3dd00000 0 0xc0000000 0 0x40000000 1 0 0 0x80000000"
MEM_MAP_6G = "0 0x80000000 0 0x3dd00000 0 0xc0000000 0 0x40000000 1 0 0 0x80000000 1 0x80000000 0 0x80000000"

DEFAULT_CMDLINE = (
    "console=tty0 loglevel=7 panic=0 clk_ignore_unused pd_ignore_unused "
    "rdinit=/init firmware_class.path=/run/pnangn-firmware"
)


def align_up(n, a):
  return ((n + a - 1) // a) * a


def build_boot_img_v3(kernel_gz, ramdisk_gz, cmdline, os_version, out_path):
  cmd_bytes = cmdline.encode("ascii")
  assert len(cmd_bytes) < 1536, "cmdline too long for boot header v3"
  cmd_field = cmd_bytes.ljust(1536, b"\x00")

  hdr = struct.pack(
      "<8sIIIIIIIII1536s",
      BOOT_MAGIC,
      len(kernel_gz),
      len(ramdisk_gz),
      os_version,
      HDR_SIZE_V3,
      0, 0, 0, 0,  # reserved[4]
      3,           # header_version
      cmd_field,
  )
  assert len(hdr) == HDR_SIZE_V3, f"unexpected hdr len {len(hdr)}"

  with open(out_path, "wb") as f:
    f.write(hdr)
    f.write(b"\x00" * (align_up(len(hdr), PAGE_SIZE) - len(hdr)))
    f.write(kernel_gz)
    f.write(b"\x00" * (align_up(len(kernel_gz), PAGE_SIZE) - len(kernel_gz)))
    f.write(ramdisk_gz)
    f.write(b"\x00" * (align_up(len(ramdisk_gz), PAGE_SIZE) - len(ramdisk_gz)))


def main():
  ap = argparse.ArgumentParser()
  ap.add_argument("--image", required=True, help="Path to arm64 Image")
  ap.add_argument("--dtb", required=True, help="Path to mainline .dtb")
  ap.add_argument("--ramdisk", required=True, help="Path to initramfs.cpio.gz")
  ap.add_argument("--swap-s", required=True, help="Path to swap.S")
  ap.add_argument("--out", required=True, help="Output boot.img path")
  ap.add_argument("--cmdline", default=DEFAULT_CMDLINE)
  ap.add_argument("--os-version", type=lambda x: int(x, 0), default=DEFAULT_OS_VERSION)
  ap.add_argument("--ram-gb", choices=[4, 6], type=int, default=4)
  ap.add_argument("--cc-prefix", default="aarch64-linux-gnu-")
  args = ap.parse_args()

  mem_reg = MEM_MAP_4G if args.ram_gb == 4 else MEM_MAP_6G

  with tempfile.TemporaryDirectory(prefix="pnangn_pack_") as tmp:
    kdtb = os.path.join(tmp, "k.dtb")
    shutil.copy2(args.dtb, kdtb)

    # Patch /memory@80000000 reg & /chosen bootargs into our embedded DTB
    subprocess.run(
        ["fdtput", "-t", "x", kdtb, "/memory@80000000", "reg"] + mem_reg.split(),
        check=True,
    )
    subprocess.run(
        ["fdtput", "-t", "s", kdtb, "/chosen", "bootargs", args.cmdline],
        check=True,
    )

    img = open(args.image, "rb").read()
    assert img[0x38:0x3C] == b"ARM\x64", "Input is not a valid ARM64 Image"
    img_runtime = struct.unpack("<Q", img[16:24])[0]
    total_size = PAD_SIZE + max(len(img), img_runtime)

    swap_o = os.path.join(tmp, "swap.o")
    swap_elf = os.path.join(tmp, "swap.elf")
    swap_bin = os.path.join(tmp, "swap.bin")
    subprocess.run(
        [
            args.cc_prefix + "gcc",
            "-c",
            f"-DIMAGE_SIZE={total_size}",
            args.swap_s,
            "-o",
            swap_o,
        ],
        check=True,
    )
    subprocess.run(
        [
            args.cc_prefix + "ld",
            "-Ttext=0",
            "--no-dynamic-linker",
            "-o",
            swap_elf,
            swap_o,
        ],
        check=True,
    )
    subprocess.run(
        [args.cc_prefix + "objcopy", "-O", "binary", swap_elf, swap_bin],
        check=True,
    )

    stub = open(swap_bin, "rb").read()
    kd = open(kdtb, "rb").read()
    assert len(stub) <= DTB_OFFSET, f"stub too big: {len(stub)}"
    assert DTB_OFFSET + len(kd) <= PAD_SIZE, f"dtb too big: {len(kd)}"
    assert kd[:4] == b"\xd0\x0d\xfe\xed", "invalid FDT magic"

    pad = bytearray(PAD_SIZE)
    pad[:len(stub)] = stub
    pad[DTB_OFFSET : DTB_OFFSET + len(kd)] = kd
    # Zero DTB magic so ABL appended-DTB scanner ignores our embedded DTB;
    # swap.S restores 0xd00dfeed before jumping to Image.
    pad[DTB_OFFSET : DTB_OFFSET + 4] = b"\x00\x00\x00\x00"

    combined = bytes(pad) + img
    assert len(combined) < 100 * 1024 * 1024, (
        f"Uncompressed kernel+pad ({len(combined)} B) exceeds ABL 100 MiB limit!"
    )

    kernel_gz = gzip.compress(combined, compresslevel=9, mtime=0)
    ramdisk_gz = open(args.ramdisk, "rb").read()

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    build_boot_img_v3(kernel_gz, ramdisk_gz, args.cmdline, args.os_version, args.out)

    print(f"Packed {args.out}:")
    print(f"  stub={len(stub)} B, dtb={len(kd)} B, Image={len(img)} B, runtime={total_size} B")
    print(f"  combined={len(combined) / (1024*1024):.2f} MiB, kernel.gz={len(kernel_gz) / (1024*1024):.2f} MiB")
    print(f"  ramdisk={len(ramdisk_gz) / (1024*1024):.2f} MiB, total boot.img={os.path.getsize(args.out) / (1024*1024):.2f} MiB")
    print(f"  os_version=0x{args.os_version:08x}, header_version=3")


if __name__ == "__main__":
  main()
