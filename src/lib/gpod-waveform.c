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

#include "gpod-waveform.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>

#include <glib/gprintf.h>
#include <glib/gstdio.h>

/* NTWV v1: "NTWV", u8 version, u16le bars, u8 half_height, u32le duration_ms,
 * then bars bytes
 */
#define WAVE_HDR      12
#define WAVE_VERSION  1


bool  gpod_wave_music(guint32 mediatype_)
{
    return (mediatype_ & ITDB_MEDIATYPE_AUDIO) && !(mediatype_ & GPOD_WAVE_NOT_MUSIC);
}

void  gpod_wave_skip(const char* key_, struct gpod_wave_stats* stats_, const char* fmt_, ...)
{
    char*  reason = NULL;
    va_list  args;
    va_start(args, fmt_);
    g_vasprintf(&reason, fmt_, args);
    va_end(args);

    g_print("waveform: skipped %s: %s\n", key_, reason);
    g_free(reason);
    ++stats_->skipped;
}

void  gpod_wave_summary(const struct gpod_wave_stats* stats_)
{
    g_print("waveforms: %u written, %u unchanged, %u skipped, %u deleted\n",
            stats_->written, stats_->unchanged, stats_->skipped, stats_->deleted);
}

const char*  gpod_wave_check(const guint8* data_, size_t n_, gint32 tracklen_ms_, char* why_, size_t whylen_)
{
    const unsigned  bars = n_ >= WAVE_HDR ? (unsigned)data_[5] | (unsigned)data_[6] << 8 : 0;
    if (n_ < WAVE_HDR || memcmp(data_, "NTWV", 4) != 0 || data_[4] != WAVE_VERSION || bars == 0 || data_[7] == 0) {
        snprintf(why_, whylen_, "bad header");
        return why_;
    }
    if (n_ != WAVE_HDR + bars) {
        snprintf(why_, whylen_, "bad length %zu, want %u", n_, WAVE_HDR + bars);
        return why_;
    }
    if (bars > GPOD_WAVE_MAX_BARS) {
        snprintf(why_, whylen_, "%u bars, more than %u", bars, GPOD_WAVE_MAX_BARS);
        return why_;
    }
    const uint32_t  duration = (uint32_t)data_[8] | (uint32_t)data_[9] << 8 | (uint32_t)data_[10] << 16 | (uint32_t)data_[11] << 24;
    const int64_t  tracklen = tracklen_ms_;
    const int64_t  diff = (int64_t)duration - tracklen;
    const int64_t  tolerance = MAX(2000, (tracklen < 0 ? -tracklen : tracklen) * 2 / 100);
    if ((diff < 0 ? -diff : diff) > tolerance) {
        snprintf(why_, whylen_, "duration %u ms vs track %d ms", duration, tracklen_ms_);
        return why_;
    }
    return NULL;
}


/* The bars from the curve: pool each bar's levels (mean, in dB), scale the
 * loudest bar's window_db below it to 0..1, [1/4 1/2 1/4] smoothing, then
 * 1..half_height rounding half to even
 */
guint8*  gpod_wave_from_levels(const double* levels_, size_t n_, uint32_t duration_ms_, size_t* size_)
{
    const unsigned  bars = GPOD_WAVE_BARS;
    const unsigned  half = GPOD_WAVE_HALF_HEIGHT;
    const double  window = GPOD_WAVE_WINDOW_DB;

    guint8*  out = g_malloc(WAVE_HDR + bars);
    memcpy(out, "NTWV", 4);
    out[4] = WAVE_VERSION;
    out[5] = bars & 0xff;
    out[6] = bars >> 8;
    out[7] = half;
    out[8]  = duration_ms_ & 0xff;
    out[9]  = (duration_ms_ >> 8) & 0xff;
    out[10] = (duration_ms_ >> 16) & 0xff;
    out[11] = (duration_ms_ >> 24) & 0xff;
    *size_ = WAVE_HDR + bars;

    // non-finite levels count as the quietest finite one; none: flat
    double  floor_ = INFINITY;
    for (size_t i=0; i<n_; ++i) {
        if (isfinite(levels_[i]) && levels_[i] < floor_) {
            floor_ = levels_[i];
        }
    }
    if (n_ == 0 || !isfinite(floor_)) {
        memset(out + WAVE_HDR, 1, bars);
        return out;
    }
#define LEVEL(i)  (isfinite(levels_[i]) ? levels_[i] : floor_)

    double  pooled[GPOD_WAVE_BARS];
    for (unsigned b=0; b<bars; ++b)
    {
        if (n_ >= bars) {
            const size_t  from = (size_t)b * n_ / bars;
            const size_t  to = (size_t)(b + 1) * n_ / bars;
            double  sum = 0;
            for (size_t i=from; i<to; ++i) {
                sum += LEVEL(i);
            }
            pooled[b] = sum / (double)(to - from);
        }
        else {
            const size_t  i = (size_t)((b + 0.5) * n_ / bars);
            pooled[b] = LEVEL(MIN(n_ - 1, i));
        }
    }
#undef LEVEL

    double  top = pooled[0];
    for (unsigned b=1; b<bars; ++b) {
        top = MAX(top, pooled[b]);
    }
    const double  bottom = top - window;

    double  norm[GPOD_WAVE_BARS + 2];
    for (unsigned b=0; b<bars; ++b) {
        norm[b+1] = MIN(1.0, MAX(0.0, (pooled[b] - bottom) / window));
    }
    norm[0] = norm[1];
    norm[bars+1] = norm[bars];

    for (unsigned b=0; b<bars; ++b) {
        const double  smooth = 0.25*norm[b] + 0.5*norm[b+1] + 0.25*norm[b+2];
        out[WAVE_HDR + b] = (guint8)(1 + (int)nearbyint(smooth * (half - 1)));
    }
    return out;
}
