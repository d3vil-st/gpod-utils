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

/* Seek bar waveforms made from the audio itself: EBU R128 / ITU-R BS.1770
 * momentary loudness, the K-weighted mean square over a trailing 400 ms
 * window, one value every 100 ms, clamped at -40 dB, then reduced to bars
 * (gpod-waveform.h).
 */

#include "gpod-ffmpeg.h"
#include "gpod-waveform.h"

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LEVEL_FLOOR  -40.0   // silence
#define MOMENTARY    4       // 100 ms blocks in the 400 ms window

/* BS.1770 K-weighting: high shelf then RLB high-pass, for any sample rate
 * (the coefficients as libebur128 derives them)
 */
struct biquad {
    double  b[3];
    double  a[3];
};

static void  _kweight(double fs_, struct biquad* shelf_, struct biquad* hpf_)
{
    double  f0 = 1681.974450955533;
    const double  G = 3.999843853973347;
    double  Q = 0.7071752369554196;

    double  K = tan(M_PI * f0 / fs_);
    const double  Vh = pow(10.0, G / 20.0);
    const double  Vb = pow(Vh, 0.4996667741545416);
    double  a0 = 1.0 + K / Q + K * K;

    shelf_->b[0] = (Vh + Vb * K / Q + K * K) / a0;
    shelf_->b[1] = 2.0 * (K * K - Vh) / a0;
    shelf_->b[2] = (Vh - Vb * K / Q + K * K) / a0;
    shelf_->a[0] = 1.0;
    shelf_->a[1] = 2.0 * (K * K - 1.0) / a0;
    shelf_->a[2] = (1.0 - K / Q + K * K) / a0;

    f0 = 38.13547087602444;
    Q = 0.5003270373238773;
    K = tan(M_PI * f0 / fs_);
    a0 = 1.0 + K / Q + K * K;

    hpf_->b[0] = 1.0;
    hpf_->b[1] = -2.0;
    hpf_->b[2] = 1.0;
    hpf_->a[0] = 1.0;
    hpf_->a[1] = 2.0 * (K * K - 1.0) / a0;
    hpf_->a[2] = (1.0 - K / Q + K * K) / a0;
}

// transposed direct form II
static inline double  _biquad(const struct biquad* f_, double z_[2], double x_)
{
    const double  y = f_->b[0] * x_ + z_[0];
    z_[0] = f_->b[1] * x_ - f_->a[1] * y + z_[1];
    z_[1] = f_->b[2] * x_ - f_->a[2] * y;
    return y;
}

struct channel {
    double  weight;   // BS.1770: 1, surrounds 1.41, LFE 0
    double  z_shelf[2];
    double  z_hpf[2];
    double  sumsq;    // of the current block
};

struct meter {
    unsigned  rate;
    unsigned  nch;
    unsigned  block;  // samples in 100 ms
    unsigned  filled;
    uint64_t  samples;
    struct biquad  shelf;
    struct biquad  hpf;
    struct channel*  ch;
    GArray*  blocks;  // double: channel-weighted mean square of each 100 ms block
};

static double  _weight(const AVCodecContext* dec_, unsigned c_)
{
#ifdef HAVE_FF5_CH_LAYOUT
    switch (av_channel_layout_channel_from_index(&dec_->ch_layout, c_)) {
        case AV_CHAN_LOW_FREQUENCY:
        case AV_CHAN_LOW_FREQUENCY_2:
            return 0.0;
        case AV_CHAN_SIDE_LEFT:
        case AV_CHAN_SIDE_RIGHT:
        case AV_CHAN_BACK_LEFT:
        case AV_CHAN_BACK_RIGHT:
        case AV_CHAN_SURROUND_DIRECT_LEFT:
        case AV_CHAN_SURROUND_DIRECT_RIGHT:
            return 1.41;
        default:
            return 1.0;
    }
#else
    return 1.0;
#endif
}

