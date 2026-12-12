/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

/**
 * Clean-room C11 Apple Lossless packet decoder (`lossless_alac.h`), written from the ALAC bitstream specification and
 * verified bit-for-bit against Apple's `afconvert` and ffmpeg.
 *
 * Code is placed in `LOSSLESS_ALAC_CODE_SECTION` (see `lossless_platform.h`). Every function that owns a loop is
 * `LOSSLESS_INTERRUPTIBLE`, and the bit reader's helpers are forced inline into them, so real-time interrupts are never
 * held off by a decode loop. Nothing is 64-bit: the reader keeps a 32-bit logical bit position and loads 32-bit
 * windows, and every predictor sum wraps in `uint32_t` as the format specifies, so no 64-bit shift or 64-bit multiply
 * runtime helper is ever emitted on 32-bit fixed-point embedded DSPs.
 */
#include "lossless_alac.h"

#include <stddef.h>
#include <stdint.h>

#include "lossless_platform.h"

/** Element tags: single channel, channel pair, data stream, filler and end. */
#define LOSSLESS_ALAC_ID_SCE 0u
#define LOSSLESS_ALAC_ID_CPE 1u
#define LOSSLESS_ALAC_ID_DSE 4u
#define LOSSLESS_ALAC_ID_FIL 6u
#define LOSSLESS_ALAC_ID_END 7u

/** Adaptive Golomb: the history's fraction bits, the zero-run trigger and the zero-run Rice parameter's terms. */
#define LOSSLESS_ALAC_QBSHIFT 9u
/** A history under this starts a zero run: `QB >> MMULSHIFT`, `512 >> 2`. */
#define LOSSLESS_ALAC_ZERO_RUN_HISTORY 128u
#define LOSSLESS_ALAC_MDENSHIFT 6u
#define LOSSLESS_ALAC_MOFF 16u
#define LOSSLESS_ALAC_BITOFF 24u
/** A unary prefix this long is an escape: the value follows raw. */
#define LOSSLESS_ALAC_MAX_PREFIX 9u
/** A zero run's escaped length is 16 bits. */
#define LOSSLESS_ALAC_RUN_BITS 16u
/** A value past this pins the history to it. */
#define LOSSLESS_ALAC_MEAN_CLAMP 0xffffu
/** A zero run this long or longer isn't followed by a value offset by 1. */
#define LOSSLESS_ALAC_RUN_LIMIT 65535u

/** Prediction modes: one adaptive pass, or a first-order pass (`31` coefficients' code) and then the adaptive pass. */
#define LOSSLESS_ALAC_MODE_ADAPTIVE 0u
#define LOSSLESS_ALAC_MODE_TWICE 15u
/** `num_coefs` that codes a first-order running sum rather than an adaptive predictor. */
#define LOSSLESS_ALAC_RUNNING_SUM 31u
#define LOSSLESS_ALAC_MAX_COEFS 31u

/**
 * MSB-first bit reader over `bytes[0..byte_len]` keeping only a logical bit position, `bit_pos <= bit_len`. A read past
 * the end sets `status` to `LOSSLESS_ALAC_NEED_DATA` and returns 0 without moving; reads after that return 0 too.
 */
struct lossless_alac_reader {
    const uint8_t *bytes;
    uint32_t byte_len;
    uint32_t bit_len;
    uint32_t bit_pos;
    uint32_t status;
};

/** One channel's coded predictor. */
struct lossless_alac_predictor {
    uint32_t mode;
    uint32_t den_shift;
    uint32_t pb_factor;
    uint32_t num_coefs;
    int16_t coefs[LOSSLESS_ALAC_MAX_COEFS];
};

/** The byte at `index`, or 0 past `byte_len`. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_byte)
static inline uint32_t lossless_alac_byte(const uint8_t *bytes, uint32_t byte_len, uint32_t index)
{
    return index < byte_len ? (uint32_t)bytes[index] : 0u;
}

/**
 * The 32 bits from `bit_pos`, exact: a 4-byte `LDNW` window topped up from the fifth byte, or the tail's bytes one at a
 * time near `byte_len`, zero past it. Never reads past `byte_len`.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_peek32)
static inline uint32_t lossless_alac_peek32(const uint8_t *bytes, uint32_t byte_len, uint32_t bit_pos)
{
    const uint32_t byte_pos = bit_pos >> 3u;
    const uint32_t offset = bit_pos & 7u;
    uint32_t word;
    uint32_t next;

    if (byte_len >= 5u && byte_pos <= byte_len - 5u) {
        word = lossless_load_be32(bytes + byte_pos);
        next = bytes[byte_pos + 4u];
    } else {
        word = (lossless_alac_byte(bytes, byte_len, byte_pos) << 24u)
               | (lossless_alac_byte(bytes, byte_len, byte_pos + 1u) << 16u)
               | (lossless_alac_byte(bytes, byte_len, byte_pos + 2u) << 8u)
               | lossless_alac_byte(bytes, byte_len, byte_pos + 3u);
        next = lossless_alac_byte(bytes, byte_len, byte_pos + 4u);
    }

    /* `next >> (8 - offset)` is 0 when `offset` is 0: a byte shifted right by 8. */
    return (word << offset) | (next >> (8u - offset));
}

