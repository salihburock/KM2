#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0
D=/data/adb/keymap
rm -f /data/adb/ksu/bin/keymap
# Keep the user's own scripts, if there are any.
rm -rf "$D/active" "$D/new" "$D/edit" "$D/keymap.conf" "$D/keymap.log" "$D/log.tmp" \
  "$D/daemon.pid" "$D/loading" "$D/driver.params"
rmdir "$D/scripts" "$D" 2>/dev/null
