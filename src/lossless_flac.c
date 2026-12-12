/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

/**
 * Clean-room C11 FLAC frame decoder (`lossless_flac.h`), written from RFC 9639.
 *
 * Code is placed in `LOSSLESS_FLAC_CODE_SECTION` and tables in `LOSSLESS_FLAC_CONST_SECTION` (see
 * `lossless_platform.h`). Every function that owns a loop is `LOSSLESS_INTERRUPTIBLE`, and the bit reader's helpers are
 * forced inline into them, so real-time interrupts are never held off by a decode loop. Nothing shifts a 64-bit value
 * by a variable count.
 */
#include "lossless_flac.h"

#include <stddef.h>
#include <stdint.h>

#include "lossless_platform.h"

/** LPC orders the register-resident paths handle; longer predictors take the interruptible generic loop. */
#define LOSSLESS_FLAC_REGISTER_TAPS 12u

/** RFC 9639 subframe types. */
#define LOSSLESS_FLAC_SUBFRAME_CONSTANT 0u
#define LOSSLESS_FLAC_SUBFRAME_VERBATIM 1u
#define LOSSLESS_FLAC_SUBFRAME_FIXED_FIRST 8u
#define LOSSLESS_FLAC_SUBFRAME_FIXED_LAST 12u
#define LOSSLESS_FLAC_SUBFRAME_LPC_FIRST 32u

/** RFC 9639 mono and stereo channel assignments. */
#define LOSSLESS_FLAC_CHANNELS_INDEPENDENT_MONO 0u
#define LOSSLESS_FLAC_CHANNELS_INDEPENDENT_STEREO 1u
#define LOSSLESS_FLAC_CHANNELS_LEFT_SIDE 8u
#define LOSSLESS_FLAC_CHANNELS_RIGHT_SIDE 9u
#define LOSSLESS_FLAC_CHANNELS_MID_SIDE 10u

/** RFC 9639 Table 16 frame-header sample rate codes `1..11` (code `0` inherits from `STREAMINFO`). */
LOSSLESS_CONST_SECTION(LOSSLESS_FLAC_CONST_SECTION)
static const uint32_t lossless_flac_sample_rate_table[12] = {
    0u,      /* 0: get from STREAMINFO */
    88200u,  /* 1: 88.2 kHz */
    176400u, /* 2: 176.4 kHz */
    192000u, /* 3: 192 kHz */
    8000u,   /* 4: 8 kHz */
    16000u,  /* 5: 16 kHz */
    22050u,  /* 6: 22.05 kHz */
    24000u,  /* 7: 24 kHz */
    32000u,  /* 8: 32 kHz */
    44100u,  /* 9: 44.1 kHz */
    48000u,  /* 10: 48 kHz */
    96000u,  /* 11: 96 kHz */
};

/** FLAC CRC-8 (polynomial `0x07`, MSB first, initial 0). */
LOSSLESS_CONST_SECTION(LOSSLESS_FLAC_CONST_SECTION)
static const uint8_t lossless_flac_crc8_table[256] = {
    0x00u, 0x07u, 0x0eu, 0x09u, 0x1cu, 0x1bu, 0x12u, 0x15u, 0x38u, 0x3fu, 0x36u, 0x31u, 0x24u, 0x23u, 0x2au, 0x2du,
    0x70u, 0x77u, 0x7eu, 0x79u, 0x6cu, 0x6bu, 0x62u, 0x65u, 0x48u, 0x4fu, 0x46u, 0x41u, 0x54u, 0x53u, 0x5au, 0x5du,
    0xe0u, 0xe7u, 0xeeu, 0xe9u, 0xfcu, 0xfbu, 0xf2u, 0xf5u, 0xd8u, 0xdfu, 0xd6u, 0xd1u, 0xc4u, 0xc3u, 0xcau, 0xcdu,
    0x90u, 0x97u, 0x9eu, 0x99u, 0x8cu, 0x8bu, 0x82u, 0x85u, 0xa8u, 0xafu, 0xa6u, 0xa1u, 0xb4u, 0xb3u, 0xbau, 0xbdu,
    0xc7u, 0xc0u, 0xc9u, 0xceu, 0xdbu, 0xdcu, 0xd5u, 0xd2u, 0xffu, 0xf8u, 0xf1u, 0xf6u, 0xe3u, 0xe4u, 0xedu, 0xeau,
    0xb7u, 0xb0u, 0xb9u, 0xbeu, 0xabu, 0xacu, 0xa5u, 0xa2u, 0x8fu, 0x88u, 0x81u, 0x86u, 0x93u, 0x94u, 0x9du, 0x9au,
    0x27u, 0x20u, 0x29u, 0x2eu, 0x3bu, 0x3cu, 0x35u, 0x32u, 0x1fu, 0x18u, 0x11u, 0x16u, 0x03u, 0x04u, 0x0du, 0x0au,
    0x57u, 0x50u, 0x59u, 0x5eu, 0x4bu, 0x4cu, 0x45u, 0x42u, 0x6fu, 0x68u, 0x61u, 0x66u, 0x73u, 0x74u, 0x7du, 0x7au,
    0x89u, 0x8eu, 0x87u, 0x80u, 0x95u, 0x92u, 0x9bu, 0x9cu, 0xb1u, 0xb6u, 0xbfu, 0xb8u, 0xadu, 0xaau, 0xa3u, 0xa4u,
    0xf9u, 0xfeu, 0xf7u, 0xf0u, 0xe5u, 0xe2u, 0xebu, 0xecu, 0xc1u, 0xc6u, 0xcfu, 0xc8u, 0xddu, 0xdau, 0xd3u, 0xd4u,
    0x69u, 0x6eu, 0x67u, 0x60u, 0x75u, 0x72u, 0x7bu, 0x7cu, 0x51u, 0x56u, 0x5fu, 0x58u, 0x4du, 0x4au, 0x43u, 0x44u,
    0x19u, 0x1eu, 0x17u, 0x10u, 0x05u, 0x02u, 0x0bu, 0x0cu, 0x21u, 0x26u, 0x2fu, 0x28u, 0x3du, 0x3au, 0x33u, 0x34u,
    0x4eu, 0x49u, 0x40u, 0x47u, 0x52u, 0x55u, 0x5cu, 0x5bu, 0x76u, 0x71u, 0x78u, 0x7fu, 0x6au, 0x6du, 0x64u, 0x63u,
    0x3eu, 0x39u, 0x30u, 0x37u, 0x22u, 0x25u, 0x2cu, 0x2bu, 0x06u, 0x01u, 0x08u, 0x0fu, 0x1au, 0x1du, 0x14u, 0x13u,
    0xaeu, 0xa9u, 0xa0u, 0xa7u, 0xb2u, 0xb5u, 0xbcu, 0xbbu, 0x96u, 0x91u, 0x98u, 0x9fu, 0x8au, 0x8du, 0x84u, 0x83u,
    0xdeu, 0xd9u, 0xd0u, 0xd7u, 0xc2u, 0xc5u, 0xccu, 0xcbu, 0xe6u, 0xe1u, 0xe8u, 0xefu, 0xfau, 0xfdu, 0xf4u, 0xf3u,
};

/**
 * FLAC CRC-16 (polynomial `0x8005`, MSB first, initial 0), sliced by 4: `[k][b]` is byte `b`'s CRC followed by `k` zero
 * bytes, so four bytes take four independent lookups.
 */
