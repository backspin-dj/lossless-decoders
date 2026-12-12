/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lossless_alac.h"
#include "lossless_flac.h"
#include "test_vectors.h"

static int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));                        \
            g_failures++;                                                                          \
            return;                                                                                \
        }                                                                                          \
    } while (0)

/* Like CHECK for functions that own heap buffers: records the failure and jumps to their `cleanup:` label. */
#define CHECK_CLEANUP(cond, msg)                                                                   \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));                        \
            g_failures++;                                                                          \
            goto cleanup;                                                                          \
        }                                                                                          \
    } while (0)

static uint64_t fnv1a_init(void) {
    return UINT64_C(0xcbf29ce484222325);
}

static uint64_t fnv1a_update_i32(uint64_t hash, int32_t sample) {
    uint32_t u = (uint32_t)sample;
    for (unsigned i = 0u; i < 4u; ++i) {
        hash ^= (uint64_t)((u >> (8u * i)) & 0xffu);
        hash *= UINT64_C(0x100000001b3);
    }
    return hash;
}

static uint64_t fnv1a_update_planes(uint64_t hash, const int32_t *left, const int32_t *right,
                                    uint32_t frames, uint8_t channels) {
    for (uint32_t i = 0u; i < frames; ++i) {
        hash = fnv1a_update_i32(hash, left[i]);
        if (channels == 2u) {
            hash = fnv1a_update_i32(hash, right[i]);
        }
    }
    return hash;
}

static uint8_t flac_crc8(const uint8_t *data, size_t len) {
    uint8_t crc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0u; bit < 8u; ++bit) {
            unsigned shifted = (unsigned)crc << 1u;
            crc = (uint8_t)((crc & 0x80u) ? (shifted ^ 0x07u) : shifted);
        }
    }
    return crc;
}

static uint16_t flac_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint16_t)((unsigned)data[i] << 8u);
        for (unsigned bit = 0u; bit < 8u; ++bit) {
            unsigned shifted = (unsigned)crc << 1u;
            crc = (uint16_t)((crc & 0x8000u) ? (shifted ^ 0x8005u) : shifted);
        }
    }
    return crc;
}

static void make_stream_info(uint8_t out[34], uint16_t min_bs, uint16_t max_bs, uint32_t rate,
                             uint8_t channels, uint8_t bits, uint64_t total_samples) {
    memset(out, 0, 34u);
    out[0] = (uint8_t)(min_bs >> 8u);
    out[1] = (uint8_t)(min_bs & 0xffu);
    out[2] = (uint8_t)(max_bs >> 8u);
    out[3] = (uint8_t)(max_bs & 0xffu);
    out[10] = (uint8_t)((rate >> 12u) & 0xffu);
    out[11] = (uint8_t)((rate >> 4u) & 0xffu);
    out[12] = (uint8_t)(((rate & 0x0fu) << 4u) | (((uint32_t)(channels - 1u) & 0x07u) << 1u) |
                        (((uint32_t)(bits - 1u) >> 4u) & 0x01u));
    out[13] = (uint8_t)((((uint32_t)(bits - 1u) & 0x0fu) << 4u) |
                        (uint32_t)((total_samples >> 32u) & 0x0fu));
    out[14] = (uint8_t)((total_samples >> 24u) & 0xffu);
    out[15] = (uint8_t)((total_samples >> 16u) & 0xffu);
    out[16] = (uint8_t)((total_samples >> 8u) & 0xffu);
    out[17] = (uint8_t)(total_samples & 0xffu);
}

static void make_alac_atom(uint8_t out[36], uint32_t frame_length, uint8_t bit_depth,
                           uint8_t channels, uint32_t sample_rate) {
    memset(out, 0, 36u);
    out[3] = 36u;
    out[4] = 'a';
    out[5] = 'l';
    out[6] = 'a';
    out[7] = 'c';
    out[12] = (uint8_t)(frame_length >> 24u);
    out[13] = (uint8_t)(frame_length >> 16u);
    out[14] = (uint8_t)(frame_length >> 8u);
    out[15] = (uint8_t)(frame_length & 0xffu);
    out[17] = bit_depth;
    out[18] = 40u; /* pb */
    out[19] = 10u; /* mb */
    out[20] = 14u; /* kb */
    out[21] = channels;
    out[22] = 0u;
    out[23] = 255u; /* maxRun */
    out[32] = (uint8_t)(sample_rate >> 24u);
    out[33] = (uint8_t)(sample_rate >> 16u);
    out[34] = (uint8_t)(sample_rate >> 8u);
    out[35] = (uint8_t)(sample_rate & 0xffu);
}

static void check_flac_vector(const char *name, const uint8_t *si_bytes, uint32_t si_len,
                              const uint8_t *audio, uint32_t audio_len, uint32_t expected_rate,
                              uint8_t expected_ch, uint8_t expected_bits, uint32_t expected_frames,
                              uint64_t expected_fnv1a) {
    struct lossless_flac_stream_info info;
    uint32_t st = lossless_flac_parse_stream_info(si_bytes, si_len, &info);
    CHECK(st == LOSSLESS_FLAC_OK, name);
    CHECK(info.sample_rate == expected_rate, name);
    CHECK(info.channels == expected_ch, name);
    CHECK(info.bits_per_sample == expected_bits, name);

    int32_t *left = (int32_t *)calloc(info.max_block_size, sizeof(int32_t));
    int32_t *right = (int32_t *)calloc(info.max_block_size, sizeof(int32_t));
    CHECK_CLEANUP(left != NULL && right != NULL, "calloc planes");

    uint32_t offset = 0u;
    uint64_t hash = fnv1a_init();
    uint32_t decoded_frames = 0u;
    uint64_t next_sample = 0u;

    while (offset < audio_len) {
        struct lossless_flac_frame_info frame_info;
        st = lossless_flac_decode_frame(&info, audio + offset, audio_len - offset, left,
                                        info.channels == 2u ? right : NULL, info.max_block_size,
                                        &frame_info);
        if (st != LOSSLESS_FLAC_OK) {
            fprintf(stderr, "FAIL %s: decode_frame returned %u at offset %u\n", name, (unsigned)st,
                    (unsigned)offset);
            g_failures++;
            goto cleanup;
        }
        if (frame_info.starting_sample != next_sample || frame_info.sample_rate != expected_rate ||
            frame_info.channels != expected_ch || frame_info.bits_per_sample != expected_bits ||
            frame_info.bytes_consumed == 0u || frame_info.bytes_consumed > audio_len - offset) {
            fprintf(stderr, "FAIL %s: frame info mismatch at offset %u\n", name, (unsigned)offset);
            g_failures++;
            goto cleanup;
        }
        hash = fnv1a_update_planes(hash, left, right, frame_info.block_size, info.channels);
        next_sample += frame_info.block_size;
        decoded_frames += frame_info.block_size;
        offset += frame_info.bytes_consumed;
    }

    CHECK_CLEANUP(offset == audio_len, name);
    CHECK_CLEANUP(decoded_frames == expected_frames, name);
    CHECK_CLEANUP(hash == expected_fnv1a, name);

cleanup:
    free(left);
    free(right);
}

