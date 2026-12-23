#!/usr/bin/env python3
"""
Assemble lean built-in initramfs + tiny dummy v3 ramdisk for Motorola ABL:
  - ~/pnangn-build/out/initramfs-pnangn-builtin.cpio (for CONFIG_INITRAMFS_SOURCE)
      Contains static ARM64 busybox, /init, and ALL compact signed firmware
      (GPU, Wi-Fi, BT, Venus 6.0.52, IPA, Touch FT8057 & NT36528, AW88261, .jsn,
       Data.msc). Large modem/adsp/cdsp/mannar blobs are symlinked at boot from
      the phone's untouched read-only modem_a/modem_b UFS partition.
  - ~/pnangn-build/out/dummy-ramdisk.cpio.gz (< 1 KiB, passed as v3 --ramdisk
      purely to satisfy Motorola ABL without overflowing its 15 MiB ramdisk window).
"""

import gzip
import os
import shutil
import subprocess

BUILD = os.path.expanduser("~/pnangn-build")
BB = os.path.join(BUILD, "bb-arm64", "root", "usr", "bin", "busybox")
if not os.path.exists(BB):
  BB = os.path.join(BUILD, "bb-arm64", "root", "bin", "busybox")
FW_SRC = os.path.join(BUILD, "firmware-staging")
INIT_SRC = "/mnt/c/Users/chris/Downloads/mainline_linux_pnangn/scripts/initramfs-init.sh"
ROOT = os.path.join(BUILD, "initramfs-builtin-root")
OUT_CPIO = os.path.join(BUILD, "out", "initramfs-pnangn-builtin.cpio")
OUT_DUMMY = os.path.join(BUILD, "out", "dummy-ramdisk.cpio.gz")

# Skip large blobs served read-only from internal modem_a/modem_b at boot
SKIP_PREFIXES = ("modem.", "adsp.", "cdsp.")
SKIP_DIRS = ("mannar",)

# Syntax-check init script before packing
subprocess.run(["sh", "-n", INIT_SRC], check=True)
print("initramfs-init.sh passed sh -n syntax check")

# Verify busybox is ARM64 static
finfo = subprocess.check_output(["file", BB], text=True).strip()
print("busybox:", finfo)
assert "ARM aarch64" in finfo and "statically linked" in finfo

if os.path.exists(ROOT):
  shutil.rmtree(ROOT)
for d in [
    "bin", "sbin", "etc", "proc", "sys", "dev", "tmp",
    "run", "config", "pstore", "newroot", "lib/firmware",
]:
  os.makedirs(os.path.join(ROOT, d), exist_ok=True)

shutil.copy2(BB, os.path.join(ROOT, "bin", "busybox"))
os.chmod(os.path.join(ROOT, "bin", "busybox"), 0o755)
os.symlink("busybox", os.path.join(ROOT, "bin", "sh"))

init_data = open(INIT_SRC, "rb").read().replace(b"\r\n", b"\n")
init_dst = os.path.join(ROOT, "init")
open(init_dst, "wb").write(init_data)
os.chmod(init_dst, 0o755)

# Copy compact firmware subset
fw_dst = os.path.join(ROOT, "lib", "firmware")
fw_count = 0
fw_bytes = 0
for dp, dn, fns in os.walk(FW_SRC):
  rel_dir = os.path.relpath(dp, FW_SRC)
  if rel_dir in SKIP_DIRS or any(rel_dir.startswith(s + os.sep) for s in SKIP_DIRS):
    dn[:] = []
    continue
  for fn in sorted(fns):
    if rel_dir == "." and fn.startswith(SKIP_PREFIXES):
      continue
    src_p = os.path.join(dp, fn)
    dst_p = os.path.join(fw_dst, rel_dir, fn) if rel_dir != "." else os.path.join(fw_dst, fn)
    os.makedirs(os.path.dirname(dst_p), exist_ok=True)
    shutil.copy2(src_p, dst_p)
    fw_count += 1
    fw_bytes += os.path.getsize(src_p)
print(f"bundled compact firmware: {fw_count} files, {fw_bytes/(1024*1024):.2f} MiB")

# Build deterministic uncompressed newc cpio for CONFIG_INITRAMFS_SOURCE
os.makedirs(os.path.dirname(OUT_CPIO), exist_ok=True)
find_proc = subprocess.Popen(["find", ".", "-mindepth", "1"], cwd=ROOT, stdout=subprocess.PIPE)
paths = sorted(find_proc.stdout.read().decode().splitlines())
find_proc.wait()
assert find_proc.returncode == 0

with open(OUT_CPIO, "wb") as fout:
  subprocess.run(
      ["cpio", "-o", "-H", "newc", "--reproducible", "-R", "0:0"],
      cwd=ROOT,
      input=("\n".join(paths) + "\n").encode(),
      stdout=fout,
      check=True,
  )
print(f"built-in cpio: {OUT_CPIO} ({os.path.getsize(OUT_CPIO)/(1024*1024):.2f} MiB, {len(paths)} entries)")

# Build tiny dummy empty gzipped cpio for v3 boot.img --ramdisk
dummy_dir = os.path.join(BUILD, "dummy-rd-root")
if os.path.exists(dummy_dir):
  shutil.rmtree(dummy_dir)
os.makedirs(dummy_dir, exist_ok=True)
dummy_raw = subprocess.check_output(
    ["cpio", "-o", "-H", "newc", "--reproducible", "-R", "0:0"],
    cwd=dummy_dir,
    input=b"",
)
with open(OUT_DUMMY, "wb") as raw_out, gzip.GzipFile(fileobj=raw_out, mode="wb", compresslevel=9, mtime=0) as gz:
  gz.write(dummy_raw)
print(f"dummy v3 ramdisk: {OUT_DUMMY} ({os.path.getsize(OUT_DUMMY)} bytes)")