/**
 * The 4 bytes at `bit_pos`'s byte, shifted up by its bit offset: `32 - (bit_pos & 7)` (at least 25) stream bits, then
 * zeros. This is the window Apple's decoder takes a Rice code from, so a Rice parameter past 16 reads what it reads.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_rice_window)
static inline uint32_t lossless_alac_rice_window(const uint8_t *bytes, uint32_t byte_len, uint32_t bit_pos)
{
    const uint32_t byte_pos = bit_pos >> 3u;
    uint32_t word;

    if (byte_len >= 4u && byte_pos <= byte_len - 4u) {
        word = lossless_load_be32(bytes + byte_pos);
    } else {
        word = (lossless_alac_byte(bytes, byte_len, byte_pos) << 24u)
               | (lossless_alac_byte(bytes, byte_len, byte_pos + 1u) << 16u)
               | (lossless_alac_byte(bytes, byte_len, byte_pos + 2u) << 8u)
               | lossless_alac_byte(bytes, byte_len, byte_pos + 3u);
    }

    return word << (bit_pos & 7u);
}

/** Reads `count` (`0..32`) bits as an unsigned value. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_read)
static inline uint32_t lossless_alac_read(struct lossless_alac_reader *reader, uint32_t count)
{
    uint32_t value;

    if (count == 0u || reader->status != LOSSLESS_ALAC_OK) {
        return 0u;
    }
    if (reader->bit_len - reader->bit_pos < count) {
        reader->status = LOSSLESS_ALAC_NEED_DATA;
        return 0u;
    }

    value = lossless_alac_peek32(reader->bytes, reader->byte_len, reader->bit_pos) >> (32u - count);
    reader->bit_pos += count;

    return value;
}

/** Moves past `bits` bits of bytes the decoder doesn't use. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_skip)
static inline void lossless_alac_skip(struct lossless_alac_reader *reader, uint32_t bits)
{
    if (reader->status != LOSSLESS_ALAC_OK) {
        return;
    }
    if (reader->bit_len - reader->bit_pos < bits) {
        reader->status = LOSSLESS_ALAC_NEED_DATA;
        return;
    }

    reader->bit_pos += bits;
}

static uint32_t lossless_alac_decode_element(struct lossless_alac_reader *reader,
                                             const struct lossless_alac_config *cfg, int32_t *out_ch0, int32_t *out_ch1,
                                             uint32_t *shift_buf, struct lossless_alac_packet_info *out_info);

LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
uint32_t lossless_alac_parse_atom(const uint8_t *atom, uint32_t atom_len, struct lossless_alac_config *out)
{
    uint32_t frame_length;
    uint32_t sample_rate;
    uint32_t bit_depth;
    uint32_t channels;
    uint32_t kb;

    if (atom == NULL || out == NULL || atom_len < LOSSLESS_ALAC_MIN_ATOM_BYTES
        || atom_len > LOSSLESS_ALAC_MAX_ATOM_BYTES) {
        return LOSSLESS_ALAC_INVALID_HEADER;
    }
    if (lossless_load_be32(atom) != atom_len || atom[4] != (uint8_t)'a' || atom[5] != (uint8_t)'l'
        || atom[6] != (uint8_t)'a' || atom[7] != (uint8_t)'c' || lossless_load_be32(atom + 8) != 0u) {
        return LOSSLESS_ALAC_INVALID_HEADER;
    }

    /* `ALACSpecificConfig` follows the version and flags: frame length, compatible version, bit depth, pb, mb, kb,
     * channels, max run, max frame bytes, average bit rate and sample rate. */
    frame_length = lossless_load_be32(atom + 12);
    bit_depth = atom[17];
    kb = atom[20];
    channels = atom[21];
    sample_rate = lossless_load_be32(atom + 32);
    /* `kb` 0 is a verbatim-only stream's (ffmpeg's compression level 0); its compressed elements are refused. */
    if (atom[16] != 0u || frame_length == 0u || sample_rate == 0u || kb > 31u) {
        return LOSSLESS_ALAC_INVALID_HEADER;
    }
    if (frame_length > LOSSLESS_ALAC_MAX_FRAME_LENGTH || (bit_depth != 16u && bit_depth != 24u)
        || (channels != 1u && channels != 2u) || sample_rate < LOSSLESS_ALAC_MIN_SAMPLE_RATE
        || sample_rate > LOSSLESS_ALAC_MAX_SAMPLE_RATE) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }

    out->frame_length = frame_length;
    out->sample_rate = sample_rate;
    out->max_run = (uint16_t)(((uint32_t)atom[22] << 8u) | (uint32_t)atom[23]);
    out->bit_depth = (uint8_t)bit_depth;
    out->channels = (uint8_t)channels;
    out->pb = atom[18];
    out->mb = atom[19];
    out->kb = (uint8_t)kb;
    out->reserved[0] = 0u;

    return LOSSLESS_ALAC_OK;
}

/** The packet's audio element's header: how many samples it holds and how they're coded. */
struct lossless_alac_element_header {
    uint32_t num_samples;
    uint32_t bytes_shifted;
    uint32_t escape;
};

static uint32_t lossless_alac_check_config(const struct lossless_alac_config *cfg);
static void lossless_alac_reader_start(struct lossless_alac_reader *reader, const uint8_t *payload,
                                       uint32_t payload_len);
static uint32_t lossless_alac_find_audio(struct lossless_alac_reader *reader, const struct lossless_alac_config *cfg);
static uint32_t lossless_alac_read_element_header(struct lossless_alac_reader *reader,
                                                  const struct lossless_alac_config *cfg,
                                                  struct lossless_alac_element_header *header);

/**
 * Finds the packet's audio element past any data stream and filler elements, and decodes it, which ends the packet.
 * Whatever follows it, an end element and padding, isn't read.
 */
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
uint32_t lossless_alac_decode_packet(const struct lossless_alac_config *cfg, const uint8_t *payload,
                                     uint32_t payload_len, int32_t *out_ch0, int32_t *out_ch1, uint32_t *shift_buf,
                                     uint32_t buffer_capacity, struct lossless_alac_packet_info *out_info)
{
    struct lossless_alac_reader reader;
    uint32_t status;

    if (cfg == NULL || out_info == NULL || out_ch0 == NULL || (payload == NULL && payload_len > 0u)
        || (cfg->channels == 2u && out_ch1 == NULL) || (cfg->bit_depth == 24u && shift_buf == NULL)) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }
    status = lossless_alac_check_config(cfg);
    if (status != LOSSLESS_ALAC_OK || buffer_capacity < cfg->frame_length
        || payload_len > LOSSLESS_ALAC_MAX_PACKET_BYTES) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }

    lossless_alac_reader_start(&reader, payload, payload_len);
    status = lossless_alac_find_audio(&reader, cfg);
    if (status != LOSSLESS_ALAC_OK) {
        return status;
    }

    return lossless_alac_decode_element(&reader, cfg, out_ch0, out_ch1, shift_buf, out_info);
}

LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
uint32_t lossless_alac_packet_samples(const struct lossless_alac_config *cfg, const uint8_t *payload,
                                      uint32_t payload_len, uint32_t *samples_out)
{
    struct lossless_alac_reader reader;
    struct lossless_alac_element_header header;
    uint32_t status;

    if (cfg == NULL || samples_out == NULL || (payload == NULL && payload_len > 0u)
        || lossless_alac_check_config(cfg) != LOSSLESS_ALAC_OK || payload_len > LOSSLESS_ALAC_MAX_PACKET_BYTES) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }

    lossless_alac_reader_start(&reader, payload, payload_len);
    status = lossless_alac_find_audio(&reader, cfg);
    if (status != LOSSLESS_ALAC_OK) {
        return status;
    }
    status = lossless_alac_read_element_header(&reader, cfg, &header);
    if (status != LOSSLESS_ALAC_OK) {
        return status;
    }

    *samples_out = header.num_samples;

    return LOSSLESS_ALAC_OK;
}

