/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 *
 * ASan + UBSan fuzz harness for lossless_flac.
 *
 * Build with libFuzzer:
 *   clang -O2 -g -std=c11 -fsanitize=fuzzer,address,undefined -Iinclude -Isrc tests/fuzz/fuzz_flac.c src/lossless_flac.c
 *
 * Build standalone mutational fuzzer:
 *   clang -O2 -g -std=c11 -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined \
 *         -fno-omit-frame-pointer -DFUZZ_STANDALONE -Iinclude -Isrc -Itests/fixtures tests/fuzz/fuzz_flac.c src/lossless_flac.c
 */

#define FUZZ_CODEC "FLAC"

#include "fuzz_common.h"
#include "lossless_flac.h"

static void check_stream_info_invariants(const struct lossless_flac_stream_info *info) {
    if (info->min_block_size < LOSSLESS_FLAC_MIN_BLOCK_SIZE ||
        info->min_block_size > info->max_block_size ||
        info->max_block_size > LOSSLESS_FLAC_MAX_BLOCK_SIZE || info->channels < 1u ||
        info->channels > LOSSLESS_FLAC_MAX_CHANNELS ||
        info->bits_per_sample < LOSSLESS_FLAC_MIN_BITS_PER_SAMPLE ||
        info->bits_per_sample > LOSSLESS_FLAC_MAX_BITS_PER_SAMPLE ||
        info->sample_rate < LOSSLESS_FLAC_MIN_SAMPLE_RATE ||
        info->sample_rate > LOSSLESS_FLAC_MAX_SAMPLE_RATE) {
        fuzz_abort("parsed STREAMINFO out of documented bounds");
    }
}

static void make_preset_stream_info(uint8_t idx, struct lossless_flac_stream_info *info) {
    memset(info, 0, sizeof(*info));
    switch (idx % 6u) {
    case 0u: /* 16-bit stereo 44.1 kHz, max 128 (matches embedded LPC vector) */
        info->sample_rate = 44100u;
        info->min_block_size = 128u;
        info->max_block_size = 128u;
        info->channels = 2u;
        info->bits_per_sample = 16u;
        break;
    case 1u: /* 24-bit stereo 48 kHz, max 128 (matches embedded 24-bit vector) */
        info->sample_rate = 48000u;
        info->min_block_size = 128u;
        info->max_block_size = 128u;
        info->channels = 2u;
        info->bits_per_sample = 24u;
        break;
    case 2u: /* 16-bit mono 96 kHz, max 128 (matches embedded 96 kHz FIXED vector) */
        info->sample_rate = 96000u;
        info->min_block_size = 128u;
        info->max_block_size = 128u;
        info->channels = 1u;
        info->bits_per_sample = 16u;
        break;
    case 3u: /* 16-bit mono 22.05 kHz, max 64 (matches embedded wasted8 vector) */
        info->sample_rate = 22050u;
        info->min_block_size = 64u;
        info->max_block_size = 64u;
        info->channels = 1u;
        info->bits_per_sample = 16u;
        break;
    case 4u: /* 24-bit stereo 192 kHz, variable 16..4608 */
        info->sample_rate = 192000u;
        info->min_block_size = 16u;
        info->max_block_size = 4608u;
        info->channels = 2u;
        info->bits_per_sample = 24u;
        break;
    default: /* 8-bit mono 44.1 kHz, variable 16..65535 */
        info->sample_rate = 44100u;
        info->min_block_size = 16u;
        info->max_block_size = LOSSLESS_FLAC_MAX_BLOCK_SIZE;
        info->channels = 1u;
        info->bits_per_sample = 8u;
        break;
    }
}

static void check_budget_not_increased(const struct lossless_flac_budget *before,
                                       const struct lossless_flac_budget *after) {
    if (after->bytes > before->bytes || after->attempts > before->attempts) {
        fuzz_abort("confirmation budget increased");
    }
}

