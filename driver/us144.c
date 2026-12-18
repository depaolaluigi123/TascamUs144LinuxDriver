// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Luigi De Paola
 * Copyright (c) 2025 Šerif Rami <ramiserifpersia@gmail.com>
 *
 * ALSA driver for the TASCAM US-144 (0644:800f) and US-144MKII (0644:8020)
 * USB audio interfaces.
 *
 * The USB protocol (init sequence, rate registers, isochronous playback with
 * an explicit feedback endpoint and the bit-interleaved bulk capture format)
 * is taken from the us144mkii driver by Šerif Rami
 * <ramiserifpersia@gmail.com> (https://github.com/serifpersia/us144mkii).
 *
 * Differences from that driver, aimed at plain ALSA use (PipeWire,
 * PulseAudio, aplay/arecord, REAPER's ALSA backend) instead of JACK only:
 * REAPER is the DAW used by the author: DAW tests were run with REAPER on
 * the ALSA backend.
 *
 *  - a single reference-counted "engine" keeps the isochronous OUT stream,
 *    the feedback stream and the bulk capture stream running whenever any
 *    PCM substream is prepared. The device only produces capture data while
 *    the OUT stream runs, so recording works without playback (silence is
 *    sent when nothing is playing);
 *  - both directions offer the same formats (S16_LE, S24_3LE, S32_LE) and
 *    channel counts (2 or 4); conversion happens in the driver;
 *  - the two directions are constrained to the same sample rate instead of
 *    failing with -EBUSY;
 *  - URBs run continuously from prepare to hw_free, trigger only flips a
 *    flag, so start/stop/pause are atomic-safe and glitch free.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/version.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/info.h>
#include <sound/control.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#define DRV_NAME "snd-usb-us144"

#define USB_VID_TASCAM		0x0644
#define USB_PID_US144		0x800f
#define USB_PID_US144MKII	0x8020

#define EP_FEEDBACK	0x81	/* iso IN, interface 1 */
#define EP_AUDIO_OUT	0x02	/* iso OUT, interface 0 */
#define EP_AUDIO_IN	0x86	/* bulk IN, interface 1 */

#define UAC_SET_CUR_REQ	0x01
#define VREQ_REG_WRITE	0x41
#define VREQ_MODE	0x49
#define MODE_CONFIG	0x0010
#define MODE_STREAM	0x0030
#define REG_VAL_ENABLE	0x0101
#define CTRL_TIMEOUT	1000

#define DEV_CHANNELS		4
#define PB_DEV_FRAME_BYTES	(DEV_CHANNELS * 3)	/* 24-bit LE */
#define PB_MAX_FRAMES_PER_PKT	13			/* 156 / 12 */
#define CAP_DEV_FRAME_BYTES	64

#define PB_URBS		12
#define PB_PACKETS	2	/* microframes per URB: 0.25 ms, 3 ms queued */
#define FB_URBS		4
#define FB_PACKETS	1
#define FB_PACKET_BYTES	3
#define CAP_URBS	32
#define CAP_URB_BYTES	512	/* 8 device frames: one USB packet */

#define PLL_LOCK_PACKETS	32	/* feedback packets (ms) before locking */
#define PLL_CORR_UFRAMES	256	/* phase error correction time: 32 ms */

static int index[SNDRV_CARDS] = SNDRV_DEFAULT_IDX;
static char *id[SNDRV_CARDS] = SNDRV_DEFAULT_STR;
static bool enable[SNDRV_CARDS] = SNDRV_DEFAULT_ENABLE_PNP;
module_param_array(index, int, NULL, 0444);
MODULE_PARM_DESC(index, "Index value for the US-144.");
module_param_array(id, charp, NULL, 0444);
MODULE_PARM_DESC(id, "ID string for the US-144.");
module_param_array(enable, bool, NULL, 0444);
MODULE_PARM_DESC(enable, "Enable the US-144.");

static unsigned int stereo_capture_ch = 0;
module_param(stereo_capture_ch, uint, 0644);
MODULE_PARM_DESC(stereo_capture_ch,
		 "Initial source of capture channels 1-2: 0 analog, 2 digital (also a mixer control).");

static unsigned int start_delay_us = 2000;
module_param(start_delay_us, uint, 0644);
MODULE_PARM_DESC(start_delay_us,
		 "Playback start latency in microseconds (max 3/4 of a period).");

static bool stereo_playback_dup = true;
module_param(stereo_playback_dup, bool, 0644);
MODULE_PARM_DESC(stereo_playback_dup,
		 "2-channel playback: the missing channels 3-4 repeat L/R instead of silence.");

static bool phase_lock = true;
module_param(phase_lock, bool, 0644);
MODULE_PARM_DESC(phase_lock,
		 "Lock playback packet sizes to the device feedback count (default on).");

static DEFINE_MUTEX(devices_mutex);
static unsigned long devices_used;

struct us144;

struct us144_stream {
	struct snd_pcm_substream *substream;
	bool running;		/* between trigger start and stop */
	unsigned int start_delay;	/* playback: silent frames before data */
	unsigned int hw_rate;	/* rate set by hw_params, 0 if none */
	snd_pcm_uframes_t pos;	/* hw pointer in frames */
	snd_pcm_uframes_t period_acc;
	snd_pcm_format_t format;
	unsigned int channels;
	unsigned int frame_bytes;
};

struct us144 {
	struct usb_device *dev;
	/*
	 * Routing, as in the TASCAM control panel. The Windows driver does it
	 * in software too: the device always plays its four output channels
	 * (1-2 analog, 3-4 digital) and always captures four channels.
	 */
	u8 line_out_src;	/* 0: playback 1-2, 1: playback 3-4 */
	u8 digital_out_src;	/* 0: playback 1-2, 1: playback 3-4 */
	u8 cap12_src;		/* 0: analog inputs, 1: digital inputs */
	u8 cap34_src;		/* 0: analog inputs, 1: digital inputs */
	struct usb_interface *intf[2];
	struct snd_card *card;
	struct snd_pcm *pcm;
	int dev_index;
	bool disconnected;
	bool self_reset;	/* reset started by the driver itself */

	struct mutex mutex;	/* engine start/stop, rate changes */
	spinlock_t lock;	/* stream state used from URB completions */

	unsigned int rate;
	bool engine_running;

	struct us144_stream pb;
	struct us144_stream cap;

	struct urb *pb_urbs[PB_URBS];
	struct urb *fb_urbs[FB_URBS];
	struct urb *cap_urbs[CAP_URBS];
	struct usb_anchor anchor;

	/* playback packet sizing (frames per microframe, Q16) */
	u32 freq_q16;
	u32 nominal_q16;
	u32 phase_q16;
	/*
	 * Phase lock: pb_sched counts the frames scheduled for the device,
	 * fb_frames the frames the device reports as consumed. Once locked,
	 * pb_sched is kept at fb_frames + pll_lead so the device FIFO level
	 * stays constant instead of slowly drifting until it under/overflows.
	 */
	u64 pb_sched;
	s64 pll_lead;
	s32 pll_err;
	bool pll_locked;
	unsigned int fb_since_start;

	/* capture byte stream re-assembly */
	u8 cap_carry[CAP_DEV_FRAME_BYTES];
	unsigned int cap_carry_len;
	unsigned int cap_skip;	/* device frames to drop after start */

	/* statistics for /proc */
	u8 fb_last[FB_PACKET_BYTES];
	unsigned int fb_last_len;
	u64 fb_count, fb_errors, fb_frames;
	u64 pb_frames_sent, pb_urb_errors;
	u64 cap_bytes, cap_urb_errors;
	int last_pb_status, last_cap_status, last_fb_status;
	u8 handshake;
};

/* ------------------------------------------------------------------------ */
/* Device configuration                                                     */

static int us144_configure_rate(struct us144 *t, unsigned int rate)
{
	struct usb_device *dev = t->dev;
	u16 rate_reg;
	u8 *buf;
	int err, i, step = 0;
	u16 regs[5];

	switch (rate) {
	case 44100: rate_reg = 0x1000; break;
	case 48000: rate_reg = 0x1002; break;
	case 88200: rate_reg = 0x1008; break;
	case 96000: rate_reg = 0x100a; break;
	default: return -EINVAL;
	}

	buf = kmalloc(3, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	buf[0] = rate & 0xff;
	buf[1] = (rate >> 8) & 0xff;
	buf[2] = (rate >> 16) & 0xff;

	err = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), VREQ_MODE,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      MODE_CONFIG, 0, NULL, 0, CTRL_TIMEOUT);
	if (err < 0)
		goto out;

	step = 1;
	err = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), UAC_SET_CUR_REQ,
			      USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
			      0x0100, EP_AUDIO_IN, buf, 3, CTRL_TIMEOUT);
	if (err < 0)
		goto out;

	step = 2;
	err = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), UAC_SET_CUR_REQ,
			      USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
			      0x0100, EP_AUDIO_OUT, buf, 3, CTRL_TIMEOUT);
	if (err < 0)
		goto out;

	regs[0] = 0x0d04;
	regs[1] = 0x0e00;
	regs[2] = 0x0f00;
	regs[3] = rate_reg;
	regs[4] = 0x110b;
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		step = 3 + i;
		err = usb_control_msg(dev, usb_sndctrlpipe(dev, 0),
				      VREQ_REG_WRITE,
				      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
				      regs[i], REG_VAL_ENABLE, NULL, 0, CTRL_TIMEOUT);
		if (err < 0)
			goto out;
	}

	step = 8;
	err = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), VREQ_MODE,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      MODE_STREAM, 0, NULL, 0, CTRL_TIMEOUT);