/** `LOSSLESS_ALAC_OK` for a config `lossless_alac_parse_atom` could have made, else `LOSSLESS_ALAC_UNSUPPORTED`. */
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_check_config(const struct lossless_alac_config *cfg)
{
    if (cfg->frame_length == 0u || cfg->frame_length > LOSSLESS_ALAC_MAX_FRAME_LENGTH
        || cfg->sample_rate < LOSSLESS_ALAC_MIN_SAMPLE_RATE || cfg->sample_rate > LOSSLESS_ALAC_MAX_SAMPLE_RATE
        || (cfg->bit_depth != 16u && cfg->bit_depth != 24u) || (cfg->channels != 1u && cfg->channels != 2u)
        || cfg->kb > 31u) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }

    return LOSSLESS_ALAC_OK;
}

/** Starts `*reader` at the first bit of `payload[0..payload_len]` (bounded by `LOSSLESS_ALAC_MAX_PACKET_BYTES`). */
LOSSLESS_ALWAYS_INLINE(lossless_alac_reader_start)
static void lossless_alac_reader_start(struct lossless_alac_reader *reader, const uint8_t *payload,
                                       uint32_t payload_len)
{
    reader->bytes = payload;
    reader->byte_len = payload_len;
    reader->bit_len = payload_len * 8u;
    reader->bit_pos = 0u;
    reader->status = LOSSLESS_ALAC_OK;
}

/**
 * Walks the packet's elements to its audio element (a single channel for mono, a channel pair for stereo), skipping
 * data stream and filler elements, and leaves the reader just past its tag. Each skip moves the reader on by at least
 * 3 bits, so the walk ends within the packet's bits.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_find_audio)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_find_audio(struct lossless_alac_reader *reader, const struct lossless_alac_config *cfg)
{
    for (;;) {
        const uint32_t tag = lossless_alac_read(reader, 3u);

        if (reader->status != LOSSLESS_ALAC_OK) {
            return reader->status;
        }

        switch (tag) {
        case LOSSLESS_ALAC_ID_SCE:
        case LOSSLESS_ALAC_ID_CPE:
            return tag + 1u == cfg->channels ? LOSSLESS_ALAC_OK : LOSSLESS_ALAC_UNSUPPORTED;
        case LOSSLESS_ALAC_ID_DSE: {
            uint32_t count;
            uint32_t align;

            (void)lossless_alac_read(reader, 4u);
            align = lossless_alac_read(reader, 1u);
            count = lossless_alac_read(reader, 8u);
            if (count == 255u) {
                count += lossless_alac_read(reader, 8u);
            }
            if (align != 0u && reader->status == LOSSLESS_ALAC_OK) {
                /* `bit_len` is whole bytes, so aligning never passes it. */
                reader->bit_pos = (reader->bit_pos + 7u) & ~7u;
            }
            lossless_alac_skip(reader, count * 8u);
            break;
        }
        case LOSSLESS_ALAC_ID_FIL: {
            uint32_t count = lossless_alac_read(reader, 4u);

            /* A count of 15 extends by the next byte, less one. */
            if (count == 15u) {
                count = count + lossless_alac_read(reader, 8u) - 1u;
            }
            lossless_alac_skip(reader, count * 8u);
            break;
        }
        case LOSSLESS_ALAC_ID_END:
            /* A packet that ends before its audio holds none. */
            return LOSSLESS_ALAC_CORRUPT;
        default:
            /* Coupling, low-frequency and program configuration elements are not supported. */
            return LOSSLESS_ALAC_UNSUPPORTED;
        }
    }
}

/**
 * Reads the audio element's header after its tag, checking its sample count against `frame_length` before anything is
 * written. Callers have already checked `frame_length` against their `buffer_capacity`.
 */
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_read_element_header(struct lossless_alac_reader *reader,
                                                  const struct lossless_alac_config *cfg,
                                                  struct lossless_alac_element_header *header)
{
    uint32_t unused;
    uint32_t has_size;

    (void)lossless_alac_read(reader, 4u);
    unused = lossless_alac_read(reader, 12u);
    has_size = lossless_alac_read(reader, 1u);
    header->bytes_shifted = lossless_alac_read(reader, 2u);
    header->escape = lossless_alac_read(reader, 1u);
    header->num_samples = has_size != 0u ? lossless_alac_read(reader, 32u) : cfg->frame_length;
    if (reader->status != LOSSLESS_ALAC_OK) {
        return reader->status;
    }
    if (unused != 0u) {
        return LOSSLESS_ALAC_CORRUPT;
    }
    if (header->num_samples == 0u || header->num_samples > cfg->frame_length) {
        return LOSSLESS_ALAC_UNSUPPORTED;
    }

    return LOSSLESS_ALAC_OK;
}

/** The Rice parameter for history `mb`, capped at `kb`: `1..23`, as `mb >> 9` is under 2^23 and `kb` at least 1. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_rice_k)
static inline uint32_t lossless_alac_rice_k(uint32_t mb, uint32_t kb)
{
    const uint32_t k = 31u - lossless_lmbd1((mb >> LOSSLESS_ALAC_QBSHIFT) + 3u);

    return k > kb ? kb : k;
}

/**
 * The residual coded as `value` after a run (`zmode` 1) or not (`zmode` 0), and the history `*mb` moved on by it. Even
 * values fold to `+n/2` and odd to `-(n+1)/2`; `(n + 1) >> 1` wraps as the format's does. A value past 65,535 pins the
 * history there.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_take_value)
static inline int32_t lossless_alac_take_value(uint32_t value, uint32_t zmode, uint32_t pb_chan, uint32_t *mb)
{
    const uint32_t folded = value + zmode;
    const uint32_t magnitude = (folded + 1u) >> 1u;
    const uint32_t moved = pb_chan * folded + *mb - ((pb_chan * *mb) >> LOSSLESS_ALAC_QBSHIFT);

    *mb = value > LOSSLESS_ALAC_MEAN_CLAMP ? LOSSLESS_ALAC_MEAN_CLAMP : moved;

    return lossless_i32_from_bits((folded & 1u) != 0u ? 0u - magnitude : magnitude);
}

/** A residual value or shifted sample starting this many bits or more before the payload's end reads only its bytes. */
#define LOSSLESS_ALAC_FAST_READ_BITS 64u

