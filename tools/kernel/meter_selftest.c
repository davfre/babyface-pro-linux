// SPDX-License-Identifier: GPL-2.0-only
/* Run babyfacepro-meter.c with the real driver header and ctl_shim.h.
 * selftests.sh supplies the kernel header stubs.
 *
 * only:
 */
#include <assert.h>
#include <math.h>

#define SNDRV_PCM_STREAM_PLAYBACK 0
#define SNDRV_PCM_STREAM_CAPTURE 1
#define SNDRV_CTL_ELEM_IFACE_PCM 2
#define guard_spinlock_irqsave(l) ((void)(l))

struct urb {
	const u8 *transfer_buffer;
	unsigned int actual_length;
	int status;
};

static inline u32 get_unaligned_le32(const u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static inline u32 int_sqrt64(u64 x)
{
	u64 r = (u64)sqrtl((long double)x);

	while (r * r > x)
		r--;
	while ((r + 1) * (r + 1) <= x)
		r++;
	return (u32)r;
}

#include "babyfacepro-meter.c"

#define FS		0x7fffff
#define URB_FRAMES	256

static struct snd_usb_babyface chip;
static u8 buf[URB_FRAMES * 56];

static void feed(int dir, unsigned int frames)
{
	struct urb urb = {
		.transfer_buffer = buf,
		.actual_length = frames * chip.frame_bytes,
	};

	bf_meter_account(&chip, dir, &urb);
}

static void put(u8 *p, s32 v)
{
	u32 w = (u32)v << 8;

	p[0] = w;
	p[1] = w >> 8;
	p[2] = w >> 16;
	p[3] = w >> 24;
}

/* One control read: all 12 channels, and the interval restarts. */
static void rd(int dir, int kind, long *out)
{
	struct snd_kcontrol *k = NULL;
	static struct snd_ctl_elem_value v;
	int i;

	for (i = 0; i < n_controls; i++)
		if (controls[i]->private_value == ((dir << 8) | kind))
			k = controls[i];
	assert(k);
	memset(&v, 0, sizeof(v));
	assert(!k->n.get(k, &v));
	for (i = 0; i < BF_METER_CHANNELS; i++)
		out[i] = v.value.integer.value[i];
}

static double db(long x)
{
	return x ? 20 * log10((double)x / FS) : -999;
}

static s32 sine(unsigned long n, double gain)
{
	return (s32)lround(sin(2 * M_PI * 1000 * n / 48000.0) * FS * gain);
}

static void check_rate(unsigned int fb)
{
	unsigned int words = fb / 4;
	long cp[12], cr[12], pp[12], pr[12], ov[12];
	unsigned long n = 0;
	int urb, f;
	unsigned int ch;

	memset(&chip, 0, sizeof(chip));
	chip.frame_bytes = fb;

	/* Words 4/5 are AS1/2, word 6 is ADAT3. Word 11 disappears
	 * at the higher rates.
	 */
	for (urb = 0; urb < 400; urb++) {
		memset(buf, 0, sizeof(buf));
		for (f = 0; f < URB_FRAMES; f++, n++) {
			u8 *fr = buf + f * fb;

			put(fr, sine(n, 1.0));
			put(fr + 4 * 4, FS);
			put(fr + 5 * 4, -0x800000);
			if (words > 6)
				put(fr + 6 * 4, sine(n, 0.1));
			if (words > 11)
				put(fr + 11 * 4, sine(n, 0.5));
		}
		feed(SNDRV_PCM_STREAM_CAPTURE, URB_FRAMES);
		feed(SNDRV_PCM_STREAM_PLAYBACK, URB_FRAMES);
	}

	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_PEAK, cp);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_RMS, cr);
	rd(SNDRV_PCM_STREAM_PLAYBACK, BF_METER_PEAK, pp);
	rd(SNDRV_PCM_STREAM_PLAYBACK, BF_METER_RMS, pr);
	printf("frame %2u B: cap0 %.2f/%.2f  cap6 %.2f/%.2f  pb11 %.2f/%.2f dB\n",
	       fb, db(cp[0]), db(cr[0]), db(cp[6]), db(cr[6]),
	       db(pp[11]), db(pr[11]));

	assert(fabs(db(cp[0])) < 0.01 && fabs(db(cr[0]) + 3.01) < 0.02);
	assert(fabs(db(cp[6]) + 20) < 0.01 && fabs(db(cr[6]) + 23.01) < 0.02);
	assert(cp[4] == FS && cp[5] == FS);
	if (words > 11)
		assert(fabs(db(pp[11]) + 6.02) < 0.01 &&
		       fabs(db(pr[11]) + 9.03) < 0.02);
	else
		assert(pp[11] == 0 && pr[11] == 0);
	for (ch = words; ch < BF_METER_CHANNELS; ch++)
		assert(cp[ch] == 0 && pp[ch] == 0);

	/* Reading cleared the interval. */
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_PEAK, cp);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_RMS, cr);
	assert(cp[0] == 0 && cr[0] == 0);

	/* Overs: runs of 5 then 3 full-scale samples report 5. */
	memset(buf, 0, sizeof(buf));
	for (f = 0; f < 5; f++)
		put(buf + f * fb, -0x800000);
	for (f = 6; f < 9; f++)
		put(buf + f * fb, FS);
	feed(SNDRV_PCM_STREAM_CAPTURE, 9);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_OVERS, ov);
	assert(ov[0] == 5);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_OVERS, ov);
	assert(ov[0] == 0);

	/* A run continues across URBs: 3 left over + 256 + 4. */
	memset(buf, 0, sizeof(buf));
	for (f = 0; f < URB_FRAMES; f++)
		put(buf + f * fb, FS);
	feed(SNDRV_PCM_STREAM_CAPTURE, URB_FRAMES);
	feed(SNDRV_PCM_STREAM_CAPTURE, 4);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_OVERS, ov);
	assert(ov[0] == 263);
}

