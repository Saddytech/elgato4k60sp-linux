// SPDX-License-Identifier: GPL-2.0
/*
 * Elgato Game Capture 4K60 S+ - V4L2 H.264 capture node
 *
 * Copyright (C) 2026 Saddytech
 * Copyright (C) 2026 fearvel
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/ktime.h>

#include <media/v4l2-ioctl.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/videobuf2-vmalloc.h>

#include "elgato_4k60sp.h"

#define ELGATO_MIN_BUFFERS	16
#define ELGATO_MIN_SIZEIMAGE	(2u * 1024 * 1024)
#define ELGATO_MAX_SIZEIMAGE	(32u * 1024 * 1024)
#define ELGATO_DEFAULT_FPS	60

/* Encoder output sizes verified on hardware (the encoder scales). */
static const struct {
	u32 width;
	u32 height;
} elgato_sizes[] = {
	{ 1280,  720 },
	{ 1920, 1080 },
	{ 2560, 1440 },
	{ 3840, 2160 },
};

static u32 elgato_sizeimage(u32 width, u32 height)
{
	return max_t(u32, width * height, ELGATO_MIN_SIZEIMAGE);
}

static u32 elgato_input_fps(struct elgato_dev *dev)
{
	struct elgato_signal sig;

	elgato_get_signal(dev, &sig);
	return sig.fps ? sig.fps : ELGATO_DEFAULT_FPS;
}

/* ------------------------------------------------------------------ */
/* Frame assembly (called from URB completion)                         */
/* ------------------------------------------------------------------ */

void elgato_video_reset_parser(struct elgato_dev *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->vlock, flags);
	dev->vctr_valid = false;
	dev->need_key = true;
	spin_unlock_irqrestore(&dev->vlock, flags);
}

/* vlock held; returns a buffer to complete with ERROR, if any */
static struct elgato_buffer *elgato_abort_frame(struct elgato_dev *dev)
{
	struct elgato_buffer *buf = dev->cur_buf;

	dev->cur_buf = NULL;
	dev->need_key = true;
	if (buf)
		atomic_inc(&dev->stat_drop_corrupt);
	return buf;
}

/* vlock held */
static void elgato_start_frame(struct elgato_dev *dev, u32 size, bool key)
{
	struct elgato_buffer *buf;
	u32 seq = dev->sequence++;

	if (!size || size > ELGATO_MAX_SIZEIMAGE) {
		dev->need_key = true;
		atomic_inc(&dev->stat_drop_corrupt);
		return;
	}
	/* After any loss, P-frames would decode to garbage: wait for an IDR. */
	if (dev->need_key && !key)
		return;

	if (list_empty(&dev->buf_list)) {
		atomic_inc(&dev->stat_drop_nobuf);
		dev->need_key = true;
		return;
	}
	buf = list_first_entry(&dev->buf_list, struct elgato_buffer, list);
	if (vb2_plane_size(&buf->vb.vb2_buf, 0) < size) {
		if (atomic_inc_return(&dev->stat_drop_toobig) <= 3)
			dev_warn(&dev->intf->dev,
				 "frame of %u bytes exceeds buffer size %lu\n",
				 size, vb2_plane_size(&buf->vb.vb2_buf, 0));
		dev->need_key = true;
		return;
	}
	list_del(&buf->list);

	buf->vb.sequence = seq;
	buf->vb.field = V4L2_FIELD_NONE;
	buf->vb.flags &= ~(V4L2_BUF_FLAG_KEYFRAME | V4L2_BUF_FLAG_PFRAME |
			   V4L2_BUF_FLAG_BFRAME);
	buf->vb.flags |= key ? V4L2_BUF_FLAG_KEYFRAME : V4L2_BUF_FLAG_PFRAME;
	buf->vb.vb2_buf.timestamp = ktime_get_ns();

	dev->cur_buf = buf;
	dev->cur_size = size;
	dev->cur_pos = 0;
	dev->need_key = false;
}

