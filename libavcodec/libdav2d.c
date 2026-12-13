/*
 * AV2 decoder using libdav2d
 *
 * Modelled on libdav1d.c:
 * Copyright (c) 2018 Ronald S. Bultje <rsbultje gmail com>
 * Copyright (c) 2018 James Almer <jamrial gmail com>
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <dav2d/dav2d.h>

#include "libavutil/avassert.h"
#include "libavutil/cpu.h"
#include "libavutil/mastering_display_metadata.h"
#include "libavutil/imgutils.h"
#include "libavutil/mathematics.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "internal.h"
#include "itut35.h"

typedef struct Libdav2dContext {
    AVClass *class;
    Dav2dContext *c;
    AVBufferPool *pool;
    int pool_size;

    Dav2dData data;
    int max_frame_delay;
    int operating_point;
    int all_layers;
    int draining;
    int have_pts_base;
    int64_t pts_base;
    int64_t pts_step;
    int64_t last_poc;
    /* The smallest gap between two packet timestamps in a row, 0 before two. */
    int64_t prev_pkt_pts;
    int64_t min_pts_gap;
    int64_t last_pts;
} Libdav2dContext;

/* indexed by [layout][(bits per component - 8) / 2] */
static const enum AVPixelFormat pix_fmt[][3] = {
    [DAV2D_PIXEL_LAYOUT_I400] = { AV_PIX_FMT_GRAY8,   AV_PIX_FMT_GRAY10,    AV_PIX_FMT_GRAY12 },
    [DAV2D_PIXEL_LAYOUT_I420] = { AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P12 },
    [DAV2D_PIXEL_LAYOUT_I422] = { AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV422P12 },
    [DAV2D_PIXEL_LAYOUT_I444] = { AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV444P12 },
};

static const enum AVPixelFormat pix_fmt_rgb[3] = {
    AV_PIX_FMT_GBRP, AV_PIX_FMT_GBRP10, AV_PIX_FMT_GBRP12,
};

static enum AVPixelFormat libdav2d_pix_fmt(const Dav2dPictureParameters *p,
                                           enum AVColorSpace colorspace)
{
    int depth;

    if (p->bpc < 8 || p->bpc > 12 || p->bpc & 1)
        return AV_PIX_FMT_NONE;
    depth = (p->bpc - 8) >> 1;

    if (p->layout == DAV2D_PIXEL_LAYOUT_I444 && colorspace == AVCOL_SPC_RGB)
        return pix_fmt_rgb[depth];
    return pix_fmt[p->layout][depth];
}

static void libdav2d_log_callback(void *opaque, const char *fmt, va_list vl)
{
    AVCodecContext *c = opaque;

    av_vlog(c, AV_LOG_ERROR, fmt, vl);
}

static int libdav2d_picture_allocator(Dav2dPicture *p, void *cookie)
{
    Libdav2dContext *dav2d = cookie;
    enum AVPixelFormat format = libdav2d_pix_fmt(&p->p, AVCOL_SPC_UNSPECIFIED);
    int ret, linesize[4], h = FFALIGN(p->p.h, 128), w = FFALIGN(p->p.w, 128);
    uint8_t *aligned_ptr, *data[4];
    AVBufferRef *buf;

    if (format == AV_PIX_FMT_NONE)
        return AVERROR_PATCHWELCOME;

    ret = av_image_get_buffer_size(format, w, h, DAV2D_PICTURE_ALIGNMENT);
    if (ret < 0)
        return ret;

    if (ret != dav2d->pool_size) {
        av_buffer_pool_uninit(&dav2d->pool);
        // Use twice the amount of required padding bytes for aligned_ptr below.
        dav2d->pool = av_buffer_pool_init(ret + DAV2D_PICTURE_ALIGNMENT * 2, NULL);
        if (!dav2d->pool) {
            dav2d->pool_size = 0;
            return AVERROR(ENOMEM);
        }
        dav2d->pool_size = ret;
    }
    buf = av_buffer_pool_get(dav2d->pool);
    if (!buf)
        return AVERROR(ENOMEM);

    // libdav2d requires DAV2D_PICTURE_ALIGNMENT aligned buffers, which av_malloc()
    // doesn't guarantee for example when AVX is disabled at configure time.
    // Use the extra DAV2D_PICTURE_ALIGNMENT padding bytes in the buffer to align it
    // if required.
    aligned_ptr = (uint8_t *)FFALIGN((uintptr_t)buf->data, DAV2D_PICTURE_ALIGNMENT);
    ret = av_image_fill_arrays(data, linesize, aligned_ptr, format, w, h,
                               DAV2D_PICTURE_ALIGNMENT);
    if (ret < 0) {
        av_buffer_unref(&buf);
        return ret;
    }

    p->data[0] = data[0];
    p->data[1] = data[1];
    p->data[2] = data[2];
    p->stride[0] = linesize[0];
    p->stride[1] = linesize[1];
    p->allocator_data = buf;

    return 0;
}

