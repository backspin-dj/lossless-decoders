/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

/**
 * Clean-room C11 FLAC frame decoder (RFC 9639) for mono and stereo streams: 1 to 655,350 Hz, 4 to 24 bits per sample,
 * blocks of 16 to `LOSSLESS_FLAC_MAX_BLOCK_SIZE` (default 65,535) samples.
 *
 * Zero heap, zero globals written, zero runtime divisions, zero `memcpy`/`memset`. Every record is pointer-free with
 * explicit padding. A frame decodes into caller-owned `int32_t` planes of `buffer_capacity` samples each; the header
 * and capacity are validated before any sample is written, every sample is range-checked against its subframe's coded
 * bit depth, and every final sample against the stream's bit depth.
 *
 * Compile-time caps (`LOSSLESS_FLAC_MAX_BLOCK_SIZE`, `LOSSLESS_FLAC_MAX_FRAME_BYTES`,
 * `LOSSLESS_FLAC_MAX_PARTITION_ORDER`, `LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES`, `LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS`)
 * may be overridden via `-D` flags to constrain resource budgets on embedded targets.
 */
#ifndef LOSSLESS_FLAC_H
#define LOSSLESS_FLAC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Smallest `STREAMINFO.min_block_size` accepted (RFC 9639 section 8.2). */
#define LOSSLESS_FLAC_MIN_BLOCK_SIZE 16u

#ifndef LOSSLESS_FLAC_MAX_BLOCK_SIZE
/** Largest block size accepted (default 65,535, the RFC 9639 `STREAMINFO` maximum). */
#define LOSSLESS_FLAC_MAX_BLOCK_SIZE 65535u
#endif

#define LOSSLESS_FLAC_MAX_CHANNELS 2u

/** Smallest and largest RFC 9639 sample rates accepted (Hz). */
#define LOSSLESS_FLAC_MIN_SAMPLE_RATE 1u
#define LOSSLESS_FLAC_MAX_SAMPLE_RATE 655350u

/** Smallest and largest sample bit depths accepted. */
#define LOSSLESS_FLAC_MIN_BITS_PER_SAMPLE 4u
#define LOSSLESS_FLAC_MAX_BITS_PER_SAMPLE 24u

#ifndef LOSSLESS_FLAC_MAX_PARTITION_ORDER
/** Largest Rice partition order accepted (default 15, the RFC 9639 4-bit maximum). */
#define LOSSLESS_FLAC_MAX_PARTITION_ORDER 15u
#endif

#define LOSSLESS_FLAC_STREAMINFO_BYTES 34u
#define LOSSLESS_FLAC_MAX_LPC_ORDER 32u

#ifndef LOSSLESS_FLAC_MAX_FRAME_BYTES
/**
 * Maximum bytes a frame decode reads and the window of offsets a confirmed-frame scan tries (default 512 KiB,
 * sufficient for a 65,535-sample 24-bit stereo verbatim frame of ~393 KiB).
 */
#define LOSSLESS_FLAC_MAX_FRAME_BYTES 524288u
#endif

#ifndef LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES
/** Default byte budget for candidate frame confirmation across every candidate tried. */
#define LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES LOSSLESS_FLAC_MAX_FRAME_BYTES
#endif

#ifndef LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS
/** Default candidate count a fresh confirmation budget lets decode. */
#define LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS 32u
#endif

/** `blocking_strategy` argument accepting fixed and variable blocksize frames alike. */
#define LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY 2u

/** Outcome of a parse, decode or scan. */
enum lossless_flac_status {
    LOSSLESS_FLAC_OK = 0,
    /** The bytes end before the header, frame or footer does, or a scan found nothing. */
    LOSSLESS_FLAC_NEED_DATA = 1,
    /** No frame sync, or a reserved bit or forbidden code, at offset 0. */
    LOSSLESS_FLAC_INVALID_SYNC = 2,
    LOSSLESS_FLAC_CRC8_MISMATCH = 3,
    LOSSLESS_FLAC_CRC16_MISMATCH = 4,
    /** A field outside the decoder's supported profile or compile-time caps, or one disagreeing with `STREAMINFO`. */
    LOSSLESS_FLAC_UNSUPPORTED = 5,
    /** The body breaks the format: bad padding, a coded value out of range, or a sample past its bit depth. */
    LOSSLESS_FLAC_CORRUPT = 6,
    /** A confirmation budget is spent: the candidate was not decoded. */
    LOSSLESS_FLAC_BUDGET_SPENT = 7,
    /** The frame's `block_size` exceeds the caller-supplied `buffer_capacity`; no sample was written. */
    LOSSLESS_FLAC_BUFFER_TOO_SMALL = 8,
};

/** Validated `STREAMINFO` (`24 B`). */
struct lossless_flac_stream_info {
    /** 36-bit total samples (`0` when unknown). */
    uint64_t total_samples;
    /** `1 ..= 655350` Hz. */
    uint32_t sample_rate;
    /** `16 ..= max_block_size`. */
    uint16_t min_block_size;
    /** `min_block_size ..= LOSSLESS_FLAC_MAX_BLOCK_SIZE`. */
    uint16_t max_block_size;
    /** `1` or `2`. */
    uint8_t channels;
    /** `4 ..= 24`. */
    uint8_t bits_per_sample;
    uint8_t reserved[6];
}; /* 24 bytes */

