# aphid

A no-frills terminal audio player for music enthusiasts who happen to be
audiophiles.  It plays audio files, grouped by album and sorted by track
number, on a given output device.  When a file is played the device is
re-clocked to the file's bit depth and sample rate.  No other stuff is done.

`aphid` is designed to fill a gap in the Linux ecosystem.  It provides bit
perfect, gapless audio streaming to output devices with a program so simple
that it is possible to eyeball the code and see that it obviously performs
that task.  There is no need to comb through forums to find the ideal
configuration.  So long as your machine does not belong in the dumpster,
`aphid` will Do The Right Thing.


### Why use aphid?

- You want to listen to albums
- You want to listen to albums in their original format
- You don't want to fuss with device settings
- You don't want to manage a complex software ecosystem
- You want to use Linux

### Why not use aphid?

- You want playback controls
- You want sophisticated output control
- You want graphics
- You want to impress people with how cool your audio setup is

## Requirements

- Linux with ALSA (`libasound`)
- FFmpeg libraries: `libavformat`, `libavcodec`, `libavutil`, `libswresample`
- gcc (or any C compiler) and `pkg-config`

## Build

```sh
make
```

## Usage

```
aphid [-d DEVICE] [-R] [-l] [-h] PATH
```

- `PATH` — a directory of audio files, or a single audio file
- `-d DEV` — ALSA device to play through (default: `default`), e.g.
  `hw:1,0`, `plughw:2,0`, `surround51`. List devices with `aplay -l`.
  A value containing no `:` is also matched case-insensitively as a
  substring of each sound card's name or description: `-d Schiit` or
  `-d modi` resolves to that card's first playback device (e.g.
  `hw:3,0`), and the resolved device is printed before playback. If
  several cards match, the candidates are listed and aphid exits with
  an error — use a more specific name. Values matching no card (and any
  value containing `:`) are passed to ALSA unchanged, so `default`,
  `null`, `hw:…`, and user-defined `~/.asoundrc` aliases keep working.
- `-R` — allow resampling when the device cannot run at the file's exact
  sample rate. Without this flag aphid refuses to play such files,
  guaranteeing the device is always configured at the file's rate. When
  resampling is allowed, the smallest integer multiple of the file's
  rate that the device supports is preferred over the nearest rate
  (e.g. a 32 kHz file on a device supporting 44.1/48/88.2/96/176.4/192 kHz
  resamples to 96 kHz — 3× — rather than the nearest rate 44.1 kHz, whose
  441:320 ratio is not an integer multiple). Only if the device supports
  no integer multiple of the file's rate does aphid fall back to the
  nearest supported rate.
- `-l` — list the audio files that would be played, then exit
- `-h` — show help

Supported extensions: mp3, flac, wav, ogg/oga, opus, m4a/m4b/m4r, aac,
mp4, wma, ape, aiff/aif/aifc, mka, webm, dsf, mpc, wv.

## Behaviour

For each file aphid prints its metadata (title, artist, album, genre,
date, duration, bitrate, sample rate, channels, sample format), then
the rate the device was actually configured at, and plays the file:

```
$ aphid -d hw:3,0 ~/Music/albums/some-album

aphid: 12 file(s), device 'hw:3,0'

  file      : /home/user/Music/albums/some-album/01 - Track.flac
  title     : Track
  artist    : Someone
  album     : Some Album
  duration  : 4:13
  bitrate   : 942 kb/s
  sample rt : 96000 Hz
  channels  : 2
  fmt       : s32
  device    : hw:3,0 @ 96000 Hz, 2 ch, S32_LE
```

Notes:

- The parameter a sound device is configured with is the **sample rate**
  (Hz); the file's compressed **bitrate** (kb/s) is reported as metadata.
  aphid sets the hardware to the file's sample rate, so bit-perfect
  playback is preserved whenever the device supports the file's rate.
- **Bit depth** is passed through at the file's native resolution when the
  device supports that exact sample format; otherwise aphid falls back to
  16-bit and converts. A notice is printed whenever a fallback occurs.
- Mono files are played as mono if the device supports it, otherwise
  upmixed to stereo automatically. Files with more than two channels are
  downmixed to stereo.
- **Playback order**: files are grouped by their `album` tag (files with
  no album tag come first), then ordered by track number within each
  album. The track tag accepts `3`, `03`, and `3/12` (track/total) forms.
  Files whose track tag is missing or unparseable sort last within their
  group; ties are broken by natural filename order, so `track2` precedes
  `track10`. The `-l` list shows the final play order.
- **Gapless playback**: consecutive files with identical sample rate,
  format, and channel count play back with no gap between them. When a
  file's parameters differ (typically across albums), the current track
  plays out completely first; the brief gap at such boundaries is
  inherent to changing the device's rate and cannot be removed without
  resampling everything to a fixed rate, which would break bit-perfect
  playback.
- Files are read into the kernel's page cache before playback begins, so
  playback does not block on storage mid-track.
- `Ctrl-C` stops playback immediately (exit code 42). Tracks still play
  out completely across album boundaries and at the end of the playlist.

## Exit codes

| Code | Meaning                        |
|------|--------------------------------|
| 0    | success                        |
| 1    | usage or I/O error             |
| 2    | no audio files found           |
| 42   | interrupted by Ctrl-C          |

## Design

See [DESIGN.md](DESIGN.md) for the design rationale, architecture, and
implementation details.
