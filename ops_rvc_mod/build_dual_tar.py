import hashlib
import io
import os
import tarfile

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.dirname(BASE_DIR)
SO_PATH = os.path.join(BASE_DIR, "libops_dual.so")
OUT_ROOT = os.path.join(PROJECT_ROOT, "releases")

# Штатные контрольные суммы оригинального /opt/hmi (SW 5516)
ORIG_HMI_MD5_5516 = "9e28b9d04312f21f7cddd8539aefdf9d"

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

so_bytes = open(SO_PATH, "rb").read()
SO_MD5 = hashlib.md5(so_bytes).hexdigest()
print(f"Expected ORIG HMI 5516 MD5: {ORIG_HMI_MD5_5516}")
print(f"Expected libops_dual.so MD5: {SO_MD5} ({len(so_bytes)} bytes)")

config_txt = (
    "kernel_update:0\n"
    "bootloader_update:0\n"
    "vip_update:0\n"
    "bt_update:0\n"
    "middleware_update:1\n"
    "[file]:[tmp/ops_pkg_ok]\n"
).encode("utf-8")

after_sh = b"#!/bin/sh\nsync\n"

wrapper_hmi = """#!/bin/sh
PSS_TRY="/pss1/ops_boot_try"
PSS_DIS="/pss1/ops_disabled"
ORIG_BIN="/opt/orig/hmi"
[ -x /opt/hmi.orig ] && [ ! -x "$ORIG_BIN" ] && ORIG_BIN="/opt/hmi.orig"

if [ -f "$PSS_DIS" ]; then
    rm -f "$PSS_TRY"
    exec "$ORIG_BIN" "$@"
fi

for p in /tmp/race/mount/base/* /tmp/race/mount/base /sysupdate/mntPoint /media/* /media/*/* /mnt/*; do
    if [ -f "$p/disable_ops.txt" ]; then
        exec "$ORIG_BIN" "$@"
    fi
done

if [ ! -f /opt/lib/libops_overlay.so ] || [ ! -x "$ORIG_BIN" ]; then
    exec "$ORIG_BIN" "$@"
fi

TRY_CNT=0
if [ -f "$PSS_TRY" ]; then
    TRY_CNT=$(cat "$PSS_TRY" 2>/dev/null || echo 1)
fi

case "$TRY_CNT" in
    ""|0) NEXT_CNT=1 ;;
    1)    NEXT_CNT=2 ;;
    2)    NEXT_CNT=3 ;;
    *)
        rm -f "$PSS_TRY"
        echo 1 > "$PSS_DIS" 2>/dev/null || true
        sync
        exec "$ORIG_BIN" "$@"
        ;;
esac

if echo "$NEXT_CNT" > "$PSS_TRY" 2>/dev/null; then
    sync
    ( sleep 25 && rm -f "$PSS_TRY" && sync ) >/dev/null 2>&1 &
    LD_PRELOAD=/opt/lib/libops_overlay.so exec "$ORIG_BIN" "$@"
else
    exec "$ORIG_BIN" "$@"
fi
""".replace("\r\n", "\n")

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

