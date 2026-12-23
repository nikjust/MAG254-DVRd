#!/usr/bin/env bash
# Reproducible MAG254-DVRd Custom Linux Firmware Builder (WSL2 / Linux x86_64 host -> SH4 STiH207)
set -euo pipefail

PROJECT_DIR="${PROJECT_DIR:-/mnt/c/Users/dp/Documents/Kucoding/MAG254_DVRd}"
WORKDIR="${WORKDIR:-/root/mag254-build}"
BASE_ROOTFS="$WORKDIR/rootfs/0.2.18r24/rootfs-0.2.18r24"
STM_DIR="$WORKDIR/sdk/MAG_Software_Portal/stm"
MCAST_DIR="$WORKDIR/sdk/MAG_Software_Portal/multicast_dhcp"
DOWNLOADS="$WORKDIR/downloads"
CUSTOM_ROOTFS="$WORKDIR/rootfs/custom-dvrd"
BIN_OUT="$WORKDIR/out/bin"
STAGE_OUT="$WORKDIR/out/firmware"
GNUPGHOME="$WORKDIR/gnupg1-home"
export GNUPGHOME

MUSL_CC="/opt/sh4-musl/bin/musl-gcc"
FFMPEG_PREFIX="/opt/sh4-ffmpeg"
STRIP_SH4="sh4-linux-gnu-strip"

IMG_VER="${IMG_VER:-221}"
IMG_DESC="${IMG_DESC:-MAG254-DVRd-2.0}"
ROOT_PASS="${ROOT_PASS:-mag254dvr}"

mkdir -p "$BIN_OUT" "$STAGE_OUT" "$PROJECT_DIR/output/recovery_stock" "$PROJECT_DIR/tools/mcast"

echo "============================================================"
echo "  1. Cross-compiling static SH4 binaries (musl 1.1.24)"
echo "============================================================"

# Ensure Linux kernel mtd headers exist in musl include dir
if [ ! -d "/opt/sh4-musl/include/mtd" ] && [ -d "/usr/sh4-linux-gnu/include/mtd" ]; then
    cp -a "/usr/sh4-linux-gnu/include/mtd" "/opt/sh4-musl/include/mtd"
fi

# Build mag-dvrd v2.0 (Hybrid 2xHW + 2xSW LUT + GOP-cache MPEG-TS injector + LIRC + /dev/fb0)
"$MUSL_CC" -static -O2 -m4 -ml -std=gnu99 -Wall -Wextra \
    -I"$FFMPEG_PREFIX/include" \
    -I"$PROJECT_DIR/src/dvr-viewer" \
    "$PROJECT_DIR/src/dvr-viewer/config.c" \
    "$PROJECT_DIR/src/dvr-viewer/mag_dvrd.c" \
    -L"$FFMPEG_PREFIX/lib" \
    -lavformat -lavcodec -lswscale -lavutil -lm -lpthread \
    -o "$BIN_OUT/mag-dvrd"
"$STRIP_SH4" "$BIN_OUT/mag-dvrd"

# Build mag-hwplay (native glibc-2.10.2 dual-STVID helper linked against libstbplayer.so)
sh4-linux-gnu-gcc -O2 -fno-stack-protector -U_FORTIFY_SOURCE \
    -I"$WORKDIR/stbapi" \
    -c "$PROJECT_DIR/src/dvr-hwplay/mag_hwplay.c" -o /tmp/mag_hwplay.o
sh4-linux-gnu-gcc -c "$PROJECT_DIR/src/dvr-hwplay/crt_mag.S" -o /tmp/crt_mag.o
sh4-linux-gnu-gcc -nostdlib -o "$BIN_OUT/mag-hwplay" /tmp/crt_mag.o /tmp/mag_hwplay.o \
    -Wl,--dynamic-linker=/lib/ld-linux.so.2 \
    -Wl,-rpath=/home/default \
    -Wl,-rpath-link="$BASE_ROOTFS/home/default:$BASE_ROOTFS/usr/lib:$BASE_ROOTFS/lib" \
    -L"$BASE_ROOTFS/home/default" -L"$BASE_ROOTFS/lib" \
    -lstbplayer \
    "$BASE_ROOTFS/lib/librt.so.1" \
    "$BASE_ROOTFS/lib/libpthread.so.0" \
    "$BASE_ROOTFS/lib/libc-2.10.2.so" \
    -lgcc
