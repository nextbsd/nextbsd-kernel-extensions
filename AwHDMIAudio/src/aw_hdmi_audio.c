/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Sound over HDMI on the Allwinner A64.
 *
 * The A64 has no display driver here: the firmware programs the display
 * engine, the timing controller and the DesignWare HDMI transmitter, and the
 * kernel draws into the framebuffer it left behind. This driver therefore
 * owns the HDMI node only for sound. It never writes video timing, PHY or
 * video clock registers; the picture stays the firmware's.
 *
 * Sound needs two blocks. The I2S2 controller is wired to the transmitter
 * inside the SoC and has no pins, so it serves no other purpose; its device
 * tree node is disabled in every mainline device tree and there is no sound
 * card node for it. Rather than depend on a device tree overlay, the driver
 * takes the resources of that node itself and refuses to attach when the
 * node is enabled, because another driver may then own the controller.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sbuf.h>
#include <sys/sysctl.h>

#include <machine/bus.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/openfirm.h>

#include <dev/clk/clk.h>
#include <dev/hwreset/hwreset.h>
#include <dev/hdmi/dwc_hdmireg.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif
#include <dev/sound/pcm/sound.h>

#include "clkdev_if.h"
#include "mixer_if.h"

/* DesignWare HDMI transmitter registers dwc_hdmireg.h does not name. */
#define	AWHA_DESIGN_ID_13		0x13
#define	AWHA_FC_AVICONF2_QUANT_MASK	0x0c
#define	AWHA_FC_AVICONF2_QUANT_FULL	0x08
#define	AWHA_FC_AUDICONF0_CC_2CH	0x10
#define	AWHA_FC_AUDSV_2CH_VALID		0xee
#define	AWHA_FC_AUDSCHNLS7		0x106e
#define	 AWHA_CHNLS7_FS_44100		0x00
#define	 AWHA_CHNLS7_FS_UNKNOWN		0x01
#define	 AWHA_CHNLS7_FS_48000		0x02
#define	 AWHA_CHNLS7_FS_32000		0x03
#define	 AWHA_CHNLS7_ACCURACY_VARIABLE	0x20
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

/* I2S/PCM controller of the H3 generation, transmit side. */
#define	I2S_CTL			0x00
#define	 I2S_CTL_BCLK_OUT	(1 << 18)
#define	 I2S_CTL_LRCK_OUT	(1 << 17)
#define	 I2S_CTL_SDO0_EN	(1 << 8)
#define	 I2S_CTL_MODE_LEFT	(1 << 4)
#define	 I2S_CTL_TXEN		(1 << 2)
#define	 I2S_CTL_GEN		(1 << 0)
#define	I2S_FMT0		0x04
#define	 I2S_FMT0_LRCK_PERIOD(n)	(((n) - 1) << 8)
#define	 I2S_FMT0_SR_16		(3 << 4)
#define	 I2S_FMT0_SW_32		(7 << 0)
#define	I2S_ISTA		0x0c
#define	 I2S_ISTA_TXU		(1 << 6)
#define	 I2S_ISTA_TXE		(1 << 4)
#define	I2S_FCTL		0x14
#define	 I2S_FCTL_FTX		(1 << 25)
#define	 I2S_FCTL_TXTL(n)	((n) << 12)
#define	I2S_FSTA		0x18
#define	 I2S_FSTA_TXE_CNT(v)	(((v) >> 16) & 0xff)
#define	I2S_INT			0x1c
#define	 I2S_INT_TXEI_EN	(1 << 4)
#define	I2S_TXFIFO		0x20
#define	I2S_CLKD		0x24
#define	 I2S_CLKD_MCLKO_EN	(1 << 8)
#define	 I2S_CLKD_BCLKDIV_8	(5 << 4)
#define	 I2S_CLKD_MCLKDIV_1	(1 << 0)
#define	I2S_TXCNT		0x28
#define	I2S_CHCFG		0x30
#define	 I2S_CHCFG_TX_SLOTS(n)	((n) - 1)
#define	I2S_TX0CHSEL		0x34
#define	 I2S_TXCHSEL_OFFSET(n)	((n) << 12)
#define	 I2S_TXCHSEL_EN(mask)	((mask) << 4)
#define	 I2S_TXCHSEL_CHANS(n)	((n) - 1)
#define	I2S_TX0CHMAP		0x44

#define	I2S_FIFO_DEPTH		128
#define	I2S_FIFO_TRIGGER	(I2S_FIFO_DEPTH / 2)
#define	I2S_BCLK_PER_FRAME	64
#define	I2S_MOD_TO_BCLK		8