static void libdav2d_picture_release(Dav2dPicture *p, void *cookie)
{
    AVBufferRef *buf = p->allocator_data;

    av_buffer_unref(&buf);
}

/**
 * Colour description, chroma siting and timing are carried by the content
 * interpretation OBU, not by the sequence header, and may change from one
 * picture to the next.
 */
static void libdav2d_apply_content_interpretation(AVCodecContext *c,
                                                  const Dav2dContentInterpretation *ci)
{
    c->colorspace      = AVCOL_SPC_UNSPECIFIED;
    c->color_primaries = AVCOL_PRI_UNSPECIFIED;
    c->color_trc       = AVCOL_TRC_UNSPECIFIED;
    c->color_range     = AVCOL_RANGE_MPEG;
    c->chroma_sample_location = AVCHROMA_LOC_UNSPECIFIED;

    if (!ci)
        return;

    if (ci->color_description_present) {
        c->colorspace      = (enum AVColorSpace) ci->color.mtrx;
        c->color_primaries = (enum AVColorPrimaries) ci->color.pri;
        c->color_trc       = (enum AVColorTransferCharacteristic) ci->color.trc;
        c->color_range     = ci->color.range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    }

    // The CSP_* values are the H.273 chroma sample locations, offset by one
    // compared to AVChromaLocation. CSP_UNSPECIFIED (6) has no equivalent.
    if (ci->chroma_sample_position_present && ci->chr[0] <= DAV2D_CHR_BOTTOM)
        c->chroma_sample_location = ci->chr[0] + 1;

    if (ci->timing_info_present && ci->timing.equal_elemental_interval) {
        AVRational fr;

        if (av_reduce(&fr.num, &fr.den, ci->timing.time_scale,
                      (int64_t)ci->timing.num_units_in_display_tick *
                               ci->timing.num_ticks_per_elemental_duration,
                      INT_MAX))
            c->framerate = fr;
    }
}

static void libdav2d_init_params(AVCodecContext *c, const Dav2dSequenceHeader *seq)
{
    c->profile = seq->profile;
    c->level   = seq->level;
}

static av_cold int libdav2d_parse_extradata(AVCodecContext *c)
{
    Dav2dSequenceHeader seq;
    size_t offset = 0;
    int res;

    if (!c->extradata || c->extradata_size <= 0)
        return 0;

    // An av2C record (MP4 av2C, Matroska V_AV2): skip its 4-byte header to the config OBUs.
    if (c->extradata[0] == 0x81 && c->extradata_size > 4)
        offset = 4;

    res = dav2d_parse_sequence_header(&seq, c->extradata + offset,
                                      c->extradata_size - offset);
    if (res < 0)
        return 0; // Assume no seqhdr OBUs are present

    libdav2d_init_params(c, &seq);
    return ff_set_dimensions(c, seq.max_width, seq.max_height);
}

