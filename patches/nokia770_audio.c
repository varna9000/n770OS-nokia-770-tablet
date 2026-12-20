// SPDX-License-Identifier: GPL-2.0-only
/*
 * nokia770_audio.c -- ALSA SoC audio machine driver for Nokia 770 (SU-18)
 *
 * Hardware (Nokia 770 SU-18):
 *   - TI OMAP 1710 McBSP1 (DSP public peripheral, sDMA channels 8/9)
 *     carries digital audio (DSP_B / I2S) with TLV320AIC23B as clock master
 *   - TI OMAP 1710 McBSP3.CLKX (muxed Mode 1 in FUNC_MUX_CTRL_9 by NOLO)
 *     generates the 12 MHz MCLK for TLV320AIC23B from dspxor_ck (12 MHz / 1)
 *   - TI TLV320AIC23B stereo audio codec on OMAP I2C bus 1 (0x1a or 0x1b)
 *   - External LM4667 Class-D speaker amplifier on GPIO 58 (gpio-48-63 offset 10)
 *   - 3.5mm headphone jack detect on GPIO 14 (gpio-0-15 offset 14, active low)
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/soc/ti/omap1-io.h>
#include <linux/workqueue.h>

#include <asm/mach-types.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "omap-mcbsp.h"
#include "../codecs/tlv320aic23.h"

#define N770_CODEC_CLOCK_DEFAULT	12000000
#define N770_I2C_BUS_NUM		1

#define OMAP1610_ARM_RSTCT1		0xfffece10
#define OMAP1610_DSP_BASE		0xe1008000
#define OMAP1610_MCBSP3_BASE		0xe1017000

/* DSP register offsets (relative to OMAP1610_DSP_BASE) */
#define DSP_RSTCT2_OFF			0x14

/* OMAP1 McBSP register offsets (16-bit) */
#define MCBSP_SPCR2_OFF			0x08
#define MCBSP_SPCR1_OFF			0x0a
#define MCBSP_SRGR2_OFF			0x14
#define MCBSP_SRGR1_OFF			0x16
#define MCBSP_PCR0_OFF			0x24

static unsigned int codec_addr;
module_param(codec_addr, uint, 0444);
MODULE_PARM_DESC(codec_addr, "TLV320AIC23 I2C address (0=auto 0x1a/0x1b)");

static unsigned int mcbsp_id = 1;
module_param(mcbsp_id, uint, 0444);
MODULE_PARM_DESC(mcbsp_id, "OMAP McBSP port id (default 1 = omap-mcbsp.1)");

static unsigned int dai_fmt;
module_param(dai_fmt, uint, 0444);
MODULE_PARM_DESC(dai_fmt, "DAI format: 0=DSP_B (default), 1=I2S, 2=DSP_A");

static unsigned int mclk_rate = N770_CODEC_CLOCK_DEFAULT;
module_param(mclk_rate, uint, 0444);
MODULE_PARM_DESC(mclk_rate, "Codec MCLK frequency in Hz (default 12000000)");

static unsigned int mclk_div = 1;
module_param(mclk_div, uint, 0444);
MODULE_PARM_DESC(mclk_div, "McBSP3 SRG divider from 12 MHz dspxor_ck (default 1 = 12 MHz)");

static bool mcbsp_master;
module_param(mcbsp_master, bool, 0444);
MODULE_PARM_DESC(mcbsp_master, "Run OMAP McBSP as BCLK/FS master (default false = codec master CBM_CFM)");

enum n770_spk_mode {
	N770_SPK_AUTO = 0,
	N770_SPK_ON,
	N770_SPK_OFF,
};

struct n770_audio {
	struct device *dev;
	struct i2c_client *codec_client;
	struct clk *api_ck;
	struct clk *dsp_ck;
	struct clk *dspper_ck;
	struct clk *dspxor_ck;
	void __iomem *dsp_base;
	void __iomem *mcbsp3_base;
	struct gpio_desc *hp_gpio;
	struct gpio_desc *amp_gpio;
	int hp_irq;

	struct mutex lock;
	struct delayed_work jack_work;
	int active_streams;
	enum n770_spk_mode spk_mode;
	bool hp_plugged;
	bool amp_on;
	bool mclk_running;
	bool codec_armed;