/*
 * The clock driver registers no module clock for I2S2 (the device tree
 * calls it CLK_I2S2), only an unnamed mux without the gate, so the gate and
 * source are set through the clock device's register interface.
 */
#define	CCU_I2S2_CLK		0xb8
#define	 CCU_I2S_GATE		(1U << 31)
#define	 CCU_I2S_SRC_MASK	(3 << 16)
#define	 CCU_I2S_SRC_PLL_AUDIO	(3 << 16)

#define	AWHA_I2S_PATH		"/soc/i2s@1c22800"
#define	AWHA_I2S_COMPAT		"allwinner,sun50i-a64-i2s"
#define	AWHA_PLL_AUDIO		"pll_audio"

#define	AWHA_RID_PHY		1
#define	AWHA_RID_I2S		2
#define	AWHA_RID_I2S_IRQ	1

#define	AWHA_BUF_MIN		4096
#define	AWHA_BUF_DEFAULT	16384
#define	AWHA_BUF_MAX		65536
#define	AWHA_BLK_MIN		512
#define	AWHA_FRAME_BYTES	4

struct awha_softc {
	/* pcm(4) keeps its state at the start of the softc. */
	struct snddev_info	info;
	device_t		dev;
	struct mtx		mtx;

	struct resource		*hdmi_res;
	struct resource		*phy_res;
	struct resource		*i2s_res;
	struct resource		*i2s_irq;
	void			*i2s_ih;
	device_t		ccu;
	clk_t			bus_clk;
	hwreset_t		i2s_rst;
	bool			mod_clk_on;
	bool			bus_clk_on;
	bool			mixer_on;
	bool			registered;

	uint32_t		rate;
	uint32_t		fmts[2];
	struct pcmchan_caps	caps;

	struct pcm_channel	*chan;
	struct snd_dbuf		*buf;
	uint32_t		bufsz;
	uint32_t		ptr;
	uint32_t		since_intr;
	bool			running;
	u_int			underruns;
};

static struct ofw_compat_data compat_data[] = {
	{ "allwinner,sun50i-a64-dw-hdmi",	1 },
	{ NULL,					0 }
};

/*
 * The firmware selects DVI signaling when it could not read the monitor's
 * EDID, and DVI carries no sound. Whether the monitor understands HDMI is
 * then unknown, so the switch is the owner's decision.
 */
static int awha_force_hdmi = 0;
TUNABLE_INT("hw.aw_hdmi_audio.force_hdmi", &awha_force_hdmi);

#define	HDMI_RD(sc, reg)	bus_read_1((sc)->hdmi_res, (reg))
#define	HDMI_WR(sc, reg, val)	bus_write_1((sc)->hdmi_res, (reg), (val))
#define	PHY_RD(sc, reg)		bus_read_4((sc)->phy_res, (reg))
#define	PHY_WR(sc, reg, val)	bus_write_4((sc)->phy_res, (reg), (val))
#define	I2S_RD(sc, reg)		bus_read_4((sc)->i2s_res, (reg))
#define	I2S_WR(sc, reg, val)	bus_write_4((sc)->i2s_res, (reg), (val))

static int	awha_detach(device_t dev);

/*
 * Resources of a node that has no device of its own are entered into this
 * device's resource list, so the bus hands them out and keeps track of them
 * like the device's own.
 */
static int
awha_adopt_resource(struct awha_softc *sc, phandle_t node, int type, int rid,
    struct resource **res)
{
	struct resource_list rl;
	struct resource_list_entry *rle;
	pcell_t acells, scells;
	int error;

	resource_list_init(&rl);
	if (type == SYS_RES_MEMORY) {
		if (OF_getencprop(OF_parent(node), "#address-cells", &acells,
		    sizeof(acells)) <= 0 ||
		    OF_getencprop(OF_parent(node), "#size-cells", &scells,
		    sizeof(scells)) <= 0) {
			return (ENXIO);
		}
		error = ofw_bus_reg_to_rl(sc->dev, node, acells, scells, &rl);
	} else {
		error = ofw_bus_intr_to_rl(sc->dev, node, &rl, NULL);
	}
	if (error != 0) {
		resource_list_free(&rl);
		return (error);
	}
	rle = resource_list_find(&rl, type, 0);
	if (rle == NULL) {
		resource_list_free(&rl);
		return (ENXIO);
	}
	error = bus_set_resource(sc->dev, type, rid, rle->start, rle->count);
	resource_list_free(&rl);
	if (error != 0) {
		return (error);
	}
	*res = bus_alloc_resource_any(sc->dev, type, &rid,
	    type == SYS_RES_MEMORY ? RF_ACTIVE : RF_ACTIVE | RF_SHAREABLE);
	if (*res == NULL) {
		return (ENXIO);
	}
	return (0);
}