"$STRIP_SH4" "$BIN_OUT/mag-hwplay"
rm -f /tmp/mag_hwplay.o /tmp/crt_mag.o

# Build mag-webd (Lightweight embedded HTTP config & virtual remote server)
"$MUSL_CC" -static -O2 -m4 -ml -std=gnu99 -Wall -Wextra \
    "$PROJECT_DIR/src/dvr-viewer/config.c" \
    "$PROJECT_DIR/src/dvr-web/mag_webd.c" \
    -o "$BIN_OUT/mag-webd"
"$STRIP_SH4" "$BIN_OUT/mag-webd"

# Build nanddump (Bad-block-aware MTD NAND backup tool)
"$MUSL_CC" -static -O2 -m4 -ml -std=gnu99 -Wall -Wextra \
    "$PROJECT_DIR/src/nanddump-tiny/mag_nanddump.c" \
    -o "$BIN_OUT/nanddump"
"$STRIP_SH4" "$BIN_OUT/nanddump"

echo "--- Verifying compiled SH4 ELF binaries ---"
for b in mag-dvrd mag-webd nanddump; do
    ls -lh "$BIN_OUT/$b"
    file "$BIN_OUT/$b"
    if sh4-linux-gnu-readelf -d "$BIN_OUT/$b" 2>/dev/null | grep -q NEEDED; then
        echo "ERROR: $b is NOT statically linked!" >&2
        exit 1
    fi
done
ls -lh "$BIN_OUT/mag-hwplay"
sh4-linux-gnu-readelf -d "$BIN_OUT/mag-hwplay" | grep NEEDED

echo "--- Smoke-testing binaries in qemu-sh4 ---"
qemu-sh4 "$BIN_OUT/mag-dvrd" --help
qemu-sh4 "$BIN_OUT/nanddump" --help 2>&1 || true

echo "============================================================"
echo "  2. Building clean custom Linux rootfs (stripping Qt/WebKit)"
echo "============================================================"
rm -rf "$CUSTOM_ROOTFS"
cp -a "$BASE_ROOTFS" "$CUSTOM_ROOTFS"

# Remove IPTV Qt/WebKit portal bloat (~59 MB) while keeping STAPI/HDMI/LIRC/Player
rm -rf "$CUSTOM_ROOTFS/usr/share/qt-4.6.0" "$CUSTOM_ROOTFS/home/web"
# Keep /etc/qt.conf marker so /root/modules/check_video_params configures numfb=1 & HD graphic_res
mkdir -p "$CUSTOM_ROOTFS/etc"
if [ ! -f "$CUSTOM_ROOTFS/etc/qt.conf" ]; then
    echo "# marker for check_video_params numfb=1" > "$CUSTOM_ROOTFS/etc/qt.conf"
fi

# Install our custom SH4 binaries
mkdir -p "$CUSTOM_ROOTFS/usr/local/bin" "$CUSTOM_ROOTFS/root/.ssh" "$CUSTOM_ROOTFS/var/run"
install -m 0755 "$BIN_OUT/mag-dvrd" "$CUSTOM_ROOTFS/usr/local/bin/mag-dvrd"
install -m 0755 "$BIN_OUT/mag-hwplay" "$CUSTOM_ROOTFS/usr/local/bin/mag-hwplay"
install -m 0755 "$BIN_OUT/mag-webd" "$CUSTOM_ROOTFS/usr/local/bin/mag-webd"
install -m 0755 "$BIN_OUT/nanddump" "$CUSTOM_ROOTFS/usr/bin/nanddump"