LOSSLESS_CONST_SECTION(LOSSLESS_FLAC_CONST_SECTION)
static const uint16_t lossless_flac_crc16_table[4][256] = {
    {
        0x0000u, 0x8005u, 0x800fu, 0x000au, 0x801bu, 0x001eu, 0x0014u, 0x8011u, 0x8033u, 0x0036u, 0x003cu, 0x8039u,
        0x0028u, 0x802du, 0x8027u, 0x0022u, 0x8063u, 0x0066u, 0x006cu, 0x8069u, 0x0078u, 0x807du, 0x8077u, 0x0072u,
        0x0050u, 0x8055u, 0x805fu, 0x005au, 0x804bu, 0x004eu, 0x0044u, 0x8041u, 0x80c3u, 0x00c6u, 0x00ccu, 0x80c9u,
        0x00d8u, 0x80ddu, 0x80d7u, 0x00d2u, 0x00f0u, 0x80f5u, 0x80ffu, 0x00fau, 0x80ebu, 0x00eeu, 0x00e4u, 0x80e1u,
        0x00a0u, 0x80a5u, 0x80afu, 0x00aau, 0x80bbu, 0x00beu, 0x00b4u, 0x80b1u, 0x8093u, 0x0096u, 0x009cu, 0x8099u,
        0x0088u, 0x808du, 0x8087u, 0x0082u, 0x8183u, 0x0186u, 0x018cu, 0x8189u, 0x0198u, 0x819du, 0x8197u, 0x0192u,
        0x01b0u, 0x81b5u, 0x81bfu, 0x01bau, 0x81abu, 0x01aeu, 0x01a4u, 0x81a1u, 0x01e0u, 0x81e5u, 0x81efu, 0x01eau,
        0x81fbu, 0x01feu, 0x01f4u, 0x81f1u, 0x81d3u, 0x01d6u, 0x01dcu, 0x81d9u, 0x01c8u, 0x81cdu, 0x81c7u, 0x01c2u,
        0x0140u, 0x8145u, 0x814fu, 0x014au, 0x815bu, 0x015eu, 0x0154u, 0x8151u, 0x8173u, 0x0176u, 0x017cu, 0x8179u,
        0x0168u, 0x816du, 0x8167u, 0x0162u, 0x8123u, 0x0126u, 0x012cu, 0x8129u, 0x0138u, 0x813du, 0x8137u, 0x0132u,
        0x0110u, 0x8115u, 0x811fu, 0x011au, 0x810bu, 0x010eu, 0x0104u, 0x8101u, 0x8303u, 0x0306u, 0x030cu, 0x8309u,
        0x0318u, 0x831du, 0x8317u, 0x0312u, 0x0330u, 0x8335u, 0x833fu, 0x033au, 0x832bu, 0x032eu, 0x0324u, 0x8321u,
        0x0360u, 0x8365u, 0x836fu, 0x036au, 0x837bu, 0x037eu, 0x0374u, 0x8371u, 0x8353u, 0x0356u, 0x035cu, 0x8359u,
        0x0348u, 0x834du, 0x8347u, 0x0342u, 0x03c0u, 0x83c5u, 0x83cfu, 0x03cau, 0x83dbu, 0x03deu, 0x03d4u, 0x83d1u,
        0x83f3u, 0x03f6u, 0x03fcu, 0x83f9u, 0x03e8u, 0x83edu, 0x83e7u, 0x03e2u, 0x83a3u, 0x03a6u, 0x03acu, 0x83a9u,
        0x03b8u, 0x83bdu, 0x83b7u, 0x03b2u, 0x0390u, 0x8395u, 0x839fu, 0x039au, 0x838bu, 0x038eu, 0x0384u, 0x8381u,
        0x0280u, 0x8285u, 0x828fu, 0x028au, 0x829bu, 0x029eu, 0x0294u, 0x8291u, 0x82b3u, 0x02b6u, 0x02bcu, 0x82b9u,
        0x02a8u, 0x82adu, 0x82a7u, 0x02a2u, 0x82e3u, 0x02e6u, 0x02ecu, 0x82e9u, 0x02f8u, 0x82fdu, 0x82f7u, 0x02f2u,
        0x02d0u, 0x82d5u, 0x82dfu, 0x02dau, 0x82cbu, 0x02ceu, 0x02c4u, 0x82c1u, 0x8243u, 0x0246u, 0x024cu, 0x8249u,
        0x0258u, 0x825du, 0x8257u, 0x0252u, 0x0270u, 0x8275u, 0x827fu, 0x027au, 0x826bu, 0x026eu, 0x0264u, 0x8261u,
        0x0220u, 0x8225u, 0x822fu, 0x022au, 0x823bu, 0x023eu, 0x0234u, 0x8231u, 0x8213u, 0x0216u, 0x021cu, 0x8219u,
        0x0208u, 0x820du, 0x8207u, 0x0202u,
    },
    {
        0x0000u, 0x8603u, 0x8c03u, 0x0a00u, 0x9803u, 0x1e00u, 0x1400u, 0x9203u, 0xb003u, 0x3600u, 0x3c00u, 0xba03u,
        0x2800u, 0xae03u, 0xa403u, 0x2200u, 0xe003u, 0x6600u, 0x6c00u, 0xea03u, 0x7800u, 0xfe03u, 0xf403u, 0x7200u,
        0x5000u, 0xd603u, 0xdc03u, 0x5a00u, 0xc803u, 0x4e00u, 0x4400u, 0xc203u, 0x4003u, 0xc600u, 0xcc00u, 0x4a03u,
        0xd800u, 0x5e03u, 0x5403u, 0xd200u, 0xf000u, 0x7603u, 0x7c03u, 0xfa00u, 0x6803u, 0xee00u, 0xe400u, 0x6203u,
        0xa000u, 0x2603u, 0x2c03u, 0xaa00u, 0x3803u, 0xbe00u, 0xb400u, 0x3203u, 0x1003u, 0x9600u, 0x9c00u, 0x1a03u,
        0x8800u, 0x0e03u, 0x0403u, 0x8200u, 0x8006u, 0x0605u, 0x0c05u, 0x8a06u, 0x1805u, 0x9e06u, 0x9406u, 0x1205u,
        0x3005u, 0xb606u, 0xbc06u, 0x3a05u, 0xa806u, 0x2e05u, 0x2405u, 0xa206u, 0x6005u, 0xe606u, 0xec06u, 0x6a05u,
        0xf806u, 0x7e05u, 0x7405u, 0xf206u, 0xd006u, 0x5605u, 0x5c05u, 0xda06u, 0x4805u, 0xce06u, 0xc406u, 0x4205u,
        0xc005u, 0x4606u, 0x4c06u, 0xca05u, 0x5806u, 0xde05u, 0xd405u, 0x5206u, 0x7006u, 0xf605u, 0xfc05u, 0x7a06u,
        0xe805u, 0x6e06u, 0x6406u, 0xe205u, 0x2006u, 0xa605u, 0xac05u, 0x2a06u, 0xb805u, 0x3e06u, 0x3406u, 0xb205u,
        0x9005u, 0x1606u, 0x1c06u, 0x9a05u, 0x0806u, 0x8e05u, 0x8405u, 0x0206u, 0x8009u, 0x060au, 0x0c0au, 0x8a09u,
        0x180au, 0x9e09u, 0x9409u, 0x120au, 0x300au, 0xb609u, 0xbc09u, 0x3a0au, 0xa809u, 0x2e0au, 0x240au, 0xa209u,
        0x600au, 0xe609u, 0xec09u, 0x6a0au, 0xf809u, 0x7e0au, 0x740au, 0xf209u, 0xd009u, 0x560au, 0x5c0au, 0xda09u,
        0x480au, 0xce09u, 0xc409u, 0x420au, 0xc00au, 0x4609u, 0x4c09u, 0xca0au, 0x5809u, 0xde0au, 0xd40au, 0x5209u,
        0x7009u, 0xf60au, 0xfc0au, 0x7a09u, 0xe80au, 0x6e09u, 0x6409u, 0xe20au, 0x2009u, 0xa60au, 0xac0au, 0x2a09u,
        0xb80au, 0x3e09u, 0x3409u, 0xb20au, 0x900au, 0x1609u, 0x1c09u, 0x9a0au, 0x0809u, 0x8e0au, 0x840au, 0x0209u,
        0x000fu, 0x860cu, 0x8c0cu, 0x0a0fu, 0x980cu, 0x1e0fu, 0x140fu, 0x920cu, 0xb00cu, 0x360fu, 0x3c0fu, 0xba0cu,
        0x280fu, 0xae0cu, 0xa40cu, 0x220fu, 0xe00cu, 0x660fu, 0x6c0fu, 0xea0cu, 0x780fu, 0xfe0cu, 0xf40cu, 0x720fu,
        0x500fu, 0xd60cu, 0xdc0cu, 0x5a0fu, 0xc80cu, 0x4e0fu, 0x440fu, 0xc20cu, 0x400cu, 0xc60fu, 0xcc0fu, 0x4a0cu,
        0xd80fu, 0x5e0cu, 0x540cu, 0xd20fu, 0xf00fu, 0x760cu, 0x7c0cu, 0xfa0fu, 0x680cu, 0xee0fu, 0xe40fu, 0x620cu,
        0xa00fu, 0x260cu, 0x2c0cu, 0xaa0fu, 0x380cu, 0xbe0fu, 0xb40fu, 0x320cu, 0x100cu, 0x960fu, 0x9c0fu, 0x1a0cu,
        0x880fu, 0x0e0cu, 0x040cu, 0x820fu,
    },
    {
        0x0000u, 0x8017u, 0x802bu, 0x003cu, 0x8053u, 0x0044u, 0x0078u, 0x806fu, 0x80a3u, 0x00b4u, 0x0088u, 0x809fu,
        0x00f0u, 0x80e7u, 0x80dbu, 0x00ccu, 0x8143u, 0x0154u, 0x0168u, 0x817fu, 0x0110u, 0x8107u, 0x813bu, 0x012cu,
        0x01e0u, 0x81f7u, 0x81cbu, 0x01dcu, 0x81b3u, 0x01a4u, 0x0198u, 0x818fu, 0x8283u, 0x0294u, 0x02a8u, 0x82bfu,
        0x02d0u, 0x82c7u, 0x82fbu, 0x02ecu, 0x0220u, 0x8237u, 0x820bu, 0x021cu, 0x8273u, 0x0264u, 0x0258u, 0x824fu,
        0x03c0u, 0x83d7u, 0x83ebu, 0x03fcu, 0x8393u, 0x0384u, 0x03b8u, 0x83afu, 0x8363u, 0x0374u, 0x0348u, 0x835fu,
        0x0330u, 0x8327u, 0x831bu, 0x030cu, 0x8503u, 0x0514u, 0x0528u, 0x853fu, 0x0550u, 0x8547u, 0x857bu, 0x056cu,
        0x05a0u, 0x85b7u, 0x858bu, 0x059cu, 0x85f3u, 0x05e4u, 0x05d8u, 0x85cfu, 0x0440u, 0x8457u, 0x846bu, 0x047cu,
        0x8413u, 0x0404u, 0x0438u, 0x842fu, 0x84e3u, 0x04f4u, 0x04c8u, 0x84dfu, 0x04b0u, 0x84a7u, 0x849bu, 0x048cu,
        0x0780u, 0x8797u, 0x87abu, 0x07bcu, 0x87d3u, 0x07c4u, 0x07f8u, 0x87efu, 0x8723u, 0x0734u, 0x0708u, 0x871fu,
        0x0770u, 0x8767u, 0x875bu, 0x074cu, 0x86c3u, 0x06d4u, 0x06e8u, 0x86ffu, 0x0690u, 0x8687u, 0x86bbu, 0x06acu,
        0x0660u, 0x8677u, 0x864bu, 0x065cu, 0x8633u, 0x0624u, 0x0618u, 0x860fu, 0x8a03u, 0x0a14u, 0x0a28u, 0x8a3fu,
        0x0a50u, 0x8a47u, 0x8a7bu, 0x0a6cu, 0x0aa0u, 0x8ab7u, 0x8a8bu, 0x0a9cu, 0x8af3u, 0x0ae4u, 0x0ad8u, 0x8acfu,
        0x0b40u, 0x8b57u, 0x8b6bu, 0x0b7cu, 0x8b13u, 0x0b04u, 0x0b38u, 0x8b2fu, 0x8be3u, 0x0bf4u, 0x0bc8u, 0x8bdfu,
        0x0bb0u, 0x8ba7u, 0x8b9bu, 0x0b8cu, 0x0880u, 0x8897u, 0x88abu, 0x08bcu, 0x88d3u, 0x08c4u, 0x08f8u, 0x88efu,
        0x8823u, 0x0834u, 0x0808u, 0x881fu, 0x0870u, 0x8867u, 0x885bu, 0x084cu, 0x89c3u, 0x09d4u, 0x09e8u, 0x89ffu,
        0x0990u, 0x8987u, 0x89bbu, 0x09acu, 0x0960u, 0x8977u, 0x894bu, 0x095cu, 0x8933u, 0x0924u, 0x0918u, 0x890fu,
        0x0f00u, 0x8f17u, 0x8f2bu, 0x0f3cu, 0x8f53u, 0x0f44u, 0x0f78u, 0x8f6fu, 0x8fa3u, 0x0fb4u, 0x0f88u, 0x8f9fu,
        0x0ff0u, 0x8fe7u, 0x8fdbu, 0x0fccu, 0x8e43u, 0x0e54u, 0x0e68u, 0x8e7fu, 0x0e10u, 0x8e07u, 0x8e3bu, 0x0e2cu,
        0x0ee0u, 0x8ef7u, 0x8ecbu, 0x0edcu, 0x8eb3u, 0x0ea4u, 0x0e98u, 0x8e8fu, 0x8d83u, 0x0d94u, 0x0da8u, 0x8dbfu,
        0x0dd0u, 0x8dc7u, 0x8dfbu, 0x0decu, 0x0d20u, 0x8d37u, 0x8d0bu, 0x0d1cu, 0x8d73u, 0x0d64u, 0x0d58u, 0x8d4fu,
        0x0cc0u, 0x8cd7u, 0x8cebu, 0x0cfcu, 0x8c93u, 0x0c84u, 0x0cb8u, 0x8cafu, 0x8c63u, 0x0c74u, 0x0c48u, 0x8c5fu,
        0x0c30u, 0x8c27u, 0x8c1bu, 0x0c0cu,
    },
    {
        0x0000u, 0x9403u, 0xa803u, 0x3c00u, 0xd003u, 0x4400u, 0x7800u, 0xec03u, 0x2003u, 0xb400u, 0x8800u, 0x1c03u,
        0xf000u, 0x6403u, 0x5803u, 0xcc00u, 0x4006u, 0xd405u, 0xe805u, 0x7c06u, 0x9005u, 0x0406u, 0x3806u, 0xac05u,
        0x6005u, 0xf406u, 0xc806u, 0x5c05u, 0xb006u, 0x2405u, 0x1805u, 0x8c06u, 0x800cu, 0x140fu, 0x280fu, 0xbc0cu,
        0x500fu, 0xc40cu, 0xf80cu, 0x6c0fu, 0xa00fu, 0x340cu, 0x080cu, 0x9c0fu, 0x700cu, 0xe40fu, 0xd80fu, 0x4c0cu,
        0xc00au, 0x5409u, 0x6809u, 0xfc0au, 0x1009u, 0x840au, 0xb80au, 0x2c09u, 0xe009u, 0x740au, 0x480au, 0xdc09u,
        0x300au, 0xa409u, 0x9809u, 0x0c0au, 0x801du, 0x141eu, 0x281eu, 0xbc1du, 0x501eu, 0xc41du, 0xf81du, 0x6c1eu,
        0xa01eu, 0x341du, 0x081du, 0x9c1eu, 0x701du, 0xe41eu, 0xd81eu, 0x4c1du, 0xc01bu, 0x5418u, 0x6818u, 0xfc1bu,
        0x1018u, 0x841bu, 0xb81bu, 0x2c18u, 0xe018u, 0x741bu, 0x481bu, 0xdc18u, 0x301bu, 0xa418u, 0x9818u, 0x0c1bu,
        0x0011u, 0x9412u, 0xa812u, 0x3c11u, 0xd012u, 0x4411u, 0x7811u, 0xec12u, 0x2012u, 0xb411u, 0x8811u, 0x1c12u,
        0xf011u, 0x6412u, 0x5812u, 0xcc11u, 0x4017u, 0xd414u, 0xe814u, 0x7c17u, 0x9014u, 0x0417u, 0x3817u, 0xac14u,
        0x6014u, 0xf417u, 0xc817u, 0x5c14u, 0xb017u, 0x2414u, 0x1814u, 0x8c17u, 0x803fu, 0x143cu, 0x283cu, 0xbc3fu,
        0x503cu, 0xc43fu, 0xf83fu, 0x6c3cu, 0xa03cu, 0x343fu, 0x083fu, 0x9c3cu, 0x703fu, 0xe43cu, 0xd83cu, 0x4c3fu,
        0xc039u, 0x543au, 0x683au, 0xfc39u, 0x103au, 0x8439u, 0xb839u, 0x2c3au, 0xe03au, 0x7439u, 0x4839u, 0xdc3au,
        0x3039u, 0xa43au, 0x983au, 0x0c39u, 0x0033u, 0x9430u, 0xa830u, 0x3c33u, 0xd030u, 0x4433u, 0x7833u, 0xec30u,
        0x2030u, 0xb433u, 0x8833u, 0x1c30u, 0xf033u, 0x6430u, 0x5830u, 0xcc33u, 0x4035u, 0xd436u, 0xe836u, 0x7c35u,
        0x9036u, 0x0435u, 0x3835u, 0xac36u, 0x6036u, 0xf435u, 0xc835u, 0x5c36u, 0xb035u, 0x2436u, 0x1836u, 0x8c35u,
        0x0022u, 0x9421u, 0xa821u, 0x3c22u, 0xd021u, 0x4422u, 0x7822u, 0xec21u, 0x2021u, 0xb422u, 0x8822u, 0x1c21u,
        0xf022u, 0x6421u, 0x5821u, 0xcc22u, 0x4024u, 0xd427u, 0xe827u, 0x7c24u, 0x9027u, 0x0424u, 0x3824u, 0xac27u,
        0x6027u, 0xf424u, 0xc824u, 0x5c27u, 0xb024u, 0x2427u, 0x1827u, 0x8c24u, 0x802eu, 0x142du, 0x282du, 0xbc2eu,
        0x502du, 0xc42eu, 0xf82eu, 0x6c2du, 0xa02du, 0x342eu, 0x082eu, 0x9c2du, 0x702eu, 0xe42du, 0xd82du, 0x4c2eu,
        0xc028u, 0x542bu, 0x682bu, 0xfc28u, 0x102bu, 0x8428u, 0xb828u, 0x2c2bu, 0xe02bu, 0x7428u, 0x4828u, 0xdc2bu,
        0x3028u, 0xa42bu, 0x982bu, 0x0c28u,
    },
};