static bool
awha_hdmi_mode(struct awha_softc *sc)
{

	return ((HDMI_RD(sc, HDMI_FC_INVIDCONF) &
	    HDMI_FC_INVIDCONF_DVI_MODEZ_HDMI_MODE) != 0);
}

static void
awha_hdmi_set_mode(struct awha_softc *sc, bool hdmi)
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

static uint8_t
awha_channel_status_rate(uint32_t rate)
{

	switch (rate) {
	case 32000:
		return (AWHA_CHNLS7_FS_32000);
	case 44100:
		return (AWHA_CHNLS7_FS_44100);
	case 48000:
		return (AWHA_CHNLS7_FS_48000);
	default:
		/*
		 * The audio PLL may miss the standard rates; claiming one
		 * of them would be a lie the sink can detect.
		 */
		return (AWHA_CHNLS7_FS_UNKNOWN |
		    AWHA_CHNLS7_ACCURACY_VARIABLE);
	}
}

static void
awha_hdmi_audio_setup(struct awha_softc *sc)
{
	uint32_t n;
	uint8_t val;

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
	n = 128 * sc->rate / 1000;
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
	HDMI_WR(sc, AWHA_FC_AUDSCHNLS7, awha_channel_status_rate(sc->rate));
	HDMI_WR(sc, AWHA_FC_AUDSCHNLS8, AWHA_CHNLS8_WORDLEN_16);
}

static void
awha_hdmi_audio_off(struct awha_softc *sc)
{
	uint8_t val;

	val = HDMI_RD(sc, HDMI_MC_CLKDIS);
	val |= HDMI_MC_CLKDIS_AUDCLK_DISABLE;
	HDMI_WR(sc, HDMI_MC_CLKDIS, val);
}

static void
awha_i2s_mod_clock(struct awha_softc *sc, bool on)
{

	CLKDEV_DEVICE_LOCK(sc->ccu);
	if (on) {
		CLKDEV_MODIFY_4(sc->ccu, CCU_I2S2_CLK, CCU_I2S_SRC_MASK,
		    CCU_I2S_SRC_PLL_AUDIO | CCU_I2S_GATE);
	} else {
		CLKDEV_MODIFY_4(sc->ccu, CCU_I2S2_CLK, CCU_I2S_GATE, 0);
	}
	CLKDEV_DEVICE_UNLOCK(sc->ccu);
	sc->mod_clk_on = on;
}

static void
awha_i2s_setup(struct awha_softc *sc)
{

	/*
	 * The transmitter is the receiver of all three I2S signals, so the
	 * controller generates bit and frame clock. They keep running
	 * between sounds (only the transmit side is switched), which keeps
	 * the sink locked and saves the start of every sound from the
	 * sink's unmute delay.
	 */
	I2S_WR(sc, I2S_CTL, 0);
	I2S_WR(sc, I2S_INT, 0);
	I2S_WR(sc, I2S_FMT0, I2S_FMT0_LRCK_PERIOD(I2S_BCLK_PER_FRAME / 2) |
	    I2S_FMT0_SR_16 | I2S_FMT0_SW_32);
	I2S_WR(sc, I2S_CLKD, I2S_CLKD_MCLKO_EN | I2S_CLKD_BCLKDIV_8 |
	    I2S_CLKD_MCLKDIV_1);
	I2S_WR(sc, I2S_CHCFG, I2S_CHCFG_TX_SLOTS(2));
	I2S_WR(sc, I2S_TX0CHSEL, I2S_TXCHSEL_OFFSET(1) | I2S_TXCHSEL_EN(3) |
	    I2S_TXCHSEL_CHANS(2));
	I2S_WR(sc, I2S_TX0CHMAP, 0x10);
	I2S_WR(sc, I2S_FCTL, I2S_FCTL_TXTL(I2S_FIFO_TRIGGER));
	I2S_WR(sc, I2S_CTL, I2S_CTL_BCLK_OUT | I2S_CTL_LRCK_OUT |
	    I2S_CTL_SDO0_EN | I2S_CTL_MODE_LEFT | I2S_CTL_GEN);
}

