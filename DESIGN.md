# aphid design document

This document describes the design goals, architecture, and implementation
details of `aphid`.  User-facing documentation (usage, options, exit codes)
lives in [README.md](README.md).  All function and type names below refer to
`aphid.c`, the program's single translation unit.


## Goals

The program is built around a small set of explicit goals, each of which
constrains the implementation:

1. **Bit-perfect delivery whenever possible.**  The device is configured at
   the file's own sample rate; no resampling is performed unless explicitly
   requested with `-R`.  Sample formats are passed through at native
   resolution when the device supports the exact format.
2. **Gapless playback for same-parameter files.**  Consecutive files with
   identical sample rate, sample format, and channel count play back with
   zero-byte gaps between them.
3. **Auditability.**  The program is a single C file with no configuration
   files, no state, and no runtime dependencies beyond ALSA and FFmpeg.  The
   intent is that the control flow from `main()` to the ALSA write calls can
   be read end-to-end in one sitting.
4. **Device independence.**  Policies (buffer sizing, format selection, rate
   selection) are derived from the device's own reported hardware
   constraints, never tuned to a specific DAC or class of hardware.
5. **Predictable failure.**  Ambiguity or unsupported parameters produce
   explicit diagnostics and a non-zero exit, never a silent fallback that
   changes what the user asked for.

Non-goals, stated plainly in the README: playback controls, output mixing,
volume control, graphics, network streaming, and playlist persistence.  The
program plays files and does nothing else.


## Dependencies and environment

- **ALSA (`libasound`)** for device access.  The program speaks to hardware
  directly (`snd_pcm_open` etc.); it deliberately does not go through the
  `plug`/`dmix` layers, performing any needed conversion itself in
  libswresample.  This keeps the device configuration visible and exact:
  what `aphid` reports is what the hardware runs at.
- **FFmpeg (`libavformat`, `libavcodec`, `libavutil`, `libswresample`)**
  for demuxing, decoding, and resampling.  FFmpeg's logging is silenced to
  error level at startup so that only genuine problems appear.
- A **single-file build** (`make`, backed by `pkg-config`); no build system
  beyond that.

The target platform is Linux; ALSA is assumed present.  No other OS is
supported or intended to be.


## Data model

Three structures carry all state:

- **`file_info`** — one playlist entry: path, lowercased album tag, track
  number, and the file's *probed* native parameters (sample rate,
  `AVSampleFormat`, channel count).  The parameters are probed during
  collection (`collect_files`) so the gapless-handoff lookahead can be
  evaluated before the current track's device buffer drains; zero/`NONE`
  values mean "unknown" and never trigger a handoff.
- **`applied_cfg`** — memoization of the device's live configuration: the
  *native* parameters of the file that produced the current configuration
  (`file_rate`, `file_fmt`, `file_channels`) alongside what the hardware is
  actually running at (`rate`, `fmt`, `channels`), plus a `valid` flag.
  Keeping the native and effective parameters separate is what makes
  same-parameter detection correct even when a fallback occurred (see
  *Channel policy* below).
- **`track`** — one file's decode state: `AVFormatContext`, codec context,
  `SwrContext` resampler, frame/packet buffers, conversion buffer, and the
  output format/channel count the device was configured with.  A track is
  opened, played, and released strictly one at a time.

The playlist itself is a flat array of `file_info` produced by
`collect_files()` and consumed by `play_playlist()`.


## Playlist collection and ordering

`collect_files()` handles both argument forms: a regular file becomes a
one-entry playlist with no sorting; a directory is scanned for entries whose
extension is in the supported set (21 extensions, checked by
`is_audio_ext()`), skipping dotfiles and non-regular files.

For each file, one probe pass (`avformat_open_input` +
`avformat_find_stream_info`) extracts:

- the `album` tag (lowercased for case-insensitive grouping),
- the `track` tag, falling back to `tracknumber`,
- the best audio stream's sample rate, format, and channel count.

Probe failure is non-fatal: the file sorts as having no album, and unknown
parameters simply never match, so the handoff logic degrades to the
always-gap path for that file.