/**
 * MSB-first bit reader over `bytes[0..limit]` with a 64-bit window held as two 32-bit words: `hi` holds the next 32
 * bits and `lo` the 32 after them, left-aligned, and `bits` (`0..64`) says how many are valid. Bits below the valid
 * ones are always 0. The logical bit position is `byte_pos * 8 - bits`. A read past `limit` sets `status` to
 * `LOSSLESS_FLAC_NEED_DATA` and returns 0; a coded value out of range sets `LOSSLESS_FLAC_CORRUPT`.
 */
struct lossless_flac_reader {
    const uint8_t *bytes;
    uint32_t hi;
    uint32_t lo;
    uint32_t bits;
    uint32_t byte_pos;
    uint32_t limit;
    uint32_t status;
};

/** Drops the window's top `count` (`0..32`) bits. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_skip)
static inline void lossless_flac_skip(struct lossless_flac_reader *reader, uint32_t count)
{
    const uint32_t shift = count & 31u;
    /* `(lo >> 1) >> (31 - shift)` is `lo >> (32 - shift)` with no shift by 32 when `shift` is 0. */
    const uint32_t shifted_hi = (reader->hi << shift) | ((reader->lo >> 1u) >> (31u - shift));
    const uint32_t shifted_lo = reader->lo << shift;

    reader->hi = count >= 32u ? reader->lo : shifted_hi;
    reader->lo = count >= 32u ? 0u : shifted_lo;
    reader->bits -= count;
}

/** Tops the window up to at least 57 valid bits, or every byte left before `limit`. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_refill)
LOSSLESS_INTERRUPTIBLE(lossless_flac_refill)
static inline void lossless_flac_refill(struct lossless_flac_reader *reader)
{
    if (reader->bits <= 32u && reader->byte_pos + 4u <= reader->limit) {
        /* With at most 32 valid bits, `lo` is empty: the word fills from bit `bits` of `hi` into `lo`. */
        const uint32_t word = lossless_load_be32(reader->bytes + reader->byte_pos);

        if (reader->bits == 32u) {
            reader->lo = word;
        } else {
            reader->hi |= word >> reader->bits;
            reader->lo = reader->bits == 0u ? 0u : word << (32u - reader->bits);
        }
        reader->bits += 32u;
        reader->byte_pos += 4u;
    }
    while (reader->bits <= 56u && reader->byte_pos < reader->limit) {
        const uint32_t byte = reader->bytes[reader->byte_pos];

        if (reader->bits <= 24u) {
            reader->hi |= byte << (24u - reader->bits);
        } else if (reader->bits >= 32u) {
            reader->lo |= byte << (56u - reader->bits);
        } else {
            reader->hi |= byte >> (reader->bits - 24u);
            reader->lo |= byte << (56u - reader->bits);
        }
        reader->bits += 8u;
        reader->byte_pos += 1u;
    }
}

/** Reads `count` (`0..32`) bits as an unsigned value; `0` bits read nothing. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_read)
static inline uint32_t lossless_flac_read(struct lossless_flac_reader *reader, uint32_t count)
{
    uint32_t value;

    if (count == 0u || reader->status != LOSSLESS_FLAC_OK) {
        return 0u;
    }
    if (reader->bits < count) {
        lossless_flac_refill(reader);
        if (reader->bits < count) {
            reader->status = LOSSLESS_FLAC_NEED_DATA;
            return 0u;
        }
    }

    value = reader->hi >> (32u - count);
    lossless_flac_skip(reader, count);

    return value;
}

/** Reads `count` (`1..32`) bits as a two's complement signed value. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_read_signed)
static inline int32_t lossless_flac_read_signed(struct lossless_flac_reader *reader, uint32_t count)
{
    return lossless_sign_extend_masked_u32(lossless_flac_read(reader, count), count);
}

/**
 * Reads a unary-coded count of 0 bits ended by a 1 bit with `LMBD`, 32 bits a step. Sets `LOSSLESS_FLAC_CORRUPT` and
 * returns 0 once the count passes `max_zeros`, and `LOSSLESS_FLAC_NEED_DATA` at `limit`, so it always ends.
 */
