/*
 * aphid - a minimal terminal audio player
 *
 * Copyright (C) 2026 Daniel Krasinski
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * Plays every audio file found in a directory (or a single file),
 * grouped by album metadata and ordered by track number within each
 * album (natural filename order otherwise).  For each file the program
 * reads its metadata, reports
 * the audio bitrate and sample rate, configures the requested ALSA sound
 * device to run at the file's sample rate, and streams the decoded PCM
 * to the device.  Consecutive files with identical native parameters
 * play back-to-back on one continuous stream with zero-byte gaps: the
 * next file's decoder is opened while the current file's audio is still
 * buffered in the device, and its samples are written straight onto the
 * same stream (no drain, no reconfigure between them).  Files whose
 * parameters change (in practice, between albums) are separated by the
 * unavoidable device-restart gap.  Before playback starts, every file
 * is read once into the kernel's page cache (in 1 MiB chunks through a
 * single reusable buffer), so playback reads are served from memory
 * rather than blocking on storage.
 *
 * Build:
 *   make            (or: gcc -O2 -o aphid aphid.c $(pkg-config \
 *       --cflags --libs libavformat libavcodec libavutil libswresample alsa) -lm)
 *
 * Usage:
 *   aphid [-d DEVICE] [-R] [-l] [-h] PATH
 *
 *     PATH     directory of audio files, or a single audio file
 *     -d DEV   ALSA device to play through (e.g. "default", "hw:1,0",
 *              "plughw:2,0").  Default: "default".
 *     -R       allow resampling if the device cannot run at the file's
 *              exact sample rate (default: refuse, so the device is
 *              always configured at the file's rate).  When resampling,
 *              the smallest integer multiple of the file's rate the
 *              device supports is preferred over the nearest rate.
 *     -l       list the audio files that would be played, then exit
 *     -h       show help
 *
 * Exit codes: 0 success, 1 usage/IO error, 2 no audio files found,
 *             42 interrupted by Ctrl-C.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <alsa/asoundlib.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

/* ------------------------------------------------------------------ */
/* globals                                                             */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_stop = 0;

static void on_sigint(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void *xmalloc(size_t n)
{
	void *p = malloc(n);
	if (!p) {
		fprintf(stderr, "aphid: out of memory\n");
		exit(1);
	}
	return p;
}

static char *xstrdup(const char *s)
{
	char *p = strdup(s);
	if (!p) {
		fprintf(stderr, "aphid: out of memory\n");
		exit(1);
	}
	return p;
}

static const char *path_ext(const char *path)
{
	const char *dot = strrchr(path, '.');
	return dot ? dot : "";
}

static int is_audio_ext(const char *ext)
{
	static const char *exts[] = {
		".mp3", ".flac", ".wav", ".ogg", ".oga", ".opus",
		".m4a", ".m4b", ".aac", ".mp4", ".wma", ".ape",
		".aiff", ".aif", ".aifc", ".mka", ".webm", ".dsf",
		".mpc", ".wv", ".m4r",
	};
	for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
		if (strcasecmp(ext, exts[i]) == 0)
			return 1;
	return 0;
}

static int is_regular_file(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* ------------------------------------------------------------------ */
/* sorting                                                             */
/* ------------------------------------------------------------------ */

/* Per-file metadata used for sorting.  Files are grouped by album tag
 * (case-insensitive; files without album metadata form the empty group,
 * which sorts first), then by track number within the group — unnumbered
 * tracks sort last — then by natural filename order.  Files with no
 * album metadata are ordered among themselves purely by natural
 * filename order. */
typedef struct {
	char *path;
	char *album;   /* lowercased album tag, or NULL if absent */
	int track;     /* track number, or -1 if absent/unparseable */
	/* Native playback parameters, probed during collection so the
	 * player can decide whether the next file can continue on the
	 * live PCM stream (gapless handoff) before the current file's
	 * hardware buffer drains.  Zero/NONE when probing failed or was
	 * skipped; unknown parameters simply never trigger a handoff. */
	int sample_rate;             /* Hz, 0 if unknown */
	enum AVSampleFormat format;  /* AV_SAMPLE_FMT_NONE if unknown */
	int channels;                /* 0 if unknown */
} file_info;

static const char *dict_or_none(const AVDictionary *meta, const char *key);

/* Natural (numeric-aware) string comparison: runs of digits are
 * compared as numbers, so "2" sorts before "10".  Non-digit runs are
 * compared case-insensitively.  Returns <0, 0, or >0. */
static int natural_cmp(const char *a, const char *b)
{
	while (*a && *b) {
		if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
			const char *p = a, *q = b;
			while (*p == '0')
				p++;
			while (*q == '0')
				q++;
			const char *pe = p, *qe = q;
			while (isdigit((unsigned char)*pe))
				pe++;
			while (isdigit((unsigned char)*qe))
				qe++;
			size_t alen = (size_t)(pe - p);
			size_t blen = (size_t)(qe - q);
			if (alen != blen)
				return alen < blen ? -1 : 1;
			int c = memcmp(p, q, alen);
			if (c != 0)
				return c;
			/* equal values: fewer leading zeros sort first */
			size_t az = (size_t)(p - a), bz = (size_t)(q - b);
			if (az != bz)
				return az < bz ? -1 : 1;
			a = pe;
			b = qe;
		} else {
			int ca = tolower((unsigned char)*a);
			int cb = tolower((unsigned char)*b);
			if (ca != cb)
				return ca < cb ? -1 : 1;
			a++;
			b++;
		}
	}
	if (*a) return 1;
	if (*b) return -1;
	return 0;
}

/* Parse a track tag value: "3", "03", " 3 ", "3/12" -> 3; anything
 * else -> -1. */
static int parse_track_number(const char *val)
{
	if (!val)
		return -1;
	while (isspace((unsigned char)*val))
		val++;
	if (!isdigit((unsigned char)*val))
		return -1;
	const char *p = val;
	while (isdigit((unsigned char)*p))
		p++;
	if (*p != '/' && *p != '\0' && !isspace((unsigned char)*p))
		return -1;
	char tmp[32];
	size_t len = (size_t)(p - val);
	if (len >= sizeof(tmp))
		return -1;
	memcpy(tmp, val, len);
	tmp[len] = '\0';
	return atoi(tmp);
}

static int cmp_file_info(const void *va, const void *vb)
{
	const file_info *a = va, *b = vb;

	/* album group first: no album sorts before any named album */
	const char *aa = a->album ? a->album : "";
	const char *bb = b->album ? b->album : "";
	int c = natural_cmp(aa, bb);
	if (c != 0)
		return c;

	/* then track number; files without a usable number sort last */
	if ((a->track < 0) != (b->track < 0))
		return a->track < 0 ? 1 : -1;
	if (a->track >= 0 && a->track != b->track)
		return a->track < b->track ? -1 : 1;

	/* tiebreaker: natural filename order */
	return natural_cmp(a->path, b->path);
}

/* Read an entire file once so its contents are resident in the kernel's
 * page cache before playback begins.  The bytes are not retained in
 * process memory — a single chunk buffer is reused for every file —
 * the point is that reads during playback then hit the page cache
 * instead of blocking on storage.  Failures are non-fatal (playback
 * will surface a genuine error later).  Returns the number of bytes
 * read, or -1 on error. */
static long long warm_file_cache(const char *path, char *buf, size_t buflen)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	long long total = 0;
	for (;;) {
		ssize_t r = read(fd, buf, buflen);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (r == 0)
			break;
		total += r;
	}
	close(fd);
	return total;
}