static void test_flac_embedded_vectors(void) {
    check_flac_vector("FLAC 16b stereo 44.1k LPC", TV_FLAC_16B_STEREO_44K_LPC_SI,
                      (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_SI),
                      TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                      (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO), 44100u, 2u, 16u,
                      TV_FLAC_16B_STEREO_44K_LPC_FRAMES, TV_FLAC_16B_STEREO_44K_LPC_FNV1A);

    check_flac_vector("FLAC 24b stereo 48k 4 frames", TV_FLAC_24B_STEREO_48K_4FRAMES_SI,
                      (uint32_t)sizeof(TV_FLAC_24B_STEREO_48K_4FRAMES_SI),
                      TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO,
                      (uint32_t)sizeof(TV_FLAC_24B_STEREO_48K_4FRAMES_AUDIO), 48000u, 2u, 24u,
                      TV_FLAC_24B_STEREO_48K_4FRAMES_FRAMES, TV_FLAC_24B_STEREO_48K_4FRAMES_FNV1A);

    check_flac_vector("FLAC 16b mono 96k FIXED", TV_FLAC_16B_MONO_96K_FIXED_SI,
                      (uint32_t)sizeof(TV_FLAC_16B_MONO_96K_FIXED_SI),
                      TV_FLAC_16B_MONO_96K_FIXED_AUDIO,
                      (uint32_t)sizeof(TV_FLAC_16B_MONO_96K_FIXED_AUDIO), 96000u, 1u, 16u,
                      TV_FLAC_16B_MONO_96K_FIXED_FRAMES, TV_FLAC_16B_MONO_96K_FIXED_FNV1A);

    check_flac_vector("FLAC 16b mono 22.05k wasted8", TV_FLAC_16B_MONO_22K_WASTED8_SI,
                      (uint32_t)sizeof(TV_FLAC_16B_MONO_22K_WASTED8_SI),
                      TV_FLAC_16B_MONO_22K_WASTED8_AUDIO,
                      (uint32_t)sizeof(TV_FLAC_16B_MONO_22K_WASTED8_AUDIO), 22050u, 1u, 16u,
                      TV_FLAC_16B_MONO_22K_WASTED8_FRAMES, TV_FLAC_16B_MONO_22K_WASTED8_FNV1A);
}

static void test_flac_stream_info_and_large_blocks(void) {
    uint8_t si[34];
    struct lossless_flac_stream_info info;

    /* Valid edge rates and depths across RFC 9639 profile */
    static const uint32_t valid_rates[] = {1u, 8000u, 22050u, 44100u, 48000u, 96000u, 192000u,
                                           655350u};
    static const uint8_t valid_bits[] = {4u, 8u, 12u, 16u, 20u, 24u};
    for (size_t r = 0u; r < sizeof(valid_rates) / sizeof(valid_rates[0]); ++r) {
        for (size_t b = 0u; b < sizeof(valid_bits) / sizeof(valid_bits[0]); ++b) {
            make_stream_info(si, 16u, 65535u, valid_rates[r], 2u, valid_bits[b], 65535u);
            CHECK(lossless_flac_parse_stream_info(si, (uint32_t)sizeof(si), &info) ==
                      LOSSLESS_FLAC_OK,
                  "valid STREAMINFO");
            CHECK(info.sample_rate == valid_rates[r], "sample_rate match");
            CHECK(info.bits_per_sample == valid_bits[b], "bits_per_sample match");
            CHECK(info.max_block_size == 65535u, "max_block_size match");
        }
    }

    /* Invalid STREAMINFO rejections */
    CHECK(lossless_flac_parse_stream_info(NULL, 34u, &info) == LOSSLESS_FLAC_NEED_DATA,
          "NULL data");
    CHECK(lossless_flac_parse_stream_info(si, 33u, &info) == LOSSLESS_FLAC_NEED_DATA,
          "truncated STREAMINFO");
    make_stream_info(si, 15u, 4096u, 48000u, 2u, 16u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "min_block_size < 16");
    make_stream_info(si, 4096u, 2048u, 48000u, 2u, 16u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "max_block_size < min_block_size");
    make_stream_info(si, 4096u, 4096u, 0u, 2u, 16u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "zero sample rate");
    make_stream_info(si, 4096u, 4096u, 655351u, 2u, 16u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "sample rate > 655350");
    make_stream_info(si, 4096u, 4096u, 48000u, 3u, 16u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "3 channels unsupported");
    make_stream_info(si, 4096u, 4096u, 48000u, 2u, 3u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "3-bit invalid");
    make_stream_info(si, 4096u, 4096u, 48000u, 2u, 25u, 0u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_UNSUPPORTED,
          "25-bit unsupported");

    /* Hand-built 65,535-sample 24-bit mono CONSTANT FLAC frame (tests >4,608 block size). */
    make_stream_info(si, 65535u, 65535u, 192000u, 1u, 24u, 65535u);
    CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_OK,
          "65535 STREAMINFO");

    /* Header: sync 0xFFF8, bs=7 (16-bit bs-1), sr=12 (8-bit kHz=192), ch=0 (mono), bps=6 (24-bit),
     * frame_num=0, bs-1=0xFFFE (65535), sr_khz=192, crc8.
     * Subframe: CONSTANT (0x00) + 24-bit signed sample -123456 (0xFE1DC0) + crc16. */
    uint8_t frame[16];
    frame[0] = 0xffu;
    frame[1] = 0xf8u;
    frame[2] = 0x7cu; /* bs=7 (16-bit), sr=12 (8-bit kHz) */
    frame[3] = 0x0cu; /* ch=0 (mono), bps=6 (24-bit), res=0 */
    frame[4] = 0x00u; /* frame number 0 */
    frame[5] = 0xffu;
    frame[6] = 0xfeu; /* block_size - 1 = 65534 -> block_size = 65535 */
    frame[7] = 192u;  /* 192 kHz */
    frame[8] = flac_crc8(frame, 8u);
    frame[9] = 0x00u; /* pad=0, type=CONSTANT(0), wasted=0 */
    frame[10] = 0xfeu;
    frame[11] = 0x1du;
    frame[12] = 0xc0u; /* -123456 in 24-bit two's complement */
    uint16_t crc16 = flac_crc16(frame, 13u);
    frame[13] = (uint8_t)(crc16 >> 8u);
    frame[14] = (uint8_t)(crc16 & 0xffu);

    int32_t *plane = (int32_t *)calloc(65535u, sizeof(int32_t));
    CHECK_CLEANUP(plane != NULL, "calloc 65535 plane");

    /* buffer_capacity enforcement: 4608 < 65535 must reject without touching plane */
    for (uint32_t i = 0u; i < 65535u; ++i) {
        plane[i] = 0x5a5a5a5a;
    }
    struct lossless_flac_frame_info frame_info;
    CHECK_CLEANUP(lossless_flac_decode_frame(&info, frame, 15u, plane, NULL, 4608u, &frame_info) ==
              LOSSLESS_FLAC_BUFFER_TOO_SMALL,
          "FLAC buffer_capacity rejection");
    CHECK_CLEANUP(plane[0] == 0x5a5a5a5a && plane[4607] == 0x5a5a5a5a, "FLAC plane untouched on too small");

    /* Full 65,535-sample decode */
    CHECK_CLEANUP(lossless_flac_decode_frame(&info, frame, 15u, plane, NULL, 65535u, &frame_info) ==
              LOSSLESS_FLAC_OK,
          "FLAC 65535-sample decode");
    CHECK_CLEANUP(frame_info.block_size == 65535u && frame_info.sample_rate == 192000u &&
              frame_info.bits_per_sample == 24u && frame_info.bytes_consumed == 15u,
          "FLAC 65535 frame info");
    for (uint32_t i = 0u; i < 65535u; ++i) {
        if (plane[i] != -123456) {
            fprintf(stderr, "FAIL FLAC 65535 sample %u: got %d\n", (unsigned)i, (int)plane[i]);
            g_failures++;
            break;
        }
    }
