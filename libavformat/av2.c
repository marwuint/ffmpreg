/*
 * AV2 helper functions for muxers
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
#include "libavcodec/get_bits.h"
#include "libavcodec/golomb.h"
#include "av2.h"
#include "avio.h"

/* One OBU: its start after obu_size, its length with obu_size, and its type. */
static int next_obu(const uint8_t *buf, int size, int *start, int *len, int *type)
{
    int64_t obu_size;
    int header = ff_av2_parse_obu_header(buf, size, type, &obu_size);

    if (header < 0 || obu_size > size - header)
        return AVERROR_INVALIDDATA;
    *start = header;
    *len   = header + obu_size;
    return 0;
}

static int is_obus(const uint8_t *buf, int size)
{
    int start, len, type;

    while (size > 0) {
        if (next_obu(buf, size, &start, &len, &type) < 0)
            return 0;
        buf  += len;
        size -= len;
    }
    return 1;
}

/* The fields of the av2C header from the start of the sequence header. */
static int parse_sequence_header(const uint8_t *obu, int size, uint8_t header[AV2C_HEADER_SIZE])
{
    static const uint8_t subsampling[4][2] = { { 1, 1 }, { 1, 1 }, { 0, 0 }, { 1, 0 } };
    GetBitContext gb;
    int profile, reduced, level, tier = 0, layout, depth, ret;
    int skip = 1 + (obu[0] >> 7); // header, and extension

    ret = init_get_bits8(&gb, obu + skip, size - skip);
    if (ret < 0)
        return ret;

    get_ue_golomb_long(&gb); // seq_header_id
    profile = get_bits(&gb, 5);
    reduced = get_bits1(&gb);
    level   = get_bits(&gb, 5);
    if (level >= 4 && !reduced)
        tier = get_bits1(&gb);
    layout = get_ue_golomb_long(&gb); // 4:2:0, 4:0:0, 4:4:4, 4:2:2
    depth  = get_ue_golomb_long(&gb); // 10, 8, 12 bits
    if (layout > 3 || depth > 2 || get_bits_left(&gb) < 0)
        return AVERROR_INVALIDDATA;

    header[0] = 0x81;
    header[1] = profile << 3 | tier << 2;
    header[2] = level << 3;
    header[3] = (depth != 1) << 7 | (depth == 2) << 6 | (layout == 1) << 5 |
                subsampling[layout][0] << 4 | subsampling[layout][1] << 3;
    return 0;
}

int ff_isom_write_av2c(AVIOContext *pb, const uint8_t *buf, int size)
{
    uint8_t header[AV2C_HEADER_SIZE];
    const uint8_t *obus = buf;
    int sequence_header = 0, start, len, type, ret;

    if (size > AV2C_HEADER_SIZE && buf[0] == 0x81 &&
        is_obus(buf + AV2C_HEADER_SIZE, size - AV2C_HEADER_SIZE)) {
        avio_write(pb, buf, size);
        return 0;
    }

    for (int left = size; left > 0; obus += len, left -= len) {
        ret = next_obu(obus, left, &start, &len, &type);
        if (ret < 0)
            return ret;
        if (type == AV2_OBU_SEQUENCE_HEADER && !sequence_header) {
            ret = parse_sequence_header(obus + start, len - start, header);
            if (ret < 0)
                return ret;
            sequence_header = 1;
        }
    }
    if (!sequence_header)
        return AVERROR_INVALIDDATA;

    avio_write(pb, header, sizeof(header));
    obus = buf;
    for (int left = size; left > 0; obus += len, left -= len) {
        next_obu(obus, left, &start, &len, &type);
        if (type == AV2_OBU_SEQUENCE_HEADER || type == AV2_OBU_CONTENT_INTERPRETATION)
            avio_write(pb, obus, len);
    }
    return 0;
}