LOSSLESS_ALWAYS_INLINE(lossless_flac_read_unary)
LOSSLESS_INTERRUPTIBLE(lossless_flac_read_unary)
static inline uint32_t lossless_flac_read_unary(struct lossless_flac_reader *reader, uint32_t max_zeros)
{
    uint32_t zeros_total = 0u;

    for (;;) {
        uint32_t zeros;
        uint32_t taken;

        if (reader->bits == 0u) {
            lossless_flac_refill(reader);
            if (reader->bits == 0u) {
                reader->status = LOSSLESS_FLAC_NEED_DATA;
                return 0u;
            }
        }

        zeros = lossless_lmbd1(reader->hi);
        if (zeros < 32u && zeros < reader->bits) {
            zeros_total += zeros;
            lossless_flac_skip(reader, zeros + 1u);
            break;
        }

        /* Every valid bit in the top word is 0: take them all and look again. */
        taken = reader->bits < 32u ? reader->bits : 32u;
        zeros_total += taken;
        lossless_flac_skip(reader, taken);
        if (zeros_total > max_zeros) {
            reader->status = LOSSLESS_FLAC_CORRUPT;
            return 0u;
        }
    }

    if (zeros_total > max_zeros) {
        reader->status = LOSSLESS_FLAC_CORRUPT;
        return 0u;
    }

    return zeros_total;
}

/** The reader's logical bit position from `bytes[0]`. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_bit_position)
static inline uint32_t lossless_flac_bit_position(const struct lossless_flac_reader *reader)
{
    return reader->byte_pos * 8u - reader->bits;
}

/**
 * Moves the reader on to logical bit `bit_pos`, past where it is and at least 32 bits before `limit`'s, reading no
 * byte past `bit_pos`'s own, so a confirmation is charged no more than reading up to there would cost: a window that
 * holds `bit_pos` drops the bits before it, and any other restarts at `bit_pos`'s byte, holding its bits from
 * `bit_pos` on (none at a byte boundary), and the next read fills it.
 */
LOSSLESS_ALWAYS_INLINE(lossless_flac_seek)
static inline void lossless_flac_seek(struct lossless_flac_reader *reader, uint32_t bit_pos)
{
    const uint32_t ahead = bit_pos - lossless_flac_bit_position(reader);
    const uint32_t offset = bit_pos & 7u;

    if (ahead <= reader->bits) {
        if (ahead > 32u) {
            lossless_flac_skip(reader, 32u);
            lossless_flac_skip(reader, ahead - 32u);
        } else {
            lossless_flac_skip(reader, ahead);
        }
        return;
    }

    reader->byte_pos = bit_pos >> 3u;
    reader->hi = 0u;
    reader->lo = 0u;
    reader->bits = 0u;
    if (offset != 0u) {
        /* The byte's bits from `offset` on, left-aligned, with zeros below them. */
        reader->hi = ((uint32_t)reader->bytes[reader->byte_pos] << 24u) << offset;
        reader->bits = 8u - offset;
        reader->byte_pos += 1u;
    }
}

/** A Rice value starting this many bits or more before `limit`'s reads only bytes the frame holds. */
#define LOSSLESS_FLAC_FAST_RICE_BITS 64u

/**
 * Reads Rice values of `parameter` (`0..30`) bits into `residual[*index..count]` straight from the bytes, while each
 * starts before `fast_end` (at least `LOSSLESS_FLAC_FAST_RICE_BITS` before the frame's limit) and its quotient, stop bit
 * and remainder fit the 32 bits peeked at its start. That's every value but the rare long one, whose quotient is past
 * `31 - parameter`; such a value, or the frame's last bits, is left to the reader. Returns the bit position after the
 * last value read and moves `*index` past it. A value that fits can't be corrupt: its quotient is under any
 * `max_quotient` and its fold is under 2^31.
 */
LOSSLESS_ALWAYS_INLINE(lossless_flac_fast_rice)
LOSSLESS_INTERRUPTIBLE(lossless_flac_fast_rice)
static inline uint32_t lossless_flac_fast_rice(const uint8_t *restrict bytes, uint32_t bit_pos, uint32_t fast_end,
                                               uint32_t parameter, int32_t *restrict residual, uint32_t count,
                                               uint32_t *index)
{
    uint32_t i = *index;

    while (i < count && bit_pos < fast_end) {
        const uint32_t window = lossless_fast_peek32(bytes, bit_pos >> 3u, bit_pos & 7u);
        const uint32_t quotient = lossless_lmbd1(window);
        uint32_t folded;

        if (quotient + parameter >= 32u) {
            break;
        }
        /* `<< quotient << 1` and `>> 1 >> (31 - p)` keep every shift under 32, also for a quotient of 31 or `p` 0. */
        folded = (quotient << parameter) | ((((window << quotient) << 1u) >> 1u) >> (31u - parameter));
        residual[i] = lossless_i32_from_bits((folded >> 1u) ^ (0u - (folded & 1u)));
        bit_pos += quotient + 1u + parameter;
        i += 1u;
    }
    *index = i;

    return bit_pos;
}

/** CRC-8 over `bytes[0..len]`. */
LOSSLESS_INTERRUPTIBLE(lossless_flac_crc8)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_crc8(const uint8_t *bytes, uint32_t len)
{
    uint32_t crc = 0u;
    uint32_t i;

    for (i = 0u; i < len; i++) {
        crc = lossless_flac_crc8_table[(crc ^ bytes[i]) & 0xffu];
    }

    return crc;
}

/** CRC-16 over `bytes[0..len]`. */
LOSSLESS_INTERRUPTIBLE(lossless_flac_crc16)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_crc16(const uint8_t *restrict bytes, uint32_t len)
{
    const uint32_t words = len >> 2u;
    uint32_t crc = 0u;
    uint32_t i;

    /* The CRC so far meets only the word's first two bytes. */
    for (i = 0u; i < words; i++) {
        const uint32_t word = lossless_load_be32(bytes + i * 4u) ^ (crc << 16u);

        crc = (uint32_t)lossless_flac_crc16_table[3][word >> 24u] ^ lossless_flac_crc16_table[2][(word >> 16u) & 0xffu]
              ^ lossless_flac_crc16_table[1][(word >> 8u) & 0xffu] ^ lossless_flac_crc16_table[0][word & 0xffu];
    }
    for (i = words * 4u; i < len; i++) {
        crc = ((crc << 8u) ^ lossless_flac_crc16_table[0][((crc >> 8u) ^ bytes[i]) & 0xffu]) & 0xffffu;
    }

    return crc;
}

/** `LOSSLESS_FLAC_OK` for a `STREAMINFO` that `lossless_flac_parse_stream_info` could have produced. */
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_check_stream_info(const struct lossless_flac_stream_info *info)
{
    uint32_t max_block_size;

    if (info == NULL) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    max_block_size = info->max_block_size;
    if (info->min_block_size < LOSSLESS_FLAC_MIN_BLOCK_SIZE || info->min_block_size > info->max_block_size
        || max_block_size > LOSSLESS_FLAC_MAX_BLOCK_SIZE || info->sample_rate < LOSSLESS_FLAC_MIN_SAMPLE_RATE
        || info->sample_rate > LOSSLESS_FLAC_MAX_SAMPLE_RATE || (info->channels != 1u && info->channels != 2u)
        || info->bits_per_sample < LOSSLESS_FLAC_MIN_BITS_PER_SAMPLE
        || info->bits_per_sample > LOSSLESS_FLAC_MAX_BITS_PER_SAMPLE) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    return LOSSLESS_FLAC_OK;
}

LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_parse_stream_info(const uint8_t *bytes, uint32_t byte_len, struct lossless_flac_stream_info *out)
{
    struct lossless_flac_stream_info info;
    uint32_t status;

    if (bytes == NULL || out == NULL || byte_len < LOSSLESS_FLAC_STREAMINFO_BYTES) {
        return LOSSLESS_FLAC_NEED_DATA;
    }

    info.min_block_size = (uint16_t)(((uint32_t)bytes[0] << 8u) | (uint32_t)bytes[1]);
    info.max_block_size = (uint16_t)(((uint32_t)bytes[2] << 8u) | (uint32_t)bytes[3]);
    /* Bytes 10..18 pack a 20-bit rate, 3-bit channels - 1, 5-bit depth - 1 and 36-bit total samples. */
    info.sample_rate = ((uint32_t)bytes[10] << 12u) | ((uint32_t)bytes[11] << 4u) | ((uint32_t)bytes[12] >> 4u);
    info.channels = (uint8_t)((((uint32_t)bytes[12] >> 1u) & 0x07u) + 1u);
    info.bits_per_sample = (uint8_t)(((((uint32_t)bytes[12] & 0x01u) << 4u) | ((uint32_t)bytes[13] >> 4u)) + 1u);
    info.total_samples = ((uint64_t)(bytes[13] & 0x0fu) << 32u)
                         | (uint64_t)(((uint32_t)bytes[14] << 24u) | ((uint32_t)bytes[15] << 16u)
                                      | ((uint32_t)bytes[16] << 8u) | (uint32_t)bytes[17]);
    info.reserved[0] = 0u;
    info.reserved[1] = 0u;
    info.reserved[2] = 0u;
    info.reserved[3] = 0u;
    info.reserved[4] = 0u;
    info.reserved[5] = 0u;

    status = lossless_flac_check_stream_info(&info);
    if (status != LOSSLESS_FLAC_OK) {
        return status;
    }

    *out = info;

    return LOSSLESS_FLAC_OK;
}