cleanup:
    free(plane);
}

static void test_flac_recovery_and_malformed(void) {
    struct lossless_flac_stream_info info;
    CHECK(lossless_flac_parse_stream_info(TV_FLAC_16B_STEREO_44K_LPC_SI,
                                          (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_SI),
                                          &info) == LOSSLESS_FLAC_OK,
          "parse SI for recovery");

    /* Prepend garbage + a false sync header with valid CRC-8 before the real frame */
    uint8_t prefix[24];
    memset(prefix, 0x33, sizeof(prefix));
    prefix[8] = 0xffu;
    prefix[9] = 0xf8u;
    prefix[10] = 0x69u;
    prefix[11] = 0x18u;
    prefix[12] = 0x00u;
    prefix[13] = 0x7fu;
    prefix[14] = flac_crc8(prefix + 8u, 6u);

    uint32_t combined_len =
        (uint32_t)(sizeof(prefix) + sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO));
    uint8_t *combined = (uint8_t *)malloc(combined_len);
    CHECK_CLEANUP(combined != NULL, "malloc combined");
    memcpy(combined, prefix, sizeof(prefix));
    memcpy(combined + sizeof(prefix), TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
           sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO));

    int32_t left[256];
    int32_t right[256];
    uint32_t found_offset = 0u;
    struct lossless_flac_frame_header hdr;
    struct lossless_flac_frame_info frame_info;
    struct lossless_flac_budget budget;
    budget.bytes = LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES;
    budget.attempts = LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS;

    /* Too-small capacity returns LOSSLESS_FLAC_BUFFER_TOO_SMALL on direct confirm */
    CHECK_CLEANUP(lossless_flac_confirm_frame(&info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                      (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO), &budget,
                                      left, right, 64u) == LOSSLESS_FLAC_BUFFER_TOO_SMALL,
          "confirm_frame buffer_capacity");

    /* Recovery skips false sync and finds exact real frame at offset sizeof(prefix) */
    budget.bytes = LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES;
    budget.attempts = LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS;
    CHECK_CLEANUP(lossless_flac_find_next_confirmed_frame(&info, combined, combined_len, 0u, 0u, 0u,
                                                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget,
                                                  left, right, 256u, &found_offset,
                                                  &hdr) == LOSSLESS_FLAC_OK,
          "find_next_confirmed_frame");
    CHECK_CLEANUP(found_offset == (uint32_t)sizeof(prefix), "recovered exact offset");
    CHECK_CLEANUP(hdr.block_size == 128u && hdr.starting_sample == 0u, "recovered header valid");

    /* Decode first frame cleanly to find its exact byte length, then flip its CRC-16 */
    CHECK_CLEANUP(lossless_flac_decode_frame(&info, combined + found_offset, combined_len - found_offset,
                                     left, right, 256u, &frame_info) == LOSSLESS_FLAC_OK,
          "decode recovered frame");
    combined[found_offset + frame_info.bytes_consumed - 1u] ^= 0x01u;
    CHECK_CLEANUP(lossless_flac_decode_frame(&info, combined + found_offset, frame_info.bytes_consumed,
                                     left, right, 256u,
                                     &frame_info) == LOSSLESS_FLAC_CRC16_MISMATCH,
          "corrupt CRC-16 rejected");

    /* Missing right plane for stereo must fail cleanly */
    CHECK_CLEANUP(lossless_flac_decode_frame(&info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                     (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO), left, NULL,
                                     256u, &frame_info) == LOSSLESS_FLAC_UNSUPPORTED,
          "NULL right plane for stereo");

cleanup:
    free(combined);
}

