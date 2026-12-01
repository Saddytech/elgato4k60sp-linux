/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Elgato Game Capture 4K60 S+ (0fd9:0068) - unofficial Linux driver
 *
 * Copyright (C) 2026 Saddytech
 * Copyright (C) 2026 fearvel
 */
#ifndef ELGATO_4K60SP_H
#define ELGATO_4K60SP_H

#include <linux/types.h>
#include <linux/usb.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/workqueue.h>
/* <linux/unaligned.h> moved from asm/ in 6.12 */
#if __has_include(<linux/unaligned.h>)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#include <media/v4l2-device.h>
#include <media/v4l2-ctrls.h>
#include <media/videobuf2-v4l2.h>

#define ELGATO_DRIVER_NAME	"elgato_4k60sp"
#define ELGATO_DRIVER_VERSION	"0.3.0"
#define ELGATO_CARD_NAME	"Elgato 4K60 S+"

/*
 * ---- Wire protocol (see docs/PROTOCOL.md) ----
 *
 * Bulk IN carries 1024-byte blocks:
 *   [0:3] ff fe fd   [3] counter   [4] stream type   [5:7] payload len (LE)
 *   [7:]  payload, zero padded to 1024 bytes
 * counter is 0 exactly on the first block of a frame and otherwise wraps
 * 255 -> 1.  The first block's payload starts with a 21-byte frame header:
 *   [0] flags (bit0 = keyframe)  [1:9] ts  [9:17] ts (identical)
 *   [17:21] frame size (LE), followed by the frame bytes.
 */
#define ELGATO_BLOCK_SIZE	1024u
#define ELGATO_BLOCK_HDR	7u
#define ELGATO_BLOCK_MAX_PAYLOAD (ELGATO_BLOCK_SIZE - ELGATO_BLOCK_HDR)
#define ELGATO_FRAME_HDR	21u
#define ELGATO_FRAME_FLAG_KEY	0x01

#define ELGATO_STREAM_VIDEO	0xC1
#define ELGATO_STREAM_AUDIO	0xC3

/* Encoder output sizes that were verified on hardware. */
#define ELGATO_DEFAULT_WIDTH	1920
#define ELGATO_DEFAULT_HEIGHT	1080

/* HDMI audio as delivered by the device (from the status report). */
#define ELGATO_AUDIO_RATE	48000
#define ELGATO_AUDIO_CHANNELS	2
#define ELGATO_AUDIO_BPF	4	/* bytes per frame: S16_LE stereo */

/* Users of the hardware stream; the stream runs while any is active. */
#define ELGATO_USER_VIDEO	BIT(0)
#define ELGATO_USER_AUDIO	BIT(1)

#define ELGATO_MAX_URBS		64

struct elgato_enc_cfg {
	u32 width;
	u32 height;
	u32 kbps;
	u8 gop;
};

/* Latest HDMI input report from the status interrupt endpoint. */
struct elgato_signal {
	bool valid;		/* at least one report received */
	u32 width;		/* 0 = no signal */
	u32 height;
	u32 fps;
	u32 audio_rate;
	u16 audio_channels;
	u16 audio_bits;
	u8 status;		/* last type-3 status byte */
	bool hdr;		/* HDR (DRM) InfoFrame present */
};

struct elgato_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct elgato_audio;

struct elgato_dev {
	struct usb_device *udev;
	struct usb_interface *intf;		/* if0: bulk video/audio */
	struct usb_interface *status_intf;	/* if1: status interrupt */

	/* ---- hardware stream (hw_lock) ---- */
	struct mutex hw_lock;
	bool disconnected;
	bool suspended;
	unsigned int hw_users;
	struct elgato_enc_cfg cfg;	/* requested configuration */
	struct elgato_enc_cfg hw_cfg;	/* configuration currently running */

	/* ---- bulk transfers ---- */
	u8 bulk_in_ep;
	unsigned int num_urbs;
	struct urb *urbs[ELGATO_MAX_URBS];
	/* parser state, only touched from URB completion while running */
	u8 stage[ELGATO_BLOCK_SIZE];
	u32 stage_len;

	/* ---- status interrupt ---- */
	struct urb *int_urb;
	u8 *int_buf;
	u16 int_len;
	spinlock_t sig_lock;
	struct elgato_signal sig;
	struct work_struct sig_work;

	/* ---- V4L2 ---- */
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *ctrl_bitrate;
	struct v4l2_ctrl *ctrl_gop;
	struct v4l2_ctrl *ctrl_power_present;
	struct vb2_queue vb2_q;
	struct mutex v4l2_lock;
	struct v4l2_pix_format pixfmt;

	/* video frame assembly (vlock) */
	spinlock_t vlock;
	struct list_head buf_list;
	bool video_on;
	bool need_key;			/* drop until the next IDR */
	struct elgato_buffer *cur_buf;
	u32 cur_size;
	u32 cur_pos;
	u8 vctr_next;
	bool vctr_valid;
	u32 sequence;

	/* ---- audio ---- */
	struct elgato_audio *audio;

	/* ---- statistics ---- */
	atomic64_t stat_bytes;
	atomic_t stat_frames;
	atomic_t stat_drop_nobuf;
	atomic_t stat_drop_corrupt;
	atomic_t stat_drop_toobig;
	atomic_t stat_resync;
	atomic_t stat_urb_err;
};

/* core */
int elgato_hw_get(struct elgato_dev *dev, unsigned int user);
void elgato_hw_put(struct elgato_dev *dev, unsigned int user);
void elgato_get_signal(struct elgato_dev *dev, struct elgato_signal *sig);

/* video */
int elgato_video_init(struct elgato_dev *dev);
int elgato_video_register(struct elgato_dev *dev, int nr);
void elgato_video_unregister(struct elgato_dev *dev);
void elgato_video_free(struct elgato_dev *dev);
void elgato_video_reset_parser(struct elgato_dev *dev);
void elgato_video_block(struct elgato_dev *dev, u8 counter,
			const u8 *payload, u32 len);
void elgato_video_signal_changed(struct elgato_dev *dev, bool fmt_changed);

/* audio */
#if IS_ENABLED(CONFIG_SND)
int elgato_audio_init(struct elgato_dev *dev);
void elgato_audio_disconnect(struct elgato_dev *dev);
void elgato_audio_reset_parser(struct elgato_dev *dev);
void elgato_audio_block(struct elgato_dev *dev, u8 counter,
			const u8 *payload, u32 len);
#else
static inline int elgato_audio_init(struct elgato_dev *dev) { return 0; }
static inline void elgato_audio_disconnect(struct elgato_dev *dev) { }
static inline void elgato_audio_reset_parser(struct elgato_dev *dev) { }
static inline void elgato_audio_block(struct elgato_dev *dev, u8 counter,
				      const u8 *payload, u32 len) { }
#endif

#endif /* ELGATO_4K60SP_H */
