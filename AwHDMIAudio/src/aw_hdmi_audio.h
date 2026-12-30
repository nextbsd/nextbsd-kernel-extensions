/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* Shared by the two attachments of the HDMI sound device. */

#ifndef _AW_HDMI_AUDIO_H_
#define	_AW_HDMI_AUDIO_H_

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/taskqueue.h>

#include <dev/ofw/openfirm.h>

#include <dev/clk/clk.h>
#include <dev/hwreset/hwreset.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif
#include <dev/sound/pcm/sound.h>

#include "aw_hdmi_snd.h"

struct awha_softc {
	/* pcm(4) keeps its state at the start of the softc. */
	struct snddev_info	info;
	device_t		dev;
	/*
	 * The device of the HDMI node. It is on a bus that hands out
	 * resources, which a child of the display driver is not.
	 */
	device_t		res_dev;
	struct mtx		mtx;

	const struct aw_hdmi_snd_ops *ops;
	void			*hdmi;
	struct task		start_task;
	bool			started;

	struct resource		*i2s_res;
	struct resource		*i2s_irq;
	void			*i2s_ih;
	device_t		ccu;
	clk_t			bus_clk;
	clk_t			pll;
	hwreset_t		i2s_rst;
	bool			mod_clk_on;
	bool			bus_clk_on;
	bool			pll_on;
	bool			mixer_on;
	bool			registered;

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

int	awha_adopt_resource(device_t dev, phandle_t node, int type, int rid,
	    struct resource **res);
void	awha_release_resource(device_t dev, int type, int rid,
	    struct resource *res);
/*
 * awha_attach_common() cleans up after itself; awha_detach_common() fails
 * only while the device is in use, with everything left running.
 */
int	awha_attach_common(struct awha_softc *sc, device_t dev,
	    device_t res_dev, const struct aw_hdmi_snd_ops *ops, void *hdmi);
int	awha_detach_common(struct awha_softc *sc);

#endif /* _AW_HDMI_AUDIO_H_ */