out:
	kfree(buf);
	if (err < 0) {
		dev_err(&dev->dev, "rate %u configuration failed at step %d: %d\n",
			rate, step, err);
		return err;
	}
	t->rate = rate;
	t->nominal_q16 = div_u64((u64)rate << 16, 8000);
	dev_info(&dev->dev, "sample rate set to %u Hz\n", rate);
	return 0;
}

static int us144_change_rate(struct us144 *t, unsigned int rate);

/* ------------------------------------------------------------------------ */
/* Sample conversion                                                        */

static inline void pb_get24(const u8 *s, snd_pcm_format_t fmt, u8 *d)
{
	switch (fmt) {
	case SNDRV_PCM_FORMAT_S16_LE:
		d[0] = 0; d[1] = s[0]; d[2] = s[1];
		break;
	case SNDRV_PCM_FORMAT_S24_3LE:
		d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
		break;
	default: /* S32_LE */
		d[0] = s[1]; d[1] = s[2]; d[2] = s[3];
		break;
	}
}

/* convert @frames frames from the ALSA ring buffer into device format */
/*
 * Copy one stereo pair of the PCM frame. A 2-channel stream has no pair
 * 3-4: it gets L/R again if stereo_playback_dup is set, silence otherwise.
 */
static void pb_put_pair(struct us144_stream *s, const u8 *src,
			unsigned int pair, u8 *dst)
{
	unsigned int sample_bytes = s->frame_bytes / s->channels;

	if (pair * 2 >= s->channels) {
		if (!stereo_playback_dup) {
			memset(dst, 0, 6);
			return;
		}
		pair = 0;
	}
	src += pair * 2 * sample_bytes;
	pb_get24(src, s->format, dst);
	pb_get24(src + sample_bytes, s->format, dst + 3);
}

static void pb_copy_frames(struct us144 *t, struct us144_stream *s,
			   struct snd_pcm_runtime *rt, u8 *dst,
			   unsigned int frames)
{
	unsigned int line = t->line_out_src, digital = t->digital_out_src;
	unsigned int i;

	for (i = 0; i < frames; i++) {
		const u8 *src = rt->dma_area + s->pos * s->frame_bytes;

		pb_put_pair(s, src, line, dst);
		pb_put_pair(s, src, digital, dst + 6);
		dst += PB_DEV_FRAME_BYTES;
		if (++s->pos >= rt->buffer_size)
			s->pos = 0;
	}
}

static inline u8 cap_bits(u64 v, unsigned int bit)
{
	return (((v >> (0 + bit)) & 1) << 7) |
	       (((v >> (8 + bit)) & 1) << 6) |
	       (((v >> (16 + bit)) & 1) << 5) |
	       (((v >> (24 + bit)) & 1) << 4) |
	       (((v >> (32 + bit)) & 1) << 3) |
	       (((v >> (40 + bit)) & 1) << 2) |
	       (((v >> (48 + bit)) & 1) << 1) |
	       (((v >> (56 + bit)) & 1) << 0);
}

/*
 * A device capture frame is 64 bytes: two 32-byte halves, each carrying two
 * channels bit-serially (bit 0 and bit 1 of every byte), MSB first, in three
 * 8-byte groups (high, middle, low byte). Output: 4 samples, 24 bits in the
 * upper bits of a 32-bit word.
 */