install_sh = (f"""#!/bin/sh
{find_usb_sh}
EXP_SO_MD5="{SO_MD5}"
EXP_ORIG_5516="{ORIG_HMI_MD5_5516}"

LOG="/tmp/ops_install.log"
[ -n "$USB" ] && LOG="$USB/ops_install.log"

echo "=== OPS DUAL-SCREEN INSTALL START ===" > "$LOG"
date >> "$LOG" 2>&1
mount -o remount,rw / >> "$LOG" 2>&1 || true

rm -f /pss1/ops_boot_try /pss1/ops_disabled /pss1/ops_live.log /pss1/ops_prev.log /tmp/ops_overlay_booting /tmp/ops_overlay.log /tmp/ops_dual.log >> "$LOG" 2>&1 || true
sync

SRC_SO="/sysupdate/system/tmp/libops_overlay.so"
if [ ! -f "$SRC_SO" ] && [ -n "$USB" ]; then
    TARF=$(ls "$USB"/std_plus_pss-6.5inch*ops_install*.tar 2>/dev/null | head -n 1)
    if [ -n "$TARF" ]; then
        mkdir -p /tmp/ops_ext
        tar -xf "$TARF" -C /tmp/ops_ext tmp/libops_overlay.so >> "$LOG" 2>&1
        SRC_SO="/tmp/ops_ext/tmp/libops_overlay.so"
    fi
fi

if [ ! -f "$SRC_SO" ]; then
    echo "ERROR: libops_overlay.so not found!" >> "$LOG"
    sync
    exit 0
fi

if command -v md5sum >/dev/null 2>&1; then
    GOT_SO_MD5=$(md5sum "$SRC_SO" | awk '{{print $1}}')
    echo "SRC_SO MD5=$GOT_SO_MD5 (expected=$EXP_SO_MD5)" >> "$LOG"
    if [ "$GOT_SO_MD5" != "$EXP_SO_MD5" ]; then
        echo "ERROR: libops_overlay.so MD5 mismatch! Aborting safely." >> "$LOG"
        sync
        exit 0
    fi
fi

mkdir -p /opt/orig /opt/lib

if [ -f /opt/hmi.orig ] && [ ! -f /opt/orig/hmi ]; then
    mv -f /opt/hmi.orig /opt/orig/hmi >> "$LOG" 2>&1
    chmod 755 /opt/orig/hmi
fi

if [ ! -f /opt/orig/hmi ]; then
    if head -n 1 /opt/hmi 2>/dev/null | grep -q "^#!"; then
        echo "ERROR: /opt/hmi is already a script without /opt/orig/hmi, aborting!" >> "$LOG"
        sync
        exit 0
    fi
    HMI_SZ=$(wc -c < /opt/hmi 2>/dev/null || echo 0)
    if [ "$HMI_SZ" -lt 5000000 ]; then
        echo "ERROR: /opt/hmi size ($HMI_SZ) too small for ELF, aborting!" >> "$LOG"
        sync
        exit 0
    fi
    cp -p /opt/hmi /opt/orig/hmi >> "$LOG" 2>&1
    chmod 755 /opt/orig/hmi
    sync
    if command -v md5sum >/dev/null 2>&1; then
        ORIG_DST_MD5=$(md5sum /opt/orig/hmi | awk '{{print $1}}')
        ORIG_SRC_MD5=$(md5sum /opt/hmi | awk '{{print $1}}')
        echo "Backup MD5=$ORIG_DST_MD5 src=$ORIG_SRC_MD5 (5516=$EXP_ORIG_5516)" >> "$LOG"
        if [ "$ORIG_DST_MD5" != "$ORIG_SRC_MD5" ]; then
            echo "ERROR: backup copy MD5 mismatch! Removing broken backup and aborting!" >> "$LOG"
            rm -f /opt/orig/hmi
            sync
            exit 0
        fi
    fi
else
    ORIG_CUR_MD5=$(md5sum /opt/orig/hmi 2>/dev/null | awk '{{print $1}}')
    echo "/opt/orig/hmi already exists (md5=$ORIG_CUR_MD5), keeping original backup." >> "$LOG"
fi

if command -v md5sum >/dev/null 2>&1; then
    ORIG_CHK=$(md5sum /opt/orig/hmi 2>/dev/null | awk '{{print $1}}')
    if [ "$ORIG_CHK" != "$EXP_ORIG_5516" ]; then
        echo "ERROR: /opt/orig/hmi MD5 ($ORIG_CHK) != SW 5516 ($EXP_ORIG_5516)! Aborting safely." >> "$LOG"
        sync
        exit 0
    fi
fi

cp -f "$SRC_SO" /opt/lib/libops_overlay.so >> "$LOG" 2>&1
chmod 755 /opt/lib/libops_overlay.so
sync

if command -v md5sum >/dev/null 2>&1; then
    INST_SO_MD5=$(md5sum /opt/lib/libops_overlay.so | awk '{{print $1}}')
    if [ "$INST_SO_MD5" != "$EXP_SO_MD5" ]; then
        echo "ERROR: installed libops_overlay.so MD5 mismatch ($INST_SO_MD5)! Rolling back!" >> "$LOG"
        rm -f /opt/lib/libops_overlay.so
        sync
        exit 0
    fi
fi

if [ ! -x /opt/orig/hmi ]; then
    echo "ERROR: /opt/orig/hmi missing or not executable, aborting!" >> "$LOG"
    sync
    exit 0
fi

rm -f /opt/hmi
cat << 'EOF_WRAPPER' > /opt/hmi
{wrapper_hmi}EOF_WRAPPER
chmod 755 /opt/hmi

sync
ls -la /opt/hmi /opt/orig/hmi /opt/lib/libops_overlay.so >> "$LOG" 2>&1
echo "=== INSTALL OK ===" >> "$LOG"
sync
""").replace("\r\n", "\n").encode("utf-8")