void elgato_video_block(struct elgato_dev *dev, u8 counter,
			const u8 *payload, u32 len)
{
	struct elgato_buffer *err_buf = NULL, *done_buf = NULL;
	unsigned long flags;
	u32 n;

	spin_lock_irqsave(&dev->vlock, flags);
	if (!dev->video_on)
		goto out;

	if (counter == 0) {
		/* first block of a frame: 21-byte frame header */
		if (dev->cur_buf)
			err_buf = elgato_abort_frame(dev);
		if (len < ELGATO_FRAME_HDR ||
		    get_unaligned_le64(&payload[1]) != get_unaligned_le64(&payload[9])) {
			dev->need_key = true;
			dev->vctr_valid = false;
			goto out;
		}
		elgato_start_frame(dev, get_unaligned_le32(&payload[17]),
				   payload[0] & ELGATO_FRAME_FLAG_KEY);
		payload += ELGATO_FRAME_HDR;
		len -= ELGATO_FRAME_HDR;
	} else if (!dev->vctr_valid || counter != dev->vctr_next) {
		/* lost at least one block */
		err_buf = elgato_abort_frame(dev);
		dev->vctr_valid = false;
		goto out;
	}
	dev->vctr_next = counter == 255 ? 1 : counter + 1;
	dev->vctr_valid = true;

	if (!dev->cur_buf)
		goto out;

	n = min(len, dev->cur_size - dev->cur_pos);
	memcpy((u8 *)vb2_plane_vaddr(&dev->cur_buf->vb.vb2_buf, 0) + dev->cur_pos,
	       payload, n);
	dev->cur_pos += n;
	if (dev->cur_pos == dev->cur_size) {
		done_buf = dev->cur_buf;
		dev->cur_buf = NULL;
		vb2_set_plane_payload(&done_buf->vb.vb2_buf, 0, dev->cur_size);
	}
out:
	spin_unlock_irqrestore(&dev->vlock, flags);

	if (err_buf) {
		vb2_set_plane_payload(&err_buf->vb.vb2_buf, 0, 0);
		vb2_buffer_done(&err_buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	if (done_buf) {
		atomic_inc(&dev->stat_frames);
		vb2_buffer_done(&done_buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
	}
}

void elgato_video_signal_changed(struct elgato_dev *dev, bool fmt_changed)
{
	static const struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};
	struct elgato_signal sig;

	elgato_get_signal(dev, &sig);
	v4l2_ctrl_s_ctrl(dev->ctrl_power_present, sig.width ? 1 : 0);
	if (fmt_changed && video_is_registered(&dev->vdev))
		v4l2_event_queue(&dev->vdev, &ev);
}

/* ------------------------------------------------------------------ */
/* ioctls                                                              */
/* ------------------------------------------------------------------ */

static int elgato_querycap(struct file *file, void *priv,
			   struct v4l2_capability *cap)
{
	struct elgato_dev *dev = video_drvdata(file);

	strscpy(cap->driver, ELGATO_DRIVER_NAME, sizeof(cap->driver));
	strscpy(cap->card, ELGATO_CARD_NAME, sizeof(cap->card));
	usb_make_path(dev->udev, cap->bus_info, sizeof(cap->bus_info));
	return 0;
}

static int elgato_enum_fmt(struct file *file, void *priv,
			   struct v4l2_fmtdesc *f)
{
	if (f->index != 0)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264;
	return 0;
}

static void elgato_fill_pixfmt(struct v4l2_pix_format *pix)
{
	unsigned int i, best = 1;
	u32 best_diff = U32_MAX, min_size;

	for (i = 0; i < ARRAY_SIZE(elgato_sizes); i++) {
		u32 diff = abs((int)elgato_sizes[i].width - (int)pix->width) +
			   abs((int)elgato_sizes[i].height - (int)pix->height);

		if (diff < best_diff) {
			best_diff = diff;
			best = i;
		}
	}

	pix->width = elgato_sizes[best].width;
	pix->height = elgato_sizes[best].height;
	pix->pixelformat = V4L2_PIX_FMT_H264;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = 0;
	min_size = elgato_sizeimage(pix->width, pix->height);
	pix->sizeimage = clamp_t(u32, pix->sizeimage, min_size,
				 ELGATO_MAX_SIZEIMAGE);
	pix->colorspace = V4L2_COLORSPACE_REC709;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	pix->flags = 0;
	pix->priv = 0;
}

static int elgato_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct elgato_dev *dev = video_drvdata(file);

	f->fmt.pix = dev->pixfmt;
	return 0;
}

static int elgato_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	elgato_fill_pixfmt(&f->fmt.pix);
	return 0;
}

