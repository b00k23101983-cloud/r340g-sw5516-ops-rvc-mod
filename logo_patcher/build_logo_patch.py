import hashlib
import io
import os
import struct
import subprocess
import sys
import tarfile
import tempfile

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
FLASH_BIN = os.path.join(BASE_DIR, "flash_logo")

if not os.path.isfile(FLASH_BIN):
    raise FileNotFoundError(f"Compiled flash_logo binary not found: {FLASH_BIN}")

# Встроенный шаблон opt/stdplus.ini с повышенным AP_VER=7.5.0.9 для принятия пакета sysupdate
stdplus_ini = (
    "[Version]\r\n"
    "AP_VER=7.5.0.9\r\n"
    "CUSTM_PQ=5532\r\n"
    "CUSTM_MQB=5532\r\n"
    "UBOOT_VER=uboot_1.4.1\r\n"
    "UIMAGE_VER=uImage_7.6.10\r\n"
    "KERNL_VER=3.0.35\r\n"
    "BT_VER = C210\r\n"
    "VIPAP_VER=7.5.0.9\r\n"
    "VIPBL_VER=2.0.5\r\n"
    "[Upgrade]\r\n"
    "PACK_TYPE=VW_PQ_PSS\r\n"
    "[CODING]\r\n"
    "BT=0\r\n"
    "CODINGS=0\r\n"
).encode("utf-8")

flash_bin_bytes = open(FLASH_BIN, "rb").read()
flash_bin_md5 = hashlib.md5(flash_bin_bytes).hexdigest()

config_txt = (
    "kernel_update:0\n"
    "bootloader_update:0\n"
    "vip_update:0\n"
    "bt_update:0\n"
    "middleware_update:1\n"
    "[file]:[tmp/logo_pkg_ok]\n"
).encode("utf-8")

after_sh = b"#!/bin/sh\nsync\n"

find_usb_sh = """
USB=""
for p in $(awk '$3=="vfat" || $3=="fuseblk" || $3=="exfat"{print $2}' /proc/mounts) /tmp/race/mount/base/* /tmp/race/mount/base /sysupdate/mntPoint /media/* /media/*/* /mnt/*; do
    if ls "$p"/std_plus_pss-6.5inch*.tar >/dev/null 2>&1; then
        USB="$p"
        break
    fi
done
if [ -z "$USB" ]; then
    USB=$(awk '$3=="vfat"{print $2; exit}' /proc/mounts)
fi
if [ -n "$USB" ]; then
    mount -o remount,rw "$USB" 2>/dev/null || true
fi
"""


def png_to_vcg(png_path):
    """Конвертирует PNG 800x480 в формат R340G .vcg (BGRA8888 + 4 байта XOR LE)."""
    fd_raw, raw_path = tempfile.mkstemp(suffix=".bgra")
    os.close(fd_raw)
    fd_ps1, ps1_path = tempfile.mkstemp(suffix=".ps1")
    os.close(fd_ps1)
    try:
        ps_code = f'''
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$img = [System.Drawing.Image]::FromFile("{os.path.abspath(png_path)}")
if ($img.Width -ne 800 -or $img.Height -ne 480) {{
    throw "Expected 800x480 image, got $($img.Width)x$($img.Height)"
}}
$bmp = New-Object System.Drawing.Bitmap(800, 480, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
$g.DrawImage($img, 0, 0, 800, 480)
$g.Dispose()
$img.Dispose()

$rect = New-Object System.Drawing.Rectangle(0, 0, 800, 480)
$data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$rowBytes = 800 * 4
$out = New-Object byte[] (800 * 480 * 4)
for ($y = 0; $y -lt 480; $y++) {{
    $ptr = [IntPtr]::Add($data.Scan0, $y * $data.Stride)
    [System.Runtime.InteropServices.Marshal]::Copy($ptr, $out, $y * $rowBytes, $rowBytes)
}}
$bmp.UnlockBits($data)
$bmp.Dispose()
[System.IO.File]::WriteAllBytes("{raw_path}", $out)
'''
        with open(ps1_path, "w", encoding="utf-8-sig") as f:
            f.write(ps_code)
        res = subprocess.run(
            ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", ps1_path],
            capture_output=True,
        )
        if res.returncode != 0:
            err = res.stderr.decode("cp1251", errors="replace")
            out = res.stdout.decode("utf-8", errors="replace")
            raise RuntimeError(f"PowerShell png_to_vcg failed ({res.returncode}): {out}\n{err}")

        pix = open(raw_path, "rb").read()
        expected_len = 800 * 480 * 4
        if len(pix) != expected_len:
            raise RuntimeError(f"Unexpected BGRA size: {len(pix)} != {expected_len}")

        xor_val = 0
        for (word,) in struct.iter_unpack("<I", pix):
            xor_val ^= word
        return pix + struct.pack("<I", xor_val)
    finally:
        for p in (raw_path, ps1_path):
            if os.path.exists(p):
                os.remove(p)


