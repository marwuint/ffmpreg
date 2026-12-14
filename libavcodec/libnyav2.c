/*
 * AV2 encoding via libnyav2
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

#include <nyav2.h>

#include "libavutil/avstring.h"
#include "libavutil/dict.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

/* Pictures in flight between send and receive; the encoder's pools hold far fewer. */
#define PTS_RING 1024
/* The most pictures a packet's decode order runs ahead of its display order: the hierarchy of
 * six temporal layers has picture 1 five packets after picture 0. */
#define REORDER_DEPTH 5

typedef struct LibNyAv2Context {
    const AVClass *class;
    NyAv2Encoder *enc;
    AVFrame *frame;

    int64_t pts[PTS_RING];
    int64_t sent;
    int64_t frame_duration;
    int eos;

    int preset;
    int qp;
    AVDictionary *params;
} LibNyAv2Context;

static int chroma_format(const AVPixFmtDescriptor *desc, enum NyAv2ChromaFormat *out)
{
    if (desc->nb_components == 1)
        *out = NYAV2_CHROMA_400;
    else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1)
        *out = NYAV2_CHROMA_420;
    else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0)
        *out = NYAV2_CHROMA_422;
    else if (desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0)
        *out = NYAV2_CHROMA_444;
    else
        return AVERROR(EINVAL);
    return 0;
}

typedef struct Arguments {
    char **argv;
    int argc;
} Arguments;

static int add_argument(Arguments *args, const char *name, const char *value)
{
    char **argv = av_realloc_array(args->argv, args->argc + 2, sizeof(*argv));

    if (!argv)
        return AVERROR(ENOMEM);
    args->argv = argv;
    argv[args->argc]     = av_asprintf("--%s", name);
    argv[args->argc + 1] = av_strdup(value);
    if (!argv[args->argc] || !argv[args->argc + 1]) {
        av_freep(&argv[args->argc]);
        av_freep(&argv[args->argc + 1]);
        return AVERROR(ENOMEM);
    }
    args->argc += 2;
    return 0;
}

static int add_int_argument(Arguments *args, const char *name, int64_t value)
{
    char text[32];

    snprintf(text, sizeof(text), "%"PRId64, value);
    return add_argument(args, name, text);
}

static int add_color_arguments(AVCodecContext *avctx, Arguments *args)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(avctx->pix_fmt);
    int ret = 0;

    if (avctx->color_primaries != AVCOL_PRI_UNSPECIFIED)
        ret = add_int_argument(args, "color-primaries", avctx->color_primaries);
    if (ret >= 0 && avctx->color_trc != AVCOL_TRC_UNSPECIFIED)
        ret = add_int_argument(args, "transfer-characteristics", avctx->color_trc);
    if (ret >= 0 && avctx->colorspace != AVCOL_SPC_UNSPECIFIED)
        ret = add_int_argument(args, "matrix-coefficients", avctx->colorspace);
    if (ret >= 0 && avctx->color_range != AVCOL_RANGE_UNSPECIFIED)
        ret = add_int_argument(args, "color-range", avctx->color_range == AVCOL_RANGE_JPEG);

    if (ret >= 0 && desc->log2_chroma_w && avctx->chroma_sample_location != AVCHROMA_LOC_UNSPECIFIED) {
        // AV2 positions start at zero. Only the horizontal offset matters for 4:2:2.
        int pos = avctx->chroma_sample_location - AVCHROMA_LOC_LEFT;
        if (!desc->log2_chroma_h)
            pos &= 1;
        ret = add_int_argument(args, "chroma-sample-position", pos);
    }
    return ret;
}

