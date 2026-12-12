// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! FLAC decoder tests:
//! - Self-contained default tests against embedded `ffmpeg`-encoded streams, RFC 9639 frame-header
//!   parsing rules across all sample rates / bit depths / block sizes, and 65,535-sample /
//!   partition-order-15 edge cases.
//! - Ignored differential oracle tests (`cargo test -- --ignored`) verifying 0-bit agreement with
//!   live `ffmpeg` encoding across compression levels, channel modes, sample rates, and block sizes.
#![cfg(feature = "alloc")]
#![deny(unsafe_code)]

mod common;

use backspin_lossless_decoders::{BlockingStrategy, FlacDecoder, FlacError, FlacStreamInfo};
use common::ffmpeg::EncodedFlac;
use common::frame_builder::{
    FrameSpec, HeaderSpec, Partition, Prediction, Residual, Subframe, stream_info_bytes,
};
use common::signal::{Pcm, WaveSpec, fnv1a_i32};
use common::vectors::FLAC_VECTORS;

#[test]
fn should_decode_all_embedded_real_flac_streams_to_exact_pcm() {
    for vector in FLAC_VECTORS {
        // Arrange
        let expected = Pcm::integer_wave(WaveSpec {
            sample_rate: vector.sample_rate,
            channels: vector.channels,
            bits: vector.bits,
            frames: vector.frames,
            seed: vector.seed,
            silent_all: vector.silent_all,
            silence_slice: vector.silence_slice,
            dither_bits: vector.dither_bits,
            wasted_bits: vector.wasted_bits,
        });
        assert_eq!(
            fnv1a_i32(&expected.samples),
            vector.pcm_fnv1a,
            "{}: reference PCM digest",
            vector.name
        );
        let encoded = vector.encoded();

        // Act
        let (decoded, frames) = encoded.decode_all();

        // Assert
        assert_eq!(
            decoded.len(),
            expected.samples.len(),
            "{}: sample count",
            vector.name
        );
        assert_eq!(
            fnv1a_i32(&decoded),
            vector.pcm_fnv1a,
            "{}: decoded PCM digest",
            vector.name
        );
        let first_diff = decoded
            .iter()
            .zip(&expected.samples)
            .position(|(got, want)| got != want);
        assert_eq!(first_diff, None, "{}: first differing sample", vector.name);
        let mut next_sample = 0_u64;
        for frame in &frames {
            assert_eq!(frame.starting_sample, next_sample, "{}", vector.name);
            assert_eq!(frame.sample_rate, vector.sample_rate, "{}", vector.name);
            assert_eq!(frame.channels, vector.channels, "{}", vector.name);
            assert_eq!(frame.bits_per_sample, vector.bits, "{}", vector.name);
            next_sample += frame.block_size as u64;
        }
        assert_eq!(next_sample, vector.frames as u64, "{}", vector.name);
    }
}

#[test]
fn should_decode_a_65535_sample_block() {
    // Arrange
    let info = FlacStreamInfo::parse(&stream_info_bytes(65_535, 65_535, 96_000, 1, 24, 65_535))
        .expect("65,535-sample STREAMINFO is valid");
    let samples: Vec<i64> = (0..65_535_i64).map(|i| ((i % 257) - 128) * 1024).collect();
    let frame = FrameSpec::new(
        HeaderSpec::new(65_535, 0),
        vec![Subframe::fixed(24, &samples, 1, 12)],
    )
    .build();
    let mut decoder = FlacDecoder::new(info);

    // Act
    let decoded = decoder
        .decode_frame(&frame)
        .expect("65,535-sample frame decodes");

    // Assert
    assert_eq!(decoded.block_size, 65_535);
    assert!(
        decoder.left_plane()[..65_535]
            .iter()
            .zip(&samples)
            .all(|(&got, &want)| i64::from(got) == want)
    );
}

