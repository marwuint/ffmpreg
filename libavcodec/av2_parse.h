/*
 * AV2 OBU header helpers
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

#ifndef AVCODEC_AV2_PARSE_H
#define AVCODEC_AV2_PARSE_H

#include <limits.h>
#include <stdint.h>

/**
 * @file
 * AV2 bitstreams are a sequence of length-prefixed OBUs:
 *
 *   obu_length  leb128, counts everything after itself
 *   obu_header  1 byte: extension_flag(1) obu_type(5) tlayer_id(2)
 *   [extension] 1 byte if extension_flag: mlayer_id(3) xlayer_id(5)
 *   payload
 *
 * A temporal unit starts with a temporal delimiter OBU.
 */

enum AV2OBUType {
    AV2_OBU_SEQUENCE_HEADER     = 1,
    AV2_OBU_TEMPORAL_DELIMITER  = 2,
    AV2_OBU_MULTI_FRAME_HEADER  = 3,
    AV2_OBU_CLOSED_LOOP_KEY     = 4,
    AV2_OBU_OPEN_LOOP_KEY       = 5,
    AV2_OBU_LEADING_TILE_GROUP  = 6,
    AV2_OBU_TILE_GROUP          = 7,
    AV2_OBU_METADATA            = 8,
    AV2_OBU_METADATA_GROUP      = 9,
    AV2_OBU_SWITCH              = 10,
    AV2_OBU_LEADING_SEF         = 11,
    AV2_OBU_SEF                 = 12,
    AV2_OBU_LEADING_TIP         = 13,
    AV2_OBU_TIP                 = 14,
    AV2_OBU_BUFFER_REMOVAL_TIMING = 15,
    AV2_OBU_LAYER_CONFIG_RECORD = 16,
    AV2_OBU_ATLAS_SEGMENT       = 17,
    AV2_OBU_OPERATING_POINT_SET = 18,
    AV2_OBU_BRIDGE              = 19,
    AV2_OBU_MSDO                = 20,
    AV2_OBU_RAS                 = 21,
    AV2_OBU_QUANT_MATRIX        = 22,
    AV2_OBU_FILM_GRAIN_MODEL    = 23,
    AV2_OBU_CONTENT_INTERPRETATION = 24,
    AV2_OBU_PADDING             = 25,
};

/**
 * Parse the length prefix and the header of the OBU at the start of buf.
 *
 * @param[out] type     obu_type
 * @param[out] obu_size obu_length, i.e. the size of everything after the
 *                      length prefix
 * @return the number of bytes used by the length prefix (so the whole OBU
 *         is the return value plus *obu_size bytes long), or a negative
 *         value if buf does not start with a complete length prefix and
 *         header.
 */
static inline int ff_av2_parse_obu_header(const uint8_t *buf, int buf_size,
                                          int *type, int64_t *obu_size)
{
    uint64_t val = 0;
    int i = 0, more, ext;

    do {
        if (i >= buf_size)
            return -1;
        more  = buf[i] & 0x80;
        val  |= (uint64_t)(buf[i] & 0x7f) << (i * 7);
        i++;
    } while (more && i < 8);
    if (more || val > INT_MAX)
        return -1;

    if (i >= buf_size)
        return -1;
    ext   = buf[i] >> 7;
    *type = (buf[i] >> 2) & 0x1f;
    if (val < 1 + ext || (ext && i + 1 >= buf_size))
        return -1;

    *obu_size = val;
    return i;
}

static inline int ff_av2_obu_is_key(int type)
{
    return type == AV2_OBU_CLOSED_LOOP_KEY || type == AV2_OBU_OPEN_LOOP_KEY;
}

#endif /* AVCODEC_AV2_PARSE_H */
