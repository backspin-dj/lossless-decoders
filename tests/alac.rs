// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! ALAC decoder tests:
//! - Self-contained default tests against embedded Apple `afconvert` / `ffmpeg` streams and
//!   hand-built edge-case streams (1..30 taps, 31-coef running sum, mode 15, negative `mix_res`,
//!   filler/data elements, small `kb`, 8,192 / 16,384 / 65,535-sample packets, high sample rates).
//! - Ignored differential oracle tests (`cargo test -- --ignored`) verifying 0-bit parity against
//!   live `ffmpeg` and macOS `/usr/bin/afconvert`.
#![cfg(feature = "alloc")]
#![deny(unsafe_code)]

mod common;

use backspin_lossless_decoders::{AlacConfig, AlacDecoder, AlacPacketInfo, AlacPlanes};
use common::alac_builder::{
    AlacParams, ChannelSpec, ElementBody, EncodeOptions, PacketSpec, Prefix, audio_tag,
    encode_packet, wrap,
};
use common::alac_stream::{
    AlacCaf, decode_afconvert, decode_ffmpeg, encode_afconvert, encode_ffmpeg,
};
use common::signal::{Pcm, WaveSpec, XorShift32, fnv1a_i32};
use common::vectors::ALAC_VECTORS;

/// What the PCM a case encodes looks like.
#[derive(Clone, Copy, Debug)]
enum Shape {
    Music,
    /// Alternating full-scale extremes in the middle, the worst case for mixing.
    FullScaleExtremes,
    /// Full-scale white noise, which no predictor helps.
    Noise,
    Silence,
}

impl Shape {
    /// The PCM of this shape for a stream of `frames` frames.
    fn pcm(self, sample_rate: u32, channels: u8, bits: u8, frames: usize) -> Pcm {
        match self {
            Self::Music => Pcm::music(sample_rate, channels, bits, frames, SHAPE_SEED),
            Self::FullScaleExtremes => Pcm::music(sample_rate, channels, bits, frames, SHAPE_SEED)
                .with_full_scale_extremes(),
            Self::Noise => Pcm::noise(sample_rate, channels, bits, frames, SHAPE_SEED),
            Self::Silence => Pcm::silence(sample_rate, channels, bits, frames),
        }
    }
}

/// The noise seed every [`Shape`] draws from.
const SHAPE_SEED: u32 = 5;

#[derive(Clone, Copy, Debug)]
enum Encoder {
    Afconvert,
    Ffmpeg(&'static [&'static str]),
}

/// One live encoder case to decode and compare with its PCM.
struct EncoderCase {
    name: &'static str,
    encoder: Encoder,
    sample_rate: u32,
    channels: u8,
    bits: u8,
    frames: usize,
    shape: Shape,
}

