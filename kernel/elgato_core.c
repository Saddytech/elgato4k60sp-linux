// SPDX-License-Identifier: GPL-2.0
/*
 * Elgato Game Capture 4K60 S+ (0fd9:0068) - unofficial Linux driver
 * USB core: probe/disconnect, hardware control, bulk stream parsing and
 * the HDMI status interrupt endpoint.
 *
 * Copyright (C) 2026 Saddytech
 * Copyright (C) 2026 fearvel
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/device.h>

#include "elgato_4k60sp.h"

#define USB_ELGATO_VID		0x0fd9
#define USB_ELGATO_PID_4K60SP	0x0068

#define ELGATO_REQ_OUT		(USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_INTERFACE)
#define ELGATO_REQ_IN		(USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE)

/*
 * After the stream is disabled the firmware NAKs control requests for
 * roughly 3-3.5 seconds.  A short timeout aborts the transfer half way and
 * repeated aborted transfers can crash the firmware (it then drops off the
 * bus and re-enumerates), so use a timeout comfortably above that window
 * and never hammer the device with fast retries.
 */
#define ELGATO_CTRL_TIMEOUT_MS	6000

/*
 * 2 KiB per URB keeps latency low at low bitrates: the device only sends
 * whole 1 KiB blocks (two 512-byte packets, never a short packet), so a
 * larger URB would wait for more blocks before completing.
 */
#define ELGATO_URB_SIZE		(2 * ELGATO_BLOCK_SIZE)

static unsigned int num_urbs = 32;
module_param(num_urbs, uint, 0444);
MODULE_PARM_DESC(num_urbs, "Number of bulk URBs in flight (2-64, default 32)");

static unsigned int bitrate_kbps = 42743;
module_param(bitrate_kbps, uint, 0444);
MODULE_PARM_DESC(bitrate_kbps, "Default H.264 bitrate in kbit/s (2000-140000, default 42743)");

static unsigned int gop = 15;
module_param(gop, uint, 0444);
MODULE_PARM_DESC(gop, "Default GOP length / keyframe interval in frames (1-255, default 15)");

static int video_nr = -1;
module_param(video_nr, int, 0444);
MODULE_PARM_DESC(video_nr, "Preferred /dev/videoN number (-1 = first free)");

static bool audio = true;
module_param(audio, bool, 0444);
MODULE_PARM_DESC(audio, "Register an ALSA capture device for HDMI audio (default true)");

static struct usb_driver elgato_usb_driver;

/* ------------------------------------------------------------------ */
/* Control transfers                                                   */
/* ------------------------------------------------------------------ */

