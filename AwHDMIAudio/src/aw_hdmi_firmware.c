/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * The HDMI transmitter while the firmware's picture stays up.
 *
 * Without the display driver nobody owns the HDMI node: the firmware programs
 * the display engine, the timing controller and the DesignWare transmitter,
 * and the kernel draws into the framebuffer it left behind. This attachment
 * then owns the node, for sound only. It never writes video timing, PHY or
 * video clock registers; the picture stays the firmware's.
 *
 * The display driver needs the same node, and which of two kexts loads first
 * is up to chance. So this one keeps away from the node unless the owner of
 * the machine says that the firmware's picture is to stay.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/bus.h>

#include <dev/hdmi/dwc_hdmireg.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include "aw_hdmi_audio.h"

/* DesignWare HDMI transmitter registers dwc_hdmireg.h does not name. */
#define	AWHA_DESIGN_ID_13		0x13
#define	AWHA_FC_AVICONF2_QUANT_MASK	0x0c
#define	AWHA_FC_AVICONF2_QUANT_FULL	0x08
#define	AWHA_FC_AUDICONF0_CC_2CH	0x10
#define	AWHA_FC_AUDSV_2CH_VALID		0xee
#define	AWHA_FC_AUDSCHNLS7		0x106e
#define	 AWHA_CHNLS7_FS_48000		0x02
#define	AWHA_FC_AUDSCHNLS8		0x106f
#define	 AWHA_CHNLS8_WORDLEN_16		0x02
#define	AWHA_AUD_CONF0_FIFO_RESET	0x80
#define	AWHA_MC_SWRSTZ_I2S_RESET	0x08

/* The PHY block also holds the address scrambler of the transmitter. */
#define	AWHA_PHY_READ_EN		0x10
#define	 AWHA_PHY_READ_EN_KEY		0x54524545
#define	AWHA_PHY_UNSCRAMBLE		0x14
#define	 AWHA_PHY_UNSCRAMBLE_KEY	0x42494e47
#define	AWHA_PHY_STATUS			0x38
#define	 AWHA_PHY_STATUS_HPD		(1 << 19)

#define	AWHA_RID_PHY		1

struct awha_fw_softc {
	struct awha_softc	common;		/* must be first, for pcm(4) */
	device_t		dev;
	struct resource		*hdmi_res;
	struct resource		*phy_res;
	struct sx		lock;		/* transmitter setup */
};

static struct ofw_compat_data compat_data[] = {
	{ "allwinner,sun50i-a64-dw-hdmi",	1 },
	{ NULL,					0 }
};

static int awha_fw_standalone = 0;
TUNABLE_INT("hw.aw_hdmi_audio.standalone", &awha_fw_standalone);

/*
 * The firmware selects DVI signaling when it could not read the monitor's
 * EDID, and DVI carries no sound. Whether the monitor understands HDMI is
 * then unknown, so the switch is the owner's decision.
 */
static int awha_fw_force_hdmi = 0;
TUNABLE_INT("hw.aw_hdmi_audio.force_hdmi", &awha_fw_force_hdmi);

#define	HDMI_RD(sc, reg)	bus_read_1((sc)->hdmi_res, (reg))
#define	HDMI_WR(sc, reg, val)	bus_write_1((sc)->hdmi_res, (reg), (val))
#define	PHY_RD(sc, reg)		bus_read_4((sc)->phy_res, (reg))
#define	PHY_WR(sc, reg, val)	bus_write_4((sc)->phy_res, (reg), (val))

static bool
awha_fw_mode(struct awha_fw_softc *sc)
{

	return ((HDMI_RD(sc, HDMI_FC_INVIDCONF) &
	    HDMI_FC_INVIDCONF_DVI_MODEZ_HDMI_MODE) != 0);
}