static av_cold int libdav2d_init(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dSettings s;
    int threads = c->thread_count;
    int res;

    dav2d->prev_pkt_pts = AV_NOPTS_VALUE;

    av_log(c, AV_LOG_VERBOSE, "libdav2d %s\n", dav2d_version());

    dav2d_default_settings(&s);
    s.logger.cookie = c;
    s.logger.callback = libdav2d_log_callback;
    s.allocator.cookie = dav2d;
    s.allocator.alloc_picture_callback = libdav2d_picture_allocator;
    s.allocator.release_picture_callback = libdav2d_picture_release;
    s.frame_size_limit = c->max_pixels;
    // Film grain is always applied; AVFilmGrainParams cannot describe AV2 grain yet.
    s.apply_grain = 1;

    s.all_layers = dav2d->all_layers;
    if (dav2d->operating_point >= 0)
        s.operating_point = dav2d->operating_point;
    s.strict_std_compliance = c->strict_std_compliance > 0;

    s.n_threads = FFMAX(threads, 0);
    if (dav2d->max_frame_delay > 0 && (c->flags & AV_CODEC_FLAG_LOW_DELAY))
        av_log(c, AV_LOG_WARNING, "Low delay mode requested, forcing max_frame_delay 1\n");
    s.max_frame_delay = (c->flags & AV_CODEC_FLAG_LOW_DELAY) ? 1 : dav2d->max_frame_delay;
    av_log(c, AV_LOG_DEBUG, "Using %d threads, %d max_frame_delay\n",
           s.n_threads, s.max_frame_delay);

    if (c->skip_frame >= AVDISCARD_NONKEY)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_KEY;
    else if (c->skip_frame >= AVDISCARD_NONINTRA)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_INTRA;
    else if (c->skip_frame >= AVDISCARD_NONREF)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_REFERENCE;

    res = libdav2d_parse_extradata(c);
    if (res < 0)
        return res;

    res = dav2d_open(&dav2d->c, &s);
    if (res < 0)
        return AVERROR(ENOMEM);

    res = dav2d_get_frame_delay(&s);
    if (res < 0) // Should not happen
        return AVERROR_EXTERNAL;

    // When dav2d_get_frame_delay() returns 1, there's no delay whatsoever
    c->delay = res > 1 ? res : 0;

    return 0;
}

static void libdav2d_flush(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;

    dav2d_data_unref(&dav2d->data);
    dav2d_flush(dav2d->c);
    dav2d->draining = 0;
    dav2d->have_pts_base = 0;
    dav2d->prev_pkt_pts = AV_NOPTS_VALUE;
    dav2d->min_pts_gap = 0;
}

static void libdav2d_data_free(const uint8_t *data, void *opaque)
{
    AVBufferRef *buf = opaque;

    av_buffer_unref(&buf);
}

static void libdav2d_user_data_free(const uint8_t *data, void *opaque)
{
    AVPacket *pkt = opaque;
    av_assert0(data == opaque);
    av_packet_free(&pkt);
}

static int libdav2d_receive_frame_internal(AVCodecContext *c, Dav2dPicture *p)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dData *data = &dav2d->data;
    int res;

    if (!data->sz) {
        AVPacket *pkt = av_packet_alloc();

        if (!pkt)
            return AVERROR(ENOMEM);

        res = ff_decode_get_packet(c, pkt);
        if (res < 0 && res != AVERROR_EOF) {
            av_packet_free(&pkt);
            return res;
        }

        if (pkt->size && pkt->pts != AV_NOPTS_VALUE) {
            if (dav2d->prev_pkt_pts != AV_NOPTS_VALUE) {
                int64_t gap = FFABS(pkt->pts - dav2d->prev_pkt_pts);

                if (gap > 0 && (!dav2d->min_pts_gap || gap < dav2d->min_pts_gap))
                    dav2d->min_pts_gap = gap;
            }
            dav2d->prev_pkt_pts = pkt->pts;
        }

        if (pkt->size) {
            res = dav2d_data_wrap(data, pkt->data, pkt->size,
                                  libdav2d_data_free, pkt->buf);
            if (res < 0) {
                av_packet_free(&pkt);
                return res;
            }

            pkt->buf = NULL;

            res = dav2d_data_wrap_user_data(data, (const uint8_t *)pkt,
                                            libdav2d_user_data_free, pkt);
            if (res < 0) {
                av_packet_free(&pkt);
                dav2d_data_unref(data);
                return res;
            }
            pkt = NULL;
        } else {
            av_packet_free(&pkt);
            if (res >= 0)
                return AVERROR(EAGAIN);
            // End of stream. Unlike dav1d, dav2d only drains after being told so
            // with a NULL data pointer, and an empty Dav2dData is an invalid input.
            if (!dav2d->draining) {
                dav2d_send_data(dav2d->c, NULL);
                dav2d->draining = 1;
            }
        }
    }

    if (data->sz) {
        res = dav2d_send_data(dav2d->c, data);
        if (res < 0) {
            if (res == AVERROR(EINVAL))
                res = AVERROR_INVALIDDATA;
            if (res != AVERROR(EAGAIN)) {
                dav2d_data_unref(data);
                return res;
            }
        }
    }

    res = dav2d_get_picture(dav2d->c, p);
    if (res < 0) {
        if (res == DAV2D_EOF) {
            res = AVERROR_EOF;
        } else if (res == AVERROR(EINVAL)) {
            dav2d_data_unref(data);
            res = AVERROR_INVALIDDATA;
        } else if (res == AVERROR(EAGAIN))
            res = c->internal->draining ? AVERROR_EOF : 1;
    }

    return res;
}

