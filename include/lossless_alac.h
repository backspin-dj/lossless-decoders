/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

/**
 * Clean-room C11 Apple Lossless (ALAC) packet decoder for mono and stereo streams: 8,000 to 384,000 Hz, 16 or 24 bits
 * per sample, packets of 1 to `LOSSLESS_ALAC_MAX_FRAME_LENGTH` (default 65,535) samples.
 *
 * Zero heap, zero globals written, zero runtime divisions, zero `memcpy`/`memset`. Every record is pointer-free with
 * explicit padding. A packet decodes into caller-owned `int32_t` planes of `buffer_capacity` samples each (at least
 * `cfg->frame_length`), entropy-decoded and predicted in place, and every final sample is wrapped to the stream's bit
 * depth.
 *
 * Compile-time caps (`LOSSLESS_ALAC_MAX_FRAME_LENGTH`, `LOSSLESS_ALAC_MAX_PACKET_BYTES`) may be overridden via `-D`
 * flags to constrain resource budgets on embedded targets.
 */
#ifndef LOSSLESS_ALAC_H
#define LOSSLESS_ALAC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef LOSSLESS_ALAC_MAX_FRAME_LENGTH
/** Largest `frame_length` accepted (default 65,535 samples per channel). */
#define LOSSLESS_ALAC_MAX_FRAME_LENGTH 65535u
#endif

/** Shortest `alac` atom: its 8-byte box header, 4-byte version and flags, and 24-byte `ALACSpecificConfig`. */
#define LOSSLESS_ALAC_MIN_ATOM_BYTES 36u
/** Longest `alac` atom accepted (including up to 4 optional trailing bytes). */
#define LOSSLESS_ALAC_MAX_ATOM_BYTES 40u

#ifndef LOSSLESS_ALAC_MAX_PACKET_BYTES
/**
 * Maximum packet payload size accepted (default 512 KiB, sufficient for a 65,535-sample 24-bit stereo verbatim packet
 * of ~393 KiB).
 */
#define LOSSLESS_ALAC_MAX_PACKET_BYTES 524288u
#endif

#define LOSSLESS_ALAC_MAX_CHANNELS 2u

/** Smallest and largest ALAC sample rates accepted (Hz). */
#define LOSSLESS_ALAC_MIN_SAMPLE_RATE 8000u
#define LOSSLESS_ALAC_MAX_SAMPLE_RATE 384000u

/** Outcome of a parse or decode. */
enum lossless_alac_status {
    LOSSLESS_ALAC_OK = 0,
    /** The bytes end before the packet's audio element finishes. */
    LOSSLESS_ALAC_NEED_DATA = 1,
    /** An `alac` atom that is not valid: wrong size, box type, version, or an out-of-range header field. */
    LOSSLESS_ALAC_INVALID_HEADER = 2,
    /**
     * A field outside the decoder's supported profile or contract: a sample count past `frame_length` or the buffers'
     * capacity, a sample rate outside `8000..=384000` Hz, a bit depth other than 16 or 24, more than 2 channels, a
     * prediction mode other than 0 or 15, a zero denominator shift with 1 to 30 coefficients, shifted bytes in a 16-bit
     * stream, compressed audio in a `kb == 0` stream, an unsupported element tag, or a missing buffer.
     */
    LOSSLESS_ALAC_UNSUPPORTED = 3,
    /** The packet breaks the format: a nonzero unused header field, a zero run past the packet's end, or an early end. */
    LOSSLESS_ALAC_CORRUPT = 4,
};

/** A validated `alac` atom (`16 B`). */
struct lossless_alac_config {
    /** Samples a packet holds unless it specifies fewer: `1 ..= LOSSLESS_ALAC_MAX_FRAME_LENGTH`. */
    uint32_t frame_length;
    /** `8000 ..= 384000` Hz. */
    uint32_t sample_rate;
    /** The encoder's longest zero run (informational; unused by the decoder). */
    uint16_t max_run;
    /** `16` or `24`. */
    uint8_t bit_depth;
    /** `1` or `2`. */
    uint8_t channels;
    /** Adaptive Golomb history multiplier. */
    uint8_t pb;
    /** Adaptive Golomb initial history. */
    uint8_t mb;
    /** Adaptive Golomb Rice parameter limit: `0 ..= 31`, where 0 (a verbatim-only stream) refuses compressed audio. */
    uint8_t kb;
    uint8_t reserved[1];
}; /* 16 bytes */

/** What a decoded packet was (`16 B`). */
struct lossless_alac_packet_info {
    /** Samples per channel: `frame_length`, or the fewer a partial packet specifies. */
    uint32_t samples;
    /** Bytes read through the audio element's last bit. */
    uint32_t bytes_consumed;
    uint8_t channels;
    uint8_t bit_depth;
    /** `1` when the audio element held verbatim samples. */
    uint8_t escape_mode;
    uint8_t reserved[5];
}; /* 16 bytes */

