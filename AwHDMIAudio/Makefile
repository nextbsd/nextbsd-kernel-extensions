# Sound over HDMI on the Allwinner A64: the audio side of the DesignWare HDMI
# transmitter plus the I2S2 controller feeding it. NextBSD's own code, in
# src/. sound(4), the clock and reset frameworks and simplebus are compiled
# into the kernel.
.PATH:	${.CURDIR}/src
KMOD=	aw_hdmi_audio
# The generated interface headers are listed so the module also builds
# without KERNBUILDDIR.
SRCS=	aw_hdmi_audio.c bus_if.h device_if.h ofw_bus_if.h \
	channel_if.h feeder_if.h mixer_if.h clkdev_if.h hwreset_if.h

.include <bsd.kmod.mk>