/**
 * One residual value at `bit_pos` with Rice parameter `k` (`1..31`), as the format codes it, for a `bit_pos` at least
 * `LOSSLESS_ALAC_FAST_READ_BITS` before the payload's end: every byte it reads (7 at most from `bit_pos`'s) is the
 * payload's, and the 34 bits at most it uses are too, so it checks no bound. Both codings are worked out and one is
 * picked, so it's straight-line code. Writes the bits it used to `*used`.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_fast_value)
static inline uint32_t lossless_alac_fast_value(const uint8_t *bytes, uint32_t bit_pos, uint32_t k, uint32_t chan_bits,
                                                uint32_t *used)
{
    const uint32_t window = lossless_load_be32(bytes + (bit_pos >> 3u)) << (bit_pos & 7u);
    const uint32_t prefix = lossless_lmbd0(window);
    const uint32_t escape_pos = bit_pos + LOSSLESS_ALAC_MAX_PREFIX;
    const uint32_t escape_window = lossless_fast_peek32(bytes, escape_pos >> 3u, escape_pos & 7u);
    /* An escape's prefix is cut to 0 here only to keep the shifts in range: its coded value isn't the one picked. */
    const uint32_t short_prefix = prefix < LOSSLESS_ALAC_MAX_PREFIX ? prefix : 0u;
    const uint32_t remainder = (window << (short_prefix + 1u)) >> (32u - k);
    const uint32_t extra = remainder >= 2u ? 1u : 0u;
    /* `prefix * (2^k - 1)`, as the format's multiply wraps, without one. */
    const uint32_t coded = (short_prefix << k) - short_prefix + (extra != 0u ? remainder - 1u : 0u);

    if (prefix >= LOSSLESS_ALAC_MAX_PREFIX) {
        *used = LOSSLESS_ALAC_MAX_PREFIX + chan_bits;
        return escape_window >> (32u - chan_bits);
    }
    *used = short_prefix + k + extra;

    return coded;
}

/**
 * Decodes `num_samples` adaptive Golomb residuals of a channel coded in `chan_bits` bits into `out`, from the reader's
 * position. The history `mb` starts at the stream's `mb`, unscaled, and moves by `pb_chan`; a value is a unary prefix
 * of up to 8 ones and a truncated binary remainder of the Rice parameter's bits, or 9 ones and `chan_bits` raw bits.
 * While the history is under 128, a zero run follows each value: its length coded the same way with a 16-bit escape,
 * and the value after a run shorter than 65,535 coded 1 less. A run past `num_samples` is corrupt.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_decode_residuals)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_decode_residuals(struct lossless_alac_reader *reader,
                                               const struct lossless_alac_config *cfg, uint32_t pb_factor,
                                               uint32_t num_samples, uint32_t chan_bits, int32_t *out)
{
    const uint8_t *bytes = reader->bytes;
    const uint32_t byte_len = reader->byte_len;
    const uint32_t bit_len = reader->bit_len;
    const uint32_t pb_chan = ((uint32_t)cfg->pb * pb_factor) >> 2u;
    const uint32_t kb = cfg->kb;
    const uint32_t wb = (1u << kb) - 1u;
    /* Values starting before this bit take `lossless_alac_fast_value`. */
    const uint32_t fast_end = bit_len > LOSSLESS_ALAC_FAST_READ_BITS ? bit_len - LOSSLESS_ALAC_FAST_READ_BITS : 0u;
    uint32_t bit_pos = reader->bit_pos;
    uint32_t mb = cfg->mb;
    uint32_t zmode = 0u;
    uint32_t c = 0u;

    LOSSLESS_NASSERT(num_samples >= 1u && num_samples <= LOSSLESS_ALAC_MAX_FRAME_LENGTH);
    LOSSLESS_NASSERT(chan_bits >= 8u && chan_bits <= 25u);

    while (c < num_samples) {
        if (bit_pos < fast_end) {
            /* Straight-line values until a zero run is due, the samples end, or the payload's end is near. */
            do {
                uint32_t used;
                const uint32_t value =
                    lossless_alac_fast_value(bytes, bit_pos, lossless_alac_rice_k(mb, kb), chan_bits, &used);

                bit_pos += used;
                out[c] = lossless_alac_take_value(value, zmode, pb_chan, &mb);
                zmode = 0u;
                c += 1u;
            } while (bit_pos < fast_end && c < num_samples && mb >= LOSSLESS_ALAC_ZERO_RUN_HISTORY);
        } else {
            const uint32_t k = lossless_alac_rice_k(mb, kb);
            const uint32_t window = lossless_alac_rice_window(bytes, byte_len, bit_pos);
            const uint32_t prefix = lossless_lmbd0(window);
            uint32_t value;
            uint32_t used;

            if (prefix >= LOSSLESS_ALAC_MAX_PREFIX) {
                value = lossless_alac_peek32(bytes, byte_len, bit_pos + LOSSLESS_ALAC_MAX_PREFIX) >> (32u - chan_bits);
                used = LOSSLESS_ALAC_MAX_PREFIX + chan_bits;
            } else if (k <= 1u) {
                value = prefix;
                used = prefix + 1u;
            } else {
                /* The remainder's top `k - 1` bits, or all `k` when they make 2 or more (less 1). */
                const uint32_t remainder = (window << (prefix + 1u)) >> (32u - k);

                value = prefix * ((1u << k) - 1u);
                used = prefix + k;
                if (remainder >= 2u) {
                    value += remainder - 1u;
                    used += 1u;
                }
            }
            if (bit_len - bit_pos < used) {
                reader->status = LOSSLESS_ALAC_NEED_DATA;
                return LOSSLESS_ALAC_NEED_DATA;
            }
            bit_pos += used;
            out[c] = lossless_alac_take_value(value, zmode, pb_chan, &mb);
            zmode = 0u;
            c += 1u;
        }

        /* `mb < 128` is the format's `(mb << 2) < 512` without the shift, which wraps for a history past 2^30 and
         * would then admit a zero run whose Rice parameter is past 31. */
        if (mb < LOSSLESS_ALAC_ZERO_RUN_HISTORY && c < num_samples) {
            const uint32_t run_window = lossless_alac_rice_window(bytes, byte_len, bit_pos);
            const uint32_t run_prefix = lossless_lmbd0(run_window);
            /* With the history under 128 this is 2 to 8. Unlike a value's, it isn't capped by `kb`: only its divisor
             * is masked to `kb` bits, as Apple's decoder does. */
            const uint32_t run_k =
                lossless_lmbd1(mb) - LOSSLESS_ALAC_BITOFF + ((mb + LOSSLESS_ALAC_MOFF) >> LOSSLESS_ALAC_MDENSHIFT);
            uint32_t run;
            uint32_t used;
            uint32_t i;

            if (run_prefix >= LOSSLESS_ALAC_MAX_PREFIX) {
                run = (run_window << LOSSLESS_ALAC_MAX_PREFIX) >> (32u - LOSSLESS_ALAC_RUN_BITS);
                used = LOSSLESS_ALAC_MAX_PREFIX + LOSSLESS_ALAC_RUN_BITS;
            } else {
                const uint32_t remainder = (run_window << (run_prefix + 1u)) >> (32u - run_k);

                run = run_prefix * (((1u << run_k) - 1u) & wb);
                used = run_prefix + run_k;
                if (remainder >= 2u) {
                    run += remainder - 1u;
                    used += 1u;
                }
            }
            if (bit_len - bit_pos < used) {
                reader->status = LOSSLESS_ALAC_NEED_DATA;
                return LOSSLESS_ALAC_NEED_DATA;
            }
            if (run > num_samples - c) {
                reader->status = LOSSLESS_ALAC_CORRUPT;
                return LOSSLESS_ALAC_CORRUPT;
            }
            bit_pos += used;

            for (i = 0u; i < run; i++) {
                out[c + i] = 0;
            }
            c += run;
            zmode = run < LOSSLESS_ALAC_RUN_LIMIT ? 1u : 0u;
            mb = 0u;
        }
    }

    reader->bit_pos = bit_pos;

    return LOSSLESS_ALAC_OK;
}

