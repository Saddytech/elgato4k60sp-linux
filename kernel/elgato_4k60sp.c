// SPDX-License-Identifier: GPL-2.0
/*
 * Elgato Game Capture 4K60 S+ (0fd9:0068) - Unofficial Linux V4L2 driver
 *
 * Exposes a V4L2 capture node that outputs encoded H.264 (V4L2_PIX_FMT_H264).
 * Fixed mode: 1920x1080 @ 60fps (matches the currently validated device config).
 *
 * USB bulk stream uses vendor-specific 1024-byte blocks with a 7-byte header:
 *     [0:3] ff fe fd
 *     [3]   counter (0 at frame start)
 *     [4]   type (0xC1 video, 0xC3 audio)
 *     [5:7] payload_len (u16 LE)
 *     [7:]  payload bytes (payload_len), then padding
 *   For video counter==0 blocks, payload begins with:
 *     [0]      1-byte prefix (often 0x00)
 *     [1:21]   frame header: ts1(8) + ts2(8) + frame_size(4)
 *     [21:]    H.264 bytes for the frame
 *
 * This driver reconstructs full frames using frame_size and delivers one frame
 * per V4L2 buffer.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/unaligned.h>
#include <linux/atomic.h>

#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-fh.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define DRIVER_NAME "elgato_4k60sp"
#define DRIVER_VERSION "0.2.0"

#define USB_ELGATO_VID 0x0fd9
#define USB_ELGATO_PID 0x0068

#define ELGATO_WIDTH 1920
#define ELGATO_HEIGHT 1080
#define ELGATO_FPS 60

#define ELGATO_BULK_URB_SIZE 2048u
#define ELGATO_BLOCK_SIZE 1024u
#define ELGATO_HDR_SIZE 7u
#define ELGATO_MAGIC0 0xff
#define ELGATO_MAGIC1 0xfe
#define ELGATO_MAGIC2 0xfd
#define ELGATO_MAX_PAYLOAD (ELGATO_BLOCK_SIZE - ELGATO_HDR_SIZE)

#define ELGATO_STREAM_VIDEO 0xC1

#define ELGATO_FRAME_PREFIX 1u
#define ELGATO_FRAME_HDR 20u
#define ELGATO_FRAME_OVERHEAD (ELGATO_FRAME_PREFIX + ELGATO_FRAME_HDR)

#define ELGATO_NUM_URBS 8

#define ELGATO_DEFAULT_SIZEIMAGE (4u * 1024u * 1024u)
#define ELGATO_MIN_SIZEIMAGE (256u * 1024u)
#define ELGATO_MAX_SIZEIMAGE (16u * 1024u * 1024u)

#define ELGATO_REQ_OUT 0x41
#define ELGATO_REQ_IN  0xC1

struct elgato_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct elgato_dev {
	struct usb_device *udev;
	struct usb_interface *intf;

	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue vb2_q;
	struct mutex v4l2_lock;
	struct v4l2_pix_format pixfmt;
	u32 sequence;

	spinlock_t buf_lock;
	struct list_head buf_list;

	bool streaming;
	bool dropping;
	struct elgato_buffer *cur_buf;
	u8 *cur_ptr;
	size_t cur_cap;
	u32 cur_expected;
	u32 cur_pos;
	u32 remaining;

	u8 bulk_in_ep;
	struct urb *urbs[ELGATO_NUM_URBS];
	u8 *urb_buf[ELGATO_NUM_URBS];
	dma_addr_t urb_dma[ELGATO_NUM_URBS];

	u64 bytes;
	u64 frames;

	atomic_t dbg_urb;
	atomic_t dbg_block;
	atomic_t dbg_frame_start;
	atomic_t dbg_frame_done;
	atomic_t dbg_drop_nobuf;
};

/*
 * DMA-safe control transfer helpers.
 *
 * usb_control_msg() DMAs directly from the provided buffer.
 * Stack and static-const memory is NOT DMA-safe on all platforms.
 * These wrappers kmalloc a temporary buffer for every transfer.
 */
static int elgato_ctrl_read(struct elgato_dev *dev, u8 req, u16 value, u16 len)
{
	u8 *buf;
	int ret;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = usb_control_msg(dev->udev, usb_rcvctrlpipe(dev->udev, 0),
			      req, ELGATO_REQ_IN, value, 0, buf, len, 2000);
	kfree(buf);
	return (ret < 0) ? ret : 0;
}