/* Move what fits from the ring buffer into the transmit FIFO. */
static void
awha_i2s_fill(struct awha_softc *sc)
{
	uint8_t *buf;
	uint32_t room, size;
	uint16_t sample;

	mtx_assert(&sc->mtx, MA_OWNED);

	buf = sc->buf->buf;
	size = sc->buf->bufsize;
	room = I2S_FSTA_TXE_CNT(I2S_RD(sc, I2S_FSTA));
	/* Whole frames only, or left and right would swap. */
	room &= ~1U;
	sc->since_intr += room * 2;
	for (; room > 0; room--) {
		sample = buf[sc->ptr] | (buf[sc->ptr + 1] << 8);
		I2S_WR(sc, I2S_TXFIFO, (uint32_t)sample << 16);
		sc->ptr = (sc->ptr + 2) % size;
	}
}

static void
awha_i2s_intr(void *arg)
{
	struct awha_softc *sc;
	uint32_t status;
	bool notify;

	sc = arg;
	notify = false;

	mtx_lock(&sc->mtx);
	status = I2S_RD(sc, I2S_ISTA);
	I2S_WR(sc, I2S_ISTA, status);
	if (sc->running) {
		if ((status & I2S_ISTA_TXU) != 0) {
			sc->underruns++;
		}
		if ((status & I2S_ISTA_TXE) != 0) {
			awha_i2s_fill(sc);
			/*
			 * The FIFO asks for data far more often than the
			 * channel needs to hear about it.
			 */
			if (sc->since_intr >= sc->buf->blksz) {
				sc->since_intr %= sc->buf->blksz;
				notify = true;
			}
		}
	}
	mtx_unlock(&sc->mtx);

	if (notify) {
		chn_intr(sc->chan);
	}
}

static void
awha_i2s_start(struct awha_softc *sc)
{
	uint32_t val;

	mtx_assert(&sc->mtx, MA_OWNED);

	val = I2S_RD(sc, I2S_FCTL);
	I2S_WR(sc, I2S_FCTL, val | I2S_FCTL_FTX);
	I2S_WR(sc, I2S_FCTL, val & ~I2S_FCTL_FTX);
	I2S_WR(sc, I2S_TXCNT, 0);
	I2S_WR(sc, I2S_ISTA, I2S_RD(sc, I2S_ISTA));

	sc->ptr = 0;
	sc->since_intr = 0;
	sc->running = true;
	awha_i2s_fill(sc);

	I2S_WR(sc, I2S_CTL, I2S_RD(sc, I2S_CTL) | I2S_CTL_TXEN);
	I2S_WR(sc, I2S_INT, I2S_INT_TXEI_EN);
}

static void
awha_i2s_stop(struct awha_softc *sc)
{

	mtx_assert(&sc->mtx, MA_OWNED);

	I2S_WR(sc, I2S_INT, 0);
	I2S_WR(sc, I2S_CTL, I2S_RD(sc, I2S_CTL) & ~I2S_CTL_TXEN);
	sc->running = false;
}

/*
 * Channel interface
 */

static void *
awha_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct awha_softc *sc;
	void *buffer;
	unsigned int size;

	sc = devinfo;
	size = pcm_getbuffersize(sc->dev, AWHA_BUF_MIN, AWHA_BUF_DEFAULT,
	    AWHA_BUF_MAX);
	buffer = malloc(size, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, buffer, size) != 0) {
		free(buffer, M_DEVBUF);
		return (NULL);
	}
	sc->chan = c;
	sc->buf = b;
	sc->bufsz = size;
	return (sc);
}

static int
awha_chan_free(kobj_t obj, void *data)
{
	struct awha_softc *sc;

	sc = data;
	free(sc->buf->buf, M_DEVBUF);
	return (0);
}

static int
awha_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	struct awha_softc *sc;

	sc = data;
	return (format == sc->fmts[0] ? 0 : EINVAL);
}

static uint32_t
awha_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct awha_softc *sc;

	sc = data;
	return (sc->rate);
}

static uint32_t
awha_chan_setblocksize(kobj_t obj, void *data, uint32_t blocksize)
{
	struct awha_softc *sc;

	sc = data;
	blocksize = rounddown2(blocksize, AWHA_FRAME_BYTES);
	blocksize = MAX(blocksize, AWHA_BLK_MIN);
	blocksize = MIN(blocksize, sc->bufsz / 2);
	/*
	 * From the allocated size: bufsize is what the last call left, so the
	 * buffer would shrink with every odd block size.
	 */
	sndbuf_resize(sc->buf, sc->bufsz / blocksize, blocksize);
	return (sc->buf->blksz);
}

static int
awha_chan_trigger(kobj_t obj, void *data, int go)
{
	struct awha_softc *sc;

	sc = data;
	if (!PCMTRIG_COMMON(go)) {
		return (0);
	}

	mtx_lock(&sc->mtx);
	if (go == PCMTRIG_START) {
		awha_i2s_start(sc);
	} else {
		awha_i2s_stop(sc);
	}
	mtx_unlock(&sc->mtx);
	return (0);
}