static void
awha_fw_set_mode(struct awha_fw_softc *sc, bool hdmi)
{
	uint8_t val;
	int i;

	if (hdmi) {
		/*
		 * The framebuffer is full range RGB. Without this a sink
		 * assumes limited range for a television mode once it sees
		 * HDMI signaling and crushes black and white.
		 */
		val = HDMI_RD(sc, HDMI_FC_AVICONF2);
		val &= ~AWHA_FC_AVICONF2_QUANT_MASK;
		val |= AWHA_FC_AVICONF2_QUANT_FULL;
		HDMI_WR(sc, HDMI_FC_AVICONF2, val);
	}

	val = HDMI_RD(sc, HDMI_FC_INVIDCONF);
	val &= ~HDMI_FC_INVIDCONF_DVI_MODEZ_HDMI_MODE;
	if (hdmi) {
		val |= HDMI_FC_INVIDCONF_DVI_MODEZ_HDMI_MODE;
	}
	HDMI_WR(sc, HDMI_FC_INVIDCONF, val);

	/*
	 * The frame composer of this core generation can stall after a
	 * change of FC_INVIDCONF; a TMDS soft reset followed by rewriting
	 * the register is the documented way out, as in dwc_hdmi(4).
	 */
	HDMI_WR(sc, HDMI_MC_SWRSTZ, (uint8_t)~HDMI_MC_SWRSTZ_TMDSSWRST_REQ);
	for (i = 0; i < 4; i++) {
		HDMI_WR(sc, HDMI_FC_INVIDCONF, val);
	}
}

static int
awha_fw_start(void *hdmi, uint32_t rate)
{
	struct awha_fw_softc *sc;
	uint32_t n;
	uint8_t val;

	/* The channel status below says so. */
	if (rate != 48000) {
		return (EINVAL);
	}
	sc = hdmi;
	sx_xlock(&sc->lock);

	/* The resets below only act on a clocked audio block. */
	val = HDMI_RD(sc, HDMI_MC_CLKDIS);
	val &= ~HDMI_MC_CLKDIS_AUDCLK_DISABLE;
	HDMI_WR(sc, HDMI_MC_CLKDIS, val);

	/* A stale FIFO would shift the channels against the new format. */
	HDMI_WR(sc, HDMI_AUD_CONF0, AWHA_AUD_CONF0_FIFO_RESET);
	HDMI_WR(sc, HDMI_MC_SWRSTZ, (uint8_t)~AWHA_MC_SWRSTZ_I2S_RESET);

	HDMI_WR(sc, HDMI_AUD_CONF0,
	    HDMI_AUD_CONF0_INTERFACE_IIS | HDMI_AUD_CONF0_I2SINEN_CH2);
	HDMI_WR(sc, HDMI_AUD_CONF1,
	    HDMI_AUD_CONF1_DATAMODE_IIS | HDMI_AUD_CONF1_DATWIDTH_16BIT);
	HDMI_WR(sc, HDMI_AUD_CONF2, 0);
	HDMI_WR(sc, HDMI_AUD_INPUTCLKFS, HDMI_AUD_INPUTCLKFS_64);

	/*
	 * N is the value HDMI recommends, 128 * fs / 1000. CTS is left to
	 * the transmitter, which measures it: the audio and the pixel clock
	 * come from different PLLs, so no fixed CTS would be right.
	 */
	n = 128 * rate / 1000;
	HDMI_WR(sc, HDMI_AUD_N3, 0);
	HDMI_WR(sc, HDMI_AUD_CTS3, 0);
	HDMI_WR(sc, HDMI_AUD_CTS2, 0);
	HDMI_WR(sc, HDMI_AUD_CTS1, 0);
	HDMI_WR(sc, HDMI_AUD_N3, (n >> 16) & 0x0f);
	HDMI_WR(sc, HDMI_AUD_N2, (n >> 8) & 0xff);
	HDMI_WR(sc, HDMI_AUD_N1, n & 0xff);

	/* Audio infoframe: two channels, everything else per the stream. */
	HDMI_WR(sc, HDMI_FC_AUDICONF0, AWHA_FC_AUDICONF0_CC_2CH);
	HDMI_WR(sc, HDMI_FC_AUDICONF1, 0);
	HDMI_WR(sc, HDMI_FC_AUDICONF2, 0);
	HDMI_WR(sc, HDMI_FC_AUDICONF3, 0);
	HDMI_WR(sc, HDMI_FC_AUDSCONF, 0);
	HDMI_WR(sc, HDMI_FC_AUDSV, AWHA_FC_AUDSV_2CH_VALID);
	HDMI_WR(sc, AWHA_FC_AUDSCHNLS7, AWHA_CHNLS7_FS_48000);
	HDMI_WR(sc, AWHA_FC_AUDSCHNLS8, AWHA_CHNLS8_WORDLEN_16);
	sx_xunlock(&sc->lock);
	return (0);
}