	char cpu_name[24];
	char codec_name[40];
	struct snd_soc_dai_link_component cpu_comp;
	struct snd_soc_dai_link_component codec_comp;
	struct snd_soc_dai_link_component plat_comp;
	struct snd_soc_dai_link dai_link;
	struct snd_soc_card card;
};

static struct gpiod_lookup_table n770_audio_gpio_table = {
	.dev_id = "nokia770-audio",
	.table = {
		/* GPIO 14: 3.5mm headphone detect (HIGH = unplugged, LOW = plugged) */
		GPIO_LOOKUP("gpio-0-15", 14, "headphone", GPIO_ACTIVE_LOW),
		/* GPIO 58 (48 + 10): LM4667 external speaker amplifier enable */
		GPIO_LOOKUP("gpio-48-63", 10, "amp", GPIO_ACTIVE_HIGH),
		{ }
	},
};

static void n770_update_amp_locked(struct n770_audio *priv)
{
	bool want_amp = false;

	if (priv->hp_gpio)
		priv->hp_plugged = gpiod_get_value_cansleep(priv->hp_gpio) > 0;

	if (priv->active_streams > 0) {
		switch (priv->spk_mode) {
		case N770_SPK_AUTO:
			want_amp = !priv->hp_plugged;
			break;
		case N770_SPK_ON:
			want_amp = true;
			break;
		case N770_SPK_OFF:
			want_amp = false;
			break;
		}
	}

	if (priv->amp_gpio && want_amp != priv->amp_on) {
		gpiod_set_value_cansleep(priv->amp_gpio, want_amp ? 1 : 0);
		priv->amp_on = want_amp;
		dev_dbg(priv->dev, "speaker amp %s (hp=%d mode=%d streams=%d)\n",
			want_amp ? "ON" : "OFF", priv->hp_plugged,
			priv->spk_mode, priv->active_streams);
	}
}

static void n770_jack_work_fn(struct work_struct *work)
{
	struct n770_audio *priv = container_of(to_delayed_work(work),
					       struct n770_audio, jack_work);
	bool prev;

	mutex_lock(&priv->lock);
	prev = priv->hp_plugged;
	n770_update_amp_locked(priv);
	if (priv->hp_plugged != prev)
		dev_info(priv->dev, "headphones %s\n",
			 priv->hp_plugged ? "plugged in" : "unplugged");
	mutex_unlock(&priv->lock);
}

static irqreturn_t n770_hp_irq_handler(int irq, void *data)
{
	struct n770_audio *priv = data;

	mod_delayed_work(system_wq, &priv->jack_work, msecs_to_jiffies(50));
	return IRQ_HANDLED;
}

static int n770_clocks_enable(struct n770_audio *priv)
{
	int err;
	u16 clkgdv;

	if (priv->mclk_running)
		return 0;

	if (!priv->api_ck || !priv->dsp_ck)
		return -ENODEV;

	err = clk_prepare_enable(priv->api_ck);
	if (err)
		return err;

	err = clk_prepare_enable(priv->dsp_ck);
	if (err)
		goto err_api;

	/* Ensure DSP peripheral bridge (MPUI) is out of reset (keep DSP_EN=0) */
	omap_writew(omap_readw(OMAP1610_ARM_RSTCT1) | 0x0004,
		    OMAP1610_ARM_RSTCT1);
	udelay(50);

	if (priv->dsp_base) {
		writew(readw(priv->dsp_base + DSP_RSTCT2_OFF) | 0x0003,
		       priv->dsp_base + DSP_RSTCT2_OFF);
		udelay(50);
	}

	if (priv->dspper_ck) {
		err = clk_prepare_enable(priv->dspper_ck);
		if (err)
			goto err_dsp;
	}

	if (priv->dspxor_ck) {
		err = clk_prepare_enable(priv->dspxor_ck);
		if (err)
			goto err_dspper;
	}

	/* Drive 12 MHz MCLK on McBSP3.CLKX from dspxor_ck */
	if (priv->mcbsp3_base) {
		clkgdv = (mclk_div > 0) ? ((mclk_div - 1) & 0xff) : 0;

		writew(0x0200, priv->mcbsp3_base + MCBSP_SPCR2_OFF);
		writew(0x0000, priv->mcbsp3_base + MCBSP_SPCR1_OFF);
		writew(0x2000, priv->mcbsp3_base + MCBSP_SRGR2_OFF); /* CLKSM=1 (dspxor_ck) */
		writew(clkgdv, priv->mcbsp3_base + MCBSP_SRGR1_OFF); /* CLKGDV */
		writew(0x0300, priv->mcbsp3_base + MCBSP_PCR0_OFF);  /* CLKXM=1 | CLKRM=1 */
		writew(0x0241, priv->mcbsp3_base + MCBSP_SPCR2_OFF); /* FREE | GRST | XRST */
		msleep(5);
	}

	priv->mclk_running = true;
	return 0;

err_dspper:
	if (priv->dspper_ck)
		clk_disable_unprepare(priv->dspper_ck);
err_dsp:
	if (priv->dsp_ck)
		clk_disable_unprepare(priv->dsp_ck);
err_api:
	if (priv->api_ck)
		clk_disable_unprepare(priv->api_ck);
	return err;
}