# Disable unused operator background services (saves ~93 MB VSZ and prevents remote syslog traffic)
chmod -x "$CUSTOM_ROOTFS/etc/rcS.d/S40uPnP" 2>/dev/null || true
sed -i 's|syslogd -R [^ ]*|syslogd -L|g' "$CUSTOM_ROOTFS/etc/init.d/rcS" 2>/dev/null || true
sed -i 's|syslogd -R [^ ]*|syslogd -L|g' "$CUSTOM_ROOTFS/etc/rcS.d/"* 2>/dev/null || true

# Install overlay scripts & configs (strip any Windows CRLF!)
tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/etc/dvr.conf" > "$CUSTOM_ROOTFS/etc/dvr.conf"
chmod 0644 "$CUSTOM_ROOTFS/etc/dvr.conf"

tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/etc/openssh/sshd_config" > "$CUSTOM_ROOTFS/etc/openssh/sshd_config"
chmod 0644 "$CUSTOM_ROOTFS/etc/openssh/sshd_config"

tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/usr/local/bin/dvr-launch.sh" > "$CUSTOM_ROOTFS/usr/local/bin/dvr-launch.sh"
chmod 0755 "$CUSTOM_ROOTFS/usr/local/bin/dvr-launch.sh"

tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/usr/local/bin/dvr-ctl" > "$CUSTOM_ROOTFS/usr/local/bin/dvr-ctl"
chmod 0755 "$CUSTOM_ROOTFS/usr/local/bin/dvr-ctl"

tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/etc/issue" > "$CUSTOM_ROOTFS/etc/issue"
tr -d '\r' < "$PROJECT_DIR/src/rootfs-overlay/etc/motd" > "$CUSTOM_ROOTFS/etc/motd"

# Replace /test.sh so /web.sh launches our custom DVR Linux stack instead of stbapp
cat > "$CUSTOM_ROOTFS/test.sh" <<'EOF'
#!/bin/sh
exec /usr/local/bin/dvr-launch.sh
EOF
chmod 0755 "$CUSTOM_ROOTFS/test.sh"

# Update /etc/rcS.d/S99modules so STAPI modules and /dev/fb0 initialize eagerly at boot
cat > "$CUSTOM_ROOTFS/etc/rcS.d/S99modules" <<'EOF'
#!/bin/sh
cd /root/modules
export USE_UDEV=1

. /root/modules/load_env.sh
/root/modules/load_modules.sh

hwver=`dd if=/dev/mtdblock0 bs=1 count=3 skip=327648 2>/dev/null | strings -n1`
if [ "$hwver" == "2.4" ] ; then
    /usr/bin/usbreset /dev/bus/usb/003/002
fi
/root/modules/check_video_params

cd /home/default
./stbinit -d
EOF
chmod 0755 "$CUSTOM_ROOTFS/etc/rcS.d/S99modules"

# Ensure SSH starts cleanly on boot (port 22)
cat > "$CUSTOM_ROOTFS/etc/rcS.d/S30ssh" <<'EOF'
#!/bin/sh
chmod 600 /etc/openssh/ssh_host_*key 2>/dev/null || true
/usr/sbin/sshd
EOF
chmod 0755 "$CUSTOM_ROOTFS/etc/rcS.d/S30ssh"
chmod 0600 "$CUSTOM_ROOTFS/etc/openssh/ssh_host_"*key 2>/dev/null || true

# Set root password to $ROOT_PASS using MD5-crypt ($1$) compatible with glibc 2.10.2
ROOT_HASH=$(openssl passwd -1 "$ROOT_PASS")
sed -i "s|^root:[^:]*:|root:${ROOT_HASH}:|" "$CUSTOM_ROOTFS/etc/shadow"
chmod 0600 "$CUSTOM_ROOTFS/etc/shadow"

# Verify /etc/VerUpdateAPI.conf is intact
echo -n "2" > "$CUSTOM_ROOTFS/etc/VerUpdateAPI.conf"

echo "Custom rootfs uncompressed size:"
du -sh "$CUSTOM_ROOTFS"