/* Collect playable files from a directory (or accept a single file),
 * probe each file's album/track metadata and native stream parameters
 * (rate, sample format, channels), and sort per cmp_file_info.
 * With `warm` nonzero, each file is additionally read in full (in
 * 1 MiB chunks, through one reusable buffer) after its probe so its
 * contents are in the kernel's page cache before playback starts; this
 * pass is skipped for -l listings.
 * Returns 0 on success, -1 on error.  *out must be freed by the caller
 * (free each .path, then the array). */
static int collect_files(const char *path, int warm,
			 file_info **out, size_t *out_n)
{
	file_info *files = NULL;
	size_t n = 0, cap = 0;
	struct stat st;

	if (stat(path, &st) < 0) {
		fprintf(stderr, "aphid: no such path: %s\n", path);
		return -1;
	}

	if (S_ISREG(st.st_mode)) {
		/* single file argument: nothing to sort */
		files = xmalloc(sizeof(*files));
		files[0].path = xstrdup(path);
		files[0].album = NULL;
		files[0].track = -1;
		files[0].sample_rate = 0;
		files[0].format = AV_SAMPLE_FMT_NONE;
		files[0].channels = 0;
		if (warm) {
			char buf[1 << 20];
			warm_file_cache(path, buf, sizeof(buf));
		}
		*out = files;
		*out_n = 1;
		return 0;
	}

	DIR *dir = opendir(path);
	if (!dir) {
		fprintf(stderr, "aphid: cannot open directory %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	cap = 64;
	files = xmalloc(cap * sizeof(*files));

	char *warm_buf = warm ? malloc(1 << 20) : NULL;

	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (!is_audio_ext(path_ext(de->d_name)))
			continue;

		char *full = NULL;
		if (asprintf(&full, "%s/%s", path, de->d_name) < 0) {
			closedir(dir);
			goto fail;
		}

		if (!is_regular_file(full)) {
			free(full);
			continue;
		}

		if (n == cap) {
			cap *= 2;
			file_info *nf = realloc(files, cap * sizeof(*files));
			if (!nf) {
				free(full);
				closedir(dir);
				goto fail;
			}
			files = nf;
		}

		/* probe album/track metadata for sorting and the native
		 * stream parameters for gapless-handoff lookahead;
		 * failure is non-fatal — the file sorts as having no
		 * album and its parameters stay unknown */
		files[n].path = full;
		files[n].album = NULL;
		files[n].track = -1;
		files[n].sample_rate = 0;
		files[n].format = AV_SAMPLE_FMT_NONE;
		files[n].channels = 0;

		AVFormatContext *ictx = NULL;
		if (avformat_open_input(&ictx, full, NULL, NULL) == 0) {
			const char *album = dict_or_none(ictx->metadata,
							 "album");
			if (album) {
				files[n].album = xstrdup(album);
				for (char *p = files[n].album; *p; p++)
					*p = (char)tolower((unsigned char)*p);
			}
			const char *track = dict_or_none(ictx->metadata,
							 "track");
			if (!track)
				track = dict_or_none(ictx->metadata,
						     "tracknumber");
			files[n].track = parse_track_number(track);

			/* Stream parameters: needed for the rate/format/
			 * channel lookahead that decides whether the next
			 * file can continue on the live stream.  The file
			 * is warmed into the page cache right after this,
			 * so the extra probe pass runs at memory speed. */
			if (avformat_find_stream_info(ictx, NULL) == 0) {
				int ai = av_find_best_stream(ictx,
							    AVMEDIA_TYPE_AUDIO,
							    -1, -1, NULL, 0);
				if (ai >= 0) {
					const AVCodecParameters *par =
						ictx->streams[ai]->codecpar;
					files[n].sample_rate = par->sample_rate;
					files[n].format = par->format;
					files[n].channels =
						par->ch_layout.nb_channels;
				}
			}
			avformat_close_input(&ictx);
		}

		/* warm the page cache immediately after the probe, so
		 * the data this file's playback will read is already
		 * resident (at most one chunk in process memory) */
		if (warm_buf)
			warm_file_cache(full, warm_buf, 1 << 20);
		n++;
	}
	closedir(dir);
	free(warm_buf);

	qsort(files, n, sizeof(*files), cmp_file_info);

	*out = files;
	*out_n = n;
	return 0;

fail:
	free(warm_buf);
	for (size_t i = 0; i < n; i++) {
		free(files[i].path);
		free(files[i].album);
	}
	free(files);
	return -1;
}

/* ------------------------------------------------------------------ */
/* metadata                                                            */
/* ------------------------------------------------------------------ */

static const char *dict_or_none(const AVDictionary *meta, const char *key)
{
	AVDictionaryEntry *e = NULL;
	if (meta)
		e = av_dict_get(meta, key, NULL, 0);
	return (e && e->value && e->value[0]) ? e->value : NULL;
}

static void print_metadata(const AVFormatContext *ictx,
			   const AVCodecParameters *par,
			   const char *path)
{
	const AVDictionary *meta = ictx->metadata;
	const char *title  = dict_or_none(meta, "title");
	const char *artist = dict_or_none(meta, "artist")
	                 ?: dict_or_none(meta, "album_artist")
			 ?: dict_or_none(meta, "author");
	const char *album  = dict_or_none(meta, "album");
	const char *genre  = dict_or_none(meta, "genre");
	const char *date   = dict_or_none(meta, "date");

	long long fsize = 0;
	{
		struct stat fst;
		if (stat(path, &fst) == 0)
			fsize = (long long)fst.st_size;
	}

	long long br = par->bit_rate;
	if (br <= 0)
		br = ictx->bit_rate;
	if (br <= 0 && ictx->duration > 0 && fsize > 0)
		br = (long long)((double)fsize * 8.0 * AV_TIME_BASE
				 / (double)ictx->duration);

	printf("  file      : %s\n", path);
	if (title)  printf("  title     : %s\n", title);
	if (artist) printf("  artist    : %s\n", artist);
	if (album)  printf("  album     : %s\n", album);
	if (genre)  printf("  genre     : %s\n", genre);
	if (date)   printf("  date      : %s\n", date);
	if (ictx->duration > 0)
		printf("  duration  : %" PRId64 ":%02" PRId64 "\n",
		       ictx->duration / (AV_TIME_BASE * 60),
		       (ictx->duration / AV_TIME_BASE) % 60);
	if (br > 0)
		printf("  bitrate   : %lld kb/s\n", br / 1000);
	printf("  sample rt : %d Hz\n", par->sample_rate);
	printf("  channels  : %d\n", par->ch_layout.nb_channels);
	if (par->format != AV_SAMPLE_FMT_NONE)
		printf("  fmt       : %s\n",
		       av_get_sample_fmt_name(par->format));
}

/* ------------------------------------------------------------------ */
/* sample format mapping                                               */
/* ------------------------------------------------------------------ */

/* Map a decoded FFmpeg sample format to the ALSA device format with the
 * same bit depth and layout semantics.  Planar variants map to their
 * interleaved counterpart (libswresample performs the relayout).
 * Formats with no ALSA equivalent (double, 64-bit, DSD) return
 * SND_PCM_FORMAT_S16_LE as the universal fallback. */
static snd_pcm_format_t native_alsa_fmt(enum AVSampleFormat fmt)
{
	switch (fmt) {
	case AV_SAMPLE_FMT_U8:
	case AV_SAMPLE_FMT_U8P:
		return SND_PCM_FORMAT_U8;
	case AV_SAMPLE_FMT_S16:
	case AV_SAMPLE_FMT_S16P:
		return SND_PCM_FORMAT_S16_LE;
	case AV_SAMPLE_FMT_S32:
	case AV_SAMPLE_FMT_S32P:
		return SND_PCM_FORMAT_S32_LE;
	case AV_SAMPLE_FMT_FLT:
	case AV_SAMPLE_FMT_FLTP:
		return SND_PCM_FORMAT_FLOAT_LE;
	default:
		return SND_PCM_FORMAT_S16_LE;
	}
}

/* Inverse of native_alsa_fmt(): the FFmpeg sample format matching a
 * (interleaved) ALSA device format, for configuring libswresample. */
static enum AVSampleFormat alsa_to_av_fmt(snd_pcm_format_t fmt)
{
	switch (fmt) {
	case SND_PCM_FORMAT_U8:
		return AV_SAMPLE_FMT_U8;
	case SND_PCM_FORMAT_S16_LE:
		return AV_SAMPLE_FMT_S16;
	case SND_PCM_FORMAT_S32_LE:
		return AV_SAMPLE_FMT_S32;
	case SND_PCM_FORMAT_FLOAT_LE:
		return AV_SAMPLE_FMT_FLT;
	default:
		return AV_SAMPLE_FMT_S16;
	}
}

/* ------------------------------------------------------------------ */
/* ALSA device setup                                                   */
/* ------------------------------------------------------------------ */

/* Find the smallest integer multiple (k >= 2) of `rate` that the device
 * supports, i.e. the cleanest resampling target for a file whose exact
 * rate the hardware cannot run at.  Returns 0 if the device supports no
 * such multiple (within k <= 16). */
static unsigned int find_integer_multiple(snd_pcm_t *pcm,
					  snd_pcm_hw_params_t *hw,
					  int rate)
{
	unsigned int maxr = 0;
	int dir;

	if (snd_pcm_hw_params_get_rate_max(hw, &maxr, &dir) < 0)
		return 0;

	for (int k = 2; k <= 16; k++) {
		unsigned long long cand = (unsigned long long)rate * (unsigned)k;
		if (cand > maxr)
			break;
		if (snd_pcm_hw_params_test_rate(pcm, hw,
						(unsigned int)cand, 0) == 0)
			return (unsigned int)cand;
	}
	return 0;
}

/* Case-insensitive substring test: does `hay` contain `needle`? */
static int str_contains_ci(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0)
		return 0;
	for (; *hay; hay++)
		if (strncasecmp(hay, needle, nlen) == 0)
			return 1;
	return 0;
}

