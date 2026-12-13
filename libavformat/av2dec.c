/*
 * AV2 raw OBU demuxer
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

/**
 * @file
 * Demuxer for raw AV2 streams: a plain sequence of length-prefixed OBUs, as
 * written by avmenc --obu. One packet is one temporal unit, which starts at
 * a temporal delimiter OBU. The stream carries no timestamps, so the frame
 * rate is an option, as for the AV1 OBU demuxer.
 */

#include "libavutil/opt.h"
#include "libavcodec/av2_parse.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"

#define MAX_OBU_PREFIX 16

typedef struct AV2OBUDemuxContext {
    const AVClass *class;
    AVRational framerate;
} AV2OBUDemuxContext;

static int av2_obu_probe(const AVProbeData *p)
{
    int pos = 0, seq = 0, first = 1;

    while (pos < p->buf_size) {
        int64_t obu_size;
        int type, len = ff_av2_parse_obu_header(p->buf + pos, p->buf_size - pos,
                                                &type, &obu_size);

        if (len < 0)
            break;
        if (first && type != AV2_OBU_TEMPORAL_DELIMITER)
            return 0;
        first = 0;

        switch (type) {
        case AV2_OBU_SEQUENCE_HEADER:
            seq = 1;
            break;
        case AV2_OBU_CLOSED_LOOP_KEY:
        case AV2_OBU_OPEN_LOOP_KEY:
            return seq ? AVPROBE_SCORE_EXTENSION + 1 : 0;
        case AV2_OBU_TEMPORAL_DELIMITER:
        case AV2_OBU_MULTI_FRAME_HEADER:
        case AV2_OBU_METADATA:
        case AV2_OBU_METADATA_GROUP:
        case AV2_OBU_LAYER_CONFIG_RECORD:
        case AV2_OBU_ATLAS_SEGMENT:
        case AV2_OBU_OPERATING_POINT_SET:
        case AV2_OBU_MSDO:
        case AV2_OBU_QUANT_MATRIX:
        case AV2_OBU_FILM_GRAIN_MODEL:
        case AV2_OBU_CONTENT_INTERPRETATION:
        case AV2_OBU_PADDING:
            break;
        default:
            return 0;
        }
        pos += len + obu_size;
    }

    // The buffer ended before the first key frame; ask for more data.
    return seq ? AVPROBE_SCORE_EXTENSION / 2 : 0;
}

static int av2_obu_read_header(AVFormatContext *s)
{
    AV2OBUDemuxContext *c = s->priv_data;
    AVStream *st;

    if (c->framerate.num <= 0 || c->framerate.den <= 0) {
        av_log(s, AV_LOG_ERROR, "Invalid frame rate\n");
        return AVERROR(EINVAL);
    }

    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);

    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id   = AV_CODEC_ID_AV2;
    st->avg_frame_rate       = c->framerate;
    ffstream(st)->need_parsing = AVSTREAM_PARSE_HEADERS;
    // One tick is one frame. The decoder derives the timestamps of the pictures
    // from the display order and the packet duration.
    avpriv_set_pts_info(st, 64, c->framerate.den, c->framerate.num);

    return 0;
}

static int av2_obu_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    uint8_t prefix[MAX_OBU_PREFIX];
    int ret, got_obu = 0, key = 0;

    ret = ffio_ensure_seekback(s->pb, MAX_OBU_PREFIX);
    if (ret < 0)
        return ret;

    for (;;) {
        int64_t obu_size;
        int type, len, size;

        // Peek at the next OBU to find out where the temporal unit ends.
        size = avio_read(s->pb, prefix, sizeof(prefix));
        if (size <= 0) {
            if (got_obu)
                break;
            return size < 0 ? size : AVERROR_EOF;
        }
        avio_seek(s->pb, -size, SEEK_CUR);

        len = ff_av2_parse_obu_header(prefix, size, &type, &obu_size);
        if (len < 0) {
            if (got_obu)
                break;
            av_log(s, AV_LOG_ERROR, "Invalid OBU header\n");
            return AVERROR_INVALIDDATA;
        }
        if (got_obu && type == AV2_OBU_TEMPORAL_DELIMITER)
            break;
        if (!got_obu && type != AV2_OBU_TEMPORAL_DELIMITER)
            av_log(s, AV_LOG_WARNING, "Temporal unit does not start with a temporal delimiter\n");

        key |= ff_av2_obu_is_key(type);

        ret = got_obu ? av_append_packet(s->pb, pkt, len + obu_size)
                      : av_get_packet(s->pb, pkt, len + obu_size);
        if (ret < 0)
            return ret;
        if (ret != len + obu_size) {
            // Truncated final OBU: keep what has been read, if anything.
            av_log(s, AV_LOG_WARNING, "Truncated OBU\n");
            break;
        }
        got_obu = 1;
    }

    if (!got_obu)
        return AVERROR_EOF;
    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    return 0;
}

#define OFFSET(x) offsetof(AV2OBUDemuxContext, x)
#define DEC AV_OPT_FLAG_DECODING_PARAM
static const AVOption av2_obu_options[] = {
    { "framerate", "", OFFSET(framerate), AV_OPT_TYPE_VIDEO_RATE, { .str = "25" }, 0, INT_MAX, DEC },
    { NULL },
};

static const AVClass av2_obu_demuxer_class = {
    .class_name = "AV2 OBU demuxer",
    .item_name  = av_default_item_name,
    .option     = av2_obu_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_av2_obu_demuxer = {
    .p.name         = "av2obu",
    .p.long_name    = NULL_IF_CONFIG_SMALL("AV2 low overhead OBU"),
    .p.extensions   = "obu",
    .p.flags        = AVFMT_GENERIC_INDEX | AVFMT_NOTIMESTAMPS,
    .p.priv_class   = &av2_obu_demuxer_class,
    .priv_data_size = sizeof(AV2OBUDemuxContext),
    .read_probe     = av2_obu_probe,
    .read_header    = av2_obu_read_header,
    .read_packet    = av2_obu_read_packet,
};
