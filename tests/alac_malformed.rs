// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Hand-built malformed ALAC atoms and packets: each is refused with its exact error before any
//! sample is written where the contract guarantees it, and with zero undefined behaviour under
//! signed-overflow, divide-by-zero, and shift sanitizer traps.
#![cfg(feature = "alloc")]
#![deny(unsafe_code)]

mod common;

use backspin_lossless_decoders::{
    ALAC_MAX_PACKET_BYTES, AlacConfig, AlacDecoder, AlacError, AlacPlanes,
};
use common::alac_builder::{
    AlacParams, ChannelSpec, ElementBody, EncodeOptions, PacketSpec, Prefix, audio_tag,
    encode_packet,
};
use common::frame_builder::BitWriter;
use common::signal::{Pcm, XorShift32};

/// One change to a valid 36-byte atom and the error it must produce.
struct AtomCase {
    name: &'static str,
    change: fn(&mut Vec<u8>),
    expected: AlacError,
}

const ATOM_CASES: [AtomCase; 15] = [
    AtomCase {
        name: "35 bytes",
        change: |atom| {
            atom.truncate(35);
            atom[3] = 35;
        },
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "41 bytes",
        change: |atom| {
            atom.extend_from_slice(&[0; 5]);
            atom[3] = 41;
        },
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "a size that isn't its length",
        change: |atom| atom[3] = 40,
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "another box type",
        change: |atom| atom[4..8].copy_from_slice(b"mp4a"),
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "a nonzero version",
        change: |atom| atom[8] = 1,
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "a nonzero compatible version",
        change: |atom| atom[16] = 1,
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "a frame length of 0",
        change: |atom| atom[12..16].copy_from_slice(&0_u32.to_be_bytes()),
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "a frame length of 65,536 (past default cap)",
        change: |atom| atom[12..16].copy_from_slice(&65_536_u32.to_be_bytes()),
        expected: AlacError::Unsupported,
    },
    AtomCase {
        name: "kb 32",
        change: |atom| atom[20] = 32,
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "20 bits",
        change: |atom| atom[17] = 20,
        expected: AlacError::Unsupported,
    },
    AtomCase {
        name: "3 channels",
        change: |atom| atom[21] = 3,
        expected: AlacError::Unsupported,
    },
    AtomCase {
        name: "0 channels",
        change: |atom| atom[21] = 0,
        expected: AlacError::Unsupported,
    },
    AtomCase {
        name: "0 Hz sample rate",
        change: |atom| atom[32..36].copy_from_slice(&0_u32.to_be_bytes()),
        expected: AlacError::InvalidHeader,
    },
    AtomCase {
        name: "7,999 Hz sample rate (below 8 kHz)",
        change: |atom| atom[32..36].copy_from_slice(&7_999_u32.to_be_bytes()),
        expected: AlacError::Unsupported,
    },
    AtomCase {
        name: "384,001 Hz sample rate (above 384 kHz)",
        change: |atom| atom[32..36].copy_from_slice(&384_001_u32.to_be_bytes()),
        expected: AlacError::Unsupported,
    },
];

#[test]
fn should_refuse_every_malformed_atom() {
    for case in &ATOM_CASES {
        // Arrange
        let mut atom = AlacParams::new(4096, 16, 2, 44_100).atom();
        (case.change)(&mut atom);

        // Act
        let result = AlacConfig::parse(&atom);

        // Assert
        assert_eq!(result.err(), Some(case.expected), "{}", case.name);
    }
}

#[test]
fn should_accept_standard_alac_sample_rates_and_40_byte_atom() {
    for rate in [
        8_000_u32, 22_050, 32_000, 44_100, 48_000, 88_200, 96_000, 192_000, 384_000,
    ] {
        // Arrange
        let mut atom = AlacParams::new(65_535, 24, 1, rate).atom();
        atom.extend_from_slice(&[0xab; 4]);
        atom[3] = 40;

        // Act
        let config = AlacConfig::parse(&atom).expect("valid 40-byte atom");

        // Assert
        assert_eq!(
            (
                config.frame_length(),
                config.bit_depth(),
                config.channels(),
                config.sample_rate()
            ),
            (65_535, 24, 1, rate)
        );
    }
}