/* usb_control_msg() needs DMA-able memory: always bounce through kmalloc. */
static int elgato_ctrl(struct elgato_dev *dev, bool in, u8 req, u16 value,
		       const void *data, u16 len)
{
	u8 *buf;
	int ret;

	buf = in ? kzalloc(len, GFP_KERNEL) : kmemdup(data, len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	if (in)
		ret = usb_control_msg(dev->udev, usb_rcvctrlpipe(dev->udev, 0),
				      req, ELGATO_REQ_IN, value, 0, buf, len,
				      ELGATO_CTRL_TIMEOUT_MS);
	else
		ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
				      req, ELGATO_REQ_OUT, value, 0, buf, len,
				      ELGATO_CTRL_TIMEOUT_MS);
	kfree(buf);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

#define elgato_write(dev, req, value, arr) \
	elgato_ctrl(dev, false, req, value, arr, sizeof(arr))

/*
 * Encoder configuration blob written to register 0x0050.  Verified fields:
 *   [1:4]   bitrate in kbit/s (LE24)
 *   [6]     GOP length in frames
 *   [15:19] output width (LE32)
 *   [19:23] output height (LE32)
 * The output frame rate follows the HDMI input.  The remaining bytes are
 * kept exactly as captured from the Windows driver.
 */
static const u8 elgato_video_cfg_tmpl[26] = {
	0x00, 0xF7, 0xA6, 0x00, 0x00, 0x01, 0x0F, 0x00,
	0x00, 0x00, 0x03, 0x00, 0x29, 0x00, 0x08,
	0x80, 0x07, 0x00, 0x00, 0x38, 0x04, 0x00, 0x00,
	0x01, 0x70, 0x17
};

static int elgato_hw_enable_once(struct elgato_dev *dev,
				 const struct elgato_enc_cfg *cfg)
{
	static const u8 zero4[4] = { 0, 0, 0, 0 };
	static const u8 reg_b8[4] = { 0x80, 0x80, 0x80, 0x80 };
	static const u8 zero1[1] = { 0 };
	static const u8 prop_0300[3] = { 0x01, 0x00, 0x02 };
	static const u8 reg_88[4] = { 0xB0, 0x00, 0x00, 0x00 };
	static const u8 enable[4] = { 0x01, 0x00, 0x00, 0x00 };
	static const u8 prop_8002[3] = { 0x01, 0x00, 0x06 };
	u8 vcfg[sizeof(elgato_video_cfg_tmpl)];
	int ret;

	memcpy(vcfg, elgato_video_cfg_tmpl, sizeof(vcfg));
	vcfg[1] = cfg->kbps & 0xff;
	vcfg[2] = (cfg->kbps >> 8) & 0xff;
	vcfg[3] = (cfg->kbps >> 16) & 0xff;
	vcfg[6] = cfg->gop;
	put_unaligned_le32(cfg->width, &vcfg[15]);
	put_unaligned_le32(cfg->height, &vcfg[19]);

	/* Status reads done by the Windows driver; failures are harmless. */
	elgato_ctrl(dev, true, 0x30, 0x0040, NULL, 8);
	elgato_ctrl(dev, true, 0x30, 0x0090, NULL, 4);
	elgato_ctrl(dev, true, 0x30, 0x00A0, NULL, 4);

	ret = elgato_write(dev, 0x31, 0x0084, zero4);
	if (!ret)
		ret = elgato_write(dev, 0x31, 0x00B8, reg_b8);
	if (!ret)
		ret = elgato_write(dev, 0x31, 0x00B4, zero1);
	if (!ret)
		ret = elgato_write(dev, 0x38, 0x0000, zero1);
	if (!ret)
		ret = elgato_write(dev, 0x3E, 0x0300, prop_0300);
	if (!ret)
		ret = elgato_write(dev, 0x31, 0x0088, reg_88);
	if (!ret)
		ret = elgato_write(dev, 0x31, 0x0050, vcfg);
	if (!ret)
		ret = elgato_write(dev, 0x31, 0x0080, enable);
	if (ret)
		return ret;

	/* Optional on some firmware revisions. */
	elgato_write(dev, 0x3E, 0x8002, prop_8002);
	return 0;
}

static int elgato_hw_enable(struct elgato_dev *dev,
			    const struct elgato_enc_cfg *cfg)
{
	int ret = elgato_hw_enable_once(dev, cfg);

	if (ret == -ETIMEDOUT || ret == -EPIPE) {
		/* Firmware still busy: give it time, then exactly one retry. */
		dev_warn(&dev->intf->dev, "device busy (%d), retrying init\n", ret);
		msleep(1000);
		ret = elgato_hw_enable_once(dev, cfg);
	}
	if (ret)
		dev_err(&dev->intf->dev, "hardware init failed: %d\n", ret);
	return ret;
}

static void elgato_hw_disable(struct elgato_dev *dev)
{
	static const u8 disable[4] = { 0, 0, 0, 0 };

	elgato_write(dev, 0x31, 0x0080, disable);
}

/* ------------------------------------------------------------------ */
/* Bulk stream                                                         */
/* ------------------------------------------------------------------ */

static inline bool elgato_is_magic(const u8 *p)
{
	return p[0] == 0xff && p[1] == 0xfe && p[2] == 0xfd;
}

static void elgato_parse_block(struct elgato_dev *dev, const u8 *blk)
{
	u16 plen = get_unaligned_le16(&blk[5]);

	if (plen > ELGATO_BLOCK_MAX_PAYLOAD) {
		atomic_inc(&dev->stat_resync);
		return;
	}

	switch (blk[4]) {
	case ELGATO_STREAM_VIDEO:
		elgato_video_block(dev, blk[3], blk + ELGATO_BLOCK_HDR, plen);
		break;
	case ELGATO_STREAM_AUDIO:
		elgato_audio_block(dev, blk[3], blk + ELGATO_BLOCK_HDR, plen);
		break;
	default:
		break;
	}
}

/* Find the next possible block start; returns NULL if none. */
static const u8 *elgato_find_magic(const u8 *p, u32 len)
{
	const u8 *end = p + len;

	while (p < end) {
		p = memchr(p, 0xff, end - p);
		if (!p)
			return NULL;
		if (end - p < 3) {
			/* possible magic split across URBs: keep the tail */
			if (end - p == 1 || p[1] == 0xfe)
				return p;
			return NULL;
		}
		if (elgato_is_magic(p))
			return p;
		p++;
	}
	return NULL;
}

/*
 * Split the byte stream into 1 KiB blocks.  Normally each URB holds whole,
 * aligned blocks and the fast path is taken; a staging buffer handles
 * short transfers and the parser resynchronises on the magic if alignment
 * is ever lost.
 */
static void elgato_process_data(struct elgato_dev *dev, const u8 *buf, u32 len)
{
	while (len) {
		u32 n;

		if (dev->stage_len == 0) {
			if (len >= ELGATO_BLOCK_SIZE && elgato_is_magic(buf)) {
				elgato_parse_block(dev, buf);
				buf += ELGATO_BLOCK_SIZE;
				len -= ELGATO_BLOCK_SIZE;
				continue;
			}
			if (len < 3 ? buf[0] != 0xff : !elgato_is_magic(buf)) {
				const u8 *p = elgato_find_magic(buf + 1, len - 1);

				atomic_inc(&dev->stat_resync);
				if (!p)
					return;
				len -= p - buf;
				buf = p;
				continue;
			}
		}

		n = min_t(u32, ELGATO_BLOCK_SIZE - dev->stage_len, len);
		memcpy(dev->stage + dev->stage_len, buf, n);
		dev->stage_len += n;
		buf += n;
		len -= n;

		if (dev->stage_len >= 3 && !elgato_is_magic(dev->stage)) {
			/* a split "magic" turned out to be payload bytes */
			dev->stage_len = 0;
			atomic_inc(&dev->stat_resync);
			continue;
		}
		if (dev->stage_len == ELGATO_BLOCK_SIZE) {
			elgato_parse_block(dev, dev->stage);
			dev->stage_len = 0;
		}
	}
}

static void elgato_bulk_complete(struct urb *urb)
{
	struct elgato_dev *dev = urb->context;
	int ret;

	switch (urb->status) {
	case 0:
		atomic64_add(urb->actual_length, &dev->stat_bytes);
		elgato_process_data(dev, urb->transfer_buffer, urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		return;
	default:
		atomic_inc(&dev->stat_urb_err);
		dev_warn_ratelimited(&dev->intf->dev, "bulk URB error %d\n",
				     urb->status);
		/* data is now discontinuous: restart block alignment */
		dev->stage_len = 0;
		break;
	}

	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -EPERM && ret != -ENODEV)
		dev_err_ratelimited(&dev->intf->dev,
				    "bulk URB resubmit failed: %d\n", ret);
}

static void elgato_kill_urbs(struct elgato_dev *dev)
{
	unsigned int i;

	for (i = 0; i < dev->num_urbs; i++)
		usb_kill_urb(dev->urbs[i]);
}

/* hw_lock held */
static int elgato_stream_start(struct elgato_dev *dev)
{
	unsigned int i;
	int ret;

	dev->stage_len = 0;
	elgato_video_reset_parser(dev);
	elgato_audio_reset_parser(dev);

	ret = elgato_hw_enable(dev, &dev->cfg);
	if (ret)
		return ret;
	dev->hw_cfg = dev->cfg;

	for (i = 0; i < dev->num_urbs; i++) {
		ret = usb_submit_urb(dev->urbs[i], GFP_KERNEL);
		if (ret) {
			dev_err(&dev->intf->dev, "submitting URB %u failed: %d\n",
				i, ret);
			elgato_kill_urbs(dev);
			elgato_hw_disable(dev);
			return ret;
		}
	}

	dev_dbg(&dev->intf->dev, "stream started: %ux%u %u kbit/s gop %u\n",
		dev->hw_cfg.width, dev->hw_cfg.height, dev->hw_cfg.kbps,
		dev->hw_cfg.gop);
	return 0;
}

/* hw_lock held */
static void elgato_stream_stop(struct elgato_dev *dev)
{
	elgato_kill_urbs(dev);
	if (!dev->disconnected)
		elgato_hw_disable(dev);
}

static bool elgato_cfg_equal(const struct elgato_enc_cfg *a,
			     const struct elgato_enc_cfg *b)
{
	return a->width == b->width && a->height == b->height &&
	       a->kbps == b->kbps && a->gop == b->gop;
}

/*
 * The device delivers video and audio in one stream; it runs while either
 * the V4L2 node or the ALSA PCM needs it.  When video starts with a
 * different encoder configuration than the running stream (which audio
 * may have started), the stream is restarted with the new settings.
 */
int elgato_hw_get(struct elgato_dev *dev, unsigned int user)
{
	int ret = 0;

	mutex_lock(&dev->hw_lock);
	if (dev->disconnected) {
		ret = -ENODEV;
		goto out;
	}
	if (dev->hw_users & user)
		goto out;

	if (dev->suspended) {
		/* resume() starts the stream */
	} else if (!dev->hw_users) {
		ret = elgato_stream_start(dev);
	} else if (user == ELGATO_USER_VIDEO &&
		   !elgato_cfg_equal(&dev->cfg, &dev->hw_cfg)) {
		elgato_stream_stop(dev);
		ret = elgato_stream_start(dev);
		if (ret)
			dev->hw_users = 0;
	}
	if (!ret)
		dev->hw_users |= user;
out:
	mutex_unlock(&dev->hw_lock);
	return ret;
}

void elgato_hw_put(struct elgato_dev *dev, unsigned int user)
{
	mutex_lock(&dev->hw_lock);
	if (dev->hw_users & user) {
		dev->hw_users &= ~user;
		if (!dev->hw_users && !dev->disconnected && !dev->suspended)
			elgato_stream_stop(dev);
	}
	mutex_unlock(&dev->hw_lock);
}

/* ------------------------------------------------------------------ */
/* HDMI status interrupt endpoint                                      */
/* ------------------------------------------------------------------ */

void elgato_get_signal(struct elgato_dev *dev, struct elgato_signal *sig)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->sig_lock, flags);
	*sig = dev->sig;
	spin_unlock_irqrestore(&dev->sig_lock, flags);
}