/** A CRC-8-verified frame header (`24 B`). */
struct lossless_flac_frame_header {
    /** The frame's first sample: the coded sample number, or frame number times `min_block_size`. */
    uint64_t starting_sample;
    uint32_t sample_rate;
    /** `1 ..= max_block_size`. */
    uint16_t block_size;
    /** Header bytes including the CRC-8 (`6..16`). */
    uint8_t header_bytes;
    uint8_t channels;
    /** RFC 9639 channel assignment: `0` mono, `1` independent stereo, `8` left-side, `9` right-side, `10` mid-side. */
    uint8_t channel_assignment;
    uint8_t bits_per_sample;
    /** `0` fixed, `1` variable. */
    uint8_t blocking_strategy;
    uint8_t reserved[5];
}; /* 24 bytes */

/** What a decoded frame was (`24 B`). */
struct lossless_flac_frame_info {
    uint64_t starting_sample;
    /** Header, subframes, padding and CRC-16 footer. */
    uint32_t bytes_consumed;
    uint32_t sample_rate;
    uint16_t block_size;
    uint8_t channels;
    uint8_t bits_per_sample;
    uint8_t blocking_strategy;
    uint8_t reserved[3];
}; /* 24 bytes */

/**
 * What a caller lets candidate confirmation decode (`8 B`): bytes read and candidates tried, each spent as
 * `lossless_flac_confirm_frame` runs, so a run of plausible false headers costs a bounded amount in total. Initialise
 * with `LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES` and `LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS`.
 */
struct lossless_flac_budget {
    uint32_t bytes;
    uint32_t attempts;
}; /* 8 bytes */

/**
 * Parses the 34-byte `STREAMINFO` body at `bytes`: `16 <= min_block_size <= max_block_size <=
 * LOSSLESS_FLAC_MAX_BLOCK_SIZE`, `1 ..= 655350` Hz, `1` or `2` channels, `4 ..= 24` bits per sample.
 * Returns an `enum lossless_flac_status`; writes `*out` only on `LOSSLESS_FLAC_OK`.
 */
uint32_t lossless_flac_parse_stream_info(const uint8_t *bytes, uint32_t byte_len,
                                         struct lossless_flac_stream_info *out);

/**
 * Parses and CRC-8-checks the frame header at `bytes[0..byte_len]` against `info`.
 * Returns an `enum lossless_flac_status`; writes `*out` only on `LOSSLESS_FLAC_OK`.
 */
uint32_t lossless_flac_parse_frame_header(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                          uint32_t byte_len, struct lossless_flac_frame_header *out);

/**
 * Decodes the whole frame at `bytes[0..byte_len]` into `out_ch0` (and `out_ch1` for stereo; it may be NULL for mono),
 * each holding `buffer_capacity` samples, reading at most `LOSSLESS_FLAC_MAX_FRAME_BYTES`. `out_ch0` and `out_ch1`
 * must not overlap.
 * The header and `block_size <= buffer_capacity` are validated before any sample is written (returning
 * `LOSSLESS_FLAC_BUFFER_TOO_SMALL` if the buffers are too small). On `LOSSLESS_FLAC_OK` the planes hold the frame's
 * left and right (or mono) samples in `[-2^(bits-1), 2^(bits-1) - 1]` and `*out_info` describes the frame; on any other
 * status the planes' contents are unspecified (except `LOSSLESS_FLAC_BUFFER_TOO_SMALL` and header failures, which write
 * nothing) and `*out_info` is untouched.
 */
uint32_t lossless_flac_decode_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                    uint32_t byte_len, int32_t *out_ch0, int32_t *out_ch1, uint32_t buffer_capacity,
                                    struct lossless_flac_frame_info *out_info);

/**
 * Header discovery: the first offset in `[start_offset, min(end_offset, byte_len))` holding a good header (sync,
 * fields and CRC-8) whose `starting_sample` is in `[min_sample, max_sample]`, both inclusive, and whose blocking
 * strategy is `blocking_strategy` (`0` fixed, `1` variable, or `LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY`). Decodes no
 * body. Returns `LOSSLESS_FLAC_OK` with `*offset_out` and `*header_out` set, or `LOSSLESS_FLAC_NEED_DATA`.
 */
uint32_t lossless_flac_find_next_header(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                        uint32_t byte_len, uint32_t start_offset, uint32_t end_offset,
                                        uint64_t min_sample, uint64_t max_sample, uint32_t blocking_strategy,
                                        uint32_t *offset_out, struct lossless_flac_frame_header *header_out);