/* Outcomes of resolve_device() */
#define RESOLVE_NO_MATCH 0   /* no card matched; caller passes the name to ALSA unchanged */
#define RESOLVE_OK 1         /* matched; *hw_out and *desc_out are allocated */
#define RESOLVE_ERROR (-1)   /* ambiguous, or the matched card has no playable device */

/* Resolve a human-friendly device name (e.g. "Schiit", "Modi") to an
 * ALSA "hw:C,D" string by case-insensitive substring matching against
 * each sound card's short id and long description.  A name matching
 * exactly one card selects that card's lowest-numbered playback-capable
 * PCM device.  Names matching several cards list the candidates on
 * stderr and return RESOLVE_ERROR.  Names containing ':' are ALSA
 * syntax and are never resolved here; the caller passes those through
 * unchanged, as it does names that match no card (so "default",
 * "front", "null", and user-defined config aliases keep working). */
static int resolve_device(const char *name, char **hw_out, char **desc_out)
{
	struct {
		int card;
		char *id;
		char *longname;
	} m[16];
	int nmatch = 0;

	int card = -1;
	while (snd_card_next(&card) == 0 && card >= 0) {
		char *id = NULL, *longname = NULL;
		snd_card_get_name(card, &id);
		snd_card_get_longname(card, &longname);
		int hit = (id && str_contains_ci(id, name)) ||
			  (longname && str_contains_ci(longname, name));
		if (hit) {
			if (nmatch < (int)(sizeof(m) / sizeof(m[0]))) {
				m[nmatch].card = card;
				m[nmatch].id = id ? xstrdup(id) : xstrdup("");
				m[nmatch].longname =
					longname ? xstrdup(longname) : xstrdup("");
			}
			nmatch++;
		}
		free(id);
		free(longname);
	}

	if (nmatch == 0)
		return RESOLVE_NO_MATCH;

	if (nmatch > 1) {
		fprintf(stderr, "aphid: device '%s' matches %d sound cards:\n",
			name, nmatch);
		for (int i = 0; i < nmatch; i++) {
			if (i < (int)(sizeof(m) / sizeof(m[0]))) {
				fprintf(stderr, "aphid:   %d: %s (%s)\n",
					m[i].card, m[i].id, m[i].longname);
				free(m[i].id);
				free(m[i].longname);
			}
		}
		fprintf(stderr, "aphid: use a more specific name, or an "
			"explicit ALSA name (e.g. hw:3,0)\n");
		return RESOLVE_ERROR;
	}

	/* find the lowest-numbered playback-capable PCM device */
	char candidate[64];
	for (int d = 0; d < 32; d++) {
		snd_pcm_t *pcm;
		snprintf(candidate, sizeof(candidate), "hw:%d,%d",
			 m[0].card, d);
		if (snd_pcm_open(&pcm, candidate,
				 SND_PCM_STREAM_PLAYBACK, 0) == 0) {
			snd_pcm_close(pcm);
			*hw_out = xstrdup(candidate);
			*desc_out = xstrdup(m[0].longname[0] ? m[0].longname
							     : m[0].id);
			free(m[0].id);
			free(m[0].longname);
			return RESOLVE_OK;
		}
	}

	fprintf(stderr, "aphid: card %d ('%s') has no playable PCM device\n",
		m[0].card, m[0].id);
	free(m[0].id);
	free(m[0].longname);
	return RESOLVE_ERROR;
}

