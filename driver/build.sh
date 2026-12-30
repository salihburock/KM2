#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Build keymap.ko against a finished kernel build. The .ko only loads into the
# exact kernel it was built for.
#
#   KERNEL_SRC   kernel source directory (required)
#   KERNEL_OUT   build directory, relative to KERNEL_SRC or absolute (default: out)
#   KERNEL_MAKE  make command with your toolchain settings
#
# Defaults can go into a file named build.env next to pack.sh, one per line:
#   : "${KERNEL_SRC:=/path/to/kernel}"
set -e
here=$(cd "$(dirname "$0")" && pwd)
[ -f "$here/../build.env" ] && . "$here/../build.env"
: "${KERNEL_SRC:?set KERNEL_SRC to your kernel source directory}"
make=${KERNEL_MAKE:-make ARCH=arm64 LLVM=1 LLVM_IAS=1 CROSS_COMPILE=aarch64-linux-gnu-}
cd "$KERNEL_SRC"
$make O="${KERNEL_OUT:-out}" M="${MODULE_DIR:-$here}" modules "$@"