static void cap_decode_frame(const u8 *src, u32 *out)
{
	u64 a, b;
	u8 h[4], m[4], l[4];
	int c;

	a = get_unaligned_le64(src);
	b = get_unaligned_le64(src + 32);
	h[0] = cap_bits(a, 0); h[2] = cap_bits(a, 1);
	h[1] = cap_bits(b, 0); h[3] = cap_bits(b, 1);
	a = get_unaligned_le64(src + 8);
	b = get_unaligned_le64(src + 40);
	m[0] = cap_bits(a, 0); m[2] = cap_bits(a, 1);
	m[1] = cap_bits(b, 0); m[3] = cap_bits(b, 1);
	a = get_unaligned_le64(src + 16);
	b = get_unaligned_le64(src + 48);
	l[0] = cap_bits(a, 0); l[2] = cap_bits(a, 1);
	l[1] = cap_bits(b, 0); l[3] = cap_bits(b, 1);

	for (c = 0; c < 4; c++)
		out[c] = ((u32)h[c] << 24) | ((u32)m[c] << 16) | ((u32)l[c] << 8);
}

static inline void cap_put(u8 *d, u32 v, snd_pcm_format_t fmt)
{
	switch (fmt) {
	case SNDRV_PCM_FORMAT_S16_LE:
		d[0] = v >> 16; d[1] = v >> 24;
		break;
	case SNDRV_PCM_FORMAT_S24_3LE:
		d[0] = v >> 8; d[1] = v >> 16; d[2] = v >> 24;
		break;
	default:
		put_unaligned_le32(v, d);
		break;
	}
}

/* store one decoded device frame into the capture ring buffer */
static void cap_store_frame(struct us144 *t, struct us144_stream *s,
			    struct snd_pcm_runtime *rt, const u8 *devframe)
{
	unsigned int sample_bytes = s->frame_bytes / s->channels;
	u8 *dst = rt->dma_area + s->pos * s->frame_bytes;
	u32 smp[4];
	unsigned int first;

	/* smp[0..1]: analog inputs, smp[2..3]: digital inputs */
	cap_decode_frame(devframe, smp);
	first = t->cap12_src * 2;
	cap_put(dst, smp[first], s->format);
	cap_put(dst + sample_bytes, smp[first + 1], s->format);
	if (s->channels == 4) {
		first = t->cap34_src * 2;
		cap_put(dst + 2 * sample_bytes, smp[first], s->format);
		cap_put(dst + 3 * sample_bytes, smp[first + 1], s->format);
	}
	if (++s->pos >= rt->buffer_size)
		s->pos = 0;
}

/* returns true if a period boundary was crossed */
static bool stream_advance(struct us144_stream *s, struct snd_pcm_runtime *rt,
			   unsigned int frames)
{
	s->period_acc += frames;
	if (s->period_acc >= rt->period_size) {
		s->period_acc %= rt->period_size;
		return true;
	}
	return false;
}

/* ------------------------------------------------------------------------ */
/* URB completions                                                          */

static bool urb_fatal(int status)
{
	return status == -ENOENT || status == -ECONNRESET ||
	       status == -ESHUTDOWN || status == -ENODEV;
}

/* the USB core unanchors an URB before calling its completion: re-anchor */
static int us144_resubmit(struct us144 *t, struct urb *urb)
{
	int err;

	usb_anchor_urb(urb, &t->anchor);
	err = usb_submit_urb(urb, GFP_ATOMIC);
	if (err < 0)
		usb_unanchor_urb(urb);
	return err;
}

static void fb_complete(struct urb *urb)
{
	struct us144 *t = urb->context;
	unsigned long flags;
	int p;

	if (urb_fatal(urb->status) || !t->engine_running)
		return;

	spin_lock_irqsave(&t->lock, flags);
	t->last_fb_status = urb->status;
	for (p = 0; p < urb->number_of_packets; p++) {
		struct usb_iso_packet_descriptor *d = &urb->iso_frame_desc[p];
		const u8 *data = urb->transfer_buffer + d->offset;
		u32 target;
		unsigned int i, n;

		if (d->status || d->actual_length < 1) {
			t->fb_errors++;
			continue;
		}
		n = min_t(unsigned int, d->actual_length, FB_PACKET_BYTES);
		for (i = 0; i < n; i++)
			t->fb_last[i] = data[i];
		t->fb_last_len = n;
		t->fb_count++;
		t->fb_frames += data[0];
		if (!t->pll_locked && ++t->fb_since_start >= PLL_LOCK_PACKETS) {
			t->pll_lead = (s64)t->pb_sched - (s64)t->fb_frames;
			t->pll_locked = true;
		}
		/*
		 * Every byte holds the frames the device consumed in the last
		 * millisecond (8 microframes), e.g. 44/45 at 44.1 kHz. All three
		 * bytes are equal: use the first.
		 */
		target = ((u32)data[0] << 16) / 8;
		/* ignore values more than ~6% off nominal */
		if (target < t->nominal_q16 - t->nominal_q16 / 16 ||
		    target > t->nominal_q16 + t->nominal_q16 / 16) {
			t->fb_errors++;
			continue;
		}
		/* slow rate estimate, rounded so it has no downward bias */
		if (phase_lock)
			t->freq_q16 = (u32)((s32)t->freq_q16 +
				((s32)target - (s32)t->freq_q16 + 8) / 16);
		else	/* previous behaviour, kept for A/B comparison */
			t->freq_q16 = (t->freq_q16 * 7 + target) / 8;

	}
	spin_unlock_irqrestore(&t->lock, flags);

	if (us144_resubmit(t, urb) < 0)
		t->fb_errors++;
}

/* frames to put in the next microframe packet; called with t->lock held */
static unsigned int us144_next_packet_frames(struct us144 *t)
{
	unsigned int frames;
	s32 corr = 0;

	if (t->pll_locked && phase_lock) {
		s64 err = (s64)t->fb_frames + t->pll_lead - (s64)t->pb_sched;

		t->pll_err = (s32)clamp_t(s64, err, S32_MIN, S32_MAX);
		/* correct the phase error over PLL_CORR_UFRAMES microframes */
		corr = (s32)clamp_t(s64, err * 65536 / PLL_CORR_UFRAMES,
				    -32768, 32768);
	}
	t->phase_q16 += (u32)((s32)t->freq_q16 + corr);
	frames = t->phase_q16 >> 16;
	t->phase_q16 &= 0xffff;
	if (frames > PB_MAX_FRAMES_PER_PKT)
		frames = PB_MAX_FRAMES_PER_PKT;
	t->pb_sched += frames;
	return frames;
}