static void n770_clocks_disable(struct n770_audio *priv)
{
	if (!priv->mclk_running)
		return;

	if (priv->mcbsp3_base)
		writew(0x0200, priv->mcbsp3_base + MCBSP_SPCR2_OFF);

	if (priv->dspxor_ck)
		clk_disable_unprepare(priv->dspxor_ck);
	if (priv->dspper_ck)
		clk_disable_unprepare(priv->dspper_ck);
	if (priv->dsp_ck)
		clk_disable_unprepare(priv->dsp_ck);
	if (priv->api_ck)
		clk_disable_unprepare(priv->api_ck);

	priv->mclk_running = false;
	priv->codec_armed = false;
}

static int n770_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct n770_audio *priv = snd_soc_card_get_drvdata(rtd->card);
	int err = 0;

	snd_pcm_hw_constraint_single(substream->runtime,
				     SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	snd_pcm_hw_constraint_minmax(substream->runtime,
				     SNDRV_PCM_HW_PARAM_PERIODS, 4, 32);
	/*
	 * OMAP1710 sDMA CSAC register is 16-bit (64 KB wrap). Buffers > 64 KB
	 * cause omap_dma_get_src_pos() to wrap prematurely and trigger phantom
	 * ALSA XRUNs every ~371 ms at 44.1 kHz stereo S16_LE. Cap strictly < 64 KB.
	 */
	snd_pcm_hw_constraint_minmax(substream->runtime,
				     SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
				     8192, 61440);

	mutex_lock(&priv->lock);
	if (priv->active_streams == 0) {
		err = n770_clocks_enable(priv);
		if (err) {
			mutex_unlock(&priv->lock);
			return err;
		}
	}
	priv->active_streams++;
	n770_update_amp_locked(priv);
	mutex_unlock(&priv->lock);

	return 0;
}

static void n770_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct n770_audio *priv = snd_soc_card_get_drvdata(rtd->card);
	bool turned_off_amp = false;

	mutex_lock(&priv->lock);
	if (priv->active_streams > 0)
		priv->active_streams--;

	if (priv->active_streams == 0) {
		if (priv->amp_on)
			turned_off_amp = true;
		n770_update_amp_locked(priv);
		if (turned_off_amp)
			msleep(50); /* anti-pop delay before clock/codec gate */
		n770_clocks_disable(priv);
	}
	mutex_unlock(&priv->lock);
}