/* Configuration currently applied to the persistent PCM handle, plus
 * the native parameters of the file that produced it.  The next file
 * can continue on the live stream exactly when its native
 * rate/format/channels match the recorded ones: the device-selection
 * logic below is deterministic, so identical file parameters always
 * map to identical hardware parameters, and no capability queries are
 * needed to decide this.
 *
 * Queries must never run against an already-configured handle: on
 * alsa-lib 1.2.x, snd_pcm_hw_params_test_rate() against a handle that
 * has had hw_params() applied accepts only the currently applied rate
 * and rejects every other rate the hardware supports (verified
 * empirically against a Schiit Modi 3), which would corrupt rate
 * selection.  All queries therefore happen on a freshly opened
 * handle. */
typedef struct {
	int valid;             /* nonzero while the handle is open+configured */
	/* native parameters of the file that produced this config */
	int file_rate;
	snd_pcm_format_t file_fmt;
	int file_channels;
	/* what the device actually runs at */
	int rate;
	snd_pcm_format_t fmt;
	int channels;
} applied_cfg;

/* Print what the device is actually running at.  `got` is the rate the
 * hardware parameters resolved to (0 if unknown); `rate` is the file's
 * rate, so a mismatch means the file was resampled. */
static void report_device_cfg(const char *device, unsigned int got,
			      snd_pcm_format_t fmt, int rate, int channels)
{
	const char *fname = snd_pcm_format_name(fmt);
	if (got == 0) {
		printf("  device    : %s, %d ch, %s\n",
		       device, channels, fname);
	} else if ((int)got != rate) {
		printf("  device    : %s @ %u Hz "
		       "(resampled from %d Hz), %d ch, %s\n",
		       device, got, rate, channels, fname);
	} else {
		printf("  device    : %s @ %u Hz, %d ch, %s\n",
		       device, got, channels, fname);
	}
}

/* Configure the PCM handle for the given sample rate and channel
 * count.  With allow_resample == 0 the hardware must support the
 * exact sample rate; otherwise an error is raised rather than silently
 * resampling.  With allow_resample != 0, a rate the device cannot run at
 * is resampled to: first the smallest integer multiple of the file's
 * rate that the device supports, then the nearest supported rate as a
 * last resort.  Sample format: native_fmt is used when the device
 * supports that exact format, otherwise S16_LE is used (the caller's
 * resampler performs the conversion).
 *
 * Handle lifecycle: if the live handle is already configured for a file
 * with identical native parameters (per *cfg), it is reused as-is —
 * writing simply continues on the live stream (the previous track's
 * buffered audio is preserved for a zero-gap handoff); no hardware
 * parameter change, no device restart, no audible gap.  Otherwise the
 * old handle is closed and a fresh one opened and configured; the gap
 * that entails is acceptable because it
 * only occurs when the file parameters actually change (in practice,
 * between albums).  All capability queries run on the fresh handle,
 * never on a configured one (see the applied_cfg comment).
 *
 * The caller owns *pcm_io and closes it.  Returns 0 on success (chosen
 * format in *chosen_fmt_out), negative on error. */