static uint32_t
awha_chan_getptr(kobj_t obj, void *data)
{
	struct awha_softc *sc;
	uint32_t ptr;

	sc = data;
	mtx_lock(&sc->mtx);
	ptr = sc->ptr;
	mtx_unlock(&sc->mtx);
	return (ptr);
}

static struct pcmchan_caps *
awha_chan_getcaps(kobj_t obj, void *data)
{
	struct awha_softc *sc;

	sc = data;
	return (&sc->caps);
}

static kobj_method_t awha_chan_methods[] = {
	KOBJMETHOD(channel_init,		awha_chan_init),
	KOBJMETHOD(channel_free,		awha_chan_free),
	KOBJMETHOD(channel_setformat,		awha_chan_setformat),
	KOBJMETHOD(channel_setspeed,		awha_chan_setspeed),
	KOBJMETHOD(channel_setblocksize,	awha_chan_setblocksize),
	KOBJMETHOD(channel_trigger,		awha_chan_trigger),
	KOBJMETHOD(channel_getptr,		awha_chan_getptr),
	KOBJMETHOD(channel_getcaps,		awha_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(awha_chan);

/*
 * Mixer interface. HDMI has no volume control of its own; pcm(4) scales
 * the samples instead.
 */

static int
awha_mixer_init(struct snd_mixer *m)
{
	struct awha_softc *sc;

	sc = mix_getdevinfo(m);
	pcm_setflags(sc->dev, pcm_getflags(sc->dev) | SD_F_SOFTPCMVOL);
	mix_setdevs(m, SOUND_MASK_PCM | SOUND_MASK_VOLUME);
	mix_setparentchild(m, SOUND_MIXER_VOLUME, SOUND_MASK_PCM);
	mix_setrealdev(m, SOUND_MIXER_VOLUME, SOUND_MIXER_NONE);
	return (0);
}

static int
awha_mixer_set(struct snd_mixer *m, unsigned dev, unsigned left,
    unsigned right)
{

	return (left | (right << 8));
}

static kobj_method_t awha_mixer_methods[] = {
	KOBJMETHOD(mixer_init,	awha_mixer_init),
	KOBJMETHOD(mixer_set,	awha_mixer_set),
	KOBJMETHOD_END
};
MIXER_DECLARE(awha_mixer);

/*
 * Sysctl interface
 */

static int
awha_sysctl_hdmi_mode(SYSCTL_HANDLER_ARGS)
{
	struct awha_softc *sc;
	int error, mode;

	sc = arg1;
	mode = awha_hdmi_mode(sc) ? 1 : 0;
	error = sysctl_handle_int(oidp, &mode, 0, req);
	if (error != 0 || req->newptr == NULL) {
		return (error);
	}
	if (mode != 0 && mode != 1) {
		return (EINVAL);
	}
	if ((mode == 1) != awha_hdmi_mode(sc)) {
		awha_hdmi_set_mode(sc, mode == 1);
	}
	return (0);
}

static int
awha_sysctl_connected(SYSCTL_HANDLER_ARGS)
{
	struct awha_softc *sc;
	int connected;

	sc = arg1;
	connected = (PHY_RD(sc, AWHA_PHY_STATUS) & AWHA_PHY_STATUS_HPD) != 0;
	return (sysctl_handle_int(oidp, &connected, 0, req));
}

static const struct {
	const char	*name;
	bus_size_t	reg;
} awha_hdmi_regs[] = {
	{ "design_id",		HDMI_DESIGN_ID },
	{ "revision_id",	HDMI_REVISION_ID },
	{ "fc_invidconf",	HDMI_FC_INVIDCONF },
	{ "fc_inhactv0",	HDMI_FC_INHACTV0 },
	{ "fc_inhactv1",	HDMI_FC_INHACTV1 },
	{ "fc_invactv0",	HDMI_FC_INVACTV0 },
	{ "fc_invactv1",	HDMI_FC_INVACTV1 },
	{ "fc_aviconf0",	HDMI_FC_AVICONF0 },
	{ "fc_aviconf1",	HDMI_FC_AVICONF1 },
	{ "fc_aviconf2",	HDMI_FC_AVICONF2 },
	{ "fc_avivid",		HDMI_FC_AVIVID },
	{ "fc_audiconf0",	HDMI_FC_AUDICONF0 },
	{ "fc_audiconf1",	HDMI_FC_AUDICONF1 },
	{ "fc_audiconf2",	HDMI_FC_AUDICONF2 },
	{ "fc_audiconf3",	HDMI_FC_AUDICONF3 },
	{ "fc_audsconf",	HDMI_FC_AUDSCONF },
	{ "fc_audsv",		HDMI_FC_AUDSV },
	{ "fc_audschnls7",	AWHA_FC_AUDSCHNLS7 },
	{ "fc_audschnls8",	AWHA_FC_AUDSCHNLS8 },
	{ "fc_datauto3",	HDMI_FC_DATAUTO3 },
	{ "aud_conf0",		HDMI_AUD_CONF0 },
	{ "aud_conf1",		HDMI_AUD_CONF1 },
	{ "aud_conf2",		HDMI_AUD_CONF2 },
	{ "aud_n1",		HDMI_AUD_N1 },
	{ "aud_n2",		HDMI_AUD_N2 },
	{ "aud_n3",		HDMI_AUD_N3 },
	{ "aud_cts1",		HDMI_AUD_CTS1 },
	{ "aud_cts2",		HDMI_AUD_CTS2 },
	{ "aud_cts3",		HDMI_AUD_CTS3 },
	{ "aud_inputclkfs",	HDMI_AUD_INPUTCLKFS },
	{ "mc_clkdis",		HDMI_MC_CLKDIS },
};

static const struct {
	const char	*name;
	bus_size_t	reg;
} awha_i2s_regs[] = {
	{ "i2s_ctl",		I2S_CTL },
	{ "i2s_fmt0",		I2S_FMT0 },
	{ "i2s_ista",		I2S_ISTA },
	{ "i2s_fctl",		I2S_FCTL },
	{ "i2s_fsta",		I2S_FSTA },
	{ "i2s_int",		I2S_INT },
	{ "i2s_clkd",		I2S_CLKD },
	{ "i2s_txcnt",		I2S_TXCNT },
	{ "i2s_chcfg",		I2S_CHCFG },
	{ "i2s_tx0chsel",	I2S_TX0CHSEL },
	{ "i2s_tx0chmap",	I2S_TX0CHMAP },
};

/* The register state a report about missing sound has to contain. */
static int
awha_sysctl_regs(SYSCTL_HANDLER_ARGS)
{
	struct awha_softc *sc;
	struct sbuf sb;
	uint32_t val;
	int error;
	u_int i;

	sc = arg1;
	sbuf_new_for_sysctl(&sb, NULL, 1024, req);
	for (i = 0; i < nitems(awha_hdmi_regs); i++) {
		sbuf_printf(&sb, "%s=0x%02x ", awha_hdmi_regs[i].name,
		    HDMI_RD(sc, awha_hdmi_regs[i].reg));
	}
	sbuf_printf(&sb, "phy_status=0x%08x ", PHY_RD(sc, AWHA_PHY_STATUS));
	for (i = 0; i < nitems(awha_i2s_regs); i++) {
		sbuf_printf(&sb, "%s=0x%08x ", awha_i2s_regs[i].name,
		    I2S_RD(sc, awha_i2s_regs[i].reg));
	}
	CLKDEV_DEVICE_LOCK(sc->ccu);
	CLKDEV_READ_4(sc->ccu, CCU_I2S2_CLK, &val);
	CLKDEV_DEVICE_UNLOCK(sc->ccu);
	sbuf_printf(&sb, "ccu_i2s2_clk=0x%08x", val);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

static void
awha_sysctl_init(struct awha_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *children;

	ctx = device_get_sysctl_ctx(sc->dev);
	children = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "hdmi_mode",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_hdmi_mode, "I",
	    "Signaling: 1 HDMI (carries sound), 0 DVI");
	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "connected",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_connected, "I", "A sink asserts hot plug detect");
	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "regs",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_regs, "A", "Audio related register values");
	SYSCTL_ADD_U32(ctx, children, OID_AUTO, "sample_rate", CTLFLAG_RD,
	    &sc->rate, 0, "Sample rate the audio PLL yields");
	SYSCTL_ADD_UINT(ctx, children, OID_AUTO, "fifo_underruns", CTLFLAG_RD,
	    &sc->underruns, 0, "Times the I2S transmit FIFO ran empty");
}