/* The wrapper's own options first, so that nyav2-params can override them. */
static int build_arguments(AVCodecContext *avctx, Arguments *args)
{
    LibNyAv2Context *ctx = avctx->priv_data;
    const AVDictionaryEntry *en = NULL;
    int ret = 0;

    if (ctx->preset >= 0)
        ret = add_int_argument(args, "preset", ctx->preset);
    if (ret >= 0 && ctx->qp >= 0)
        ret = add_int_argument(args, "qp", ctx->qp);
    if (ret >= 0 && avctx->thread_count > 0)
        ret = add_int_argument(args, "threads", avctx->thread_count);
    if (ret >= 0 && avctx->gop_size >= 0)
        ret = add_int_argument(args, "keyint", avctx->gop_size);
    if (ret >= 0 && avctx->bit_rate > 0) {
        ret = add_argument(args, "rc", avctx->rc_max_rate == avctx->bit_rate ? "cbr" : "vbr");
        if (ret >= 0)
            ret = add_int_argument(args, "tbr", avctx->bit_rate / 1000);
    }
    if (ret >= 0 && avctx->rc_max_rate > avctx->bit_rate)
        ret = add_int_argument(args, "mbr", avctx->rc_max_rate / 1000);
    if (ret >= 0)
        ret = add_color_arguments(avctx, args);
    while (ret >= 0 && (en = av_dict_iterate(ctx->params, en)))
        ret = add_argument(args, en->key, en->value);
    return ret;
}

static av_cold int libnyav2_init(AVCodecContext *avctx)
{
    LibNyAv2Context *ctx = avctx->priv_data;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(avctx->pix_fmt);
    NyAv2StreamInfo info = {
        .width            = avctx->width,
        .height           = avctx->height,
        .bit_depth        = desc->comp[0].depth,
        .bytes_per_sample = desc->comp[0].depth > 8 ? 2 : 1,
    };
    Arguments args = { 0 };
    char error[256];
    int ret;

    av_log(avctx, AV_LOG_VERBOSE, "libnyav2 %s\n", nyav2_version());

    ret = chroma_format(desc, &info.chroma_format);
    if (ret < 0)
        return ret;

    if (avctx->framerate.num > 0 && avctx->framerate.den > 0) {
        info.frame_rate_num = avctx->framerate.num;
        info.frame_rate_den = avctx->framerate.den;
    } else {
        info.frame_rate_num = avctx->time_base.den;
        info.frame_rate_den = avctx->time_base.num;
    }
    ctx->frame_duration = FFMAX(1, av_rescale_q(1, av_make_q(info.frame_rate_den,
                                                             info.frame_rate_num),
                                                avctx->time_base));

    ret = build_arguments(avctx, &args);
    if (ret >= 0) {
        ret = nyav2_encoder_open(&ctx->enc, &info, args.argc,
                                 (const char *const *)args.argv, error, sizeof(error));
        if (ret < 0) {
            av_log(avctx, AV_LOG_ERROR, "nyav2: %s\n", error);
            ret = AVERROR(EINVAL);
        }
    }
    for (int i = 0; i < args.argc; i++)
        av_free(args.argv[i]);
    av_free(args.argv);
    if (ret < 0)
        return ret;

    ctx->frame = av_frame_alloc();
    if (!ctx->frame)
        return AVERROR(ENOMEM);

    /* Packets leave in decode order, pictures in display order. */
    avctx->has_b_frames = REORDER_DEPTH;
    return 0;
}

static int64_t picture_pts(const LibNyAv2Context *ctx, int64_t index)
{
    if (index < 0)
        return ctx->pts[0] + index * ctx->frame_duration;
    return ctx->pts[index % PTS_RING];
}