static int parse_itut_t35_metadata(const Dav2dITUTT35 *itut_t35,
                                   AVCodecContext *c, AVFrame *frame)
{
    FFITUTT35 itut35 = { .country_code = itut_t35->country_code };
    int res;

    res = ff_itut_t35_parse_buffer(&itut35, itut_t35->payload, itut_t35->payload_size,
                                   FF_ITUT_T35_FLAG_COUNTRY_CODE);
    if (res <= 0)
        return res;

    // No Dolby Vision context: AV2 has no Dolby Vision profile.
    return ff_itut_t35_parse_payload_to_frame(&itut35, NULL, c, frame);
}

static void libdav2d_apply_crop(AVFrame *frame, const Dav2dSequenceHeader *seq)
{
    // The cropping offsets are expressed for a frame of maximum size and
    // scaled down for smaller frames (compute_image_size() in the spec).
    int64_t w = frame->width, h = frame->height;

    if (!seq->crop.enabled || seq->max_width <= 0 || seq->max_height <= 0)
        return;

    frame->crop_left   = seq->crop.left   * w / seq->max_width;
    frame->crop_right  = seq->crop.right  * w / seq->max_width;
    frame->crop_top    = seq->crop.top    * h / seq->max_height;
    frame->crop_bottom = seq->crop.bottom * h / seq->max_height;
}

/**
 * The timestamp of the packet a picture was decoded from is useless for
 * output: a packet can hold several temporal units, hidden and interpolated
 * (TIP) frames are decoded long before they are shown, and avmenc writes
 * packet timestamps that do not follow the display order.
 *
 * Every shown frame instead has a frame_offset, its position in display
 * order since the last key frame. The key frame that starts a coded video
 * sequence is always the first temporal unit of its packet, so its packet
 * timestamp anchors the sequence, and every following frame is one frame
 * duration later. The frame duration is the packet duration (the AV2
 * demuxers set it to one temporal unit), or else comes from the frame rate,
 * or else is the smallest gap between packet timestamps, for containers such
 * as Matroska that give one picture per packet with its display timestamp.
 */
static int64_t libdav2d_frame_duration(AVCodecContext *c, const AVPacket *pkt)
{
    Libdav2dContext *dav2d = c->priv_data;

    if (pkt->duration > 0)
        return pkt->duration;
    if (c->framerate.num > 0 && c->framerate.den > 0 && c->pkt_timebase.num > 0)
        return FFMAX(av_rescale_q(1, av_inv_q(c->framerate), c->pkt_timebase), 1);
    if (dav2d->min_pts_gap > 0)
        return dav2d->min_pts_gap;
    return 1;
}