const ENCODER_CASES: [EncoderCase; 22] = [
    EncoderCase {
        name: "afconvert 16-bit stereo 44.1 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 5 + 123,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 24-bit stereo 48 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 4 + 77,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 24-bit stereo 96 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 96_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 55,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 24-bit stereo 192 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 192_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 2 + 17,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 16-bit mono 22.05 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 22_050,
        channels: 1,
        bits: 16,
        frames: 4096 * 2 + 9,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 16-bit mono 48 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 48_000,
        channels: 1,
        bits: 16,
        frames: 4096 * 3 + 9,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 24-bit mono 44.1 kHz music",
        encoder: Encoder::Afconvert,
        sample_rate: 44_100,
        channels: 1,
        bits: 24,
        frames: 4096 * 3 + 1000,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "afconvert 24-bit stereo 44.1 kHz full-scale noise",
        encoder: Encoder::Afconvert,
        sample_rate: 44_100,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 5,
        shape: Shape::Noise,
    },
    EncoderCase {
        name: "afconvert 24-bit mono 48 kHz full-scale noise",
        encoder: Encoder::Afconvert,
        sample_rate: 48_000,
        channels: 1,
        bits: 24,
        frames: 4096 * 2 + 3,
        shape: Shape::Noise,
    },
    EncoderCase {
        name: "afconvert 16-bit stereo 44.1 kHz full-scale noise",
        encoder: Encoder::Afconvert,
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 2 + 17,
        shape: Shape::Noise,
    },
    EncoderCase {
        name: "afconvert 16-bit stereo 48 kHz digital silence",
        encoder: Encoder::Afconvert,
        sample_rate: 48_000,
        channels: 2,
        bits: 16,
        frames: 4096 * 3 + 50,
        shape: Shape::Silence,
    },
    EncoderCase {
        name: "afconvert 24-bit stereo 48 kHz full-scale extremes",
        encoder: Encoder::Afconvert,
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 2 + 400,
        shape: Shape::FullScaleExtremes,
    },
    EncoderCase {
        name: "afconvert 16-bit stereo 44.1 kHz, a 1-sample last packet",
        encoder: Encoder::Afconvert,
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 2 + 1,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 16-bit stereo 44.1 kHz music",
        encoder: Encoder::Ffmpeg(&[]),
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frames: 4096 * 5 + 123,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 24-bit stereo 96 kHz music",
        encoder: Encoder::Ffmpeg(&[]),
        sample_rate: 96_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 3 + 77,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 24-bit stereo 48 kHz music, 9 to 30 taps",
        encoder: Encoder::Ffmpeg(&["-min_prediction_order", "9", "-max_prediction_order", "30"]),
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 4 + 77,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 16-bit mono 44.1 kHz music, 1 tap",
        encoder: Encoder::Ffmpeg(&["-min_prediction_order", "1", "-max_prediction_order", "1"]),
        sample_rate: 44_100,
        channels: 1,
        bits: 16,
        frames: 4096 * 2 + 300,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 16-bit stereo 48 kHz music, compression level 0 (verbatim)",
        encoder: Encoder::Ffmpeg(&["-compression_level", "0"]),
        sample_rate: 48_000,
        channels: 2,
        bits: 16,
        frames: 4096 * 2 + 300,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 24-bit stereo 44.1 kHz music, compression level 1",
        encoder: Encoder::Ffmpeg(&["-compression_level", "1"]),
        sample_rate: 44_100,
        channels: 2,
        bits: 24,
        frames: 4096 * 2 + 300,
        shape: Shape::Music,
    },
    EncoderCase {
        name: "ffmpeg 24-bit mono 48 kHz full-scale noise",
        encoder: Encoder::Ffmpeg(&[]),
        sample_rate: 48_000,
        channels: 1,
        bits: 24,
        frames: 4096 * 2 + 3,
        shape: Shape::Noise,
    },
    EncoderCase {
        name: "ffmpeg 16-bit mono 44.1 kHz digital silence",
        encoder: Encoder::Ffmpeg(&[]),
        sample_rate: 44_100,
        channels: 1,
        bits: 16,
        frames: 4096 * 2 + 3,
        shape: Shape::Silence,
    },
    EncoderCase {
        name: "ffmpeg 24-bit stereo 48 kHz full-scale extremes",
        encoder: Encoder::Ffmpeg(&[]),
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frames: 4096 * 2 + 400,
        shape: Shape::FullScaleExtremes,
    },
];

/// Decodes every packet in turn, returning the interleaved samples (the file's valid frames) and
/// each packet's info.
fn decode_caf(caf: &AlacCaf) -> (Vec<i32>, Vec<AlacPacketInfo>) {
    let config = AlacConfig::parse(&caf.atom()).expect("valid ALAC atom");
    let mut decoder = AlacDecoder::new(config);
    let channels = usize::from(caf.channels);
    let mut samples = Vec::new();
    let mut infos = Vec::new();
    for (index, packet) in caf.packets.iter().enumerate() {
        let info = decoder
            .decode_packet(packet)
            .unwrap_or_else(|error| panic!("packet {index} fails: {error:?}"));
        assert!(
            info.bytes_consumed <= packet.len(),
            "packet {index} reads within itself"
        );
        for i in 0..info.samples {
            samples.push(decoder.left_plane()[i]);
            if channels == 2 {
                samples.push(decoder.right_plane()[i]);
            }
        }
        infos.push(info);
    }
    samples.truncate(caf.valid_frames as usize * channels);

    (samples, infos)
}