static void check_alac_packets(const char *name, const uint8_t *atom, uint32_t atom_len,
                               const uint8_t *const *pkts, const uint32_t *pkt_lens,
                               size_t num_pkts, uint32_t expected_rate, uint8_t expected_ch,
                               uint8_t expected_bits, uint32_t expected_frames,
                               uint64_t expected_fnv1a) {
    struct lossless_alac_config cfg;
    CHECK(lossless_alac_parse_atom(atom, atom_len, &cfg) == LOSSLESS_ALAC_OK, name);
    CHECK(cfg.sample_rate == expected_rate, name);
    CHECK(cfg.channels == expected_ch, name);
    CHECK(cfg.bit_depth == expected_bits, name);

    int32_t *left = (int32_t *)calloc(cfg.frame_length, sizeof(int32_t));
    int32_t *right = (int32_t *)calloc(cfg.frame_length, sizeof(int32_t));
    uint32_t *shift_buf = (uint32_t *)calloc(cfg.frame_length, sizeof(uint32_t));
    CHECK_CLEANUP(left != NULL && right != NULL && shift_buf != NULL, "calloc alac planes");

    uint64_t hash = fnv1a_init();
    uint32_t total = 0u;
    for (size_t i = 0u; i < num_pkts; ++i) {
        uint32_t probed = 0u;
        struct lossless_alac_packet_info pkt_info;
        CHECK_CLEANUP(lossless_alac_packet_samples(&cfg, pkts[i], pkt_lens[i], &probed) ==
                  LOSSLESS_ALAC_OK,
              name);
        CHECK_CLEANUP(lossless_alac_decode_packet(&cfg, pkts[i], pkt_lens[i], left,
                                          cfg.channels == 2u ? right : NULL,
                                          cfg.bit_depth == 24u ? shift_buf : NULL, cfg.frame_length,
                                          &pkt_info) == LOSSLESS_ALAC_OK,
              name);
        CHECK_CLEANUP(pkt_info.samples == probed && pkt_info.channels == expected_ch &&
                  pkt_info.bit_depth == expected_bits,
              name);
        hash = fnv1a_update_planes(hash, left, right, pkt_info.samples, pkt_info.channels);
        total += pkt_info.samples;
    }

    CHECK_CLEANUP(total == expected_frames, name);
    CHECK_CLEANUP(hash == expected_fnv1a, name);

cleanup:
    free(shift_buf);
    free(left);
    free(right);
}

static void test_alac_embedded_vectors(void) {
    {
        const uint8_t *pkts[1] = {TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0};
        const uint32_t lens[1] = {(uint32_t)sizeof(TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0)};
        check_alac_packets("ALAC afconvert 16b stereo 44.1k", TV_ALAC_AFCONVERT_16B_STEREO_44K_ATOM,
                           (uint32_t)sizeof(TV_ALAC_AFCONVERT_16B_STEREO_44K_ATOM), pkts, lens, 1u,
                           44100u, 2u, 16u, TV_ALAC_AFCONVERT_16B_STEREO_44K_FRAMES,
                           TV_ALAC_AFCONVERT_16B_STEREO_44K_FNV1A);
    }
    {
        const uint8_t *pkts[1] = {TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0};
        const uint32_t lens[1] = {(uint32_t)sizeof(TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0)};
        check_alac_packets("ALAC afconvert 24b stereo 96k", TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM,
                           (uint32_t)sizeof(TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM), pkts, lens, 1u,
                           96000u, 2u, 24u, TV_ALAC_AFCONVERT_24B_STEREO_96K_FRAMES,
                           TV_ALAC_AFCONVERT_24B_STEREO_96K_FNV1A);
    }
    {
        const uint8_t *pkts[2] = {TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT0,
                                  TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT1};
        const uint32_t lens[2] = {(uint32_t)sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT0),
                                  (uint32_t)sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT1)};
        check_alac_packets("ALAC afconvert 16b mono 48k silence",
                           TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_ATOM,
                           (uint32_t)sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_ATOM), pkts,
                           lens, 2u, 48000u, 1u, 16u, TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_FRAMES,
                           TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_FNV1A);
    }
    {
        const uint8_t *pkts[1] = {TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0};
        const uint32_t lens[1] = {(uint32_t)sizeof(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0)};
        check_alac_packets("ALAC ffmpeg 16b stereo 48k verbatim",
                           TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_ATOM,
                           (uint32_t)sizeof(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_ATOM), pkts,
                           lens, 1u, 48000u, 2u, 16u, TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_FRAMES,
                           TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_FNV1A);
    }
}