Immediately after each probe, the file is read fully into the kernel's page
cache in 1 MiB chunks through one reusable buffer (`warm_file_cache`).  The
cost is paid at collection time — while the probe pass has already touched
the file's headers — rather than during playback, so playback reads are
served from memory and cannot block on storage mid-track.  Warming is
skipped for `-l` (listing), which never plays anything.

Sorting (`cmp_file_info`) orders files by:

1. album tag — files with no album tag come first;
2. track number within each album group — the tag parser (`parse_track_number`)
   accepts `3`, `03`, and `3/12` (track/total) forms; missing or unparseable
   track numbers sort last within the group;
3. natural filename order (`natural_cmp`) as the final tie-breaker, so
   `track2` precedes `track10`.

Because sorting consumes only probed metadata, and the probed parameters are
retained in `file_info`, one collection pass serves both ordering and the
gapless lookahead.


## Device resolution

`resolve_device()` maps the `-d` argument to an ALSA device string:

- A value containing `:` (e.g. `hw:3,0`, `plughw:2,0`) is explicit ALSA
  syntax and is passed through unchanged, never subject to card matching.
- Otherwise the value is matched case-insensitively as a substring of each
  sound card's id and long description (enumerated via `snd_card_next`,
  `snd_card_get_name`, `snd_card_get_longname` — the newer `snd_card_list`
  API is not present in all alsa-lib versions).  Exactly one match resolves
  to that card's first playback device; more than one match lists the
  candidates and exits with an error, since guessing between ambiguous
  matches would violate the predictability goal.
- Zero matches pass the value to ALSA unchanged, which is what preserves
  `default`, `null`, and user-defined `~/.asoundrc` aliases.

The resolved device (and, when a friendly name was given, the mapping) is
printed before playback so the user can see what was chosen.


## Device configuration policy

`configure_pcm()` owns all hardware-parameter decisions.  It is called from
`track_open()` for every file, and its fast path (identical parameters to
the live configuration) returns immediately without touching the device.