def add_bytes(tf, name, data, mode=0o644):
    ti = tarfile.TarInfo(name=name)
    ti.size = len(data)
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    tf.addfile(ti, io.BytesIO(data))


def add_dir(tf, name, mode=0o755):
    ti = tarfile.TarInfo(name=name)
    ti.type = tarfile.DIRTYPE
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    tf.addfile(ti)


def build_logo_tar(png_path, out_tar):
    vcg_bytes = png_to_vcg(png_path)
    vcg_md5 = hashlib.md5(vcg_bytes).hexdigest()

    before_sh = (f"""#!/bin/sh
{find_usb_sh}
EXP_BIN_MD5="{flash_bin_md5}"
EXP_VCG_MD5="{vcg_md5}"
LOG="/tmp/logo_install.log"
[ -n "$USB" ] && LOG="$USB/logo_install.log"

echo "=== R340G LOGO INSTALL START ===" > "$LOG"
date >> "$LOG" 2>&1

SRC_BIN="/sysupdate/system/tmp/flash_logo"
SRC_VCG="/sysupdate/system/tmp/logo.vcg"
if [ ! -f "$SRC_BIN" ] || [ ! -f "$SRC_VCG" ]; then
    if [ -n "$USB" ]; then
        TARF=$(ls "$USB"/std_plus_pss-6.5inch*logo*.tar 2>/dev/null | head -n 1)
        if [ -n "$TARF" ]; then
            mkdir -p /tmp/logo_ext
            tar -xf "$TARF" -C /tmp/logo_ext tmp/flash_logo tmp/logo.vcg >> "$LOG" 2>&1
            SRC_BIN="/tmp/logo_ext/tmp/flash_logo"
            SRC_VCG="/tmp/logo_ext/tmp/logo.vcg"
        fi
    fi
fi

if [ ! -f "$SRC_BIN" ] || [ ! -f "$SRC_VCG" ]; then
    echo "ERROR: flash_logo or logo.vcg not found!" >> "$LOG"
    sync
    exit 0
fi

if command -v md5sum >/dev/null 2>&1; then
    GOT_BIN_MD5=$(md5sum "$SRC_BIN" | awk '{{print $1}}')
    GOT_VCG_MD5=$(md5sum "$SRC_VCG" | awk '{{print $1}}')
    echo "BIN MD5=$GOT_BIN_MD5 (expected=$EXP_BIN_MD5)" >> "$LOG"
    echo "VCG MD5=$GOT_VCG_MD5 (expected=$EXP_VCG_MD5)" >> "$LOG"
    if [ "$GOT_BIN_MD5" != "$EXP_BIN_MD5" ] || [ "$GOT_VCG_MD5" != "$EXP_VCG_MD5" ]; then
        echo "ERROR: MD5 mismatch! Aborting safely before touching MTD5." >> "$LOG"
        sync
        exit 0
    fi
fi

cp -f "$SRC_BIN" /tmp/flash_logo_run >> "$LOG" 2>&1
chmod 755 /tmp/flash_logo_run
BACKUP_ARG=""
[ -n "$USB" ] && BACKUP_ARG="$USB/logo_backup_orig.vcg"

/tmp/flash_logo_run "$SRC_VCG" "$BACKUP_ARG" >> "$LOG" 2>&1
RC=$?
rm -rf /tmp/flash_logo_run /tmp/logo_ext >> "$LOG" 2>&1 || true

if [ "$RC" -eq 0 ]; then
    echo "=== LOGO INSTALL OK ===" >> "$LOG"
else
    echo "=== LOGO INSTALL FAILED (rc=$RC) ===" >> "$LOG"
fi
sync
""").replace("\r\n", "\n").encode("utf-8")

    os.makedirs(os.path.dirname(os.path.abspath(out_tar)), exist_ok=True)
    with tarfile.open(out_tar, "w") as tf:
        add_bytes(tf, "config.txt", config_txt, 0o644)
        add_dir(tf, "opt")
        add_bytes(tf, "opt/stdplus.ini", stdplus_ini, 0o644)
        add_dir(tf, "script")
        add_bytes(tf, "script/before_app_update.sh", before_sh, 0o755)
        add_bytes(tf, "script/after_app_update.sh", after_sh, 0o755)
        add_dir(tf, "tmp")
        add_bytes(tf, "tmp/logo_pkg_ok", b"", 0o644)
        add_bytes(tf, "tmp/flash_logo", flash_bin_bytes, 0o755)
        add_bytes(tf, "tmp/logo.vcg", vcg_bytes, 0o644)

    raw = open(out_tar, "rb").read()
    print(f"Built {out_tar}: {len(raw)} bytes, TAR_MD5={hashlib.md5(raw).hexdigest()}, VCG_MD5={vcg_md5}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python build_logo_patch.py <input_800x480.png> [output.tar]")
        raise SystemExit(1)
    in_png = sys.argv[1]
    out_tar = (
        sys.argv[2]
        if len(sys.argv) >= 3
        else os.path.join(BASE_DIR, "std_plus_pss-6.5inch_logo_install.tar")
    )
    build_logo_tar(in_png, out_tar)