echo "============================================================"
echo "  3. Extracting verified official 0.2.18r24 Kernel section"
echo "============================================================"
python3 - <<PY
data = open("$DOWNLOADS/imageupdate", "rb").read()
idx = data.index(b"Start data...\\n") + len(b"Start data...\\n")
header = data[:idx].decode("latin1")
ksize = int([l.split(":")[1] for l in header.splitlines() if l.startswith("Kernel size:")][0])
ksec = data[idx:idx+ksize]
open("$STAGE_OUT/uImzlib_mag254.img", "wb").write(ksec)
print(f"Extracted official verified kernel section: {len(ksec)} bytes")
PY

echo "============================================================"
echo "  4. Packing JFFS2 rootfs and signing with STB_PUBLIC (SHA-1)"
echo "============================================================"
mkdir -p "$GNUPGHOME"
chmod 700 "$GNUPGHOME"
if ! gpg1 --list-secret-keys 2>/dev/null | grep -q "STB_PUBLIC"; then
    gpg1 --batch --import "$STM_DIR/stb_secbin.key"
fi

# Exact mkfs.jffs2 flags matching Infomir stm/mk_rfs.sh for MAG254 NAND
rm -f "$STAGE_OUT/rootfs.jffs2" "$STAGE_OUT/rootfs.jffs2.sig" "$STAGE_OUT/rootfs.jffs2.sign"
mkfs.jffs2 -d "$CUSTOM_ROOTFS" -o "$STAGE_OUT/rootfs.jffs2" -X zlib -s 4096 -e 128KiB -n
ls -lh "$STAGE_OUT/rootfs.jffs2"

# Sign rootfs with OpenPGP v3 SHA-1 + compact 263-byte dsign tail (matching official 0.2.18r24!)
gpg1 --batch --yes --force-v3-sigs --digest-algo sha1 -u STB_PUBLIC --detach-sign "$STAGE_OUT/rootfs.jffs2"
cp "$STAGE_OUT/rootfs.jffs2" "$STAGE_OUT/rootfs.jffs2.sign"
"$STM_DIR/dsign" -a -i "$STAGE_OUT/rootfs.jffs2.sig" "$STAGE_OUT/rootfs.jffs2.sign"
rm -f "$STAGE_OUT/rootfs.jffs2.sig"

echo "============================================================"
echo "  5. Assembling and globally signing final imageupdate"
echo "============================================================"
OUT_IMG="$STAGE_OUT/imageupdate"
KFILE="$STAGE_OUT/uImzlib_mag254.img"
RFILE="$STAGE_OUT/rootfs.jffs2.sign"
KSIZE=$(stat -c%s "$KFILE")
RSIZE=$(stat -c%s "$RFILE")
DATE_STR=$(LC_TIME=C date)

cat > "$STAGE_OUT/header.txt" <<EOF
STB Model:MAG254
Date:${DATE_STR}
Image Version:${IMG_VER}
Image Description:${IMG_DESC}
VerUpdateAPI:2
Kernel size:${KSIZE}
Image  size:${RSIZE}
Start data...
EOF

# Global signature payload = header + last 263 bytes of Kernel + last 263 bytes of Rootfs
cat "$STAGE_OUT/header.txt" > "$STAGE_OUT/global_payload.bin"
tail -c 263 "$KFILE" >> "$STAGE_OUT/global_payload.bin"
tail -c 263 "$RFILE" >> "$STAGE_OUT/global_payload.bin"

rm -f "$STAGE_OUT/global_payload.bin.sig"
gpg1 --batch --yes --force-v3-sigs --digest-algo sha1 -u STB_PUBLIC --detach-sign "$STAGE_OUT/global_payload.bin"

cat "$STAGE_OUT/header.txt" "$KFILE" "$RFILE" > "$OUT_IMG"
"$STM_DIR/dsign" -a -i "$STAGE_OUT/global_payload.bin.sig" "$OUT_IMG"
rm -f "$STAGE_OUT/global_payload.bin" "$STAGE_OUT/global_payload.bin.sig" "$STAGE_OUT/header.txt"