static void elgato_sig_work(struct work_struct *work)
{
	struct elgato_dev *dev = container_of(work, struct elgato_dev, sig_work);
	struct elgato_signal sig;

	elgato_get_signal(dev, &sig);
	if (sig.width)
		dev_info(&dev->intf->dev,
			 "HDMI input: %ux%u@%u%s, audio %u Hz %u ch %u bit\n",
			 sig.width, sig.height, sig.fps, sig.hdr ? " HDR" : "",
			 sig.audio_rate, sig.audio_channels, sig.audio_bits);
	else
		dev_info(&dev->intf->dev, "HDMI input: no signal\n");

	elgato_video_signal_changed(dev, true);
}

/*
 * Type 1 report (28 bytes used):
 *   [4:8] height  [8:12] width  [12:14] fps  [14:16] unknown (2)
 *   [16:20] audio rate  [20:22] channels  [24:26] bits per sample
 * All zero means no input signal.
 * Type 2 report: HDMI InfoFrame, [4] InfoFrame type (0x87 = HDR Dynamic
 *   Range and Mastering), all zero when none is present.
 * Type 3 report: [4] status flags (observed 0x01, 0x03).
 */
static void elgato_parse_status(struct elgato_dev *dev, const u8 *msg, u32 len)
{
	struct elgato_signal sig;
	unsigned long flags;
	bool changed = false;

	if (len < 5 || !elgato_is_magic(msg))
		return;

	spin_lock_irqsave(&dev->sig_lock, flags);
	sig = dev->sig;
	switch (msg[3]) {
	case 0x01:
		if (len < 28)
			break;
		sig.height = get_unaligned_le32(&msg[4]);
		sig.width = get_unaligned_le32(&msg[8]);
		sig.fps = get_unaligned_le16(&msg[12]);
		sig.audio_rate = get_unaligned_le32(&msg[16]);
		sig.audio_channels = get_unaligned_le16(&msg[20]);
		sig.audio_bits = get_unaligned_le16(&msg[24]);
		/* all-zero = no signal, all-0xff = receiver not locked */
		if (!sig.width || !sig.height ||
		    sig.width == U32_MAX || sig.height == U32_MAX)
			sig.width = sig.height = sig.fps = 0;
		changed = !dev->sig.valid || sig.width != dev->sig.width ||
			  sig.height != dev->sig.height || sig.fps != dev->sig.fps ||
			  sig.audio_rate != dev->sig.audio_rate;
		sig.valid = true;
		break;
	case 0x02:
		sig.hdr = msg[4] == 0x87;
		changed = sig.hdr != dev->sig.hdr;
		break;
	case 0x03:
		sig.status = msg[4];
		break;
	default:
		break;
	}
	dev->sig = sig;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	if (changed)
		schedule_work(&dev->sig_work);
}