static int configure_pcm(snd_pcm_t **pcm_io, applied_cfg *cfg,
			 const char *device, int rate, int channels,
			 int allow_resample, snd_pcm_format_t native_fmt,
			 snd_pcm_format_t *chosen_fmt_out)
{
	snd_pcm_t *pcm = *pcm_io;
	snd_pcm_hw_params_t *hw = NULL;
	snd_pcm_uframes_t buffer_frames = 0;
	int err;
	int reported = 0;
	/* The channel count the caller requested, before any device
	 * fallback below may change `channels`.  This — not the effective
	 * count — is what identifies the file's native parameters, so a
	 * mono file that fell back to stereo still matches the next mono
	 * file. */
	int req_channels = channels;

	/* Same native parameters as the previous track: the live endpoint
	 * already runs the right configuration (device selection is
	 * deterministic), so keep it and keep writing — no hardware
	 * parameter change, no device restart.  In overlapped (gapless)
	 * mode the previous track's audio may still be buffered in the
	 * device, so the stream must NOT be dropped or re-prepared; that
	 * would discard the underrun-proof tail and reopen the gap.  Only
	 * when the stream has gone idle (drained after a parameter change,
	 * or never started) does it need a fresh prepare before writing. */
	if (cfg->valid && cfg->file_rate == rate &&
	    cfg->file_fmt == native_fmt && cfg->file_channels == channels) {
		snd_pcm_state_t st = snd_pcm_state(pcm);
		if (st != SND_PCM_STATE_RUNNING &&
		    st != SND_PCM_STATE_PREPARED) {
			snd_pcm_drop(pcm);   /* EINVAL/EBADFD when idle: harmless */
			err = snd_pcm_prepare(pcm);
			if (err < 0) {
				fprintf(stderr,
					"aphid: cannot prepare device '%s': %s\n",
					device, snd_strerror(err));
				return err;
			}
		}
		report_device_cfg(device, (unsigned int)cfg->rate,
				  cfg->fmt, rate, cfg->channels);
		*chosen_fmt_out = cfg->fmt;
		return 0;
	}

	/* Parameters changed, or nothing is usable yet.  A handle that is
	 * open but was never configured (first file, or a previous
	 * selection failure) can be queried and configured directly —
	 * the capability distortion only affects handles with hardware
	 * parameters already applied.  Anything else is torn down: a
	 * second open of the same device is refused with EBUSY while one
	 * is held, and a configured handle gives untrustworthy query
	 * results, so close it and open a fresh one. */
	if (pcm && cfg->valid) {
		snd_pcm_close(pcm);
		*pcm_io = NULL;
		pcm = NULL;
	}
	if (!pcm) {
		err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
		if (err < 0) {
			fprintf(stderr, "aphid: cannot open device '%s': %s\n",
				device, snd_strerror(err));
			return err;
		}
		*pcm_io = pcm;
	}

	snd_pcm_hw_params_alloca(&hw);
	err = snd_pcm_hw_params_any(pcm, hw);
	if (err < 0)
		goto fail;

	err = snd_pcm_hw_params_set_access(pcm, hw,
					   SND_PCM_ACCESS_RW_INTERLEAVED);
	if (err < 0)
		goto fail;

	/* Use the file's native bit depth when the device supports that
	 * exact format; otherwise fall back to 16-bit.  (hw: devices have
	 * no plug layer, so the conversion is done in libswresample.) */
	snd_pcm_format_t fmt = native_fmt;
	if (fmt != SND_PCM_FORMAT_S16_LE &&
	    snd_pcm_hw_params_test_format(pcm, hw, fmt) != 0) {
		fprintf(stderr,
			"aphid: device '%s' does not support %s; falling "
			"back to S16_LE\n",
			device, snd_pcm_format_name(fmt));
		fmt = SND_PCM_FORMAT_S16_LE;
	}

	err = snd_pcm_hw_params_set_format(pcm, hw, fmt);
	if (err < 0)
		goto fail;

	/* Prefer the file's channel count; fall back to stereo. */
	err = snd_pcm_hw_params_set_channels(pcm, hw, channels);
	if (err < 0) {
		fprintf(stderr,
			"aphid: device '%s' rejected %d channel(s), "
			"falling back to stereo\n", device, channels);
		err = snd_pcm_hw_params_set_channels(pcm, hw, 2);
		if (err < 0)
			goto fail;
		channels = 2;
	}

	/* Select the rate the device will run at:
	 *  1. the file's exact rate, if the device supports it;
	 *  2. with -R: the smallest integer multiple of the file's rate
	 *     that the device supports (an integer ratio resamples far
	 *     more cleanly than an arbitrary one, e.g. 2x = 88.2 kHz
	 *     for a 44.1 kHz file, versus 48 kHz's 160:147);
	 *  3. with -R: failing that, the nearest supported rate;
	 *  4. without -R: refuse, since the device must then run at the
	 *     file's exact rate. */
	err = snd_pcm_hw_params_set_rate_resample(pcm, hw,
						  allow_resample ? 1 : 0);
	if (err < 0)
		goto fail;

	unsigned int chosen = 0;
	unsigned int want;
	int dir = 0;

	if (snd_pcm_hw_params_test_rate(pcm, hw, (unsigned int)rate, 0) == 0) {
		chosen = (unsigned int)rate;
	} else if (allow_resample) {
		chosen = find_integer_multiple(pcm, hw, rate);
		if (chosen) {
			fprintf(stderr,
				"aphid: device '%s' cannot run at %d Hz; "
				"resampling to %u Hz (%ux the file rate)\n",
				device, rate, chosen,
				chosen / (unsigned)rate);
		} else {
			/* no integer multiple available: nearest rate */
			want = (unsigned int)rate;
			err = snd_pcm_hw_params_set_rate_near(pcm, hw,
							      &want, &dir);
			if (err < 0)
				goto fail;
			chosen = want;
			fprintf(stderr,
				"aphid: device '%s' cannot run at %d Hz and "
				"supports no integer multiple of it; "
				"resampling to nearest supported rate %u Hz\n",
				device, rate, chosen);
		}
	} else {
		/* exact rate required: report closest for diagnostics */
		want = (unsigned int)rate;
		snd_pcm_hw_params_set_rate_near(pcm, hw, &want, &dir);
		fprintf(stderr,
			"aphid: device '%s' cannot run at %d Hz "
			"(closest supported: %u Hz); use -R to allow "
			"resampling (integer multiples preferred)\n",
			device, rate, want);
		err = -EINVAL;
		reported = 1;
		goto fail;
	}

	/* Apply the chosen rate. */
	want = chosen;
	err = snd_pcm_hw_params_set_rate_near(pcm, hw, &want, &dir);
	if (err < 0)
		goto fail;
	if (want != chosen) {
		fprintf(stderr,
			"aphid: internal error: rate %u Hz was reported "
			"available but could not be set\n", chosen);
		err = -EINVAL;
		goto fail;
	}

	/* Buffer sizing: use as much of the device's available buffer as
	 * fits within one second.  A large buffer widens the window in
	 * which the next track's decoder can be opened while the device is
	 * still playing this track's tail (the gapless handoff), and it
	 * absorbs scheduling jitter and storage stalls without underruns.
	 * The one-second cap keeps latency and memory bounded on devices
	 * whose maximum buffer is larger still.
	 *
	 * The device's own maximum is read from its hardware constraints
	 * (get_buffer_size_max, already refined for the rate/format/channels
	 * set above), so the policy is device-independent rather than tuned
	 * to any particular hardware: devices with a small maximum simply get
	 * that maximum, devices with a large one get one second.  If the
	 * constraint cannot be read we fall back to requesting one second and
	 * let set_buffer_size_near() clamp to whatever the driver accepts. */
	snd_pcm_uframes_t one_second = (snd_pcm_uframes_t)chosen; /* frames/s */
	snd_pcm_uframes_t maxbuf = 0;
	if (snd_pcm_hw_params_get_buffer_size_max(hw, &maxbuf) == 0 &&
	    maxbuf > 0 && maxbuf < one_second)
		one_second = maxbuf;
	buffer_frames = one_second;
	snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer_frames);

	err = snd_pcm_hw_params(pcm, hw);
	if (err < 0) {
		fprintf(stderr, "aphid: cannot apply hw params to '%s': %s\n",
			device, snd_strerror(err));
		goto fail;
	}

	cfg->valid = 1;
	cfg->file_rate = rate;
	cfg->file_fmt = native_fmt;
	cfg->file_channels = req_channels;
	cfg->rate = (int)chosen;
	cfg->fmt = fmt;
	cfg->channels = channels;

	{
		unsigned int got = 0;
		int gdir = 0;
		if (snd_pcm_hw_params_get_rate(hw, &got, &gdir) != 0)
			got = 0;
		report_device_cfg(device, got, fmt, rate, channels);
	}
	*chosen_fmt_out = fmt;
	return 0;