static int n770_hw_params(struct snd_pcm_substream *substream,
			  struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct n770_audio *priv = snd_soc_card_get_drvdata(rtd->card);
	int err;

	err = snd_soc_dai_set_sysclk(codec_dai, 0, mclk_rate, SND_SOC_CLOCK_IN);
	if (err < 0) {
		dev_err(rtd->card->dev, "failed to set codec sysclk (%u Hz): %d\n",
			mclk_rate, err);
		return err;
	}

	if (mcbsp_master) {
		unsigned long in_freq = priv->dspxor_ck ? clk_get_rate(priv->dspxor_ck) : 12000000;
		unsigned int rate = params_rate(params);
		unsigned int min_fsize = params_width(params) * params_channels(params);
		unsigned long best_err = ULONG_MAX;
		int best_div = 1;
		int d;

		if (!in_freq)
			in_freq = 12000000;
		if (min_fsize < 32)
			min_fsize = 32;

		for (d = 1; d <= 255; d++) {
			unsigned long bclk = in_freq / d;
			unsigned long fsize = bclk / rate;
			unsigned long actual, diff;

			if (fsize < min_fsize)
				break;
			if (fsize > 128)
				continue;
			actual = bclk / fsize;
			diff = (actual > rate) ? (actual - rate) : (rate - actual);
			if (diff < best_err) {
				best_err = diff;
				best_div = d;
			}
		}

		err = snd_soc_dai_set_sysclk(cpu_dai, OMAP_MCBSP_SYSCLK_CLK,
					     in_freq, SND_SOC_CLOCK_IN);
		if (err < 0)
			return err;
		err = snd_soc_dai_set_clkdiv(cpu_dai, OMAP_MCBSP_CLKGDV, best_div);
		if (err < 0)
			return err;
	}

	return 0;
}

static int n770_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_component *comp = codec_dai->component;
	struct n770_audio *priv = snd_soc_card_get_drvdata(rtd->card);

	/*
	 * Re-arm codec digital interface ONCE per stream open after MCLK is
	 * running (avoids stale regcache=1 on first boot while avoiding I2C
	 * audio dropouts on xrun/seek/resume prepare calls).
	 */
	mutex_lock(&priv->lock);
	if (!priv->codec_armed) {
		snd_soc_component_write(comp, TLV320AIC23_ACTIVE, 0x0);
		udelay(50);
		snd_soc_component_write(comp, TLV320AIC23_ACTIVE, 0x1);
		priv->codec_armed = true;
	}
	mutex_unlock(&priv->lock);
	return 0;
}

static const struct snd_soc_ops n770_ops = {
	.startup = n770_startup,
	.hw_params = n770_hw_params,
	.prepare = n770_prepare,
	.shutdown = n770_shutdown,
};

static const char * const n770_spk_mode_texts[] = {
	"Auto", "On", "Off",
};

static SOC_ENUM_SINGLE_EXT_DECL(n770_spk_mode_enum, n770_spk_mode_texts);

static int n770_get_spk_mode(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct n770_audio *priv = snd_soc_card_get_drvdata(card);

	mutex_lock(&priv->lock);
	ucontrol->value.enumerated.item[0] = priv->spk_mode;
	mutex_unlock(&priv->lock);
	return 0;
}

static int n770_set_spk_mode(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct n770_audio *priv = snd_soc_card_get_drvdata(card);
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val >= ARRAY_SIZE(n770_spk_mode_texts))
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (priv->spk_mode == val) {
		mutex_unlock(&priv->lock);
		return 0;
	}
	priv->spk_mode = val;
	n770_update_amp_locked(priv);
	mutex_unlock(&priv->lock);
	return 1;
}

static int n770_get_hp_status(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct n770_audio *priv = snd_soc_card_get_drvdata(card);

	mutex_lock(&priv->lock);
	if (priv->hp_gpio)
		priv->hp_plugged = gpiod_get_value_cansleep(priv->hp_gpio) > 0;
	ucontrol->value.integer.value[0] = priv->hp_plugged ? 1 : 0;
	mutex_unlock(&priv->lock);
	return 0;
}

static const struct snd_kcontrol_new n770_controls[] = {
	SOC_ENUM_EXT("Speaker Mode", n770_spk_mode_enum,
		     n770_get_spk_mode, n770_set_spk_mode),
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Headphone Jack Switch",
		.access = SNDRV_CTL_ELEM_ACCESS_READ,
		.info = snd_ctl_boolean_mono_info,
		.get = n770_get_hp_status,
	},
};

static const struct snd_soc_dapm_widget n770_dapm_widgets[] = {
	SND_SOC_DAPM_HP("Headphone Jack", NULL),
	SND_SOC_DAPM_SPK("Ext Spk", NULL),
	SND_SOC_DAPM_LINE("Line In", NULL),
	SND_SOC_DAPM_MIC("Mic Jack", NULL),
};