/**
 * Decodes the canonical (shortest) UTF-8-style coded number at `bytes[0..len]`: 1 to 6 bytes for a frame number, 1 to
 * 7 for a sample number. Returns its byte count (`1..7`), `0` for a malformed or overlong coding, or sets `*need_data`
 * when the bytes end first.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_decode_coded_number)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_decode_coded_number(const uint8_t *bytes, uint32_t len, uint32_t allow_7_bytes,
                                                  uint64_t *value_out, uint32_t *need_data)
{
    const uint32_t first = bytes[0];
    uint32_t count;
    uint64_t value;
    uint64_t min_value;
    uint32_t i;

    if (first < 0x80u) {
        *value_out = first;
        return 1u;
    }
    if ((first & 0xe0u) == 0xc0u) {
        count = 2u;
        value = first & 0x1fu;
        min_value = 0x80u;
    } else if ((first & 0xf0u) == 0xe0u) {
        count = 3u;
        value = first & 0x0fu;
        min_value = 0x800u;
    } else if ((first & 0xf8u) == 0xf0u) {
        count = 4u;
        value = first & 0x07u;
        min_value = 0x10000u;
    } else if ((first & 0xfcu) == 0xf8u) {
        count = 5u;
        value = first & 0x03u;
        min_value = 0x200000u;
    } else if ((first & 0xfeu) == 0xfcu) {
        count = 6u;
        value = first & 0x01u;
        min_value = 0x4000000u;
    } else if (first == 0xfeu && allow_7_bytes != 0u) {
        count = 7u;
        value = 0u;
        min_value = 0x80000000u;
    } else {
        return 0u;
    }

    if (len < count) {
        *need_data = 1u;
        return 0u;
    }
    for (i = 1u; i < count; i++) {
        if ((bytes[i] & 0xc0u) != 0x80u) {
            return 0u;
        }
        value = (value << 6u) | (uint64_t)(bytes[i] & 0x3fu);
    }
    if (value < min_value) {
        return 0u;
    }

    *value_out = value;
    return count;
}

LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_parse_frame_header(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                          uint32_t byte_len, struct lossless_flac_frame_header *out)
{
    uint32_t channel_assignment;
    uint32_t channels_match;
    uint32_t size_code;
    uint32_t bits_per_sample;
    uint32_t variable;
    uint64_t coded_number = 0u;
    uint32_t need_data = 0u;
    uint32_t coded_bytes;
    uint32_t cursor;
    uint32_t block_code;
    uint32_t block_size;
    uint32_t rate_code;
    uint32_t sample_rate;

    if (lossless_flac_check_stream_info(info) != LOSSLESS_FLAC_OK || bytes == NULL || out == NULL) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    if (byte_len < 2u) {
        return (byte_len == 0u || bytes[0] == 0xffu) ? LOSSLESS_FLAC_NEED_DATA : LOSSLESS_FLAC_INVALID_SYNC;
    }
    /* 14-bit sync 0x3ffe, a reserved 0 bit, then the blocking strategy. */
    if (bytes[0] != 0xffu || (bytes[1] & 0xfeu) != 0xf8u) {
        return LOSSLESS_FLAC_INVALID_SYNC;
    }
    if (byte_len < 6u) {
        return LOSSLESS_FLAC_NEED_DATA;
    }
    if ((bytes[3] & 0x01u) != 0u) {
        return LOSSLESS_FLAC_INVALID_SYNC;
    }
    variable = bytes[1] & 0x01u;

    channel_assignment = (uint32_t)bytes[3] >> 4u;
    if (info->channels == 1u) {
        channels_match = channel_assignment == LOSSLESS_FLAC_CHANNELS_INDEPENDENT_MONO;
    } else {
        channels_match = channel_assignment == LOSSLESS_FLAC_CHANNELS_INDEPENDENT_STEREO
                         || (channel_assignment >= LOSSLESS_FLAC_CHANNELS_LEFT_SIDE
                             && channel_assignment <= LOSSLESS_FLAC_CHANNELS_MID_SIDE);
    }
    if (channels_match == 0u) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    size_code = ((uint32_t)bytes[3] >> 1u) & 0x07u;
    if (size_code == 0u) {
        bits_per_sample = info->bits_per_sample;
    } else if (size_code == 1u) {
        bits_per_sample = 8u;
    } else if (size_code == 2u) {
        bits_per_sample = 12u;
    } else if (size_code == 3u) {
        return LOSSLESS_FLAC_INVALID_SYNC;
    } else if (size_code == 4u) {
        bits_per_sample = 16u;
    } else if (size_code == 5u) {
        bits_per_sample = 20u;
    } else if (size_code == 6u) {
        bits_per_sample = 24u;
    } else {
        /* Code 7 (32-bit) is outside the decoder's 4..=24-bit range. */
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    if (bits_per_sample != info->bits_per_sample) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    coded_bytes = lossless_flac_decode_coded_number(bytes + 4u, byte_len - 4u, variable, &coded_number, &need_data);
    if (need_data != 0u) {
        return LOSSLESS_FLAC_NEED_DATA;
    }
    if (coded_bytes == 0u) {
        return LOSSLESS_FLAC_INVALID_SYNC;
    }
    cursor = 4u + coded_bytes;

    block_code = (uint32_t)bytes[2] >> 4u;
    if (block_code == 0u) {
        return LOSSLESS_FLAC_INVALID_SYNC;
    }
    if (block_code == 1u) {
        block_size = 192u;
    } else if (block_code <= 5u) {
        block_size = 576u << (block_code - 2u);
    } else if (block_code == 6u) {
        if (cursor + 1u > byte_len) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        block_size = (uint32_t)bytes[cursor] + 1u;
        cursor += 1u;
    } else if (block_code == 7u) {
        if (cursor + 2u > byte_len) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        block_size = (((uint32_t)bytes[cursor] << 8u) | (uint32_t)bytes[cursor + 1u]) + 1u;
        cursor += 2u;
    } else {
        block_size = 256u << (block_code - 8u);
    }
    if (block_size > LOSSLESS_FLAC_MAX_BLOCK_SIZE || block_size > info->max_block_size) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    rate_code = (uint32_t)bytes[2] & 0x0fu;
    if (rate_code == 0u) {
        sample_rate = info->sample_rate;
    } else if (rate_code <= 11u) {
        sample_rate = lossless_flac_sample_rate_table[rate_code];
    } else if (rate_code == 12u) {
        if (cursor + 1u > byte_len) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        sample_rate = (uint32_t)bytes[cursor] * 1000u;
        cursor += 1u;
    } else if (rate_code == 13u || rate_code == 14u) {
        if (cursor + 2u > byte_len) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        sample_rate = ((uint32_t)bytes[cursor] << 8u) | (uint32_t)bytes[cursor + 1u];
        if (rate_code == 14u) {
            sample_rate *= 10u;
        }
        cursor += 2u;
    } else {
        /* Code 15 is forbidden (sync-fooling prevention). */
        return LOSSLESS_FLAC_INVALID_SYNC;
    }
    if (sample_rate != info->sample_rate) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    if (cursor + 1u > byte_len) {
        return LOSSLESS_FLAC_NEED_DATA;
    }
    if (lossless_flac_crc8(bytes, cursor) != (uint32_t)bytes[cursor]) {
        return LOSSLESS_FLAC_CRC8_MISMATCH;
    }

    /* A fixed-blocksize frame number has at most 31 bits (6 coded bytes), so one `MPY32U` places it. */
    out->starting_sample =
        variable != 0u ? coded_number : lossless_mpy32u((uint32_t)coded_number, info->min_block_size);
    out->sample_rate = sample_rate;
    out->block_size = (uint16_t)block_size;
    out->header_bytes = (uint8_t)(cursor + 1u);
    out->channels = info->channels;
    out->channel_assignment = (uint8_t)channel_assignment;
    out->bits_per_sample = (uint8_t)bits_per_sample;
    out->blocking_strategy = (uint8_t)variable;
    out->reserved[0] = 0u;
    out->reserved[1] = 0u;
    out->reserved[2] = 0u;
    out->reserved[3] = 0u;
    out->reserved[4] = 0u;

    return LOSSLESS_FLAC_OK;
}

/**
 * Reads a partitioned Rice (`rice2 == 0`, 4-bit parameters, escape 15) or Rice2 (5-bit parameters, escape 31)
 * residual of `block_size - order` values into `residual`. Every value is a valid `int32_t` other than `INT32_MIN`.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_read_residual)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_read_residual(struct lossless_flac_reader *reader, uint32_t rice2, uint32_t block_size,
                                            uint32_t order, int32_t *residual)
{
    const uint32_t parameter_bits = rice2 != 0u ? 5u : 4u;
    const uint32_t escape = rice2 != 0u ? 31u : 15u;
    const uint32_t partition_order = lossless_flac_read(reader, 4u);
    const uint32_t limit_bits = reader->limit * 8u;
    /* Values starting before this bit take `lossless_flac_fast_rice`. */
    const uint32_t fast_end =
        limit_bits > LOSSLESS_FLAC_FAST_RICE_BITS ? limit_bits - LOSSLESS_FLAC_FAST_RICE_BITS : 0u;
    uint32_t partitions;
    uint32_t partition_samples;
    uint32_t partition;

    if (reader->status != LOSSLESS_FLAC_OK) {
        return reader->status;
    }
    if (partition_order > LOSSLESS_FLAC_MAX_PARTITION_ORDER) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    partitions = 1u << partition_order;
    if ((block_size & (partitions - 1u)) != 0u) {
        return LOSSLESS_FLAC_CORRUPT;
    }
    partition_samples = block_size >> partition_order;
    /*
     * The first partition holds the block's samples after the warm-up ones, so it may never be negative. It may be
     * empty: RFC 9639 9.2.7 prefers more samples per partition than the predictor order, but libFLAC accepts equality,
     * and `ffmpeg -compression_level 12` emits it (partition order 7 with LPC order 32 on a 4,096-sample block).
     */
    if (partition_samples < order) {
        return LOSSLESS_FLAC_CORRUPT;
    }

    for (partition = 0u; partition < partitions; partition++) {
        const uint32_t count = partition == 0u ? partition_samples - order : partition_samples;
        const uint32_t parameter = lossless_flac_read(reader, parameter_bits);
        uint32_t i;

        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }

        if (parameter == escape) {
            const uint32_t raw_bits = lossless_flac_read(reader, 5u);

            if (reader->status != LOSSLESS_FLAC_OK) {
                return reader->status;
            }
            if (raw_bits == 0u) {
                for (i = 0u; i < count; i++) {
                    residual[i] = 0;
                }
            } else {
                for (i = 0u; i < count; i++) {
                    const int32_t sample = lossless_flac_read_signed(reader, raw_bits);

                    if (reader->status != LOSSLESS_FLAC_OK) {
                        return reader->status;
                    }
                    residual[i] = sample;
                }
            }
        } else {
            /* `(q << k) | r` stays below `UINT32_MAX` exactly when `q <= 0xfffffffe >> k` and the fold isn't all 1s. */
            const uint32_t max_quotient = 0xfffffffeu >> parameter;

            i = 0u;
            while (i < count) {
                const uint32_t bit_pos = lossless_flac_bit_position(reader);
                const uint32_t start = i;
                uint32_t quotient;
                uint32_t folded;

                if (bit_pos < fast_end) {
                    const uint32_t next =
                        lossless_flac_fast_rice(reader->bytes, bit_pos, fast_end, parameter, residual, count, &i);

                    if (i != start) {
                        lossless_flac_seek(reader, next);
                        continue;
                    }
                }

                /* A value near the frame's limit, or with a quotient too long to peek at. */
                quotient = lossless_flac_read_unary(reader, max_quotient);
                folded = (quotient << parameter) | lossless_flac_read(reader, parameter);
                if (folded == UINT32_MAX) {
                    reader->status = LOSSLESS_FLAC_CORRUPT;
                }
                residual[i] = lossless_i32_from_bits((folded >> 1u) ^ (0u - (folded & 1u)));
                if (reader->status != LOSSLESS_FLAC_OK) {
                    return reader->status;
                }
                i += 1u;
            }
        }

        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }
        residual += count;
    }

    return LOSSLESS_FLAC_OK;
}