static void pb_complete(struct urb *urb)
{
	struct us144 *t = urb->context;
	struct us144_stream *s = &t->pb;
	struct snd_pcm_substream *ss = NULL;
	unsigned long flags;
	unsigned int i, offset = 0, frames, total = 0;
	bool elapsed = false;
	u8 *buf = urb->transfer_buffer;

	if (urb_fatal(urb->status) || !t->engine_running)
		return;
	if (urb->status)
		t->pb_urb_errors++;

	spin_lock_irqsave(&t->lock, flags);
	t->last_pb_status = urb->status;
	for (i = 0; i < urb->number_of_packets; i++) {
		frames = us144_next_packet_frames(t);
		urb->iso_frame_desc[i].offset = offset;
		urb->iso_frame_desc[i].length = frames * PB_DEV_FRAME_BYTES;
		offset += frames * PB_DEV_FRAME_BYTES;
		total += frames;
	}
	urb->transfer_buffer_length = offset;

	if (s->running && s->substream) {
		struct snd_pcm_runtime *rt = s->substream->runtime;
		unsigned int silent = min(s->start_delay, total);

		/*
		 * Start latency: like real hardware, the first frames after
		 * start are silence and the pointer does not move yet. Without
		 * it, programs that write one period whenever a capture period
		 * arrives (REAPER, the DAW used for tests, and JACK-style loops) run
		 * with no margin, since
		 * capture data reaches the host a little after it was sampled.
		 */
		if (silent) {
			memset(buf, 0, silent * PB_DEV_FRAME_BYTES);
			s->start_delay -= silent;
		}
		if (total > silent) {
			pb_copy_frames(t, s, rt, buf + silent * PB_DEV_FRAME_BYTES,
				       total - silent);
			elapsed = stream_advance(s, rt, total - silent);
		}
		ss = s->substream;
	} else {
		memset(buf, 0, offset);
	}
	t->pb_frames_sent += total;
	spin_unlock_irqrestore(&t->lock, flags);

	if (elapsed)
		snd_pcm_period_elapsed(ss);

	if (us144_resubmit(t, urb) < 0)
		t->pb_urb_errors++;
}

static void cap_complete(struct urb *urb)
{
	struct us144 *t = urb->context;
	struct us144_stream *s = &t->cap;
	struct snd_pcm_substream *ss = NULL;
	struct snd_pcm_runtime *rt = NULL;
	unsigned long flags;
	const u8 *data = urb->transfer_buffer;
	unsigned int len, frames = 0;
	bool elapsed = false;

	if (urb_fatal(urb->status) || !t->engine_running)
		return;
	if (urb->status) {
		t->cap_urb_errors++;
		t->last_cap_status = urb->status;
		if (urb->status == -EPIPE || urb->status == -EPROTO)
			return; /* stalled / broken: don't hammer the endpoint */
		goto resubmit;
	}

	len = urb->actual_length;

	spin_lock_irqsave(&t->lock, flags);
	t->cap_bytes += len;
	if (s->running && s->substream)
		rt = s->substream->runtime;

	/* complete a frame split across transfers */
	if (t->cap_carry_len) {
		unsigned int need = CAP_DEV_FRAME_BYTES - t->cap_carry_len;
		unsigned int take = min(need, len);

		memcpy(t->cap_carry + t->cap_carry_len, data, take);
		t->cap_carry_len += take;
		data += take;
		len -= take;
		if (t->cap_carry_len == CAP_DEV_FRAME_BYTES) {
			if (t->cap_skip) {
				t->cap_skip--;
			} else if (rt) {
				cap_store_frame(t, s, rt, t->cap_carry);
				frames++;
			}
			t->cap_carry_len = 0;
		}
	}
	while (len >= CAP_DEV_FRAME_BYTES) {
		if (t->cap_skip) {
			t->cap_skip--;
		} else if (rt) {
			cap_store_frame(t, s, rt, data);
			frames++;
		}
		data += CAP_DEV_FRAME_BYTES;
		len -= CAP_DEV_FRAME_BYTES;
	}
	if (len) {
		memcpy(t->cap_carry, data, len);
		t->cap_carry_len = len;
	}
	if (rt && frames) {
		elapsed = stream_advance(s, rt, frames);
		ss = s->substream;
	}
	spin_unlock_irqrestore(&t->lock, flags);

	if (elapsed)
		snd_pcm_period_elapsed(ss);

resubmit:
	if (us144_resubmit(t, urb) < 0)
		t->cap_urb_errors++;
}

/* ------------------------------------------------------------------------ */
/* Engine                                                                   */

static void us144_free_urbs(struct us144 *t)
{
	int i;

	for (i = 0; i < PB_URBS; i++) {
		if (t->pb_urbs[i]) {
			kfree(t->pb_urbs[i]->transfer_buffer);
			usb_free_urb(t->pb_urbs[i]);
			t->pb_urbs[i] = NULL;
		}
	}
	for (i = 0; i < FB_URBS; i++) {
		if (t->fb_urbs[i]) {
			kfree(t->fb_urbs[i]->transfer_buffer);
			usb_free_urb(t->fb_urbs[i]);
			t->fb_urbs[i] = NULL;
		}
	}
	for (i = 0; i < CAP_URBS; i++) {
		if (t->cap_urbs[i]) {
			kfree(t->cap_urbs[i]->transfer_buffer);
			usb_free_urb(t->cap_urbs[i]);
			t->cap_urbs[i] = NULL;
		}
	}
}

static unsigned int ep_interval(struct us144 *t, unsigned int ep)
{
	struct usb_host_endpoint *hep = usb_pipe_endpoint(t->dev,
		(ep & USB_DIR_IN) ? usb_rcvisocpipe(t->dev, ep & 0xf)
				  : usb_sndisocpipe(t->dev, ep & 0xf));
	unsigned int b = hep ? hep->desc.bInterval : 1;

	if (b < 1)
		b = 1;
	if (b > 16)
		b = 16;
	if (t->dev->speed >= USB_SPEED_HIGH)
		return 1 << (b - 1);
	return b;
}

