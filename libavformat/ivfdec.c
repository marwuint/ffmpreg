/*
 * Copyright (c) 2010 David Conrad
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

#include "libavcodec/av2_parse.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"
#include "riff.h"
#include "libavutil/intreadwrite.h"

typedef struct IVFDemuxContext {
    // AV2 only: the IVF frame being split into temporal units
    AVPacket *frame;
    int frame_pos;
    int64_t next_pts;
    // An IVF frame held several temporal units, as avmenc writes them.
    int packed;
} IVFDemuxContext;

static int probe(const AVProbeData *p)
{
    if (AV_RL32(p->buf) == MKTAG('D','K','I','F')
        && !AV_RL16(p->buf+4) && AV_RL16(p->buf+6) == 32)
        return AVPROBE_SCORE_MAX-2;

    return 0;
}

static int read_header(AVFormatContext *s)
{
    AVStream *st;
    AVRational time_base;
    uint8_t unused[4];
    int ret;

    avio_rl32(s->pb); // DKIF
    avio_rl16(s->pb); // version
    avio_rl16(s->pb); // header size

    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);


    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_tag  = avio_rl32(s->pb);
    st->codecpar->codec_id   = ff_codec_get_id(ff_codec_bmp_tags, st->codecpar->codec_tag);
    st->codecpar->width      = avio_rl16(s->pb);
    st->codecpar->height     = avio_rl16(s->pb);
    time_base.den            = avio_rl32(s->pb);
    time_base.num            = avio_rl32(s->pb);
    st->nb_frames            = avio_rl32(s->pb);
    ret = avio_read(s->pb, unused, 4);
    if (ret < 4)
        return ret < 0 ? ret : AVERROR_INVALIDDATA;

    // Infer duration from nb_frames, in order to be backward compatible with
    // previous IVF demuxer.
    // It is popular to configure time_base to 1/frame_rate by IVF muxer, that
    // the duration happens to be the same with nb_frames. See
    // `https://chromium.googlesource.com/webm/vp8-test-vectors/+/refs/heads/main`
    st->duration             = st->nb_frames;

    ffstream(st)->need_parsing = AVSTREAM_PARSE_HEADERS;

    if (st->codecpar->codec_id == AV_CODEC_ID_AV2) {
        IVFDemuxContext *ivf = s->priv_data;

        ivf->frame = av_packet_alloc();
        if (!ivf->frame)
            return AVERROR(ENOMEM);
        ivf->next_pts = AV_NOPTS_VALUE;
    }

    if (!time_base.den || !time_base.num) {
        av_log(s, AV_LOG_WARNING, "Invalid time base, assuming 1/25\n");
        time_base = (AVRational) { 1, 25 };
    }

    avpriv_set_pts_info(st, 64, time_base.num, time_base.den);

    return 0;
}

/**
 * avmenc puts several temporal units into one IVF frame and stamps the
 * frame with a timestamp that follows neither the coding nor the display
 * order. Hand out one temporal unit per packet instead, numbering them
 * consecutively, one tick each. Every IVF frame that starts with a key frame
 * restarts the numbering from its own timestamp, which avmenc does set
 * correctly, so that seeking to a key frame gives the right time.
 *
 * Writers such as nyav2enc and the ivf muxer put one temporal unit in each
 * IVF frame, stamped with its display time. Until a frame holds several
 * units, frames pass through with their timestamps; avmenc's first frame is
 * a lone key frame with a correct timestamp, so both writers agree on it.
 */