/// The index and both values of the first sample where `actual` and `expected` differ.
fn first_difference(actual: &[i32], expected: &[i32]) -> Option<(usize, i32, i32)> {
    actual
        .iter()
        .zip(expected)
        .enumerate()
        .find(|(_, (a, e))| a != e)
        .map(|(i, (a, e))| (i, *a, *e))
}

fn assert_samples(name: &str, oracle: &str, actual: &[i32], expected: &[i32]) {
    assert_eq!(
        actual.len(),
        expected.len(),
        "{name}: as many samples as {oracle}"
    );
    assert_eq!(
        first_difference(actual, expected),
        None,
        "{name}: 0 bits from {oracle}"
    );
}

#[test]
fn should_decode_all_embedded_real_alac_streams_to_exact_pcm() {
    for vector in ALAC_VECTORS {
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
            wasted_bits: 0,
        });
        assert_eq!(
            fnv1a_i32(&expected.samples),
            vector.pcm_fnv1a,
            "{}: reference PCM digest",
            vector.name
        );
        let caf = vector.caf();

        // Act
        let (samples, infos) = decode_caf(&caf);

        // Assert
        assert_eq!(
            caf.valid_frames as usize, vector.frames,
            "{}: valid frames",
            vector.name
        );
        assert_eq!(
            fnv1a_i32(&samples),
            vector.pcm_fnv1a,
            "{}: decoded digest",
            vector.name
        );
        assert_samples(vector.name, "reference PCM", &samples, &expected.samples);
        assert!(
            infos
                .iter()
                .all(|info| info.channels == vector.channels && info.bit_depth == vector.bits),
            "{}: packet metadata",
            vector.name
        );
    }
}

/// Apple's `afconvert` decoder refuses streams with `frame_length > 4,096`.
const APPLE_MAX_FRAME_LENGTH: u32 = 4096;

/// One hand-encoded stream whose PCM the decoder (and optional external oracles) must reproduce.
struct EncodedCase {
    name: &'static str,
    sample_rate: u32,
    channels: u8,
    bits: u8,
    frame_length: u32,
    frames: usize,
    shape: Shape,
    options: fn() -> EncodeOptions,
    /// `ffmpeg` reads the stream too (no negative `mix_res`, no `kb < 8`).
    ffmpeg: bool,
    kb: u8,
}