uninstall_sh = (f"""#!/bin/sh
{find_usb_sh}
LOG="/tmp/ops_uninstall.log"
[ -n "$USB" ] && LOG="$USB/ops_uninstall.log"

echo "=== OPS OVERLAY UNINSTALL START ===" > "$LOG"
mount -o remount,rw / >> "$LOG" 2>&1 || true

if [ -f /opt/orig/hmi ]; then
    rm -f /opt/hmi
    mv -f /opt/orig/hmi /opt/hmi >> "$LOG" 2>&1
    chmod 755 /opt/hmi
    rmdir /opt/orig 2>/dev/null || true
    echo "Restored /opt/hmi from /opt/orig/hmi" >> "$LOG"
elif [ -f /opt/hmi.orig ]; then
    rm -f /opt/hmi
    mv -f /opt/hmi.orig /opt/hmi >> "$LOG" 2>&1
    chmod 755 /opt/hmi
    echo "Restored /opt/hmi from /opt/hmi.orig" >> "$LOG"
else
    echo "WARNING: original hmi backup not found!" >> "$LOG"
fi

rm -f /opt/lib/libops_overlay.so /pss1/ops_collapsed /pss1/ops_collapsed.tmp /pss1/ops_boot_try /pss1/ops_disabled /tmp/ops_overlay_booting /tmp/ops_overlay.log >> "$LOG" 2>&1
sync
ls -la /opt/hmi >> "$LOG" 2>&1
command -v md5sum >/dev/null 2>&1 && md5sum /opt/hmi >> "$LOG" 2>&1
echo "=== UNINSTALL DONE ===" >> "$LOG"
sync
""").replace("\r\n", "\n").encode("utf-8")

getlog_sh = (f"""#!/bin/sh
{find_usb_sh}
if [ -n "$USB" ]; then
    OUT="$USB/ops_diag"
    mkdir -p "$OUT"
    [ -f /tmp/ops_dual.log ] && cp -f /tmp/ops_dual.log "$OUT/ops_dual.log"
    [ -f /pss1/ops_live.log ] && cp -f /pss1/ops_live.log "$OUT/ops_live.log"
    [ -f /pss1/ops_prev.log ] && cp -f /pss1/ops_prev.log "$OUT/ops_prev.log"
    [ -f /tmp/ops_overlay.log ] && cp -f /tmp/ops_overlay.log "$OUT/ops_overlay.log"
    [ -f /tmp/ops_install.log ] && cp -f /tmp/ops_install.log "$OUT/ops_install_tmp.log"
    [ -f /pss1/ops_boot_try ] && cp -f /pss1/ops_boot_try "$OUT/pss1_ops_boot_try.txt"
    [ -f /pss1/ops_disabled ] && cp -f /pss1/ops_disabled "$OUT/pss1_ops_disabled.txt"
    [ -f /opt/stdplus.ini ] && cp -f /opt/stdplus.ini "$OUT/stdplus.ini"
    ps > "$OUT/ps.txt" 2>&1
    ls -la /opt/hmi /opt/orig/hmi /opt/lib/libops_overlay.so /pss1 /tmp /tmp/race/mount/base > "$OUT/files.txt" 2>&1
    command -v md5sum >/dev/null 2>&1 && md5sum /opt/lib/libops_overlay.so /opt/orig/hmi > "$OUT/md5.txt" 2>&1
    head -n 45 /opt/hmi > "$OUT/hmi_wrapper.txt" 2>&1 || true
    dmesg > "$OUT/dmesg.txt" 2>&1
    sync
    echo "OK" > "$OUT/DONE.txt"
    sync
fi
""").replace("\r\n", "\n").encode("utf-8")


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


def build_tar(subdir, tar_name, script_bytes, include_so=False):
    d = os.path.join(OUT_ROOT, subdir)
    os.makedirs(d, exist_ok=True)
    out = os.path.join(d, tar_name)
    with tarfile.open(out, "w") as tf:
        add_bytes(tf, "config.txt", config_txt, 0o644)
        add_dir(tf, "opt")
        add_bytes(tf, "opt/stdplus.ini", stdplus_ini, 0o644)
        add_dir(tf, "script")
        add_bytes(tf, "script/before_app_update.sh", script_bytes, 0o755)
        add_bytes(tf, "script/after_app_update.sh", after_sh, 0o755)
        add_dir(tf, "tmp")
        add_bytes(tf, "tmp/ops_pkg_ok", b"", 0o644)
        if include_so:
            add_bytes(tf, "tmp/libops_overlay.so", so_bytes, 0o755)
    print(f"Built {out} ({os.path.getsize(out)} bytes, md5={hashlib.md5(open(out, 'rb').read()).hexdigest()})")


if __name__ == "__main__":
    build_tar("2_ops_rvc_mod", "std_plus_pss-6.5inch_ops_install.tar", install_sh, include_so=True)
    build_tar("3_uninstall_ops", "std_plus_pss-6.5inch_ops_uninstall.tar", uninstall_sh, include_so=False)
    build_tar("4_get_log", "std_plus_pss-6.5inch_ops_getlog.tar", getlog_sh, include_so=False)