static int av2_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    IVFDemuxContext *ivf = s->priv_data;
    const AVPacket *frame = ivf->frame;
    int64_t obu_size;
    int type, len, pos, key = 0;

    if (s->io_repositioned) {
        av_packet_unref(ivf->frame);
        s->io_repositioned = 0;
    }

    if (!frame->size) {
        int size = avio_rl32(s->pb);
        int64_t pts = avio_rl64(s->pb);
        int ret;

        if (avio_feof(s->pb))
            return AVERROR_EOF;
        ret = av_get_packet(s->pb, ivf->frame, size);
        if (ret < 0)
            return ret;
        if (!ret)
            return AVERROR_INVALIDDATA;
        ivf->frame->pos -= 12;
        ivf->frame_pos = 0;

        if (!ivf->packed) {
            int units = 0;

            for (pos = 0; pos < frame->size; pos += len + obu_size) {
                len = ff_av2_parse_obu_header(frame->data + pos, frame->size - pos,
                                              &type, &obu_size);
                if (len < 0 || obu_size > frame->size - pos - len)
                    break;
                units += type == AV2_OBU_TEMPORAL_DELIMITER;
                key   |= ff_av2_obu_is_key(type);
            }
            if (units <= 1) {
                av_packet_move_ref(pkt, ivf->frame);
                pkt->stream_index = 0;
                pkt->pts = pts;
                if (key)
                    pkt->flags |= AV_PKT_FLAG_KEY;
                return 0;
            }
            ivf->packed = 1;
            key = 0;
        }

        len = ff_av2_parse_obu_header(frame->data, frame->size, &type, &obu_size);
        if (len >= 0 && type == AV2_OBU_TEMPORAL_DELIMITER) {
            // find out whether the first temporal unit is a key frame
            for (pos = 0; pos < frame->size; pos += len + obu_size) {
                len = ff_av2_parse_obu_header(frame->data + pos, frame->size - pos,
                                              &type, &obu_size);
                if (len < 0 || (pos && type == AV2_OBU_TEMPORAL_DELIMITER))
                    break;
                key |= ff_av2_obu_is_key(type);
            }
        }
        if (key || ivf->next_pts == AV_NOPTS_VALUE)
            ivf->next_pts = pts;
    }

    // Find the end of the next temporal unit.
    for (pos = ivf->frame_pos; pos < frame->size; pos += len + obu_size) {
        len = ff_av2_parse_obu_header(frame->data + pos, frame->size - pos,
                                      &type, &obu_size);
        if (len < 0 || obu_size > frame->size - pos - len) {
            pos = frame->size; // not an OBU stream, hand out the rest as is
            break;
        }
        if (type == AV2_OBU_TEMPORAL_DELIMITER && pos > ivf->frame_pos)
            break;
        key |= ff_av2_obu_is_key(type);
    }

    if (av_new_packet(pkt, pos - ivf->frame_pos) < 0)
        return AVERROR(ENOMEM);
    memcpy(pkt->data, frame->data + ivf->frame_pos, pkt->size);
    pkt->stream_index = 0;
    pkt->pos      = frame->pos;
    pkt->pts      = pkt->dts = ivf->next_pts++;
    pkt->duration = 1;
    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;

    ivf->frame_pos = pos;
    if (pos >= frame->size)
        av_packet_unref(ivf->frame);
    return 0;
}

static int read_packet(AVFormatContext *s, AVPacket *pkt)
{
    int ret, size;
    int64_t pts;

    if (s->streams[0]->codecpar->codec_id == AV_CODEC_ID_AV2)
        return av2_read_packet(s, pkt);

    size = avio_rl32(s->pb);
    pts  = avio_rl64(s->pb);

    ret = av_get_packet(s->pb, pkt, size);
    pkt->stream_index = 0;
    pkt->pts          = pts;
    pkt->pos         -= 12;

    return ret;
}

static int read_close(AVFormatContext *s)
{
    IVFDemuxContext *ivf = s->priv_data;

    av_packet_free(&ivf->frame);
    return 0;
}

const FFInputFormat ff_ivf_demuxer = {
    .p.name         = "ivf",
    .p.long_name    = NULL_IF_CONFIG_SMALL("On2 IVF"),
    .p.flags        = AVFMT_GENERIC_INDEX,
    .p.codec_tag    = (const AVCodecTag* const []){ ff_codec_bmp_tags, 0 },
    .priv_data_size = sizeof(IVFDemuxContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_probe     = probe,
    .read_header    = read_header,
    .read_packet    = read_packet,
    .read_close     = read_close,
};