/**
 * `lossless_flac_restore_fixed` for a constant `order`. The prediction wraps in `uint32_t`, exact for in-range history
 * (its magnitude is at most 15 times a 25-bit sample's), and each sample is the prediction plus its residual: exact in
 * `int64_t` for the range check, and wrapped into the history, as a sample out of range rejects the frame anyway.
 */
LOSSLESS_ALWAYS_INLINE(lossless_flac_restore_fixed_order)
LOSSLESS_INTERRUPTIBLE(lossless_flac_restore_fixed_order)
static inline uint32_t lossless_flac_restore_fixed_order(int32_t *samples, uint32_t block_size, uint32_t order,
                                                         int64_t min_sample, uint64_t range)
{
    uint32_t s1 = order >= 1u ? (uint32_t)samples[order - 1u] : 0u;
    uint32_t s2 = order >= 2u ? (uint32_t)samples[order - 2u] : 0u;
    uint32_t s3 = order >= 3u ? (uint32_t)samples[order - 3u] : 0u;
    uint32_t s4 = order >= 4u ? (uint32_t)samples[order - 4u] : 0u;
    uint32_t out_of_range = 0u;
    uint32_t i;

    for (i = order; i < block_size; i++) {
        const int32_t residual = samples[i];
        uint32_t prediction = 0u;
        int64_t value;

        if (order == 1u) {
            prediction = s1;
        } else if (order == 2u) {
            prediction = 2u * s1 - s2;
        } else if (order == 3u) {
            prediction = 3u * s1 - 3u * s2 + s3;
        } else if (order == 4u) {
            prediction = 4u * s1 - 6u * s2 + 4u * s3 - s4;
        }
        value = (int64_t)lossless_i32_from_bits(prediction) + (int64_t)residual;
        out_of_range |= (uint64_t)(value - min_sample) > range ? 1u : 0u;
        s4 = s3;
        s3 = s2;
        s2 = s1;
        s1 = prediction + (uint32_t)residual;
        samples[i] = lossless_i32_from_bits(s1);
    }

    return out_of_range;
}

/**
 * Restores a FIXED predictor of `order` (`0..4`) over `samples[order..block_size]`, which hold residuals on entry,
 * returning `LOSSLESS_FLAC_CORRUPT` if any sample fell outside `[min_sample, max_sample]`.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_restore_fixed)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_restore_fixed(int32_t *samples, uint32_t block_size, uint32_t order, int64_t min_sample,
                                            int64_t max_sample)
{
    const uint64_t range = (uint64_t)(max_sample - min_sample);
    uint32_t out_of_range;

    switch (order) {
    case 0u:
        out_of_range = lossless_flac_restore_fixed_order(samples, block_size, 0u, min_sample, range);
        break;
    case 1u:
        out_of_range = lossless_flac_restore_fixed_order(samples, block_size, 1u, min_sample, range);
        break;
    case 2u:
        out_of_range = lossless_flac_restore_fixed_order(samples, block_size, 2u, min_sample, range);
        break;
    case 3u:
        out_of_range = lossless_flac_restore_fixed_order(samples, block_size, 3u, min_sample, range);
        break;
    default:
        out_of_range = lossless_flac_restore_fixed_order(samples, block_size, 4u, min_sample, range);
        break;
    }

    return out_of_range != 0u ? LOSSLESS_FLAC_CORRUPT : LOSSLESS_FLAC_OK;
}

/**
 * Restores an LPC predictor of `order` (`1..12`) with a 12-tap register window (unused taps are zero), flagging every
 * restored sample outside `[min_sample, max_sample]`. When `narrow != 0` the caller has proven
 * `bits + precision + ceil(log2(order)) <= 31`, so the dot product of in-range samples fits 32 bits; otherwise each tap
 * is one `MPY32` into a 64-bit sum. Each case is its own branch-free loop. The loop carries only the newest sample, so
 * its tap is added last and nothing but the prediction's low word feeds back: an out-of-range sample isn't clamped but
 * flagged, and the frame is rejected. The narrow sum wraps in `uint32_t`, exact for in-range samples, so no input makes
 * it overflow, and a 64-bit sum of any 32-bit samples and 15-bit coefficients fits.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_restore_lpc_registers)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_restore_lpc_registers(int32_t *samples, uint32_t block_size, uint32_t order,
                                                    const int32_t *coefficients, uint32_t shift, uint32_t narrow,
                                                    int64_t min_sample, int64_t max_sample)
{
    const uint64_t range = (uint64_t)(max_sample - min_sample);
    const int32_t c0 = coefficients[0];
    const int32_t c1 = coefficients[1];
    const int32_t c2 = coefficients[2];
    const int32_t c3 = coefficients[3];
    const int32_t c4 = coefficients[4];
    const int32_t c5 = coefficients[5];
    const int32_t c6 = coefficients[6];
    const int32_t c7 = coefficients[7];
    const int32_t c8 = coefficients[8];
    const int32_t c9 = coefficients[9];
    const int32_t c10 = coefficients[10];
    const int32_t c11 = coefficients[11];
    int32_t s0 = order > 0u ? samples[order - 1u] : 0;
    int32_t s1 = order > 1u ? samples[order - 2u] : 0;
    int32_t s2 = order > 2u ? samples[order - 3u] : 0;
    int32_t s3 = order > 3u ? samples[order - 4u] : 0;
    int32_t s4 = order > 4u ? samples[order - 5u] : 0;
    int32_t s5 = order > 5u ? samples[order - 6u] : 0;
    int32_t s6 = order > 6u ? samples[order - 7u] : 0;
    int32_t s7 = order > 7u ? samples[order - 8u] : 0;
    int32_t s8 = order > 8u ? samples[order - 9u] : 0;
    int32_t s9 = order > 9u ? samples[order - 10u] : 0;
    int32_t s10 = order > 10u ? samples[order - 11u] : 0;
    int32_t s11 = order > 11u ? samples[order - 12u] : 0;
    uint32_t out_of_range = 0u;
    uint32_t i;

    if (narrow != 0u) {
        for (i = order; i < block_size; i++) {
            const uint32_t older =
                (uint32_t)c11 * (uint32_t)s11 + (uint32_t)c10 * (uint32_t)s10 + (uint32_t)c9 * (uint32_t)s9
                + (uint32_t)c8 * (uint32_t)s8 + (uint32_t)c7 * (uint32_t)s7 + (uint32_t)c6 * (uint32_t)s6
                + (uint32_t)c5 * (uint32_t)s5 + (uint32_t)c4 * (uint32_t)s4 + (uint32_t)c3 * (uint32_t)s3
                + (uint32_t)c2 * (uint32_t)s2 + (uint32_t)c1 * (uint32_t)s1;
            const int32_t prediction =
                lossless_asr32(lossless_i32_from_bits(older + (uint32_t)c0 * (uint32_t)s0), shift);
            const int64_t value = (int64_t)prediction + (int64_t)samples[i];

            out_of_range |= (uint64_t)(value - min_sample) > range ? 1u : 0u;
            s11 = s10;
            s10 = s9;
            s9 = s8;
            s8 = s7;
            s7 = s6;
            s6 = s5;
            s5 = s4;
            s4 = s3;
            s3 = s2;
            s2 = s1;
            s1 = s0;
            s0 = lossless_i32_from_bits((uint32_t)prediction + (uint32_t)samples[i]);
            samples[i] = s0;
        }
    } else {
        for (i = order; i < block_size; i++) {
            const int64_t older = lossless_mpy32ll(c11, s11) + lossless_mpy32ll(c10, s10) + lossless_mpy32ll(c9, s9)
                                  + lossless_mpy32ll(c8, s8) + lossless_mpy32ll(c7, s7) + lossless_mpy32ll(c6, s6)
                                  + lossless_mpy32ll(c5, s5) + lossless_mpy32ll(c4, s4) + lossless_mpy32ll(c3, s3)
                                  + lossless_mpy32ll(c2, s2) + lossless_mpy32ll(c1, s1);
            const int64_t sum = older + lossless_mpy32ll(c0, s0);
            const int64_t value = lossless_asr64(sum, shift) + (int64_t)samples[i];

            out_of_range |= (uint64_t)(value - min_sample) > range ? 1u : 0u;
            s11 = s10;
            s10 = s9;
            s9 = s8;
            s8 = s7;
            s7 = s6;
            s6 = s5;
            s5 = s4;
            s4 = s3;
            s3 = s2;
            s2 = s1;
            s1 = s0;
            s0 = lossless_i32_from_bits(lossless_asr64_low(sum, shift) + (uint32_t)samples[i]);
            samples[i] = s0;
        }
    }

    return out_of_range != 0u ? LOSSLESS_FLAC_CORRUPT : LOSSLESS_FLAC_OK;
}

/** Restores an LPC predictor of `order` (`13..32`) one `MPY32` tap at a time into an `int64_t` sum. */
LOSSLESS_INTERRUPTIBLE(lossless_flac_restore_lpc_generic)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_restore_lpc_generic(int32_t *samples, uint32_t block_size, uint32_t order,
                                                  const int32_t *coefficients, uint32_t shift, int64_t min_sample,
                                                  int64_t max_sample)
{
    uint32_t out_of_range = 0u;
    uint32_t i;

    for (i = order; i < block_size; i++) {
        int64_t sum = 0;
        int64_t value;
        uint32_t tap;

        for (tap = 0u; tap < order; tap++) {
            sum += lossless_mpy32ll(coefficients[tap], samples[i - 1u - tap]);
        }

        value = lossless_asr64(sum, shift) + (int64_t)samples[i];
        out_of_range |= (value < min_sample || value > max_sample) ? 1u : 0u;
        value = value < min_sample ? min_sample : value;
        value = value > max_sample ? max_sample : value;
        samples[i] = (int32_t)value;
    }

    return out_of_range != 0u ? LOSSLESS_FLAC_CORRUPT : LOSSLESS_FLAC_OK;
}