fn music_frames(params: &AlacParams, frames: usize) -> Vec<[i32; 2]> {
    Pcm::music(
        params.sample_rate,
        params.channels,
        params.bit_depth,
        frames,
        31,
    )
    .stereo_frames()
}

/// One change to a valid packet's spec and the error it must produce.
struct PacketCase {
    name: &'static str,
    bits: u8,
    channels: u8,
    change: fn(&mut PacketSpec),
    expected: AlacError,
}

fn first_channel(spec: &mut PacketSpec) -> &mut ChannelSpec {
    match &mut spec.body {
        ElementBody::Compressed { channels, .. } => &mut channels[0],
        ElementBody::Verbatim { .. } => panic!("the case's packet is compressed"),
    }
}

const PACKET_CASES: [PacketCase; 16] = [
    PacketCase {
        name: "a packet saying more samples than the frame length",
        bits: 16,
        channels: 2,
        change: |spec| spec.num_samples = Some(4097),
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a packet saying 70,000 samples",
        bits: 24,
        channels: 2,
        change: |spec| spec.num_samples = Some(70_000),
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a packet saying 0 samples",
        bits: 16,
        channels: 2,
        change: |spec| spec.num_samples = Some(0),
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a packet saying 2^32 - 1 samples",
        bits: 24,
        channels: 1,
        change: |spec| spec.num_samples = Some(u32::MAX),
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a zero denominator shift with 1 coefficient",
        bits: 16,
        channels: 2,
        change: |spec| {
            let channel = first_channel(spec);
            channel.coefs.truncate(1);
            channel.den_shift = 0;
        },
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a zero denominator shift with 30 coefficients",
        bits: 24,
        channels: 1,
        change: |spec| {
            let channel = first_channel(spec);
            channel.coefs = vec![1; 30];
            channel.den_shift = 0;
        },
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "mode 1",
        bits: 16,
        channels: 2,
        change: |spec| first_channel(spec).mode = 1,
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "mode 14",
        bits: 24,
        channels: 2,
        change: |spec| first_channel(spec).mode = 14,
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "shifted bytes in a 16-bit stream",
        bits: 16,
        channels: 2,
        change: |spec| {
            if let ElementBody::Compressed { bytes_shifted, .. } = &mut spec.body {
                *bytes_shifted = 1;
            }
        },
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "3 shifted bytes in a 24-bit stream",
        bits: 24,
        channels: 1,
        change: |spec| {
            if let ElementBody::Compressed { bytes_shifted, .. } = &mut spec.body {
                *bytes_shifted = 3;
            }
        },
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a mix shift of 32",
        bits: 16,
        channels: 2,
        change: |spec| {
            if let ElementBody::Compressed {
                mix_bits, mix_res, ..
            } = &mut spec.body
            {
                *mix_bits = 32;
                *mix_res = 1;
            }
        },
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a nonzero unused header field",
        bits: 16,
        channels: 2,
        change: |spec| spec.unused = 1,
        expected: AlacError::Corrupt,
    },
    PacketCase {
        name: "a single channel in a stereo stream",
        bits: 16,
        channels: 2,
        change: |spec| spec.tag = 0,
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a channel pair in a mono stream",
        bits: 16,
        channels: 1,
        change: |spec| spec.tag = 1,
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "a low-frequency element",
        bits: 16,
        channels: 1,
        change: |spec| spec.tag = 3,
        expected: AlacError::Unsupported,
    },
    PacketCase {
        name: "an end element before any audio",
        bits: 16,
        channels: 1,
        change: |spec| spec.tag = 7,
        expected: AlacError::Corrupt,
    },
];

/// Decodes `payload` into canary-filled planes of `capacity`, returning the result and whether
/// every canary held.
fn decode_with_canaries(
    params: &AlacParams,
    payload: &[u8],
    capacity: usize,
) -> (Result<usize, AlacError>, bool) {
    let config = AlacConfig::parse(&params.atom()).expect("a valid atom");
    let mut left = vec![0x1111_1111_i32; capacity];
    let mut right = vec![0x2222_2222_i32; capacity];
    let mut shift = vec![0x3333_3333_u32; capacity];
    let result = config
        .decode_packet_into(
            payload,
            AlacPlanes {
                left: &mut left,
                right: Some(&mut right),
                shift: Some(&mut shift),
            },
        )
        .map(|info| info.samples);
    let untouched = left.iter().all(|&sample| sample == 0x1111_1111)
        && right.iter().all(|&sample| sample == 0x2222_2222)
        && shift.iter().all(|&word| word == 0x3333_3333);

    (result, untouched)
}

