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

#ifndef AVFORMAT_AV2_H
#define AVFORMAT_AV2_H

#include <stdint.h>

#include "avio.h"

/**
 * The AV2 codec configuration record, the payload of the MP4 av2C box and the
 * Matroska V_AV2 CodecPrivate. It is not registered; it follows av1C:
 *
 *   marker (1) = 1, version (7) = 1
 *   seq_profile_idc (5), seq_tier (1), reserved (2) = 0
 *   seq_level_idx (5), reserved (3) = 0
 *   high_bitdepth (1), twelve_bit (1), monochrome (1),
 *   chroma_subsampling_x (1), chroma_subsampling_y (1), reserved (3) = 0
 *   configOBUs: the sequence header OBU, then any content interpretation OBU,
 *               each with its leading obu_size as in a temporal unit
 */
#define AV2C_HEADER_SIZE 4

/**
 * Write an av2C record.
 *
 * @param buf an av2C record, written as it is, or OBUs that hold a sequence
 *            header, such as a key temporal unit
 * @return >= 0 on success, AVERROR_INVALIDDATA without a sequence header
 */
int ff_isom_write_av2c(AVIOContext *pb, const uint8_t *buf, int size);

#endif /* AVFORMAT_AV2_H */