static int elgato_ctrl_write(struct elgato_dev *dev, u8 req, u16 value,
			     const void *data, u16 len)
{
	u8 *buf;
	int ret;

	buf = kmemdup(data, len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
			      req, ELGATO_REQ_OUT, value, 0, buf, len, 2000);
	kfree(buf);
	return (ret < 0) ? ret : 0;
}

static int elgato_ctrl(struct elgato_dev *dev, bool read,
		       u8 req, u16 value, const void *data, u16 len,
		       const char *tag, bool fatal)
{
	int ret = 0;
	int attempt;

	for (attempt = 0; attempt < 10; attempt++) {
		if (read)
			ret = elgato_ctrl_read(dev, req, value, len);
		else
			ret = elgato_ctrl_write(dev, req, value, data, len);
		if (ret == 0)
			return 0;
		if (ret != -EAGAIN)
			break;
		usleep_range(5000, 8000);
	}

	if (ret && fatal)
		dev_err(&dev->intf->dev, "%s failed: %d\n", tag, ret);
	else if (ret)
		dev_warn(&dev->intf->dev, "%s failed (ignored): %d\n", tag, ret);

	return fatal ? ret : 0;
}

/*
 * Hardware init - mirrors live_preview.py exactly.
 *
 * Key difference from previous broken versions:
 * - All buffers are DMA-safe (kmalloc'd inside helpers)
 * - NO usb_set_interface() call (kernel already configured the interface
 *   at probe; calling it again corrupts xHCI endpoint state -> EPROTO)
 * - NO usb_clear_halt() (not done in userspace, not needed)
 * - NO usb_disable_lpm() / usb_autopm_*() (not done in userspace)
 */
static int elgato_hw_enable(struct elgato_dev *dev)
{
	int ret;
	static const u8 z4[4] = { 0, 0, 0, 0 };
	static const u8 b8[4] = { 0x80, 0x80, 0x80, 0x80 };
	static const u8 b4[1] = { 0x00 };
	static const u8 cmd38[1] = { 0x00 };
	static const u8 fmt[3] = { 0x01, 0x00, 0x02 };
	static const u8 vol[4] = { 0xB0, 0x00, 0x00, 0x00 };
	static const u8 p8002[3] = { 0x01, 0x00, 0x06 };
	static const u8 enable[4] = { 0x01, 0x00, 0x00, 0x00 };
	static const u8 video_cfg[26] = {
		0x00, 0xF7, 0xA6, 0x00, 0x00, 0x01, 0x0F, 0x00,
		0x00, 0x00, 0x03, 0x00, 0x29, 0x00, 0x08,
		0x80, 0x07, 0x00, 0x00, 0x38, 0x04, 0x00, 0x00,
		0x01, 0x70, 0x17
	};

	/* Static const arrays are safe here: they're only read by kmemdup
	 * inside elgato_ctrl_write, never passed directly to USB DMA. */

	(void)elgato_ctrl(dev, true,  0x30, 0x0040, NULL, 8, "read 0x0040", false);
	(void)elgato_ctrl(dev, true,  0x30, 0x0090, NULL, 4, "read 0x0090", false);
	(void)elgato_ctrl(dev, true,  0x30, 0x00A0, NULL, 4, "read 0x00A0", false);

	ret = elgato_ctrl(dev, false, 0x31, 0x0084, z4, sizeof(z4), "write 0x0084", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x31, 0x00B8, b8, sizeof(b8), "write 0x00B8", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x31, 0x00B4, b4, sizeof(b4), "write 0x00B4", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x38, 0x0000, cmd38, sizeof(cmd38), "cmd 0x38", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x3E, 0x0300, fmt, sizeof(fmt), "prop 0x0300", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x31, 0x0088, vol, sizeof(vol), "write 0x0088", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x31, 0x0050, video_cfg, sizeof(video_cfg), "write 0x0050", true);
	if (ret) return ret;
	ret = elgato_ctrl(dev, false, 0x31, 0x0080, enable, sizeof(enable), "write 0x0080", true);
	if (ret) return ret;

	/* Non-fatal (matches userspace try/except) */
	(void)elgato_ctrl(dev, false, 0x3E, 0x8002, p8002, sizeof(p8002), "prop 0x8002", false);

	return 0;
}