**Sample rate.**  The file's exact rate is verified with
`snd_pcm_hw_params_test_rate()` and used if supported.  With `-R`, the next
choice is the *smallest integer multiple* of the file's rate that the device
supports (`find_integer_multiple`, searching k = 2 … 16, stopped early by
the device's maximum rate): an integer ratio resamples far more cleanly than
an arbitrary one (2× for a 44.1 kHz file, versus 48 kHz's 160:147).  Only if no integer multiple exists does the
policy fall back to the nearest supported rate
(`snd_pcm_hw_params_set_rate_near`).  Every resampling decision prints a
notice; without `-R`, an unsupported rate is refused with the closest
supported rate reported for diagnostics, since the contract is that the
device always runs at the file's rate.

**Sample format.**  The file's native format is mapped to the corresponding
interleaved ALSA format (`native_alsa_fmt`: s16/s32/flt/u8 → LE variants;
planar layouts are converted by libswresample rather than requested, because
hardware rarely offers planar playback formats).  If the device does not support that
exact format (`snd_pcm_hw_params_test_format`), the policy falls back to
S16_LE with a printed notice, and libswresample performs the conversion.
The mapping table is deliberately conservative: formats without a clear
hardware equivalent are converted rather than guessed at.

**Channels.**  The file's channel count is requested; rejection falls back
to stereo with a notice.  Mono files played on a stereo-only device still
match subsequent mono files for gapless purposes, because the *requested*
(pre-fallback) count is what `applied_cfg` memoizes — obtained through the
shared `requested_channels()` helper used both when configuring and when
comparing (`params_match_cfg`).  Memoizing the effective count instead would
break mono→stereo matching.

**Buffer.**  The buffer request is `min(device maximum, one second)`: the
device's own maximum is read from its hardware constraints
(`snd_pcm_hw_params_get_buffer_size_max`, after rate/format/channels have
been set, so the query is refined for the configuration actually being
applied), and `snd_pcm_hw_params_set_buffer_size_near` snaps the request to
a value the driver accepts.  If the constraint cannot be read, the fallback
is to request one second and let the near-set clamp it.

The rationale for the one-second cap is twofold.  A large buffer widens the
window in which the next track's decoder can be opened while the current
track's tail is still buffered — the mechanism of gapless handoff — and it
absorbs scheduling jitter and storage stalls without underruns.  The cap
keeps latency and memory bounded on devices whose maximum buffer is larger
still, and keeps Ctrl-C response time bounded.  On devices whose maximum is
below one second, the policy simply takes the maximum; no device-specific
constants appear anywhere in the code.


## Gapless playback: the overlapped-decode pipeline

The central design decision is how consecutive files are handed to the
device.  The naive approach — play file, drain, reconfigure, play next —
always leaves a gap and defeats bit-perfect album playback.  The chosen
design instead keeps **one persistent PCM handle for the whole run** and
overlaps decoding of the next file with playback of the current one.

The pipeline (`play_playlist()`) is strictly sequential, one track deep:

1. `track_open()` opens the file's demuxer and decoder and calls
   `configure_pcm()`.  If the file's native parameters match `applied_cfg`,
   the live handle is kept and nothing is reconfigured; otherwise the old
   handle is closed and a fresh one opened and configured.  None of this
   touches the live stream's buffered audio.
2. A one-entry **lookahead** (`params_match_cfg` against the *next*
   `file_info`) decides whether the following entry can continue on the
   stream this track just configured.  Deciding this before playback — not
   after — is what allows the drain to be skipped entirely when the handoff
   is gapless.
3. `track_play()` reads packets, decodes frames, converts each frame with
   libswresample (`write_converted`), and writes interleaved PCM to the
   device (`write_pcm`).  Writes are blocking with back-pressure: the
   decoder runs exactly as fast as the device consumes, so the pipeline is
   a streaming filter chain, not a batch queue.  At EOF the resampler's
   tail is flushed (`track_flush`).
4. At a track boundary: if the lookahead says the next file matches, no
   drain and no reconfiguration happen — the next `track_open()` simply
   continues writing onto the same stream, a zero-byte gap.  If parameters
   differ (in practice, between albums), the current track is **drained
   first** so it plays out completely, then the device is closed, reopened,
   and reconfigured for the new parameters; the resulting gap is inherent
   to changing the device's rate and is accepted by design.  The stream is
   drained exactly once more at the end of the playlist.

Two implementation details make this work safely:

- **Handle lifecycle.**  A configured ALSA handle gives untrustworthy
  capability-query results, and a second open of the same device is refused
  with `EBUSY` while one is held; therefore any parameter change tears the
  handle down and opens a fresh one, and all capability queries run on
  unconfigured handles only.  The handle is propagated through a
  `snd_pcm_t **pcm_io` indirection because `configure_pcm()` may close and
  reopen it mid-run; the caller owns and closes whichever handle results.
  An open-but-never-configured handle (first file, or a previous selection
  failure) is safe to query and configure in place.
- **The re-prepare subtlety.**  When the live handle is reused for a
  same-parameter track, the stream must not be dropped or re-prepared: in
  overlapped mode the previous track's audio may still be buffered, and
  dropping it would discard the underrun-proof tail and reopen the gap.
  Only when the stream has gone idle (drained after a parameter change, or
  never started) is a fresh `snd_pcm_prepare()` issued before writing.

The gapless property was verified empirically rather than assumed: `strace`
of a same-album run shows zero control ioctls between same-rate tracks,
142 consecutive `WRITEI_FRAMES` calls across an ALAC clip boundary, and a
single open/`HW_PARAMS`/`PREPARE`/`DRAIN` sequence for an entire
same-parameter album.


## Interrupt handling

Ctrl-C must stop playback *immediately* — not after the device buffer
drains.  A `SIGINT` handler sets a `g_stop` flag and returns; every decode
and write loop checks the flag, and on stop the stream is dropped
(`snd_pcm_drop`), discarding the buffered tail rather than draining it.
With a one-second buffer, draining would keep playing for up to a second
after the keypress; dropping bounds the audible tail to at most the current
write's worth of audio.  The parameter-change and end-of-playlist drains
are untouched, so tracks still play out completely across those
boundaries.  The run exits with code 42.

Error-path drains (a file failing mid-playlist) are guarded with `!g_stop`
so an interrupt during a failing file stops at once instead of draining.

`snd_pcm_close()` issues a DROP internally; dropping an idle stream returns
`EINVAL`/`EBADFD` harmlessly and is ignored where that is expected.

Two startup details support the output behavior: `SIGPIPE` is ignored (a
closed stdout pipe must not kill the player mid-track), and stdout is
line-buffered so metadata appears promptly even when output is redirected.


## Error handling and exit codes

| Code | Meaning | Behavior |
|------|---------|----------|
| 0 | success | playlist played to completion |
| 1 | usage or I/O error | bad arguments, unopenable device, refused rate, per-file playback errors |
| 2 | no audio files found | directory contained no playable entries |
| 42 | interrupted by Ctrl-C | immediate stop, buffered audio dropped |

A per-file error (corrupt file, decode failure) does not abort the run:
the file is reported, the stream is drained so the previous track's buffered
audio plays out (unless the user has just interrupted), and the remaining
files continue playing — with `rc = 1` returned at the end, so the exit code
still reflects that something was wrong.


## Verification methodology

The implementation was verified against real hardware and synthetic
corpora, not merely compiled:

- **Gapless verification** on a Schiit Modi 3 USB DAC (hw:3,0): `strace`
  evidence as described above, plus corpus tests (`gap-test`, `gap-same`,
  `gap-quiet`) built from low-amplitude test tones, since real-hardware
  output is audible.
- **Buffer and interrupt verification**: measured runtime delay after
  SIGINT (≈ 1 s of buffered audio, 41 ms from signal to exit, exit code
  42); device buffer maxima surveyed across all local cards (onboard/HDMI
  ≈ 23.8 s, loopback ≈ 11.9 s, Modi 2.0 s, null unbounded) — all local
  devices exercise the one-second cap, and the sub-second branch was
  reviewed by inspection only, no such device being present.
- **Sanitizer sweep**: an ASan/UBSan build exercised the regression corpus
  (listing, album ordering, single-file, rate refusal, `-R` matrix,
  truncated-file error paths, SIGINT) with no reports.
- **Regression corpora** under `/tmp/opencode/` cover: gapless handoff
  (same/different parameters), album/track sorting including `3/12` tags,
  rate refusal without `-R` and the integer-multiple preference with it,
  truncated-file error handling, and `-l` listing order.

Note that the observed hardware rounds buffers to period multiples (e.g.
44,200 = 200 × 221 frames on the Modi), which is why `set_buffer_size_near`
rather than an exact set is used throughout.


## Deliberate design choices and rejected alternatives

- **No `plug`/`dmix` layer.**  Going through ALSA's plug layer would hide
  conversions behind the device string and make the reported configuration
  a lie.  Conversion is done explicitly in libswresample instead, so the
  program always knows exactly what the hardware runs at.
- **Batch queuing rejected.**  An alternative gapless design decodes
  several tracks ahead into a queue.  It was rejected: the memory cost is
  unbounded for long same-parameter runs, and the back-pressured streaming
  design already hides decoder-open latency inside the device buffer window
  without it.
- **Exact buffer sets rejected.**  Hardware constraints round buffers;
  `set_buffer_size_near` plus a constraint-derived maximum is the portable
  formulation.
- **Effective-channel memoization rejected** (see *Channel policy*): it
  breaks mono→stereo gapless matching.
- **`snd_card_list` avoided**: absent from alsa-lib 1.2.x headers in
  practice; the `snd_card_next`/`snd_card_get_name`/`snd_card_get_longname`
  trio is universally available.


## License

GPL-3.0-or-later; see [LICENSE](LICENSE) and the preamble in `aphid.c`.