static int us144_alloc_urbs(struct us144 *t)
{
	int i;

	for (i = 0; i < PB_URBS; i++) {
		struct urb *u = usb_alloc_urb(PB_PACKETS, GFP_KERNEL);

		if (!u)
			return -ENOMEM;
		t->pb_urbs[i] = u;
		u->transfer_buffer = kzalloc(PB_PACKETS * PB_MAX_FRAMES_PER_PKT *
					     PB_DEV_FRAME_BYTES, GFP_KERNEL);
		if (!u->transfer_buffer)
			return -ENOMEM;
		u->dev = t->dev;
		u->pipe = usb_sndisocpipe(t->dev, EP_AUDIO_OUT);
		u->transfer_flags = URB_ISO_ASAP;
		u->interval = ep_interval(t, EP_AUDIO_OUT);
		u->number_of_packets = PB_PACKETS;
		u->context = t;
		u->complete = pb_complete;
	}

	for (i = 0; i < FB_URBS; i++) {
		struct urb *u = usb_alloc_urb(FB_PACKETS, GFP_KERNEL);
		int p;

		if (!u)
			return -ENOMEM;
		t->fb_urbs[i] = u;
		u->transfer_buffer = kzalloc(FB_PACKETS * FB_PACKET_BYTES, GFP_KERNEL);
		if (!u->transfer_buffer)
			return -ENOMEM;
		u->dev = t->dev;
		u->pipe = usb_rcvisocpipe(t->dev, EP_FEEDBACK);
		u->transfer_flags = URB_ISO_ASAP;
		u->interval = ep_interval(t, EP_FEEDBACK);
		u->number_of_packets = FB_PACKETS;
		u->transfer_buffer_length = FB_PACKETS * FB_PACKET_BYTES;
		for (p = 0; p < FB_PACKETS; p++) {
			u->iso_frame_desc[p].offset = p * FB_PACKET_BYTES;
			u->iso_frame_desc[p].length = FB_PACKET_BYTES;
		}
		u->context = t;
		u->complete = fb_complete;
	}

	for (i = 0; i < CAP_URBS; i++) {
		struct urb *u = usb_alloc_urb(0, GFP_KERNEL);
		void *buf;

		if (!u)
			return -ENOMEM;
		t->cap_urbs[i] = u;
		buf = kmalloc(CAP_URB_BYTES, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		usb_fill_bulk_urb(u, t->dev, usb_rcvbulkpipe(t->dev, EP_AUDIO_IN),
				  buf, CAP_URB_BYTES, cap_complete, t);
	}
	return 0;
}

static void us144_engine_stop(struct us144 *t)
{
	if (!t->engine_running)
		return;
	t->engine_running = false;
	smp_wmb();
	usb_kill_anchored_urbs(&t->anchor);
}

static int us144_submit(struct us144 *t, struct urb *u)
{
	int err;

	usb_anchor_urb(u, &t->anchor);
	err = usb_submit_urb(u, GFP_KERNEL);
	if (err < 0) {
		usb_unanchor_urb(u);
		dev_err(&t->dev->dev, "URB submit failed: %d\n", err);
	}
	return err;
}

static int us144_engine_start(struct us144 *t)
{
	unsigned long flags;
	int i, p, err;

	if (t->engine_running)
		return 0;
	if (t->disconnected)
		return -ENODEV;

	spin_lock_irqsave(&t->lock, flags);
	t->freq_q16 = t->nominal_q16;
	t->phase_q16 = 0;
	t->cap_carry_len = 0;
	t->fb_frames = 0;
	t->pb_frames_sent = 0;
	t->pb_sched = 0;
	t->pll_lead = 0;
	t->pll_err = 0;
	t->pll_locked = false;
	t->fb_since_start = 0;
	/* the first frames after a (re)start contain stale data */
	t->cap_skip = t->rate / 100;
	spin_unlock_irqrestore(&t->lock, flags);

	t->engine_running = true;
	smp_wmb();

	for (i = 0; i < CAP_URBS; i++) {
		err = us144_submit(t, t->cap_urbs[i]);
		if (err)
			goto fail;
	}
	for (i = 0; i < FB_URBS; i++) {
		err = us144_submit(t, t->fb_urbs[i]);
		if (err)
			goto fail;
	}
	for (i = 0; i < PB_URBS; i++) {
		struct urb *u = t->pb_urbs[i];
		unsigned int off = 0, frames;

		/* feedback URBs are already running: take the lock */
		spin_lock_irqsave(&t->lock, flags);
		for (p = 0; p < PB_PACKETS; p++) {
			frames = us144_next_packet_frames(t);
			u->iso_frame_desc[p].offset = off;
			u->iso_frame_desc[p].length = frames * PB_DEV_FRAME_BYTES;
			off += frames * PB_DEV_FRAME_BYTES;
		}
		spin_unlock_irqrestore(&t->lock, flags);
		u->transfer_buffer_length = off;
		memset(u->transfer_buffer, 0, off);
		err = us144_submit(t, u);
		if (err)
			goto fail;
	}
	return 0;

fail:
	us144_engine_stop(t);
	return err;
}

/* ------------------------------------------------------------------------ */
/* PCM                                                                      */

static const struct snd_pcm_hardware us144_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_BATCH,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_3LE |
		   SNDRV_PCM_FMTBIT_S32_LE,
	.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000 |
		 SNDRV_PCM_RATE_88200 | SNDRV_PCM_RATE_96000,
	.rate_min = 44100,
	.rate_max = 96000,
	.channels_min = 2,
	.channels_max = 4,
	.buffer_bytes_max = 2 * 1024 * 1024,
	.period_bytes_min = 64,
	.period_bytes_max = 1024 * 1024,
	.periods_min = 2,
	.periods_max = 1024,
};

static const unsigned int us144_channels[] = { 2, 4 };
static const struct snd_pcm_hw_constraint_list us144_channels_list = {
	.count = ARRAY_SIZE(us144_channels),
	.list = us144_channels,
};

static struct us144_stream *get_stream(struct us144 *t,
				       struct snd_pcm_substream *ss)
{
	return ss->stream == SNDRV_PCM_STREAM_PLAYBACK ? &t->pb : &t->cap;
}

static struct us144_stream *other_stream(struct us144 *t,
					 struct snd_pcm_substream *ss)
{
	return ss->stream == SNDRV_PCM_STREAM_PLAYBACK ? &t->cap : &t->pb;
}

/* both directions share one clock: follow the other stream's rate */
static int us144_rate_rule(struct snd_pcm_hw_params *params,
			   struct snd_pcm_hw_rule *rule)
{
	struct snd_pcm_substream *ss = rule->private;
	struct us144 *t = snd_pcm_substream_chip(ss);
	unsigned int r = READ_ONCE(other_stream(t, ss)->hw_rate);
	struct snd_interval iv;

	if (!r)
		return 0;
	snd_interval_any(&iv);
	iv.min = r;
	iv.max = r;
	iv.integer = 1;
	return snd_interval_refine(hw_param_interval(params,
				   SNDRV_PCM_HW_PARAM_RATE), &iv);
}