static void exercise_flac(const struct lossless_flac_stream_info *info, const uint8_t *frame_bytes,
                          uint32_t frame_len, uint8_t mode_selector) {
    struct lossless_flac_frame_header hdr;
    uint32_t hdr_st = lossless_flac_parse_frame_header(info, frame_bytes, frame_len, &hdr);
    if (hdr_st == LOSSLESS_FLAC_OK) {
        if (hdr.block_size == 0u || hdr.block_size > info->max_block_size ||
            hdr.channels != info->channels || hdr.bits_per_sample != info->bits_per_sample ||
            hdr.header_bytes < 6u || hdr.header_bytes > 16u || hdr.header_bytes > frame_len) {
            fuzz_abort("parsed FLAC frame header out of bounds");
        }
    }

    /* Cap allocation for fuzzer speed unless the header genuinely parsed a larger block;
     * occasionally pass a capacity smaller than block_size to fuzz LOSSLESS_FLAC_BUFFER_TOO_SMALL. */
    uint32_t cap = info->max_block_size;
    if (cap > 4608u && hdr_st != LOSSLESS_FLAC_OK) {
        cap = 4608u;
    }
    if ((mode_selector & 0x07u) == 0x07u && cap > 32u) {
        cap = 32u;
    }

    int32_t *ch0 = (int32_t *)malloc((size_t)cap * sizeof(int32_t));
    int32_t *ch1 = info->channels == 2u ? (int32_t *)malloc((size_t)cap * sizeof(int32_t)) : NULL;
    if (ch0 == NULL || (info->channels == 2u && ch1 == NULL)) {
        free(ch0);
        free(ch1);
        return;
    }
    memset(ch0, 0x5a, (size_t)cap * sizeof(int32_t));
    if (ch1 != NULL) {
        memset(ch1, 0x5a, (size_t)cap * sizeof(int32_t));
    }

    struct lossless_flac_frame_info frame_info;
    uint32_t dec_st =
        lossless_flac_decode_frame(info, frame_bytes, frame_len, ch0, ch1, cap, &frame_info);
    if (hdr_st != LOSSLESS_FLAC_OK) {
        if (dec_st != hdr_st) {
            fuzz_abort("decode_frame disagreed with parse_frame_header failure");
        }
        for (uint32_t i = 0u; i < cap; ++i) {
            if (ch0[i] != 0x5a5a5a5a || (ch1 != NULL && ch1[i] != 0x5a5a5a5a)) {
                fuzz_abort("plane modified despite frame header failure");
            }
        }
    } else if ((uint32_t)hdr.block_size > cap) {
        if (dec_st != LOSSLESS_FLAC_BUFFER_TOO_SMALL) {
            fuzz_abort("block_size > capacity did not return LOSSLESS_FLAC_BUFFER_TOO_SMALL");
        }
    }
    if (dec_st == LOSSLESS_FLAC_OK) {
        if (hdr_st != LOSSLESS_FLAC_OK || frame_info.starting_sample != hdr.starting_sample ||
            frame_info.sample_rate != hdr.sample_rate || frame_info.block_size != hdr.block_size ||
            frame_info.channels != hdr.channels ||
            frame_info.bits_per_sample != hdr.bits_per_sample ||
            frame_info.blocking_strategy != hdr.blocking_strategy ||
            frame_info.bytes_consumed < (uint32_t)hdr.header_bytes + 2u ||
            frame_info.bytes_consumed > frame_len || frame_info.block_size == 0u ||
            frame_info.block_size > cap || frame_info.block_size > info->max_block_size ||
            frame_info.channels != info->channels ||
            frame_info.bits_per_sample != info->bits_per_sample) {
            fuzz_abort("decoded FLAC frame_info out of bounds or disagreed with header");
        }
        check_decoded_samples(ch0, frame_info.block_size, frame_info.bits_per_sample);
        if (ch1 != NULL) {
            check_decoded_samples(ch1, frame_info.block_size, frame_info.bits_per_sample);
        }
    } else if (dec_st == LOSSLESS_FLAC_BUFFER_TOO_SMALL) {
        for (uint32_t i = 0u; i < cap; ++i) {
            if (ch0[i] != 0x5a5a5a5a || (ch1 != NULL && ch1[i] != 0x5a5a5a5a)) {
                fuzz_abort("plane modified despite LOSSLESS_FLAC_BUFFER_TOO_SMALL");
            }
        }
    }

    /* Exercise header scan & confirmed-frame recovery with a bounded budget */
    uint32_t found_off = 0u;
    struct lossless_flac_frame_header found_hdr;
    uint32_t scan_st = lossless_flac_find_next_header(
        info, frame_bytes, frame_len, 0u, frame_len, 0u, UINT64_MAX,
        LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &found_off, &found_hdr);
    if (scan_st == LOSSLESS_FLAC_OK) {
        if (found_off >= frame_len || found_hdr.block_size == 0u ||
            found_hdr.block_size > info->max_block_size) {
            fuzz_abort("find_next_header returned invalid offset/header");
        }
    }

    struct lossless_flac_budget budget;
    struct lossless_flac_budget before;
    budget.bytes = frame_len < 4096u ? frame_len + 64u : 4096u;
    budget.attempts = 8u;
    before = budget;
    uint32_t confirm_st =
        lossless_flac_confirm_frame(info, frame_bytes, frame_len, &budget, ch0, ch1, cap);
    if (confirm_st > LOSSLESS_FLAC_BUFFER_TOO_SMALL) {
        fuzz_abort("confirm_frame returned an unknown status");
    }
    if (dec_st == LOSSLESS_FLAC_OK && frame_info.bytes_consumed <= before.bytes &&
        confirm_st != LOSSLESS_FLAC_OK) {
        fuzz_abort("confirm_frame rejected a frame that decode_frame accepted within budget");
    }
    check_budget_not_increased(&before, &budget);

    budget.bytes = frame_len < 4096u ? frame_len + 64u : 4096u;
    budget.attempts = 8u;
    before = budget;
    uint32_t conf_off = 0u;
    uint32_t conf_st = lossless_flac_find_next_confirmed_frame(
        info, frame_bytes, frame_len, 0u, 0u, UINT64_MAX, LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY,
        &budget, ch0, ch1, cap, &conf_off, &found_hdr);
    check_budget_not_increased(&before, &budget);
    if (conf_st == LOSSLESS_FLAC_OK) {
        if (conf_off >= frame_len || found_hdr.block_size == 0u || found_hdr.block_size > cap) {
            fuzz_abort("find_next_confirmed_frame returned invalid offset/header");
        }
    }

    free(ch0);
    free(ch1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > LOSSLESS_FLAC_MAX_FRAME_BYTES + 64u) {
        size = LOSSLESS_FLAC_MAX_FRAME_BYTES + 64u;
    }

    /* 1. Always fuzz STREAMINFO parser directly on the raw bytes */
    struct lossless_flac_stream_info parsed_info;
    uint32_t si_st = lossless_flac_parse_stream_info(data, (uint32_t)size, &parsed_info);
    if (si_st == LOSSLESS_FLAC_OK) {
        check_stream_info_invariants(&parsed_info);
        if (size > LOSSLESS_FLAC_STREAMINFO_BYTES) {
            exercise_flac(&parsed_info, data + LOSSLESS_FLAC_STREAMINFO_BYTES,
                          (uint32_t)(size - LOSSLESS_FLAC_STREAMINFO_BYTES), data[0]);
        }
    }

    /* 2. Also fuzz with a guaranteed-valid preset STREAMINFO so mutations hit frame internals */
    if (size >= 2u) {
        struct lossless_flac_stream_info preset;
        make_preset_stream_info(data[0], &preset);
        exercise_flac(&preset, data + 1u, (uint32_t)(size - 1u), data[0]);
    }
    return 0;
}