static int elgato_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct elgato_dev *dev = video_drvdata(file);

	if (vb2_is_busy(&dev->vb2_q))
		return -EBUSY;
	elgato_fill_pixfmt(&f->fmt.pix);
	dev->pixfmt = f->fmt.pix;

	mutex_lock(&dev->hw_lock);
	dev->cfg.width = dev->pixfmt.width;
	dev->cfg.height = dev->pixfmt.height;
	mutex_unlock(&dev->hw_lock);
	return 0;
}

static int elgato_enum_framesizes(struct file *file, void *priv,
				  struct v4l2_frmsizeenum *fsize)
{
	if (fsize->pixel_format != V4L2_PIX_FMT_H264 ||
	    fsize->index >= ARRAY_SIZE(elgato_sizes))
		return -EINVAL;
	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = elgato_sizes[fsize->index].width;
	fsize->discrete.height = elgato_sizes[fsize->index].height;
	return 0;
}

static int elgato_enum_frameintervals(struct file *file, void *priv,
				      struct v4l2_frmivalenum *fival)
{
	struct elgato_dev *dev = video_drvdata(file);
	unsigned int i;

	if (fival->index != 0 || fival->pixel_format != V4L2_PIX_FMT_H264)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(elgato_sizes); i++)
		if (elgato_sizes[i].width == fival->width &&
		    elgato_sizes[i].height == fival->height)
			break;
	if (i == ARRAY_SIZE(elgato_sizes))
		return -EINVAL;

	/* the encoder runs at the HDMI input rate */
	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fival->discrete.numerator = 1;
	fival->discrete.denominator = elgato_input_fps(dev);
	return 0;
}

static int elgato_enum_input(struct file *file, void *priv,
			     struct v4l2_input *inp)
{
	struct elgato_dev *dev = video_drvdata(file);
	struct elgato_signal sig;

	if (inp->index != 0)
		return -EINVAL;
	elgato_get_signal(dev, &sig);
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	strscpy(inp->name, "HDMI", sizeof(inp->name));
	if (sig.valid && !sig.width)
		inp->status = V4L2_IN_ST_NO_SIGNAL;
	return 0;
}

static int elgato_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int elgato_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int elgato_g_parm(struct file *file, void *priv,
			 struct v4l2_streamparm *parm)
{
	struct elgato_dev *dev = video_drvdata(file);

	if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	memset(&parm->parm.capture, 0, sizeof(parm->parm.capture));
	parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	parm->parm.capture.timeperframe.numerator = 1;
	parm->parm.capture.timeperframe.denominator = elgato_input_fps(dev);
	parm->parm.capture.readbuffers = ELGATO_MIN_BUFFERS;
	return 0;
}

/* The frame rate follows the source; report what will be delivered. */
static int elgato_s_parm(struct file *file, void *priv,
			 struct v4l2_streamparm *parm)
{
	return elgato_g_parm(file, priv, parm);
}

static int elgato_subscribe_event(struct v4l2_fh *fh,
				  const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	default:
		return v4l2_ctrl_subscribe_event(fh, sub);
	}
}

static int elgato_log_status(struct file *file, void *priv)
{
	struct elgato_dev *dev = video_drvdata(file);
	struct elgato_signal sig;

	elgato_get_signal(dev, &sig);
	v4l2_info(&dev->v4l2_dev, "input: %ux%u@%u (%s)\n", sig.width,
		  sig.height, sig.fps, sig.valid ? "reported" : "unknown");
	v4l2_info(&dev->v4l2_dev,
		  "frames %d drop: nobuf %d corrupt %d toobig %d, resync %d, urb errors %d\n",
		  atomic_read(&dev->stat_frames),
		  atomic_read(&dev->stat_drop_nobuf),
		  atomic_read(&dev->stat_drop_corrupt),
		  atomic_read(&dev->stat_drop_toobig),
		  atomic_read(&dev->stat_resync),
		  atomic_read(&dev->stat_urb_err));
	return v4l2_ctrl_log_status(file, priv);
}