#[test]
fn should_refuse_every_malformed_packet_and_write_no_sample() {
    for case in &PACKET_CASES {
        // Arrange
        let params = AlacParams::new(4096, case.bits, case.channels, 44_100);
        let mut spec = encode_packet(&params, &music_frames(&params, 4096), &EncodeOptions::new());
        (case.change)(&mut spec);
        let payload = spec.build(&params);

        // Act
        let (result, untouched) = decode_with_canaries(&params, &payload, 4096);

        // Assert
        assert_eq!(result, Err(case.expected), "{}", case.name);
        assert!(untouched, "{}: no sample written", case.name);
    }
}

#[test]
fn should_write_no_sample_when_the_buffers_hold_less_than_the_frame_length() {
    // Arrange
    let params = AlacParams::new(4096, 16, 2, 44_100);
    let payload =
        encode_packet(&params, &music_frames(&params, 100), &EncodeOptions::new()).build(&params);

    // Act
    let (result, untouched) = decode_with_canaries(&params, &payload, 4095);

    // Assert
    assert_eq!(result, Err(AlacError::Unsupported));
    assert!(untouched, "no sample written");
}

#[test]
fn should_refuse_a_missing_plane_the_stream_needs() {
    // Arrange
    let stereo = AlacParams::new(4096, 16, 2, 44_100);
    let deep = AlacParams::new(4096, 24, 1, 44_100);
    let mut left = vec![0; 4096];

    // Act
    let no_right = AlacConfig::parse(&stereo.atom())
        .expect("a valid atom")
        .decode_packet_into(
            &encode_packet(&stereo, &music_frames(&stereo, 4096), &EncodeOptions::new())
                .build(&stereo),
            AlacPlanes {
                left: &mut left,
                right: None,
                shift: None,
            },
        );
    let no_shift = AlacConfig::parse(&deep.atom())
        .expect("a valid atom")
        .decode_packet_into(
            &encode_packet(&deep, &music_frames(&deep, 4096), &EncodeOptions::new()).build(&deep),
            AlacPlanes {
                left: &mut left,
                right: None,
                shift: None,
            },
        );

    // Assert
    assert_eq!(no_right.err(), Some(AlacError::Unsupported));
    assert_eq!(no_shift.err(), Some(AlacError::Unsupported));
}

#[test]
fn should_refuse_compressed_audio_but_decode_verbatim_audio_when_kb_is_0() {
    // Arrange
    let coded = AlacParams::new(4096, 16, 2, 44_100);
    let params = AlacParams {
        pb: 0,
        mb: 0,
        kb: 0,
        ..coded
    };
    let frames = music_frames(&params, 4096);
    let compressed = encode_packet(&coded, &frames, &EncodeOptions::new().with_order(0));
    let verbatim = PacketSpec {
        body: ElementBody::Verbatim {
            bytes_shifted: 0,
            samples: frames.clone(),
        },
        ..compressed.clone()
    };
    let config = AlacConfig::parse(&params.atom()).expect("kb 0 is a verbatim-only stream's");
    let mut decoder = AlacDecoder::new(config);

    // Act
    let compressed_result = decoder.decode_packet(&compressed.build(&coded));
    let verbatim_result = decoder.decode_packet(&verbatim.build(&params));

    // Assert
    assert_eq!(compressed_result.err(), Some(AlacError::Unsupported));
    assert_eq!(verbatim_result.map(|info| info.samples), Ok(4096));
    let (left, right): (Vec<i32>, Vec<i32>) = frames.iter().map(|&[l, r]| (l, r)).unzip();
    assert_eq!(decoder.left_plane(), left.as_slice());
    assert_eq!(decoder.right_plane(), right.as_slice());
}