const ENCODED_CASES: [EncodedCase; 15] = [
    EncodedCase {
        name: "4,608-sample packets, 24-bit stereo 48 kHz, mixed and shifted",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frame_length: 4608,
        frames: 4608 * 3 + 211,
        shape: Shape::Music,
        options: || EncodeOptions {
            mix_bits: 2,
            mix_res: 1,
            bytes_shifted: 1,
            ..EncodeOptions::new()
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "8,192-sample packets, 24-bit stereo 96 kHz, mixed and shifted",
        sample_rate: 96_000,
        channels: 2,
        bits: 24,
        frame_length: 8192,
        frames: 8192 * 2 + 137,
        shape: Shape::Music,
        options: || EncodeOptions {
            mix_bits: 2,
            mix_res: 1,
            bytes_shifted: 1,
            ..EncodeOptions::new().with_order(8)
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "16,384-sample packets, 16-bit stereo 192 kHz, mixed at 4/8",
        sample_rate: 192_000,
        channels: 2,
        bits: 16,
        frame_length: 16_384,
        frames: 16_384 + 99,
        shape: Shape::Music,
        options: || EncodeOptions {
            mix_bits: 3,
            mix_res: 4,
            ..EncodeOptions::new().with_order(6)
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "65,535-sample packet, 16-bit mono 384 kHz, adaptive 4-tap",
        sample_rate: 384_000,
        channels: 1,
        bits: 16,
        frame_length: 65_535,
        frames: 65_535,
        shape: Shape::Music,
        options: EncodeOptions::new,
        ffmpeg: false,
        kb: 14,
    },
    EncodedCase {
        name: "4,608-sample packets, 16-bit stereo 44.1 kHz, mixed at 4/8",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frame_length: 4608,
        frames: 4608 * 2 + 1,
        shape: Shape::Music,
        options: || EncodeOptions {
            mix_bits: 3,
            mix_res: 4,
            ..EncodeOptions::new()
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "negative mix_res, 16-bit stereo",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frame_length: 4096,
        frames: 4096 * 2 + 33,
        shape: Shape::FullScaleExtremes,
        options: || EncodeOptions {
            mix_bits: 2,
            mix_res: -2,
            ..EncodeOptions::new()
        },
        ffmpeg: false,
        kb: 14,
    },
    EncodedCase {
        name: "negative mix_res, 24-bit stereo shifted by 2 bytes",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frame_length: 4096,
        frames: 4096 + 999,
        shape: Shape::Music,
        options: || EncodeOptions {
            mix_bits: 4,
            mix_res: -7,
            bytes_shifted: 2,
            ..EncodeOptions::new()
        },
        ffmpeg: false,
        kb: 14,
    },
    EncodedCase {
        name: "mode 15 with 8 taps, 16-bit mono",
        sample_rate: 44_100,
        channels: 1,
        bits: 16,
        frame_length: 4096,
        frames: 4096 * 2 + 5,
        shape: Shape::Music,
        options: || EncodeOptions {
            mode: 15,
            ..EncodeOptions::new().with_order(8)
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "mode 15 with 0 taps, 24-bit stereo",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frame_length: 4608,
        frames: 4608 + 7,
        shape: Shape::Music,
        options: || EncodeOptions {
            mode: 15,
            ..EncodeOptions::new().with_order(0)
        },
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "31 coefficients on the wire (the first-order code), 16-bit stereo",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frame_length: 4096,
        frames: 4096 + 100,
        shape: Shape::Music,
        options: || EncodeOptions::new().with_order(31),
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "0 coefficients, 24-bit mono full-scale noise",
        sample_rate: 44_100,
        channels: 1,
        bits: 24,
        frame_length: 4096,
        frames: 4096 + 100,
        shape: Shape::Noise,
        options: || EncodeOptions::new().with_order(0),
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "30 taps, 24-bit stereo full-scale noise (every predictor sum wraps)",
        sample_rate: 48_000,
        channels: 2,
        bits: 24,
        frame_length: 4608,
        frames: 4608 + 64,
        shape: Shape::Noise,
        options: || EncodeOptions::new().with_order(30),
        ffmpeg: true,
        kb: 14,
    },
    EncodedCase {
        name: "kb 4 (zero runs' divisor masked), 16-bit stereo with silence",
        sample_rate: 44_100,
        channels: 2,
        bits: 16,
        frame_length: 4096,
        frames: 4096 * 3,
        shape: Shape::Music,
        options: EncodeOptions::new,
        ffmpeg: false,
        kb: 4,
    },
    EncodedCase {
        name: "kb 8, 16-bit mono digital silence",
        sample_rate: 48_000,
        channels: 1,
        bits: 16,
        frame_length: 4096,
        frames: 4096 * 2 + 3,
        shape: Shape::Silence,
        options: EncodeOptions::new,
        ffmpeg: true,
        kb: 8,
    },
    EncodedCase {
        name: "1-sample stream, 24-bit stereo shifted",
        sample_rate: 44_100,
        channels: 2,
        bits: 24,
        frame_length: 4096,
        frames: 1,
        shape: Shape::Noise,
        options: || EncodeOptions {
            bytes_shifted: 1,
            mix_bits: 2,
            mix_res: 2,
            ..EncodeOptions::new()
        },
        ffmpeg: true,
        kb: 14,
    },
];

/// A stream of 30 packets of `frame_length` frames, where packet `n` predicts with `n` taps.
fn orders_1_to_30_case(frame_length: u32) -> (Pcm, AlacCaf) {
    let params = AlacParams::new(frame_length, 16, 2, 44_100);
    let pcm = Pcm::music(44_100, 2, 16, frame_length as usize * 30, 21);
    let frames = pcm.stereo_frames();
    let packets = frames
        .chunks(frame_length as usize)
        .enumerate()
        .map(|(order, chunk)| {
            encode_packet(&params, chunk, &EncodeOptions::new().with_order(order + 1))
                .build(&params)
        })
        .collect();
    let caf = AlacCaf::new(&params, packets, frames.len() as u64);

    (pcm, caf)
}

/// A stream of four packets of `frame_length` frames, each preceded by a different mix of `FILL`
/// and `DSE` elements.
fn filler_and_data_case(frame_length: u32) -> (Pcm, AlacCaf) {
    let params = AlacParams::new(frame_length, 16, 2, 48_000);
    let pcm = Pcm::music(48_000, 2, 16, frame_length as usize * 4, 17);
    let frames = pcm.stereo_frames();
    let prefixes = [
        vec![Prefix::Fill(vec![0xa5; 3])],
        vec![
            Prefix::Fill(vec![0x5a; 200]),
            Prefix::Data {
                align: true,
                bytes: vec![1, 2, 3],
            },
        ],
        vec![Prefix::Data {
            align: false,
            bytes: vec![0xee; 300],
        }],
        vec![
            Prefix::Fill(Vec::new()),
            Prefix::Data {
                align: true,
                bytes: Vec::new(),
            },
        ],
    ];
    let packets = frames
        .chunks(frame_length as usize)
        .zip(prefixes)
        .map(|(chunk, prefix)| {
            let mut spec = encode_packet(&params, chunk, &EncodeOptions::new());
            spec.prefix = prefix;
            spec.build(&params)
        })
        .collect();
    let caf = AlacCaf::new(&params, packets, frames.len() as u64);

    (pcm, caf)
}

fn build_hand_encoded_case(case: &EncodedCase) -> (Pcm, AlacCaf) {
    let pcm = case
        .shape
        .pcm(case.sample_rate, case.channels, case.bits, case.frames);
    let params = AlacParams {
        kb: case.kb,
        ..AlacParams::new(
            case.frame_length,
            case.bits,
            case.channels,
            case.sample_rate,
        )
    };
    let options = (case.options)();
    let frames = pcm.stereo_frames();
    let packets = frames
        .chunks(case.frame_length as usize)
        .map(|chunk| encode_packet(&params, chunk, &options).build(&params))
        .collect();
    let caf = AlacCaf::new(&params, packets, frames.len() as u64);

    (pcm, caf)
}

#[test]
fn should_decode_every_hand_encoded_stream_to_its_pcm_exactly() {
    for case in &ENCODED_CASES {
        // Arrange
        let (pcm, caf) = build_hand_encoded_case(case);

        // Act
        let (samples, _) = decode_caf(&caf);

        // Assert
        assert_samples(case.name, "the PCM", &samples, &pcm.samples);
    }
}

#[test]
fn should_decode_every_order_from_1_to_30_to_exact_pcm() {
    // Arrange
    let (pcm, caf) = orders_1_to_30_case(512);

    // Act
    let (samples, _) = decode_caf(&caf);

    // Assert
    assert_samples("orders 1 to 30", "the PCM", &samples, &pcm.samples);
}

#[test]
fn should_skip_filler_and_data_elements_before_the_audio_to_exact_pcm() {
    // Arrange
    let (pcm, caf) = filler_and_data_case(512);

    // Act
    let (samples, _) = decode_caf(&caf);

    // Assert
    assert_samples("filler and data", "the PCM", &samples, &pcm.samples);
}

#[test]
fn should_write_only_the_samples_a_one_sample_packet_holds() {
    // Arrange
    let params = AlacParams::new(4096, 24, 2, 48_000);
    let payload = encode_packet(
        &params,
        &[[-8_388_608, 8_388_607]],
        &EncodeOptions {
            bytes_shifted: 1,
            ..EncodeOptions::new()
        },
    )
    .build(&params);
    let config = AlacConfig::parse(&params.atom()).expect("a valid atom");
    let mut left = vec![0x5a5a_5a5a_i32; 4096];
    let mut right = vec![0x3c3c_3c3c_i32; 4096];
    let mut shift = vec![0x7777_7777_u32; 4096];

    // Act
    let info = config.decode_packet_into(
        &payload,
        AlacPlanes {
            left: &mut left,
            right: Some(&mut right),
            shift: Some(&mut shift),
        },
    );

    // Assert
    assert_eq!(info.map(|info| info.samples), Ok(1));
    assert_eq!((left[0], right[0]), (-8_388_608, 8_388_607));
    assert!(
        left[1..].iter().all(|&sample| sample == 0x5a5a_5a5a),
        "left canaries"
    );
    assert!(
        right[1..].iter().all(|&sample| sample == 0x3c3c_3c3c),
        "right canaries"
    );
    assert!(
        shift[1..].iter().all(|&word| word == 0x7777_7777),
        "shift canaries"
    );
}

/// Live differential check against Apple `/usr/bin/afconvert` and `ffmpeg` encoders.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg and macOS /usr/bin/afconvert"]
fn should_decode_every_encoder_stream_to_its_pcm_exactly() {
    for case in &ENCODER_CASES {
        // Arrange
        let pcm = case
            .shape
            .pcm(case.sample_rate, case.channels, case.bits, case.frames);
        let caf = match case.encoder {
            Encoder::Afconvert => encode_afconvert(&pcm),
            Encoder::Ffmpeg(options) => encode_ffmpeg(&pcm, options),
        };

        // Act
        let (samples, infos) = decode_caf(&caf);

        // Assert
        assert_eq!(
            caf.valid_frames as usize,
            pcm.frames(),
            "{}: frames",
            case.name
        );
        assert_samples(case.name, "the PCM", &samples, &pcm.samples);
        assert!(
            infos
                .iter()
                .all(|info| info.channels == case.channels && info.bit_depth == case.bits),
            "{}: every packet is the stream's",
            case.name
        );
    }
}

/// Live check that `ffmpeg -compression_level 0` produces verbatim packets decoded bit-for-bit.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg"]
fn should_decode_a_verbatim_packet_when_an_encoder_escapes() {
    // Arrange
    let pcm = Pcm::music(48_000, 2, 16, 4096 * 2, 3);
    let caf = encode_ffmpeg(&pcm, &["-compression_level", "0"]);

    // Act
    let (samples, infos) = decode_caf(&caf);

    // Assert
    assert!(
        infos.iter().all(|info| info.escaped),
        "level 0 codes verbatim"
    );
    assert_samples("verbatim", "the PCM", &samples, &pcm.samples);
}

/// Every order from 1 to 30, a packet each, decoded by us, `afconvert`, and `ffmpeg`.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg and macOS /usr/bin/afconvert"]
fn should_match_both_oracles_for_every_order_from_1_to_30() {
    // Arrange
    let (pcm, caf) = orders_1_to_30_case(4096);

    // Act
    let (samples, _) = decode_caf(&caf);

    // Assert
    assert_samples("orders 1 to 30", "the PCM", &samples, &pcm.samples);
    assert_samples(
        "orders 1 to 30",
        "afconvert",
        &samples,
        &decode_afconvert(&caf),
    );
    assert_samples("orders 1 to 30", "ffmpeg", &samples, &decode_ffmpeg(&caf));
}

/// Cross-checks all hand-encoded edge-case streams against `afconvert` and `ffmpeg`.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg and macOS /usr/bin/afconvert"]
fn should_match_both_oracles_for_every_hand_encoded_stream() {
    for case in &ENCODED_CASES {
        // Arrange
        let (pcm, caf) = build_hand_encoded_case(case);

        // Act
        let (samples, _) = decode_caf(&caf);

        // Assert
        assert_samples(case.name, "the PCM", &samples, &pcm.samples);
        if case.frame_length <= APPLE_MAX_FRAME_LENGTH {
            assert_samples(case.name, "afconvert", &samples, &decode_afconvert(&caf));
        }
        if case.ffmpeg {
            assert_samples(case.name, "ffmpeg", &samples, &decode_ffmpeg(&caf));
        }
    }
}

/// Cross-checks filler and data element skipping against Apple's `afconvert`.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires macOS /usr/bin/afconvert"]
fn should_skip_filler_and_data_elements_before_the_audio() {
    // Arrange
    let (pcm, caf) = filler_and_data_case(4096);

    // Act
    let (samples, _) = decode_caf(&caf);

    // Assert
    assert_samples("filler and data", "the PCM", &samples, &pcm.samples);
    assert_samples(
        "filler and data",
        "afconvert",
        &samples,
        &decode_afconvert(&caf),
    );
}

/// How a random-residual stream's decode is checked against the oracles.
#[derive(Clone, Copy, Debug)]
enum RandomOracles {
    /// Both decoders agree to 0 bits.
    Both,
    /// `ffmpeg` reads `mix_res` unsigned, so only Apple's decoder matches.
    AppleOnly,
    /// A 16-bit channel pair unmixes past 16 bits: macOS saturates while Apple's published ALAC
    /// decoder and `ffmpeg` wrap to 16 bits, matching this decoder.
    FfmpegExactAppleSaturates,
}

/// Random wrapping residuals and coefficients verified against `afconvert` and `ffmpeg`.
///
/// Run with: `cargo test -- --ignored`
#[test]
#[ignore = "requires ffmpeg and macOS /usr/bin/afconvert"]
fn should_match_the_oracles_for_random_residuals_that_wrap() {
    let mut random = XorShift32::new(99);
    for (bits, channels, mix_res, bytes_shifted, oracles) in [
        (
            16_u8,
            2_u8,
            3_i8,
            0_u8,
            RandomOracles::FfmpegExactAppleSaturates,
        ),
        (24, 2, -3, 1, RandomOracles::AppleOnly),
        (24, 2, 3, 2, RandomOracles::Both),
        (24, 1, 0, 2, RandomOracles::Both),
        (16, 1, 0, 0, RandomOracles::Both),
    ] {
        // Arrange
        let params = AlacParams::new(4096, bits, channels, 44_100);
        let shift = u32::from(bytes_shifted) * 8;
        let chan_bits = u32::from(bits) - shift + u32::from(channels == 2);
        let packets: Vec<Vec<u8>> = (0..3_u32)
            .map(|packet| {
                let order = [4_usize, 8, 23][packet as usize];
                let channel_specs = (0..channels)
                    .map(|_| ChannelSpec {
                        mode: if packet == 2 { 15 } else { 0 },
                        den_shift: 1 + (random.next_u32() % 15) as u8,
                        pb_factor: (random.next_u32() % 8) as u8,
                        coefs: (0..order).map(|_| random.next_signed(16) as i16).collect(),
                        residuals: (0..4096)
                            .map(|_| wrap(i64::from(random.next_signed(chan_bits)), chan_bits))
                            .collect(),
                    })
                    .collect();
                PacketSpec {
                    body: ElementBody::Compressed {
                        mix_bits: 2,
                        mix_res,
                        bytes_shifted,
                        shifted: (0..4096)
                            .map(|_| {
                                let low = (1_u32 << shift).wrapping_sub(1);
                                [random.next_u32() & low, random.next_u32() & low]
                            })
                            .collect(),
                        channels: channel_specs,
                    },
                    prefix: Vec::new(),
                    tag: audio_tag(channels),
                    unused: 0,
                    num_samples: None,
                }
                .build(&params)
            })
            .collect();
        let caf = AlacCaf::new(&params, packets, 3 * 4096);
        let name = format!("random {bits}-bit, {channels} channels, mix_res {mix_res}");

        // Act
        let (samples, _) = decode_caf(&caf);

        // Assert
        let apple = decode_afconvert(&caf);
        match oracles {
            RandomOracles::Both => {
                assert_samples(&name, "afconvert", &samples, &apple);
                assert_samples(&name, "ffmpeg", &samples, &decode_ffmpeg(&caf));
            }
            RandomOracles::AppleOnly => assert_samples(&name, "afconvert", &samples, &apple),
            RandomOracles::FfmpegExactAppleSaturates => {
                let full_scale = 1_i32 << (bits - 1);
                assert_samples(&name, "ffmpeg", &samples, &decode_ffmpeg(&caf));
                assert!(
                    samples.iter().zip(&apple).all(|(&ours, &theirs)| {
                        ours == theirs || theirs == full_scale - 1 || theirs == -full_scale
                    }),
                    "{name}: afconvert differs only where it saturated"
                );
            }
        }
    }
}

#[test]
fn should_decode_kb_1_and_kb_31_compressed_streams_exactly() {
    for kb in [1_u8, 31] {
        let params = AlacParams {
            kb,
            ..AlacParams::new(512, 16, 2, 44_100)
        };
        let pcm = Pcm::music(44_100, 2, 16, 512 * 2 + 17, 77 + u32::from(kb));
        let frames = pcm.stereo_frames();
        let packets = frames
            .chunks(512)
            .map(|chunk| encode_packet(&params, chunk, &EncodeOptions::new()).build(&params))
            .collect();
        let caf = AlacCaf::new(&params, packets, frames.len() as u64);

        let (samples, _) = decode_caf(&caf);

        assert_samples(&format!("kb={kb}"), "the PCM", &samples, &pcm.samples);
    }
}

#[test]
fn should_decode_mix_bits_0_and_31_and_allow_mix_bits_32_when_unmixed() {
    let cases = [
        ("mix_bits=0, mix_res=1", 0_u8, 1_i8),
        ("mix_bits=31, mix_res=1", 31_u8, 1_i8),
        ("mix_bits=32, mix_res=0 (unmixed)", 32_u8, 0_i8),
    ];

    for (name, mix_bits, mix_res) in cases {
        let params = AlacParams::new(512, 16, 2, 48_000);
        let pcm = Pcm::music(48_000, 2, 16, 512 + 33, 88);
        let frames = pcm.stereo_frames();
        let options = EncodeOptions {
            mix_bits,
            mix_res,
            ..EncodeOptions::new()
        };
        let packets = frames
            .chunks(512)
            .map(|chunk| encode_packet(&params, chunk, &options).build(&params))
            .collect();
        let caf = AlacCaf::new(&params, packets, frames.len() as u64);

        let (samples, _) = decode_caf(&caf);

        assert_samples(name, "the PCM", &samples, &pcm.samples);
    }
}

#[test]
fn should_decode_24_bit_verbatim_mono_and_stereo_packets_exactly() {
    for (channels, bytes_shifted) in [(1_u8, 0_u8), (2, 0), (2, 2)] {
        let params = AlacParams::new(256, 24, channels, 96_000);
        let pcm = Pcm::noise(96_000, channels, 24, 64, 123).with_full_scale_extremes();
        let frames = pcm.stereo_frames();
        let spec = PacketSpec {
            prefix: Vec::new(),
            tag: audio_tag(channels),
            unused: 0,
            num_samples: Some(frames.len() as u32),
            body: ElementBody::Verbatim {
                bytes_shifted,
                samples: frames,
            },
        };
        let payload = spec.build(&params);
        let config = AlacConfig::parse(&params.atom()).expect("valid 24-bit atom");
        let mut decoder = AlacDecoder::new(config);

        let info = decoder
            .decode_packet(&payload)
            .expect("24-bit verbatim packet decodes");

        assert_eq!(info.samples, 64);
        assert_eq!(info.bit_depth, 24);
        assert_eq!(info.channels, channels);
        assert!(info.escaped);

        let mut interleaved = Vec::with_capacity(64 * usize::from(channels));

        for i in 0..info.samples {
            interleaved.push(decoder.left_plane()[i]);

            if channels == 2 {
                interleaved.push(decoder.right_plane()[i]);
            }
        }

        assert_samples(
            &format!("24-bit verbatim ch={channels} bytes_shifted={bytes_shifted}"),
            "the PCM",
            &interleaved,
            &pcm.samples,
        );
    }
}