static void elgato_hw_disable(struct elgato_dev *dev)
{
	static const u8 disable[4] = { 0, 0, 0, 0 };
	(void)elgato_ctrl_write(dev, 0x31, 0x0080, disable, sizeof(disable));
}

/* ---- V4L2 ioctls ---- */

static int elgato_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	struct elgato_dev *dev = video_drvdata(file);
	strscpy(cap->driver, DRIVER_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Elgato 4K60 S+ (H.264)", sizeof(cap->card));
	usb_make_path(dev->udev, cap->bus_info, sizeof(cap->bus_info));
	cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;
	return 0;
}

static int elgato_enum_fmt_vid_cap(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index != 0)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264;
	strscpy(f->description, "H.264", sizeof(f->description));
	return 0;
}

static void elgato_fill_pixfmt(struct v4l2_pix_format *pix)
{
	pix->pixelformat = V4L2_PIX_FMT_H264;
	pix->width = ELGATO_WIDTH;
	pix->height = ELGATO_HEIGHT;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = 0;
	if (pix->sizeimage == 0)
		pix->sizeimage = ELGATO_DEFAULT_SIZEIMAGE;
	pix->sizeimage = clamp_t(u32, pix->sizeimage, ELGATO_MIN_SIZEIMAGE, ELGATO_MAX_SIZEIMAGE);
	pix->colorspace = V4L2_COLORSPACE_REC709;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static int elgato_g_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct elgato_dev *dev = video_drvdata(file);
	f->fmt.pix = dev->pixfmt;
	return 0;
}

static int elgato_try_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	elgato_fill_pixfmt(&f->fmt.pix);
	return 0;
}

static int elgato_s_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct elgato_dev *dev = video_drvdata(file);
	if (vb2_is_busy(&dev->vb2_q))
		return -EBUSY;
	elgato_fill_pixfmt(&f->fmt.pix);
	dev->pixfmt = f->fmt.pix;
	return 0;
}

static int elgato_enum_input(struct file *file, void *priv, struct v4l2_input *inp)
{
	if (inp->index != 0)
		return -EINVAL;
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	inp->std = 0;
	strscpy(inp->name, "HDMI", sizeof(inp->name));
	return 0;
}

static int elgato_g_input(struct file *file, void *priv, unsigned int *i) { *i = 0; return 0; }
static int elgato_s_input(struct file *file, void *priv, unsigned int i) { return i ? -EINVAL : 0; }

static int elgato_g_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
	if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	memset(&parm->parm.capture, 0, sizeof(parm->parm.capture));
	parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	parm->parm.capture.timeperframe.numerator = 1;
	parm->parm.capture.timeperframe.denominator = ELGATO_FPS;
	return 0;
}

static int elgato_s_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
	return elgato_g_parm(file, priv, parm);
}

static const struct v4l2_ioctl_ops elgato_ioctl_ops = {
	.vidioc_querycap = elgato_querycap,
	.vidioc_enum_fmt_vid_cap = elgato_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = elgato_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = elgato_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = elgato_s_fmt_vid_cap,
	.vidioc_enum_input = elgato_enum_input,
	.vidioc_g_input = elgato_g_input,
	.vidioc_s_input = elgato_s_input,
	.vidioc_g_parm = elgato_g_parm,
	.vidioc_s_parm = elgato_s_parm,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
};

/* ---- VB2 ---- */

static int elgato_queue_setup(struct vb2_queue *q, unsigned int *num_buffers,
			      unsigned int *num_planes, unsigned int sizes[],
			      struct device *alloc_devs[])
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);

	/*
	 * The device delivers a burst of small P-frames (147-263 bytes each)
	 * immediately after an IDR at stream start, consuming buffers faster
	 * than userspace can re-queue them.  Keep at least 16 buffers so
	 * apps like OBS don't starve.
	 */
	if (*num_buffers < 16)
		*num_buffers = 16;

	if (*num_planes != 0) {
		/* Reusing an existing format — validate only. */
		if (*num_planes != 1 || sizes[0] < dev->pixfmt.sizeimage)
			return -EINVAL;
		return 0;
	}

	*num_planes = 1;
	sizes[0] = dev->pixfmt.sizeimage;
	return 0;
}

