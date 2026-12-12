/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 *
 * Minimal zero-allocation C11 example: decodes a 16-sample 16-bit stereo 44.1 kHz
 * FLAC frame (ffmpeg-encoded) and ALAC packet (Apple afconvert-encoded) of the same
 * audio into caller-owned buffers and verifies bit-identical PCM output.
 */

#include <stdint.h>
#include <stdio.h>

#include "lossless_alac.h"
#include "lossless_flac.h"

/* 34-byte FLAC STREAMINFO + 68-byte FLAC frame (16 stereo 16-bit samples at 44.1 kHz). */
static const uint8_t DEMO_FLAC_STREAMINFO[34] = {
    0x00u, 0x10u, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x5au, 0x0au, 0xc4u,
    0x42u, 0xf0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
};
static const uint8_t DEMO_FLAC_FRAME[68] = {
    0xffu, 0xf8u, 0x69u, 0x18u, 0x00u, 0x0fu, 0x92u, 0x03u, 0x3cu, 0x18u, 0xe4u, 0xafu,
    0x44u, 0xbbu, 0x1fu, 0xe0u, 0xcfu, 0x44u, 0xfcu, 0x1bu, 0xf0u, 0x60u, 0x00u, 0x03u,
    0xe8u, 0x3eu, 0x82u, 0xeeu, 0x1fu, 0x41u, 0x38u, 0x8bu, 0xb8u, 0x6du, 0x60u, 0x71u,
    0x77u, 0x02u, 0x90u, 0x44u, 0x65u, 0x07u, 0x53u, 0x0bu, 0xb8u, 0x11u, 0x94u, 0x17u,
    0x70u, 0x17u, 0x70u, 0x00u, 0x1fu, 0xa2u, 0x7eu, 0x89u, 0x7bu, 0x9bu, 0xf4u, 0x49u,
    0xe2u, 0xb7u, 0xb9u, 0xb7u, 0x5bu, 0xf0u, 0x26u, 0x3bu,
};

/* 36-byte MP4/M4A alac atom (frame_length=4096) + 72-byte ALAC packet of the same 16 samples. */
static const uint8_t DEMO_ALAC_ATOM[36] = {
    0x00u, 0x00u, 0x00u, 0x24u, 0x61u, 0x6cu, 0x61u, 0x63u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x10u, 0x00u, 0x00u, 0x10u, 0x28u, 0x0au, 0x0eu, 0x02u, 0x00u, 0xffu,
    0x00u, 0x00u, 0x00u, 0x48u, 0x00u, 0x00u, 0x18u, 0x39u, 0x00u, 0x00u, 0xacu, 0x44u,
};
static const uint8_t DEMO_ALAC_PACKET[72] = {
    0x20u, 0x00u, 0x12u, 0x00u, 0x00u, 0x00u, 0x21u, 0xc1u, 0x80u, 0x2eu, 0xe1u, 0xc9u,
    0x50u, 0x29u, 0x05u, 0xd1u, 0x20u, 0x23u, 0x29u, 0xd8u, 0xf0u, 0x1du, 0x4du, 0xe0u,
    0xc0u, 0x17u, 0x71u, 0xe8u, 0x90u, 0x11u, 0x95u, 0xf0u, 0x60u, 0x0bu, 0xb9u, 0xf8u,
    0x30u, 0x05u, 0xdcu, 0x00u, 0x00u, 0x00u, 0x00u, 0x07u, 0xd1u, 0xfau, 0x24u, 0x0fu,
    0xa1u, 0xf4u, 0x48u, 0x17u, 0x71u, 0xeeu, 0x6cu, 0x1fu, 0x41u, 0xe8u, 0x90u, 0x27u,
    0x11u, 0xe2u, 0xb4u, 0x2eu, 0xe1u, 0xdcu, 0xd8u, 0x36u, 0xb1u, 0xd6u, 0xfdu, 0xc0u,
};

int main(void) {
    /* Caller-owned output planes - zero heap allocation required. */
    int32_t flac_left[16];
    int32_t flac_right[16];
    int32_t alac_left[4096];
    int32_t alac_right[4096];

    /* 1. Decode FLAC frame */
    struct lossless_flac_stream_info flac_info;
    struct lossless_flac_frame_info flac_frame;

    if (lossless_flac_parse_stream_info(DEMO_FLAC_STREAMINFO,
                                        (uint32_t)sizeof(DEMO_FLAC_STREAMINFO),
                                        &flac_info) != LOSSLESS_FLAC_OK) {
        fprintf(stderr, "Failed to parse FLAC STREAMINFO\n");
        return 1;
    }

    if (lossless_flac_decode_frame(&flac_info, DEMO_FLAC_FRAME, (uint32_t)sizeof(DEMO_FLAC_FRAME),
                                   flac_left, flac_right, 16u, &flac_frame) != LOSSLESS_FLAC_OK) {
        fprintf(stderr, "Failed to decode FLAC frame\n");
        return 1;
    }

    /* 2. Decode ALAC packet */
    struct lossless_alac_config alac_cfg;
    struct lossless_alac_packet_info alac_pkt;

    if (lossless_alac_parse_atom(DEMO_ALAC_ATOM, (uint32_t)sizeof(DEMO_ALAC_ATOM), &alac_cfg) !=
        LOSSLESS_ALAC_OK) {
        fprintf(stderr, "Failed to parse ALAC atom\n");
        return 1;
    }

    if (lossless_alac_decode_packet(&alac_cfg, DEMO_ALAC_PACKET, (uint32_t)sizeof(DEMO_ALAC_PACKET),
                                    alac_left, alac_right, NULL, 4096u,
                                    &alac_pkt) != LOSSLESS_ALAC_OK) {
        fprintf(stderr, "Failed to decode ALAC packet\n");
        return 1;
    }

    if (flac_frame.block_size != alac_pkt.samples || flac_frame.channels != alac_pkt.channels) {
        fprintf(stderr, "Decoded geometry mismatch\n");
        return 1;
    }

    printf("Decoded %u stereo %u-bit frames @ %u Hz (FLAC: %u B, ALAC: %u B):\n",
           (unsigned)flac_frame.block_size, (unsigned)flac_frame.bits_per_sample,
           (unsigned)flac_frame.sample_rate, (unsigned)flac_frame.bytes_consumed,
           (unsigned)alac_pkt.bytes_consumed);

    for (uint32_t i = 0u; i < alac_pkt.samples; ++i) {
        if (flac_left[i] != alac_left[i] || flac_right[i] != alac_right[i]) {
            fprintf(stderr, "Mismatch at sample %u\n", (unsigned)i);
            return 1;
        }

        if (i < 4u || i + 1u == alac_pkt.samples) {
            printf("  [%2u] L=%6d  R=%6d\n", (unsigned)i, (int)flac_left[i], (int)flac_right[i]);
        }
    }

    printf("Bit-exact match verified between FLAC and ALAC.\n");

    return 0;
}
