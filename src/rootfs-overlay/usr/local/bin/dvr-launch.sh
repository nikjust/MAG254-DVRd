#!/bin/sh
# MAG254-DVRd boot launcher (invoked by /web.sh instead of Qt/WebKit IPTV portal)

export PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export LD_LIBRARY_PATH=/home/default:/usr/lib:/lib

LOG=/ram/mag-dvrd.log
echo "=== MAG254-DVRd starting ($(date)) ===" >> "$LOG"

# Restore persisted config from /mnt/Userfs if present and /etc/dvr.conf is default
if [ -f /mnt/Userfs/dvr.conf ]; then
    cp -f /mnt/Userfs/dvr.conf /etc/dvr.conf 2>/dev/null || true
fi

# Ensure HD video output (1080p-50) with 720x576 exact 1:1 CIF 2x2 OSD plane if unset
CUR_TV=$(fw_printenv tvsystem 2>/dev/null)
CUR_TV=${CUR_TV#tvsystem=}
if [ -z "$CUR_TV" ] || [ "$CUR_TV" = "Auto" ]; then
    fw_setenv tvsystem 1080p-50 2>/dev/null || true
    fw_setenv graphicres 720 2>/dev/null || true
fi

# Source STAPI device paths & refresh video parameters
if [ -f /root/modules/load_env.sh ]; then
    . /root/modules/load_env.sh
fi
if [ -x /root/modules/check_video_params ]; then
    /root/modules/check_video_params >> "$LOG" 2>&1 || true
fi

# Ensure STAPI + /dev/fb0 initialized before starting DVR daemon
if [ ! -e /dev/fb0 ]; then
    echo "Initializing STAPI modules and /dev/fb0..." >> "$LOG"
    rm -f /ram/player_full_init /ram/player_modules_unload
    cd /root/modules
    export USE_UDEV=1
    . /root/modules/load_env.sh
    /root/modules/load_modules.sh >> "$LOG" 2>&1 || true
    /root/modules/check_video_params >> "$LOG" 2>&1 || true
    cd /home/default
    ./stbinit -d >> "$LOG" 2>&1 || true
fi

# Ensure SSH is running (critical for backups and remote administration)
if ! pidof sshd >/dev/null 2>&1; then
    /usr/sbin/sshd >> "$LOG" 2>&1 || true
fi

# Start Web UI config server under lightweight watchdog
(
    while true; do
        /usr/local/bin/mag-webd --config /etc/dvr.conf >> /ram/mag-webd.log 2>&1
        sleep 2
    done
) &

# Start 4-channel RTSP DVR viewer under watchdog
while true; do
    echo "Launching /usr/local/bin/mag-dvrd..." >> "$LOG"
    /usr/local/bin/mag-dvrd --config /etc/dvr.conf >> "$LOG" 2>&1
    echo "mag-dvrd exited with status $?, restarting in 2s..." >> "$LOG"
    sleep 2
done