static int elgato_buf_prepare(struct vb2_buffer *vb)
{
	struct elgato_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	if (vb2_plane_size(vb, 0) < dev->pixfmt.sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, dev->pixfmt.sizeimage);
	return 0;
}

static void elgato_buf_queue(struct vb2_buffer *vb)
{
	struct elgato_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct elgato_buffer *buf = container_of(vbuf, struct elgato_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->buf_lock, flags);
	list_add_tail(&buf->list, &dev->buf_list);
	spin_unlock_irqrestore(&dev->buf_lock, flags);
}

static void elgato_return_all_buffers(struct elgato_dev *dev, enum vb2_buffer_state state)
{
	unsigned long flags;
	struct elgato_buffer *buf, *tmp;

	spin_lock_irqsave(&dev->buf_lock, flags);
	if (dev->cur_buf) {
		buf = dev->cur_buf;
		dev->cur_buf = NULL;
		spin_unlock_irqrestore(&dev->buf_lock, flags);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
		spin_lock_irqsave(&dev->buf_lock, flags);
	}
	list_for_each_entry_safe(buf, tmp, &dev->buf_list, list) {
		list_del(&buf->list);
		spin_unlock_irqrestore(&dev->buf_lock, flags);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
		spin_lock_irqsave(&dev->buf_lock, flags);
	}
	spin_unlock_irqrestore(&dev->buf_lock, flags);
}

/* ---- Frame assembly ---- */

static void elgato_frame_done(struct elgato_dev *dev, struct elgato_buffer *buf, u32 payload_len)
{
	int n;
	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	buf->vb.field = V4L2_FIELD_NONE;
	vb2_set_plane_payload(&buf->vb.vb2_buf, 0, payload_len);
	vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
	n = atomic_inc_return(&dev->dbg_frame_done);
	if (n <= 5)
		dev_info(&dev->intf->dev, "frame done #%d: %u bytes\n", n, payload_len);
}

static void elgato_push_bytes(struct elgato_dev *dev, const u8 *data, u32 len)
{
	unsigned long flags;
	struct elgato_buffer *done = NULL;
	u32 expected = 0, to_copy;

	spin_lock_irqsave(&dev->buf_lock, flags);
	if (!dev->streaming || dev->dropping || !dev->cur_buf || dev->remaining == 0) {
		spin_unlock_irqrestore(&dev->buf_lock, flags);
		return;
	}
	to_copy = min(len, dev->remaining);
	memcpy(dev->cur_ptr + dev->cur_pos, data, to_copy);
	dev->cur_pos += to_copy;
	dev->remaining -= to_copy;
	if (dev->remaining == 0) {
		done = dev->cur_buf;
		dev->cur_buf = NULL;
		expected = dev->cur_expected;
		dev->frames++;
	}
	spin_unlock_irqrestore(&dev->buf_lock, flags);
	if (done)
		elgato_frame_done(dev, done, expected);
}

