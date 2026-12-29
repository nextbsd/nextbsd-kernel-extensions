# AwHDMIAudio

Sound over HDMI on the Allwinner A64 (Pine A64 and relatives).

## What it drives

There is no display driver for the A64: U-Boot programs the display engine, the
timing controller and the DesignWare HDMI transmitter, and the kernel draws into
the framebuffer U-Boot leaves behind. Nothing owns the HDMI node
(`allwinner,sun50i-a64-dw-hdmi`), so this kext attaches to it, for sound only:

- the audio side of the transmitter: audio clock, I2S input, N with measured
  CTS, audio infoframe, channel status;
- the I2S2 controller, which is wired to the transmitter inside the SoC and has
  no pins: bus clock, reset, module clock, 16 bit stereo out of a FIFO filled
  from its interrupt.

It never writes video timing, PHY or video clock registers. The sound device is
a play-only `pcm` named "Allwinner A64 HDMI" with a software volume.

## Why it does not use the device tree's I2S2 node and a sound card node

- The I2S2 node is disabled in the mainline device tree and no sound card node
  ties it to HDMI. NextBSD boots without a loader on these boards, so an
  overlay would have to be applied by the boot script on every board.
- `audio_soc` binds its two ends once, before the root file system is mounted;
  a kext loads later and would never be found.
- The clock driver registers no module clock for I2S2, so `aw_i2s` cannot
  attach to that node.

The kext takes the resources of the I2S2 node itself and refuses to attach when
that node is enabled, because another driver may then own the controller. The
module clock gate is set through the clock device's register interface until
the clock driver knows `CLK_I2S2`.

## HDMI or DVI signaling

Sound exists only with HDMI signaling. U-Boot selects DVI when it could not
read the monitor's EDID. Whether the monitor understands HDMI is then unknown,
so the kext leaves the choice to the owner:

- `hw.aw_hdmi_audio.force_hdmi=1` in the kernel environment (on these boards a
  word in `nextbsd-env.txt`) switches to HDMI signaling at attach;
- `sysctl dev.pcm.N.hdmi_mode=1` does it at run time, `0` goes back to DVI.

The switch also marks the picture as full range RGB in the AVI infoframe.

## Sample rate

The device runs at exactly 48 kHz, 16 bit stereo; pcm(4) converts other rates.
The audio PLL is shared with the analog codec, whose driver sets it to the same
24.576 MHz. 44.1 kHz would need another PLL rate and detune the analog output.

A kernel without nextbsd-kernel's patch 0188 cannot set the PLL to that rate;
the kext then says so and does not attach.

## Sysctls

| Name | Meaning |
|---|---|
| `dev.pcm.N.hdmi_mode` | 1 HDMI signaling, 0 DVI (read and write) |
| `dev.pcm.N.connected` | a sink asserts hot plug detect (audiod reads this) |
| `dev.pcm.N.fifo_underruns` | times the I2S transmit FIFO ran empty |
| `dev.pcm.N.regs` | audio related register values, for reports |