#[test]
fn should_decode_rice_partition_order_15() {
    // Arrange: a 32,768-sample 16-bit mono frame of 32,768 1-sample partitions.
    let info = FlacStreamInfo::parse(&stream_info_bytes(32_768, 32_768, 48_000, 1, 16, 32_768))
        .expect("32,768-sample STREAMINFO is valid");
    let samples: Vec<i64> = (0..32_768_i64).map(|i| (i * 17 % 200) - 100).collect();
    let partitions = samples
        .iter()
        .enumerate()
        .map(|(i, &value)| Partition::Rice {
            parameter: 4 + (i % 5) as u32,
            values: vec![value],
        })
        .collect();
    let frame = FrameSpec::new(
        HeaderSpec::new(32_768, 0),
        vec![Subframe::new(
            16,
            Prediction::Fixed {
                order: 0,
                warmup: Vec::new(),
                residual: Residual {
                    rice2: false,
                    partition_order: 15,
                    partitions,
                },
            },
        )],
    )
    .build();
    let mut decoder = FlacDecoder::new(info);

    // Act
    let decoded = decoder
        .decode_frame(&frame)
        .expect("partition order 15 decodes");

    // Assert
    assert_eq!(decoded.block_size, 32_768);
    assert!(
        decoder.left_plane()[..32_768]
            .iter()
            .zip(&samples)
            .all(|(&got, &want)| i64::from(got) == want)
    );
}

/// One header and the RFC 9639 verdict on it: `Ok((starting_sample, block_size))` when valid, else
/// the exact error.
struct HeaderCase {
    name: &'static str,
    info: FlacStreamInfo,
    bytes: Vec<u8>,
    expected: Result<(u64, u16), FlacError>,
}

fn stream(
    sample_rate: u32,
    channels: u8,
    bits: u8,
    min_block_size: u16,
    max_block_size: u16,
) -> FlacStreamInfo {
    FlacStreamInfo::parse(&stream_info_bytes(
        min_block_size,
        max_block_size,
        sample_rate,
        channels,
        bits,
        0,
    ))
    .expect("valid STREAMINFO")
}

fn header(edit: impl FnOnce(&mut HeaderSpec)) -> Vec<u8> {
    let mut spec = HeaderSpec::new(4096, 1);
    spec.number = 3;
    edit(&mut spec);
    spec.bytes()
}