static void elgato_int_complete(struct urb *urb)
{
	struct elgato_dev *dev = urb->context;
	int ret;

	switch (urb->status) {
	case 0:
		elgato_parse_status(dev, urb->transfer_buffer, urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		return;
	default:
		dev_dbg(&dev->intf->dev, "status URB error %d\n", urb->status);
		break;
	}

	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -EPERM && ret != -ENODEV)
		dev_err_ratelimited(&dev->intf->dev,
				    "status URB resubmit failed: %d\n", ret);
}

static void elgato_status_start(struct elgato_dev *dev)
{
	int ret;

	if (!dev->int_urb)
		return;
	ret = usb_submit_urb(dev->int_urb, GFP_KERNEL);
	if (ret)
		dev_warn(&dev->intf->dev, "status URB submit failed: %d\n", ret);
}

static void elgato_status_init(struct elgato_dev *dev)
{
	struct usb_interface *sintf = usb_ifnum_to_if(dev->udev, 1);
	struct usb_endpoint_descriptor *ep;
	int ret;

	if (!sintf || sintf == dev->intf)
		return;
	if (usb_find_int_in_endpoint(sintf->cur_altsetting, &ep))
		return;

	ret = usb_driver_claim_interface(&elgato_usb_driver, sintf, dev);
	if (ret) {
		dev_warn(&dev->intf->dev,
			 "cannot claim status interface (%d), no signal detection\n",
			 ret);
		return;
	}
	dev->status_intf = sintf;

	dev->int_len = usb_endpoint_maxp(ep);
	dev->int_buf = kmalloc(dev->int_len, GFP_KERNEL);
	dev->int_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!dev->int_buf || !dev->int_urb) {
		usb_free_urb(dev->int_urb);
		kfree(dev->int_buf);
		dev->int_urb = NULL;
		dev->int_buf = NULL;
		return;
	}
	usb_fill_int_urb(dev->int_urb, dev->udev,
			 usb_rcvintpipe(dev->udev, ep->bEndpointAddress),
			 dev->int_buf, dev->int_len, elgato_int_complete, dev,
			 ep->bInterval);
}