static const struct v4l2_ioctl_ops elgato_ioctl_ops = {
	.vidioc_querycap = elgato_querycap,
	.vidioc_enum_fmt_vid_cap = elgato_enum_fmt,
	.vidioc_g_fmt_vid_cap = elgato_g_fmt,
	.vidioc_try_fmt_vid_cap = elgato_try_fmt,
	.vidioc_s_fmt_vid_cap = elgato_s_fmt,
	.vidioc_enum_framesizes = elgato_enum_framesizes,
	.vidioc_enum_frameintervals = elgato_enum_frameintervals,
	.vidioc_enum_input = elgato_enum_input,
	.vidioc_g_input = elgato_g_input,
	.vidioc_s_input = elgato_s_input,
	.vidioc_g_parm = elgato_g_parm,
	.vidioc_s_parm = elgato_s_parm,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_log_status = elgato_log_status,
	.vidioc_subscribe_event = elgato_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* ------------------------------------------------------------------ */
/* Controls                                                            */
/* ------------------------------------------------------------------ */

static int elgato_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct elgato_dev *dev = container_of(ctrl->handler, struct elgato_dev,
					      ctrl_handler);

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE:
		mutex_lock(&dev->hw_lock);
		dev->cfg.kbps = ctrl->val / 1000;
		mutex_unlock(&dev->hw_lock);
		break;
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE:
		mutex_lock(&dev->hw_lock);
		dev->cfg.gop = ctrl->val;
		mutex_unlock(&dev->hw_lock);
		break;
	default:
		break;
	}
	return 0;
}

static const struct v4l2_ctrl_ops elgato_ctrl_ops = {
	.s_ctrl = elgato_s_ctrl,
};

/* ------------------------------------------------------------------ */
/* videobuf2                                                           */
/* ------------------------------------------------------------------ */

static int elgato_queue_setup(struct vb2_queue *q, unsigned int *num_buffers,
			      unsigned int *num_planes, unsigned int sizes[],
			      struct device *alloc_devs[])
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);

	if (*num_planes)
		return (*num_planes != 1 || sizes[0] < dev->pixfmt.sizeimage) ?
			-EINVAL : 0;

	/*
	 * Frame sizes vary from a few hundred bytes to ~1 MiB and apps such
	 * as OBS request only a handful of buffers; keep enough queued that
	 * a short userspace stall doesn't force a drop to the next IDR.
	 */
	if (*num_buffers < ELGATO_MIN_BUFFERS)
		*num_buffers = ELGATO_MIN_BUFFERS;
	*num_planes = 1;
	sizes[0] = dev->pixfmt.sizeimage;
	return 0;
}

static int elgato_buf_prepare(struct vb2_buffer *vb)
{
	struct elgato_dev *dev = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < dev->pixfmt.sizeimage)
		return -EINVAL;
	return 0;
}

static void elgato_buf_queue(struct vb2_buffer *vb)
{
	struct elgato_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct elgato_buffer *buf =
		container_of(to_vb2_v4l2_buffer(vb), struct elgato_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->vlock, flags);
	list_add_tail(&buf->list, &dev->buf_list);
	spin_unlock_irqrestore(&dev->vlock, flags);
}

static void elgato_return_buffers(struct elgato_dev *dev,
				  enum vb2_buffer_state state)
{
	struct elgato_buffer *buf, *tmp;
	unsigned long flags;
	LIST_HEAD(list);

	spin_lock_irqsave(&dev->vlock, flags);
	dev->video_on = false;
	if (dev->cur_buf) {
		list_add_tail(&dev->cur_buf->list, &list);
		dev->cur_buf = NULL;
	}
	list_splice_tail_init(&dev->buf_list, &list);
	spin_unlock_irqrestore(&dev->vlock, flags);

	list_for_each_entry_safe(buf, tmp, &list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int elgato_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->vlock, flags);
	dev->sequence = 0;
	dev->cur_buf = NULL;
	dev->need_key = true;
	dev->vctr_valid = false;
	dev->video_on = true;
	spin_unlock_irqrestore(&dev->vlock, flags);

	v4l2_ctrl_grab(dev->ctrl_bitrate, true);
	v4l2_ctrl_grab(dev->ctrl_gop, true);

