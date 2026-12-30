# AwHDMIAudio

Sound over HDMI on the Allwinner A64 (Pine A64 and relatives).

## What it drives

- The I2S2 controller, which is wired to the HDMI transmitter inside the SoC and
  has no pins: bus clock, reset, module clock, 16 bit stereo out of a FIFO
  filled from its interrupt.
- A play-only `pcm` named "Allwinner A64 HDMI" with a software volume in front
  of it.

The transmitter belongs to whoever drives the display, so the kext reaches it
only through the interface in `src/aw_hdmi_snd.h`. There are two attachments:

| Owner of the transmitter | Attachment | Needs |
|---|---|---|
| the display driver, `AllwinnerDisplayKMS.kext` | child of its `sun8i_dw_hdmi` device | nothing |
| nobody, the picture is U-Boot's | the HDMI node itself (`src/aw_hdmi_firmware.c`) | `hw.aw_hdmi_audio.standalone=1` |

**With the display driver** its DesignWare code sets up the audio side: HDMI or
DVI signaling from the EDID, clock regeneration for the pixel clock, infoframe.
For a monitor that plays sound although its EDID does not say so, set
`hw.sun4i_kms.force_hdmi_audio=1`, see that driver's README.
The kext has that repeated after every mode set. The display driver works
without this kext, and either may load first.

**Without it** the kext drives the audio side of the transmitter itself and
never writes video timing, PHY or video clock registers.

Both drivers want the same node and kextd loads kexts in no particular order.
So the kext takes the node only when `hw.aw_hdmi_audio.standalone=1` says that
no display driver will come; otherwise it prints one line and waits. If the
display driver is loaded all the same, it says who holds the transmitter and
does not start.

`aw_hdmi_snd.h` is also in nextbsd-kernel-extensions-graphics
(`graphics/sun4i_kms/`). Change both copies together and raise
`AW_HDMI_SND_VERSION`; kexts with different versions refuse each other.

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

## HDMI or DVI signaling without the display driver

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
| `dev.pcm.N.connected` | 1 while a display that takes sound is there (audiod reads this); without the display driver, while hot plug is detected |
| `dev.pcm.N.sink` | what the display's EDID says it can play; `forced: ...` when only the display driver's `hw.sun4i_kms.force_hdmi_audio` says that it plays sound; `unknown` without the display driver |
| `dev.pcm.N.hdmi_mode` | 1 HDMI signaling, 0 DVI (read and write); only without the display driver |
| `dev.pcm.N.fifo_underruns` | times the I2S transmit FIFO ran empty |
| `dev.pcm.N.regs` | audio related register values, for reports |