static void elgato_start_frame(struct elgato_dev *dev, u32 frame_size, const u8 *data, u32 len)
{
	unsigned long flags;
	struct elgato_buffer *drop_old = NULL, *bad = NULL, *done = NULL;
	u32 expected = frame_size, to_copy;

	spin_lock_irqsave(&dev->buf_lock, flags);

	if (dev->cur_buf && dev->remaining > 0) {
		drop_old = dev->cur_buf;
		dev->cur_buf = NULL;
	}

	dev->dropping = false;
	dev->cur_expected = frame_size;
	dev->remaining = frame_size;
	dev->cur_pos = 0;
	dev->cur_ptr = NULL;
	dev->cur_cap = 0;

	if (list_empty(&dev->buf_list)) {
		if (atomic_inc_return(&dev->dbg_drop_nobuf) <= 5)
			dev_warn(&dev->intf->dev, "no buffers for frame (size=%u)\n", frame_size);
		dev->dropping = true;
		goto unlock;
	}

	dev->cur_buf = list_first_entry(&dev->buf_list, struct elgato_buffer, list);
	list_del(&dev->cur_buf->list);
	dev->cur_ptr = vb2_plane_vaddr(&dev->cur_buf->vb.vb2_buf, 0);
	dev->cur_cap = vb2_plane_size(&dev->cur_buf->vb.vb2_buf, 0);
	dev->cur_buf->vb.sequence = dev->sequence++;
	dev->cur_buf->vb.field = V4L2_FIELD_NONE;

	if (!dev->cur_ptr || dev->cur_cap < frame_size) {
		bad = dev->cur_buf;
		dev->cur_buf = NULL;
		dev->dropping = true;
		goto unlock;
	}

	to_copy = min(len, dev->remaining);
	memcpy(dev->cur_ptr, data, to_copy);
	dev->cur_pos = to_copy;
	dev->remaining -= to_copy;
	if (dev->remaining == 0) {
		done = dev->cur_buf;
		dev->cur_buf = NULL;
		dev->frames++;
	}

unlock:
	spin_unlock_irqrestore(&dev->buf_lock, flags);
	if (drop_old)
		vb2_buffer_done(&drop_old->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	if (bad)
		vb2_buffer_done(&bad->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	if (done)
		elgato_frame_done(dev, done, expected);
}

/* ---- Block parser ---- */

static void elgato_parse_block(struct elgato_dev *dev, const u8 *blk)
{
	u8 counter, stype;
	u16 plen;
	const u8 *payload;
	u64 ts1, ts2;
	u32 frame_size;
	int n;

	if (blk[0] != ELGATO_MAGIC0 || blk[1] != ELGATO_MAGIC1 || blk[2] != ELGATO_MAGIC2)
		return;

	counter = blk[3];
	stype = blk[4];
	if (stype != ELGATO_STREAM_VIDEO)
		return;

	plen = get_unaligned_le16(&blk[5]);
	if (plen < 1 || plen > ELGATO_MAX_PAYLOAD)
		return;

	payload = &blk[ELGATO_HDR_SIZE];
	n = atomic_inc_return(&dev->dbg_block);
	if (n <= 5)
		dev_info(&dev->intf->dev, "block: ctr=%u plen=%u type=0x%02x\n",
			 counter, plen, stype);

	if (counter == 0 && plen >= ELGATO_FRAME_OVERHEAD) {
		ts1 = get_unaligned_le64(&payload[1]);
		ts2 = get_unaligned_le64(&payload[9]);
		if (ts1 == ts2) {
			frame_size = get_unaligned_le32(&payload[17]);
			if (frame_size == 0 || frame_size > ELGATO_MAX_SIZEIMAGE)
				return;
			n = atomic_inc_return(&dev->dbg_frame_start);
			if (n <= 5)
				dev_info(&dev->intf->dev, "frame start #%d: size=%u\n",
					 n, frame_size);
			elgato_start_frame(dev, frame_size,
					   &payload[ELGATO_FRAME_OVERHEAD],
					   plen - ELGATO_FRAME_OVERHEAD);
			return;
		}
	}

	elgato_push_bytes(dev, payload, plen);
}

/* ---- URB completion ---- */

static void elgato_bulk_complete(struct urb *urb)
{
	struct elgato_dev *dev = urb->context;
	int ret;
	u32 off;
	u8 *buf;
	u32 len;
	int n;

	if (!READ_ONCE(dev->streaming))
		return;

	switch (urb->status) {
	case 0:
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		return;
	default:
		n = atomic_inc_return(&dev->dbg_urb);
		if (n <= 20)
			dev_warn(&dev->intf->dev, "urb error status=%d len=%u\n",
				 urb->status, urb->actual_length);
		goto resubmit;
	}

	buf = urb->transfer_buffer;
	len = urb->actual_length;
	dev->bytes += len;

	n = atomic_inc_return(&dev->dbg_urb);
	if (n <= 5 && len >= 8)
		dev_info(&dev->intf->dev, "urb#%d OK len=%u first8=%*ph\n",
			 n, len, min_t(u32, 8, len), buf);

	for (off = 0; off + ELGATO_BLOCK_SIZE <= len; off += ELGATO_BLOCK_SIZE)
		elgato_parse_block(dev, buf + off);

resubmit:
	if (!READ_ONCE(dev->streaming))
		return;
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -ENODEV)
		dev_err(&dev->intf->dev, "resubmit urb failed: %d\n", ret);
}

/* ---- Streaming ---- */

static int elgato_usb_start(struct elgato_dev *dev)
{
	int i, ret;

	ret = elgato_hw_enable(dev);
	if (ret) {
		dev_err(&dev->intf->dev, "hardware init failed: %d\n", ret);
		return ret;
	}

	dev_info(&dev->intf->dev, "hardware init OK, submitting %d URBs\n", ELGATO_NUM_URBS);

	atomic_set(&dev->dbg_urb, 0);
	atomic_set(&dev->dbg_block, 0);
	atomic_set(&dev->dbg_frame_start, 0);
	atomic_set(&dev->dbg_frame_done, 0);
	atomic_set(&dev->dbg_drop_nobuf, 0);

	for (i = 0; i < ELGATO_NUM_URBS; i++) {
		ret = usb_submit_urb(dev->urbs[i], GFP_KERNEL);
		if (ret) {
			dev_err(&dev->intf->dev, "submit urb %d failed: %d\n", i, ret);
			while (i-- > 0)
				usb_kill_urb(dev->urbs[i]);
			elgato_hw_disable(dev);
			return ret;
		}
	}
	return 0;
}

static void elgato_usb_stop(struct elgato_dev *dev)
{
	int i;
	for (i = 0; i < ELGATO_NUM_URBS; i++)
		usb_kill_urb(dev->urbs[i]);
	elgato_hw_disable(dev);
}

static int elgato_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->buf_lock, flags);
	dev->sequence = 0;
	dev->dropping = false;
	dev->cur_buf = NULL;
	dev->remaining = 0;
	dev->cur_pos = 0;
	dev->cur_expected = 0;
	dev->streaming = true;
	spin_unlock_irqrestore(&dev->buf_lock, flags);

	ret = elgato_usb_start(dev);
	if (ret) {
		WRITE_ONCE(dev->streaming, false);
		elgato_return_all_buffers(dev, VB2_BUF_STATE_ERROR);
		return ret;
	}
	return 0;
}

