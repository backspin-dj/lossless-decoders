/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 *
 * ASan + UBSan fuzz harness for lossless_alac.
 *
 * Build with libFuzzer:
 *   clang -O2 -g -std=c11 -fsanitize=fuzzer,address,undefined -Iinclude -Isrc tests/fuzz/fuzz_alac.c src/lossless_alac.c
 *
 * Build standalone mutational fuzzer:
 *   clang -O2 -g -std=c11 -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined \
 *         -fno-omit-frame-pointer -DFUZZ_STANDALONE -Iinclude -Isrc -Itests/fixtures tests/fuzz/fuzz_alac.c src/lossless_alac.c
 */

#define FUZZ_CODEC "ALAC"

#include "fuzz_common.h"
#include "lossless_alac.h"

static void check_config_invariants(const struct lossless_alac_config *cfg) {
    if (cfg->frame_length == 0u || cfg->frame_length > LOSSLESS_ALAC_MAX_FRAME_LENGTH ||
        cfg->sample_rate < LOSSLESS_ALAC_MIN_SAMPLE_RATE ||
        cfg->sample_rate > LOSSLESS_ALAC_MAX_SAMPLE_RATE ||
        (cfg->bit_depth != 16u && cfg->bit_depth != 24u) ||
        (cfg->channels != 1u && cfg->channels != 2u) || cfg->kb > 31u) {
        fuzz_abort("parsed ALAC config out of documented bounds");
    }
}

static void make_preset_config(uint8_t idx, struct lossless_alac_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->max_run = 255u;
    cfg->pb = 40u;
    cfg->mb = 10u;
    cfg->kb = 14u;
    switch (idx % 6u) {
    case 0u: /* 16-bit stereo 44.1 kHz, 4096 */
        cfg->frame_length = 4096u;
        cfg->sample_rate = 44100u;
        cfg->bit_depth = 16u;
        cfg->channels = 2u;
        break;
    case 1u: /* 24-bit stereo 96 kHz, 4096 */
        cfg->frame_length = 4096u;
        cfg->sample_rate = 96000u;
        cfg->bit_depth = 24u;
        cfg->channels = 2u;
        break;
    case 2u: /* 16-bit mono 48 kHz, 4096 */
        cfg->frame_length = 4096u;
        cfg->sample_rate = 48000u;
        cfg->bit_depth = 16u;
        cfg->channels = 1u;
        break;
    case 3u: /* 24-bit mono 192 kHz, 512 */
        cfg->frame_length = 512u;
        cfg->sample_rate = 192000u;
        cfg->bit_depth = 24u;
        cfg->channels = 1u;
        break;
    case 4u: /* 16-bit stereo 8 kHz, kb=0 (verbatim only) */
        cfg->frame_length = 256u;
        cfg->sample_rate = 8000u;
        cfg->bit_depth = 16u;
        cfg->channels = 2u;
        cfg->kb = 0u;
        break;
    default: /* 24-bit stereo 384 kHz, 8192 */
        cfg->frame_length = 8192u;
        cfg->sample_rate = 384000u;
        cfg->bit_depth = 24u;
        cfg->channels = 2u;
        break;
    }
}

