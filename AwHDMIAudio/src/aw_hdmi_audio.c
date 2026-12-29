/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Sound over HDMI on the Allwinner A64: the I2S2 controller and the pcm(4)
 * device in front of it.
 *
 * I2S2 is wired to the HDMI transmitter inside the SoC and has no pins, so it
 * serves no other purpose; its device tree node is disabled in every mainline
 * device tree and there is no sound card node for it. Rather than depend on a
 * device tree overlay, the driver takes the resources of that node itself and
 * refuses to attach when the node is enabled, because another driver may then
 * own the controller.
 *
 * The transmitter belongs to whoever drives the display, and is only reached
 * through struct aw_hdmi_snd_ops. With the display driver loaded this is a
 * child of its HDMI device (at the end of this file). On the firmware's
 * picture aw_hdmi_firmware.c owns the transmitter.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/sbuf.h>
#include <sys/sysctl.h>

#include <machine/bus.h>

#include <dev/hdmi/dwc_hdmireg.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include "aw_hdmi_audio.h"

#include "clkdev_if.h"
#include "mixer_if.h"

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
 * The audio PLL also clocks the analog codec, whose driver sets it to this
 * same rate. 44.1 kHz would need 22.5792 MHz and detune the analog output, so
 * pcm(4) converts everything to 48 kHz instead.
 */
#define	AWHA_RATE		48000
#define	AWHA_PLL_HZ		(AWHA_RATE * I2S_BCLK_PER_FRAME * I2S_MOD_TO_BCLK)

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

/* Clear of what the HDMI node itself and aw_hdmi_firmware.c use. */
#define	AWHA_RID_I2S		2
#define	AWHA_RID_I2S_IRQ	1

#define	AWHA_BUF_MIN		4096
#define	AWHA_BUF_DEFAULT	16384
#define	AWHA_BUF_MAX		65536
#define	AWHA_BLK_MIN		512
#define	AWHA_FRAME_BYTES	4

#define	I2S_RD(sc, reg)		bus_read_4((sc)->i2s_res, (reg))
#define	I2S_WR(sc, reg, val)	bus_write_4((sc)->i2s_res, (reg), (val))

/*
 * Resources of a node that has no device of its own are entered into the
 * resource list of the HDMI node's device, so the bus hands them out and keeps
 * track of them like the device's own.
 */
int
awha_adopt_resource(device_t dev, phandle_t node, int type, int rid,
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
		error = ofw_bus_reg_to_rl(dev, node, acells, scells, &rl);
	} else {
		error = ofw_bus_intr_to_rl(dev, node, &rl, NULL);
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
	error = bus_set_resource(dev, type, rid, rle->start, rle->count);
	resource_list_free(&rl);
	if (error != 0) {
		return (error);
	}
	*res = bus_alloc_resource_any(dev, type, &rid,
	    type == SYS_RES_MEMORY ? RF_ACTIVE : RF_ACTIVE | RF_SHAREABLE);
	if (*res == NULL) {
		bus_delete_resource(dev, type, rid);
		return (ENXIO);
	}
	return (0);
}