static const struct snd_soc_dapm_route n770_audio_map[] = {
	{ "Headphone Jack", NULL, "LHPOUT" },
	{ "Headphone Jack", NULL, "RHPOUT" },
	{ "Ext Spk", NULL, "LOUT" },
	{ "Ext Spk", NULL, "ROUT" },
	{ "LLINEIN", NULL, "Line In" },
	{ "RLINEIN", NULL, "Line In" },
	{ "MICIN", NULL, "Mic Jack" },
};

/*
 * TLV320AIC23 is a write-only I2C device and OMAP I2C does not support
 * zero-length SMBUS quick probes. Probe safely with a 2-byte RESET write
 * (reg 0x0f << 1 = 0x1e, data 0x00).
 */
static int n770_probe_aic23_addr(struct i2c_adapter *adap, u16 addr)
{
	u8 reset_cmd[2] = { (TLV320AIC23_RESET << 1) & 0xfe, 0x00 };
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.len = sizeof(reset_cmd),
		.buf = reset_cmd,
	};
	int ret;

	ret = i2c_transfer(adap, &msg, 1);
	return (ret == 1) ? 0 : (ret < 0 ? ret : -EIO);
}

static struct i2c_client *n770_register_aic23(struct device *dev)
{
	static const u16 probe_addrs[] = { 0x1a, 0x1b };
	struct i2c_adapter *adap;
	struct i2c_board_info info = {
		I2C_BOARD_INFO("tlv320aic23", 0),
	};
	struct i2c_client *client = NULL;
	u16 found_addr = 0;
	int i, ret;

	adap = i2c_get_adapter(N770_I2C_BUS_NUM);
	if (!adap) {
		dev_err(dev, "I2C bus %d not available\n", N770_I2C_BUS_NUM);
		return ERR_PTR(-EPROBE_DEFER);
	}

	if (codec_addr) {
		found_addr = codec_addr;
		ret = n770_probe_aic23_addr(adap, found_addr);
		dev_info(dev, "probed explicit TLV320AIC23 at i2c-%d 0x%02x (ret=%d)\n",
			 adap->nr, found_addr, ret);
	} else {
		for (i = 0; i < ARRAY_SIZE(probe_addrs); i++) {
			ret = n770_probe_aic23_addr(adap, probe_addrs[i]);
			if (ret == 0) {
				found_addr = probe_addrs[i];
				dev_info(dev, "detected TLV320AIC23 at i2c-%d 0x%02x\n",
					 adap->nr, found_addr);
				break;
			}
		}
	}

	if (!found_addr) {
		dev_err(dev, "TLV320AIC23 did not ACK at 0x1a or 0x1b on i2c-%d\n",
			adap->nr);
		i2c_put_adapter(adap);
		return ERR_PTR(-ENODEV);
	}

	info.addr = found_addr;
	client = i2c_new_client_device(adap, &info);
	i2c_put_adapter(adap);
	if (IS_ERR(client)) {
		dev_err(dev, "failed to create TLV320AIC23 I2C client at 0x%02x: %ld\n",
			found_addr, PTR_ERR(client));
		return client;
	}

	return client;
}

static unsigned int n770_select_dai_fmt(void)
{
	unsigned int clk_mode = mcbsp_master ? SND_SOC_DAIFMT_CBS_CFS :
					       SND_SOC_DAIFMT_CBM_CFM;

	switch (dai_fmt) {
	case 1:
		return SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF | clk_mode;
	case 2:
		return SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_NB_NF | clk_mode;
	default:
		return SND_SOC_DAIFMT_DSP_B | SND_SOC_DAIFMT_NB_NF | clk_mode;
	}
}

