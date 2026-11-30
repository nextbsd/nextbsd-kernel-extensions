# brcmfmac, a native net80211 FullMAC driver for Broadcom/Cypress Wi-Fi,
# vendored from narqo/freebsd-brcmfmac (see VENDOR.md). It drives the
# Raspberry Pi 5 / 500+ BCM43455 over SDIO (sdiob(4), MMCCAM). Same sources
# as upstream's Makefile (src/Makefile.upstream), plus opt_platform.h for
# the device-tree personality.
.PATH:	${.CURDIR}/src
KMOD=	if_brcmfmac
SRCS=	cfg.c core.c debug.c fwil.c main.c msgbuf.c pcie.c scan.c sdio.c \
	sdpcm.c security.c
SRCS+=	device_if.h bus_if.h pci_if.h sdio_if.h opt_platform.h
CFLAGS+=	-I${.CURDIR}/src

.include <bsd.kmod.mk>