#ifdef FUZZ_STANDALONE
#define LOSSLESS_TEST_VECTORS_NO_ALAC
#include "test_vectors.h"

static uint8_t fuzz_flac_crc8(const uint8_t *buf, size_t len) {
    uint8_t crc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= buf[i];
        for (unsigned bit = 0u; bit < 8u; ++bit) {
            unsigned shifted = (unsigned)crc << 1u;
            crc = (uint8_t)((crc & 0x80u) ? (shifted ^ 0x07u) : shifted);
        }
    }
    return crc;
}

static uint16_t fuzz_flac_crc16(const uint8_t *buf, size_t len) {
    uint16_t crc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint16_t)((unsigned)buf[i] << 8u);
        for (unsigned bit = 0u; bit < 8u; ++bit) {
            unsigned shifted = (unsigned)crc << 1u;
            crc = (uint16_t)((crc & 0x8000u) ? (shifted ^ 0x8005u) : shifted);
        }
    }
    return crc;
}

/* A false-sync prefix for the recovery path, a planted sync word, and occasionally a repaired
 * header CRC-8 (at a plausible header length 6..15) and footer CRC-16 so mutations to frame headers
 * and subframe bodies bypass checksum rejection and deeply exercise prediction and decorrelation. */
static size_t mutate_flac_framing(uint8_t *buf, size_t len, size_t max_len) {
    if (rng_next() % 10u == 0u && len + 16u <= max_len) {
        size_t pfx = 1u + (size_t)(rng_next() % 16u);
        memmove(buf + pfx, buf, len);
        for (size_t i = 0u; i < pfx; ++i) {
            buf[i] = (uint8_t)rng_next();
        }
        if (pfx >= 2u) {
            buf[0] = 0xffu;
            buf[1] = 0xf8u;
        }
        len += pfx;
    }
    if (rng_next() % 6u == 0u && len > 1u) {
        size_t pos = (size_t)(rng_next() % (len - 1u));
        buf[pos] = 0xffu;
        buf[pos + 1u] = (uint8_t)(0xf8u | (rng_next() & 1u));
    }
    if (len >= 8u) {
        size_t hdr_start = (len >= 42u && buf[34] == 0xffu) ? 34u : (buf[1] == 0xffu ? 1u : 0u);

        if ((rng_next() & 3u) == 0u) {
            size_t hdr_body = 5u + (size_t)(rng_next() % 10u);
            if (hdr_start + hdr_body < len) {
                buf[hdr_start + hdr_body] = fuzz_flac_crc8(buf + hdr_start, hdr_body);
            }
        }
        if ((rng_next() & 3u) == 0u && len >= hdr_start + 8u) {
            size_t avail = len - hdr_start;
            size_t frame_len =
                (rng_next() & 1u) == 0u ? avail : (8u + (size_t)(rng_next() % (avail - 7u)));
            uint16_t crc16 = fuzz_flac_crc16(buf + hdr_start, frame_len - 2u);
            buf[hdr_start + frame_len - 2u] = (uint8_t)(crc16 >> 8u);
            buf[hdr_start + frame_len - 1u] = (uint8_t)(crc16 & 0xffu);
        }
    }
    return len;
}