static void libdav2d_set_pts(AVCodecContext *c, AVFrame *frame,
                             const Dav2dPicture *p, const AVPacket *pkt)
{
    Libdav2dContext *dav2d = c->priv_data;
    int64_t poc = p->frame_hdr->frame_offset;
    int anchor  = (pkt->flags & AV_PKT_FLAG_KEY) && !poc;

    // A key frame is at frame_offset 0, so a step learnt after it still applies.
    dav2d->pts_step = libdav2d_frame_duration(c, pkt);

    if (dav2d->have_pts_base && poc < dav2d->last_poc && !anchor) {
        // The sequence restarted without a key frame packet to tell us.
        dav2d->pts_base = dav2d->last_pts + dav2d->pts_step - poc * dav2d->pts_step;
    } else if ((anchor || !dav2d->have_pts_base) && pkt->pts != AV_NOPTS_VALUE) {
        dav2d->pts_base = pkt->pts - poc * dav2d->pts_step;
        dav2d->have_pts_base = 1;
    }
    dav2d->last_poc = poc;

    if (dav2d->have_pts_base) {
        frame->pts      = dav2d->pts_base + poc * dav2d->pts_step;
        frame->duration = dav2d->pts_step;
        dav2d->last_pts = frame->pts;
    }
    frame->pkt_dts = frame->pts;
}

static int libdav2d_receive_frame(AVCodecContext *c, AVFrame *frame)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dPicture pic = { 0 }, *p = &pic;
    const AVPacket *pkt;
    enum Dav2dEventFlags event_flags = 0;
    enum AVPixelFormat pix_fmt;
    int res, key;

    do {
        res = libdav2d_receive_frame_internal(c, p);
    } while (res > 0);

    if (res < 0)
        return res;

    av_assert0(p->data[0] && p->allocator_data);

    // This requires the custom allocator above
    frame->buf[0] = av_buffer_ref(p->allocator_data);
    if (!frame->buf[0]) {
        dav2d_picture_unref(p);
        return AVERROR(ENOMEM);
    }

    frame->data[0] = p->data[0];
    frame->data[1] = p->data[1];
    frame->data[2] = p->data[2];
    frame->linesize[0] = p->stride[0];
    frame->linesize[1] = p->stride[1];
    frame->linesize[2] = p->stride[1];

    dav2d_get_event_flags(dav2d->c, &event_flags);
    if (c->pix_fmt == AV_PIX_FMT_NONE || event_flags & DAV2D_EVENT_FLAG_NEW_SEQUENCE)
        libdav2d_init_params(c, p->seq_hdr);

    libdav2d_apply_content_interpretation(c, p->ci);
    pix_fmt = libdav2d_pix_fmt(&p->p, c->colorspace);
    if (pix_fmt == AV_PIX_FMT_NONE) {
        res = AVERROR_PATCHWELCOME;
        goto fail;
    }
    c->pix_fmt = pix_fmt;

    res = ff_decode_frame_props(c, frame);
    if (res < 0)
        goto fail;

    frame->width = p->p.w;
    frame->height = p->p.h;
    if (c->width != p->p.w || c->height != p->p.h) {
        res = ff_set_dimensions(c, p->p.w, p->p.h);
        if (res < 0)
            goto fail;
    }

    if (p->ci && p->ci->aspect_ratio_info_present && p->ci->sar.w && p->ci->sar.h) {
        av_reduce(&frame->sample_aspect_ratio.num,
                  &frame->sample_aspect_ratio.den,
                  p->ci->sar.w, p->ci->sar.h, INT_MAX);
        ff_set_sar(c, frame->sample_aspect_ratio);
    }

    libdav2d_apply_crop(frame, p->seq_hdr);

    pkt = (const AVPacket *)p->m.user_data.data;

    // match timestamps and packet size
    res = ff_decode_frame_props_from_pkt(c, frame, pkt);
    if (res < 0)
        goto fail;

    libdav2d_set_pts(c, frame, p, pkt);

    // dav2d does not report the frame type of a shown key frame as a key
    // frame in every case, so also trust the packet flags set by the parser.
    key = p->frame_hdr->frame_type == DAV2D_FRAME_TYPE_KEY ||
          ((pkt->flags & AV_PKT_FLAG_KEY) && !p->frame_hdr->frame_offset);
    if (key)
        frame->flags |= AV_FRAME_FLAG_KEY;
    else
        frame->flags &= ~AV_FRAME_FLAG_KEY;

    switch (key ? DAV2D_FRAME_TYPE_KEY : p->frame_hdr->frame_type) {
    case DAV2D_FRAME_TYPE_KEY:
    case DAV2D_FRAME_TYPE_INTRA:
        frame->pict_type = AV_PICTURE_TYPE_I;
        break;
    case DAV2D_FRAME_TYPE_INTER:
        frame->pict_type = AV_PICTURE_TYPE_P;
        break;
    case DAV2D_FRAME_TYPE_SWITCH:
        frame->pict_type = AV_PICTURE_TYPE_SP;
        break;
    default:
        res = AVERROR_INVALIDDATA;
        goto fail;
    }

    if (p->mastering_display) {
        AVMasteringDisplayMetadata *mastering;

        res = ff_decode_mastering_display_new(c, frame, &mastering);
        if (res < 0)
            goto fail;

        if (mastering) {
            for (int i = 0; i < 3; i++) {
                mastering->display_primaries[i][0] = av_make_q(p->mastering_display->primaries[i][0], 1 << 16);
                mastering->display_primaries[i][1] = av_make_q(p->mastering_display->primaries[i][1], 1 << 16);
            }
            mastering->white_point[0] = av_make_q(p->mastering_display->white_point[0], 1 << 16);
            mastering->white_point[1] = av_make_q(p->mastering_display->white_point[1], 1 << 16);

            mastering->max_luminance = av_make_q(p->mastering_display->max_luminance, 1 << 8);
            mastering->min_luminance = av_make_q(p->mastering_display->min_luminance, 1 << 14);

            mastering->has_primaries = 1;
            mastering->has_luminance = 1;
        }
    }
    if (p->content_light) {
        AVContentLightMetadata *light;

        res = ff_decode_content_light_new(c, frame, &light);
        if (res < 0)
            goto fail;

        if (light) {
            light->MaxCLL = p->content_light->max_content_light_level;
            light->MaxFALL = p->content_light->max_frame_average_light_level;
        }
    }
    if (p->itut_t35) {
        for (size_t i = 0; i < p->n_itut_t35; i++) {
            res = parse_itut_t35_metadata(&p->itut_t35[i], c, frame);
            if (res < 0)
                goto fail;
        }
    }

    res = 0;