/*
 * Device interface
 */

static int
awha_probe(device_t dev)
{

	if (!ofw_bus_status_okay(dev)) {
		return (ENXIO);
	}
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0) {
		return (ENXIO);
	}
	device_set_desc(dev, "Allwinner A64 HDMI");
	return (BUS_PROBE_DEFAULT);
}

static int
awha_attach_i2s(struct awha_softc *sc, phandle_t i2s)
{
	pcell_t *clocks;
	clk_t pll;
	uint64_t freq;
	int error, ncells;

	error = awha_adopt_resource(sc, i2s, SYS_RES_MEMORY, AWHA_RID_I2S,
	    &sc->i2s_res);
	if (error != 0) {
		device_printf(sc->dev, "cannot map the I2S2 registers\n");
		return (error);
	}
	error = awha_adopt_resource(sc, i2s, SYS_RES_IRQ, AWHA_RID_I2S_IRQ,
	    &sc->i2s_irq);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the I2S2 interrupt\n");
		return (error);
	}

	ncells = OF_getencprop_alloc_multi(i2s, "clocks", sizeof(*clocks),
	    (void **)&clocks);
	if (ncells <= 0) {
		device_printf(sc->dev, "I2S2 node names no clocks\n");
		return (ENXIO);
	}
	sc->ccu = OF_device_from_xref(clocks[0]);
	OF_prop_free(clocks);
	if (sc->ccu == NULL) {
		device_printf(sc->dev, "no clock controller for I2S2\n");
		return (ENXIO);
	}

	error = clk_get_by_ofw_name(sc->dev, i2s, "apb", &sc->bus_clk);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the I2S2 bus clock\n");
		return (error);
	}
	error = hwreset_get_by_ofw_idx(sc->dev, i2s, 0, &sc->i2s_rst);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the I2S2 reset\n");
		return (error);
	}
	error = clk_get_by_name(sc->dev, AWHA_PLL_AUDIO, &pll);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the audio PLL\n");
		return (error);
	}
	error = clk_get_freq(pll, &freq);
	clk_release(pll);
	if (error != 0) {
		device_printf(sc->dev, "cannot read the audio PLL rate\n");
		return (error);
	}
	/*
	 * The audio PLL is shared with the analog codec, which sets it, so
	 * it is taken as found and the sample rate follows from it.
	 */
	sc->rate = (freq + I2S_MOD_TO_BCLK * I2S_BCLK_PER_FRAME / 2) /
	    (I2S_MOD_TO_BCLK * I2S_BCLK_PER_FRAME);
	if (sc->rate < 32000 || sc->rate > 48000) {
		device_printf(sc->dev,
		    "audio PLL at %ju Hz gives no usable sample rate\n",
		    (uintmax_t)freq);
		return (ENXIO);
	}

	error = clk_enable(sc->bus_clk);
	if (error != 0) {
		device_printf(sc->dev, "cannot enable the I2S2 bus clock\n");
		return (error);
	}
	sc->bus_clk_on = true;
	error = hwreset_deassert(sc->i2s_rst);
	if (error != 0) {
		device_printf(sc->dev, "cannot release the I2S2 reset\n");
		return (error);
	}
	awha_i2s_mod_clock(sc, true);
	awha_i2s_setup(sc);

	error = bus_setup_intr(sc->dev, sc->i2s_irq,
	    INTR_TYPE_AV | INTR_MPSAFE, NULL, awha_i2s_intr, sc, &sc->i2s_ih);
	if (error != 0) {
		device_printf(sc->dev, "cannot set up the I2S2 interrupt\n");
		return (error);
	}
	return (0);
}