/// Folded values that drive the adaptive history, at the largest multiplier (`pb` 255, `pb_factor`
/// 7), wrapping to `0x4000_005c` after the last: past 2^30, where `(mb << 2) < 512` would wrap and
/// start a zero run whose Rice parameter exceeds 31.
const HISTORY_PAST_2_30: [u32; 47] = [
    62_652, 61_235, 63_234, 65_332, 60_395, 60_593, 64_389, 60_771, 62_995, 64_774, 60_475, 64_156,
    61_758, 60_307, 60_704, 63_552, 63_425, 60_572, 61_971, 60_743, 64_514, 63_477, 60_484, 64_632,
    61_014, 61_828, 65_166, 65_139, 64_775, 60_506, 64_727, 64_796, 63_249, 60_406, 61_811, 60_381,
    64_560, 61_090, 62_372, 63_433, 61_181, 64_429, 60_964, 64_676, 62_527, 64_589, 10_494,
];

#[test]
fn should_start_no_zero_run_when_the_history_wraps_past_2_30() {
    // Arrange
    let params = AlacParams {
        pb: 255,
        mb: 255,
        ..AlacParams::new(4096, 16, 1, 44_100)
    };
    let mut residuals: Vec<i32> = HISTORY_PAST_2_30
        .iter()
        .map(|&folded| {
            if folded % 2 == 0 {
                (folded / 2) as i32
            } else {
                -(folded.div_ceil(2) as i32)
            }
        })
        .collect();
    residuals.extend([0, 0, 0]);
    let payload = PacketSpec::compressed(
        &params,
        vec![ChannelSpec {
            pb_factor: 7,
            ..ChannelSpec::plain(residuals.clone())
        }],
    )
    .build(&params);
    let mut decoder = AlacDecoder::new(AlacConfig::parse(&params.atom()).expect("a valid atom"));

    // Act
    let info = decoder.decode_packet(&payload);

    // Assert
    assert_eq!(info.map(|info| info.samples), Ok(residuals.len()));
    assert_eq!(
        &decoder.left_plane()[..residuals.len()],
        residuals.as_slice()
    );
}

#[test]
fn should_refuse_a_zero_run_past_the_packet_as_corrupt() {
    // Arrange: 16 silent samples code one zero run of 15, which a packet saying 4 samples can't
    // hold.
    let params = AlacParams::new(4096, 16, 1, 44_100);
    let mut spec = PacketSpec::compressed(&params, vec![ChannelSpec::plain(vec![0; 16])]);
    spec.num_samples = Some(4);
    let payload = spec.build(&params);

    // Act
    let (result, _) = decode_with_canaries(&params, &payload, 4096);

    // Assert
    assert_eq!(result, Err(AlacError::Corrupt));
}

#[test]
fn should_decode_a_zero_run_that_ends_the_packet_exactly() {
    // Arrange
    let params = AlacParams::new(4096, 16, 1, 44_100);
    let payload =
        PacketSpec::compressed(&params, vec![ChannelSpec::plain(vec![0; 16])]).build(&params);
    let config = AlacConfig::parse(&params.atom()).expect("a valid atom");
    let mut left = vec![0x1111_1111_i32; 4096];

    // Act
    let info = config.decode_packet_into(
        &payload,
        AlacPlanes {
            left: &mut left,
            right: None,
            shift: None,
        },
    );

    // Assert
    assert_eq!(info.map(|info| info.samples), Ok(16));
    assert_eq!(left[..16], [0; 16]);
    assert!(
        left[16..].iter().all(|&sample| sample == 0x1111_1111),
        "no sample past the run written"
    );
}

#[test]
fn should_refuse_every_truncation_of_a_packet_before_its_audio_ends() {
    for (bits, channels, bytes_shifted) in [(16_u8, 2_u8, 0_u8), (24, 2, 1), (24, 1, 2)] {
        // Arrange
        let params = AlacParams::new(4096, bits, channels, 44_100);
        let payload = encode_packet(
            &params,
            &music_frames(&params, 4096),
            &EncodeOptions {
                bytes_shifted,
                ..EncodeOptions::new()
            },
        )
        .build(&params);
        let config = AlacConfig::parse(&params.atom()).expect("a valid atom");
        let mut decoder = AlacDecoder::new(config);
        let whole = decoder
            .decode_packet(&payload)
            .expect("the whole packet decodes");

        for len in 0..payload.len() {
            // Act
            let result = decoder.decode_packet(&payload[..len]);

            // Assert
            if len < whole.bytes_consumed {
                assert_eq!(
                    result.err(),
                    Some(AlacError::NeedData),
                    "{bits}-bit, {len} bytes"
                );
            } else {
                assert_eq!(
                    result.map(|info| info.samples),
                    Ok(4096),
                    "{bits}-bit, {len} bytes"
                );
            }
        }
    }
}