/* STREAMINFO (16..65,535-sample blocks, 192 kHz, 24-bit mono) followed by one CONSTANT frame of
 * 65,535 samples with real CRC-8 and CRC-16, so it decodes unmutated. Same frame as tests/c/test_c_api.c.
 * Byte 0 stays clear of the low bits `exercise_flac` uses to shrink the buffer, so the decode succeeds. */
static struct seed_buf make_edge_frame_seed(void) {
    static const uint8_t stream_info[LOSSLESS_FLAC_STREAMINFO_BYTES] = {
        0x00u, 0x10u, 0xffu, 0xffu, /* block sizes 16..65535 */
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, /* frame sizes unknown */
        0x2eu, 0xe0u, 0x01u, 0x70u, 0x00u, 0x00u, 0xffu, 0xffu, /* 192 kHz, mono, 24-bit, 65535 samples */
        /* 16-byte MD5 left zero */
    };
    uint8_t frame[15] = {
        0xffu, 0xf8u,        /* sync, fixed blocksize */
        0x7cu,               /* block size: 16-bit value follows; sample rate: 8-bit kHz follows */
        0x0cu,               /* mono, 24-bit */
        0x00u,               /* frame number 0 */
        0xffu, 0xfeu,        /* block size - 1 = 65534 */
        192u,                /* 192 kHz */
        0x00u,               /* CRC-8 */
        0x00u,               /* CONSTANT subframe, no wasted bits */
        0x80u, 0x00u, 0x00u, /* most negative 24-bit sample */
    };
    frame[8] = fuzz_flac_crc8(frame, 8u);
    uint16_t crc16 = fuzz_flac_crc16(frame, 13u);
    frame[13] = (uint8_t)(crc16 >> 8u);
    frame[14] = (uint8_t)(crc16 & 0xffu);
    return make_concat_seed(stream_info, sizeof(stream_info), frame, sizeof(frame));
}

/* Variable-blocksize (0xfff9) 24-bit mono 48 kHz frame with 7-byte sample number (1<<35) and
 * Rice2 escaped partition (raw_bits=16). */