/** `ceil(log2(order))` for `order` in `1..12`. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_ceil_log2_order)
static inline uint32_t lossless_flac_ceil_log2_order(uint32_t order)
{
    return order <= 1u ? 0u : 32u - lossless_lmbd1(order - 1u);
}

/**
 * Decodes one subframe of `bits` (`4..25`) coded bits a sample into `samples[0..block_size]`: its header and
 * wasted bits, warm-up samples, coefficients and residual, then the predictor, with every sample checked against its
 * coded depth before it's narrowed or shifted back up by the wasted bits.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_decode_subframe)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_decode_subframe(struct lossless_flac_reader *reader, uint32_t block_size, uint32_t bits,
                                              int32_t *samples)
{
    const uint32_t zero_bit = lossless_flac_read(reader, 1u);
    const uint32_t type = lossless_flac_read(reader, 6u);
    const uint32_t has_wasted = lossless_flac_read(reader, 1u);
    uint32_t wasted = 0u;
    uint32_t coded_bits;
    int64_t min_sample;
    int64_t max_sample;
    uint32_t status = LOSSLESS_FLAC_OK;
    uint32_t i;

    if (reader->status != LOSSLESS_FLAC_OK) {
        return reader->status;
    }
    if (zero_bit != 0u) {
        return LOSSLESS_FLAC_CORRUPT;
    }
    if (has_wasted != 0u) {
        /* `k - 1` zeros then a 1, at most `bits - 2` zeros, so `k` leaves at least one coded bit. */
        wasted = lossless_flac_read_unary(reader, bits - 2u) + 1u;
        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }
    }
    coded_bits = bits - wasted;
    min_sample = -lossless_half_range(coded_bits);
    max_sample = lossless_half_range(coded_bits) - 1;

    if (type == LOSSLESS_FLAC_SUBFRAME_CONSTANT) {
        const int32_t value = lossless_flac_read_signed(reader, coded_bits);

        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }
        for (i = 0u; i < block_size; i++) {
            samples[i] = value;
        }
    } else if (type == LOSSLESS_FLAC_SUBFRAME_VERBATIM) {
        for (i = 0u; i < block_size; i++) {
            const int32_t sample = lossless_flac_read_signed(reader, coded_bits);

            if (reader->status != LOSSLESS_FLAC_OK) {
                return reader->status;
            }
            samples[i] = sample;
        }
    } else if (type >= LOSSLESS_FLAC_SUBFRAME_FIXED_FIRST && type <= LOSSLESS_FLAC_SUBFRAME_FIXED_LAST) {
        const uint32_t order = type - LOSSLESS_FLAC_SUBFRAME_FIXED_FIRST;

        if (order > block_size) {
            return LOSSLESS_FLAC_CORRUPT;
        }
        for (i = 0u; i < order; i++) {
            samples[i] = lossless_flac_read_signed(reader, coded_bits);
        }
        {
            const uint32_t method = lossless_flac_read(reader, 2u);

            if (reader->status != LOSSLESS_FLAC_OK) {
                return reader->status;
            }
            if (method > 1u) {
                return LOSSLESS_FLAC_UNSUPPORTED;
            }
            status = lossless_flac_read_residual(reader, method, block_size, order, samples + order);
        }
        if (status == LOSSLESS_FLAC_OK) {
            status = lossless_flac_restore_fixed(samples, block_size, order, min_sample, max_sample);
        }
    } else if (type >= LOSSLESS_FLAC_SUBFRAME_LPC_FIRST) {
        const uint32_t order = type - LOSSLESS_FLAC_SUBFRAME_LPC_FIRST + 1u;
        int32_t coefficients[LOSSLESS_FLAC_MAX_LPC_ORDER];
        uint32_t precision;
        uint32_t shift_raw;
        uint32_t method;

        if (order > block_size) {
            return LOSSLESS_FLAC_CORRUPT;
        }
        for (i = 0u; i < order; i++) {
            samples[i] = lossless_flac_read_signed(reader, coded_bits);
        }
        precision = lossless_flac_read(reader, 4u) + 1u;
        shift_raw = lossless_flac_read(reader, 5u);
        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }
        /* A precision field of 15 is reserved, and a negative shift (the 5-bit field's sign bit) is forbidden. */
        if (precision == 16u || (shift_raw & 0x10u) != 0u) {
            return LOSSLESS_FLAC_CORRUPT;
        }
        for (i = 0u; i < order; i++) {
            coefficients[i] = lossless_flac_read_signed(reader, precision);
        }
        for (i = order; i < LOSSLESS_FLAC_MAX_LPC_ORDER; i++) {
            coefficients[i] = 0;
        }
        method = lossless_flac_read(reader, 2u);
        if (reader->status != LOSSLESS_FLAC_OK) {
            return reader->status;
        }
        if (method > 1u) {
            return LOSSLESS_FLAC_UNSUPPORTED;
        }
        status = lossless_flac_read_residual(reader, method, block_size, order, samples + order);
        if (status == LOSSLESS_FLAC_OK) {
            if (order <= LOSSLESS_FLAC_REGISTER_TAPS) {
                const uint32_t narrow = coded_bits + precision + lossless_flac_ceil_log2_order(order) <= 31u ? 1u : 0u;

                status = lossless_flac_restore_lpc_registers(samples, block_size, order, coefficients, shift_raw,
                                                             narrow, min_sample, max_sample);
            } else {
                status = lossless_flac_restore_lpc_generic(samples, block_size, order, coefficients, shift_raw,
                                                           min_sample, max_sample);
            }
        }
    } else {
        /* Types 2..7 and 13..31 are reserved. */
        return LOSSLESS_FLAC_UNSUPPORTED;
    }

    if (status == LOSSLESS_FLAC_OK) {
        status = reader->status;
    }
    if (status != LOSSLESS_FLAC_OK) {
        return status;
    }

    /* Every sample is in `[-2^(coded_bits-1), 2^(coded_bits-1) - 1]`, so shifting by `wasted` stays inside `bits`. */
    if (wasted != 0u) {
        for (i = 0u; i < block_size; i++) {
            samples[i] = lossless_shl32(samples[i], wasted);
        }
    }

    return LOSSLESS_FLAC_OK;
}

/** `1` when `value` is outside `[-2^(bits-1), 2^(bits-1) - 1]`, given `half` is `2^(bits-1)` and `range` `2^bits - 1`. */
LOSSLESS_ALWAYS_INLINE(lossless_flac_outside)
static inline uint32_t lossless_flac_outside(uint32_t value, uint32_t half, uint32_t range)
{
    return value + half > range ? 1u : 0u;
}

/**
 * `lossless_flac_decorrelate`'s pass for one stereo `assignment`, a constant, so each is a branch-free pipelined loop.
 * Every channel's samples are already inside their coded depth (the side's is one bit more), so each sum fits in 26
 * bits and the `uint32_t` arithmetic is exact; only the samples a sum makes need the check.
 */
LOSSLESS_ALWAYS_INLINE(lossless_flac_decorrelate_pair)
LOSSLESS_INTERRUPTIBLE(lossless_flac_decorrelate_pair)
static inline uint32_t lossless_flac_decorrelate_pair(int32_t *restrict left, int32_t *restrict right,
                                                      uint32_t block_size, uint32_t assignment, uint32_t bits)
{
    const uint32_t half = 1u << (bits - 1u);
    const uint32_t range = (half << 1u) - 1u;
    uint32_t out_of_range = 0u;
    uint32_t i;

    for (i = 0u; i < block_size; i++) {
        const uint32_t channel0 = (uint32_t)left[i];
        const uint32_t channel1 = (uint32_t)right[i];
        uint32_t l = channel0;
        uint32_t r = channel1;

        if (assignment == LOSSLESS_FLAC_CHANNELS_LEFT_SIDE) {
            r = channel0 - channel1;
            out_of_range |= lossless_flac_outside(r, half, range);
        } else if (assignment == LOSSLESS_FLAC_CHANNELS_RIGHT_SIDE) {
            l = channel0 + channel1;
            out_of_range |= lossless_flac_outside(l, half, range);
        } else if (assignment == LOSSLESS_FLAC_CHANNELS_MID_SIDE) {
            /* Mid lost its low bit when it was halved; the side's low bit is it. */
            const uint32_t mid = channel0 * 2u + (channel1 & 1u);

            l = (uint32_t)lossless_asr32(lossless_i32_from_bits(mid + channel1), 1u);
            r = (uint32_t)lossless_asr32(lossless_i32_from_bits(mid - channel1), 1u);
            out_of_range |= lossless_flac_outside(l, half, range) | lossless_flac_outside(r, half, range);
        }
        left[i] = lossless_i32_from_bits(l);
        right[i] = lossless_i32_from_bits(r);
    }

    return out_of_range;
}

