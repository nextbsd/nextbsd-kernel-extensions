#
# Copyright (c) 2026 Simon Peter
#
# SPDX-License-Identifier: BSD-2-Clause
#
# NextBSD boot script for Allwinner arm64 boards. U-Boot's distro boot runs it
# as boot.scr from the FAT partition, which also has to hold nextbsd-env.txt
# (one line, bootargs=<kernel arguments>) and the kernel as kernel8-a64.img.
# The Raspberry Pi firmware never reads this file, so one card can serve both
# families.

# Trial of a new U-Boot without replacing this one: when the marker file is
# there, remove it FIRST, then start u-boot-trial.img (U-Boot proper behind a
# Linux Image header, see mk-trial-image.py). The trial runs this script again
# and, the marker being gone, boots normally. If the trial hangs, a power cycle
# comes back here with no marker. Nothing is started while the marker remains,
# because that would repeat the trial on every boot.
if test -e ${devtype} ${devnum}:${distro_bootpart} u-boot-trial.marker; then
	fatrm ${devtype} ${devnum}:${distro_bootpart} u-boot-trial.marker
	if test -e ${devtype} ${devnum}:${distro_bootpart} u-boot-trial.marker; then
		echo "boot.scr: trial marker could not be removed, no trial"
	else
		if load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} u-boot-trial.img; then
			echo "boot.scr: starting u-boot-trial.img once"
			booti ${kernel_addr_r} - ${fdtcontroladdr}
		fi
	fi
fi

# USB stick although this card is bootable. The card comes first in U-Boot's
# boot order, so the stick has to be asked for: "u" held at power-on
# (nextbsd_usb, this boot only) or a file named boot-usb on this partition
# (every boot until it is removed). Only when this script runs from the card,
# or a stick carrying the file would loop. If the stick has nothing to boot,
# the card boots as usual.
if test "${devtype}" = mmc; then
	setenv nb_usb 0
	if test "${nextbsd_usb}" = 1; then
		setenv nb_usb 1
	fi
	if test -e ${devtype} ${devnum}:${distro_bootpart} boot-usb; then
		setenv nb_usb 1
	fi
	if test ${nb_usb} = 1; then
		setenv nextbsd_usb
		setenv nb_devnum ${devnum}
		setenv nb_part ${distro_bootpart}
		echo "boot.scr: trying USB first"
		run bootcmd_usb0
		echo "boot.scr: nothing bootable on USB, booting from the card"
		setenv devtype mmc
		setenv devnum ${nb_devnum}
		setenv distro_bootpart ${nb_part}
	fi
fi

# Work on a copy: U-Boot's own device tree must stay intact for its drivers.
fdt move ${fdtcontroladdr} ${fdt_addr_r} 0x20000
fdt addr ${fdt_addr_r}
fdt resize 8192

# nextbsd-env.txt holds bootargs=..., the same kernel arguments the Pi gets from cmdline.txt.
load ${devtype} ${devnum}:${distro_bootpart} ${scriptaddr} nextbsd-env.txt
env import -t ${scriptaddr} ${filesize} bootargs

# Set by U-Boot's menucmd when "v" was held at power-on. It only exists in this
# boot's environment, so the next boot is quiet again. -v is what "boot -v" in
# the loader gives on other machines; the kernel then shows text, not the splash.
if test "${nextbsd_verbose}" = 1; then
	setenv bootargs "${bootargs} -v"
fi

load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} kernel8-a64.img
booti ${kernel_addr_r} - ${fdt_addr_r}