static void check_controls(void)
{
	static const char * const names[] = {
		"Playback Meter Peak", "Playback Meter RMS", "Playback Meter Overs",
		"Capture Meter Peak", "Capture Meter RMS", "Capture Meter Overs",
	};
	int i;

	assert(!babyface_create_meters(&chip));
	assert(n_controls == ARRAY_SIZE(names));
	for (i = 0; i < n_controls; i++) {
		struct snd_kcontrol *k = controls[i];
		struct snd_ctl_elem_info info;

		assert(!strcmp(k->id.name, names[i]));
		assert(k->private_value == ((i / 3) << 8 | (i % 3)));
		assert(k->n.iface == SNDRV_CTL_ELEM_IFACE_PCM);
		assert(k->n.access == (SNDRV_CTL_ELEM_ACCESS_READ |
				       SNDRV_CTL_ELEM_ACCESS_VOLATILE));
		assert(!k->n.put && !k->n.info(k, &info));
		assert(info.count == 12 && info.value.integer.min == 0);
		assert(info.value.integer.max == (i % 3 == 2 ? 65535 : FS));
	}
}

static void check_gap(void)
{
	struct urb urb = { .transfer_buffer = buf, .actual_length = 56 + 55 };
	long ov[12];

	memset(&chip, 0, sizeof(chip));
	chip.frame_bytes = 56;
	put(buf, FS);
	put(buf + 56, FS);
	bf_meter_account(&chip, SNDRV_PCM_STREAM_PLAYBACK, &urb);
	urb.status = -EIO;
	bf_meter_account(&chip, SNDRV_PCM_STREAM_PLAYBACK, &urb);
	feed(SNDRV_PCM_STREAM_PLAYBACK, 1);
	rd(SNDRV_PCM_STREAM_PLAYBACK, BF_METER_OVERS, ov);
	assert(ov[0] == 1);
}

int main(void)
{
	long r[12];
	long i;
	int f;

	check_controls();
	check_gap();
	check_rate(56);		/* x1: 32-48 kHz */
	check_rate(40);		/* x2: 64-96 kHz */
	check_rate(32);		/* x4: 128-192 kHz */

	/* 76.8M frames unread: no u64 overflow, and the mean survives. */
	memset(&chip, 0, sizeof(chip));
	chip.frame_bytes = 56;
	memset(buf, 0, sizeof(buf));
	for (f = 0; f < URB_FRAMES; f++)
		put(buf + f * 56, FS);
	for (i = 0; i < 300000; i++)
		feed(SNDRV_PCM_STREAM_CAPTURE, URB_FRAMES);
	rd(SNDRV_PCM_STREAM_CAPTURE, BF_METER_RMS, r);
	assert(db(r[0]) > -0.01);

	while (n_controls)
		free(controls[--n_controls]);
	printf("ok meter_selftest\n");
	return 0;
}