/** A tap's coefficient step: its `difference`'s sign times the residual's (`toward` is all ones for a negative one). */
LOSSLESS_ALWAYS_INLINE(lossless_alac_tap_step)
static inline uint32_t lossless_alac_tap_step(uint32_t difference, uint32_t toward)
{
    const int32_t signed_difference = lossless_i32_from_bits(difference);
    const uint32_t sign = (uint32_t)(signed_difference > 0) - (uint32_t)(signed_difference < 0);

    return (sign ^ toward) - toward;
}

/**
 * How much a tap's step takes off the residual's remainder: its `difference` times its step, shifted down by
 * `den_shift`, `weight` times over.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_tap_drop)
static inline uint32_t lossless_alac_tap_drop(uint32_t difference, uint32_t step, uint32_t weight, uint32_t den_shift)
{
    return weight * (uint32_t)lossless_asr32(lossless_i32_from_bits(difference * step), den_shift);
}

/**
 * All ones while the remainder `error` is still on the residual's side of zero (`> 0` for a positive residual, `< 0`
 * for a negative), else 0. A tap steps only while every older tap's remainder was, which is the format's early stop
 * without a branch.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_on_side)
static inline uint32_t lossless_alac_on_side(uint32_t error, uint32_t toward)
{
    return 0u - (uint32_t)(lossless_i32_from_bits(error ^ toward) > lossless_i32_from_bits(toward));
}

/** Sums the residual, `top` and the prediction's rounded, shifted weighted sum `sum`, wrapped to `chan_bits`. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_predicted_sample)
static inline int32_t lossless_alac_predicted_sample(int32_t residual, uint32_t top, uint32_t sum, uint32_t chan_bits,
                                                     uint32_t den_shift)
{
    return lossless_sign_extend_masked_u32(
        (uint32_t)residual + top + (uint32_t)lossless_asr32(lossless_i32_from_bits(sum), den_shift), chan_bits);
}

/** The first `order` samples after the first: each its residual plus the one before, wrapped to `chan_bits`. */
LOSSLESS_ALWAYS_INLINE(lossless_alac_predict_warm_up)
LOSSLESS_INTERRUPTIBLE(lossless_alac_predict_warm_up)
static inline void lossless_alac_predict_warm_up(int32_t *samples, uint32_t num_samples, uint32_t order,
                                                 uint32_t chan_bits)
{
    const uint32_t warm_end = order < num_samples - 1u ? order : num_samples - 1u;
    uint32_t previous = (uint32_t)samples[0];
    uint32_t i;

    for (i = 1u; i <= warm_end; i++) {
        const int32_t sample = lossless_sign_extend_masked_u32((uint32_t)samples[i] + previous, chan_bits);

        samples[i] = sample;
        previous = (uint32_t)sample;
    }
}

/**
 * One adaptive predictor pass in place over `samples[0..num_samples]` with `order` (`1..30`) taps: each sample is its
 * residual plus the sample `order + 1` back (`top`) plus the coefficients' weighted differences from it, rounded and
 * shifted down by `den_shift`, wrapped to `chan_bits`; the coefficients then step by the residual's sign, oldest tap
 * first, until the residual's weighted remainder crosses zero (`lossless_alac_on_side`). Everything wraps in
 * `uint32_t` as the encoder's does. The window and coefficients are arrays the taps' loops index.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_predict_generic)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_predict_generic(int32_t *samples, uint32_t num_samples, const int16_t *coefs, uint32_t order,
                                          uint32_t chan_bits, uint32_t den_shift)
{
    /* `window[k]` is the sample `k + 1` back. */
    uint32_t window[LOSSLESS_ALAC_MAX_COEFS];
    uint32_t coef[LOSSLESS_ALAC_MAX_COEFS];
    uint32_t top;
    uint32_t i;
    uint32_t k;

    lossless_alac_predict_warm_up(samples, num_samples, order, chan_bits);
    if (num_samples <= order + 1u) {
        return;
    }

    top = (uint32_t)samples[0];
    for (k = 0u; k < order; k++) {
        window[k] = (uint32_t)samples[order - k];
        coef[k] = (uint32_t)(int32_t)coefs[k];
    }

    for (i = order + 1u; i < num_samples; i++) {
        const int32_t residual = samples[i];
        const uint32_t toward = 0u - ((uint32_t)residual >> 31u);
        uint32_t keep = residual != 0 ? 0xffffffffu : 0u;
        uint32_t error = (uint32_t)residual;
        uint32_t sum = 1u << (den_shift - 1u);
        int32_t sample;

        for (k = 0u; k < order; k++) {
            sum -= lossless_mpy16x32(coef[k], top - window[k]);
        }
        sample = lossless_alac_predicted_sample(residual, top, sum, chan_bits, den_shift);
        samples[i] = sample;

        for (k = order; k > 0u; k--) {
            const uint32_t difference = top - window[k - 1u];
            const uint32_t step = lossless_alac_tap_step(difference, toward);

            coef[k - 1u] -= step & keep;
            error -= lossless_alac_tap_drop(difference, step, order - (k - 1u), den_shift);
            keep &= lossless_alac_on_side(error, toward);
        }

        top = window[order - 1u];
        for (k = order - 1u; k > 0u; k--) {
            window[k] = window[k - 1u];
        }
        window[0] = (uint32_t)sample;
    }
}