static struct seed_buf make_variable_rice2_seed(void) {
    static const uint8_t stream_info[LOSSLESS_FLAC_STREAMINFO_BYTES] = {
        0x00u, 0x10u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x0bu, 0xb8u,
        0x01u, 0x70u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    static const uint8_t frame[] = {
        0xffu, 0xf9u, 0x6au, 0x0cu, 0xfeu, 0x88u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x0fu, 0x6au,
        0x10u, 0x43u, 0xf0u, 0xfeu, 0x0cu, 0xfeu, 0x70u, 0xfeu, 0xd4u, 0xffu, 0x38u, 0xffu, 0x9cu,
        0x00u, 0x00u, 0x00u, 0x64u, 0x00u, 0xc8u, 0x01u, 0x2cu, 0x01u, 0x90u, 0x01u, 0xf4u, 0x02u,
        0x58u, 0x02u, 0xbcu, 0x03u, 0x20u, 0x03u, 0x84u, 0x03u, 0xe8u, 0x4fu, 0xf9u,
    };
    return make_concat_seed(stream_info, sizeof(stream_info), frame, sizeof(frame));
}

/* 16-sample 16-bit stereo 44.1 kHz mid-side frame with LPC order 1 + 1 wasted bit on ch0 and
 * CONSTANT on side ch1. */
static struct seed_buf make_mid_side_lpc_wasted_seed(void) {
    static const uint8_t stream_info[LOSSLESS_FLAC_STREAMINFO_BYTES] = {
        0x00u, 0x10u, 0x00u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x0au, 0xc4u,
        0x42u, 0xf0u, 0x00u, 0x00u, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    static const uint8_t frame[] = {
        0xffu, 0xf8u, 0x69u, 0xa8u, 0x00u, 0x0fu, 0x78u, 0x41u, 0x80u, 0x64u, 0x70u, 0x00u, 0x80u,
        0x52u, 0x49u, 0x24u, 0x92u, 0x49u, 0x24u, 0x00u, 0x00u, 0x01u, 0x00u, 0x72u, 0x32u,
    };
    return make_concat_seed(stream_info, sizeof(stream_info), frame, sizeof(frame));
}

/* 1-sample 24-bit mono 48 kHz VERBATIM frame. */
static struct seed_buf make_single_sample_seed(void) {
    static const uint8_t stream_info[LOSSLESS_FLAC_STREAMINFO_BYTES] = {
        0x00u, 0x10u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x0bu, 0xb8u,
        0x01u, 0x70u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    static const uint8_t frame[] = {
        0xffu, 0xf8u, 0x6au, 0x0cu, 0x00u, 0x00u, 0x8cu, 0x02u, 0x7fu, 0xffu, 0xffu, 0x7bu, 0x82u,
    };
    return make_concat_seed(stream_info, sizeof(stream_info), frame, sizeof(frame));
}

int main(int argc, char **argv) {
    struct seed_buf seeds[12];
    seeds[0] = make_concat_seed(TV_FLAC_16B_STEREO_44K_LPC_SI, sizeof(TV_FLAC_16B_STEREO_44K_LPC_SI),
                                TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO));
    seeds[1] = make_concat_seed(TV_FLAC_24B_STEREO_48K_4FRAMES_SI,
                                sizeof(TV_FLAC_24B_STEREO_48K_4FRAMES_SI),
                                TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO,
                                sizeof(TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO));
    seeds[2] = make_concat_seed(TV_FLAC_16B_MONO_96K_FIXED_SI, sizeof(TV_FLAC_16B_MONO_96K_FIXED_SI),
                                TV_FLAC_16B_MONO_96K_FIXED_AUDIO,
                                sizeof(TV_FLAC_16B_MONO_96K_FIXED_AUDIO));
    seeds[3] = make_concat_seed(TV_FLAC_16B_MONO_22K_WASTED8_SI,
                                sizeof(TV_FLAC_16B_MONO_22K_WASTED8_SI),
                                TV_FLAC_16B_MONO_22K_WASTED8_AUDIO,
                                sizeof(TV_FLAC_16B_MONO_22K_WASTED8_AUDIO));
    seeds[4] = make_prefix_seed(0u, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO));
    seeds[5] = make_prefix_seed(1u, TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO,
                                sizeof(TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO));
    seeds[6] = make_prefix_seed(2u, TV_FLAC_16B_MONO_96K_FIXED_AUDIO,
                                sizeof(TV_FLAC_16B_MONO_96K_FIXED_AUDIO));
    seeds[7] = make_prefix_seed(3u, TV_FLAC_16B_MONO_22K_WASTED8_AUDIO,
                                sizeof(TV_FLAC_16B_MONO_22K_WASTED8_AUDIO));
    seeds[8] = make_edge_frame_seed();
    seeds[9] = make_variable_rice2_seed();
    seeds[10] = make_mid_side_lpc_wasted_seed();
    seeds[11] = make_single_sample_seed();

    static const uint8_t interesting[] = {0x00u, 0x01u, 0x7fu, 0x80u, 0xfeu, 0xffu, 0xf8u, 0xf9u};
    const struct fuzz_driver driver = {
        UINT64_C(0x9e3779b97f4a7c15), 4096u, interesting, sizeof(interesting), mutate_flac_framing,
    };
    return fuzz_main(&driver, seeds, sizeof(seeds) / sizeof(seeds[0]), argc, argv);
}
#endif
