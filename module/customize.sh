# SPDX-License-Identifier: GPL-2.0
D=/data/adb/keymap
mkdir -p "$D/scripts"
chmod 700 "$D"
if [ -e "$D/keymap.conf" ]; then
  ui_print "- Keeping your settings in $D/keymap.conf"
else
  cp "$MODPATH/keymap.conf" "$D/keymap.conf"
  chmod 600 "$D/keymap.conf"
fi
rm -f "$D/loading"
[ -e /proc/modules ] || ui_print "! This kernel cannot load modules yet, flash the keymap kernel too"
set_perm "$MODPATH/keymap" 0 0 0755
set_perm "$MODPATH/keymapd" 0 0 0755