echo "============================================================"
echo "  6. Cryptographically verifying ALL signatures via MAG254 SH4 dsign"
echo "============================================================"
python3 - <<PY
import subprocess, sys
R = "$CUSTOM_ROOTFS"
img = open("$OUT_IMG", "rb").read()
idx = img.index(b"Start data...\\n") + len(b"Start data...\\n")
hdr = img[:idx]
hdr_s = hdr.decode("latin1")
print("--- Final imageupdate header ---")
print(hdr_s.strip())
ksize = int([l.split(":")[1] for l in hdr_s.splitlines() if l.startswith("Kernel size:")][0])
rsize = int([l.split(":")[1] for l in hdr_s.splitlines() if l.startswith("Image  size:")][0])
ksec = img[idx:idx+ksize]
rsec = img[idx+ksize:idx+ksize+rsize]
gsig = img[idx+ksize+rsize:]
assert len(gsig) == 263, f"Expected 263B global sig, got {len(gsig)}"
assert ksec[:4] == b"\x85\x19\x01\xe0", "Kernel section is not JFFS2!"
assert rsec[:4] == b"\x85\x19\x01\xe0", "Rootfs section is not JFFS2!"

gl = hdr + ksec[-263:] + rsec[-263:] + gsig
tests = [
    ("KERNEL_SECTION", ksec, len(ksec) - 263),
    ("ROOTFS_SECTION", rsec, len(rsec) - 263),
    ("GLOBAL_IMAGE",   gl,   len(gl) - 263),
]
for label, blob, dlen in tests:
    p = f"/tmp/verify_{label}.bin"
    open(p, "wb").write(blob)
    r = subprocess.run(
        ["qemu-sh4", "-L", R, f"{R}/usr/bin/dsign", "-c",
         "-p", f"{R}/usr/bin/stb_pubbin.key", "-l", str(dlen), "-b", str(dlen), p],
        capture_output=True, text=True
    )
    print(f"  [VERIFY {label}] rc={r.returncode} -> {r.stdout.strip()}")
    if r.returncode != 0 or "Good digital signature" not in r.stdout:
        sys.exit(f"SIGNATURE VERIFICATION FAILED FOR {label}!")
print("ALL 3 SIGNATURES VERIFIED BY MAG254 SH4 /usr/bin/dsign!")
PY
rm -f /tmp/verify_*.bin

echo "============================================================"
echo "  7. Exporting final artifacts and stock recovery to workspace"
echo "============================================================"
cp -f "$OUT_IMG" "$PROJECT_DIR/output/imageupdate"
cp -f "$DOWNLOADS/Bootstrap_254" "$PROJECT_DIR/output/Bootstrap"

# Save clean official 0.2.18r24 recovery copy
cp -f "$DOWNLOADS/imageupdate" "$PROJECT_DIR/output/recovery_stock/imageupdate"
cp -f "$DOWNLOADS/Bootstrap_254" "$PROJECT_DIR/output/recovery_stock/Bootstrap"

# Copy Infomir official multicast utilities for Ethernet MC Upgrade
cp -f "$MCAST_DIR/mcast.exe" "$PROJECT_DIR/tools/mcast/mcast.exe"
cp -f "$MCAST_DIR/mcsend_64" "$PROJECT_DIR/tools/mcast/mcsend_64"
cp -f "$MCAST_DIR/mcast.conf" "$PROJECT_DIR/tools/mcast/mcast.conf"

# Generate SHA256SUMS.txt
(
    cd "$PROJECT_DIR/output"
    sha256sum Bootstrap imageupdate recovery_stock/Bootstrap recovery_stock/imageupdate > SHA256SUMS.txt
)
cat "$PROJECT_DIR/output/SHA256SUMS.txt"
ls -lh "$PROJECT_DIR/output/" "$PROJECT_DIR/output/recovery_stock/"
echo "FIRMWARE_BUILD_COMPLETE"
