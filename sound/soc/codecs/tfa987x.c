// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP/Goodix TFA9872, TFA9873 and TFA9874 (TFA2 family) amplifiers
 *
 * These amplifiers have no DSP; speaker protection would run on the host.
 * Without a board container the driver sets the amplifier up for 16-bit I2S
 * at 48 kHz and plays one slot of the frame, without current or voltage
 * sense.  With a firmware-name pointing at the board's NXP tfa98xx.cnt
 * container, the device and profile bitfield lists from that file replace
 * the fixed slot setup (the stock 2 x 32-bit TDM setup, boost and volume
 * settings) and a Playback Volume control exposes TDMSPKG.
 *
 * Based on the TFA9873 driver of the OnePlus Ace 3 mainline port by
 * Shandorman <98683030+jiganomegsdfdf@users.noreply.github.com>.
 * Register fields and the TFA9873 B0 optimal settings from the NXP
 * tfa98xx driver,
 * Copyright (C) 2014-2020 NXP Semiconductors, All Rights Reserved.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <sound/soc.h>

#define TFA987X_SYS_CTRL0		0x00
#define TFA987X_SYS_CTRL0_PWDN		BIT(0)
#define TFA987X_SYS_CTRL0_I2CR		BIT(1)
#define TFA987X_SYS_CTRL0_AMPE		BIT(3)
#define TFA987X_SYS_CTRL0_DCA		BIT(4)

#define TFA987X_SYS_CTRL1		0x01
#define TFA987X_SYS_CTRL1_MANSCONF	BIT(2)

#define TFA987X_REV			0x03

#define TFA987X_STATUS			0x10
#define TFA987X_STATUS_CLKS		BIT(6)

#define TFA987X_CLK_CTRL		0x04
#define TFA987X_CLK_CTRL_FSSYNCEN	BIT(8)

#define TFA987X_HIDE_KEY		0x0f
#define TFA987X_HIDE_KEY_VAL		0x5a6b
#define TFA987X_KEY1			0xa0
#define TFA987X_KEY2			0xa1
#define TFA987X_KEY_UNLOCK		0x005a
#define TFA987X_KEY1_FUSE		0xfb

#define TFA987X_TDM_CFG0		0x20
#define TFA987X_TDM_CFG0_TDME		BIT(0)
#define TFA9873_TDM_CFG0_SLOTS		GENMASK(4, 1)
#define TFA987X_TDM_CFG0_NBCK		GENMASK(15, 12)
#define TFA987X_TDM_CFG1		0x21
#define TFA9872_TDM_CFG1_SLOTS		GENMASK(3, 0)
#define TFA987X_TDM_CFG1_SLLN		GENMASK(8, 4)
#define TFA987X_TDM_CFG2		0x22
#define TFA987X_TDM_CFG2_SSIZE		GENMASK(6, 2)
#define TFA987X_TDM_CFG3		0x23
#define TFA987X_TDM_CFG3_SPKE		BIT(0)
#define TFA987X_TDM_CFG3_DCE		BIT(1)
#define TFA987X_TDM_CFG3_CSE		BIT(3)
#define TFA987X_TDM_CFG3_VSE		BIT(4)
#define TFA987X_TDM_CFG6		0x26
#define TFA987X_TDM_CFG6_SPKS		GENMASK(3, 0)

#define TFA987X_AUDIO_CTRL		0x51
#define TFA987X_AUDIO_CTRL_DPSA		BIT(7)

#define TFA987X_TDM_GAIN		0x5f
#define TFA987X_TDM_GAIN_TDMSPKG	6
#define TFA987X_TDM_GAIN_TDMSPKG_MAX	15

#define TFA9872_MODE1_DET1		0x64
#define TFA9872_MODE1_DET1_LPM1MODE	GENMASK(15, 14)

/* Optimal settings of the NXP tfa98xx driver for TFA9873 B0 (version 20) */
static const struct reg_sequence tfa9873_b0_init[] = {
	{ 0x02, 0x0628 },
	{ 0x61, 0x0183 },
	{ 0x63, 0x005a },
	{ 0x6f, 0x0082 },
	{ 0x70, 0xa3eb },
	{ 0x71, 0x107e },
	{ 0x73, 0x0187 },
	{ 0x83, 0x071c },
	{ 0x85, 0x0380 },
	{ 0xd5, 0x004d },
};

/* A bitfield write from an NXP container */
struct tfa987x_bf {
	u16 value;
	u16 field;	/* reg << 8 | pos << 4 | (len - 1) */
};