fail:
	if (err < 0 && !reported)
		fprintf(stderr, "aphid: ALSA setup failed: %s\n",
			snd_strerror(err));
	return err < 0 ? err : -1;
}

/* Write `nframes` interleaved frames (nch channels, bps bytes per
 * sample) from `buf` to the device, recovering from xruns and resumes.
 * Returns 0 on success, 1 if stopped by a signal, negative on error. */
static int write_pcm(snd_pcm_t *pcm, const uint8_t *buf,
		     snd_pcm_uframes_t nframes, int nch, int bps)
{
	snd_pcm_uframes_t offset = 0;

	while (offset < nframes) {
		snd_pcm_sframes_t w = snd_pcm_writei(
			pcm, (const char *)buf + offset * nch * (size_t)bps,
			nframes - offset);
		if (w >= 0) {
			offset += (snd_pcm_uframes_t)w;
			continue;
		}
		if (w == -EPIPE) {              /* xrun */
			fprintf(stderr, "aphid: xrun, recovering\n");
			snd_pcm_recover(pcm, (int)w, 1);
			continue;
		}
		if (w == -ESTRPIPE) {           /* suspended */
			while ((w = snd_pcm_resume(pcm)) == -EAGAIN)
				;              /* retry until resolved */
			if (w < 0) {
				fprintf(stderr, "aphid: resume failed: %s\n",
					snd_strerror((int)w));
				return (int)w;
			}
			continue;
		}
		if (g_stop)
			return 1;           /* interrupted by user */
		fprintf(stderr, "aphid: write error: %s\n",
			snd_strerror((int)w));
		return (int)w;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* playback pipeline                                                   */
/* ------------------------------------------------------------------ */

/* The channel count aphid requests from the device for a file with
 * `nch` decoded channels: 1 or 2 pass through, everything else is
 * downmixed to stereo by the resampler.  Shared by the device setup
 * and the gapless-lookahead comparison so both agree on what a file's
 * "native" channel count means. */
static int requested_channels(int nch)
{
	return (nch >= 1 && nch <= 2) ? nch : 2;
}

/* One playlist entry plus its decode state.  A track is opened before
 * its audio is played and released afterwards; while open it owns
 * nothing of the PCM device (configure_pcm() governs that), so the next
 * track can be opened — and its decoder warmed — while the current
 * track's audio is still buffered in the device.  That overlap is what
 * makes the handoff between same-parameter files gapless. */
typedef struct {
	const char *path;
	AVFormatContext *ictx;
	const AVCodec *codec;
	AVCodecContext *ctx;
	SwrContext *swr;
	AVFrame *frame;
	AVPacket *pkt;
	AVChannelLayout out_layout;
	uint8_t *cvt_buf;
	size_t cvt_cap_frames;
	enum AVSampleFormat out_fmt;
	snd_pcm_format_t chosen_fmt;
	int out_channels;
	int bps;
	int astream;
	int swr_ready;
} track;

/* Release everything a track owns.  Safe on a zeroed or partially
 * opened track. */
static void track_clear(track *t)
{
	swr_free(&t->swr);
	av_channel_layout_uninit(&t->out_layout);
	free(t->cvt_buf);
	av_frame_free(&t->frame);
	av_packet_free(&t->pkt);
	avcodec_free_context(&t->ctx);
	avformat_close_input(&t->ictx);
	memset(t, 0, sizeof(*t));
}

/* Open the demuxer and decoder for one playlist entry and configure the
 * device for it via configure_pcm().  None of this touches the live PCM
 * stream's buffered audio: an identical-parameter track simply continues
 * writing, and a changed-parameter track reconfigures only after the
 * caller has drained the previous track.  Returns 0 on success,
 * negative on error (the track is released in either failure case). */
static int track_open(track *t, const char *path, snd_pcm_t **pcm_io,
		      const char *device, int allow_resample,
		      applied_cfg *cfg)
{
	int err;

	t->path = path;

	err = avformat_open_input(&t->ictx, path, NULL, NULL);
	if (err < 0) {
		char buf[AV_ERROR_MAX_STRING_SIZE];
		av_make_error_string(buf, sizeof(buf), err);
		fprintf(stderr, "aphid: cannot open '%s': %s\n", path, buf);
		track_clear(t);
		return -1;
	}

	err = avformat_find_stream_info(t->ictx, NULL);
	if (err < 0) {
		fprintf(stderr, "aphid: cannot probe '%s'\n", path);
		goto fail;
	}

	t->astream = av_find_best_stream(t->ictx, AVMEDIA_TYPE_AUDIO, -1, -1,
					 &t->codec, 0);
	if (t->astream < 0) {
		fprintf(stderr, "aphid: no audio stream in '%s'\n", path);
		goto fail;
	}
	AVStream *st = t->ictx->streams[t->astream];
	const AVCodecParameters *par = st->codecpar;

	if (par->sample_rate <= 0) {
		fprintf(stderr, "aphid: '%s' has no sample rate\n", path);
		goto fail;
	}

	print_metadata(t->ictx, par, path);

	t->ctx = avcodec_alloc_context3(t->codec);
	if (!t->ctx) {
		fprintf(stderr, "aphid: out of memory\n");
		goto fail;
	}
	err = avcodec_parameters_to_context(t->ctx, par);
	if (err < 0)
		goto fail;
	t->ctx->pkt_timebase = st->time_base;

	err = avcodec_open2(t->ctx, t->codec, NULL);
	if (err < 0) {
		char buf[AV_ERROR_MAX_STRING_SIZE];
		av_make_error_string(buf, sizeof(buf), err);
		fprintf(stderr, "aphid: cannot open decoder for '%s': %s\n",
			path, buf);
		goto fail;
	}

	t->frame = av_frame_alloc();
	t->pkt = av_packet_alloc();
	if (!t->frame || !t->pkt)
		goto fail;

	/* Use the file's channel count when it is 1 or 2; everything else
	 * is downmixed to stereo by the resampler. */
	t->out_channels = requested_channels(par->ch_layout.nb_channels);

	err = configure_pcm(pcm_io, cfg, device, par->sample_rate,
			    t->out_channels, allow_resample,
			    native_alsa_fmt(par->format), &t->chosen_fmt);
	if (err < 0)
		goto fail;

	/* The resampler's output format must match the device format so
	 * that no precision is lost beyond the device's own limits. */
	t->out_fmt = alsa_to_av_fmt(t->chosen_fmt);
	t->bps = av_get_bytes_per_sample(t->out_fmt);

	av_channel_layout_default(&t->out_layout, t->out_channels);
	return 0;

fail:
	track_clear(t);
	return -1;
}

/* Convert one decoded frame to the device format and write it.  Returns
 * 0 on success, 1 if stopped by a signal, negative on error. */
static int write_converted(track *t, const AVFrame *frame,
			   snd_pcm_t *pcm)
{
	if (!t->swr_ready) {
		/* Lazily build the resampler from the real frame
		 * properties (sample format may differ from the stream
		 * parameters, e.g. for some decoders). */
		AVChannelLayout in_layout = frame->ch_layout;
		if (in_layout.order == AV_CHANNEL_ORDER_UNSPEC &&
		    in_layout.nb_channels > 0)
			av_channel_layout_default(&in_layout,
						  in_layout.nb_channels);

		int err = swr_alloc_set_opts2(&t->swr, &t->out_layout,
					      t->out_fmt, frame->sample_rate,
					      &in_layout, frame->format,
					      frame->sample_rate, 0, NULL);
		if (err < 0 || !t->swr) {
			fprintf(stderr,
				"aphid: cannot create resampler\n");
			return -1;
		}
		err = swr_init(t->swr);
		if (err < 0) {
			fprintf(stderr,
				"aphid: cannot init resampler\n");
			return -1;
		}
		t->swr_ready = 1;

		/* conversion buffer: a bit more than one frame of
		 * interleaved output at the device's format */
		t->cvt_cap_frames = (size_t)frame->nb_samples + 64;
		t->cvt_buf = xmalloc(t->cvt_cap_frames *
				     (size_t)t->out_channels *
				     (size_t)t->bps);
	}

	uint8_t *out_ptrs[1] = { t->cvt_buf };
	int converted = swr_convert(t->swr, out_ptrs,
				    (int)t->cvt_cap_frames,
				    (const uint8_t **)frame->extended_data,
				    frame->nb_samples);
	if (converted < 0) {
		fprintf(stderr, "aphid: conversion error\n");
		return -1;
	}
	if (converted > 0) {
		int w = write_pcm(pcm, t->cvt_buf,
				  (snd_pcm_uframes_t)converted,
				  t->out_channels, t->bps);
		if (w != 0)
			return w;
	}
	return 0;
}

/* Flush the decoder (delayed frames) and the resampler (internal
 * delay), writing everything that comes out.  This emits the track's
 * final samples without touching the device stream: no drain happens
 * here, so a gapless handoff can follow immediately.  Returns 0 on
 * success, 1 if stopped by a signal, negative on error. */
static int track_flush(track *t, snd_pcm_t *pcm)
{
	if (g_stop)
		return 0;

	avcodec_send_frame(t->ctx, NULL);      /* signal end of input */
	while (1) {
		int err = avcodec_receive_frame(t->ctx, t->frame);
		if (err == AVERROR_EOF || err == AVERROR(EAGAIN))
			break;
		if (err < 0)
			return err;
		if (!t->swr_ready)
			continue;

		int w = write_converted(t, t->frame, pcm);
		av_frame_unref(t->frame);
		if (w != 0)
			return w;
	}

	/* drain the resampler's internal delay */
	if (t->swr_ready) {
		while (1) {
			uint8_t *out_ptrs[1] = { t->cvt_buf };
			int converted = swr_convert(t->swr, out_ptrs,
						    (int)t->cvt_cap_frames,
						    NULL, 0);
			if (converted <= 0)
				break;
			int w = write_pcm(pcm, t->cvt_buf,
					  (snd_pcm_uframes_t)converted,
					  t->out_channels, t->bps);
			if (w != 0)
				return w;
		}
	}
	return 0;
}

/* Decode one track to completion, writing its samples to the device.
 * Returns 0 on success, 42 if interrupted by the user, negative on
 * error.  On success the track's samples are queued but NOT drained —
 * the caller decides whether the stream continues (gapless handoff) or
 * drains (parameter change or end of playlist). */
static int track_play(track *t, snd_pcm_t *pcm)
{
	int stopped = 0;

	while (!g_stop) {
		int err = av_read_frame(t->ictx, t->pkt);
		if (err < 0)
			break;                  /* EOF or read error */

		if (t->pkt->stream_index != t->astream) {
			av_packet_unref(t->pkt);
			continue;
		}

		err = avcodec_send_packet(t->ctx, t->pkt);
		av_packet_unref(t->pkt);
		if (err < 0 && err != AVERROR(EAGAIN))
			return err;

		while (!g_stop) {
			err = avcodec_receive_frame(t->ctx, t->frame);
			if (err == AVERROR(EAGAIN) || err == AVERROR_EOF)
				break;
			if (err < 0)
				return err;

			int w = write_converted(t, t->frame, pcm);
			av_frame_unref(t->frame);
			if (w == 1) {
				stopped = 1;
				break;
			}
			if (w < 0)
				return w;
		}

		if (stopped || g_stop)
			break;
	}

	if (!stopped && !g_stop) {
		int w = track_flush(t, pcm);
		if (w != 0)
			return w == 1 ? 42 : w;
	}
	return (stopped || g_stop) ? 42 : 0;
}

/* True when the next playlist entry's probed native parameters match
 * the configuration currently applied to the device — i.e. when its
 * audio can continue on the live stream instead of forcing a
 * close/reopen.  Unprobed parameters (rate 0) never match. */
static int params_match_cfg(const file_info *f, const applied_cfg *cfg)
{
	return cfg->valid &&
	       f->sample_rate == cfg->file_rate &&
	       native_alsa_fmt(f->format) == cfg->file_fmt &&
	       requested_channels(f->channels) == cfg->file_channels;
}

/* Play the whole playlist through one persistent PCM handle with
 * overlapped decoding: when the next entry's native parameters match
 * the live configuration, its decoder is opened while the current
 * track's audio is still buffered in the device, and its samples are
 * written straight onto the same stream — no drain, no reconfigure, no
 * gap.  When parameters change (in practice, between albums) the
 * current track is drained first so it plays out completely, then the
 * device is closed, reopened, and reconfigured; that gap is inherent
 * to the parameter change and accepted by design.  The stream is
 * drained exactly once more at the end of the playlist.
 *
 * Returns 0 on success, 1 on a per-file error (remaining files still
 * play), 42 if interrupted by the user.  *pcm_io is updated in place:
 * configure_pcm() may close and reopen the device, and the caller owns
 * (and closes) whichever handle results. */
static int play_playlist(const file_info *files, size_t nfiles,
			 snd_pcm_t **pcm_io, const char *devname,
			 int allow_resample, applied_cfg *cfg)
{
	int rc = 0;
	snd_pcm_t *pcm = *pcm_io;

	for (size_t i = 0; i < nfiles; i++) {
		if (g_stop) {
			rc = 42;
			break;
		}

		track t = { 0 };
		if (track_open(&t, files[i].path, &pcm, devname,
			       allow_resample, cfg) < 0) {
			/* The failed file wrote nothing; let the
			 * previous track finish if we skipped its
			 * drain — unless the user just interrupted, in
			 * which case stop at once (the stream is
			 * dropped when the handle is closed). */
			if (pcm && !g_stop)
				snd_pcm_drain(pcm);
			rc = 1;
			continue;
		}

		/* Lookahead: can the NEXT entry continue on the stream
		 * this track just configured?  Evaluated after
		 * track_open() so cfg describes the live configuration;
		 * deciding it now (before the track finishes playing)
		 * lets the drain be skipped entirely when the handoff
		 * is gapless. */
		int cont_next = (i + 1 < nfiles) &&
				params_match_cfg(&files[i + 1], cfg);

		int r = track_play(&t, pcm);
		track_clear(&t);

		if (r == 42) {
			/* Stop at once: with a one-second buffer,
			 * draining would keep playing the buffered tail
			 * for up to a second after the keypress.  The
			 * parameter-change and end-of-playlist drains
			 * are untouched, so tracks still play out
			 * completely across those boundaries. */
			if (pcm)
				snd_pcm_drop(pcm);
			fprintf(stderr, "aphid: interrupted\n");
			rc = 42;
			break;
		}
		if (r != 0) {
			if (pcm && !g_stop)
				snd_pcm_drain(pcm);
			rc = 1;   /* keep going with the remaining files */
			continue;
		}

		printf("\n");

		if (!cont_next) {
			/* Parameter change ahead (or end of playlist):
			 * let this track play out before the device is
			 * reconfigured (or the run ends). */
			snd_pcm_drain(pcm);
		}
		/* else: the next track's decoder opens now, while this
		 * track's audio is still in the device buffer; its
		 * samples follow on the same stream — zero-byte gap. */
	}

	*pcm_io = pcm;
	return rc;
}
/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-d DEVICE] [-R] [-l] [-h] PATH\n"
		"\n"
		"Plays every audio file in PATH (or the single file PATH),\n"
		"configuring the ALSA device to the file's sample rate.\n"
		"\n"
		"  PATH     directory of audio files, or a single audio file\n"
		"  -d DEV   ALSA device (default: \"default\"), e.g. hw:1,0\n"
		"           or a name like \"Schiit\": a value without ':'\n"
		"           is matched case-insensitively as a substring\n"
		"           of a sound card's name or description\n"
		"  -R       allow resampling if the device cannot run at\n"
		"           the file's exact sample rate; the smallest\n"
		"           integer multiple of the file rate is preferred\n"
		"           over the nearest supported rate\n"
		"  -l       list audio files found in PATH and exit\n"
		"  -h       show this help\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *device = "default";
	int allow_resample = 0;
	int list_only = 0;
	int opt;

	/* FFmpeg logs warnings and informational messages (e.g. "timescale
	 * not set" while probing some ALAC files) that are noise for a
	 * player CLI; report only errors. */
	av_log_set_level(AV_LOG_ERROR);

	while ((opt = getopt(argc, argv, "d:Rlh")) != -1) {
		switch (opt) {
		case 'd':
			device = optarg;
			break;
		case 'R':
			allow_resample = 1;
			break;
		case 'l':
			list_only = 1;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (optind >= argc) {
		fprintf(stderr, "aphid: missing PATH\n\n");
		usage(argv[0]);
		return 1;
	}

	signal(SIGINT, on_sigint);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* Resolve human-friendly device names ("Schiit", "Modi") to ALSA
	 * hw: strings.  Names containing ':' or matching no sound card
	 * pass through to ALSA unchanged, so "default", "null", and
	 * user-defined config aliases keep working. */
	char *resolved_dev = NULL;
	char *dev_desc = NULL;
	const char *devname = device;
	if (!strchr(device, ':')) {
		int r = resolve_device(device, &resolved_dev, &dev_desc);
		if (r == RESOLVE_ERROR)
			return 1;
		if (r == RESOLVE_OK) {
			devname = resolved_dev;
			fprintf(stderr, "aphid: device '%s' -> '%s' (%s)\n",
				device, resolved_dev, dev_desc);
		}
	}

	file_info *files = NULL;
	size_t nfiles = 0;
	/* warm the page cache for playback, but not for -l listings */
	if (collect_files(argv[optind], !list_only, &files, &nfiles) < 0)
		return 1;

	if (nfiles == 0) {
		fprintf(stderr, "aphid: no audio files found in %s\n",
			argv[optind]);
		return 2;
	}

	if (list_only) {
		for (size_t i = 0; i < nfiles; i++)
			printf("%s\n", files[i].path);
		for (size_t i = 0; i < nfiles; i++) {
			free(files[i].path);
			free(files[i].album);
		}
		free(files);
		free(resolved_dev);
		free(dev_desc);
		return 0;
	}

	printf("aphid: %zu file(s), device '%s'%s\n\n", nfiles, devname,
	       allow_resample ? " (resampling allowed)" : "");

	/* Open the device once for the whole run; play_playlist() reuses
	 * the live endpoint between files with identical native
	 * parameters (overlapped decode, zero-byte gap), and reopens it
	 * when they change. */
	snd_pcm_t *pcm = NULL;
	int serr = snd_pcm_open(&pcm, devname, SND_PCM_STREAM_PLAYBACK, 0);
	if (serr < 0) {
		fprintf(stderr, "aphid: cannot open device '%s': %s\n",
			devname, snd_strerror(serr));
		return 1;
	}
	applied_cfg cfg = { 0 };

	int rc = play_playlist(files, nfiles, &pcm, devname,
			       allow_resample, &cfg);

	if (pcm)
		snd_pcm_close(pcm);

	for (size_t i = 0; i < nfiles; i++) {
		free(files[i].path);
		free(files[i].album);
	}
	free(files);
	free(resolved_dev);
	free(dev_desc);
	return rc;
}