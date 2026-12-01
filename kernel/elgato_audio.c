// SPDX-License-Identifier: GPL-2.0
/*
 * Elgato Game Capture 4K60 S+ - ALSA capture of the HDMI audio stream
 *
 * Audio arrives interleaved with video in the bulk stream as frames of
 * 4096 bytes (1024 frames of S16_LE stereo at 48 kHz), each split across
 * five 1 KiB blocks of stream type 0xC3.
 *
 * Copyright (C) 2026 fearvel
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/initval.h>

#include "elgato_4k60sp.h"

struct elgato_audio {
	struct elgato_dev *dev;
	struct snd_card *card;
	struct snd_pcm *pcm;

	spinlock_t lock;
	struct snd_pcm_substream *substream;
	bool running;
	bool hw_held;		/* holds ELGATO_USER_AUDIO */
	size_t buf_pos;		/* byte offset into the ALSA buffer */
	size_t period_pos;	/* bytes since the last period boundary */

	/* parser state, only touched from URB completion */
	u32 remaining;		/* bytes left in the current device frame */
	u8 ctr_next;
	bool ctr_valid;
};

static const struct snd_pcm_hardware elgato_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_BATCH,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = ELGATO_AUDIO_RATE,
	.rate_max = ELGATO_AUDIO_RATE,
	.channels_min = ELGATO_AUDIO_CHANNELS,
	.channels_max = ELGATO_AUDIO_CHANNELS,
	.buffer_bytes_max = 512 * 1024,
	.period_bytes_min = 1024,
	.period_bytes_max = 128 * 1024,
	.periods_min = 2,
	.periods_max = 256,
};

/* ------------------------------------------------------------------ */
/* Data path (URB completion context)                                  */
/* ------------------------------------------------------------------ */

/* Copy (or, with src == NULL, zero-fill) bytes into the ALSA ring. */
static void elgato_audio_push(struct elgato_audio *a, const u8 *src, u32 len)
{
	struct snd_pcm_substream *ss;
	struct snd_pcm_runtime *rt;
	bool elapsed = false;
	unsigned long flags;
	size_t bufsz, period;

	spin_lock_irqsave(&a->lock, flags);
	ss = a->substream;
	if (!a->running || !ss) {
		spin_unlock_irqrestore(&a->lock, flags);
		return;
	}
	rt = ss->runtime;
	bufsz = frames_to_bytes(rt, rt->buffer_size);
	period = frames_to_bytes(rt, rt->period_size);

	while (len) {
		size_t n = min_t(size_t, len, bufsz - a->buf_pos);

		if (src) {
			memcpy(rt->dma_area + a->buf_pos, src, n);
			src += n;
		} else {
			memset(rt->dma_area + a->buf_pos, 0, n);
		}
		len -= n;
		a->buf_pos += n;
		if (a->buf_pos >= bufsz)
			a->buf_pos = 0;
		a->period_pos += n;
		if (a->period_pos >= period) {
			a->period_pos %= period;
			elapsed = true;
		}
	}
	spin_unlock_irqrestore(&a->lock, flags);

	if (elapsed)
		snd_pcm_period_elapsed(ss);
}

void elgato_audio_reset_parser(struct elgato_dev *dev)
{
	struct elgato_audio *a = dev->audio;

	if (!a)
		return;
	a->remaining = 0;
	a->ctr_valid = false;
}

void elgato_audio_block(struct elgato_dev *dev, u8 counter,
			const u8 *payload, u32 len)
{
	struct elgato_audio *a = dev->audio;
	u32 n;

	if (!a)
		return;

	if (counter == 0) {
		/* keep sample alignment: pad a truncated previous frame */
		if (a->remaining)
			elgato_audio_push(a, NULL, a->remaining);
		a->remaining = 0;
		a->ctr_valid = false;
		if (len < ELGATO_FRAME_HDR ||
		    get_unaligned_le64(&payload[1]) != get_unaligned_le64(&payload[9]))
			return;
		a->remaining = get_unaligned_le32(&payload[17]);
		/* a sane frame is 4 KiB; refuse anything implausible */
		if (a->remaining > 64 * 1024 || a->remaining % ELGATO_AUDIO_BPF) {
			a->remaining = 0;
			return;
		}
		payload += ELGATO_FRAME_HDR;
		len -= ELGATO_FRAME_HDR;
	} else if (!a->ctr_valid || counter != a->ctr_next) {
		/* lost a block: replace the rest of this frame with silence */
		if (a->remaining)
			elgato_audio_push(a, NULL, a->remaining);
		a->remaining = 0;
		a->ctr_valid = false;
		return;
	}
	a->ctr_next = counter == 255 ? 1 : counter + 1;
	a->ctr_valid = true;

	n = min(len, a->remaining);
	if (n) {
		elgato_audio_push(a, payload, n);
		a->remaining -= n;
	}
}

