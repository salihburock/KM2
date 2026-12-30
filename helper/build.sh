#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
set -e
cd "$(dirname "$0")"
${CC:-aarch64-linux-gnu-gcc} -Os -static -pthread -Wall -Wextra -s -o keymapd keymapd.c