struct tfa987x_priv {
	struct device *dev;
	struct regmap *regmap;
	unsigned int rev;
	bool container;
	bool powered;
	bool unmuted;
	/* Protects powered and unmuted */
	struct mutex lock;
	struct tfa987x_bf *cnt_init;
	unsigned int num_cnt_init;
	struct tfa987x_bf *cnt_prof;
	unsigned int num_cnt_prof;
};

static int tfa987x_update_ampe(struct tfa987x_priv *priv)
{
	u16 val = priv->powered && priv->unmuted ? TFA987X_SYS_CTRL0_AMPE : 0;

	return regmap_update_bits(priv->regmap, TFA987X_SYS_CTRL0,
				  TFA987X_SYS_CTRL0_AMPE, val);
}

static int tfa987x_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tfa987x_priv *priv = snd_soc_component_get_drvdata(dai->component);
	int ret;

	if (!priv->container)
		return snd_soc_component_update_bits(dai->component,
						     TFA987X_SYS_CTRL0,
						     TFA987X_SYS_CTRL0_AMPE,
						     mute ? 0 : TFA987X_SYS_CTRL0_AMPE);

	mutex_lock(&priv->lock);
	priv->unmuted = !mute;
	ret = tfa987x_update_ampe(priv);
	mutex_unlock(&priv->lock);

	return ret;
}

static const struct snd_soc_dapm_widget tfa987x_dapm_widgets[] = {
	SND_SOC_DAPM_OUTPUT("Speaker"),
	SND_SOC_DAPM_OUT_DRV("PWUP", TFA987X_SYS_CTRL0, 0, 1, NULL, 0),
};

static const struct snd_soc_dapm_route tfa987x_dapm_routes[] = {
	{ "PWUP", NULL, "HiFi Playback" },
	{ "Speaker", NULL, "PWUP" },
};

static const struct snd_soc_component_driver tfa987x_component = {
	.dapm_widgets		= tfa987x_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tfa987x_dapm_widgets),
	.dapm_routes		= tfa987x_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(tfa987x_dapm_routes),
	.idle_bias_on		= 1,
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static int tfa987x_amp_event(struct snd_soc_dapm_widget *w,
			     struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa987x_priv *priv = snd_soc_component_get_drvdata(component);
	unsigned int status;
	int ret;

	mutex_lock(&priv->lock);

	if (SND_SOC_DAPM_EVENT_ON(event)) {
		ret = regmap_update_bits(priv->regmap, TFA987X_SYS_CTRL1,
					 TFA987X_SYS_CTRL1_MANSCONF,
					 TFA987X_SYS_CTRL1_MANSCONF);
		if (!ret)
			ret = regmap_update_bits(priv->regmap,
						 TFA987X_SYS_CTRL0,
						 TFA987X_SYS_CTRL0_PWDN, 0);
		if (!ret) {
			if (regmap_read_poll_timeout(priv->regmap,
						     TFA987X_STATUS, status,
						     status & TFA987X_STATUS_CLKS,
						     1000, 50000))
				dev_warn_ratelimited(priv->dev,
						     "CLKS timeout, enabling amplifier\n");
			priv->powered = true;
		}
	} else {
		priv->powered = false;
		ret = tfa987x_update_ampe(priv);
		if (!ret)
			ret = regmap_update_bits(priv->regmap,
						 TFA987X_SYS_CTRL0,
						 TFA987X_SYS_CTRL0_PWDN,
						 TFA987X_SYS_CTRL0_PWDN);
	}

	if (!ret && priv->powered)
		ret = tfa987x_update_ampe(priv);

	mutex_unlock(&priv->lock);
	return ret;
}