#[test]
fn should_survive_a_thousand_byte_mutations() {
    // Arrange
    let mut random = XorShift32::new(0x00a1_ac00);
    let cases = [
        AlacParams::new(4096, 16, 2, 44_100),
        AlacParams::new(4608, 24, 2, 48_000),
        AlacParams::new(8192, 24, 1, 96_000),
    ];
    let valid: Vec<(AlacParams, Vec<u8>)> = cases
        .iter()
        .map(|params| {
            let options = EncodeOptions {
                bytes_shifted: u8::from(params.bit_depth == 24),
                mix_bits: 2,
                mix_res: 1,
                ..EncodeOptions::new().with_order(12)
            };
            let frames = music_frames(params, params.frame_length as usize);
            (
                *params,
                encode_packet(params, &frames, &options).build(params),
            )
        })
        .collect();

    for round in 0..1000_u32 {
        let (params, packet) = &valid[round as usize % valid.len()];
        let mut mutated = packet.clone();
        for _ in 0..1 + random.next_u32() % 4 {
            let at = random.next_u32() as usize % mutated.len();
            mutated[at] ^= 1 << (random.next_u32() % 8);
        }
        if random.next_u32().is_multiple_of(8) {
            mutated.truncate(random.next_u32() as usize % mutated.len());
        }
        let config = AlacConfig::parse(&params.atom()).expect("a valid atom");

        // Act
        let result = AlacDecoder::new(config).decode_packet(&mutated);

        // Assert
        if let Ok(info) = result {
            assert!(
                info.samples >= 1 && info.samples <= params.frame_length as usize,
                "round {round}"
            );
            assert!(info.bytes_consumed <= mutated.len(), "round {round}");
        }
    }
}

#[test]
fn should_read_a_packets_sample_count_past_its_filler_and_data_without_decoding_it() {
    // Arrange
    let params = AlacParams::new(4096, 24, 2, 48_000);
    let config = AlacConfig::parse(&params.atom()).expect("a valid atom");
    let whole = encode_packet(&params, &music_frames(&params, 4096), &EncodeOptions::new());
    let mut short = encode_packet(&params, &music_frames(&params, 777), &EncodeOptions::new());
    short.prefix = vec![
        Prefix::Fill(vec![0xa5; 20]),
        Prefix::Data {
            align: true,
            bytes: vec![1, 2, 3],
        },
    ];
    let short_bytes = short.build(&params);
    let mut broken = whole.clone();
    broken.unused = 1;

    // Act
    let counts = [
        config.packet_samples(&whole.build(&params)),
        config.packet_samples(&short_bytes),
        config.packet_samples(&short_bytes[..26]),
        config.packet_samples(&broken.build(&params)),
    ];

    // Assert
    assert_eq!(
        counts,
        [
            Ok(4096),
            Ok(777),
            Err(AlacError::NeedData),
            Err(AlacError::Corrupt)
        ]
    );
}