/** Most taps `lossless_alac_predict_registers` holds in registers. */
#define LOSSLESS_ALAC_REGISTER_TAPS 12u

/**
 * `lossless_alac_predict_generic` for a constant `order` of at most `LOSSLESS_ALAC_REGISTER_TAPS`: every taps loop runs
 * over the register slots, fully unrolled, and the slots past `order` fold away, so the window, `top` and the
 * coefficients stay in registers and a sample costs one load and one store.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_predict_registers)
LOSSLESS_INTERRUPTIBLE(lossless_alac_predict_registers)
static inline void lossless_alac_predict_registers(int32_t *samples, uint32_t num_samples, const int16_t *coefs,
                                                   uint32_t order, uint32_t chan_bits, uint32_t den_shift)
{
    uint32_t window[LOSSLESS_ALAC_REGISTER_TAPS];
    uint32_t coef[LOSSLESS_ALAC_REGISTER_TAPS];
    uint32_t top;
    uint32_t i;
    uint32_t k;

    lossless_alac_predict_warm_up(samples, num_samples, order, chan_bits);
    if (num_samples <= order + 1u) {
        return;
    }

    top = (uint32_t)samples[0];
    LOSSLESS_UNROLL(12)
    for (k = 0u; k < LOSSLESS_ALAC_REGISTER_TAPS; k++) {
        window[k] = k < order ? (uint32_t)samples[order - k] : 0u;
        coef[k] = k < order ? (uint32_t)(int32_t)coefs[k] : 0u;
    }

    for (i = order + 1u; i < num_samples; i++) {
        const int32_t residual = samples[i];
        const uint32_t toward = 0u - ((uint32_t)residual >> 31u);
        uint32_t keep = residual != 0 ? 0xffffffffu : 0u;
        uint32_t error = (uint32_t)residual;
        uint32_t sum = 1u << (den_shift - 1u);
        uint32_t next_top = top;
        int32_t sample;

        LOSSLESS_UNROLL(12)
        for (k = 0u; k < LOSSLESS_ALAC_REGISTER_TAPS; k++) {
            if (k < order) {
                sum -= lossless_mpy16x32(coef[k], top - window[k]);
            }
        }
        sample = lossless_alac_predicted_sample(residual, top, sum, chan_bits, den_shift);
        samples[i] = sample;

        LOSSLESS_UNROLL(12)
        for (k = LOSSLESS_ALAC_REGISTER_TAPS; k > 0u; k--) {
            if (k <= order) {
                const uint32_t difference = top - window[k - 1u];
                const uint32_t step = lossless_alac_tap_step(difference, toward);

                coef[k - 1u] -= step & keep;
                error -= lossless_alac_tap_drop(difference, step, order - (k - 1u), den_shift);
                keep &= lossless_alac_on_side(error, toward);
            }
        }

        LOSSLESS_UNROLL(12)
        for (k = LOSSLESS_ALAC_REGISTER_TAPS; k > 0u; k--) {
            if (k == order) {
                next_top = window[k - 1u];
            }
            if (k < order) {
                window[k] = window[k - 1u];
            }
        }
        top = next_top;
        window[0] = (uint32_t)sample;
    }
}

/**
 * The adaptive pass for the orders encoders use most, each its own unrolled `lossless_alac_predict_registers`: Apple's
 * encoder codes 4 or 8 taps, and ffmpeg's from 4 to 6 unless told otherwise. Returns 0 for any other order.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_predict_unrolled)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_predict_unrolled(int32_t *samples, uint32_t num_samples, const int16_t *coefs,
                                               uint32_t order, uint32_t chan_bits, uint32_t den_shift)
{
    switch (order) {
    case 4u:
        lossless_alac_predict_registers(samples, num_samples, coefs, 4u, chan_bits, den_shift);
        return 1u;
    case 5u:
        lossless_alac_predict_registers(samples, num_samples, coefs, 5u, chan_bits, den_shift);
        return 1u;
    case 6u:
        lossless_alac_predict_registers(samples, num_samples, coefs, 6u, chan_bits, den_shift);
        return 1u;
    case 8u:
        lossless_alac_predict_registers(samples, num_samples, coefs, 8u, chan_bits, den_shift);
        return 1u;
    case 12u:
        lossless_alac_predict_registers(samples, num_samples, coefs, 12u, chan_bits, den_shift);
        return 1u;
    default:
        return 0u;
    }
}

/** The first-order pass (`num_coefs == 31`) in place: each sample is its residual plus the one before, wrapped. */
LOSSLESS_INTERRUPTIBLE(lossless_alac_predict_running_sum)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_predict_running_sum(int32_t *samples, uint32_t num_samples, uint32_t chan_bits)
{
    uint32_t previous = (uint32_t)samples[0];
    uint32_t i;

    for (i = 1u; i < num_samples; i++) {
        const int32_t sample = lossless_sign_extend_masked_u32((uint32_t)samples[i] + previous, chan_bits);

        samples[i] = sample;
        previous = (uint32_t)sample;
    }
}