static void elgato_stop_streaming(struct vb2_queue *q)
{
	struct elgato_dev *dev = vb2_get_drv_priv(q);
	WRITE_ONCE(dev->streaming, false);
	elgato_usb_stop(dev);
	elgato_return_all_buffers(dev, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops elgato_vb2_ops = {
	.queue_setup = elgato_queue_setup,
	.buf_prepare = elgato_buf_prepare,
	.buf_queue = elgato_buf_queue,
	.start_streaming = elgato_start_streaming,
	.stop_streaming = elgato_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static const struct v4l2_file_operations elgato_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = vb2_fop_mmap,
};

/* ---- Probe / disconnect ---- */

static int elgato_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct elgato_dev *dev;
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_host_interface *alts;
	int i, ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->udev = usb_get_dev(udev);
	dev->intf = intf;
	mutex_init(&dev->v4l2_lock);
	spin_lock_init(&dev->buf_lock);
	INIT_LIST_HEAD(&dev->buf_list);

	alts = intf->cur_altsetting;
	for (i = 0; i < alts->desc.bNumEndpoints; i++) {
		const struct usb_endpoint_descriptor *ep = &alts->endpoint[i].desc;
		if (usb_endpoint_is_bulk_in(ep)) {
			dev->bulk_in_ep = usb_endpoint_num(ep);
			dev_info(&intf->dev, "bulk IN ep 0x%02x (num=%u)\n",
				 ep->bEndpointAddress, dev->bulk_in_ep);
			break;
		}
	}
	if (!dev->bulk_in_ep) {
		dev_err(&intf->dev, "no bulk IN endpoint\n");
		ret = -ENODEV;
		goto err_free;
	}

	ret = v4l2_device_register(&intf->dev, &dev->v4l2_dev);
	if (ret)
		goto err_free;

	memset(&dev->pixfmt, 0, sizeof(dev->pixfmt));
	elgato_fill_pixfmt(&dev->pixfmt);

	memset(&dev->vb2_q, 0, sizeof(dev->vb2_q));
	dev->vb2_q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dev->vb2_q.io_modes = VB2_MMAP | VB2_READ | VB2_USERPTR;
	dev->vb2_q.drv_priv = dev;
	dev->vb2_q.buf_struct_size = sizeof(struct elgato_buffer);
	dev->vb2_q.ops = &elgato_vb2_ops;
	dev->vb2_q.mem_ops = &vb2_vmalloc_memops;
	dev->vb2_q.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	dev->vb2_q.lock = &dev->v4l2_lock;
	dev->vb2_q.min_queued_buffers = 8;

	ret = vb2_queue_init(&dev->vb2_q);
	if (ret)
		goto err_v4l2;

	memset(&dev->vdev, 0, sizeof(dev->vdev));
	strscpy(dev->vdev.name, "Elgato 4K60 S+ (H.264)", sizeof(dev->vdev.name));
	dev->vdev.v4l2_dev = &dev->v4l2_dev;
	dev->vdev.fops = &elgato_fops;
	dev->vdev.ioctl_ops = &elgato_ioctl_ops;
	dev->vdev.queue = &dev->vb2_q;
	dev->vdev.lock = &dev->v4l2_lock;
	dev->vdev.release = video_device_release_empty;
	dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	video_set_drvdata(&dev->vdev, dev);

	for (i = 0; i < ELGATO_NUM_URBS; i++) {
		dev->urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
		if (!dev->urbs[i]) {
			ret = -ENOMEM;
			goto err_urbs;
		}
		dev->urb_buf[i] = usb_alloc_coherent(dev->udev, ELGATO_BULK_URB_SIZE,
						      GFP_KERNEL, &dev->urb_dma[i]);
		if (!dev->urb_buf[i]) {
			ret = -ENOMEM;
			goto err_urbs;
		}
		usb_fill_bulk_urb(dev->urbs[i], dev->udev,
				  usb_rcvbulkpipe(dev->udev, dev->bulk_in_ep),
				  dev->urb_buf[i], ELGATO_BULK_URB_SIZE,
				  elgato_bulk_complete, dev);
		dev->urbs[i]->transfer_dma = dev->urb_dma[i];
		dev->urbs[i]->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
	}

	ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_urbs;

	usb_set_intfdata(intf, dev);
	dev_info(&intf->dev, "Elgato 4K60 S+ registered as %s\n",
		 video_device_node_name(&dev->vdev));
	return 0;

err_urbs:
	for (i = 0; i < ELGATO_NUM_URBS; i++) {
		usb_free_urb(dev->urbs[i]);
		if (dev->urb_buf[i])
			usb_free_coherent(dev->udev, ELGATO_BULK_URB_SIZE,
					  dev->urb_buf[i], dev->urb_dma[i]);
	}
err_v4l2:
	v4l2_device_unregister(&dev->v4l2_dev);
err_free:
	usb_put_dev(dev->udev);
	kfree(dev);
	return ret;
}

static void elgato_disconnect(struct usb_interface *intf)
{
	struct elgato_dev *dev = usb_get_intfdata(intf);
	int i;

	usb_set_intfdata(intf, NULL);
	if (!dev)
		return;

	WRITE_ONCE(dev->streaming, false);
	elgato_usb_stop(dev);
	video_unregister_device(&dev->vdev);
	v4l2_device_unregister(&dev->v4l2_dev);

	for (i = 0; i < ELGATO_NUM_URBS; i++) {
		usb_free_urb(dev->urbs[i]);
		if (dev->urb_buf[i])
			usb_free_coherent(dev->udev, ELGATO_BULK_URB_SIZE,
					  dev->urb_buf[i], dev->urb_dma[i]);
	}

	usb_put_dev(dev->udev);
	kfree(dev);
}

static const struct usb_device_id elgato_id_table[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(USB_ELGATO_VID, USB_ELGATO_PID, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, elgato_id_table);

static struct usb_driver elgato_usb_driver = {
	.name = DRIVER_NAME,
	.probe = elgato_probe,
	.disconnect = elgato_disconnect,
	.id_table = elgato_id_table,
};

module_usb_driver(elgato_usb_driver);

MODULE_AUTHOR("Unofficial community driver");
MODULE_DESCRIPTION("Elgato Game Capture 4K60 S+ (0fd9:0068) V4L2 H.264 capture driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(DRIVER_VERSION);
