// SPDX-License-Identifier: GPL-2.0-only
/* Minimal Qualcomm QDSP6 hostless frontends. */

#include <dt-bindings/sound/qcom,q6hostless.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/uio.h>
#include <sound/pcm.h>
#include <sound/soc.h>

#define Q6_HOSTLESS_RATES	SNDRV_PCM_RATE_48000
#define Q6_HOSTLESS_FORMATS	SNDRV_PCM_FMTBIT_S16_LE

static const struct snd_pcm_hardware q6hostless_hardware = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.buffer_bytes_max = 128 * 1024,
	.period_bytes_min = 4096,
	.period_bytes_max = 8192,
	.periods_min = 2,
	.periods_max = 128,
};

static int q6hostless_open(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	return snd_soc_set_runtime_hwparams(substream, &q6hostless_hardware);
}

static int q6hostless_prepare(struct snd_soc_component *component,
			      struct snd_pcm_substream *substream)
{
	return 0;
}

static snd_pcm_uframes_t
q6hostless_pointer(struct snd_soc_component *component,
		   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;

	return runtime->control->appl_ptr % runtime->buffer_size;
}

static int q6hostless_copy(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream, int channel,
			   unsigned long pos, struct iov_iter *iter,
			   unsigned long bytes)
{
	if (iov_iter_count(iter) < bytes)
		return -EFAULT;

	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		return iov_iter_zero(bytes, iter) == bytes ? 0 : -EFAULT;

	iov_iter_advance(iter, bytes);
	return 0;
}

static const struct snd_soc_dapm_widget q6hostless_widgets[] = {
	SND_SOC_DAPM_AIF_IN("QUAT_MI2S_DL_HL",
			    "Quaternary MI2S_RX Hostless Playback", 0,
			    SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("SLIM2_UL_HL", "SLIMBUS2_HOSTLESS Capture", 0,
			     SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_component_driver q6hostless_component = {
	.name = "q6-hostless",
	.open = q6hostless_open,
	.prepare = q6hostless_prepare,
	.pointer = q6hostless_pointer,
	.copy = q6hostless_copy,
	.dapm_widgets = q6hostless_widgets,
	.num_dapm_widgets = ARRAY_SIZE(q6hostless_widgets),
};

static struct snd_soc_dai_driver q6hostless_dais[] = {
	{
		.id = Q6_HOSTLESS_SLIMBUS_2,
		.name = "SLIMBUS2_HOSTLESS",
		.capture = {
			.stream_name = "SLIMBUS2_HOSTLESS Capture",
			.rates = Q6_HOSTLESS_RATES,
			.rate_min = 48000,
			.rate_max = 48000,
			.formats = Q6_HOSTLESS_FORMATS,
			.channels_min = 1,
			.channels_max = 1,
		},
	},
	{
		.id = Q6_HOSTLESS_QUATERNARY_MI2S_RX,
		.name = "QUAT_MI2S_RX_HOSTLESS",
		.playback = {
			.stream_name = "Quaternary MI2S_RX Hostless Playback",
			.rates = Q6_HOSTLESS_RATES,
			.rate_min = 48000,
			.rate_max = 48000,
			.formats = Q6_HOSTLESS_FORMATS,
			.channels_min = 1,
			.channels_max = 1,
		},
	},
};

static int q6hostless_probe(struct platform_device *pdev)
{
	return devm_snd_soc_register_component(&pdev->dev,
					       &q6hostless_component,
					       q6hostless_dais,
					       ARRAY_SIZE(q6hostless_dais));
}

static const struct of_device_id q6hostless_of_match[] = {
	{ .compatible = "qcom,q6dsp-hostless-dais" },
	{ }
};
MODULE_DEVICE_TABLE(of, q6hostless_of_match);

static struct platform_driver q6hostless_driver = {
	.probe = q6hostless_probe,
	.driver = {
		.name = "q6-hostless",
		.of_match_table = q6hostless_of_match,
	},
};
module_platform_driver(q6hostless_driver);

MODULE_DESCRIPTION("Qualcomm QDSP6 hostless audio frontends");
MODULE_LICENSE("GPL");