static const struct snd_soc_dapm_widget tfa987x_container_widgets[] = {
	SND_SOC_DAPM_OUTPUT("Speaker"),
	SND_SOC_DAPM_OUT_DRV_E("Amp", SND_SOC_NOPM, 0, 0, NULL, 0,
			       tfa987x_amp_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
};

static const struct snd_soc_dapm_route tfa987x_container_routes[] = {
	{ "Amp", NULL, "HiFi Playback" },
	{ "Speaker", NULL, "Amp" },
};

static const struct snd_kcontrol_new tfa987x_controls[] = {
	/* The input attenuation has no documented scale, larger is quieter */
	SOC_SINGLE("Playback Volume", TFA987X_TDM_GAIN,
		   TFA987X_TDM_GAIN_TDMSPKG, TFA987X_TDM_GAIN_TDMSPKG_MAX, 1),
};

static const struct snd_soc_component_driver tfa987x_container_component = {
	.controls		= tfa987x_controls,
	.num_controls		= ARRAY_SIZE(tfa987x_controls),
	.dapm_widgets		= tfa987x_container_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tfa987x_container_widgets),
	.dapm_routes		= tfa987x_container_routes,
	.num_dapm_routes	= ARRAY_SIZE(tfa987x_container_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static const struct snd_soc_dai_ops tfa987x_dai_ops = {
	.mute_stream = tfa987x_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa987x_dai = {
	.name = "tfa987x-hifi",
	.playback = {
		.stream_name	= "HiFi Playback",
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
		.rates		= SNDRV_PCM_RATE_48000,
		.channels_min	= 1,
		.channels_max	= 2,
	},
	.ops = &tfa987x_dai_ops,
};

static struct snd_soc_dai_driver tfa987x_container_dai = {
	.name = "tfa987x-hifi",
	.playback = {
		.stream_name	= "HiFi Playback",
		.formats	= SNDRV_PCM_FMTBIT_S32_LE,
		.rates		= SNDRV_PCM_RATE_48000,
		.channels_min	= 1,
		.channels_max	= 2,
	},
	.ops = &tfa987x_dai_ops,
};

static const struct regmap_config tfa987x_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,
};

static int tfa987x_unlock_keys(struct tfa987x_priv *priv)
{
	unsigned int fuse;
	int ret;

	ret = regmap_write(priv->regmap, TFA987X_HIDE_KEY,
			   TFA987X_HIDE_KEY_VAL);
	if (ret)
		return ret;
	ret = regmap_read(priv->regmap, TFA987X_KEY1_FUSE, &fuse);
	if (ret)
		return ret;
	ret = regmap_write(priv->regmap, TFA987X_KEY1,
			   (fuse ^ TFA987X_KEY_UNLOCK) & 0xffff);
	if (ret)
		return ret;
	ret = regmap_write(priv->regmap, TFA987X_KEY2, TFA987X_KEY_UNLOCK);
	if (ret)
		return ret;

	return regmap_write(priv->regmap, TFA987X_HIDE_KEY, 0);
}

static int tfa987x_lock_keys(struct tfa987x_priv *priv)
{
	int ret;

	ret = regmap_write(priv->regmap, TFA987X_HIDE_KEY,
			   TFA987X_HIDE_KEY_VAL);
	if (ret)
		return ret;
	ret = regmap_write(priv->regmap, TFA987X_KEY2, 0);
	if (ret)
		return ret;
	ret = regmap_write(priv->regmap, TFA987X_KEY1, 0);
	if (ret)
		return ret;

	return regmap_write(priv->regmap, TFA987X_HIDE_KEY, 0);
}

static int tfa987x_write_bf_list(struct tfa987x_priv *priv,
				 const struct tfa987x_bf *list, unsigned int n)
{
	unsigned int i;
	int ret;

	for (i = 0; i < n; i++) {
		unsigned int reg = list[i].field >> 8;
		unsigned int pos = (list[i].field >> 4) & 0xf;
		unsigned int len = (list[i].field & 0xf) + 1;
		u16 mask = GENMASK(pos + len - 1, pos);

		if (pos + len > 16)
			return -EINVAL;

		ret = regmap_update_bits(priv->regmap, reg, mask,
					 (list[i].value << pos) & mask);
		if (ret)
			return ret;
	}

	return 0;
}

static int tfa987x_program_container(struct tfa987x_priv *priv)
{
	int ret;

	ret = tfa987x_unlock_keys(priv);
	if (ret)
		return ret;

	if (priv->rev == 0x0b73) {
		ret = regmap_multi_reg_write(priv->regmap, tfa9873_b0_init,
					     ARRAY_SIZE(tfa9873_b0_init));
		if (ret)
			goto lock;
		ret = regmap_update_bits(priv->regmap, TFA987X_CLK_CTRL,
					 TFA987X_CLK_CTRL_FSSYNCEN, 0);
		if (ret)
			goto lock;
	}

	/* The TDM format changes with the interface off */
	ret = regmap_update_bits(priv->regmap, TFA987X_TDM_CFG0,
				 TFA987X_TDM_CFG0_TDME, 0);
	if (ret)
		goto lock;
	ret = tfa987x_write_bf_list(priv, priv->cnt_init,
				    priv->num_cnt_init);
	if (ret)
		goto lock;
	ret = tfa987x_write_bf_list(priv, priv->cnt_prof,
				    priv->num_cnt_prof);
	if (ret)
		goto lock;
	ret = regmap_update_bits(priv->regmap, TFA987X_TDM_CFG0,
				 TFA987X_TDM_CFG0_TDME,
				 TFA987X_TDM_CFG0_TDME);
	if (ret)
		goto lock;

	/* Configuration done: powered down and not configured until playback */
	ret = regmap_update_bits(priv->regmap, TFA987X_SYS_CTRL0,
				 TFA987X_SYS_CTRL0_PWDN |
				 TFA987X_SYS_CTRL0_AMPE,
				 TFA987X_SYS_CTRL0_PWDN);
	if (ret)
		goto lock;
	ret = regmap_update_bits(priv->regmap, TFA987X_SYS_CTRL1,
				 TFA987X_SYS_CTRL1_MANSCONF, 0);

lock:
	{
		int lock_ret = tfa987x_lock_keys(priv);

		return ret ?: lock_ret;
	}
}

/* Container descriptor types */
#define TFA987X_DSC_PROFILE		1
#define TFA987X_DSC_BITFIELD		16
#define TFA987X_DSC_DEFAULT		17

#define TFA987X_CNT_NDEV		40
#define TFA987X_CNT_INDEX		46
#define TFA987X_CNT_DEV_LEN		12
#define TFA987X_CNT_PROFILE_LEN		8

static const u8 *tfa987x_cnt_ptr(const struct firmware *fw, u32 desc,
				 size_t extra, size_t len)
{
	size_t ofs = desc & 0xffffff, end;

	if (check_add_overflow(ofs, extra, &ofs) ||
	    check_add_overflow(ofs, len, &end) || end > fw->size)
		return NULL;

	return fw->data + ofs;
}

static const char *tfa987x_cnt_str(const struct firmware *fw, u32 desc)
{
	const char *s = (const char *)tfa987x_cnt_ptr(fw, desc, 0, 1);

	if (!s || !memchr(s, 0, fw->data + fw->size - (const u8 *)s))
		return "";

	return s;
}

static int tfa987x_cnt_collect(struct device *dev, const struct firmware *fw,
			       const u8 *items, unsigned int n,
			       struct tfa987x_bf **out, unsigned int *num)
{
	struct tfa987x_bf *list;
	unsigned int i, k = 0;

	list = devm_kcalloc(dev, n, sizeof(*list), GFP_KERNEL);
	if (!list)
		return -ENOMEM;

	for (i = 0; i < n; i++) {
		u32 desc = get_unaligned_le32(items + 4 * i);
		const u8 *bf;

		if (desc >> 24 == TFA987X_DSC_DEFAULT)
			break;
		if (desc >> 24 != TFA987X_DSC_BITFIELD)
			continue;
		bf = tfa987x_cnt_ptr(fw, desc, 0, 4);
		if (!bf)
			return -EINVAL;
		list[k].value = get_unaligned_le16(bf);
		list[k].field = get_unaligned_le16(bf + 2);
		if (((list[k].field >> 4) & 0xf) + (list[k].field & 0xf) + 1 > 16)
			return -EINVAL;
		k++;
	}

	*out = list;
	*num = k;

	return 0;
}

static int tfa987x_parse_container(struct tfa987x_priv *priv,
				   struct device *dev,
				   const struct firmware *fw, u8 addr,
				   const char *profile)
{
	const u8 *data = fw->data;
	unsigned int ndev, i, j;

	if (fw->size < TFA987X_CNT_INDEX || memcmp(data, "PM", 2))
		return -EINVAL;
	ndev = get_unaligned_le16(data + TFA987X_CNT_NDEV);
	if (fw->size - TFA987X_CNT_INDEX < 4 * ndev)
		return -EINVAL;

	for (i = 0; i < ndev; i++) {
		u32 desc = get_unaligned_le32(data + TFA987X_CNT_INDEX + 4 * i);
		const u8 *entry = tfa987x_cnt_ptr(fw, desc, 0,
						  TFA987X_CNT_DEV_LEN);
		const u8 *items;
		unsigned int n;
		int ret;

		if (!entry || entry[2] != addr)
			continue;
		n = entry[0];
		items = tfa987x_cnt_ptr(fw, desc, TFA987X_CNT_DEV_LEN, 4 * n);
		if (!items)
			return -EINVAL;

		ret = tfa987x_cnt_collect(dev, fw, items, n, &priv->cnt_init,
					  &priv->num_cnt_init);
		if (ret)
			return ret;

		for (j = 0; j < n; j++) {
			u32 pdesc = get_unaligned_le32(items + 4 * j);
			const u8 *prof = tfa987x_cnt_ptr(fw, pdesc, 0,
							 TFA987X_CNT_PROFILE_LEN);
			const u8 *pitems;
			unsigned int pn;

			if (pdesc >> 24 != TFA987X_DSC_PROFILE || !prof)
				continue;
			if (strcmp(tfa987x_cnt_str(fw, get_unaligned_le32(prof + 4)),
				   profile))
				continue;
			/* The count includes the name */
			if (!prof[0])
				return -EINVAL;
			pn = prof[0] - 1;
			pitems = tfa987x_cnt_ptr(fw, pdesc,
						 TFA987X_CNT_PROFILE_LEN,
						 4 * pn);
			if (!pitems)
				return -EINVAL;

			return tfa987x_cnt_collect(dev, fw, pitems, pn,
						   &priv->cnt_prof,
						   &priv->num_cnt_prof);
		}

		dev_err(dev, "profile '%s' not found in container\n", profile);
		return -ENOENT;
	}

	return -ENODEV;
}

static int tfa987x_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct tfa987x_priv *priv;
	struct gpio_desc *reset;
	struct regmap *regmap;
	unsigned int rev;
	u32 slot = 0;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	ret = devm_regulator_get_enable(dev, "vddd");
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable vddd\n");

	reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "Failed to get reset GPIO\n");

	if (reset) {
		gpiod_set_value_cansleep(reset, 1);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(reset, 0);
		usleep_range(1000, 2000);
	}

	of_property_read_u32(dev->of_node, "nxp,tdm-slot", &slot);
	if (!FIELD_FIT(TFA987X_TDM_CFG6_SPKS, slot))
		return dev_err_probe(dev, -EINVAL, "Invalid TDM slot %u\n", slot);

	regmap = devm_regmap_init_i2c(i2c, &tfa987x_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	ret = regmap_read(regmap, TFA987X_REV, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read revision\n");

	switch (rev) {
	case 0x1b72:
	case 0x2b72:
	case 0x3b72:
	case 0x0b73:
	case 0x0c74:
		dev_info(dev, "TFA98%02x revision 0x%04x\n", rev & 0xff, rev);
		break;
	default:
		return dev_err_probe(dev, -ENODEV, "Unsupported revision 0x%04x\n", rev);
	}

	priv->dev = dev;
	priv->regmap = regmap;
	priv->rev = rev;
	i2c_set_clientdata(i2c, priv);

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	if (device_property_present(dev, "firmware-name")) {
		const char *fw_name, *profile = "speaker";
		const struct firmware *fw;

		ret = device_property_read_string(dev, "firmware-name", &fw_name);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to read firmware-name\n");
		ret = device_property_read_string(dev, "nxp,profile", &profile);
		if (ret && ret != -EINVAL)
			return dev_err_probe(dev, ret,
					     "Failed to read nxp,profile\n");
		if (ret)
			profile = "speaker";

		ret = request_firmware(&fw, fw_name, dev);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to load %s\n",
					     fw_name);
		ret = tfa987x_parse_container(priv, dev, fw, i2c->addr,
					      profile);
		release_firmware(fw);
		if (ret)
			return dev_err_probe(dev, ret,
					     "No settings for %#x in %s\n",
					     i2c->addr, fw_name);

		ret = regmap_write(regmap, TFA987X_SYS_CTRL0,
				   TFA987X_SYS_CTRL0_I2CR);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to reset registers\n");

		ret = tfa987x_program_container(priv);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to apply container settings\n");

		priv->container = true;
		dev_info(dev, "Applied %u device and %u profile settings from %s\n",
			 priv->num_cnt_init, priv->num_cnt_prof, fw_name);

		return devm_snd_soc_register_component(dev,
						       &tfa987x_container_component,
						       &tfa987x_container_dai,
						       1);
	}

	regmap_write(regmap, TFA987X_SYS_CTRL0, TFA987X_SYS_CTRL0_I2CR);

	if (rev == 0x0b73) {
		unsigned int fuse;

		/* Unlock the hidden registers that the optimal settings write */
		regmap_write(regmap, TFA987X_HIDE_KEY, TFA987X_HIDE_KEY_VAL);
		regmap_read(regmap, TFA987X_KEY1_FUSE, &fuse);
		regmap_write(regmap, TFA987X_KEY1, (fuse ^ TFA987X_KEY_UNLOCK) & 0xffff);
		regmap_write(regmap, TFA987X_KEY2, TFA987X_KEY_UNLOCK);

		ret = regmap_multi_reg_write(regmap, tfa9873_b0_init,
					     ARRAY_SIZE(tfa9873_b0_init));
		if (ret)
			return dev_err_probe(dev, ret, "Failed to write optimal settings\n");

		regmap_update_bits(regmap, TFA987X_CLK_CTRL, TFA987X_CLK_CTRL_FSSYNCEN, 0);
	}

	/* Boost converter on, with its reset defaults */
	regmap_update_bits(regmap, TFA987X_SYS_CTRL0, TFA987X_SYS_CTRL0_DCA,
			   TFA987X_SYS_CTRL0_DCA);
	regmap_update_bits(regmap, TFA987X_AUDIO_CTRL, TFA987X_AUDIO_CTRL_DPSA, 0);

	/* Frame of two 16-bit slots; play the configured slot, sense nothing */
	if ((rev & 0xff) == 0x73)
		regmap_update_bits(regmap, TFA987X_TDM_CFG0, TFA9873_TDM_CFG0_SLOTS,
				   FIELD_PREP(TFA9873_TDM_CFG0_SLOTS, 1));
	else
		regmap_update_bits(regmap, TFA987X_TDM_CFG1, TFA9872_TDM_CFG1_SLOTS,
				   FIELD_PREP(TFA9872_TDM_CFG1_SLOTS, 1));
	regmap_update_bits(regmap, TFA987X_TDM_CFG0, TFA987X_TDM_CFG0_NBCK,
			   FIELD_PREP(TFA987X_TDM_CFG0_NBCK, 0));
	regmap_update_bits(regmap, TFA987X_TDM_CFG1, TFA987X_TDM_CFG1_SLLN,
			   FIELD_PREP(TFA987X_TDM_CFG1_SLLN, 15));
	regmap_update_bits(regmap, TFA987X_TDM_CFG2, TFA987X_TDM_CFG2_SSIZE,
			   FIELD_PREP(TFA987X_TDM_CFG2_SSIZE, 15));
	regmap_update_bits(regmap, TFA987X_TDM_CFG3,
			   TFA987X_TDM_CFG3_SPKE | TFA987X_TDM_CFG3_DCE |
			   TFA987X_TDM_CFG3_CSE | TFA987X_TDM_CFG3_VSE,
			   TFA987X_TDM_CFG3_SPKE);
	regmap_update_bits(regmap, TFA987X_TDM_CFG6, TFA987X_TDM_CFG6_SPKS,
			   FIELD_PREP(TFA987X_TDM_CFG6_SPKS, slot));

	if ((rev & 0xff) == 0x72)
		regmap_update_bits(regmap, TFA9872_MODE1_DET1,
				   TFA9872_MODE1_DET1_LPM1MODE,
				   FIELD_PREP(TFA9872_MODE1_DET1_LPM1MODE, 1));

	/* Configuration done: let the manager leave its configuration state */
	regmap_update_bits(regmap, TFA987X_SYS_CTRL0, TFA987X_SYS_CTRL0_PWDN, 0);
	regmap_update_bits(regmap, TFA987X_SYS_CTRL1, TFA987X_SYS_CTRL1_MANSCONF,
			   TFA987X_SYS_CTRL1_MANSCONF);

	return devm_snd_soc_register_component(dev, &tfa987x_component,
					       &tfa987x_dai, 1);
}

static const struct of_device_id tfa987x_of_match[] = {
	{ .compatible = "nxp,tfa9872" },
	{ .compatible = "nxp,tfa9873" },
	{ .compatible = "nxp,tfa9874" },
	{ }
};
MODULE_DEVICE_TABLE(of, tfa987x_of_match);

static struct i2c_driver tfa987x_i2c_driver = {
	.driver = {
		.name = "tfa987x",
		.of_match_table = tfa987x_of_match,
	},
	.probe = tfa987x_i2c_probe,
};
module_i2c_driver(tfa987x_i2c_driver);

MODULE_DESCRIPTION("ASoC NXP TFA9872/TFA9873/TFA9874 amplifier driver");
MODULE_LICENSE("GPL");
