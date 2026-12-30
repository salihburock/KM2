#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0
MODDIR=${0%/*}
umask 077
D=/data/adb/keymap
mkdir -p "$D"
[ -d /data/adb/ksu/bin ] && ln -sf "$MODDIR/keymap" /data/adb/ksu/bin/keymap
log() { echo "[$(date '+%m-%d %H:%M:%S')] $*" >> "$D/keymap.log"; }

# If the last load ended in a reboot, do not try again on our own.
if [ -e "$D/loading" ]; then
  log "phone restarted while loading the driver, staying off (keymap start to retry)"
  exit 0
fi
i=0
while [ "$(getprop sys.boot_completed)" != 1 ] && [ $i -lt 120 ]; do sleep 1; i=$((i + 1)); done
[ -e "$D/keymap.log" ] && tail -n 200 "$D/keymap.log" > "$D/log.tmp" && mv "$D/log.tmp" "$D/keymap.log"
: > "$D/loading"
sync
sh "$MODDIR/keymap" boot >> "$D/keymap.log" 2>&1
sleep 60
rm -f "$D/loading"