fn header_cases() -> Vec<HeaderCase> {
    let s44 = stream(44_100, 2, 16, 4096, 4096);
    let s48 = stream(48_000, 2, 16, 4096, 4096);
    let s48_24 = stream(48_000, 2, 24, 4096, 4608);
    let s96 = stream(96_000, 2, 24, 4096, 65_535);
    let s88 = stream(88_200, 2, 16, 4096, 4096);
    let s192 = stream(192_000, 2, 24, 4096, 16_384);
    let s176 = stream(176_400, 2, 24, 4096, 16_384);
    let s8k = stream(8_000, 1, 8, 4096, 4096);
    let s22k = stream(22_050, 2, 12, 4096, 4096);
    let s32k = stream(32_000, 2, 20, 4096, 4096);
    let s655k = stream(655_350, 1, 16, 4096, 4096);
    let mono = stream(44_100, 1, 16, 4096, 4096);
    let mixed = stream(44_100, 2, 16, 1024, 4096);
    let three_frames = Ok((3 * 4096, 4096));
    let case = |name, info, bytes, expected| HeaderCase {
        name,
        info,
        bytes,
        expected,
    };

    vec![
        case(
            "inherited rate and depth (codes 0)",
            s44,
            header(|_| {}),
            three_frames,
        ),
        case(
            "rate code 1 spells 88.2 kHz",
            s88,
            header(|h| h.rate_code = 1),
            three_frames,
        ),
        case(
            "rate code 2 spells 176.4 kHz",
            s176,
            header(|h| h.rate_code = 2),
            three_frames,
        ),
        case(
            "rate code 3 spells 192 kHz",
            s192,
            header(|h| h.rate_code = 3),
            three_frames,
        ),
        case(
            "rate code 4 spells 8 kHz",
            s8k,
            header(|h| {
                h.channel_assignment = 0;
                h.rate_code = 4;
                h.size_code = 1;
            }),
            three_frames,
        ),
        case(
            "rate code 6 spells 22.05 kHz with 12-bit depth code 2",
            s22k,
            header(|h| {
                h.rate_code = 6;
                h.size_code = 2;
            }),
            three_frames,
        ),
        case(
            "rate code 8 spells 32 kHz with 20-bit depth code 5",
            s32k,
            header(|h| {
                h.rate_code = 8;
                h.size_code = 5;
            }),
            three_frames,
        ),
        case(
            "rate code 9 spells 44.1 kHz",
            s44,
            header(|h| h.rate_code = 9),
            three_frames,
        ),
        case(
            "rate code 10 on a 44.1 kHz stream mismatches STREAMINFO",
            s44,
            header(|h| h.rate_code = 10),
            Err(FlacError::Unsupported),
        ),
        case(
            "rate code 10 spells 48 kHz",
            s48,
            header(|h| h.rate_code = 10),
            three_frames,
        ),
        case(
            "rate code 11 spells 96 kHz",
            s96,
            header(|h| h.rate_code = 11),
            three_frames,
        ),
        case(
            "rate code 12, 48 kHz in kHz",
            s48,
            header(|h| {
                h.rate_code = 12;
                h.rate_extra = vec![48];
            }),
            three_frames,
        ),
        case(
            "rate code 12 can't spell 44.1 kHz",
            s44,
            header(|h| {
                h.rate_code = 12;
                h.rate_extra = vec![44];
            }),
            Err(FlacError::Unsupported),
        ),
        case(
            "rate code 13, 44,100 in Hz",
            s44,
            header(|h| {
                h.rate_code = 13;
                h.rate_extra = 44_100_u16.to_be_bytes().to_vec();
            }),
            three_frames,
        ),
        case(
            "rate code 14, 4,800 in tens of Hz",
            s48,
            header(|h| {
                h.rate_code = 14;
                h.rate_extra = 4800_u16.to_be_bytes().to_vec();
            }),
            three_frames,
        ),
        case(
            "rate code 14, maximum 655,350 Hz",
            s655k,
            header(|h| {
                h.channel_assignment = 0;
                h.rate_code = 14;
                h.rate_extra = 65_535_u16.to_be_bytes().to_vec();
            }),
            three_frames,
        ),
        case(
            "rate code 15 is invalid",
            s44,
            header(|h| h.rate_code = 15),
            Err(FlacError::InvalidSync),
        ),
        case(
            "depth code 4 spells 16 bits",
            s44,
            header(|h| h.size_code = 4),
            three_frames,
        ),
        case(
            "depth code 6 on a 16-bit stream",
            s44,
            header(|h| h.size_code = 6),
            Err(FlacError::Unsupported),
        ),
        case(
            "depth code 6 spells 24 bits",
            s48_24,
            header(|h| h.size_code = 6),
            three_frames,
        ),
        case(
            "depth code 3 is reserved",
            s44,
            header(|h| h.size_code = 3),
            Err(FlacError::InvalidSync),
        ),
        case(
            "depth code 7 (32-bit) is unsupported",
            s44,
            header(|h| h.size_code = 7),
            Err(FlacError::Unsupported),
        ),
        case(
            "mono assignment on a stereo stream",
            s44,
            header(|h| h.channel_assignment = 0),
            Err(FlacError::Unsupported),
        ),
        case(
            "left-side assignment",
            s44,
            header(|h| h.channel_assignment = 8),
            three_frames,
        ),
        case(
            "right-side assignment",
            s44,
            header(|h| h.channel_assignment = 9),
            three_frames,
        ),
        case(
            "mid-side assignment",
            s44,
            header(|h| h.channel_assignment = 10),
            three_frames,
        ),
        case(
            "three channels",
            s44,
            header(|h| h.channel_assignment = 2),
            Err(FlacError::Unsupported),
        ),
        case(
            "assignment 11 is reserved",
            s44,
            header(|h| h.channel_assignment = 11),
            Err(FlacError::Unsupported),
        ),
        case(
            "mono assignment on a mono stream",
            mono,
            header(|h| h.channel_assignment = 0),
            three_frames,
        ),
        case(
            "stereo assignment on a mono stream",
            mono,
            header(|_| {}),
            Err(FlacError::Unsupported),
        ),
        case(
            "block size code 0 is reserved",
            s44,
            header(|h| h.block_code = Some(0)),
            Err(FlacError::InvalidSync),
        ),
        case(
            "block size code 1 is 192",
            s44,
            header(|h| h.block_size = 192),
            Ok((3 * 4096, 192)),
        ),
        case(
            "8-bit block size code",
            s44,
            header(|h| h.block_size = 200),
            Ok((3 * 4096, 200)),
        ),
        case(
            "16-bit block size code",
            s44,
            header(|h| h.block_size = 1000),
            Ok((3 * 4096, 1000)),
        ),
        case(
            "block size 65,535 under a 65,535 largest",
            s96,
            header(|h| h.block_size = 65_535),
            Ok((3 * 4096, 65_535)),
        ),
        case(
            "block size 65,536 (0xffff in 16-bit field) is refused",
            s96,
            header(|h| {
                h.block_size = 65_536;
                h.block_code = Some(7);
            }),
            Err(FlacError::Unsupported),
        ),
        case(
            "a block over the stream's largest",
            s44,
            header(|h| h.block_size = 4097),
            Err(FlacError::Unsupported),
        ),
        case(
            "4,608 under a 4,608 largest",
            s48_24,
            header(|h| h.block_size = 4608),
            Ok((3 * 4096, 4608)),
        ),
        case(
            "a 2-byte frame number",
            s44,
            header(|h| h.number = 200),
            Ok((200 * 4096, 4096)),
        ),
        case(
            "an overlong frame number",
            s44,
            header(|h| h.coded_number = Some(vec![0xc0, 0x85])),
            Err(FlacError::InvalidSync),
        ),
        case(
            "a broken continuation byte",
            s44,
            header(|h| h.coded_number = Some(vec![0xc2, 0x05])),
            Err(FlacError::InvalidSync),
        ),
        case(
            "a 7-byte frame number",
            s44,
            header(|h| h.number = 1 << 32),
            Err(FlacError::InvalidSync),
        ),
        case(
            "the largest 6-byte frame number",
            s44,
            header(|h| h.number = 0x7fff_ffff),
            Ok((0x7fff_ffff * 4096, 4096)),
        ),
        case(
            "a 7-byte sample number",
            s44,
            header(|h| {
                h.variable = true;
                h.number = 1 << 33;
            }),
            Ok((1 << 33, 4096)),
        ),
        case(
            "a variable-blocksize sample number",
            s44,
            header(|h| {
                h.variable = true;
                h.number = 1000;
            }),
            Ok((1000, 4096)),
        ),
        case(
            "a frame number times the smallest block size",
            mixed,
            header(|h| h.number = 5),
            Ok((5 * 1024, 4096)),
        ),
        case(
            "the reserved bit set",
            s44,
            header(|h| h.reserved_bit = true),
            Err(FlacError::InvalidSync),
        ),
        case(
            "a wrong CRC-8",
            s44,
            header(|h| h.crc8_xor = 0x01),
            Err(FlacError::Crc8Mismatch),
        ),
        case(
            "a truncated header",
            s44,
            header(|_| {})[..5].to_vec(),
            Err(FlacError::NeedData),
        ),
        case(
            "no sync",
            s44,
            header(|_| {})[1..].to_vec(),
            Err(FlacError::InvalidSync),
        ),
    ]
}