static int n770_audio_probe(struct platform_device *pdev)
{
	struct n770_audio *priv;
	int err;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &pdev->dev;
	priv->spk_mode = N770_SPK_AUTO;
	mutex_init(&priv->lock);
	INIT_DELAYED_WORK(&priv->jack_work, n770_jack_work_fn);
	platform_set_drvdata(pdev, priv);

	/* Acquire DSP/McBSP3 clocks needed to generate 12 MHz MCLK on McBSP3.CLKX */
	priv->api_ck = devm_clk_get(&pdev->dev, "api_ck");
	if (IS_ERR(priv->api_ck)) {
		dev_warn(&pdev->dev, "could not get api_ck: %ld\n",
			 PTR_ERR(priv->api_ck));
		priv->api_ck = NULL;
	}

	priv->dsp_ck = devm_clk_get(&pdev->dev, "dsp_ck");
	if (IS_ERR(priv->dsp_ck)) {
		dev_warn(&pdev->dev, "could not get dsp_ck: %ld\n",
			 PTR_ERR(priv->dsp_ck));
		priv->dsp_ck = NULL;
	}

	priv->dspper_ck = devm_clk_get(&pdev->dev, "dspper_ck");
	if (IS_ERR(priv->dspper_ck)) {
		dev_warn(&pdev->dev, "could not get dspper_ck: %ld\n",
			 PTR_ERR(priv->dspper_ck));
		priv->dspper_ck = NULL;
	}

	priv->dspxor_ck = devm_clk_get(&pdev->dev, "dspxor_ck");
	if (IS_ERR(priv->dspxor_ck)) {
		dev_warn(&pdev->dev, "could not get dspxor_ck: %ld\n",
			 PTR_ERR(priv->dspxor_ck));
		priv->dspxor_ck = NULL;
	}

	priv->dsp_base = devm_ioremap(&pdev->dev, OMAP1610_DSP_BASE, 0x100);
	priv->mcbsp3_base = devm_ioremap(&pdev->dev, OMAP1610_MCBSP3_BASE, 0x100);
	if (!priv->dsp_base || !priv->mcbsp3_base) {
		dev_err(&pdev->dev, "failed to ioremap DSP/McBSP3 registers\n");
		return -ENOMEM;
	}

	/* Acquire speaker amp & headphone detect GPIOs */
	priv->amp_gpio = devm_gpiod_get_optional(&pdev->dev, "amp", GPIOD_OUT_LOW);
	if (IS_ERR(priv->amp_gpio)) {
		err = PTR_ERR(priv->amp_gpio);
		dev_err(&pdev->dev, "failed to get amp GPIO: %d\n", err);
		return err;
	}

	priv->hp_gpio = devm_gpiod_get_optional(&pdev->dev, "headphone", GPIOD_IN);
	if (IS_ERR(priv->hp_gpio)) {
		err = PTR_ERR(priv->hp_gpio);
		dev_err(&pdev->dev, "failed to get headphone GPIO: %d\n", err);
		return err;
	}

	if (priv->hp_gpio) {
		priv->hp_plugged = gpiod_get_value_cansleep(priv->hp_gpio) > 0;
		dev_info(&pdev->dev, "initial headphone state: %s\n",
			 priv->hp_plugged ? "plugged in" : "unplugged");
		priv->hp_irq = gpiod_to_irq(priv->hp_gpio);
		if (priv->hp_irq > 0) {
			err = devm_request_threaded_irq(&pdev->dev, priv->hp_irq,
							NULL, n770_hp_irq_handler,
							IRQF_TRIGGER_RISING |
							IRQF_TRIGGER_FALLING |
							IRQF_ONESHOT,
							"n770-headphone", priv);
			if (err)
				dev_warn(&pdev->dev,
					 "failed to request headphone IRQ %d: %d\n",
					 priv->hp_irq, err);
		}
	}

	/* Probe and register TLV320AIC23 on I2C bus 1 (no DSP clocks needed yet) */
	priv->codec_client = n770_register_aic23(&pdev->dev);
	if (IS_ERR(priv->codec_client))
		return PTR_ERR(priv->codec_client);

	snprintf(priv->cpu_name, sizeof(priv->cpu_name),
		 "omap-mcbsp.%u", mcbsp_id);
	snprintf(priv->codec_name, sizeof(priv->codec_name),
		 "tlv320aic23-codec.%d-%04x",
		 priv->codec_client->adapter->nr, priv->codec_client->addr);

	priv->cpu_comp.dai_name = priv->cpu_name;
	priv->codec_comp.name = priv->codec_name;
	priv->codec_comp.dai_name = "tlv320aic23-hifi";
	priv->plat_comp.name = priv->cpu_name;

	priv->dai_link.name = "TLV320AIC23";
	priv->dai_link.stream_name = "AIC23";
	priv->dai_link.cpus = &priv->cpu_comp;
	priv->dai_link.num_cpus = 1;
	priv->dai_link.codecs = &priv->codec_comp;
	priv->dai_link.num_codecs = 1;
	priv->dai_link.platforms = &priv->plat_comp;
	priv->dai_link.num_platforms = 1;
	priv->dai_link.dai_fmt = n770_select_dai_fmt();
	priv->dai_link.ops = &n770_ops;

	priv->card.name = "Nokia770";
	priv->card.owner = THIS_MODULE;
	priv->card.dev = &pdev->dev;
	priv->card.dai_link = &priv->dai_link;
	priv->card.num_links = 1;
	priv->card.controls = n770_controls;
	priv->card.num_controls = ARRAY_SIZE(n770_controls);
	priv->card.dapm_widgets = n770_dapm_widgets;
	priv->card.num_dapm_widgets = ARRAY_SIZE(n770_dapm_widgets);
	priv->card.dapm_routes = n770_audio_map;
	priv->card.num_dapm_routes = ARRAY_SIZE(n770_audio_map);
	snd_soc_card_set_drvdata(&priv->card, priv);

	err = snd_soc_register_card(&priv->card);
	if (err) {
		i2c_unregister_device(priv->codec_client);
		priv->codec_client = NULL;
		return dev_err_probe(&pdev->dev, err,
				     "snd_soc_register_card failed (%s <-> %s)\n",
				     priv->cpu_name, priv->codec_name);
	}

	dev_info(&pdev->dev, "registered Nokia 770 ALSA card (%s <-> %s, MCLK=McBSP3.CLKX/%u, %s)\n",
		 priv->cpu_name, priv->codec_name, mclk_div,
		 mcbsp_master ? "McBSP-master" : "codec-master");
	return 0;
}