/* one channel of a frame as doubles in -1..1 */
static void  _channel(double* out_, const AVFrame* frame_, enum AVSampleFormat fmt_, unsigned nch_, unsigned c_)
{
    const bool  planar = av_sample_fmt_is_planar(fmt_);
    const uint8_t*  data = planar ? frame_->extended_data[c_] : frame_->extended_data[0];
    const unsigned  step = planar ? 1 : nch_;
    const unsigned  first = planar ? 0 : c_;
    const int  n = frame_->nb_samples;

    switch (av_get_packed_sample_fmt(fmt_)) {
        case AV_SAMPLE_FMT_U8:
            for (int i=0; i<n; ++i)  out_[i] = (((const uint8_t*)data)[first + i*step] - 128) / 128.0;
            break;
        case AV_SAMPLE_FMT_S16:
            for (int i=0; i<n; ++i)  out_[i] = ((const int16_t*)data)[first + i*step] / 32768.0;
            break;
        case AV_SAMPLE_FMT_S32:
            for (int i=0; i<n; ++i)  out_[i] = ((const int32_t*)data)[first + i*step] / 2147483648.0;
            break;
        case AV_SAMPLE_FMT_S64:
            for (int i=0; i<n; ++i)  out_[i] = ((const int64_t*)data)[first + i*step] / 9223372036854775808.0;
            break;
        case AV_SAMPLE_FMT_FLT:
            for (int i=0; i<n; ++i)  out_[i] = ((const float*)data)[first + i*step];
            break;
        case AV_SAMPLE_FMT_DBL:
            for (int i=0; i<n; ++i)  out_[i] = ((const double*)data)[first + i*step];
            break;
        default:
            memset(out_, 0, sizeof(double) * n);
    }
}

/* buf_: room for the frame's samples, all channels */
static void  _meter_frame(struct meter* m_, const AVFrame* frame_, enum AVSampleFormat fmt_, double* buf_)
{
    const int  n = frame_->nb_samples;
    for (unsigned c=0; c<m_->nch; ++c) {
        _channel(buf_ + (size_t)c * n, frame_, fmt_, m_->nch, c);
    }

    for (int i=0; i<n; ++i)
    {
        for (unsigned c=0; c<m_->nch; ++c) {
            struct channel*  ch = &m_->ch[c];
            const double  y = _biquad(&m_->hpf, ch->z_hpf, _biquad(&m_->shelf, ch->z_shelf, buf_[(size_t)c * n + i]));
            ch->sumsq += y * y;
        }

        if (++m_->filled == m_->block)
        {
            double  ms = 0;
            for (unsigned c=0; c<m_->nch; ++c) {
                ms += m_->ch[c].weight * m_->ch[c].sumsq / m_->block;
                m_->ch[c].sumsq = 0;
            }
            g_array_append_val(m_->blocks, ms);
            m_->filled = 0;
        }
    }
    m_->samples += n;
}

