# KM2

**K**ey**M**ap **K**ernel **M**odule: remap the volume keys of an Android phone
inside the kernel. It handles tap, double tap and hold, with the screen on or off. A bind can switch the torch, press another key,
or run a command as root or in Termux.

It is a small kernel driver plus a KernelSU module with a command line tool, `keymap`,
and a WebUI. Nothing polls: between key presses there is no timer, thread or wakeup.

> [!WARNING]
> This is a kernel module. A bug in it can crash the phone, and it needs a kernel
> you built yourself. So far it has only run on one phone, a POCO X3 NFC (surya)
> with Linux 4.14 and KernelSU. If you just want to remap buttons, use
> [Key Mapper](https://github.com/keymapperorg/KeyMapper): it needs no custom
> kernel and does far more.

## How it works

| Part | What it does |
|---|---|
| `driver/keymap.c` | An input filter in front of evdev. It holds a key press back until it knows whether it is a tap, double tap or hold, then does the action. Anything without a bind is sent on as the original key, and combinations such as power + volume down keep working. |
| `helper/keymapd.c` | One sleeping process, about 0.2 MB. It runs commands, vibrates, and tells the driver whether the screen is on. |
| `module/` | KernelSU module: boot script, `keymap` command, WebUI and default settings. |

If the phone restarts while the driver is loading, the module leaves it off at the
next boot, so a crash there does not become a boot loop.

## What you need

- An arm64 phone with KernelSU. The WebUI needs the KernelSU manager.
- The source of the kernel it runs, built with `CONFIG_MODULES=y` and
  `CONFIG_MODULE_UNLOAD=y`, and that kernel flashed. The driver only loads into the
  exact kernel it was built for.
- `clang`/`lld` for the kernel, and `aarch64-linux-gnu-gcc` with a static libc for
  the helper.

The code is written for Linux 4.14. Newer kernels will need changes: some timer
functions were renamed, and GKI kernels may not let modules use `leds_list`, which
the torch depends on.

## Build and install

```sh
export KERNEL_SRC=~/my-kernel      # must be built already
export KERNEL_OUT=out              # its build directory
./pack.sh                          # makes keymap-module.zip
```

Set `KERNEL_MAKE` if your kernel needs another make command, see `driver/build.sh`.
Install the zip in the KernelSU manager and restart.

## Use

Open the module's WebUI, or use a root shell:

```sh
keymap                                      # menu
keymap show                                 # current binds
keymap bind volup hold any torch            # any = screen on or off
keymap bind voldown double on key play_pause
keymap bind voldown hold on run sh /data/adb/keymap/scripts/my.sh
keymap bind volup double any termux ~/my.sh
keymap set hold_ms 350
keymap off                                  # back to normal buttons
```

Settings live in `/data/adb/keymap/keymap.conf`, which explains every option.

- A `double` bind delays single taps of that key, by 0.3 s unless you change it.
- `termux` binds need Termux with `allow-external-apps = true` in
  `~/.termux/termux.properties`.

## Other phones

Put module parameters on one line in `/data/adb/keymap/driver.params`:

```
buttons=gpio-keys,qpnp_pon torch_leds=led:torch_0,led:torch_1 torch_switch=led:switch_2
```

- `buttons`: input devices with the volume and power keys, from
  `/proc/bus/input/devices`.
- `torch_leds`, `torch_switch`: names from `/sys/class/leds`.

These are the defaults. Some phones, for example with MediaTek chips, have no such LEDs, so the torch will
not work there without changing the driver.

## Security

- `/dev/keymap` and the settings are for root only. The driver never sees a command;
  it only passes on the number of a bind.
- **`run` commands run as root.** Do not start scripts from `/sdcard`: any app with
  file access could change them and take over the phone. Keep them in
  `/data/adb/keymap/scripts`. The tool warns about this.
- Binds for `any` and `off` also work while the phone is locked, for whoever is
  holding it.
- Only buttons built into the phone are used. A USB or Bluetooth keyboard that uses
  the same name is ignored.
- `CONFIG_MODULES` without `CONFIG_MODULE_SIG_FORCE` lets anything that already has
  root load code into the kernel.
- Apps can find out that the module is loaded.

There has been no independent review. Please report problems privately through
GitHub's "Report a vulnerability" button.

## Tests

`test/run.sh` runs the driver, helper and tool in an emulated ARM64 machine with
fake buttons and LEDs: behaviour, random input, timer races, loading and unloading,
impostor buttons, and changing binds while keys are pressed. It needs QEMU and a
kernel built for the emulator, see the top of the script.

## Licence

[GPL-2.0](LICENSE)