static void elgato_status_free(struct elgato_dev *dev)
{
	usb_free_urb(dev->int_urb);
	kfree(dev->int_buf);
	dev->int_urb = NULL;
	dev->int_buf = NULL;
}

/* ------------------------------------------------------------------ */
/* sysfs                                                               */
/* ------------------------------------------------------------------ */

static ssize_t signal_show(struct device *d, struct device_attribute *attr,
			   char *buf)
{
	struct elgato_dev *dev = usb_get_intfdata(to_usb_interface(d));
	struct elgato_signal sig;

	if (!dev)
		return -ENODEV;
	elgato_get_signal(dev, &sig);
	if (!sig.valid)
		return sysfs_emit(buf, "unknown\n");
	if (!sig.width)
		return sysfs_emit(buf, "no signal\n");
	return sysfs_emit(buf, "%ux%u@%u%s audio=%uHz/%uch/%ubit\n",
			  sig.width, sig.height, sig.fps, sig.hdr ? " hdr" : "",
			  sig.audio_rate, sig.audio_channels, sig.audio_bits);
}
static DEVICE_ATTR_RO(signal);

static ssize_t stats_show(struct device *d, struct device_attribute *attr,
			  char *buf)
{
	struct elgato_dev *dev = usb_get_intfdata(to_usb_interface(d));

	if (!dev)
		return -ENODEV;
	return sysfs_emit(buf,
			  "bytes %lld\nframes %d\ndrop_nobuf %d\ndrop_corrupt %d\n"
			  "drop_toobig %d\nresync %d\nurb_errors %d\n",
			  (long long)atomic64_read(&dev->stat_bytes),
			  atomic_read(&dev->stat_frames),
			  atomic_read(&dev->stat_drop_nobuf),
			  atomic_read(&dev->stat_drop_corrupt),
			  atomic_read(&dev->stat_drop_toobig),
			  atomic_read(&dev->stat_resync),
			  atomic_read(&dev->stat_urb_err));
}
static DEVICE_ATTR_RO(stats);