int  gpod_ff_waveform(const char* path_, guint8** wave_, size_t* size_, char** err_)
{
    *wave_ = NULL;
    *size_ = 0;

    AVFormatContext*  fmt = NULL;
    AVCodecContext*  dec = NULL;
    AVPacket*  pkt = NULL;
    AVFrame*  frame = NULL;
    double*  buf = NULL;
    int  bufsz = 0;
    struct meter  m = { 0 };
    int  ret;

    if ( (ret = avformat_open_input(&fmt, path_, NULL, NULL)) < 0 ||
         (ret = avformat_find_stream_info(fmt, NULL)) < 0) {
        goto fail;
    }

#if LIBAVFORMAT_VERSION_MAJOR >= 59
    const AVCodec*  codec = NULL;
#else
    AVCodec*  codec = NULL;
#endif
    const int  si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (si < 0 || codec == NULL) {
        ret = si < 0 ? si : AVERROR_DECODER_NOT_FOUND;
        goto fail;
    }

    if ( (dec = avcodec_alloc_context3(codec)) == NULL) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    if ( (ret = avcodec_parameters_to_context(dec, fmt->streams[si]->codecpar)) < 0) {
        goto fail;
    }
    dec->thread_count = 1;  // gpod-cp already runs a track per thread
    dec->pkt_timebase = fmt->streams[si]->time_base;
    if ( (ret = avcodec_open2(dec, codec, NULL)) < 0) {
        goto fail;
    }

#ifdef HAVE_FF5_CH_LAYOUT
    m.nch = dec->ch_layout.nb_channels;
#else
    m.nch = dec->channels;
#endif
    m.rate = dec->sample_rate;
    if (m.nch == 0 || m.rate < 10) {
        ret = AVERROR_INVALIDDATA;
        goto fail;
    }
    m.block = m.rate / 10;
    _kweight(m.rate, &m.shelf, &m.hpf);
    m.ch = g_new0(struct channel, m.nch);
    for (unsigned c=0; c<m.nch; ++c) {
        m.ch[c].weight = _weight(dec, c);
    }
    m.blocks = g_array_new(FALSE, FALSE, sizeof(double));

    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (pkt == NULL || frame == NULL) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    bool  eof = false;
    while (!eof)
    {
        ret = av_read_frame(fmt, pkt);
        if (ret == AVERROR_EOF) {
            eof = true;
            ret = avcodec_send_packet(dec, NULL);  // flush
        }
        else if (ret < 0) {
            goto fail;
        }
        else {
            if (pkt->stream_index != si) {
                av_packet_unref(pkt);
                continue;
            }
            ret = avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_INVALIDDATA) {
                goto fail;
            }
        }

        while ( (ret = avcodec_receive_frame(dec, frame)) >= 0)
        {
#ifdef HAVE_FF5_CH_LAYOUT
            const unsigned  fnch = frame->ch_layout.nb_channels;
#else
            const unsigned  fnch = frame->channels;
#endif
            if (frame->sample_rate != (int)m.rate || fnch != m.nch) {
                ret = AVERROR_INVALIDDATA;  // the format changed mid stream
                av_frame_unref(frame);
                goto fail;
            }
            if (frame->nb_samples * (int)m.nch > bufsz) {
                bufsz = frame->nb_samples * m.nch;
                buf = g_renew(double, buf, bufsz);
            }
            _meter_frame(&m, frame, (enum AVSampleFormat)frame->format, buf);
            av_frame_unref(frame);
        }
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            goto fail;
        }
    }

    {
        // momentary loudness of each 100 ms step (trailing 400 ms window)
        const double*  bl = (const double*)m.blocks->data;
        const size_t  n = m.blocks->len;
        double*  levels = g_new(double, n ? n : 1);
        double  sum = 0;
        for (size_t i=0; i<n; ++i) {
            sum += bl[i];
            if (i >= MOMENTARY) {
                sum -= bl[i - MOMENTARY];
            }
            const size_t  w = i + 1 < MOMENTARY ? i + 1 : MOMENTARY;
            const double  ms = sum / w;
            const double  l = ms > 0 ? -0.691 + 10.0 * log10(ms) : LEVEL_FLOOR;
            levels[i] = l > LEVEL_FLOOR ? l : LEVEL_FLOOR;
        }

        const uint64_t  ms = m.samples * 1000 / m.rate;
        *wave_ = gpod_wave_from_levels(levels, n, ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms, size_);
        g_free(levels);
    }
    ret = 0;
    goto done;

fail:
    if (err_) {
        char  msg[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(ret, msg, sizeof(msg));
        *err_ = g_strdup(msg);
    }
    if (ret >= 0) {
        ret = -1;
    }

done:
    g_free(buf);
    g_free(m.ch);
    if (m.blocks) {
        g_array_free(m.blocks, TRUE);
    }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return ret;
}