static void exercise_alac(const struct lossless_alac_config *cfg, const uint8_t *payload,
                          uint32_t payload_len, uint8_t mode_selector) {
    uint32_t probed = 0u;
    uint32_t probe_st = lossless_alac_packet_samples(cfg, payload, payload_len, &probed);
    if (probe_st == LOSSLESS_ALAC_OK) {
        if (probed == 0u || probed > cfg->frame_length) {
            fuzz_abort("packet_samples returned out-of-range sample count");
        }
    }

    /* Cap allocation when frame_length is huge on arbitrary parsed atoms; occasionally
     * pass a smaller capacity than cfg->frame_length to verify zero-write refusal. */
    uint32_t cap = cfg->frame_length;
    int test_too_small = 0;
    if (cap > 8192u && probe_st != LOSSLESS_ALAC_OK) {
        cap = 256u;
        test_too_small = 1;
    } else if ((mode_selector & 0x0fu) == 0x0fu && cap > 16u) {
        cap = cap - 1u;
        test_too_small = 1;
    }

    int32_t *ch0 = (int32_t *)malloc((size_t)cap * sizeof(int32_t));
    int32_t *ch1 = cfg->channels == 2u ? (int32_t *)malloc((size_t)cap * sizeof(int32_t)) : NULL;
    uint32_t *shift_buf =
        cfg->bit_depth == 24u ? (uint32_t *)malloc((size_t)cap * sizeof(uint32_t)) : NULL;
    if (ch0 == NULL || (cfg->channels == 2u && ch1 == NULL) ||
        (cfg->bit_depth == 24u && shift_buf == NULL)) {
        free(ch0);
        free(ch1);
        free(shift_buf);
        return;
    }

    if (test_too_small || probe_st != LOSSLESS_ALAC_OK) {
        memset(ch0, 0x3c, (size_t)cap * sizeof(int32_t));
        if (ch1 != NULL) {
            memset(ch1, 0x3c, (size_t)cap * sizeof(int32_t));
        }
    }

    struct lossless_alac_packet_info info;
    uint32_t dec_st = lossless_alac_decode_packet(cfg, payload, payload_len, ch0, ch1, shift_buf,
                                                  cap, &info);
    if (test_too_small) {
        if (dec_st != LOSSLESS_ALAC_UNSUPPORTED) {
            fuzz_abort("capacity < frame_length did not return LOSSLESS_ALAC_UNSUPPORTED");
        }
        for (uint32_t i = 0u; i < cap; ++i) {
            if (ch0[i] != 0x3c3c3c3c || (ch1 != NULL && ch1[i] != 0x3c3c3c3c)) {
                fuzz_abort("plane modified despite buffer_capacity < frame_length");
            }
        }
    } else if (probe_st != LOSSLESS_ALAC_OK) {
        if (dec_st != probe_st) {
            fuzz_abort("decode_packet disagreed with packet_samples failure");
        }
        for (uint32_t i = 0u; i < cap; ++i) {
            if (ch0[i] != 0x3c3c3c3c || (ch1 != NULL && ch1[i] != 0x3c3c3c3c)) {
                fuzz_abort("plane modified despite packet_samples failure");
            }
        }
    } else if (dec_st == LOSSLESS_ALAC_OK) {
        if (info.samples == 0u || info.samples > cfg->frame_length || info.samples > cap ||
            info.bytes_consumed == 0u || info.bytes_consumed > payload_len ||
            info.channels != cfg->channels || info.bit_depth != cfg->bit_depth) {
            fuzz_abort("decoded ALAC packet_info out of bounds");
        }
        if (probed != info.samples) {
            fuzz_abort("packet_samples disagreed with decode_packet");
        }
        check_decoded_samples(ch0, info.samples, info.bit_depth);
        if (ch1 != NULL) {
            check_decoded_samples(ch1, info.samples, info.bit_depth);
        }
    }

    free(ch0);
    free(ch1);
    free(shift_buf);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > LOSSLESS_ALAC_MAX_PACKET_BYTES + 64u) {
        size = LOSSLESS_ALAC_MAX_PACKET_BYTES + 64u;
    }

    /* 1. Always fuzz the atom parser directly: on short input as the whole buffer, otherwise as the
     * 36-byte atom and as the 40-byte atom (4 trailing bytes), each followed by packet bytes. */
    static const uint32_t atom_lens[] = {36u, 40u};
    for (size_t i = 0u; i < sizeof(atom_lens) / sizeof(atom_lens[0]); ++i) {
        if (i > 0u && size < atom_lens[i]) {
            break;
        }
        uint32_t atom_len = size < atom_lens[i] ? (uint32_t)size : atom_lens[i];
        struct lossless_alac_config parsed_cfg;
        if (lossless_alac_parse_atom(data, atom_len, &parsed_cfg) != LOSSLESS_ALAC_OK) {
            continue;
        }
        check_config_invariants(&parsed_cfg);
        if (size > atom_len) {
            exercise_alac(&parsed_cfg, data + atom_len, (uint32_t)(size - atom_len), data[0]);
        }
    }

    /* 2. Also fuzz with guaranteed-valid preset configs so mutations hit Golomb/LPC/mixing */
    if (size >= 2u) {
        struct lossless_alac_config preset;
        make_preset_config(data[0], &preset);
        exercise_alac(&preset, data + 1u, (uint32_t)(size - 1u), data[0]);
    }
    return 0;
}

#ifdef FUZZ_STANDALONE
#define LOSSLESS_TEST_VECTORS_NO_FLAC
#include "test_vectors.h"