static struct attribute *elgato_attrs[] = {
	&dev_attr_signal.attr,
	&dev_attr_stats.attr,
	NULL
};
ATTRIBUTE_GROUPS(elgato);

/* ------------------------------------------------------------------ */
/* Probe / disconnect / power management                               */
/* ------------------------------------------------------------------ */

static void elgato_free_urbs(struct elgato_dev *dev)
{
	unsigned int i;

	for (i = 0; i < ELGATO_MAX_URBS; i++) {
		struct urb *urb = dev->urbs[i];

		if (!urb)
			continue;
		if (urb->transfer_buffer)
			usb_free_coherent(dev->udev, ELGATO_URB_SIZE,
					  urb->transfer_buffer, urb->transfer_dma);
		usb_free_urb(urb);
		dev->urbs[i] = NULL;
	}
}

static int elgato_alloc_urbs(struct elgato_dev *dev)
{
	unsigned int i;

	for (i = 0; i < dev->num_urbs; i++) {
		struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);
		void *buf;

		if (!urb)
			return -ENOMEM;
		dev->urbs[i] = urb;
		buf = usb_alloc_coherent(dev->udev, ELGATO_URB_SIZE, GFP_KERNEL,
					 &urb->transfer_dma);
		if (!buf)
			return -ENOMEM;
		usb_fill_bulk_urb(urb, dev->udev,
				  usb_rcvbulkpipe(dev->udev, dev->bulk_in_ep),
				  buf, ELGATO_URB_SIZE, elgato_bulk_complete, dev);
		urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
	}
	return 0;
}

/* Final release once the V4L2 node and the ALSA card are both gone. */
static void elgato_release(struct v4l2_device *v4l2_dev)
{
	struct elgato_dev *dev = container_of(v4l2_dev, struct elgato_dev,
					      v4l2_dev);

	elgato_video_free(dev);
	v4l2_device_unregister(&dev->v4l2_dev);
	usb_put_dev(dev->udev);
	kfree(dev);
}