static int
awha_attach(device_t dev)
{
	struct awha_softc *sc;
	char status[SND_STATUSLEN];
	phandle_t node, phy, i2s;
	pcell_t xref;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);
	mtx_init(&sc->mtx, device_get_nameunit(dev), "aw_hdmi_audio",
	    MTX_DEF);

	rid = 0;
	sc->hdmi_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->hdmi_res == NULL) {
		device_printf(dev, "cannot map the HDMI registers\n");
		error = ENXIO;
		goto fail;
	}

	if (OF_getencprop(node, "phys", &xref, sizeof(xref)) <= 0) {
		device_printf(dev, "HDMI node names no PHY\n");
		error = ENXIO;
		goto fail;
	}
	phy = OF_node_from_xref(xref);
	error = awha_adopt_resource(sc, phy, SYS_RES_MEMORY, AWHA_RID_PHY,
	    &sc->phy_res);
	if (error != 0) {
		device_printf(dev, "cannot map the PHY registers\n");
		goto fail;
	}

	i2s = OF_finddevice(AWHA_I2S_PATH);
	if (i2s == (phandle_t)-1 ||
	    !ofw_bus_node_is_compatible(i2s, AWHA_I2S_COMPAT)) {
		device_printf(dev, "no I2S2 node at %s\n", AWHA_I2S_PATH);
		error = ENXIO;
		goto fail;
	}
	if (ofw_bus_node_status_okay(i2s)) {
		device_printf(dev,
		    "I2S2 is enabled in the device tree and belongs to "
		    "another driver\n");
		error = EBUSY;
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

	error = awha_attach_i2s(sc, i2s);
	if (error != 0) {
		goto fail;
	}
	awha_hdmi_audio_setup(sc);
	if (!awha_hdmi_mode(sc)) {
		if (awha_force_hdmi != 0) {
			awha_hdmi_set_mode(sc, true);
		} else {
			device_printf(dev, "the firmware selected DVI "
			    "signaling: no sound until dev.pcm.%d.hdmi_mode "
			    "is set to 1\n", device_get_unit(dev));
		}
	}

	sc->fmts[0] = SND_FORMAT(AFMT_S16_LE, 2, 0);
	sc->fmts[1] = 0;
	sc->caps = (struct pcmchan_caps){ sc->rate, sc->rate, sc->fmts, 0 };

	pcm_init(dev, sc);
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE);
	error = pcm_addchan(dev, PCMDIR_PLAY, &awha_chan_class, sc);
	if (error != 0) {
		device_printf(dev, "cannot add the playback channel\n");
		goto fail;
	}
	/* pcm(4) publishes the mixer when the device registers. */
	error = mixer_init(dev, &awha_mixer_class, sc);
	if (error != 0) {
		device_printf(dev, "cannot set up the mixer\n");
		error = ENXIO;
		goto fail;
	}
	sc->mixer_on = true;
	snprintf(status, sizeof(status), "on %s",
	    device_get_nameunit(device_get_parent(dev)));
	error = pcm_register(dev, status);
	if (error != 0) {
		device_printf(dev, "cannot register the sound device\n");
		goto fail;
	}
	sc->registered = true;
	awha_sysctl_init(sc);

	device_printf(dev, "%u Hz, %s signaling\n", sc->rate,
	    awha_hdmi_mode(sc) ? "HDMI" : "DVI");
	return (0);