void
awha_release_resource(device_t dev, int type, int rid, struct resource *res)
{

	bus_release_resource(dev, type, rid, res);
	bus_delete_resource(dev, type, rid);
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

	return (AWHA_RATE);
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
 * The transmitter's audio side is set up at attach and after every mode set,
 * and stays on between sounds like the I2S clocks. It takes sleepable locks,
 * and mode sets report from inside the display driver's own, hence the task.
 */
static void
awha_start_task(void *arg, int pending __unused)
{
	struct awha_softc *sc;
	int error;

	sc = arg;
	error = sc->ops->start(sc->hdmi, AWHA_RATE);
	if (error != 0) {
		device_printf(sc->dev, "the HDMI transmitter refused sound: "
		    "%d\n", error);
	}
}

static void
awha_display_changed(void *arg)
{
	struct awha_softc *sc;

	sc = arg;
	taskqueue_enqueue(taskqueue_thread, &sc->start_task);
}

/*
 * Sysctl interface
 */

static int
awha_sysctl_connected(SYSCTL_HANDLER_ARGS)
{
	struct aw_hdmi_snd_sink sink;
	struct awha_softc *sc;
	int connected;

	sc = arg1;
	connected = sc->ops->sink(sc->hdmi, &sink) ? 1 : 0;
	return (sysctl_handle_int(oidp, &connected, 0, req));
}

static int
awha_sysctl_sink(SYSCTL_HANDLER_ARGS)
{
	struct aw_hdmi_snd_sink sink;
	struct awha_softc *sc;
	struct sbuf sb;
	int error;

	sc = arg1;
	sbuf_new_for_sysctl(&sb, NULL, 128, req);
	if (!sc->ops->sink(sc->hdmi, &sink)) {
		sbuf_cat(&sb, "none");
	} else if (sink.channels == 0) {
		sbuf_cat(&sb, "unknown");
	} else {
		sbuf_printf(&sb, "%sPCM, %u channels,%s%s%s Hz,%s%s%s bit",
		    sink.forced ? "forced: " : "",
		    sink.channels,
		    (sink.rates & AW_HDMI_SND_RATE_32000) != 0 ? " 32000" : "",
		    (sink.rates & AW_HDMI_SND_RATE_44100) != 0 ? " 44100" : "",
		    (sink.rates & AW_HDMI_SND_RATE_48000) != 0 ? " 48000" : "",
		    (sink.widths & AW_HDMI_SND_WIDTH_16) != 0 ? " 16" : "",
		    (sink.widths & AW_HDMI_SND_WIDTH_20) != 0 ? " 20" : "",
		    (sink.widths & AW_HDMI_SND_WIDTH_24) != 0 ? " 24" : "");
	}
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

/* 0x106e and 0x106f have no name in dwc_hdmireg.h. */
static const struct {
	const char	*name;
	uint32_t	reg;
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
	{ "fc_audschnls7",	0x106e },
	{ "fc_audschnls8",	0x106f },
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
		    sc->ops->read(sc->hdmi, awha_hdmi_regs[i].reg));
	}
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

	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "connected",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_connected, "I",
	    "1 if a display that takes sound is connected");
	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "sink",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_sink, "A", "What the display can play, from its EDID unless forced");
	SYSCTL_ADD_PROC(ctx, children, OID_AUTO, "regs",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    awha_sysctl_regs, "A", "Audio related register values");
	SYSCTL_ADD_UINT(ctx, children, OID_AUTO, "fifo_underruns", CTLFLAG_RD,
	    &sc->underruns, 0, "Times the I2S transmit FIFO ran empty");
}

/*
 * Device interface
 */

static int
awha_attach_i2s(struct awha_softc *sc)
{
	phandle_t i2s;
	pcell_t *clocks;
	uint64_t freq;
	int error, ncells;

	i2s = OF_finddevice(AWHA_I2S_PATH);
	if (i2s == (phandle_t)-1 ||
	    !ofw_bus_node_is_compatible(i2s, AWHA_I2S_COMPAT)) {
		device_printf(sc->dev, "no I2S2 node at %s\n", AWHA_I2S_PATH);
		return (ENXIO);
	}
	if (ofw_bus_node_status_okay(i2s)) {
		device_printf(sc->dev, "I2S2 is enabled in the device tree and "
		    "belongs to another driver\n");
		return (EBUSY);
	}

	error = awha_adopt_resource(sc->res_dev, i2s, SYS_RES_MEMORY,
	    AWHA_RID_I2S, &sc->i2s_res);
	if (error != 0) {
		device_printf(sc->dev, "cannot map the I2S2 registers\n");
		return (error);
	}
	error = awha_adopt_resource(sc->res_dev, i2s, SYS_RES_IRQ,
	    AWHA_RID_I2S_IRQ, &sc->i2s_irq);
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
	error = clk_get_by_name(sc->dev, AWHA_PLL_AUDIO, &sc->pll);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the audio PLL\n");
		return (error);
	}
	error = clk_set_freq(sc->pll, AWHA_PLL_HZ, 0);
	if (error == 0) {
		error = clk_get_freq(sc->pll, &freq);
	}
	if (error != 0) {
		device_printf(sc->dev, "cannot set the audio PLL\n");
		return (error);
	}
	/* A kernel that misprograms this PLL would play at the wrong pitch. */
	if (freq != AWHA_PLL_HZ) {
		device_printf(sc->dev, "the audio PLL runs at %ju Hz instead of "
		    "%d Hz\n", (uintmax_t)freq, AWHA_PLL_HZ);
		return (ENXIO);
	}
	/* Held, or the end of an analog sound could gate it under this one. */
	error = clk_enable(sc->pll);
	if (error != 0) {
		device_printf(sc->dev, "cannot enable the audio PLL\n");
		return (error);
	}
	sc->pll_on = true;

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

	error = bus_setup_intr(sc->res_dev, sc->i2s_irq,
	    INTR_TYPE_AV | INTR_MPSAFE, NULL, awha_i2s_intr, sc, &sc->i2s_ih);
	if (error != 0) {
		device_printf(sc->dev, "cannot set up the I2S2 interrupt\n");
		return (error);
	}
	return (0);
}