/**
 * Parses the `atom_len`-byte `alac` atom at `atom`, as an MP4 `alac` box holds it (`36 ..= 40` bytes): its big-endian
 * size equals `atom_len`, its type is `alac`, version and flags are 0, `compatible_version` is 0, `frame_length` is
 * `1 ..= LOSSLESS_ALAC_MAX_FRAME_LENGTH`, bit depth is 16 or 24, `kb` is `0 ..= 31`, channels is 1 or 2, and
 * `sample_rate` is `8000 ..= 384000` Hz. Returns an `enum lossless_alac_status`; writes `*out` only on
 * `LOSSLESS_ALAC_OK`.
 */
uint32_t lossless_alac_parse_atom(const uint8_t *atom, uint32_t atom_len, struct lossless_alac_config *out);

/**
 * Decodes the packet payload at `payload[0..payload_len]` (at most `LOSSLESS_ALAC_MAX_PACKET_BYTES`) into `out_ch0`
 * (and `out_ch1` for stereo; it may be NULL for mono), using `shift_buf` for a 24-bit stream's shifted-off low bytes
 * (it may be NULL for 16-bit streams). `out_ch0`, `out_ch1`, and `shift_buf` must not overlap. Every buffer holds
 * `buffer_capacity` samples, which must be at least `cfg->frame_length`: a smaller capacity, or a packet specifying
 * more samples than either, is refused before any sample is written. Filler and data elements before the audio element
 * are skipped; decoding stops once the audio element is complete. On `LOSSLESS_ALAC_OK` the planes hold the left and
 * right (or mono) samples wrapped to `cfg->bit_depth`, and `*out_info` describes what was decoded; on any other status
 * the planes' contents are unspecified and `*out_info` is untouched.
 */
uint32_t lossless_alac_decode_packet(const struct lossless_alac_config *cfg, const uint8_t *payload,
                                     uint32_t payload_len, int32_t *out_ch0, int32_t *out_ch1, uint32_t *shift_buf,
                                     uint32_t buffer_capacity, struct lossless_alac_packet_info *out_info);

/**
 * Reads how many samples the packet payload at `payload[0..payload_len]` holds without decoding it: past any data
 * stream and filler elements, the audio element's explicit size when present, else `cfg->frame_length`. Checks the
 * count as `lossless_alac_decode_packet` does, with `cfg->frame_length` as capacity. Writes `*samples_out` only on
 * `LOSSLESS_ALAC_OK`.
 */
uint32_t lossless_alac_packet_samples(const struct lossless_alac_config *cfg, const uint8_t *payload,
                                      uint32_t payload_len, uint32_t *samples_out);

#if defined(__cplusplus) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
#define LOSSLESS_ALAC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define LOSSLESS_ALAC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

LOSSLESS_ALAC_STATIC_ASSERT(LOSSLESS_ALAC_MAX_FRAME_LENGTH >= 1u && LOSSLESS_ALAC_MAX_FRAME_LENGTH <= 0x0fffffffu,
                            "lossless_alac_max_frame_length_range");
LOSSLESS_ALAC_STATIC_ASSERT(LOSSLESS_ALAC_MAX_PACKET_BYTES >= 64u && LOSSLESS_ALAC_MAX_PACKET_BYTES <= (UINT32_MAX / 8u),
                            "lossless_alac_max_packet_bytes_range");
LOSSLESS_ALAC_STATIC_ASSERT(sizeof(struct lossless_alac_config) == 16u, "lossless_layout_check_alac_config");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_config, sample_rate) == 4u,
                            "lossless_layout_check_alac_config_rate");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_config, max_run) == 8u,
                            "lossless_layout_check_alac_config_max_run");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_config, bit_depth) == 10u,
                            "lossless_layout_check_alac_config_depth");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_config, kb) == 14u, "lossless_layout_check_alac_config_kb");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_config, reserved) == 15u,
                            "lossless_layout_check_alac_config_reserved");
LOSSLESS_ALAC_STATIC_ASSERT(sizeof(struct lossless_alac_packet_info) == 16u, "lossless_layout_check_alac_packet_info");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_packet_info, channels) == 8u,
                            "lossless_layout_check_alac_packet_info_channels");
LOSSLESS_ALAC_STATIC_ASSERT(offsetof(struct lossless_alac_packet_info, reserved) == 11u,
                            "lossless_layout_check_alac_packet_info_reserved");

#undef LOSSLESS_ALAC_STATIC_ASSERT

#ifdef __cplusplus
}
#endif

#endif