fail:
    dav2d_picture_unref(p);
    if (res < 0)
        av_frame_unref(frame);
    return res;
}

static av_cold int libdav2d_close(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;

    av_buffer_pool_uninit(&dav2d->pool);
    dav2d_data_unref(&dav2d->data);
    dav2d_close(&dav2d->c);

    return 0;
}

#define OFFSET(x) offsetof(Libdav2dContext, x)
#define VD AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_DECODING_PARAM
static const AVOption libdav2d_options[] = {
    { "max_frame_delay", "Max frame delay", OFFSET(max_frame_delay), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 256, VD },
    { "oppoint",  "Select an operating point of the scalable bitstream", OFFSET(operating_point), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 31, VD },
    { "alllayers", "Output all spatial layers", OFFSET(all_layers), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VD },
    { NULL }
};

static const AVClass libdav2d_class = {
    .class_name = "libdav2d decoder",
    .item_name  = av_default_item_name,
    .option     = libdav2d_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_libdav2d_decoder = {
    .p.name         = "libdav2d",
    CODEC_LONG_NAME("dav2d AV2 decoder by VideoLAN"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AV2,
    .priv_data_size = sizeof(Libdav2dContext),
    .init           = libdav2d_init,
    .close          = libdav2d_close,
    .flush          = libdav2d_flush,
    FF_CODEC_RECEIVE_FRAME_CB(libdav2d_receive_frame),
    .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_OTHER_THREADS,
    .caps_internal  = FF_CODEC_CAP_SETS_FRAME_PROPS |
                      FF_CODEC_CAP_AUTO_THREADS,
    .p.priv_class   = &libdav2d_class,
    .p.wrapper_name = "libdav2d",
};