int
awha_attach_common(struct awha_softc *sc, device_t dev, device_t res_dev,
    const struct aw_hdmi_snd_ops *ops, void *hdmi)
{
	char status[SND_STATUSLEN];
	int error;

	sc->dev = dev;
	sc->res_dev = res_dev;
	sc->ops = ops;
	sc->hdmi = hdmi;
	mtx_init(&sc->mtx, device_get_nameunit(dev), "aw_hdmi_audio",
	    MTX_DEF);
	TASK_INIT(&sc->start_task, 0, awha_start_task, sc);

	error = awha_attach_i2s(sc);
	if (error != 0) {
		goto fail;
	}
	error = ops->start(hdmi, AWHA_RATE);
	if (error != 0) {
		device_printf(dev, "the HDMI transmitter refused sound: %d\n",
		    error);
		goto fail;
	}
	sc->started = true;

	sc->fmts[0] = SND_FORMAT(AFMT_S16_LE, 2, 0);
	sc->fmts[1] = 0;
	sc->caps = (struct pcmchan_caps){ AWHA_RATE, AWHA_RATE, sc->fmts, 0 };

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
	ops->hook(hdmi, awha_display_changed, sc);
	return (0);

fail:
	awha_detach_common(sc);
	return (error);
}

int
awha_detach_common(struct awha_softc *sc)
{
	int error;

	if (sc->registered) {
		error = pcm_unregister(sc->dev);
		if (error != 0) {
			return (error);
		}
		sc->registered = false;
	} else if (sc->mixer_on) {
		/* pcm_unregister() takes the mixer down only once registered. */
		mixer_uninit(sc->dev);
	}
	sc->ops->hook(sc->hdmi, NULL, NULL);
	taskqueue_drain(taskqueue_thread, &sc->start_task);
	if (sc->started) {
		sc->ops->stop(sc->hdmi);
	}
	if (sc->i2s_ih != NULL) {
		bus_teardown_intr(sc->res_dev, sc->i2s_irq, sc->i2s_ih);
	}
	if (sc->mod_clk_on) {
		I2S_WR(sc, I2S_INT, 0);
		I2S_WR(sc, I2S_CTL, 0);
		awha_i2s_mod_clock(sc, false);
	}
	if (sc->bus_clk_on) {
		clk_disable(sc->bus_clk);
	}
	if (sc->pll_on) {
		clk_disable(sc->pll);
	}
	if (sc->pll != NULL) {
		clk_release(sc->pll);
	}
	if (sc->i2s_rst != NULL) {
		hwreset_release(sc->i2s_rst);
	}
	if (sc->bus_clk != NULL) {
		clk_release(sc->bus_clk);
	}
	if (sc->i2s_irq != NULL) {
		awha_release_resource(sc->res_dev, SYS_RES_IRQ,
		    AWHA_RID_I2S_IRQ, sc->i2s_irq);
	}
	if (sc->i2s_res != NULL) {
		awha_release_resource(sc->res_dev, SYS_RES_MEMORY,
		    AWHA_RID_I2S, sc->i2s_res);
	}
	mtx_destroy(&sc->mtx);
	return (0);
}

/*
 * Attachment below the HDMI device of the display driver
 * (AllwinnerDisplayKMS). That one owns the transmitter and knows the monitor's
 * EDID and the mode, so signaling, clock regeneration and infoframes are its
 * business.
 */

static int
awha_kms_probe(device_t dev)
{
	const struct aw_hdmi_snd_args *args;

	args = device_get_ivars(dev);
	if (args == NULL || args->magic != AW_HDMI_SND_MAGIC) {
		return (ENXIO);
	}
	if (args->version != AW_HDMI_SND_VERSION) {
		device_printf(dev, "AllwinnerDisplayKMS has sound interface "
		    "version %u, this kext needs %u\n", args->version,
		    AW_HDMI_SND_VERSION);
		return (ENXIO);
	}
	device_set_desc(dev, "Allwinner A64 HDMI");
	return (BUS_PROBE_DEFAULT);
}

static int
awha_kms_attach(device_t dev)
{
	const struct aw_hdmi_snd_args *args;

	args = device_get_ivars(dev);
	return (awha_attach_common(device_get_softc(dev), dev,
	    device_get_parent(dev), args->ops, args->hdmi));
}

static int
awha_kms_detach(device_t dev)
{

	return (awha_detach_common(device_get_softc(dev)));
}

static device_method_t awha_kms_methods[] = {
	DEVMETHOD(device_probe,		awha_kms_probe),
	DEVMETHOD(device_attach,	awha_kms_attach),
	DEVMETHOD(device_detach,	awha_kms_detach),
	DEVMETHOD_END
};

static driver_t awha_kms_driver = {
	"pcm",
	awha_kms_methods,
	sizeof(struct awha_softc),
};

DRIVER_MODULE(aw_hdmi_audio_kms, sun8i_dw_hdmi, awha_kms_driver, NULL, NULL);
MODULE_DEPEND(aw_hdmi_audio, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
MODULE_VERSION(aw_hdmi_audio, 1);