static void
awha_fw_stop(void *hdmi)
{
	struct awha_fw_softc *sc;
	uint8_t val;

	sc = hdmi;
	sx_xlock(&sc->lock);
	val = HDMI_RD(sc, HDMI_MC_CLKDIS);
	val |= HDMI_MC_CLKDIS_AUDCLK_DISABLE;
	HDMI_WR(sc, HDMI_MC_CLKDIS, val);
	sx_xunlock(&sc->lock);
}

static bool
awha_fw_sink(void *hdmi, struct aw_hdmi_snd_sink *sink)
{
	struct awha_fw_softc *sc;

	sc = hdmi;
	/* The firmware does not pass the EDID on: hot plug is all there is. */
	memset(sink, 0, sizeof(*sink));
	return ((PHY_RD(sc, AWHA_PHY_STATUS) & AWHA_PHY_STATUS_HPD) != 0);
}

static void
awha_fw_hook(void *hdmi __unused, aw_hdmi_snd_changed_t *changed __unused,
    void *arg __unused)
{

	/* The firmware set its mode before the kernel started. */
}

static uint8_t
awha_fw_read(void *hdmi, uint32_t reg)
{
	struct awha_fw_softc *sc;

	sc = hdmi;
	return (HDMI_RD(sc, reg));
}

static const struct aw_hdmi_snd_ops awha_fw_ops = {
	.start	= awha_fw_start,
	.stop	= awha_fw_stop,
	.sink	= awha_fw_sink,
	.hook	= awha_fw_hook,
	.read	= awha_fw_read,
};

static int
awha_fw_sysctl_hdmi_mode(SYSCTL_HANDLER_ARGS)
{
	struct awha_fw_softc *sc;
	int error, mode;

	sc = arg1;
	mode = awha_fw_mode(sc) ? 1 : 0;
	error = sysctl_handle_int(oidp, &mode, 0, req);
	if (error != 0 || req->newptr == NULL) {
		return (error);
	}
	if (mode != 0 && mode != 1) {
		return (EINVAL);
	}
	sx_xlock(&sc->lock);
	if ((mode == 1) != awha_fw_mode(sc)) {
		awha_fw_set_mode(sc, mode == 1);
	}
	sx_xunlock(&sc->lock);
	return (0);
}

static int
awha_fw_probe(device_t dev)
{
	static bool told = false;

	if (!ofw_bus_status_okay(dev)) {
		return (ENXIO);
	}
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0) {
		return (ENXIO);
	}
	if (awha_fw_standalone == 0) {
		if (!told) {
			told = true;
			printf("aw_hdmi_audio: HDMI sound waits for the "
			    "display driver; to use it without one, set "
			    "hw.aw_hdmi_audio.standalone=1 at boot\n");
		}
		return (ENXIO);
	}
	device_set_desc(dev, "Allwinner A64 HDMI");
	/* Below the display driver, should both be asked at once. */
	return (BUS_PROBE_LOW_PRIORITY);
}