/* Preset 2 (16-bit mono) followed by a packet whose elements are bit-packed back to back, in order:
 *   FIL  tag 110, count 0001, 1 filler byte 0xaa
 *   DSE  tag 100, instance 0000, align 0, count 00000001, 1 data byte 0x55
 *   SCE  tag 000, instance 0000, unused 12 zero bits, has_size 1, shifted 00, escape 1, 32-bit count 2,
 *        then two 16-bit verbatim samples 0x1234 and 0xedcc
 *   END  tag 111, padded with zero bits
 * so `lossless_alac_find_audio` walks FIL and DSE to reach the audio element. */
static struct seed_buf make_edge_element_seed(void) {
    static const uint8_t packet[] = {
        0xc3u, 0x55u, 0x00u, 0x02u, 0xaau, 0x00u, 0x00u, 0x24u, 0x00u,
        0x00u, 0x00u, 0x08u, 0x48u, 0xd3u, 0xb7u, 0x33u, 0x80u,
    };
    return make_prefix_seed(2u, packet, sizeof(packet));
}

/* Preset 1 (24-bit stereo 96 kHz): 2-sample 24-bit verbatim packet with nonzero bytes_shifted. */
static struct seed_buf make_verbatim_24bit_seed(void) {
    static const uint8_t packet[] = {
        0x20u, 0x00u, 0x16u, 0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u,
        0xffu, 0xffu, 0xfeu, 0x24u, 0x68u, 0xadu, 0xfdu, 0xb9u, 0x75u, 0xc0u,
    };
    return make_prefix_seed(1u, packet, sizeof(packet));
}

/* Preset 2 (16-bit mono 48 kHz): mode 15 dual-pass with 31-coef running sum and zero-run. */
static struct seed_buf make_mode15_running_sum_seed(void) {
    static const uint8_t packet[] = {
        0x00u, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x08u, 0x00u, 0x01u, 0xf3u, 0x3eu, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x27u,
    };
    return make_prefix_seed(2u, packet, sizeof(packet));
}

/* Preset 1 (24-bit stereo 96 kHz): 2-byte shifted low bits, negative mix_res (-3), mix_bits=2. */
static struct seed_buf make_shifted_neg_mix_seed(void) {
    static const uint8_t packet[] = {
        0x20u, 0x00u, 0x18u, 0x00u, 0x00u, 0x00u, 0x04u, 0x05u, 0xfau, 0x01u, 0x00u, 0x01u,
        0x00u, 0x24u, 0x68u, 0xacu, 0xf1u, 0x35u, 0x79u, 0xbdu, 0xe0u, 0x10u, 0x5cu,
    };
    return make_prefix_seed(1u, packet, sizeof(packet));
}

int main(int argc, char **argv) {
    struct seed_buf seeds[12];
    seeds[0] = make_concat_seed(TV_ALAC_AFCONVERT_16B_STEREO_44K_ATOM,
                                sizeof(TV_ALAC_AFCONVERT_16B_STEREO_44K_ATOM),
                                TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0,
                                sizeof(TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0));
    seeds[1] = make_concat_seed(TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM,
                                sizeof(TV_ALAC_AFCONVERT_24B_STEREO_96K_ATOM),
                                TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0,
                                sizeof(TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0));
    seeds[2] = make_concat_seed(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_ATOM,
                                sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_ATOM),
                                TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT0,
                                sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT0));
    seeds[3] = make_concat_seed(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_ATOM,
                                sizeof(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_ATOM),
                                TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0,
                                sizeof(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0));
    seeds[4] = make_prefix_seed(0u, TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0,
                                sizeof(TV_ALAC_AFCONVERT_16B_STEREO_44K_PKT0));
    seeds[5] = make_prefix_seed(1u, TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0,
                                sizeof(TV_ALAC_AFCONVERT_24B_STEREO_96K_PKT0));
    seeds[6] = make_prefix_seed(2u, TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT1,
                                sizeof(TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE_PKT1));
    seeds[7] = make_prefix_seed(4u, TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0,
                                sizeof(TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM_PKT0));
    seeds[8] = make_edge_element_seed();
    seeds[9] = make_verbatim_24bit_seed();
    seeds[10] = make_mode15_running_sum_seed();
    seeds[11] = make_shifted_neg_mix_seed();

    static const uint8_t interesting[] = {0x00u, 0x01u, 0x0fu, 0x1fu, 0x20u, 0x7fu, 0x80u, 0xffu};
    const struct fuzz_driver driver = {
        UINT64_C(0xa5a5a5a55a5a5a5b), 2048u, interesting, sizeof(interesting), NULL,
    };
    return fuzz_main(&driver, seeds, sizeof(seeds) / sizeof(seeds[0]), argc, argv);
}
#endif