static int output_packet(AVCodecContext *avctx, AVPacket *pkt, const NyAv2Packet *out)
{
    LibNyAv2Context *ctx = avctx->priv_data;
    int ret;

    if (ctx->sent - out->display_order > PTS_RING ||
        ctx->sent - (out->decode_order - REORDER_DEPTH) > PTS_RING) {
        av_log(avctx, AV_LOG_ERROR, "Too many pictures in flight\n");
        return AVERROR_BUG;
    }

    ret = ff_get_encode_buffer(avctx, pkt, out->size, 0);
    if (ret < 0)
        return ret;
    memcpy(pkt->data, out->data, out->size);

    pkt->pts = picture_pts(ctx, out->display_order);
    pkt->dts = picture_pts(ctx, out->decode_order - REORDER_DEPTH);
    if (pkt->dts > pkt->pts) {
        av_log(avctx, AV_LOG_WARNING,
               "Picture %"PRId64" is coded more than %d pictures late\n",
               out->display_order, REORDER_DEPTH);
        pkt->dts = pkt->pts;
    }
    if (out->key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    return 0;
}

static int send_frame(AVCodecContext *avctx, const AVFrame *frame)
{
    LibNyAv2Context *ctx = avctx->priv_data;
    const void *planes[3];
    ptrdiff_t strides[3];

    for (int i = 0; i < 3; i++) {
        planes[i]  = frame->data[i];
        strides[i] = frame->linesize[i];
    }
    ctx->pts[ctx->sent % PTS_RING] = frame->pts;
    ctx->sent++;
    if (nyav2_encoder_send_picture(ctx->enc, planes, strides,
                                   frame->pict_type == AV_PICTURE_TYPE_I) < 0)
        return AVERROR_EXTERNAL;
    return 0;
}

static int libnyav2_receive_packet(AVCodecContext *avctx, AVPacket *pkt)
{
    LibNyAv2Context *ctx = avctx->priv_data;
    NyAv2Packet out;
    int ret;

    for (;;) {
        ret = nyav2_encoder_receive_packet(ctx->enc, &out, ctx->eos);
        if (ret > 0)
            return output_packet(avctx, pkt, &out);
        if (ret < 0)
            return AVERROR_EOF;

        ret = ff_encode_get_frame(avctx, ctx->frame);
        if (ret == AVERROR_EOF) {
            nyav2_encoder_finish(ctx->enc);
            ctx->eos = 1;
            continue;
        }
        if (ret < 0)
            return ret;

        ret = send_frame(avctx, ctx->frame);
        av_frame_unref(ctx->frame);
        if (ret < 0)
            return ret;
    }
}

static av_cold int libnyav2_close(AVCodecContext *avctx)
{
    LibNyAv2Context *ctx = avctx->priv_data;

    if (ctx->enc)
        nyav2_encoder_close(&ctx->enc);
    av_frame_free(&ctx->frame);
    return 0;
}

#define OFFSET(x) offsetof(LibNyAv2Context, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "preset", "Speed preset, 0 (slow) to 13; -1 for nyav2's default",
      OFFSET(preset), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 13, VE },
    { "qp", "Quality, 0 (best) to 255; -1 for nyav2's default",
      OFFSET(qp), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 255, VE },
    { "nyav2-params", "Set nyav2enc options as a :-separated list of key=value pairs, e.g. tpl=0:cdef=1",
      OFFSET(params), AV_OPT_TYPE_DICT, { 0 }, 0, 0, VE },
    { NULL },
};

static const AVClass libnyav2_class = {
    .class_name = "libnyav2",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault libnyav2_defaults[] = {
    { "b",  "0"  },
    { "g",  "-1" },
    { NULL },
};

const FFCodec ff_libnyav2_encoder = {
    .p.name         = "libnyav2",
    CODEC_LONG_NAME("nyav2 AV2 encoder"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AV2,
    .priv_data_size = sizeof(LibNyAv2Context),
    .init           = libnyav2_init,
    FF_CODEC_RECEIVE_PACKET_CB(libnyav2_receive_packet),
    .close          = libnyav2_close,
    .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_OTHER_THREADS,
    .caps_internal  = FF_CODEC_CAP_NOT_INIT_THREADSAFE |
                      FF_CODEC_CAP_AUTO_THREADS | FF_CODEC_CAP_INIT_CLEANUP,
    CODEC_PIXFMTS(AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P12,
                  AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV422P12,
                  AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV444P12,
                  AV_PIX_FMT_GRAY10, AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY12),
    .p.priv_class   = &libnyav2_class,
    .defaults       = libnyav2_defaults,
    .p.wrapper_name = "libnyav2",
};