static void
awha_fw_release(struct awha_fw_softc *sc)
{

	if (sc->phy_res != NULL) {
		awha_release_resource(sc->dev, SYS_RES_MEMORY, AWHA_RID_PHY,
		    sc->phy_res);
	}
	if (sc->hdmi_res != NULL) {
		bus_release_resource(sc->dev, SYS_RES_MEMORY, 0, sc->hdmi_res);
	}
	sx_destroy(&sc->lock);
}

static int
awha_fw_attach(device_t dev)
{
	struct awha_fw_softc *sc;
	phandle_t phy;
	pcell_t xref;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->lock, device_get_nameunit(dev));

	rid = 0;
	sc->hdmi_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->hdmi_res == NULL) {
		device_printf(dev, "cannot map the HDMI registers\n");
		error = ENXIO;
		goto fail;
	}

	if (OF_getencprop(ofw_bus_get_node(dev), "phys", &xref,
	    sizeof(xref)) <= 0) {
		device_printf(dev, "HDMI node names no PHY\n");
		error = ENXIO;
		goto fail;
	}
	phy = OF_node_from_xref(xref);
	error = awha_adopt_resource(dev, phy, SYS_RES_MEMORY, AWHA_RID_PHY,
	    &sc->phy_res);
	if (error != 0) {
		device_printf(dev, "cannot map the PHY registers\n");
		goto fail;
	}

	/*
	 * The firmware scrambles the register addresses of the transmitter
	 * again before it starts the kernel; the standard DesignWare layout
	 * appears only after this key is written.
	 */
	PHY_WR(sc, AWHA_PHY_READ_EN, AWHA_PHY_READ_EN_KEY);
	PHY_WR(sc, AWHA_PHY_UNSCRAMBLE, AWHA_PHY_UNSCRAMBLE_KEY);
	if (HDMI_RD(sc, HDMI_DESIGN_ID) != AWHA_DESIGN_ID_13) {
		device_printf(dev, "unexpected HDMI transmitter id 0x%02x\n",
		    HDMI_RD(sc, HDMI_DESIGN_ID));
		error = ENXIO;
		goto fail;
	}
	if ((HDMI_RD(sc, HDMI_MC_CLKDIS) & HDMI_MC_CLKDIS_TMDSCLK_DISABLE) !=
	    0) {
		device_printf(dev, "the firmware left the display off\n");
		error = ENXIO;
		goto fail;
	}

	/* First, so that nothing has to be undone once the device exists. */
	if (!awha_fw_mode(sc)) {
		if (awha_fw_force_hdmi != 0) {
			awha_fw_set_mode(sc, true);
		} else {
			device_printf(dev, "the firmware selected DVI "
			    "signaling: no sound until dev.pcm.%d.hdmi_mode "
			    "is set to 1\n", device_get_unit(dev));
		}
	}
	error = awha_attach_common(&sc->common, dev, dev, &awha_fw_ops, sc);
	if (error != 0) {
		goto fail;
	}
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "hdmi_mode", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    awha_fw_sysctl_hdmi_mode, "I",
	    "Signaling: 1 HDMI (carries sound), 0 DVI");
	return (0);

fail:
	awha_fw_release(sc);
	return (error);
}

static int
awha_fw_detach(device_t dev)
{
	struct awha_fw_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = awha_detach_common(&sc->common);
	if (error != 0) {
		return (error);
	}
	awha_fw_release(sc);
	return (0);
}

static device_method_t awha_fw_methods[] = {
	DEVMETHOD(device_probe,		awha_fw_probe),
	DEVMETHOD(device_attach,	awha_fw_attach),
	DEVMETHOD(device_detach,	awha_fw_detach),
	DEVMETHOD_END
};

static driver_t awha_fw_driver = {
	"pcm",
	awha_fw_methods,
	sizeof(struct awha_fw_softc),
};

DRIVER_MODULE(aw_hdmi_audio, simplebus, awha_fw_driver, NULL, NULL);
SIMPLEBUS_PNP_INFO(compat_data);