#[test]
fn should_exit_early_without_clobbering_tail_on_truncated_65535_sample_alac_packets() {
    const SENTINEL_PCM: i32 = 0x5a5a_5a5a;
    const SENTINEL_SHIFT: u32 = 0x7777_7777;

    // 1. Truncated 65,535-sample 16-bit mono verbatim packet.
    let verb_params = AlacParams::new(65_535, 16, 1, 48_000);
    let verb_cfg = AlacConfig::parse(&verb_params.atom()).expect("valid 65,535 atom");
    let mut verb_writer = BitWriter::default();
    verb_writer.write(u64::from(audio_tag(1)), 3);
    verb_writer.write(0, 4); // instance
    verb_writer.write(0, 12); // unused
    verb_writer.write(0, 1); // has_size = 0 -> frame_length (65,535)
    verb_writer.write(0, 2); // bytes_shifted = 0
    verb_writer.write(1, 1); // escape (verbatim)
    verb_writer.write_signed(123, 16); // only 1 sample present
    verb_writer.pad_to_byte(false);

    let mut left = vec![SENTINEL_PCM; 65_535];
    let verb_result = verb_cfg.decode_packet_into(
        &verb_writer.into_bytes(),
        AlacPlanes {
            left: &mut left,
            right: None,
            shift: None,
        },
    );

    assert_eq!(verb_result, Err(AlacError::NeedData));
    assert_eq!(left[0], 123, "verbatim loop entered");
    assert_eq!(left[65_534], SENTINEL_PCM, "verbatim tail sentinel held");

    // 2. Truncated 65,535-sample 24-bit mono shifted packet (bytes_shifted = 1).
    let shift_params = AlacParams::new(65_535, 24, 1, 96_000);
    let shift_cfg = AlacConfig::parse(&shift_params.atom()).expect("valid 24-bit 65,535 atom");
    let mut shift_writer = BitWriter::default();
    shift_writer.write(u64::from(audio_tag(1)), 3);
    shift_writer.write(0, 4); // instance
    shift_writer.write(0, 12); // unused
    shift_writer.write(0, 1); // has_size = 0 -> 65,535
    shift_writer.write(1, 2); // bytes_shifted = 1 (8 shifted bits/sample)
    shift_writer.write(0, 1); // compressed
    shift_writer.write(0, 8); // mix_bits
    shift_writer.write(0, 8); // mix_res
    shift_writer.write(0, 4); // mode = 0
    shift_writer.write(0, 4); // den_shift = 0
    shift_writer.write(4, 3); // pb_factor = 4
    shift_writer.write(0, 5); // num_coefs = 0
    shift_writer.write(0xaa, 8); // only 1 shifted byte present
    shift_writer.pad_to_byte(false);

    let mut shift_left = vec![SENTINEL_PCM; 65_535];
    let mut shift_buf = vec![SENTINEL_SHIFT; 65_535];
    let shift_result = shift_cfg.decode_packet_into(
        &shift_writer.into_bytes(),
        AlacPlanes {
            left: &mut shift_left,
            right: None,
            shift: Some(&mut shift_buf),
        },
    );

    assert_eq!(shift_result, Err(AlacError::NeedData));
    assert_eq!(shift_buf[0], 0xaa, "shifted loop entered");
    assert_eq!(
        shift_buf[65_534], SENTINEL_SHIFT,
        "shifted tail sentinel held"
    );
    assert_eq!(shift_left[65_534], SENTINEL_PCM, "PCM tail sentinel held");
}

#[test]
fn should_refuse_packets_exceeding_alac_max_packet_bytes() {
    let params = AlacParams::new(4096, 16, 1, 44_100);
    let config = AlacConfig::parse(&params.atom()).expect("valid atom");
    let mut decoder = AlacDecoder::new(config);
    let oversized = vec![0_u8; ALAC_MAX_PACKET_BYTES + 1];

    assert_eq!(
        config.packet_samples(&oversized),
        Err(AlacError::Unsupported)
    );
    assert_eq!(
        decoder.decode_packet(&oversized),
        Err(AlacError::Unsupported)
    );
}