static void test_alac_config_large_packet_and_bounds(void) {
    uint8_t atom[40];
    struct lossless_alac_config cfg;

    static const uint32_t valid_rates[] = {8000u, 22050u, 44100u, 48000u, 96000u, 192000u, 384000u};
    for (size_t i = 0u; i < sizeof(valid_rates) / sizeof(valid_rates[0]); ++i) {
        make_alac_atom(atom, 65535u, 24u, 2u, valid_rates[i]);
        atom[3] = 40u; /* box size must match atom_len */
        atom[36] = 0xdeu;
        atom[37] = 0xadu;
        atom[38] = 0xbeu;
        atom[39] = 0xefu;
        CHECK(lossless_alac_parse_atom(atom, 40u, &cfg) == LOSSLESS_ALAC_OK, "valid ALAC atom");
        CHECK(cfg.sample_rate == valid_rates[i] && cfg.frame_length == 65535u, "ALAC fields");
    }

    /* Invalid atoms */
    CHECK(lossless_alac_parse_atom(NULL, 36u, &cfg) == LOSSLESS_ALAC_INVALID_HEADER, "NULL atom");
    CHECK(lossless_alac_parse_atom(atom, 35u, &cfg) == LOSSLESS_ALAC_INVALID_HEADER, "short atom");
    make_alac_atom(atom, 4096u, 16u, 2u, 0u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_INVALID_HEADER, "rate 0");
    make_alac_atom(atom, 4096u, 16u, 2u, 7999u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_UNSUPPORTED, "rate 7999");
    make_alac_atom(atom, 4096u, 16u, 2u, 384001u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_UNSUPPORTED, "rate 384001");
    make_alac_atom(atom, 4096u, 32u, 2u, 48000u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_UNSUPPORTED, "32-bit");
    make_alac_atom(atom, 4096u, 16u, 3u, 48000u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_UNSUPPORTED, "3 channels");

    /* Hand-built 8,192-sample (> 4,608) 16-bit mono verbatim ALAC packet:
     * 3 bits tag=0 (SCE), 4 bits elem_id=0, 12 bits unused=0, 1 bit has_size=1,
     * 2 bits unused_bytes=0, 1 bit is_uncompressed=1, 32 bits sample_count=8192 -> 55 bits header,
     * followed by 8192 * 16 bits samples, then 3 bits tag=7 (END) = 131,130 bits = 16,392 bytes. */
    make_alac_atom(atom, 8192u, 16u, 1u, 96000u);
    CHECK(lossless_alac_parse_atom(atom, 36u, &cfg) == LOSSLESS_ALAC_OK, "8192 ALAC atom");

    const uint32_t n = 8192u;
    const uint32_t pkt_len = (55u + n * 16u + 3u + 7u) / 8u;
    int32_t *plane = NULL;
    uint8_t *pkt = (uint8_t *)calloc(pkt_len, 1u);
    CHECK_CLEANUP(pkt != NULL, "calloc large ALAC pkt");

    /* Write header bits MSB-first */
    size_t bit_pos = 19u;
    pkt[bit_pos >> 3u] |= (uint8_t)(0x80u >> (bit_pos & 7u)); /* has_size=1 */
    bit_pos += 3u;
    pkt[bit_pos >> 3u] |= (uint8_t)(0x80u >> (bit_pos & 7u)); /* uncompressed=1 */
    bit_pos += 1u;
    for (int b = 31; b >= 0; --b) {
        if ((n >> (unsigned)b) & 1u) {
            pkt[bit_pos >> 3u] |= (uint8_t)(0x80u >> (bit_pos & 7u));
        }
        bit_pos++;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        int16_t s = (int16_t)((int32_t)((i * 37u) % 65535u) - 32767);
        uint16_t u = (uint16_t)s;
        for (int b = 15; b >= 0; --b) {
            if ((u >> (unsigned)b) & 1u) {
                pkt[bit_pos >> 3u] |= (uint8_t)(0x80u >> (bit_pos & 7u));
            }
            bit_pos++;
        }
    }
    /* END tag = 0b111 */
    for (unsigned b = 0u; b < 3u; ++b) {
        pkt[bit_pos >> 3u] |= (uint8_t)(0x80u >> (bit_pos & 7u));
        bit_pos++;
    }

    plane = (int32_t *)calloc(n, sizeof(int32_t));
    CHECK_CLEANUP(plane != NULL, "calloc large ALAC plane");
    for (uint32_t i = 0u; i < n; ++i) {
        plane[i] = 0x3c3c3c3c;
    }

    /* buffer_capacity enforcement: 4096 < 8192 must reject with untouched plane */
    struct lossless_alac_packet_info pkt_info;
    CHECK_CLEANUP(lossless_alac_decode_packet(&cfg, pkt, pkt_len, plane, NULL, NULL, 4096u, &pkt_info) ==
              LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC buffer_capacity rejection");
    CHECK_CLEANUP(plane[0] == 0x3c3c3c3c && plane[4095] == 0x3c3c3c3c, "ALAC plane untouched");

    /* Full 8,192-sample decode */
    uint32_t probed = 0u;
    CHECK_CLEANUP(lossless_alac_packet_samples(&cfg, pkt, pkt_len, &probed) == LOSSLESS_ALAC_OK &&
              probed == n,
          "ALAC 8192 probed samples");
    CHECK_CLEANUP(lossless_alac_decode_packet(&cfg, pkt, pkt_len, plane, NULL, NULL, n, &pkt_info) ==
              LOSSLESS_ALAC_OK,
          "ALAC 8192 decode");
    CHECK_CLEANUP(pkt_info.samples == n && pkt_info.channels == 1u && pkt_info.escape_mode == 1u,
          "ALAC 8192 packet info");
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t want = (int32_t)(int16_t)((int32_t)((i * 37u) % 65535u) - 32767);
        if (plane[i] != want) {
            fprintf(stderr, "FAIL ALAC 8192 sample %u: got %d want %d\n", (unsigned)i,
                    (int)plane[i], (int)want);
            g_failures++;
            break;
        }
    }

    /* Truncation & NULL checks */
    CHECK_CLEANUP(lossless_alac_decode_packet(&cfg, pkt, pkt_len - 2u, plane, NULL, NULL, n, &pkt_info) ==
              LOSSLESS_ALAC_NEED_DATA,
          "truncated ALAC packet rejected");
    CHECK_CLEANUP(lossless_alac_decode_packet(&cfg, pkt, pkt_len, NULL, NULL, NULL, n, &pkt_info) ==
              LOSSLESS_ALAC_UNSUPPORTED,
          "NULL left plane rejected");

cleanup:
    free(plane);
    free(pkt);
}