static int us144_pcm_open(struct snd_pcm_substream *ss)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	struct us144_stream *s = get_stream(t, ss);
	int err;

	if (t->disconnected)
		return -ENODEV;

	rt->hw = us144_pcm_hw;
	err = snd_pcm_hw_constraint_list(rt, 0, SNDRV_PCM_HW_PARAM_CHANNELS,
					 &us144_channels_list);
	if (err < 0)
		return err;
	err = snd_pcm_hw_constraint_minmax(rt, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
					   32, 65536);
	if (err < 0)
		return err;
	err = snd_pcm_hw_rule_add(rt, 0, SNDRV_PCM_HW_PARAM_RATE,
				  us144_rate_rule, ss,
				  SNDRV_PCM_HW_PARAM_RATE, -1);
	if (err < 0)
		return err;

	s->substream = NULL;
	s->running = false;
	s->hw_rate = 0;
	return 0;
}

static int us144_hw_free(struct snd_pcm_substream *ss)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct us144_stream *s = get_stream(t, ss);
	unsigned long flags;

	mutex_lock(&t->mutex);
	spin_lock_irqsave(&t->lock, flags);
	s->running = false;
	s->substream = NULL;
	spin_unlock_irqrestore(&t->lock, flags);
	s->hw_rate = 0;
	if (!other_stream(t, ss)->hw_rate)
		us144_engine_stop(t);
	mutex_unlock(&t->mutex);
	return 0;
}

static int us144_pcm_close(struct snd_pcm_substream *ss)
{
	return us144_hw_free(ss);
}

static int us144_hw_params(struct snd_pcm_substream *ss,
			   struct snd_pcm_hw_params *hw)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct us144_stream *s = get_stream(t, ss);
	unsigned int rate = params_rate(hw);
	unsigned int other_rate;
	int err = 0;

	mutex_lock(&t->mutex);
	if (t->disconnected) {
		err = -ENODEV;
		goto out;
	}
	other_rate = other_stream(t, ss)->hw_rate;
	if (other_rate && other_rate != rate) {
		err = -EBUSY;
		goto out;
	}
	if (rate != t->rate) {
		us144_engine_stop(t);
		err = us144_change_rate(t, rate);
		if (err < 0)
			goto out;
	}
	s->hw_rate = rate;
	s->format = params_format(hw);
	s->channels = params_channels(hw);
	s->frame_bytes = snd_pcm_format_physical_width(s->format) / 8 *
			 s->channels;
out:
	mutex_unlock(&t->mutex);
	return err;
}

static int us144_prepare(struct snd_pcm_substream *ss)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct us144_stream *s = get_stream(t, ss);
	unsigned long flags;
	int err;

	mutex_lock(&t->mutex);
	spin_lock_irqsave(&t->lock, flags);
	s->running = false;
	s->pos = 0;
	s->period_acc = 0;
	s->substream = ss;
	spin_unlock_irqrestore(&t->lock, flags);
	err = us144_engine_start(t);
	mutex_unlock(&t->mutex);
	return err;
}

static int us144_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct us144_stream *s = get_stream(t, ss);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		if (!t->engine_running)
			return -EIO;
		spin_lock(&t->lock);
		if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK)
			s->start_delay = min_t(unsigned int,
				div_u64((u64)ss->runtime->rate * start_delay_us,
					1000000),
				ss->runtime->period_size * 3 / 4);
		s->running = true;
		spin_unlock(&t->lock);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock(&t->lock);
		s->running = false;
		spin_unlock(&t->lock);
		return 0;
	}
	return -EINVAL;
}

static snd_pcm_uframes_t us144_pointer(struct snd_pcm_substream *ss)
{
	struct us144 *t = snd_pcm_substream_chip(ss);
	struct us144_stream *s = get_stream(t, ss);
	snd_pcm_uframes_t pos;
	unsigned long flags;

	spin_lock_irqsave(&t->lock, flags);
	pos = s->pos;
	spin_unlock_irqrestore(&t->lock, flags);
	return pos;
}

static const struct snd_pcm_ops us144_pcm_ops = {
	.open = us144_pcm_open,
	.close = us144_pcm_close,
	.hw_params = us144_hw_params,
	.hw_free = us144_hw_free,
	.prepare = us144_prepare,
	.trigger = us144_trigger,
	.pointer = us144_pointer,
};

/* ------------------------------------------------------------------------ */
/* /proc/asound/cardX/us144                                                 */

static void us144_proc_read(struct snd_info_entry *entry,
			    struct snd_info_buffer *buf)
{
	struct us144 *t = entry->private_data;
	unsigned int i;

	snd_iprintf(buf, "handshake: 0x%02x\n", t->handshake);
	snd_iprintf(buf, "rate: %u\n", t->rate);
	snd_iprintf(buf, "engine_running: %d\n", t->engine_running);
	snd_iprintf(buf, "playback: hw_rate=%u running=%d pos=%lu\n",
		    t->pb.hw_rate, t->pb.running, t->pb.pos);
	snd_iprintf(buf, "capture: hw_rate=%u running=%d pos=%lu\n",
		    t->cap.hw_rate, t->cap.running, t->cap.pos);
	snd_iprintf(buf, "freq_q16: %u (nominal %u) = %u.%03u frames/uframe\n",
		    t->freq_q16, t->nominal_q16, t->freq_q16 >> 16,
		    ((t->freq_q16 & 0xffff) * 1000) >> 16);
	snd_iprintf(buf, "feedback: count=%llu errors=%llu last_status=%d last=",
		    t->fb_count, t->fb_errors, t->last_fb_status);
	for (i = 0; i < t->fb_last_len; i++)
		snd_iprintf(buf, "%02x ", t->fb_last[i]);
	snd_iprintf(buf, "\n");
	snd_iprintf(buf, "feedback: device_frames=%llu\n", t->fb_frames);
	snd_iprintf(buf, "pll: locked=%d lead=%lld err=%d scheduled=%llu\n",
		    t->pll_locked, t->pll_lead, t->pll_err, t->pb_sched);
	snd_iprintf(buf, "playback: frames_sent=%llu urb_errors=%llu last_status=%d\n",
		    t->pb_frames_sent, t->pb_urb_errors, t->last_pb_status);
	snd_iprintf(buf, "capture: bytes=%llu urb_errors=%llu last_status=%d\n",
		    t->cap_bytes, t->cap_urb_errors, t->last_cap_status);
}

/* ------------------------------------------------------------------------ */
/* USB driver                                                               */

static struct usb_driver us144_driver;

static void us144_card_free(struct snd_card *card)
{
	struct us144 *t = card->private_data;

	us144_free_urbs(t);
	if (t->dev)
		usb_put_dev(t->dev);
	mutex_lock(&devices_mutex);
	clear_bit(t->dev_index, &devices_used);
	mutex_unlock(&devices_mutex);
}