#[test]
fn should_accept_valid_rfc9639_frame_headers_and_reject_invalid_ones() {
    for case in header_cases() {
        // Arrange
        let expected = case.expected;

        // Act
        let parsed = case.info.parse_frame_header(&case.bytes);

        // Assert
        let got = parsed.map(|header| (header.starting_sample, header.block_size));
        assert_eq!(got, expected, "{}", case.name);
        if let Ok(header) = parsed {
            assert_eq!(
                usize::from(header.header_bytes),
                case.bytes.len(),
                "{}: header length",
                case.name
            );
        }
    }
}

/// What the PCM an oracle case encodes looks like.
#[derive(Clone, Copy, Debug)]
enum Shape {
    Music,
    /// Alternating full-scale extremes in the middle, the worst case for side channels.
    FullScaleExtremes,
    /// The low 8 bits clear, so every subframe has 8 wasted bits.
    WastedBits8,
}

/// One live `ffmpeg` encode to decode and compare.
struct OracleCase {
    name: &'static str,
    sample_rate: u32,
    channels: u8,
    bits: u8,
    frames: usize,
    shape: Shape,
    options: &'static [&'static str],
}

const ORACLE_CASES: [OracleCase; 31] = [
    OracleCase {
        name: "16-bit stereo 44.1 kHz, level 5, 4,096-sample blocks",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 5 + 123,
        shape: Shape::Music,
        options: &["-compression_level", "5", "-frame_size", "4096"],
    },
    OracleCase {
        name: "24-bit stereo 48 kHz, level 8, 4,608-sample blocks",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4608 * 4 + 77,
        shape: Shape::Music,
        options: &["-compression_level", "8", "-frame_size", "4608"],
    },
    OracleCase {
        name: "24-bit stereo 96 kHz, level 8, 8,192-sample blocks",
        sample_rate: 96_000,
        channels: 2,
        bits: 24,
        frames: 8192 * 3 + 111,
        shape: Shape::Music,
        options: &["-compression_level", "8", "-frame_size", "8192"],
    },
    OracleCase {
        name: "24-bit stereo 192 kHz, level 5, 16,384-sample blocks",
        sample_rate: 192_000,
        channels: 2,
        bits: 24,
        frames: 16_384 * 2 + 37,
        shape: Shape::Music,
        options: &["-compression_level", "5", "-frame_size", "16384"],
    },
    OracleCase {
        name: "24-bit stereo 88.2 kHz, level 8, 12,288-sample blocks",
        sample_rate: 88_200,
        channels: 2,
        bits: 24,
        frames: 12_288 * 2 + 19,
        shape: Shape::Music,
        options: &["-compression_level", "8", "-frame_size", "12288"],
    },
    OracleCase {
        name: "16-bit mono 8 kHz with 8 wasted bits, 1,152-sample blocks",
        sample_rate: 8_000,
        channels: 1,
        bits: 16,
        frames: 1152 * 4 + 13,
        shape: Shape::WastedBits8,
        options: &["-frame_size", "1152"],
    },
    OracleCase {
        name: "16-bit stereo 22.05 kHz, 2,048-sample blocks",
        sample_rate: 22_050,
        channels: 2,
        bits: 16,
        frames: 2048 * 3 + 7,
        shape: Shape::Music,
        options: &["-frame_size", "2048"],
    },
    OracleCase {
        name: "16-bit mono 48 kHz, level 0, 1,152-sample blocks",
        sample_rate: 48_000,
        channels: 1,
        bits: 16,
        frames: 1152 * 9 + 5,
        shape: Shape::Music,
        options: &["-compression_level", "0", "-frame_size", "1152"],
    },
    OracleCase {
        name: "24-bit mono 44.1 kHz, level 12",
        sample_rate: 44_100,
        channels: 1,
        bits: 24,
        frames: 4096 * 4 + 9,
        shape: Shape::Music,
        options: &["-compression_level", "12", "-frame_size", "4096"],
    },
    OracleCase {
        name: "16-bit stereo, level 12",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 4 + 1,
        shape: Shape::Music,
        options: &["-compression_level", "12", "-frame_size", "4096"],
    },
    OracleCase {
        name: "192-sample blocks",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 192 * 40 + 17,
        shape: Shape::Music,
        options: &["-frame_size", "192"],
    },
    OracleCase {
        name: "576-sample blocks",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 576 * 20 + 3,
        shape: Shape::Music,
        options: &["-frame_size", "576"],
    },
    OracleCase {
        name: "2,304-sample blocks",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 2304 * 6 + 1000,
        shape: Shape::Music,
        options: &["-frame_size", "2304"],
    },
    OracleCase {
        name: "custom 8-bit block size code (200 samples)",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 200 * 40 + 1,
        shape: Shape::Music,
        options: &["-frame_size", "200"],
    },
    OracleCase {
        name: "custom 16-bit block size code (1,000 samples)",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 1000 * 12 + 999,
        shape: Shape::Music,
        options: &["-frame_size", "1000"],
    },
    OracleCase {
        name: "a 1-sample final frame",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 2 + 1,
        shape: Shape::Music,
        options: &["-frame_size", "4096"],
    },
    OracleCase {
        name: "FIXED predictors only (orders 0 to 4)",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 4,
        shape: Shape::Music,
        options: &["-lpc_type", "fixed", "-frame_size", "4096"],
    },
    OracleCase {
        name: "24-bit FIXED predictors only",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 4,
        shape: Shape::Music,
        options: &["-lpc_type", "fixed", "-frame_size", "4096"],
    },
    OracleCase {
        name: "no LPC (verbatim and FIXED order 0)",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 3,
        shape: Shape::Music,
        options: &["-lpc_type", "none", "-frame_size", "4096"],
    },
    OracleCase {
        name: "independent stereo",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 11,
        shape: Shape::Music,
        options: &["-ch_mode", "indep", "-frame_size", "4096"],
    },
    OracleCase {
        name: "left-side stereo",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 11,
        shape: Shape::Music,
        options: &["-ch_mode", "left_side", "-frame_size", "4096"],
    },
    OracleCase {
        name: "right-side stereo",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 3 + 11,
        shape: Shape::Music,
        options: &["-ch_mode", "right_side", "-frame_size", "4096"],
    },
    OracleCase {
        name: "mid-side stereo",
        sample_rate: 44_100,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 11,
        shape: Shape::Music,
        options: &["-ch_mode", "mid_side", "-frame_size", "4096"],
    },
    OracleCase {
        name: "24-bit full-scale extremes in mid-side",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 3,
        shape: Shape::FullScaleExtremes,
        options: &["-ch_mode", "mid_side", "-frame_size", "4096"],
    },
    OracleCase {
        name: "16-bit full-scale extremes in right-side",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 3,
        shape: Shape::FullScaleExtremes,
        options: &["-ch_mode", "right_side", "-frame_size", "4096"],
    },
    OracleCase {
        name: "LPC orders 1 to 12, 4-bit coefficients (32-bit dot products)",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 4,
        shape: Shape::Music,
        options: &[
            "-lpc_coeff_precision",
            "4",
            "-max_prediction_order",
            "12",
            "-frame_size",
            "4096",
        ],
    },
    OracleCase {
        name: "LPC orders 1 to 12, 15-bit coefficients (64-bit dot products)",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 4,
        shape: Shape::Music,
        options: &[
            "-lpc_coeff_precision",
            "15",
            "-max_prediction_order",
            "12",
            "-frame_size",
            "4096",
        ],
    },
    OracleCase {
        name: "24-bit LPC orders 13 to 32",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 4,
        shape: Shape::Music,
        options: &[
            "-lpc_type",
            "cholesky",
            "-min_prediction_order",
            "13",
            "-max_prediction_order",
            "32",
            "-frame_size",
            "4096",
        ],
    },
    OracleCase {
        name: "16-bit LPC orders 13 to 32",
        sample_rate: 44_100,
        channels: 1,
        bits: 16,
        frames: 4608 * 3,
        shape: Shape::Music,
        options: &[
            "-lpc_type",
            "levinson",
            "-min_prediction_order",
            "13",
            "-max_prediction_order",
            "32",
            "-frame_size",
            "4608",
        ],
    },
    OracleCase {
        name: "24-bit with 8 wasted bits",
        sample_rate: 44_100,
        channels: 2,
        bits: 24,
        frames: 4096 * 3,
        shape: Shape::WastedBits8,
        options: &["-frame_size", "4096"],
    },
    OracleCase {
        name: "high partition orders",
        sample_rate: 48_000,
        channels: 2,
        bits: 16,
        frames: 4096 * 3,
        shape: Shape::Music,
        options: &[
            "-min_partition_order",
            "8",
            "-max_partition_order",
            "8",
            "-exact_rice_parameters",
            "1",
            "-frame_size",
            "4096",
        ],
    },
];

