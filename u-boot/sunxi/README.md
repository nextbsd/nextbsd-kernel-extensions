# Boot loader for Allwinner arm64 boards

`build-u-boot-sunxi.sh <board> <tfa-platform> <workdir> <outdir>` builds, from the sources pinned
in `../SOURCES-sunxi`:

| File | What it is |
|---|---|
| `u-boot-sunxi-<board>.bin` | SPL, TF-A BL31 and U-Boot in one file |
| `boot-sunxi.scr` | the boot script (`boot.cmd`), the same for every board |
| `u-boot-sunxi-<board>-trial.img` | U-Boot alone, for trying a new build (below) |

Boards so far: `pine64_plus` (Pine A64+, TF-A platform `sun50i_a64`). A new board needs a
`nextbsd_<board>_fragment` and a line in the workflow's matrix.

## On the card

The boot ROM reads the loader from a fixed place, 8 KiB into the card, in front of the first
partition:

    dd if=u-boot-sunxi-pine64_plus.bin of=/dev/<card> bs=1k seek=8 conv=notrunc

U-Boot then runs `boot.scr` from the FAT partition. The script reads the kernel arguments from
`nextbsd-env.txt` (one line, `bootargs=...`), loads `kernel8-a64.img` and starts it with U-Boot's
own device tree. The Raspberry Pi firmware reads none of these files, so the same card can carry
both.

## What a boot looks like

Nothing is drawn before the operating system's splash: no logo, and the screen is taken out of
U-Boot's console before autoboot. The serial console (115200 8N1) always shows everything. HDMI is
still brought up, in HDMI mode unless the monitor's EDID says DVI, and passed to the kernel as a
simple framebuffer. A monitor that gives no EDID gets 1920x1080 at 60 Hz.

Keys, on the serial console or a USB keyboard, held at power-on:

| Key | Effect, for this boot only |
|---|---|
| `v` | U-Boot's text on the screen and a verbose kernel boot (`-v`) |
| `u` | boot from a USB stick first; the card boots if the stick has nothing to boot |
| any other | U-Boot prompt |

A file named `boot-usb` on the FAT partition does what `u` does on every boot.

U-Boot starts USB on every boot so that the keyboard can be read. With nothing plugged in that is
4.6 s of the 6.5 s from U-Boot's banner to the boot script (1.9 s without). Whether the kernel can
take the key instead is nextbsd/nextbsd#1178.

## Patches

The patches in `patches/` are listed with their hashes in `../SOURCES-sunxi`. 0008 fixes a hang
with `CONFIG_CONSOLE_MUX` on and `CONFIG_SYS_CONSOLE_IS_IN_ENV` off; the boards here keep the
latter on, because a `stdout` that names `vidconsole` is what gets the display probed.

## Trying a new build without replacing the loader

There is one loader position and no fallback: a loader that hangs means taking the card to
another computer. So a new U-Boot is first started from the installed one. Copy
`u-boot-sunxi-<board>-trial.img` to the FAT partition as `u-boot-trial.img`, create an empty file
`u-boot-trial.marker` next to it and reboot. `boot.scr` removes the marker first and then starts
the image with `booti`; the new U-Boot runs the script again and, the marker being gone, boots
normally. If it hangs, switching the power off and on is the way back, because the next boot
finds no marker. SPL and TF-A are not part of the trial; the trial covers U-Boot only.
