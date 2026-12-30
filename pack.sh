#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Build the driver and pack the KernelSU module zip.
set -e
cd "$(dirname "$0")"
driver/build.sh > build.log 2>&1 || { tail -30 build.log; exit 1; }
rm -f keymap-module.zip
rm -rf pkg && mkdir pkg
cp -r module/. pkg/
helper/build.sh
cp helper/keymapd pkg/keymapd
llvm-strip --strip-debug -o pkg/keymap.ko driver/keymap.ko
modinfo pkg/keymap.ko | grep vermagic
(cd pkg && python3 - <<'P'
import os, zipfile
with zipfile.ZipFile('../keymap-module.zip', 'w', zipfile.ZIP_DEFLATED) as z:
    for root, _, files in os.walk('.'):
        for f in sorted(files):
            p = os.path.join(root, f)
            z.write(p, os.path.relpath(p, '.'))
P
)
rm -rf pkg
