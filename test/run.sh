#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Test the driver, the helper and the config tool in an emulated ARM64 machine.
#
#   KERNEL_SRC, KERNEL_MAKE   as in driver/build.sh
#   TEST_OUT                  kernel build directory for the emulator (default: out-vm)
#   BUSYBOX                   static arm64 busybox (required)
#   QEMU                      default: qemu-system-aarch64
#   SOURCE                    test driver/, helper/ and module/ from this directory
#   TEST_KCFLAGS              extra compiler flags, if your kernel needs them
#   LOGS                      where the logs go (default: test/logs)
#   PARTS                     default: all. 1 behaviour, 2 random input, 3 load/unload,
#                             4 config tool and helper, 5 timer race, 6 impostor
#                             buttons, 7 changing binds while tapping
#
# The emulator kernel needs MODULES, INPUT_UINPUT, LEDS_USER, KEYBOARD_GPIO,
# GPIO_PL061, SERIAL_AMBA_PL011_CONSOLE and DEVTMPFS, and is best built with PROVE_LOCKING,
# DEBUG_ATOMIC_SLEEP, DEBUG_OBJECTS_TIMERS and KASAN. Each part takes under two
# minutes; they all run at the same time, with four virtual CPUs each.
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$top/build.env" ] && . "$top/build.env"
: "${KERNEL_SRC:?}" "${BUSYBOX:?set BUSYBOX to a static arm64 busybox}"
out=${TEST_OUT:-out-vm}
src=${SOURCE:-$top}
w=$(mktemp -d); trap 'rm -rf "$w"' EXIT
r=$w/root; m=$r/data/adb/modules/keymap
mkdir -p "$w/drv" "$r"/{bin,dev,proc,sys,tmp,system/bin} "$m"

cp "$src"/driver/{keymap.c,Makefile} "$w/drv/"
KERNEL_OUT=$out MODULE_DIR=$w/drv "$top/driver/build.sh" ${TEST_KCFLAGS:+KCFLAGS="$TEST_KCFLAGS"} > "$w/build.log" 2>&1 || { tail -20 "$w/build.log"; exit 1; }
cc=${CC:-aarch64-linux-gnu-gcc}
$cc -O2 -static -pthread -Wall -Wno-unused-result -o "$r/kmtest" "$top/test/kmtest.c"
$cc -O2 -static -Wall -Wno-unused-result -o "$r/kmpress" "$top/test/kmpress.c"
$cc -Os -static -pthread -Wall -Wextra -s -o "$m/keymapd" "$src/helper/keymapd.c"
cp "$BUSYBOX" "$r/bin/busybox"; cp "$top/test/cmd" "$r/bin/cmd"; cp "$top/test/init" "$r/init"
cp -r "$src"/module/. "$m/"
cp "$w/drv/keymap.ko" "$r/keymap.ko"; cp "$w/drv/keymap.ko" "$m/keymap.ko"
chmod 755 "$r/init" "$r"/bin/* "$m/keymapd"
(cd "$r" && find . | cpio -o -H newc -R 0:0 2>/dev/null | gzip -1) > "$w/initrd.gz"

logs=${LOGS:-$top/test/logs}; mkdir -p "$logs"
for p in ${PARTS:-1 2 3 4 5 6 7}; do
  timeout "${T:-110}" "${QEMU:-qemu-system-aarch64}" -M virt,gic-version=3,virtualization=on -cpu cortex-a76 -smp 4 -m 1536M \
    -nographic -no-reboot -nic none -kernel "$(cd "$KERNEL_SRC" && realpath "$out")/arch/arm64/boot/Image" -initrd "$w/initrd.gz" $QEMU_ARGS \
    -append "console=ttyAMA0 rdinit=/init panic=-1 loglevel=4 kfence.sample_interval=0 part=$p" > "$logs/part$p.log" 2>&1 < /dev/null &
done
wait || true
bad=0
for p in ${PARTS:-1 2 3 4 5 6 7}; do
  l=$logs/part$p.log
  # Only what happens after the kernel has booted.
  tests=$(sed -n '/BOOTED/,$p' "$l" | tr -d '\r')
  f=$(grep -acE "^FAIL|BUG:|WARNING:|KASAN:|Kernel panic" <<< "$tests" || true)
  if ! grep -aq ALLDONE <<< "$tests"; then echo "part $p: DID NOT FINISH"; bad=1; fi
  echo "part $p: $(grep -ac ^PASS <<< "$tests") passed, $f problems"
  [ "$f" = 0 ] || { bad=1; grep -aE "^FAIL|BUG:|WARNING:|KASAN:|Kernel panic" <<< "$tests" | head -8; }
done
exit $bad