static void n770_audio_remove(struct platform_device *pdev)
{
	struct n770_audio *priv = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&priv->jack_work);
	snd_soc_unregister_card(&priv->card);
	if (priv->amp_gpio)
		gpiod_set_value_cansleep(priv->amp_gpio, 0);
	n770_clocks_disable(priv);
	if (priv->codec_client) {
		i2c_unregister_device(priv->codec_client);
		priv->codec_client = NULL;
	}
}

static struct platform_driver n770_audio_driver = {
	.driver = {
		.name = "nokia770-audio",
	},
	.probe = n770_audio_probe,
	.remove = n770_audio_remove,
};

static struct platform_device *n770_audio_pdev;

static int __init n770_audio_init(void)
{
	int err;

	if (!machine_is_nokia770())
		return -ENODEV;

	gpiod_add_lookup_table(&n770_audio_gpio_table);

	err = platform_driver_register(&n770_audio_driver);
	if (err)
		goto err_gpio;

	n770_audio_pdev = platform_device_register_simple("nokia770-audio",
							  PLATFORM_DEVID_NONE,
							  NULL, 0);
	if (IS_ERR(n770_audio_pdev)) {
		err = PTR_ERR(n770_audio_pdev);
		n770_audio_pdev = NULL;
		goto err_drv;
	}

	return 0;

err_drv:
	platform_driver_unregister(&n770_audio_driver);
err_gpio:
	gpiod_remove_lookup_table(&n770_audio_gpio_table);
	return err;
}

static void __exit n770_audio_exit(void)
{
	platform_device_unregister(n770_audio_pdev);
	platform_driver_unregister(&n770_audio_driver);
	gpiod_remove_lookup_table(&n770_audio_gpio_table);
}

module_init(n770_audio_init);
module_exit(n770_audio_exit);

MODULE_AUTHOR("n770OS");
MODULE_DESCRIPTION("ALSA SoC audio driver for Nokia 770 (OMAP1710 + TLV320AIC23B)");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: snd-soc-omap-mcbsp snd-soc-tlv320aic23-i2c");