/**
 * Restores a channel's samples from its residuals in place. The first sample is its residual as coded, unwrapped, and
 * with no coefficients every sample is; mode 15 runs the first-order pass before the coded predictor's.
 */
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_predict(int32_t *samples, uint32_t num_samples, struct lossless_alac_predictor *predictor,
                                  uint32_t chan_bits)
{
    if (predictor->mode == LOSSLESS_ALAC_MODE_TWICE) {
        lossless_alac_predict_running_sum(samples, num_samples, chan_bits);
    }

    switch (predictor->num_coefs) {
    case 0u:
        break;
    case LOSSLESS_ALAC_RUNNING_SUM:
        lossless_alac_predict_running_sum(samples, num_samples, chan_bits);
        break;
    default:
        if (lossless_alac_predict_unrolled(samples, num_samples, predictor->coefs, predictor->num_coefs, chan_bits,
                                           predictor->den_shift)
            == 0u) {
            lossless_alac_predict_generic(samples, num_samples, predictor->coefs, predictor->num_coefs, chan_bits,
                                          predictor->den_shift);
        }
        break;
    }
}

/** Reads `num_samples` verbatim samples of `bit_depth` bits a channel, interleaved by sample, into the planes. */
LOSSLESS_INTERRUPTIBLE(lossless_alac_read_verbatim)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_read_verbatim(struct lossless_alac_reader *reader, uint32_t num_samples, uint32_t channels,
                                        uint32_t bit_depth, int32_t *out_ch0, int32_t *out_ch1)
{
    uint32_t i;

    for (i = 0u; i < num_samples; i++) {
        const uint32_t ch0 = lossless_alac_read(reader, bit_depth);
        uint32_t ch1 = 0u;

        if (channels == 2u) {
            ch1 = lossless_alac_read(reader, bit_depth);
        }
        if (reader->status != LOSSLESS_ALAC_OK) {
            return;
        }
        out_ch0[i] = lossless_sign_extend_masked_u32(ch0, bit_depth);
        if (channels == 2u) {
            out_ch1[i] = lossless_sign_extend_masked_u32(ch1, bit_depth);
        }
    }
}

/**
 * Reads the shifted-off low bits, `shift_bits` (8 or 16) a channel, interleaved by sample: one value a sample for mono,
 * and for stereo the pair packed as `(ch0 << shift_bits) | ch1`, at most 32 bits.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_read_shifted)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_read_shifted(struct lossless_alac_reader *reader, uint32_t num_samples, uint32_t channels,
                                       uint32_t shift_bits, uint32_t *restrict shift_buf)
{
    const uint8_t *restrict bytes = reader->bytes;
    /* A sample's low bits are the next `sample_bits` (8, 16 or 32) of the stream, the pair's packed as they're coded. */
    const uint32_t sample_bits = shift_bits * channels;
    /* Samples whose bits all start this far before the payload's end take one unchecked 5-byte peek. */
    const uint32_t fast_bits = reader->bit_len - reader->bit_pos > LOSSLESS_ALAC_FAST_READ_BITS
                                   ? reader->bit_len - reader->bit_pos - LOSSLESS_ALAC_FAST_READ_BITS
                                   : 0u;
    const uint32_t fast_samples = fast_bits >> (31u - lossless_lmbd1(sample_bits));
    uint32_t bit_pos = reader->bit_pos;
    uint32_t i = 0u;

    for (; i < num_samples && i < fast_samples; i++) {
        shift_buf[i] = lossless_fast_peek32(bytes, bit_pos >> 3u, bit_pos & 7u) >> (32u - sample_bits);
        bit_pos += sample_bits;
    }
    reader->bit_pos = bit_pos;

    for (; i < num_samples; i++) {
        uint32_t low = lossless_alac_read(reader, shift_bits);

        if (channels == 2u) {
            low = (low << shift_bits) | lossless_alac_read(reader, shift_bits);
        }
        if (reader->status != LOSSLESS_ALAC_OK) {
            return;
        }
        shift_buf[i] = low;
    }
}

/** Joins mono samples with their low bits, when shifted, and wraps them to `bit_depth`. */
LOSSLESS_INTERRUPTIBLE(lossless_alac_finish_mono)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_finish_mono(int32_t *restrict ch0, const uint32_t *restrict shift_buf, uint32_t num_samples,
                                      uint32_t shift_bits, uint32_t bit_depth)
{
    uint32_t i;

    if (shift_bits == 0u) {
        for (i = 0u; i < num_samples; i++) {
            ch0[i] = lossless_sign_extend_masked_u32((uint32_t)ch0[i], bit_depth);
        }
        return;
    }

    for (i = 0u; i < num_samples; i++) {
        ch0[i] = lossless_sign_extend_masked_u32(((uint32_t)ch0[i] << shift_bits) | shift_buf[i], bit_depth);
    }
}

/**
 * `lossless_alac_finish_stereo`'s pass with whether the pair is mixed (`mixed`) and shifted (`shifted`) as constants, so
 * each of the four forms is one branch-free pipelined loop.
 */
LOSSLESS_ALWAYS_INLINE(lossless_alac_unmix)
LOSSLESS_INTERRUPTIBLE(lossless_alac_unmix)
static inline void lossless_alac_unmix(int32_t *restrict ch0, int32_t *restrict ch1, const uint32_t *restrict shift_buf,
                                       uint32_t num_samples, uint32_t mix_bits, int32_t mix_res, uint32_t shift_bits,
                                       uint32_t bit_depth, uint32_t mixed, uint32_t shifted)
{
    const uint32_t low_mask = (1u << shift_bits) - 1u;
    uint32_t i;

    for (i = 0u; i < num_samples; i++) {
        const uint32_t u = (uint32_t)ch0[i];
        const uint32_t v = (uint32_t)ch1[i];
        uint32_t left = u;
        uint32_t right = v;

        if (mixed != 0u) {
            right = u - (uint32_t)lossless_asr32(lossless_i32_from_bits(v * (uint32_t)mix_res), mix_bits);
            left = right + v;
        }
        if (shifted != 0u) {
            const uint32_t low = shift_buf[i];

            left = (left << shift_bits) | (low >> shift_bits);
            right = (right << shift_bits) | (low & low_mask);
        }
        ch0[i] = lossless_sign_extend_masked_u32(left, bit_depth);
        ch1[i] = lossless_sign_extend_masked_u32(right, bit_depth);
    }
}