/**
 * Undoes the frame's stereo decorrelation in place (`left` holds channel 0, `right` channel 1, as coded) and checks
 * every final sample of every channel against `[-2^(bits-1), 2^(bits-1) - 1]`. A mono frame's samples, and an
 * independent pair's, were checked against their depth as their subframes were decoded.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_decorrelate)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_decorrelate(int32_t *restrict left, int32_t *restrict right, uint32_t block_size,
                                          uint32_t channel_assignment, uint32_t bits)
{
    uint32_t out_of_range = 0u;

    if (right == NULL) {
        return LOSSLESS_FLAC_OK;
    }

    switch (channel_assignment) {
    case LOSSLESS_FLAC_CHANNELS_LEFT_SIDE:
        out_of_range = lossless_flac_decorrelate_pair(left, right, block_size, LOSSLESS_FLAC_CHANNELS_LEFT_SIDE, bits);
        break;
    case LOSSLESS_FLAC_CHANNELS_RIGHT_SIDE:
        out_of_range = lossless_flac_decorrelate_pair(left, right, block_size, LOSSLESS_FLAC_CHANNELS_RIGHT_SIDE, bits);
        break;
    case LOSSLESS_FLAC_CHANNELS_MID_SIDE:
        out_of_range = lossless_flac_decorrelate_pair(left, right, block_size, LOSSLESS_FLAC_CHANNELS_MID_SIDE, bits);
        break;
    default:
        break;
    }

    return out_of_range != 0u ? LOSSLESS_FLAC_CORRUPT : LOSSLESS_FLAC_OK;
}

/**
 * Decodes the frame at `bytes[0..byte_len]` as `lossless_flac_decode_frame` does, writing to `*bytes_read` how far into
 * the bytes it read: its header on a header or capacity failure, else as far as its bit reader fetched.
 */
LOSSLESS_INTERRUPTIBLE(lossless_flac_decode_frame_reading)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
static uint32_t lossless_flac_decode_frame_reading(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                                   uint32_t byte_len, int32_t *out_ch0, int32_t *out_ch1,
                                                   uint32_t buffer_capacity, struct lossless_flac_frame_info *out_info,
                                                   uint32_t *bytes_read)
{
    struct lossless_flac_frame_header header;
    struct lossless_flac_reader reader;
    uint32_t status;
    uint32_t channel;
    uint32_t padding;
    uint32_t body_bytes;
    uint32_t footer;

    *bytes_read = byte_len < 16u ? byte_len : 16u;
    if (out_ch0 == NULL || out_info == NULL) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    status = lossless_flac_parse_frame_header(info, bytes, byte_len, &header);
    if (status != LOSSLESS_FLAC_OK) {
        return status;
    }
    *bytes_read = header.header_bytes;
    if (header.channels == 2u && out_ch1 == NULL) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    if ((uint32_t)header.block_size > buffer_capacity) {
        return LOSSLESS_FLAC_BUFFER_TOO_SMALL;
    }

    reader.bytes = bytes;
    reader.hi = 0u;
    reader.lo = 0u;
    reader.bits = 0u;
    reader.byte_pos = header.header_bytes;
    reader.limit = byte_len < LOSSLESS_FLAC_MAX_FRAME_BYTES ? byte_len : LOSSLESS_FLAC_MAX_FRAME_BYTES;
    reader.status = LOSSLESS_FLAC_OK;

    for (channel = 0u; channel < header.channels; channel++) {
        const uint32_t assignment = header.channel_assignment;
        const uint32_t is_side = (assignment == LOSSLESS_FLAC_CHANNELS_LEFT_SIDE && channel == 1u)
                                 || (assignment == LOSSLESS_FLAC_CHANNELS_RIGHT_SIDE && channel == 0u)
                                 || (assignment == LOSSLESS_FLAC_CHANNELS_MID_SIDE && channel == 1u);

        status = lossless_flac_decode_subframe(&reader, header.block_size, header.bits_per_sample + is_side,
                                               channel == 0u ? out_ch0 : out_ch1);
        if (status != LOSSLESS_FLAC_OK) {
            *bytes_read = reader.byte_pos;
            return status;
        }
    }

    /* Zero padding to the byte boundary (RFC 9639 9.1), then the CRC-16 of everything before the footer. */
    padding = lossless_flac_bit_position(&reader) & 7u;
    if (padding != 0u && lossless_flac_read(&reader, 8u - padding) != 0u) {
        *bytes_read = reader.byte_pos;
        return LOSSLESS_FLAC_CORRUPT;
    }
    *bytes_read = reader.byte_pos;
    body_bytes = lossless_flac_bit_position(&reader) >> 3u;
    if (body_bytes + 2u > reader.limit) {
        return LOSSLESS_FLAC_NEED_DATA;
    }
    *bytes_read = body_bytes + 2u > reader.byte_pos ? body_bytes + 2u : reader.byte_pos;
    footer = ((uint32_t)bytes[body_bytes] << 8u) | (uint32_t)bytes[body_bytes + 1u];
    if (lossless_flac_crc16(bytes, body_bytes) != footer) {
        return LOSSLESS_FLAC_CRC16_MISMATCH;
    }

    status = lossless_flac_decorrelate(out_ch0, header.channels == 2u ? out_ch1 : NULL, header.block_size,
                                       header.channel_assignment, header.bits_per_sample);
    if (status != LOSSLESS_FLAC_OK) {
        return status;
    }

    out_info->starting_sample = header.starting_sample;
    out_info->bytes_consumed = body_bytes + 2u;
    out_info->sample_rate = header.sample_rate;
    out_info->block_size = header.block_size;
    out_info->channels = header.channels;
    out_info->bits_per_sample = header.bits_per_sample;
    out_info->blocking_strategy = header.blocking_strategy;
    out_info->reserved[0] = 0u;
    out_info->reserved[1] = 0u;
    out_info->reserved[2] = 0u;

    return LOSSLESS_FLAC_OK;
}

LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_decode_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                    uint32_t byte_len, int32_t *out_ch0, int32_t *out_ch1, uint32_t buffer_capacity,
                                    struct lossless_flac_frame_info *out_info)
{
    uint32_t bytes_read;

    return lossless_flac_decode_frame_reading(info, bytes, byte_len, out_ch0, out_ch1, buffer_capacity, out_info,
                                              &bytes_read);
}

LOSSLESS_INTERRUPTIBLE(lossless_flac_find_next_header)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_find_next_header(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                        uint32_t byte_len, uint32_t start_offset, uint32_t end_offset,
                                        uint64_t min_sample, uint64_t max_sample, uint32_t blocking_strategy,
                                        uint32_t *offset_out, struct lossless_flac_frame_header *header_out)
{
    const uint32_t end = end_offset < byte_len ? end_offset : byte_len;
    uint32_t offset;

    if (lossless_flac_check_stream_info(info) != LOSSLESS_FLAC_OK || bytes == NULL || offset_out == NULL
        || header_out == NULL) {
        return LOSSLESS_FLAC_NEED_DATA;
    }

    for (offset = start_offset; offset < end; offset++) {
        struct lossless_flac_frame_header header;

        if (bytes[offset] != 0xffu
            || lossless_flac_parse_frame_header(info, bytes + offset, byte_len - offset, &header) != LOSSLESS_FLAC_OK) {
            continue;
        }
        if ((blocking_strategy <= 1u && header.blocking_strategy != blocking_strategy)
            || header.starting_sample < min_sample || header.starting_sample > max_sample) {
            continue;
        }

        *offset_out = offset;
        *header_out = header;
        return LOSSLESS_FLAC_OK;
    }

    return LOSSLESS_FLAC_NEED_DATA;
}

LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_confirm_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                     uint32_t byte_len, struct lossless_flac_budget *budget, int32_t *scratch_ch0,
                                     int32_t *scratch_ch1, uint32_t buffer_capacity)
{
    struct lossless_flac_frame_info frame;
    uint32_t bytes_read = 0u;
    uint32_t status;

    if (lossless_flac_check_stream_info(info) != LOSSLESS_FLAC_OK || bytes == NULL || scratch_ch0 == NULL
        || (info->channels == 2u && scratch_ch1 == NULL)) {
        return LOSSLESS_FLAC_UNSUPPORTED;
    }
    if (budget == NULL || budget->attempts == 0u || budget->bytes == 0u) {
        return LOSSLESS_FLAC_BUDGET_SPENT;
    }

    status = lossless_flac_decode_frame_reading(info, bytes, byte_len < budget->bytes ? byte_len : budget->bytes,
                                                scratch_ch0, scratch_ch1, buffer_capacity, &frame, &bytes_read);
    budget->attempts -= 1u;
    budget->bytes -= bytes_read < budget->bytes ? bytes_read : budget->bytes;

    return status;
}

LOSSLESS_INTERRUPTIBLE(lossless_flac_find_next_confirmed_frame)
LOSSLESS_CODE_SECTION(LOSSLESS_FLAC_CODE_SECTION)
uint32_t lossless_flac_find_next_confirmed_frame(const struct lossless_flac_stream_info *info, const uint8_t *bytes,
                                                 uint32_t byte_len, uint32_t start_offset, uint64_t min_sample,
                                                 uint64_t max_sample, uint32_t blocking_strategy,
                                                 struct lossless_flac_budget *budget, int32_t *scratch_ch0,
                                                 int32_t *scratch_ch1, uint32_t buffer_capacity, uint32_t *offset_out,
                                                 struct lossless_flac_frame_header *header_out)
{
    const uint32_t end = byte_len > start_offset && byte_len - start_offset > LOSSLESS_FLAC_MAX_FRAME_BYTES
                             ? start_offset + LOSSLESS_FLAC_MAX_FRAME_BYTES
                             : byte_len;
    uint32_t offset = start_offset;

    if (lossless_flac_check_stream_info(info) != LOSSLESS_FLAC_OK || bytes == NULL || budget == NULL
        || scratch_ch0 == NULL || (info->channels == 2u && scratch_ch1 == NULL) || buffer_capacity == 0u
        || offset_out == NULL || header_out == NULL) {
        return LOSSLESS_FLAC_NEED_DATA;
    }

    while (offset < end) {
        uint32_t candidate;
        struct lossless_flac_frame_header header;
        uint32_t status;

        if (lossless_flac_find_next_header(info, bytes, byte_len, offset, end, min_sample, max_sample,
                                           blocking_strategy, &candidate, &header)
            != LOSSLESS_FLAC_OK) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        status = lossless_flac_confirm_frame(info, bytes + candidate, byte_len - candidate, budget, scratch_ch0,
                                             scratch_ch1, buffer_capacity);
        if (status == LOSSLESS_FLAC_OK) {
            *offset_out = candidate;
            *header_out = header;
            return LOSSLESS_FLAC_OK;
        }
        if (status == LOSSLESS_FLAC_BUDGET_SPENT) {
            return LOSSLESS_FLAC_NEED_DATA;
        }
        offset = candidate + 1u;
    }

    return LOSSLESS_FLAC_NEED_DATA;
}