#[test]
fn should_refuse_truncated_filler_and_data_elements() {
    let params = AlacParams::new(64, 16, 1, 48_000);
    let config = AlacConfig::parse(&params.atom()).expect("valid atom");
    let mut decoder = AlacDecoder::new(config);

    // 1. FIL short count (count=4, only 1 byte follows)
    let mut fil_short = BitWriter::default();
    fil_short.write(6, 3); // ID_FIL
    fil_short.write(4, 4); // 4 bytes
    fil_short.write(0xaa, 8);
    fil_short.pad_to_byte(false);

    // 2. FIL extended count (count=15, truncated before extension byte)
    let mut fil_ext_hdr = BitWriter::default();
    fil_ext_hdr.write(6, 3); // ID_FIL
    fil_ext_hdr.write(15, 4); // extended count follows (missing)
    fil_ext_hdr.pad_to_byte(false);

    // 3. FIL extended count (count=15 + ext=10 -> 24 bytes, only 2 bytes follow)
    let mut fil_ext_body = BitWriter::default();
    fil_ext_body.write(6, 3);
    fil_ext_body.write(15, 4);
    fil_ext_body.write(10, 8);
    fil_ext_body.write_bytes(&[0x55; 2]);
    fil_ext_body.pad_to_byte(false);

    // 4. DSE unaligned short count (count=8, only 1 byte follows)
    let mut dse_short = BitWriter::default();
    dse_short.write(4, 3); // ID_DSE
    dse_short.write(0, 4); // instance
    dse_short.write(0, 1); // align = 0
    dse_short.write(8, 8); // 8 bytes
    dse_short.write(0x11, 8);

    // 5. DSE aligned extended count (count=255 + ext=4 -> 259 bytes, only 10 bytes follow)
    let mut dse_ext = BitWriter::default();
    dse_ext.write(4, 3); // ID_DSE
    dse_ext.write(0, 4); // instance
    dse_ext.write(1, 1); // align = 1
    dse_ext.write(255, 8);
    dse_ext.write(4, 8);
    dse_ext.pad_to_byte(false);
    dse_ext.write_bytes(&[0x22; 10]);

    let cases = [
        ("truncated FIL short", fil_short.into_bytes()),
        ("truncated FIL ext header", fil_ext_hdr.into_bytes()),
        ("truncated FIL ext body", fil_ext_body.into_bytes()),
        ("truncated DSE short", dse_short.into_bytes()),
        ("truncated DSE extended", dse_ext.into_bytes()),
    ];

    for (name, bytes) in cases {
        assert_eq!(
            config.packet_samples(&bytes),
            Err(AlacError::NeedData),
            "{name}: packet_samples"
        );
        assert_eq!(
            decoder.decode_packet(&bytes),
            Err(AlacError::NeedData),
            "{name}: decode_packet"
        );
    }
}

#[test]
fn should_handle_65535_zero_run_boundary() {
    let params = AlacParams::new(65_535, 16, 1, 44_100);
    let config = AlacConfig::parse(&params.atom()).expect("valid 65,535 atom");
    let mut decoder = AlacDecoder::new(config);

    // Valid 65,535-sample all-zero packet: sample 0 is 0 (triggers mb < 128), followed by an
    // escaped 16-bit zero-run of 65,534 zeros filling the remaining samples exactly.
    let valid_payload =
        PacketSpec::compressed(&params, vec![ChannelSpec::plain(vec![0; 65_535])]).build(&params);
    let decoded_info = decoder
        .decode_packet(&valid_payload)
        .expect("65,534-sample zero-run in 65,535-sample packet decodes");

    assert_eq!(decoded_info.samples, 65_535);
    assert!(decoder.left_plane()[..65_535].iter().all(|&s| s == 0));

    // Escaped zero-run of 65,535 (0xffff) after sample 0 exceeds remaining 65,534 samples and
    // must be rejected as Corrupt.
    let mut overflow = BitWriter::default();
    overflow.write(u64::from(audio_tag(1)), 3);
    overflow.write(0, 4); // instance
    overflow.write(0, 12); // unused
    overflow.write(0, 1); // has_size = 0 -> 65,535
    overflow.write(0, 2); // bytes_shifted = 0
    overflow.write(0, 1); // compressed
    overflow.write(0, 8); // mix_bits
    overflow.write(0, 8); // mix_res
    overflow.write(0, 4); // mode = 0
    overflow.write(0, 4); // den_shift = 0
    overflow.write(4, 3); // pb_factor = 4
    overflow.write(0, 5); // num_coefs = 0
    // Sample 0 = 0 (mb=10 -> k=1: unary 0 -> single 0 bit; mb becomes 10 < 128 -> zero-run).
    overflow.write(0, 1);
    // Escaped zero-run of 65,535: 9 ones + 16-bit 0xffff.
    overflow.write(0x1ff, 9);
    overflow.write(65_535, 16);
    overflow.write(7, 3); // END
    overflow.pad_to_byte(false);

    assert_eq!(
        decoder.decode_packet(&overflow.into_bytes()),
        Err(AlacError::Corrupt)
    );
}