	ret = elgato_hw_get(dev, ELGATO_USER_VIDEO);
	if (ret) {
		v4l2_ctrl_grab(dev->ctrl_bitrate, false);
		v4l2_ctrl_grab(dev->ctrl_gop, false);
		/* vb2 requires QUEUED state when start_streaming fails */
		elgato_return_buffers(dev, VB2_BUF_STATE_QUEUED);
	}
	return ret;
}

static void elgato_stop_streaming(struct vb2_queue *q)
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);

	elgato_return_buffers(dev, VB2_BUF_STATE_ERROR);
	elgato_hw_put(dev, ELGATO_USER_VIDEO);
	v4l2_ctrl_grab(dev->ctrl_bitrate, false);
	v4l2_ctrl_grab(dev->ctrl_gop, false);
}

static const struct vb2_ops elgato_vb2_ops = {
	.queue_setup = elgato_queue_setup,
	.buf_prepare = elgato_buf_prepare,
	.buf_queue = elgato_buf_queue,
	.start_streaming = elgato_start_streaming,
	.stop_streaming = elgato_stop_streaming,
#ifdef ELGATO_HAVE_VB2_WAIT_PREPARE
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
#endif
};

static const struct v4l2_file_operations elgato_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* ------------------------------------------------------------------ */
/* Setup / teardown                                                    */
/* ------------------------------------------------------------------ */

int elgato_video_init(struct elgato_dev *dev)
{
	struct v4l2_ctrl_handler *hdl = &dev->ctrl_handler;
	struct vb2_queue *q = &dev->vb2_q;
	int ret;

	dev->pixfmt.width = dev->cfg.width;
	dev->pixfmt.height = dev->cfg.height;
	dev->pixfmt.sizeimage = 0;
	elgato_fill_pixfmt(&dev->pixfmt);

	v4l2_ctrl_handler_init(hdl, 3);
	dev->ctrl_bitrate = v4l2_ctrl_new_std(hdl, &elgato_ctrl_ops,
					      V4L2_CID_MPEG_VIDEO_BITRATE,
					      2000000, 140000000, 1000,
					      dev->cfg.kbps * 1000);
	dev->ctrl_gop = v4l2_ctrl_new_std(hdl, &elgato_ctrl_ops,
					  V4L2_CID_MPEG_VIDEO_GOP_SIZE,
					  1, 255, 1, dev->cfg.gop);
	dev->ctrl_power_present = v4l2_ctrl_new_std(hdl, &elgato_ctrl_ops,
						    V4L2_CID_DV_RX_POWER_PRESENT,
						    0, 1, 0, 0);
	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}
	dev->v4l2_dev.ctrl_handler = hdl;

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_USERPTR | VB2_DMABUF | VB2_READ;
	q->drv_priv = dev;
	q->buf_struct_size = sizeof(struct elgato_buffer);
	q->ops = &elgato_vb2_ops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &dev->v4l2_lock;
#ifdef ELGATO_HAVE_MIN_QUEUED_BUFFERS
	q->min_queued_buffers = 2;
#else
	q->min_buffers_needed = 2;
#endif
	ret = vb2_queue_init(q);
	if (ret) {
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	strscpy(dev->vdev.name, ELGATO_CARD_NAME, sizeof(dev->vdev.name));
	dev->vdev.v4l2_dev = &dev->v4l2_dev;
	dev->vdev.fops = &elgato_fops;
	dev->vdev.ioctl_ops = &elgato_ioctl_ops;
	dev->vdev.queue = q;
	dev->vdev.lock = &dev->v4l2_lock;
	dev->vdev.release = video_device_release_empty;
	dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
				V4L2_CAP_READWRITE;
	video_set_drvdata(&dev->vdev, dev);
	return 0;
}

int elgato_video_register(struct elgato_dev *dev, int nr)
{
	return video_register_device(&dev->vdev, VFL_TYPE_VIDEO, nr);
}

void elgato_video_unregister(struct elgato_dev *dev)
{
	/* stops streaming (and thus our hw reference) if still active */
	vb2_video_unregister_device(&dev->vdev);
}

void elgato_video_free(struct elgato_dev *dev)
{
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
}
