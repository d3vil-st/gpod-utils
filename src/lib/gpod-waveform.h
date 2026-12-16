/*
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 */

#ifndef GPOD_WAVEFORM_H
#define GPOD_WAVEFORM_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>
#include <gpod/itdb.h>

/* Seek bar waveforms, for firmware that draws them on Now Playing.  They are
 * kept in the iPod's WaveformDB (gpod-wavedb.h), for music tracks only.
 *
 * A record is "NTWV" version 1, all little-endian:
 *   0  char[4]  "NTWV"
 *   4  u8       version, 1
 *   5  u16      bars
 *   7  u8       half_height: max bar half-height in px
 *   8  u32      duration_ms
 *  12  u8[bars] bar heights, each 1..half_height, drawn mirrored about the bar
 */

/* One value per pixel column of the iPod classic's 204 px Now Playing bar,
 * ±12 px, over the loudest 14 dB of the track
 */
#define GPOD_WAVE_BARS         204
#define GPOD_WAVE_HALF_HEIGHT  12
#define GPOD_WAVE_WINDOW_DB    14.0

struct gpod_wave_stats {
    unsigned  written;
    unsigned  unchanged;
    unsigned  skipped;
    unsigned  deleted;
};

/* An NTWV v1 file (g_free it) from a loudness curve in dB, 10 values a second */
guint8*  gpod_wave_from_levels(const double* levels_, size_t n_, uint32_t duration_ms_, size_t* size_);

#define GPOD_WAVE_MAX_BARS  512   // bluewheel's limit

/* Waveforms are for music only, as the firmware draws them: a track whose
 * mediatype has ITDB_MEDIATYPE_AUDIO and none of these (movie, podcast,
 * audiobook, music video, TV show, ringtone, rental, iTunes extra, memo,
 * iTunes U, ePub book).  Everything else gets no entry: the firmware shows the
 * stock bar for it.
 */
#define GPOD_WAVE_NOT_MUSIC  (0x2 | 0x4 | 0x8 | 0x20 | 0x40 | 0x4000 | 0x8000 | 0x10000 | 0x100000 | 0x200000 | 0x400000)

bool  gpod_wave_music(guint32 mediatype_);

/* NULL if data_ is an NTWV v1 record (header, 12 + bars bytes, bars <= 512)
 * whose duration is within max(2 s, 2 %) of the track's; else why not, in why_
 */
const char*  gpod_wave_check(const guint8* data_, size_t n_, gint32 tracklen_ms_, char* why_, size_t whylen_);

// `waveform: skipped <key>: <reason>`
void  gpod_wave_skip(const char* key_, struct gpod_wave_stats* stats_, const char* fmt_, ...) G_GNUC_PRINTF(3, 4);

// `waveforms: W written, U unchanged, S skipped, D deleted`
void  gpod_wave_summary(const struct gpod_wave_stats* stats_);

#ifdef __cplusplus
}
#endif

#endif