/**
 * Body confirmation: decodes the frame at `bytes[0..byte_len]` into `scratch_ch0`/`scratch_ch1` (each holding
 * `buffer_capacity` samples; `scratch_ch0` and `scratch_ch1` must not overlap), reading no more than `budget->bytes`,
 * and spends from `*budget` the bytes the decode read and one attempt. Validates `info`, `bytes`, and required scratch
 * planes before spending from `*budget`. Returns `LOSSLESS_FLAC_OK` when the frame decodes whole with its CRC-16,
 * `LOSSLESS_FLAC_BUDGET_SPENT` without decoding when the budget is spent, or the decode's failure.
 */
uint32_t lossless_flac_confirm_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                     uint32_t byte_len, struct lossless_flac_budget *budget, int32_t *scratch_ch0,
                                     int32_t *scratch_ch1, uint32_t buffer_capacity);

/**
 * Header discovery then body confirmation, candidate by candidate: the first offset in
 * `[start_offset, start_offset + LOSSLESS_FLAC_MAX_FRAME_BYTES)` whose frame has a good header starting in
 * `[min_sample, max_sample]` (both inclusive), matches `blocking_strategy`, fits `buffer_capacity`, and decodes whole
 * with a matching CRC-16, spending from `*budget`. `scratch_ch0` and `scratch_ch1` must not overlap. Validates `info`,
 * `bytes`, and required scratch planes before spending from `*budget`. Returns `LOSSLESS_FLAC_OK` with `*offset_out`
 * and `*header_out` set, or `LOSSLESS_FLAC_NEED_DATA` when no confirmed frame starts in the window, arguments are
 * invalid, or the budget runs out first.
 */
uint32_t lossless_flac_find_next_confirmed_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                                 uint32_t byte_len, uint32_t start_offset, uint64_t min_sample,
                                                 uint64_t max_sample, uint32_t blocking_strategy,
                                                 struct lossless_flac_budget *budget, int32_t *scratch_ch0,
                                                 int32_t *scratch_ch1, uint32_t buffer_capacity, uint32_t *offset_out,
                                                 struct lossless_flac_frame_header *header_out);

#if defined(__cplusplus) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
#define LOSSLESS_FLAC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define LOSSLESS_FLAC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

LOSSLESS_FLAC_STATIC_ASSERT(LOSSLESS_FLAC_MAX_BLOCK_SIZE >= LOSSLESS_FLAC_MIN_BLOCK_SIZE
                                && LOSSLESS_FLAC_MAX_BLOCK_SIZE <= 65535u,
                            "lossless_flac_max_block_size_range");
LOSSLESS_FLAC_STATIC_ASSERT(LOSSLESS_FLAC_MAX_PARTITION_ORDER <= 15u, "lossless_flac_max_partition_order_range");
LOSSLESS_FLAC_STATIC_ASSERT(LOSSLESS_FLAC_MAX_FRAME_BYTES >= 64u && LOSSLESS_FLAC_MAX_FRAME_BYTES <= (UINT32_MAX / 8u),
                            "lossless_flac_max_frame_bytes_range");
LOSSLESS_FLAC_STATIC_ASSERT(sizeof(struct lossless_flac_stream_info) == 24u, "lossless_layout_check_flac_stream_info");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, sample_rate) == 8u,
                            "lossless_layout_check_flac_si_rate");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, min_block_size) == 12u,
                            "lossless_layout_check_flac_si_min");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, max_block_size) == 14u,
                            "lossless_layout_check_flac_si_max");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, channels) == 16u,
                            "lossless_layout_check_flac_si_channels");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, bits_per_sample) == 17u,
                            "lossless_layout_check_flac_si_bits");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_stream_info, reserved) == 18u,
                            "lossless_layout_check_flac_si_reserved");
LOSSLESS_FLAC_STATIC_ASSERT(sizeof(struct lossless_flac_frame_header) == 24u,
                            "lossless_layout_check_flac_frame_header");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_header, sample_rate) == 8u,
                            "lossless_layout_check_flac_fh_rate");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_header, block_size) == 12u,
                            "lossless_layout_check_flac_fh_block");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_header, header_bytes) == 14u,
                            "lossless_layout_check_flac_fh_bytes");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_header, blocking_strategy) == 18u,
                            "lossless_layout_check_flac_fh_blocking");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_header, reserved) == 19u,
                            "lossless_layout_check_flac_fh_reserved");
LOSSLESS_FLAC_STATIC_ASSERT(sizeof(struct lossless_flac_frame_info) == 24u, "lossless_layout_check_flac_frame_info");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_info, bytes_consumed) == 8u,
                            "lossless_layout_check_flac_fi_bytes");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_info, sample_rate) == 12u,
                            "lossless_layout_check_flac_fi_rate");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_info, block_size) == 16u,
                            "lossless_layout_check_flac_fi_block");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_info, blocking_strategy) == 20u,
                            "lossless_layout_check_flac_fi_blocking");
LOSSLESS_FLAC_STATIC_ASSERT(offsetof(struct lossless_flac_frame_info, reserved) == 21u,
                            "lossless_layout_check_flac_fi_reserved");
LOSSLESS_FLAC_STATIC_ASSERT(sizeof(struct lossless_flac_budget) == 8u, "lossless_layout_check_flac_budget");

#undef LOSSLESS_FLAC_STATIC_ASSERT

#ifdef __cplusplus
}
#endif

#endif