/**
 * Unmixes a channel pair into left and right in one pass over `(ch0[i], ch1[i], shift_buf[i])`: with a nonzero
 * `mix_res`, right is `u - ((v * mix_res) >> mix_bits)` and left is right plus `v`; each joins its low bits, when
 * shifted, and wraps to `bit_depth`.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_finish_stereo)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static void lossless_alac_finish_stereo(int32_t *restrict ch0, int32_t *restrict ch1,
                                        const uint32_t *restrict shift_buf, uint32_t num_samples, uint32_t mix_bits,
                                        int32_t mix_res, uint32_t shift_bits, uint32_t bit_depth)
{
    if (mix_res != 0) {
        if (shift_bits != 0u) {
            lossless_alac_unmix(ch0, ch1, shift_buf, num_samples, mix_bits, mix_res, shift_bits, bit_depth, 1u, 1u);
        } else {
            lossless_alac_unmix(ch0, ch1, shift_buf, num_samples, mix_bits, mix_res, shift_bits, bit_depth, 1u, 0u);
        }
    } else if (shift_bits != 0u) {
        lossless_alac_unmix(ch0, ch1, shift_buf, num_samples, mix_bits, mix_res, shift_bits, bit_depth, 0u, 1u);
    } else {
        lossless_alac_unmix(ch0, ch1, shift_buf, num_samples, mix_bits, mix_res, shift_bits, bit_depth, 0u, 0u);
    }
}

/**
 * Decodes the stream's audio element after its tag: its header (with every count checked against `frame_length` and
 * the buffers before any sample is written), then verbatim samples, or each channel's predictor, the shifted low bits,
 * the residuals, the prediction and the unmix.
 */
LOSSLESS_INTERRUPTIBLE(lossless_alac_decode_element)
LOSSLESS_CODE_SECTION(LOSSLESS_ALAC_CODE_SECTION)
static uint32_t lossless_alac_decode_element(struct lossless_alac_reader *reader,
                                             const struct lossless_alac_config *cfg, int32_t *out_ch0, int32_t *out_ch1,
                                             uint32_t *shift_buf, struct lossless_alac_packet_info *out_info)
{
    struct lossless_alac_predictor predictors[LOSSLESS_ALAC_MAX_CHANNELS];
    const uint32_t channels = cfg->channels;
    const uint32_t bit_depth = cfg->bit_depth;
    int32_t *const planes[LOSSLESS_ALAC_MAX_CHANNELS] = {out_ch0, out_ch1};
    struct lossless_alac_element_header header;
    uint32_t bytes_shifted;
    uint32_t escape;
    uint32_t num_samples;
    uint32_t ch;
    const uint32_t header_status = lossless_alac_read_element_header(reader, cfg, &header);

    if (header_status != LOSSLESS_ALAC_OK) {
        return header_status;
    }
    bytes_shifted = header.bytes_shifted;
    escape = header.escape;
    num_samples = header.num_samples;

    if (escape != 0u) {
        /* Verbatim samples are the stream's full depth, whatever the shift field says. */
        lossless_alac_read_verbatim(reader, num_samples, channels, bit_depth, out_ch0, out_ch1);
        if (reader->status != LOSSLESS_ALAC_OK) {
            return reader->status;
        }
    } else {
        const uint32_t shift_bits = bytes_shifted * 8u;
        const uint32_t chan_bits = bit_depth - shift_bits + (channels - 1u);
        uint32_t mix_bits;
        int32_t mix_res;

        if (cfg->kb == 0u || (shift_bits != 0u && (bit_depth == 16u || shift_bits >= bit_depth))) {
            return LOSSLESS_ALAC_UNSUPPORTED;
        }

        /* Both element kinds carry the mix; a single channel ignores it. */
        mix_bits = lossless_alac_read(reader, 8u);
        mix_res = lossless_sign_extend_masked_u32(lossless_alac_read(reader, 8u), 8u);
        for (ch = 0u; ch < channels; ch++) {
            struct lossless_alac_predictor *predictor = &predictors[ch];
            uint32_t j;

            predictor->mode = lossless_alac_read(reader, 4u);
            predictor->den_shift = lossless_alac_read(reader, 4u);
            predictor->pb_factor = lossless_alac_read(reader, 3u);
            predictor->num_coefs = lossless_alac_read(reader, 5u);
            for (j = 0u; j < predictor->num_coefs; j++) {
                predictor->coefs[j] = (int16_t)lossless_sign_extend_masked_u32(lossless_alac_read(reader, 16u), 16u);
            }
        }
        if (reader->status != LOSSLESS_ALAC_OK) {
            return reader->status;
        }
        for (ch = 0u; ch < channels; ch++) {
            const struct lossless_alac_predictor *predictor = &predictors[ch];

            if ((predictor->mode != LOSSLESS_ALAC_MODE_ADAPTIVE && predictor->mode != LOSSLESS_ALAC_MODE_TWICE)
                || (predictor->num_coefs != 0u && predictor->num_coefs != LOSSLESS_ALAC_RUNNING_SUM
                    && predictor->den_shift == 0u)) {
                return LOSSLESS_ALAC_UNSUPPORTED;
            }
        }
        if (channels == 2u && mix_res != 0 && mix_bits > 31u) {
            return LOSSLESS_ALAC_UNSUPPORTED;
        }

        if (shift_bits != 0u) {
            lossless_alac_read_shifted(reader, num_samples, channels, shift_bits, shift_buf);
            if (reader->status != LOSSLESS_ALAC_OK) {
                return reader->status;
            }
        }
        for (ch = 0u; ch < channels; ch++) {
            const uint32_t status = lossless_alac_decode_residuals(reader, cfg, predictors[ch].pb_factor, num_samples,
                                                                   chan_bits, planes[ch]);

            if (status != LOSSLESS_ALAC_OK) {
                return status;
            }
            lossless_alac_predict(planes[ch], num_samples, &predictors[ch], chan_bits);
        }

        if (channels == 2u) {
            lossless_alac_finish_stereo(out_ch0, out_ch1, shift_buf, num_samples, mix_bits, mix_res, shift_bits,
                                        bit_depth);
        } else {
            lossless_alac_finish_mono(out_ch0, shift_buf, num_samples, shift_bits, bit_depth);
        }
    }

    out_info->samples = num_samples;
    out_info->bytes_consumed = (reader->bit_pos + 7u) >> 3u;
    out_info->channels = (uint8_t)channels;
    out_info->bit_depth = (uint8_t)bit_depth;
    out_info->escape_mode = (uint8_t)escape;
    out_info->reserved[0] = 0u;
    out_info->reserved[1] = 0u;
    out_info->reserved[2] = 0u;
    out_info->reserved[3] = 0u;
    out_info->reserved[4] = 0u;

    return LOSSLESS_ALAC_OK;
}