fail:
	awha_detach(dev);
	return (error);
}

static int
awha_detach(device_t dev)
{
	struct awha_softc *sc;
	int error;

	sc = device_get_softc(dev);

	if (sc->registered) {
		error = pcm_unregister(dev);
		if (error != 0) {
			return (error);
		}
		sc->registered = false;
	} else if (sc->mixer_on) {
		/* pcm_unregister() takes the mixer down only once registered. */
		mixer_uninit(dev);
	}
	if (sc->i2s_ih != NULL) {
		bus_teardown_intr(dev, sc->i2s_irq, sc->i2s_ih);
	}
	if (sc->mod_clk_on) {
		I2S_WR(sc, I2S_INT, 0);
		I2S_WR(sc, I2S_CTL, 0);
		awha_hdmi_audio_off(sc);
		awha_i2s_mod_clock(sc, false);
	}
	if (sc->bus_clk_on) {
		clk_disable(sc->bus_clk);
	}
	if (sc->i2s_rst != NULL) {
		hwreset_release(sc->i2s_rst);
	}
	if (sc->bus_clk != NULL) {
		clk_release(sc->bus_clk);
	}
	if (sc->i2s_irq != NULL) {
		bus_release_resource(dev, SYS_RES_IRQ, AWHA_RID_I2S_IRQ,
		    sc->i2s_irq);
		bus_delete_resource(dev, SYS_RES_IRQ, AWHA_RID_I2S_IRQ);
	}
	if (sc->i2s_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, AWHA_RID_I2S,
		    sc->i2s_res);
		bus_delete_resource(dev, SYS_RES_MEMORY, AWHA_RID_I2S);
	}
	if (sc->phy_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, AWHA_RID_PHY,
		    sc->phy_res);
		bus_delete_resource(dev, SYS_RES_MEMORY, AWHA_RID_PHY);
	}
	if (sc->hdmi_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->hdmi_res);
	}
	mtx_destroy(&sc->mtx);
	return (0);
}

static device_method_t awha_methods[] = {
	DEVMETHOD(device_probe,		awha_probe),
	DEVMETHOD(device_attach,	awha_attach),
	DEVMETHOD(device_detach,	awha_detach),
	DEVMETHOD_END
};

static driver_t awha_driver = {
	"pcm",
	awha_methods,
	sizeof(struct awha_softc),
};

DRIVER_MODULE(aw_hdmi_audio, simplebus, awha_driver, NULL, NULL);
MODULE_DEPEND(aw_hdmi_audio, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
MODULE_VERSION(aw_hdmi_audio, 1);
SIMPLEBUS_PNP_INFO(compat_data);