static void test_p0_regressions(void) {
    /* 1. FLAC Rice2 unary overflow near EOF must keep LOSSLESS_FLAC_CORRUPT (not NEED_DATA). */
    {
        uint8_t si[34];
        struct lossless_flac_stream_info info;
        struct lossless_flac_frame_info frame_info;
        int32_t pcm[16];

        make_stream_info(si, 16u, 64u, 48000u, 1u, 24u, 16u);
        CHECK(lossless_flac_parse_stream_info(si, 34u, &info) == LOSSLESS_FLAC_OK,
              "P0.1 STREAMINFO");

        /* Header: sync 0xFFF8, bs=6 (8-bit bs-1=15 -> 16), sr=10 (48 kHz), ch=0 mono, bps=6 (24b),
         * frame=0, crc8. Subframe: zero=0, FIXED0=8, wasted=0 -> 0x10; method=1 (Rice2, 2b),
         * part_order=0 (4b), param=30 (5b -> 11110b).
         * Bit stream after 0x10: 01 0000 11110 = 11 bits: byte0=0x43 (0100_0011), byte1 top 3=110. */
        uint8_t terminated[11];
        terminated[0] = 0xffu;
        terminated[1] = 0xf8u;
        terminated[2] = 0x6au;
        terminated[3] = 0x0cu;
        terminated[4] = 0x00u;
        terminated[5] = 0x0fu;
        terminated[6] = flac_crc8(terminated, 6u);
        terminated[7] = 0x10u; /* zero=0, type=8 (FIXED0), wasted=0 */
        terminated[8] = 0x43u; /* 01 0000 11 */
        /* Remaining 3 bits of param (110) + 4 zeros + stop bit 1 = 110_0000_1 = 0xc1;
         * byte 10 has only 8 bits (< 30 remainder bits) before EOF. */
        terminated[9] = 0xc1u;
        terminated[10] = 0x00u;

        CHECK(lossless_flac_decode_frame(&info, terminated, (uint32_t)sizeof(terminated), pcm, NULL,
                                         16u, &frame_info) == LOSSLESS_FLAC_CORRUPT,
              "P0.1 Rice2 terminated unary overflow near EOF keeps CORRUPT");

        /* Unterminated: 3 bits of param (110) + 5 zeros in byte 9 + 8 zeros in byte 10 (13 zeros > 3). */
        uint8_t unterminated[11];
        memcpy(unterminated, terminated, sizeof(unterminated));
        unterminated[9] = 0xc0u; /* 110_00000 */
        unterminated[10] = 0x00u;

        CHECK(lossless_flac_decode_frame(&info, unterminated, (uint32_t)sizeof(unterminated), pcm,
                                         NULL, 16u, &frame_info) == LOSSLESS_FLAC_CORRUPT,
              "P0.1 Rice2 unterminated unary overflow at EOF keeps CORRUPT");
    }

    /* 2. Truncated 65,535-sample FLAC (CONSTANT/VERBATIM/ESCAPE) and ALAC (verbatim/shifted)
     * return NEED_DATA without clobbering the tail sentinel at index 65534. */
    {
        const int32_t pcm_sentinel = 0x5a5a5a5a;
        const uint32_t shift_sentinel = 0x77777777u;
        int32_t *pcm = (int32_t *)malloc(65535u * sizeof(int32_t));
        uint32_t *shift_buf = (uint32_t *)malloc(65535u * sizeof(uint32_t));
        CHECK_CLEANUP(pcm != NULL && shift_buf != NULL, "P0.2 malloc");

        uint8_t si[34];
        struct lossless_flac_stream_info flac_info;
        struct lossless_flac_frame_info frame_info;
        make_stream_info(si, 65535u, 65535u, 48000u, 1u, 16u, 65535u);
        CHECK_CLEANUP(lossless_flac_parse_stream_info(si, 34u, &flac_info) == LOSSLESS_FLAC_OK,
                      "P0.2 FLAC STREAMINFO");

        /* Shared 8-byte header for 65,535-sample 16-bit mono 48 kHz fixed frame 0. */
        uint8_t hdr[8];
        hdr[0] = 0xffu;
        hdr[1] = 0xf8u;
        hdr[2] = 0x7au; /* bs=7 (16-bit), sr=10 (48 kHz) */
        hdr[3] = 0x08u; /* mono, 16-bit */
        hdr[4] = 0x00u;
        hdr[5] = 0xffu;
        hdr[6] = 0xfeu; /* 65535 - 1 */
        hdr[7] = flac_crc8(hdr, 7u);

        /* 2a. Truncated FLAC CONSTANT (only 1 byte of the 2-byte constant value). */
        uint8_t flac_const[10];
        memcpy(flac_const, hdr, 8u);
        flac_const[8] = 0x00u; /* CONSTANT, wasted=0 */
        flac_const[9] = 0x12u;
        pcm[0] = pcm_sentinel;
        pcm[65534] = pcm_sentinel;
        CHECK_CLEANUP(lossless_flac_decode_frame(&flac_info, flac_const,
                                                 (uint32_t)sizeof(flac_const), pcm, NULL, 65535u,
                                                 &frame_info) == LOSSLESS_FLAC_NEED_DATA,
                      "P0.2 FLAC CONSTANT truncated");
        CHECK_CLEANUP(pcm[0] == pcm_sentinel && pcm[65534] == pcm_sentinel,
                      "P0.2 FLAC CONSTANT sentinel preserved");

        /* 2b. Truncated FLAC VERBATIM (only 2 samples present). */
        uint8_t flac_verb[13];
        memcpy(flac_verb, hdr, 8u);
        flac_verb[8] = 0x02u; /* VERBATIM, wasted=0 */
        flac_verb[9] = 0x00u;
        flac_verb[10] = 0x01u;
        flac_verb[11] = 0x00u;
        flac_verb[12] = 0x02u;
        pcm[0] = pcm_sentinel;
        pcm[65534] = pcm_sentinel;
        CHECK_CLEANUP(lossless_flac_decode_frame(&flac_info, flac_verb,
                                                 (uint32_t)sizeof(flac_verb), pcm, NULL, 65535u,
                                                 &frame_info) == LOSSLESS_FLAC_NEED_DATA,
                      "P0.2 FLAC VERBATIM truncated");
        CHECK_CLEANUP(pcm[0] == 1 && pcm[65534] == pcm_sentinel,
                      "P0.2 FLAC VERBATIM entered loop and preserved tail sentinel");

        /* 2c. Truncated FLAC ESCAPE before raw_bits completes (wasted=2 puts escape at bit 20,
         * leaving only 4 bits < 5 before EOF so raw_bits hits NEED_DATA without zero-filling). */
        uint8_t flac_esc_hdr[11];
        memcpy(flac_esc_hdr, hdr, 8u);
        flac_esc_hdr[8] = 0x11u; /* zero=0, FIXED0=8, has_wasted=1 */
        flac_esc_hdr[9] = 0x40u; /* wasted=2 (01), Rice (00), part_order=0 (0000) */
        flac_esc_hdr[10] = 0xf0u; /* escape (1111) + 4 trailing bits (< 5 for raw_bits) */
        pcm[0] = pcm_sentinel;
        pcm[65534] = pcm_sentinel;
        CHECK_CLEANUP(lossless_flac_decode_frame(&flac_info, flac_esc_hdr,
                                                 (uint32_t)sizeof(flac_esc_hdr), pcm, NULL, 65535u,
                                                 &frame_info) == LOSSLESS_FLAC_NEED_DATA,
                      "P0.2 FLAC ESCAPE truncated raw_bits");
        CHECK_CLEANUP(pcm[0] == pcm_sentinel && pcm[65534] == pcm_sentinel,
                      "P0.2 FLAC ESCAPE raw_bits sentinel preserved");

        /* 2d. Truncated FLAC ESCAPE body (raw_bits=16, only 1 residual present). */
        uint8_t flac_esc_body[13];
        memcpy(flac_esc_body, hdr, 8u);
        flac_esc_body[8] = 0x10u; /* FIXED0, wasted=0 */
        flac_esc_body[9] = 0x03u; /* Rice (00), part_order=0 (0000), escape hi 2b (11) */
        flac_esc_body[10] = 0xe0u; /* escape lo 2b (11), raw_bits=16 (10000), 1 bit */
        flac_esc_body[11] = 0x00u;
        flac_esc_body[12] = 0x02u; /* residual 0 = 1 */
        pcm[0] = pcm_sentinel;
        pcm[65534] = pcm_sentinel;
        CHECK_CLEANUP(lossless_flac_decode_frame(&flac_info, flac_esc_body,
                                                 (uint32_t)sizeof(flac_esc_body), pcm, NULL, 65535u,
                                                 &frame_info) == LOSSLESS_FLAC_NEED_DATA,
                      "P0.2 FLAC ESCAPE truncated body");
        CHECK_CLEANUP(pcm[0] == 1 && pcm[65534] == pcm_sentinel,
                      "P0.2 FLAC ESCAPE body entered loop and preserved tail sentinel");

        /* 2e. Truncated 65,535-sample ALAC verbatim packet. */
        uint8_t atom[36];
        struct lossless_alac_config alac_cfg;
        struct lossless_alac_packet_info pkt_info;
        make_alac_atom(atom, 65535u, 16u, 1u, 48000u);
        CHECK_CLEANUP(lossless_alac_parse_atom(atom, 36u, &alac_cfg) == LOSSLESS_ALAC_OK,
                      "P0.2 ALAC 16b 65535 atom");
        /* 23-bit header: tag=0(3), inst=0(4), unused=0(12), has_size=0(1), shifted=0(2), escape=1(1)
         * -> bytes 0x00, 0x00, 0x02, then 2 sample bytes (bit 23..38 = sample 0). */
        uint8_t alac_verb[5] = {0x00u, 0x00u, 0x02u, 0x12u, 0x34u};
        pcm[0] = pcm_sentinel;
        pcm[65534] = pcm_sentinel;
        CHECK_CLEANUP(lossless_alac_decode_packet(&alac_cfg, alac_verb,
                                                  (uint32_t)sizeof(alac_verb), pcm, NULL, NULL,
                                                  65535u, &pkt_info) == LOSSLESS_ALAC_NEED_DATA,
                      "P0.2 ALAC verbatim truncated");
        CHECK_CLEANUP(pcm[0] != pcm_sentinel && pcm[65534] == pcm_sentinel,
                      "P0.2 ALAC verbatim entered loop and preserved tail sentinel");

        /* 2f. Truncated 65,535-sample 24-bit ALAC shifted packet (bytes_shifted=1). */
        make_alac_atom(atom, 65535u, 24u, 1u, 96000u);
        CHECK_CLEANUP(lossless_alac_parse_atom(atom, 36u, &alac_cfg) == LOSSLESS_ALAC_OK,
                      "P0.2 ALAC 24b 65535 atom");
        /* 23b header (bytes_shifted=1 at bit 21 -> 0x04) + 16b mix(0) + 16b pred(mode=0, den=0,
         * pb_factor=4 at bit 47 -> byte 5 = 0x01, num_coefs=0) = 55 bits, plus 1 shifted byte
         * (bits 55..62 = 0xaa -> byte 6 bit 7 = 1, byte 7 = 0x54) -> 8 bytes total. */
        uint8_t alac_shift[8] = {0x00u, 0x00u, 0x04u, 0x00u, 0x00u, 0x01u, 0x01u, 0x54u};
        pcm[65534] = pcm_sentinel;
        shift_buf[0] = shift_sentinel;
        shift_buf[65534] = shift_sentinel;
        CHECK_CLEANUP(lossless_alac_decode_packet(&alac_cfg, alac_shift,
                                                  (uint32_t)sizeof(alac_shift), pcm, NULL,
                                                  shift_buf, 65535u,
                                                  &pkt_info) == LOSSLESS_ALAC_NEED_DATA,
                      "P0.2 ALAC shifted truncated");
        CHECK_CLEANUP(shift_buf[0] == 0xaau && shift_buf[65534] == shift_sentinel &&
                          pcm[65534] == pcm_sentinel,
                      "P0.2 ALAC shifted entered loop and preserved tail sentinel");

    cleanup:
        free(shift_buf);
        free(pcm);
    }

    /* 3. Stereo confirm_frame / find_next_confirmed_frame with invalid args leave budget untouched. */
    {
        struct lossless_flac_stream_info info;
        int32_t left[256];
        int32_t right[256];
        uint32_t off = 0u;
        struct lossless_flac_frame_header hdr;
        struct lossless_flac_budget budget;

        CHECK(lossless_flac_parse_stream_info(TV_FLAC_16B_STEREO_44K_LPC_SI,
                                              (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_SI),
                                              &info) == LOSSLESS_FLAC_OK,
              "P0.3 parse stereo SI");

        budget.bytes = 4096u;
        budget.attempts = 5u;
        CHECK(lossless_flac_confirm_frame(&info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                          (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO),
                                          &budget, left, NULL, 256u) == LOSSLESS_FLAC_UNSUPPORTED,
              "P0.3 confirm_frame NULL right plane");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 confirm_frame budget untouched on NULL right");

        CHECK(lossless_flac_confirm_frame(NULL, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                          (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO),
                                          &budget, left, right, 256u) == LOSSLESS_FLAC_UNSUPPORTED,
              "P0.3 confirm_frame NULL info");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 confirm_frame budget untouched on NULL info");

        CHECK(lossless_flac_confirm_frame(&info, NULL, 64u, &budget, left, right, 256u) ==
                  LOSSLESS_FLAC_UNSUPPORTED,
              "P0.3 confirm_frame NULL bytes");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 confirm_frame budget untouched on NULL bytes");

        CHECK(lossless_flac_confirm_frame(&info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                                          (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO),
                                          &budget, NULL, right, 256u) == LOSSLESS_FLAC_UNSUPPORTED,
              "P0.3 confirm_frame NULL left plane");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 confirm_frame budget untouched on NULL left");

        CHECK(lossless_flac_find_next_confirmed_frame(
                  &info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                  (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO), 0u, 0u, UINT64_MAX,
                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget, left, NULL, 256u, &off,
                  &hdr) == LOSSLESS_FLAC_NEED_DATA,
              "P0.3 find_next_confirmed_frame NULL right plane");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 find_next_confirmed_frame budget untouched on NULL right");

        CHECK(lossless_flac_find_next_confirmed_frame(
                  NULL, TV_FLAC_16B_STEREO_44K_LPC_AUDIO,
                  (uint32_t)sizeof(TV_FLAC_16B_STEREO_44K_LPC_AUDIO), 0u, 0u, UINT64_MAX,
                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget, left, right, 256u, &off,
                  &hdr) == LOSSLESS_FLAC_NEED_DATA,
              "P0.3 find_next_confirmed_frame NULL info");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 find_next_confirmed_frame budget untouched on NULL info");

        CHECK(lossless_flac_find_next_confirmed_frame(
                  &info, NULL, 64u, 0u, 0u, UINT64_MAX, LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY,
                  &budget, left, right, 256u, &off, &hdr) == LOSSLESS_FLAC_NEED_DATA,
              "P0.3 find_next_confirmed_frame NULL bytes");
        CHECK(budget.bytes == 4096u && budget.attempts == 5u,
              "P0.3 find_next_confirmed_frame budget untouched on NULL bytes");
    }
}