/// Full differential verification against live `ffmpeg` FLAC encoding across 31 modes including
/// 16/24-bit, 8-192 kHz, >4,608-sample blocks, all stereo decorrelations, and LPC orders 1-32.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg on PATH"]
fn should_decode_every_sample_ffmpeg_encoded_when_decoding_its_streams_frame_by_frame() {
    for (seed, case) in (1_u32..).zip(ORACLE_CASES.iter()) {
        // Arrange
        let music = Pcm::music(
            case.sample_rate,
            case.channels,
            case.bits,
            case.frames,
            seed,
        );
        let pcm = match case.shape {
            Shape::Music => music,
            Shape::FullScaleExtremes => music.with_full_scale_extremes(),
            Shape::WastedBits8 => music.with_wasted_bits(8),
        };
        let encoded = EncodedFlac::encode(&pcm, case.options);

        // Act
        let (decoded, frames) = encoded.decode_all();

        // Assert
        assert_eq!(
            decoded.len(),
            pcm.samples.len(),
            "{}: sample count",
            case.name
        );
        let first_difference = decoded
            .iter()
            .zip(&pcm.samples)
            .position(|(got, want)| got != want);
        assert_eq!(
            first_difference, None,
            "{}: first differing sample",
            case.name
        );
        let mut next_sample = 0_u64;
        for frame in &frames {
            assert_eq!(
                frame.starting_sample, next_sample,
                "{}: frame start",
                case.name
            );
            assert_eq!(frame.sample_rate, case.sample_rate, "{}", case.name);
            assert_eq!(frame.channels, case.channels, "{}", case.name);
            assert_eq!(frame.bits_per_sample, case.bits, "{}", case.name);
            assert_eq!(
                frame.blocking_strategy,
                BlockingStrategy::Fixed,
                "{}",
                case.name
            );
            next_sample += frame.block_size as u64;
        }
    }
}