static int us144_init_device(struct us144 *t, unsigned int rate)
{
	struct usb_device *dev = t->dev;
	u8 *buf;
	int err;

	buf = kmalloc(1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	err = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), VREQ_MODE,
			      USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      0, 0, buf, 1, CTRL_TIMEOUT);
	if (err < 0) {
		dev_err(&dev->dev, "handshake failed: %d\n", err);
		kfree(buf);
		return err;
	}
	t->handshake = buf[0];
	kfree(buf);
	dev_info(&dev->dev, "handshake: 0x%02x\n", t->handshake);

	err = usb_set_interface(dev, 0, 1);
	if (err < 0) {
		dev_err(&dev->dev, "set interface 0 alt 1 failed: %d\n", err);
		return err;
	}
	err = usb_set_interface(dev, 1, 1);
	if (err < 0) {
		dev_err(&dev->dev, "set interface 1 alt 1 failed: %d\n", err);
		return err;
	}
	return us144_configure_rate(t, rate);
}

/*
 * Change the sample rate. The engine must be stopped. The device streams
 * as long as its interfaces are in alt setting 1, so park them in alt 0
 * first, like the Windows driver re-configures the device. If the device
 * still refuses (it can lock up and stall every request), reset it on the
 * bus and initialize it again instead of requiring a replug.
 */
static int us144_change_rate(struct us144 *t, unsigned int rate)
{
	struct usb_device *dev = t->dev;
	int err;

	usb_set_interface(dev, 0, 0);
	usb_set_interface(dev, 1, 0);
	err = us144_init_device(t, rate);
	if (err >= 0)
		return 0;

	dev_warn(&dev->dev, "device not responding, resetting it\n");
	err = usb_lock_device_for_reset(dev, t->intf[0]);
	if (err < 0)
		return err;
	t->self_reset = true;
	err = usb_reset_device(dev);
	t->self_reset = false;
	usb_unlock_device(dev);
	if (err < 0) {
		dev_err(&dev->dev, "reset failed: %d\n", err);
		return err;
	}
	return us144_init_device(t, rate);
}

/* ---------------------------------------------------------------- mixer */

static const char *const us144_pb_src_names[] = { "Playback 1-2", "Playback 3-4" };
static const char *const us144_cap_src_names[] = { "Analog In", "Digital In" };

static u8 *us144_route_field(struct us144 *t, unsigned long which)
{
	switch (which) {
	case 0: return &t->line_out_src;
	case 1: return &t->digital_out_src;
	case 2: return &t->cap12_src;
	default: return &t->cap34_src;
	}
}

static int us144_route_info(struct snd_kcontrol *kc,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, kc->private_value < 2 ?
				 us144_pb_src_names : us144_cap_src_names);
}

static int us144_route_get(struct snd_kcontrol *kc,
			   struct snd_ctl_elem_value *uv)
{
	struct us144 *t = snd_kcontrol_chip(kc);

	uv->value.enumerated.item[0] =
		READ_ONCE(*us144_route_field(t, kc->private_value));
	return 0;
}

static int us144_route_put(struct snd_kcontrol *kc,
			   struct snd_ctl_elem_value *uv)
{
	struct us144 *t = snd_kcontrol_chip(kc);
	unsigned int v = uv->value.enumerated.item[0];
	u8 *f = us144_route_field(t, kc->private_value);
	int changed;

	if (v > 1)
		return -EINVAL;
	spin_lock_irq(&t->lock);
	changed = *f != v;
	*f = v;
	spin_unlock_irq(&t->lock);
	return changed;
}

/*
 * Read-only enumeration rather than an integer: mixers such as alsamixer
 * draw integer controls as a volume bar (48000 of 96000 shows as "50").
 */
static const unsigned int us144_rate_values[] = { 44100, 48000, 88200, 96000 };
static const char *const us144_rate_names[] = {
	"44100 Hz", "48000 Hz", "88200 Hz", "96000 Hz"
};

static int us144_rate_info(struct snd_kcontrol *kc,
			   struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, ARRAY_SIZE(us144_rate_names),
				 us144_rate_names);
}

static int us144_rate_get(struct snd_kcontrol *kc,
			  struct snd_ctl_elem_value *uv)
{
	struct us144 *t = snd_kcontrol_chip(kc);
	unsigned int rate = READ_ONCE(t->rate), i;

	uv->value.enumerated.item[0] = 1;
	for (i = 0; i < ARRAY_SIZE(us144_rate_values); i++)
		if (rate == us144_rate_values[i])
			uv->value.enumerated.item[0] = i;
	return 0;
}

#define US144_ROUTE(xname, idx) {					\
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = xname,		\
	.info = us144_route_info, .get = us144_route_get,		\
	.put = us144_route_put, .private_value = idx }

static const struct snd_kcontrol_new us144_controls[] = {
	US144_ROUTE("Line Playback Source", 0),
	US144_ROUTE("Digital Playback Source", 1),
	US144_ROUTE("Ch1/2 Capture Source", 2),
	US144_ROUTE("Ch3/4 Capture Source", 3),
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Sample Rate",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = us144_rate_info, .get = us144_rate_get,
	},
};

static int us144_add_controls(struct us144 *t)
{
	unsigned int i;
	int err;

	t->line_out_src = 0;
	t->digital_out_src = 1;
	t->cap12_src = stereo_capture_ch == 2 ? 1 : 0;
	t->cap34_src = 1;
	for (i = 0; i < ARRAY_SIZE(us144_controls); i++) {
		err = snd_ctl_add(t->card, snd_ctl_new1(&us144_controls[i], t));
		if (err < 0)
			return err;
	}
	return 0;
}