static void test_c_api_null_and_limit_checks(void) {
    struct lossless_flac_stream_info flac_info;
    struct lossless_flac_frame_header flac_hdr;
    struct lossless_flac_frame_info flac_frame;
    struct lossless_flac_budget budget = {4096u, 4u};
    int32_t left[256];
    int32_t right[256];
    uint32_t off = 0u;

    CHECK(lossless_flac_parse_stream_info(TV_FLAC_16B_STEREO_44K_LPC_SI, 34u, NULL) ==
              LOSSLESS_FLAC_NEED_DATA,
          "FLAC parse_stream_info NULL out");
    CHECK(lossless_flac_parse_stream_info(TV_FLAC_16B_STEREO_44K_LPC_SI, 34u, &flac_info) ==
              LOSSLESS_FLAC_OK,
          "FLAC parse_stream_info ok");

    CHECK(lossless_flac_parse_frame_header(NULL, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                           &flac_hdr) == LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC parse_frame_header NULL info");
    CHECK(lossless_flac_parse_frame_header(&flac_info, NULL, 16u, &flac_hdr) ==
              LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC parse_frame_header NULL bytes");
    CHECK(lossless_flac_parse_frame_header(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                           NULL) == LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC parse_frame_header NULL out");

    CHECK(lossless_flac_decode_frame(NULL, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, left, right,
                                     256u, &flac_frame) == LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC decode_frame NULL info");
    CHECK(lossless_flac_decode_frame(&flac_info, NULL, 16u, left, right, 256u, &flac_frame) ==
              LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC decode_frame NULL bytes");
    CHECK(lossless_flac_decode_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, NULL, right,
                                     256u, &flac_frame) == LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC decode_frame NULL ch0");
    CHECK(lossless_flac_decode_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, left, right,
                                     256u, NULL) == LOSSLESS_FLAC_UNSUPPORTED,
          "FLAC decode_frame NULL out_info");

    CHECK(lossless_flac_find_next_header(NULL, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, 0u, 16u, 0u,
                                         UINT64_MAX, LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &off,
                                         &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_header NULL info");
    CHECK(lossless_flac_find_next_header(&flac_info, NULL, 16u, 0u, 16u, 0u, UINT64_MAX,
                                         LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &off,
                                         &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_header NULL bytes");
    CHECK(lossless_flac_find_next_header(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, 0u, 16u,
                                         0u, UINT64_MAX, LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, NULL,
                                         &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_header NULL offset_out");
    CHECK(lossless_flac_find_next_header(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, 0u, 16u,
                                         0u, UINT64_MAX, LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &off,
                                         NULL) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_header NULL header_out");

    CHECK(lossless_flac_confirm_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u, NULL, left,
                                      right, 256u) == LOSSLESS_FLAC_BUDGET_SPENT,
          "FLAC confirm_frame NULL budget");
    CHECK(lossless_flac_find_next_confirmed_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                                  0u, 0u, UINT64_MAX,
                                                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, NULL, left,
                                                  right, 256u, &off,
                                                  &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_confirmed_frame NULL budget");
    CHECK(lossless_flac_find_next_confirmed_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                                  0u, 0u, UINT64_MAX,
                                                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget,
                                                  left, right, 0u, &off,
                                                  &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_confirmed_frame zero capacity");
    CHECK(lossless_flac_find_next_confirmed_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                                  0u, 0u, UINT64_MAX,
                                                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget,
                                                  left, right, 256u, NULL,
                                                  &flac_hdr) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_confirmed_frame NULL offset_out");
    CHECK(lossless_flac_find_next_confirmed_frame(&flac_info, TV_FLAC_16B_STEREO_44K_LPC_AUDIO, 16u,
                                                  0u, 0u, UINT64_MAX,
                                                  LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY, &budget,
                                                  left, right, 256u, &off,
                                                  NULL) == LOSSLESS_FLAC_NEED_DATA,
          "FLAC find_next_confirmed_frame NULL header_out");

    struct lossless_alac_config alac_cfg;
    struct lossless_alac_packet_info alac_info;
    uint32_t samples = 0u;
    uint8_t dummy = 0u;
    uint32_t shift_buf[256];

    CHECK(lossless_alac_parse_atom(TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM, 36u, NULL) ==
              LOSSLESS_ALAC_INVALID_HEADER,
          "ALAC parse_atom NULL out");
    CHECK(lossless_alac_parse_atom(TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM, 36u, &alac_cfg) ==
              LOSSLESS_ALAC_OK,
          "ALAC parse_atom 24b stereo ok");

    CHECK(lossless_alac_packet_samples(NULL, &dummy, 1u, &samples) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC packet_samples NULL cfg");
    CHECK(lossless_alac_packet_samples(&alac_cfg, NULL, 1u, &samples) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC packet_samples NULL payload");
    CHECK(lossless_alac_packet_samples(&alac_cfg, &dummy, 1u, NULL) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC packet_samples NULL out");
    CHECK(lossless_alac_packet_samples(&alac_cfg, &dummy, LOSSLESS_ALAC_MAX_PACKET_BYTES + 1u,
                                       &samples) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC packet_samples exceeds MAX_PACKET_BYTES");

    CHECK(lossless_alac_decode_packet(NULL, &dummy, 1u, left, right, shift_buf, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL cfg");
    CHECK(lossless_alac_decode_packet(&alac_cfg, NULL, 1u, left, right, shift_buf, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL payload");
    CHECK(lossless_alac_decode_packet(&alac_cfg, &dummy, 1u, NULL, right, shift_buf, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL ch0");
    CHECK(lossless_alac_decode_packet(&alac_cfg, &dummy, 1u, left, NULL, shift_buf, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL ch1 for stereo");
    CHECK(lossless_alac_decode_packet(&alac_cfg, &dummy, 1u, left, right, NULL, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL shift_buf for 24-bit");
    CHECK(lossless_alac_decode_packet(&alac_cfg, &dummy, 1u, left, right, shift_buf, 4096u, NULL) ==
              LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet NULL out_info");
    CHECK(lossless_alac_decode_packet(&alac_cfg, &dummy, LOSSLESS_ALAC_MAX_PACKET_BYTES + 1u, left,
                                      right, shift_buf, 4096u,
                                      &alac_info) == LOSSLESS_ALAC_UNSUPPORTED,
          "ALAC decode_packet exceeds MAX_PACKET_BYTES");
}

int main(void) {
    test_flac_embedded_vectors();
    test_flac_stream_info_and_large_blocks();
    test_flac_recovery_and_malformed();
    test_alac_embedded_vectors();
    test_alac_config_large_packet_and_bounds();
    test_p0_regressions();
    test_c_api_null_and_limit_checks();

    if (g_failures != 0) {
        fprintf(stderr, "C API tests FAILED (%d failure(s))\n", g_failures);
        return 1;
    }

    printf("All C11 API tests passed.\n");

    return 0;
}
