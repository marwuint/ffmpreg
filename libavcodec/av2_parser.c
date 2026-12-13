/*
 * AV2 parser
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
 * Header-only AV2 parser: it expects whole temporal units (as delivered by
 * IVF and the raw OBU demuxer) and only classifies them, flagging temporal
 * units that contain a key frame OBU so
 * that demuxers and seeking can use them as random access points.
 */

#include "libavutil/macros.h"

#include "av2_parse.h"
#include "avcodec.h"
#include "parser.h"
#include "parser_internal.h"

/* Temporal units are in decode order, and IVF and Matroska store only their
 * pts: lavf rebuilds the dts from this many pictures of reorder, the deepest
 * of six temporal layers. */
#define AV2_REORDER_DEPTH 5

static int av2_parser_parse(AVCodecParserContext *ctx, AVCodecContext *avctx,
                            const uint8_t **out_data, int *out_size,
                            const uint8_t *data, int size)
{
    int pos = 0;

    *out_data = data;
    *out_size = size;

    avctx->has_b_frames = FFMAX(avctx->has_b_frames, AV2_REORDER_DEPTH);
    ctx->key_frame         = -1;
    ctx->pict_type         = AV_PICTURE_TYPE_NONE;
    ctx->picture_structure = AV_PICTURE_STRUCTURE_UNKNOWN;

    while (pos < size) {
        int64_t obu_size;
        int type, len = ff_av2_parse_obu_header(data + pos, size - pos, &type, &obu_size);

        if (len < 0 || obu_size > size - pos - len)
            break;
        pos += len + obu_size;

        switch (type) {
        case AV2_OBU_CLOSED_LOOP_KEY:
        case AV2_OBU_OPEN_LOOP_KEY:
            ctx->key_frame = 1;
            ctx->pict_type = AV_PICTURE_TYPE_I;
            ctx->picture_structure = AV_PICTURE_STRUCTURE_FRAME;
            break;
        case AV2_OBU_LEADING_TILE_GROUP:
        case AV2_OBU_TILE_GROUP:
        case AV2_OBU_SWITCH:
        case AV2_OBU_LEADING_SEF:
        case AV2_OBU_SEF:
        case AV2_OBU_LEADING_TIP:
        case AV2_OBU_TIP:
        case AV2_OBU_BRIDGE:
        case AV2_OBU_RAS:
            if (ctx->key_frame < 0)
                ctx->key_frame = 0;
            ctx->picture_structure = AV_PICTURE_STRUCTURE_FRAME;
            break;
        }
    }

    return size;
}

const FFCodecParser ff_av2_parser = {
    PARSER_CODEC_LIST(AV_CODEC_ID_AV2),
    .parse = av2_parser_parse,
};
