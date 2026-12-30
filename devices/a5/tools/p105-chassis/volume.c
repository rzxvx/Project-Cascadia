/* p105-chassis: the speakers' volume -- the volume keys' steps, kept across
 * reboots */
#include "chassis.h"

#include <fcntl.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VOL_STEPS 16	/* both iPads: 16 steps of 4 dB, as iOS's buttons */

/*
 * Each iPad's speakers, as its card's controls take them: step 1 is base,
 * each next step `unit` louder, and below step 1 the control's 0.
 *   iPad mini 1: both amps, 0.5 dB a unit, 204 = 0 dB, 228 = +12 dB, 0 = -102 dB
 *                (two CS35L19, sound/soc/codecs/cs35l19.c, on the iPadMini card)
 *   iPad 2:      the CS42L63's master, iOS's units: 62 = 0 dB, 1 dB a unit,
 *                0 = -62 dB (sound/soc/codecs/cs42l63.c on the iPad2 card)
 */
static const struct speakers {
	const char *card;
	const char *ctls[2];
	long base, unit;
} SPEAKERS[] = {
	{ "iPadMini", { "Left Speaker Volume", "Right Speaker Volume" }, 204 - 96, 8 },
	{ "iPad2", { "Master Playback Volume", NULL }, 62 - 60, 4 },
};

/* the control device of a card in SPEAKERS, or -1 */
static int sound_ctl(const struct speakers **sp)
{
	char path[32];

	for (int i = 0; i < 8; i++) {
		struct snd_ctl_card_info info = { 0 };
		int fd;

		snprintf(path, sizeof(path), "/dev/snd/controlC%d", i);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		if (!ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info))
			for (unsigned k = 0; k < sizeof(SPEAKERS) / sizeof(*SPEAKERS); k++)
				if (!strcmp((char *)info.id, SPEAKERS[k].card)) {
					*sp = &SPEAKERS[k];
					return fd;
				}
		close(fd);
	}
	return -1;
}

static int vol_get(int fd, const char *name, long *v)
{
	struct snd_ctl_elem_value e = { 0 };

	e.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)e.id.name, name, sizeof(e.id.name) - 1);
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &e))
		return -1;
	*v = e.value.integer.value[0];
	return 0;
}

static void vol_set(int fd, const char *name, long v)
{
	struct snd_ctl_elem_value e = { 0 };

	e.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)e.id.name, name, sizeof(e.id.name) - 1);
	e.value.integer.value[0] = v;
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &e))
		perror(name);
}

/*
 * The speakers' level across reboots: the codec comes up at its driver's
 * default (180 of 228 on the iPad mini, -12 dB -- loud), so the level the
 * buttons last set is kept in VOL_FILE and put back when p105-chassis starts
 * (once the card is there: it may come after us).
 */
#define VOL_FILE "/etc/cascadia-volume"

static void vol_save(long v)
{
	FILE *f = fopen(VOL_FILE ".new", "w");

	if (!f)
		return;
	fprintf(f, "%ld\n", v);
	if (fclose(f) == 0)
		rename(VOL_FILE ".new", VOL_FILE);
}

/* 1: done (put back, or nothing saved); 0: no card yet */
int vol_restore(void)
{
	const struct speakers *sp = NULL;
	FILE *f = fopen(VOL_FILE, "r");
	long v;
	int fd;

	if (!f)
		return 1;
	if (fscanf(f, "%ld", &v) != 1 || v < 0) {
		fclose(f);
		return 1;
	}
	fclose(f);
	fd = sound_ctl(&sp);
	if (fd < 0)
		return 0;
	for (unsigned i = 0; i < sizeof(sp->ctls) / sizeof(*sp->ctls) && sp->ctls[i]; i++)
		vol_set(fd, sp->ctls[i], v);
	close(fd);
	fprintf(stderr, "volume: %ld again (%s)\n", v, VOL_FILE);
	return 1;
}

/*
 * One step up or down on the 0..VOL_STEPS scale (0 = the control's bottom,
 * 1 = its base, each next 4 dB louder), from the first control's level; a
 * level between two steps (set by amixer, say) goes to the nearer one in the
 * button's direction.
 */
void vol_step(int up)
{
	const struct speakers *sp = NULL;
	int fd = sound_ctl(&sp), k;
	long v;

	if (fd < 0) {
		fprintf(stderr, "volume %s: no speakers card (", up ? "up" : "down");
		for (unsigned i = 0; i < sizeof(SPEAKERS) / sizeof(*SPEAKERS); i++)
			fprintf(stderr, "%s%s", i ? ", " : "", SPEAKERS[i].card);
		fprintf(stderr, ")\n");
		return;
	}
	if (!vol_get(fd, sp->ctls[0], &v)) {
		if (v < sp->base)
			k = up ? 1 : 0;
		else {
			k = (v - sp->base) / sp->unit + 1;	/* the step at or below */
			if (up)
				k++;
			else if ((v - sp->base) % sp->unit == 0)
				k--;
		}
		k = k < 0 ? 0 : k > VOL_STEPS ? VOL_STEPS : k;
		v = k ? sp->base + sp->unit * (k - 1) : 0;
		for (unsigned i = 0; i < sizeof(sp->ctls) / sizeof(*sp->ctls) && sp->ctls[i]; i++)
			vol_set(fd, sp->ctls[i], v);
		fprintf(stderr, "volume %s: step %d of %d (%s %ld)\n", up ? "up" : "down",
			k, VOL_STEPS, sp->card, v);
		vol_save(v);
	} else {
		fprintf(stderr, "volume %s: %s has no \"%s\"\n", up ? "up" : "down", sp->card, sp->ctls[0]);
	}
	close(fd);
}