static int elgato_probe(struct usb_interface *intf,
			const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_endpoint_descriptor *ep;
	struct elgato_dev *dev;
	int ret;

	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;
	ret = usb_find_bulk_in_endpoint(intf->cur_altsetting, &ep);
	if (ret) {
		dev_err(&intf->dev, "no bulk IN endpoint\n");
		return ret;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->udev = usb_get_dev(udev);
	dev->intf = intf;
	dev->bulk_in_ep = usb_endpoint_num(ep);
	dev->num_urbs = clamp_t(unsigned int, num_urbs, 2, ELGATO_MAX_URBS);
	mutex_init(&dev->hw_lock);
	mutex_init(&dev->v4l2_lock);
	spin_lock_init(&dev->vlock);
	spin_lock_init(&dev->sig_lock);
	INIT_LIST_HEAD(&dev->buf_list);
	INIT_WORK(&dev->sig_work, elgato_sig_work);
	atomic64_set(&dev->stat_bytes, 0);

	dev->cfg.width = ELGATO_DEFAULT_WIDTH;
	dev->cfg.height = ELGATO_DEFAULT_HEIGHT;
	dev->cfg.kbps = clamp_t(unsigned int, bitrate_kbps, 2000, 140000);
	dev->cfg.gop = clamp_t(unsigned int, gop, 1, 255);

	ret = v4l2_device_register(&intf->dev, &dev->v4l2_dev);
	if (ret)
		goto err_put;

	ret = elgato_alloc_urbs(dev);
	if (ret)
		goto err_v4l2;

	ret = elgato_video_init(dev);
	if (ret)
		goto err_v4l2;

	usb_set_intfdata(intf, dev);
	elgato_status_init(dev);

	ret = elgato_video_register(dev, video_nr);
	if (ret)
		goto err_status;

	/* From here on the memory is owned by the v4l2_device refcount. */
	dev->v4l2_dev.release = elgato_release;

	if (audio) {
		ret = elgato_audio_init(dev);
		if (ret)
			dev_warn(&intf->dev, "audio init failed (%d), video only\n",
				 ret);
	}

	elgato_status_start(dev);

	dev_info(&intf->dev, "%s ready on %s (USB %s)\n", ELGATO_CARD_NAME,
		 video_device_node_name(&dev->vdev),
		 usb_speed_string(udev->speed));
	return 0;

err_status:
	if (dev->status_intf) {
		usb_set_intfdata(dev->status_intf, NULL);
		usb_driver_release_interface(&elgato_usb_driver, dev->status_intf);
	}
	elgato_status_free(dev);
	usb_set_intfdata(intf, NULL);
	elgato_video_free(dev);
err_v4l2:
	elgato_free_urbs(dev);
	v4l2_device_unregister(&dev->v4l2_dev);
err_put:
	usb_put_dev(dev->udev);
	kfree(dev);
	return ret;
}

static void elgato_disconnect(struct usb_interface *intf)
{
	struct elgato_dev *dev = usb_get_intfdata(intf);

	if (!dev)
		return;

	if (intf == dev->status_intf) {
		/* status interface unbound on its own (e.g. via sysfs) */
		usb_kill_urb(dev->int_urb);
		usb_set_intfdata(intf, NULL);
		dev->status_intf = NULL;
		return;
	}

	/* Stop the hardware; later hw_get/hw_put calls become no-ops. */
	mutex_lock(&dev->hw_lock);
	if (dev->hw_users && !dev->suspended)
		elgato_stream_stop(dev);
	dev->disconnected = true;
	dev->hw_users = 0;
	mutex_unlock(&dev->hw_lock);

	usb_set_intfdata(intf, NULL);

	elgato_audio_disconnect(dev);
	elgato_video_unregister(dev);
	v4l2_device_disconnect(&dev->v4l2_dev);

	usb_kill_urb(dev->int_urb);
	cancel_work_sync(&dev->sig_work);
	if (dev->status_intf) {
		struct usb_interface *sintf = dev->status_intf;

		dev->status_intf = NULL;
		usb_set_intfdata(sintf, NULL);
		usb_driver_release_interface(&elgato_usb_driver, sintf);
	}

	elgato_kill_urbs(dev);
	elgato_free_urbs(dev);
	elgato_status_free(dev);

	/* drop the probe reference; frees once all users are gone */
	v4l2_device_put(&dev->v4l2_dev);
}

static int elgato_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct elgato_dev *dev = usb_get_intfdata(intf);

	if (!dev || intf != dev->intf)
		return 0;

	mutex_lock(&dev->hw_lock);
	if (dev->hw_users)
		elgato_stream_stop(dev);
	dev->suspended = true;
	mutex_unlock(&dev->hw_lock);
	usb_kill_urb(dev->int_urb);
	return 0;
}

static int elgato_resume(struct usb_interface *intf)
{
	struct elgato_dev *dev = usb_get_intfdata(intf);
	int ret = 0;

	if (!dev || intf != dev->intf)
		return 0;

	elgato_status_start(dev);
	mutex_lock(&dev->hw_lock);
	dev->suspended = false;
	if (dev->hw_users) {
		ret = elgato_stream_start(dev);
		if (ret)
			dev_err(&intf->dev, "restarting stream after resume failed: %d\n",
				ret);
	}
	mutex_unlock(&dev->hw_lock);
	return 0;
}

static const struct usb_device_id elgato_id_table[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(USB_ELGATO_VID, USB_ELGATO_PID_4K60SP, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, elgato_id_table);

static struct usb_driver elgato_usb_driver = {
	.name = ELGATO_DRIVER_NAME,
	.probe = elgato_probe,
	.disconnect = elgato_disconnect,
	.suspend = elgato_suspend,
	.resume = elgato_resume,
	.reset_resume = elgato_resume,
	.id_table = elgato_id_table,
	.dev_groups = elgato_groups,
	/* keep endpoints alive in disconnect so the stream can be stopped */
	.soft_unbind = 1,
	.supports_autosuspend = 0,
};

module_usb_driver(elgato_usb_driver);

MODULE_AUTHOR("Saddytech");
MODULE_AUTHOR("fearvel");
MODULE_DESCRIPTION("Elgato Game Capture 4K60 S+ (0fd9:0068) H.264 video and HDMI audio capture driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(ELGATO_DRIVER_VERSION);