static int us144_probe(struct usb_interface *intf,
		       const struct usb_device_id *usb_id)
{
	struct usb_device *dev = interface_to_usbdev(intf);
	struct usb_interface *intf1;
	struct snd_card *card;
	struct snd_info_entry *entry;
	struct us144 *t;
	int idx, err;

	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	if (dev->speed != USB_SPEED_HIGH) {
		dev_err(&dev->dev, "the US-144 must be connected at USB 2.0 high speed\n");
		return -ENODEV;
	}

	intf1 = usb_ifnum_to_if(dev, 1);
	if (!intf1)
		return -ENODEV;

	mutex_lock(&devices_mutex);
	for (idx = 0; idx < SNDRV_CARDS; idx++)
		if (enable[idx] && !test_bit(idx, &devices_used))
			break;
	if (idx >= SNDRV_CARDS) {
		mutex_unlock(&devices_mutex);
		return -ENODEV;
	}
	set_bit(idx, &devices_used);
	mutex_unlock(&devices_mutex);

	err = snd_card_new(&intf->dev, index[idx], id[idx], THIS_MODULE,
			   sizeof(*t), &card);
	if (err < 0) {
		mutex_lock(&devices_mutex);
		clear_bit(idx, &devices_used);
		mutex_unlock(&devices_mutex);
		return err;
	}

	t = card->private_data;
	t->card = card;
	t->dev = usb_get_dev(dev);
	t->intf[0] = intf;
	t->dev_index = idx;
	mutex_init(&t->mutex);
	spin_lock_init(&t->lock);
	init_usb_anchor(&t->anchor);
	card->private_free = us144_card_free;

	strscpy(card->driver, "US144", sizeof(card->driver));
	strscpy(card->shortname,
		le16_to_cpu(dev->descriptor.idProduct) == USB_PID_US144MKII ?
		"TASCAM US-144MKII" : "TASCAM US-144", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "%s at usb-%s-%s", card->shortname,
		 dev->bus->bus_name, dev->devpath);
	strscpy(card->mixername, card->shortname, sizeof(card->mixername));

	err = usb_driver_claim_interface(&us144_driver, intf1, t);
	if (err < 0) {
		dev_err(&dev->dev, "cannot claim interface 1: %d\n", err);
		goto free_card;
	}
	t->intf[1] = intf1;

	/* set the alt settings first: URB intervals come from the endpoints */
	err = us144_init_device(t, 48000);
	if (err < 0) {
		/* the device can be left locked up: reset it once and retry */
		dev_warn(&dev->dev, "init failed (%d), resetting the device\n", err);
		t->self_reset = true;
		err = usb_reset_device(dev);
		t->self_reset = false;
		if (!err)
			err = us144_init_device(t, 48000);
		if (err < 0)
			goto release;
	}

	err = us144_alloc_urbs(t);
	if (err < 0)
		goto release;

	err = snd_pcm_new(card, "US-144", 0, 1, 1, &t->pcm);
	if (err < 0)
		goto release;
	t->pcm->private_data = t;
	strscpy(t->pcm->name, card->shortname, sizeof(t->pcm->name));
	snd_pcm_set_ops(t->pcm, SNDRV_PCM_STREAM_PLAYBACK, &us144_pcm_ops);
	snd_pcm_set_ops(t->pcm, SNDRV_PCM_STREAM_CAPTURE, &us144_pcm_ops);
	snd_pcm_set_managed_buffer_all(t->pcm, SNDRV_DMA_TYPE_VMALLOC,
				       NULL, 0, 0);

	err = us144_add_controls(t);
	if (err < 0)
		goto release;

	if (!snd_card_proc_new(card, "us144", &entry))
		snd_info_set_text_ops(entry, t, us144_proc_read);

	err = snd_card_register(card);
	if (err < 0)
		goto release;

	usb_set_intfdata(intf, t);
	usb_set_intfdata(intf1, t);
	dev_info(&dev->dev, "%s ready (ALSA card %d)\n", card->shortname,
		 card->number);
	return 0;

release:
	usb_set_intfdata(intf1, NULL);
	t->intf[1] = NULL;
	usb_driver_release_interface(&us144_driver, intf1);
free_card:
	snd_card_free(card);
	return err;
}

static void us144_disconnect(struct usb_interface *intf)
{
	struct us144 *t = usb_get_intfdata(intf);
	int i;

	if (!t)
		return;

	/* clear both so the second interface's disconnect is a no-op */
	for (i = 0; i < 2; i++)
		if (t->intf[i])
			usb_set_intfdata(t->intf[i], NULL);

	snd_card_disconnect(t->card);
	mutex_lock(&t->mutex);
	t->disconnected = true;
	us144_engine_stop(t);
	mutex_unlock(&t->mutex);

	for (i = 0; i < 2; i++)
		if (t->intf[i] && t->intf[i] != intf)
			usb_driver_release_interface(&us144_driver, t->intf[i]);

	snd_card_free_when_closed(t->card);
}

static int us144_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct us144 *t = usb_get_intfdata(intf);

	if (!t || intf != t->intf[0])
		return 0;
	snd_power_change_state(t->card, SNDRV_CTL_POWER_D3hot);
	mutex_lock(&t->mutex);
	us144_engine_stop(t);
	mutex_unlock(&t->mutex);
	return 0;
}

static int us144_resume(struct usb_interface *intf)
{
	struct us144 *t = usb_get_intfdata(intf);
	int err;

	if (!t || intf != t->intf[0])
		return 0;
	mutex_lock(&t->mutex);
	err = us144_init_device(t, t->rate ? t->rate : 48000);
	mutex_unlock(&t->mutex);
	snd_power_change_state(t->card, SNDRV_CTL_POWER_D0);
	return err;
}

static int us144_pre_reset(struct usb_interface *intf)
{
	struct us144 *t = usb_get_intfdata(intf);

	/* our own reset runs with t->mutex held and the engine stopped */
	if (!t || t->self_reset || intf != t->intf[0])
		return 0;
	mutex_lock(&t->mutex);
	us144_engine_stop(t);
	return 0;
}

static int us144_post_reset(struct usb_interface *intf)
{
	struct us144 *t = usb_get_intfdata(intf);
	int err;

	if (!t || t->self_reset || intf != t->intf[0])
		return 0;
	err = us144_init_device(t, t->rate ? t->rate : 48000);
	mutex_unlock(&t->mutex);
	return err;
}

static const struct usb_device_id us144_ids[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(USB_VID_TASCAM, USB_PID_US144, 0) },
	{ USB_DEVICE_INTERFACE_NUMBER(USB_VID_TASCAM, USB_PID_US144MKII, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, us144_ids);

static struct usb_driver us144_driver = {
	.name = DRV_NAME,
	.probe = us144_probe,
	.disconnect = us144_disconnect,
	.suspend = us144_suspend,
	.resume = us144_resume,
	.reset_resume = us144_resume,
	.pre_reset = us144_pre_reset,
	.post_reset = us144_post_reset,
	.id_table = us144_ids,
	.supports_autosuspend = 0,
};

module_usb_driver(us144_driver);

MODULE_AUTHOR("Luigi De Paola");
MODULE_AUTHOR("Šerif Rami <ramiserifpersia@gmail.com>");
MODULE_DESCRIPTION("ALSA driver for TASCAM US-144 / US-144MKII");
MODULE_LICENSE("GPL");