/* ------------------------------------------------------------------ */
/* PCM ops                                                             */
/* ------------------------------------------------------------------ */

static int elgato_pcm_open(struct snd_pcm_substream *ss)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);
	unsigned long flags;

	if (a->dev->disconnected)
		return -ENODEV;

	ss->runtime->hw = elgato_pcm_hw;
	snd_pcm_hw_constraint_integer(ss->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	/* device delivers whole stereo frames; keep periods frame aligned */
	snd_pcm_hw_constraint_step(ss->runtime, 0,
				   SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 64);

	spin_lock_irqsave(&a->lock, flags);
	a->substream = ss;
	a->running = false;
	spin_unlock_irqrestore(&a->lock, flags);
	return 0;
}

static int elgato_pcm_hw_free(struct snd_pcm_substream *ss)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);

	if (a->hw_held) {
		a->hw_held = false;
		elgato_hw_put(a->dev, ELGATO_USER_AUDIO);
	}
	return 0;
}

static int elgato_pcm_close(struct snd_pcm_substream *ss)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);
	unsigned long flags;

	elgato_pcm_hw_free(ss);
	spin_lock_irqsave(&a->lock, flags);
	a->running = false;
	a->substream = NULL;
	spin_unlock_irqrestore(&a->lock, flags);
	return 0;
}

/* Starting the device sleeps (control transfers), so do it here. */
static int elgato_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&a->lock, flags);
	a->running = false;
	a->buf_pos = 0;
	a->period_pos = 0;
	spin_unlock_irqrestore(&a->lock, flags);

	if (!a->hw_held) {
		ret = elgato_hw_get(a->dev, ELGATO_USER_AUDIO);
		if (ret)
			return ret;
		a->hw_held = true;
	}
	return 0;
}

static int elgato_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		spin_lock(&a->lock);
		a->running = true;
		spin_unlock(&a->lock);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		spin_lock(&a->lock);
		a->running = false;
		spin_unlock(&a->lock);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t elgato_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct elgato_audio *a = snd_pcm_substream_chip(ss);
	snd_pcm_uframes_t pos;
	unsigned long flags;

	spin_lock_irqsave(&a->lock, flags);
	pos = bytes_to_frames(ss->runtime, a->buf_pos);
	spin_unlock_irqrestore(&a->lock, flags);
	return pos;
}

static const struct snd_pcm_ops elgato_pcm_ops = {
	.open = elgato_pcm_open,
	.close = elgato_pcm_close,
	.hw_free = elgato_pcm_hw_free,
	.prepare = elgato_pcm_prepare,
	.trigger = elgato_pcm_trigger,
	.pointer = elgato_pcm_pointer,
};

/* ------------------------------------------------------------------ */
/* Card lifetime                                                       */
/* ------------------------------------------------------------------ */

static void elgato_card_free(struct snd_card *card)
{
	struct elgato_audio *a = card->private_data;
	struct elgato_dev *dev = a->dev;

	dev->audio = NULL;
	/* the card held a reference on the shared device structure */
	v4l2_device_put(&dev->v4l2_dev);
}

int elgato_audio_init(struct elgato_dev *dev)
{
	struct snd_card *card;
	struct elgato_audio *a;
	struct snd_pcm *pcm;
	int ret;

	ret = snd_card_new(&dev->intf->dev, SNDRV_DEFAULT_IDX1, "Elgato4K60SP",
			   THIS_MODULE, sizeof(*a), &card);
	if (ret)
		return ret;

	a = card->private_data;
	a->dev = dev;
	a->card = card;
	spin_lock_init(&a->lock);

	strscpy(card->driver, ELGATO_DRIVER_NAME, sizeof(card->driver));
	strscpy(card->shortname, ELGATO_CARD_NAME, sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "Elgato Game Capture 4K60 S+ HDMI audio at %s",
		 dev_name(&dev->intf->dev));
	strscpy(card->mixername, ELGATO_CARD_NAME, sizeof(card->mixername));

	ret = snd_pcm_new(card, "HDMI", 0, 0, 1, &pcm);
	if (ret)
		goto err;
	pcm->private_data = a;
	pcm->info_flags = 0;
	strscpy(pcm->name, ELGATO_CARD_NAME " HDMI", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &elgato_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);
	a->pcm = pcm;

	ret = snd_card_register(card);
	if (ret)
		goto err;

	v4l2_device_get(&dev->v4l2_dev);
	card->private_free = elgato_card_free;
	dev->audio = a;
	return 0;

err:
	snd_card_free(card);
	return ret;
}

void elgato_audio_disconnect(struct elgato_dev *dev)
{
	struct elgato_audio *a = dev->audio;

	if (!a)
		return;
	snd_card_disconnect(a->card);
	snd_card_free_when_closed(a->card);
}
