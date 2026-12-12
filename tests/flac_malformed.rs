// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Hand-built and damaged FLAC frames: every hard cap, buffer capacity enforcement, reserved or
//! out-of-range fields, truncation at every byte, recovery scanning, budget limits, and a
//! deterministic mutation sweep. All tests run without external binaries under signed-overflow,
//! divide-by-zero, and shift sanitizer traps.
#![cfg(feature = "alloc")]
#![deny(unsafe_code)]

mod common;

use backspin_lossless_decoders::{
    BlockingStrategy, FlacBudget, FlacDecoder, FlacError, FlacPlanes, FlacStreamInfo,
};
use common::ffmpeg::EncodedFlac;
use common::frame_builder::{
    BitWriter, FrameSpec, HeaderSpec, Partition, Prediction, Residual, Subframe, coded_number,
    crc8, crc16, fixed_prediction, fixed_residual, stream_info_bytes,
};
use common::signal::XorShift32;
use common::vectors::FLAC_24B_STEREO_48K_4FRAMES;

const INDEPENDENT_STEREO: u8 = 1;
const LEFT_SIDE: u8 = 8;
const RIGHT_SIDE: u8 = 9;
const MID_SIDE: u8 = 10;
const MONO: u8 = 0;

fn stream(channels: u8, bits: u8, max_block_size: u16) -> FlacStreamInfo {
    FlacStreamInfo::parse(&stream_info_bytes(
        16,
        max_block_size,
        44_100,
        channels,
        bits,
        0,
    ))
    .expect("valid STREAMINFO")
}

/// A smooth test channel of `len` samples at about a quarter of `bits`' full scale.
fn tone(len: usize, bits: u32, phase: f64) -> Vec<i64> {
    let amplitude = f64::from(1_u32 << (bits - 3));
    (0..len)
        .map(|i| ((i as f64 * 0.07 + phase).sin() * amplitude) as i64)
        .collect()
}

/// Samples restored from a FIXED predictor's warm-up and residual.
fn restore_fixed(warmup: &[i64], residual: &[i64], order: u32) -> Vec<i64> {
    let mut samples = warmup.to_vec();
    for &value in residual {
        let prediction = fixed_prediction(&samples, order);
        samples.push(prediction + value);
    }

    samples
}

/// The first `block_size` samples of each plane (the right is empty for mono streams).
fn decoded(decoder: &FlacDecoder, block_size: usize) -> (Vec<i64>, Vec<i64>) {
    (
        decoder.left_plane()[..block_size]
            .iter()
            .map(|&s| i64::from(s))
            .collect(),
        decoder
            .right_plane()
            .iter()
            .take(block_size)
            .map(|&s| i64::from(s))
            .collect(),
    )
}

/// A valid 64-sample 16-bit independent-stereo frame with FIXED order 2 subframes.
fn valid_stereo_frame() -> (FrameSpec, Vec<i64>, Vec<i64>) {
    let left = tone(64, 16, 0.0);
    let right = tone(64, 16, 1.0);
    let spec = FrameSpec::new(
        HeaderSpec::new(64, INDEPENDENT_STEREO),
        vec![
            Subframe::fixed(16, &left, 2, 6),
            Subframe::fixed(16, &right, 2, 6),
        ],
    );

    (spec, left, right)
}

#[test]
fn should_reject_stream_info_outside_supported_profile_when_parsing_streaminfo() {
    // Arrange
    let cases: [(&str, Vec<u8>, FlacError); 9] = [
        (
            "min block size 15",
            stream_info_bytes(15, 4096, 44_100, 2, 16, 0),
            FlacError::Unsupported,
        ),
        (
            "min above max",
            stream_info_bytes(4096, 1024, 44_100, 2, 16, 0),
            FlacError::Unsupported,
        ),
        (
            "0 Hz sample rate",
            stream_info_bytes(4096, 4096, 0, 2, 16, 0),
            FlacError::Unsupported,
        ),
        (
            "655,351 Hz sample rate",
            stream_info_bytes(4096, 4096, 655_351, 2, 16, 0),
            FlacError::Unsupported,
        ),
        (
            "three channels",
            stream_info_bytes(4096, 4096, 44_100, 3, 16, 0),
            FlacError::Unsupported,
        ),
        (
            "3 bits",
            stream_info_bytes(4096, 4096, 44_100, 2, 3, 0),
            FlacError::Unsupported,
        ),
        (
            "25 bits",
            stream_info_bytes(4096, 4096, 44_100, 2, 25, 0),
            FlacError::Unsupported,
        ),
        (
            "32 bits",
            stream_info_bytes(4096, 4096, 44_100, 2, 32, 0),
            FlacError::Unsupported,
        ),
        (
            "33 bytes",
            stream_info_bytes(4096, 4096, 44_100, 2, 16, 0)[..33].to_vec(),
            FlacError::NeedData,
        ),
    ];

    for (name, bytes, expected) in cases {
        // Act
        let parsed = FlacStreamInfo::parse(&bytes);

        // Assert
        assert_eq!(parsed, Err(expected), "{name}");
    }
}

#[test]
fn should_read_every_field_when_parsing_a_valid_streaminfo() {
    // Arrange
    let bytes = stream_info_bytes(1152, 65_535, 192_000, 1, 24, 0x9_8765_4321);

    // Act
    let info = FlacStreamInfo::parse(&bytes).expect("valid STREAMINFO");

    // Assert
    assert_eq!(
        (
            info.min_block_size(),
            info.max_block_size(),
            info.sample_rate(),
            info.channels(),
            info.bits_per_sample(),
            info.total_samples()
        ),
        (1152, 65_535, 192_000, 1, 24, 0x9_8765_4321)
    );
}

#[test]
fn should_write_no_sample_when_a_frame_header_exceeds_stream_max_block_size() {
    // Arrange
    let mut decoder = FlacDecoder::new(stream(2, 16, 4608));
    let (valid, _, _) = valid_stereo_frame();
    decoder
        .decode_frame(&valid.build())
        .expect("the valid frame decodes");
    let left_before = decoder.left_plane().to_vec();
    let right_before = decoder.right_plane().to_vec();
    let mut oversized = HeaderSpec::new(4609, INDEPENDENT_STEREO);
    oversized.block_code = Some(7);
    let mut bytes = oversized.bytes();
    bytes.extend(vec![0x55; 20_000]);

    // Act
    let result = decoder.decode_frame(&bytes);

    // Assert
    assert_eq!(result, Err(FlacError::Unsupported));
    assert_eq!(decoder.left_plane(), left_before.as_slice());
    assert_eq!(decoder.right_plane(), right_before.as_slice());
}

#[test]
fn should_write_no_sample_when_buffer_capacity_is_smaller_than_block_size() {
    // Arrange
    let info = stream(2, 16, 4096);
    let (valid, left_want, right_want) = valid_stereo_frame();
    let frame_bytes = valid.build();
    let mut left_small = vec![0x1111_1111_i32; 63];
    let mut right_small = vec![0x2222_2222_i32; 63];
    let mut left_exact = vec![0_i32; 64];
    let mut right_exact = vec![0_i32; 64];

    // Act
    let too_small = info.decode_frame_into(
        &frame_bytes,
        FlacPlanes {
            left: &mut left_small,
            right: Some(&mut right_small),
        },
    );
    let exact = info.decode_frame_into(
        &frame_bytes,
        FlacPlanes {
            left: &mut left_exact,
            right: Some(&mut right_exact),
        },
    );

    // Assert
    assert_eq!(too_small, Err(FlacError::BufferTooSmall));
    assert!(left_small.iter().all(|&s| s == 0x1111_1111));
    assert!(right_small.iter().all(|&s| s == 0x2222_2222));
    assert_eq!(exact.map(|f| f.block_size), Ok(64));
    assert!(
        left_exact
            .iter()
            .zip(&left_want)
            .all(|(&got, &want)| i64::from(got) == want)
    );
    assert!(
        right_exact
            .iter()
            .zip(&right_want)
            .all(|(&got, &want)| i64::from(got) == want)
    );
}

#[test]
fn should_reject_partition_orders_that_do_not_divide_block_size_as_corrupt() {
    for partition_order in 13..=15 {
        // Arrange: 4,096 is not divisible by 2^13..2^15.
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let residual = Residual {
            rice2: false,
            partition_order,
            partitions: vec![Partition::Rice {
                parameter: 0,
                values: vec![0; 4096],
            }],
        };
        let frame = FrameSpec::new(
            HeaderSpec::new(4096, MONO),
            vec![Subframe::new(
                16,
                Prediction::Fixed {
                    order: 0,
                    warmup: Vec::new(),
                    residual,
                },
            )],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(
            result,
            Err(FlacError::Corrupt),
            "partition order {partition_order} on 4,096-sample block"
        );
    }
}

#[test]
fn should_decode_4096_one_sample_partitions_when_the_partition_order_is_12() {
    // Arrange
    let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
    let samples = tone(4096, 16, 0.3);
    let partitions = samples
        .iter()
        .enumerate()
        .map(|(i, &value)| Partition::Rice {
            parameter: 10 + (i % 5) as u32,
            values: vec![value],
        })
        .collect();
    let frame = FrameSpec::new(
        HeaderSpec::new(4096, MONO),
        vec![Subframe::new(
            16,
            Prediction::Fixed {
                order: 0,
                warmup: Vec::new(),
                residual: Residual {
                    rice2: false,
                    partition_order: 12,
                    partitions,
                },
            },
        )],
    );

    // Act
    let info = decoder
        .decode_frame(&frame.build())
        .expect("partition order 12 decodes");

    // Assert
    assert_eq!(info.block_size, 4096);
    assert_eq!(decoded(&decoder, 4096).0, samples);
}

#[test]
fn should_reject_damaged_sync_crcs_and_padding_when_decoding() {
    // Arrange
    let (valid, _, _) = valid_stereo_frame();
    let bit_len_is_unaligned = {
        let mut padded = valid.clone();
        padded.padding_ones = true;
        padded.build() != valid.build()
    };
    assert!(
        bit_len_is_unaligned,
        "the frame needs padding bits for the padding case"
    );
    let mut bad_sync = valid.build();
    bad_sync[1] = 0xfa;
    let mut bad_crc8 = valid.clone();
    bad_crc8.header.crc8_xor = 0x40;
    let mut bad_crc16 = valid.clone();
    bad_crc16.crc16_xor = 0x0100;
    let mut bad_padding = valid.clone();
    bad_padding.padding_ones = true;
    let cases = [
        ("sync", bad_sync, FlacError::InvalidSync),
        ("CRC-8", bad_crc8.build(), FlacError::Crc8Mismatch),
        ("CRC-16", bad_crc16.build(), FlacError::Crc16Mismatch),
        ("non-zero padding", bad_padding.build(), FlacError::Corrupt),
    ];

    for (name, bytes, expected) in cases {
        let mut decoder = FlacDecoder::new(stream(2, 16, 4096));

        // Act
        let result = decoder.decode_frame(&bytes);

        // Assert
        assert_eq!(result, Err(expected), "{name}");
    }
}

#[test]
fn should_reject_reserved_lpc_precision_and_negative_shift_as_corrupt() {
    let samples = tone(64, 16, 0.0);
    let cases = [("precision field 15", 16, 2), ("negative shift", 12, -1)];

    for (name, precision, shift) in cases {
        // Arrange
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(64, MONO),
            vec![Subframe::lpc(
                16,
                &samples,
                &[1, 0],
                precision,
                shift.max(0),
                8,
            )],
        );
        let mut subframe = frame.subframes[0].clone();
        if let Prediction::Lpc { shift: coded, .. } = &mut subframe.prediction {
            *coded = shift;
        }
        let frame = FrameSpec::new(frame.header.clone(), vec![subframe]);

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(result, Err(FlacError::Corrupt), "{name}");
    }
}

#[test]
fn should_reject_reserved_subframe_types_as_unsupported() {
    for kind in [2_u32, 3, 4, 5, 6, 7, 13, 20, 31] {
        // Arrange
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(16, MONO),
            vec![Subframe::new(16, Prediction::RawType(kind))],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(result, Err(FlacError::Unsupported), "subframe type {kind}");
    }
}

#[test]
fn should_reject_predictor_orders_longer_than_the_block_as_corrupt() {
    let fixed = Prediction::Fixed {
        order: 4,
        warmup: vec![0; 4],
        residual: Residual::rice(Vec::new(), 0),
    };
    let lpc = Prediction::Lpc {
        precision: 8,
        shift: 0,
        coefficients: vec![1, 1, 1],
        warmup: vec![0; 3],
        residual: Residual::rice(Vec::new(), 0),
    };

    for (name, prediction) in [("FIXED order 4", fixed), ("LPC order 3", lpc)] {
        // Arrange
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(2, MONO),
            vec![Subframe::new(16, prediction)],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(
            result,
            Err(FlacError::Corrupt),
            "{name} in a 2-sample block"
        );
    }
}

/// A 64-sample FIXED order 4 frame of `samples` whose residual is split into `2^partition_order`
/// partitions.
fn partitioned_fixed_frame(samples: &[i64], partition_order: u32) -> FrameSpec {
    let residual = fixed_residual(samples, 4);
    let per_partition = 64 >> partition_order;
    let mut partitions = Vec::new();
    let mut offset = 0;
    for partition in 0..(1 << partition_order) {
        let count = if partition == 0 {
            per_partition.max(4) - 4
        } else {
            per_partition
        };
        let end = (offset + count).min(residual.len());
        partitions.push(Partition::Rice {
            parameter: 6,
            values: residual[offset.min(end)..end].to_vec(),
        });
        offset += count;
    }

    FrameSpec::new(
        HeaderSpec::new(64, MONO),
        vec![Subframe::new(
            16,
            Prediction::Fixed {
                order: 4,
                warmup: samples[..4].to_vec(),
                residual: Residual {
                    rice2: false,
                    partition_order,
                    partitions,
                },
            },
        )],
    )
}

#[test]
fn should_accept_an_empty_first_partition_and_reject_one_shorter_than_the_order() {
    // Arrange
    let samples = tone(64, 16, 0.5);
    let warmup_only = FrameSpec::new(
        HeaderSpec::new(4, MONO),
        vec![Subframe::new(
            16,
            Prediction::Fixed {
                order: 4,
                warmup: samples[..4].to_vec(),
                residual: Residual::rice(Vec::new(), 0),
            },
        )],
    );
    let mut decoder = FlacDecoder::new(stream(1, 16, 4096));

    // Act
    let split_8 = decoder.decode_frame(&partitioned_fixed_frame(&samples, 3).build());
    let split_8_samples = decoded(&decoder, 64).0;
    let empty_first = decoder.decode_frame(&partitioned_fixed_frame(&samples, 4).build());
    let empty_first_samples = decoded(&decoder, 64).0;
    let shorter_first = decoder.decode_frame(&partitioned_fixed_frame(&samples, 5).build());
    let warmup_only_result = decoder.decode_frame(&warmup_only.build());
    let warmup_only_samples = decoded(&decoder, 4).0;

    // Assert
    assert!(
        split_8.is_ok(),
        "8 samples a partition over order 4: {split_8:?}"
    );
    assert_eq!(split_8_samples, samples);
    assert!(
        empty_first.is_ok(),
        "16 partitions of 4 samples leave the first empty, as libFLAC and ffmpeg allow: {empty_first:?}"
    );
    assert_eq!(empty_first_samples, samples);
    assert_eq!(
        shorter_first,
        Err(FlacError::Corrupt),
        "2 samples a partition under order 4"
    );
    assert!(
        warmup_only_result.is_ok(),
        "one partition may be empty: {warmup_only_result:?}"
    );
    assert_eq!(warmup_only_samples, samples[..4]);
}

#[test]
fn should_reject_a_rice_fold_of_u32_max_and_a_quotient_past_it() {
    let cases = [
        ("fold of u32::MAX (q = 3, k = 30)", (3, 0x3fff_ffff)),
        ("quotient 4 with k = 30", (4, 0)),
    ];

    for (name, code) in cases {
        // Arrange
        let mut decoder = FlacDecoder::new(stream(1, 24, 4096));
        let mut codes = vec![(0, 0); 16];
        codes[7] = code;
        let frame = FrameSpec::new(
            HeaderSpec::new(16, MONO),
            vec![Subframe::new(
                24,
                Prediction::Fixed {
                    order: 0,
                    warmup: Vec::new(),
                    residual: Residual {
                        rice2: true,
                        partition_order: 0,
                        partitions: vec![Partition::RiceCodes {
                            parameter: 30,
                            codes,
                        }],
                    },
                },
            )],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(result, Err(FlacError::Corrupt), "{name}");
    }
}

#[test]
fn should_end_a_huge_unary_run_at_its_value_or_the_frame_byte_limit() {
    // Arrange
    let run = |zeros: u32| {
        let mut codes = vec![(0, 0); 16];
        codes[0] = (zeros, 0);
        FrameSpec::new(
            HeaderSpec::new(16, MONO),
            vec![Subframe::new(
                16,
                Prediction::Fixed {
                    order: 0,
                    warmup: Vec::new(),
                    residual: Residual {
                        rice2: false,
                        partition_order: 0,
                        partitions: vec![Partition::RiceCodes {
                            parameter: 0,
                            codes,
                        }],
                    },
                },
            )],
        )
        .build()
    };
    let ended = run(480_000);
    // 524,288 bytes * 8 = 4,194,304 bits; exceed the 512 KiB frame read cap.
    let past_limit = run(4_300_000);
    let mut decoder = FlacDecoder::new(stream(1, 16, 4096));

    // Act
    let ended_result = decoder.decode_frame(&ended);
    let cut_result = decoder.decode_frame(&ended[..30_000]);
    let limit_result = decoder.decode_frame(&past_limit);

    // Assert
    assert_eq!(
        ended_result,
        Err(FlacError::Corrupt),
        "a 240,000 residual is past 16 bits"
    );
    assert_eq!(cut_result, Err(FlacError::NeedData));
    assert_eq!(
        limit_result,
        Err(FlacError::NeedData),
        "the run passes the 512 KiB frame limit"
    );
}

#[test]
fn should_reject_samples_past_their_depth_in_every_channel_mode() {
    let verbatim =
        |bits: u32, value: i64| Subframe::new(bits, Prediction::Verbatim(vec![value; 16]));
    let overflowing_fixed = |bits: u32| {
        let max = (1_i64 << (bits - 1)) - 1;
        Subframe::new(
            bits,
            Prediction::Fixed {
                order: 1,
                warmup: vec![max],
                residual: Residual::rice(vec![1; 15], 2),
            },
        )
    };
    let wide_lpc = Subframe::new(
        16,
        Prediction::Lpc {
            precision: 15,
            shift: 0,
            coefficients: vec![-16_384; 12],
            warmup: vec![32_767; 12],
            residual: Residual {
                rice2: true,
                partition_order: 0,
                partitions: vec![Partition::Escape {
                    raw_bits: 31,
                    values: vec![-(1 << 30); 4],
                }],
            },
        },
    );
    let cases = [
        ("mono FIXED past 16 bits", MONO, vec![overflowing_fixed(16)]),
        (
            "mono LPC with a 64-bit sum and a wide residual",
            MONO,
            vec![wide_lpc],
        ),
        (
            "independent right past 16 bits",
            INDEPENDENT_STEREO,
            vec![verbatim(16, 0), overflowing_fixed(16)],
        ),
        (
            "left-side: right = 32,767 - (-1)",
            LEFT_SIDE,
            vec![verbatim(16, 32_767), verbatim(17, -1)],
        ),
        (
            "right-side: left = 1 + 32,767",
            RIGHT_SIDE,
            vec![verbatim(17, 1), verbatim(16, 32_767)],
        ),
        (
            "mid-side: left = (65,535 + 1) / 2",
            MID_SIDE,
            vec![verbatim(16, 32_767), verbatim(17, 1)],
        ),
        (
            "side channel FIXED past 17 bits",
            LEFT_SIDE,
            vec![verbatim(16, 0), overflowing_fixed(17)],
        ),
    ];

    for (name, assignment, subframes) in cases {
        // Arrange
        let channels = if assignment == MONO { 1 } else { 2 };
        let mut decoder = FlacDecoder::new(stream(channels, 16, 4096));
        let frame = FrameSpec::new(HeaderSpec::new(16, assignment), subframes);

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert_eq!(result, Err(FlacError::Corrupt), "{name}");
    }
}

#[test]
fn should_decode_full_scale_24_bit_mid_side_extremes_exactly() {
    // Arrange
    let left = [-8_388_608_i64, 8_388_607, -8_388_608, 0];
    let right = [8_388_607_i64, -8_388_608, -8_388_608, -1];
    let mid: Vec<i64> = left.iter().zip(&right).map(|(l, r)| (l + r) >> 1).collect();
    let side: Vec<i64> = left.iter().zip(&right).map(|(l, r)| l - r).collect();
    let repeat = |values: &[i64]| values.iter().copied().cycle().take(16).collect::<Vec<_>>();
    let mut decoder = FlacDecoder::new(stream(2, 24, 4096));
    let frame = FrameSpec::new(
        HeaderSpec::new(16, MID_SIDE),
        vec![
            Subframe::new(24, Prediction::Verbatim(repeat(&mid))),
            Subframe::new(25, Prediction::Verbatim(repeat(&side))),
        ],
    );

    // Act
    let result = decoder.decode_frame(&frame.build());

    // Assert
    assert!(result.is_ok(), "{result:?}");
    assert_eq!(decoded(&decoder, 16), (repeat(&left), repeat(&right)));
}

#[test]
fn should_decode_4_bit_and_20_bit_subframes_at_full_scale() {
    for bits in [4_u8, 8, 12, 20] {
        // Arrange
        let min = -(1_i64 << (bits - 1));
        let max = (1_i64 << (bits - 1)) - 1;
        let samples: Vec<i64> = (0..32_i64)
            .map(|i| match i % 4 {
                0 => min,
                1 => max,
                2 => 0,
                _ => -1,
            })
            .collect();
        let mut decoder = FlacDecoder::new(stream(1, bits, 64));
        let frame = FrameSpec::new(
            HeaderSpec::new(32, MONO),
            vec![Subframe::fixed(
                u32::from(bits),
                &samples,
                1,
                u32::from(bits).min(14),
            )],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert!(result.is_ok(), "{bits}-bit: {result:?}");
        assert_eq!(decoded(&decoder, 32).0, samples, "{bits}-bit");
    }
}

#[test]
fn should_decode_escape_partitions_with_zero_and_nonzero_raw_bits() {
    for rice2 in [false, true] {
        // Arrange
        let residual_values: Vec<i64> = (0..63).map(|i| (i * 37 % 101) - 50).collect();
        let partitions = vec![
            Partition::Escape {
                raw_bits: 0,
                values: vec![0; 15],
            },
            Partition::Escape {
                raw_bits: 9,
                values: residual_values[15..31].to_vec(),
            },
            Partition::Rice {
                parameter: 4,
                values: residual_values[31..47].to_vec(),
            },
            Partition::Escape {
                raw_bits: 31,
                values: residual_values[47..63].to_vec(),
            },
        ];
        let mut residual = vec![0; 15];
        residual.extend(&residual_values[15..]);
        let expected = restore_fixed(&[1234], &residual, 1);
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(64, MONO),
            vec![Subframe::new(
                16,
                Prediction::Fixed {
                    order: 1,
                    warmup: vec![1234],
                    residual: Residual {
                        rice2,
                        partition_order: 2,
                        partitions,
                    },
                },
            )],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert!(result.is_ok(), "rice2 {rice2}: {result:?}");
        assert_eq!(decoded(&decoder, 64).0, expected, "rice2 {rice2}");
    }
}

#[test]
fn should_decode_every_fixed_order_and_rice2_parameters_exactly() {
    for order in 0..=4 {
        // Arrange
        let samples = tone(256, 24, f64::from(order));
        let mut decoder = FlacDecoder::new(stream(1, 24, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(256, MONO),
            vec![Subframe::fixed(24, &samples, order, 20)],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert!(result.is_ok(), "FIXED order {order}: {result:?}");
        assert_eq!(decoded(&decoder, 256).0, samples, "FIXED order {order}");
    }
}

#[test]
fn should_restore_8_wasted_bits_and_reject_wasting_every_bit() {
    // Arrange
    let coded = tone(32, 16, 0.2);
    let mut verbatim = Subframe::new(24, Prediction::Verbatim(coded.clone()));
    verbatim.wasted_bits = 8;
    let mut constant = Subframe::new(24, Prediction::Constant(-77));
    constant.wasted_bits = 8;
    let mut all_wasted = Subframe::new(24, Prediction::Constant(0));
    all_wasted.wasted_bits = 24;
    let mut decoder = FlacDecoder::new(stream(2, 24, 4096));

    // Act
    let result = decoder.decode_frame(
        &FrameSpec::new(
            HeaderSpec::new(32, INDEPENDENT_STEREO),
            vec![verbatim, constant.clone()],
        )
        .build(),
    );
    let samples = decoded(&decoder, 32);
    let all_wasted_result = decoder.decode_frame(
        &FrameSpec::new(
            HeaderSpec::new(32, INDEPENDENT_STEREO),
            vec![all_wasted, constant],
        )
        .build(),
    );

    // Assert
    assert!(result.is_ok(), "{result:?}");
    assert_eq!(
        samples,
        (coded.iter().map(|s| s * 256).collect(), vec![-77 * 256; 32])
    );
    assert_eq!(all_wasted_result, Err(FlacError::Corrupt));
}

#[test]
fn should_decode_lpc_exactly_at_the_31_32_and_33_bit_accumulator_boundaries() {
    // 16-bit samples, order 12 (ceil(log2) = 4): precision 11 sums in 32 bits, 12 and 13 in 64.
    for precision in [11_u32, 12, 13] {
        // Arrange
        let extreme = -(1_i64 << (precision - 1));
        let coefficients = vec![extreme; 12];
        let samples: Vec<i64> = (0..128)
            .map(|i| if i % 7 == 0 { 32_767 } else { -32_768 })
            .collect();
        let mut decoder = FlacDecoder::new(stream(1, 16, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(128, MONO),
            vec![Subframe::lpc(16, &samples, &coefficients, precision, 0, 29)],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert!(result.is_ok(), "precision {precision}: {result:?}");
        assert_eq!(decoded(&decoder, 128).0, samples, "precision {precision}");
    }
}

#[test]
fn should_decode_lpc_orders_13_to_32_exactly() {
    for order in [13_usize, 20, 32] {
        // Arrange
        let samples = tone(512, 24, 0.9);
        let mut noise = XorShift32::new(order as u32);
        let coefficients: Vec<i64> = (0..order)
            .map(|_| i64::from(noise.next_signed(12)))
            .collect();
        let mut decoder = FlacDecoder::new(stream(1, 24, 4096));
        let frame = FrameSpec::new(
            HeaderSpec::new(512, MONO),
            vec![Subframe::lpc(24, &samples, &coefficients, 12, 9, 22)],
        );

        // Act
        let result = decoder.decode_frame(&frame.build());

        // Assert
        assert!(result.is_ok(), "order {order}: {result:?}");
        assert_eq!(decoded(&decoder, 512).0, samples, "order {order}");
    }
}

/// `frame` re-headed as variable blocksize, starting at `sample`, with its CRCs recomputed.
fn renumbered_variable(frame: &[u8], header_bytes: usize, sample: u64) -> Vec<u8> {
    let coded_len = match frame[4] {
        0x00..0x80 => 1,
        0xc0..0xe0 => 2,
        0xe0..0xf0 => 3,
        0xf0..0xf8 => 4,
        0xf8..0xfc => 5,
        0xfc..0xfe => 6,
        _ => 7,
    };
    let mut header = vec![0xff, 0xf9, frame[2], frame[3]];
    header.extend(coded_number(sample));
    header.extend(&frame[4 + coded_len..header_bytes - 1]);
    header.push(crc8(&header));
    let body_end = frame.len() - 2;
    let mut bytes = header;
    bytes.extend(&frame[header_bytes..body_end]);
    let crc = crc16(&bytes);
    bytes.extend(crc.to_be_bytes());

    bytes
}

#[test]
fn should_decode_variable_blocksize_frames_numbered_with_7_byte_sample_numbers() {
    // Arrange
    let base = 1_u64 << 35;
    let sizes = [256_usize, 256, 64, 128, 64];
    let info = FlacStreamInfo::parse(&stream_info_bytes(64, 256, 44_100, 2, 16, 0))
        .expect("valid STREAMINFO");
    let mut expected_interleaved = Vec::new();
    let mut stream_bytes = Vec::new();
    let mut next = base;
    for (idx, &block_size) in sizes.iter().enumerate() {
        let left = tone(block_size, 16, idx as f64);
        let right = tone(block_size, 16, idx as f64 + 1.5);
        for (&l, &r) in left.iter().zip(&right) {
            expected_interleaved.push(l as i32);
            expected_interleaved.push(r as i32);
        }
        let fixed_frame = FrameSpec::new(
            HeaderSpec::new(block_size as u32, INDEPENDENT_STEREO),
            vec![
                Subframe::fixed(16, &left, 2, 8),
                Subframe::fixed(16, &right, 2, 8),
            ],
        )
        .build();
        let header = info
            .parse_frame_header(&fixed_frame)
            .expect("fixed header parses");
        stream_bytes.extend(renumbered_variable(
            &fixed_frame,
            usize::from(header.header_bytes),
            next,
        ));
        next += block_size as u64;
    }
    let variable = EncodedFlac {
        stream_info: stream_info_bytes(64, 256, 44_100, 2, 16, 0),
        audio: stream_bytes,
    };

    // Act
    let (decoded_samples, frames) = variable.decode_all();

    // Assert
    assert_eq!(decoded_samples, expected_interleaved);
    assert_eq!(frames[0].starting_sample, base);
    assert_eq!(frames[2].starting_sample, base + 512);
    assert!(
        frames
            .iter()
            .all(|frame| frame.blocking_strategy == BlockingStrategy::Variable)
    );
}

/// Embedded real 24-bit stereo 48 kHz 4-frame `ffmpeg` stream (128 samples/frame) and its frame
/// offsets.
fn real_stream() -> (EncodedFlac, Vec<usize>) {
    let encoded = FLAC_24B_STEREO_48K_4FRAMES.encoded();
    let offsets = encoded.frame_offsets();
    assert_eq!(offsets.len(), 4, "4 frames in embedded recovery stream");

    (encoded, offsets)
}

#[test]
fn should_fail_cleanly_when_a_frame_is_truncated_at_every_byte() {
    // Arrange
    let (encoded, offsets) = real_stream();
    let frame = &encoded.audio[offsets[1]..offsets[2]];
    let mut decoder = FlacDecoder::new(encoded.stream_info());

    for len in 0..frame.len() {
        // Act
        let result = decoder.decode_frame(&frame[..len]);

        // Assert
        assert_eq!(
            result,
            Err(FlacError::NeedData),
            "a frame cut to {len} of {} bytes",
            frame.len()
        );
    }
}

#[test]
fn should_never_trap_and_never_overrun_on_1000_deterministic_byte_mutations() {
    // Arrange
    let (encoded, offsets) = real_stream();
    let frame = encoded.audio[offsets[1]..offsets[2]].to_vec();
    let mut decoder = FlacDecoder::new(encoded.stream_info());
    let mut noise = XorShift32::new(0x5eed);
    let mut accepted = 0;

    for _ in 0..1000 {
        let mut mutated = frame.clone();
        for _ in 0..=(noise.next_u32() % 4) {
            let at = noise.next_u32() as usize % mutated.len();
            mutated[at] ^= (noise.next_u32() % 255 + 1) as u8;
        }

        // Act
        let result = decoder.decode_frame(&mutated);
        let found = decoder.find_next_confirmed_frame(
            &mutated,
            0,
            0..=u64::MAX,
            None,
            &mut FlacBudget::new(),
        );

        // Assert
        if let Ok(info) = result {
            accepted += 1;
            assert!(info.bytes_consumed <= mutated.len());
            assert_eq!(found.map(|(offset, _)| offset), Some(0));
        }
    }
    assert!(
        accepted < 10,
        "CRC-16 rejects almost every mutation: {accepted} accepted"
    );
}

#[test]
fn should_find_the_next_crc16_confirmed_frame_past_damage_and_false_syncs() {
    // Arrange
    let (encoded, offsets) = real_stream();
    let info = encoded.stream_info();
    let block = u64::from(info.min_block_size());
    let mut damaged = encoded.audio.clone();
    damaged[offsets[1] + 50] ^= 0x10;
    // A header with a valid CRC-8 for frame 2, but junk for a body, inside frame 1's damaged bytes.
    let mut false_sync = HeaderSpec::new(block as u32, MID_SIDE);
    false_sync.number = 2;
    let false_at = offsets[1] + 150;
    let false_bytes = false_sync.bytes();
    damaged[false_at..false_at + false_bytes.len()].copy_from_slice(&false_bytes);
    let mut decoder = FlacDecoder::new(info);

    // Act
    let damaged_frame = decoder.decode_frame(&damaged[offsets[1]..]);
    let next = decoder.find_next_confirmed_frame(
        &damaged,
        offsets[1] + 1,
        2 * block..=2 * block,
        Some(BlockingStrategy::Fixed),
        &mut FlacBudget::new(),
    );
    let any_after = decoder.find_next_confirmed_frame(
        &damaged,
        offsets[1] + 1,
        block..=u64::MAX,
        None,
        &mut FlacBudget::new(),
    );
    let wrong_strategy = decoder.find_next_confirmed_frame(
        &damaged,
        offsets[1] + 1,
        0..=u64::MAX,
        Some(BlockingStrategy::Variable),
        &mut FlacBudget::new(),
    );
    let too_late = decoder.find_next_confirmed_frame(
        &damaged,
        offsets[1] + 1,
        0..=block,
        None,
        &mut FlacBudget::new(),
    );

    // Assert
    assert_eq!(damaged_frame, Err(FlacError::Crc16Mismatch));
    assert_eq!(
        info.parse_frame_header(&damaged[false_at..])
            .map(|h| h.starting_sample),
        Ok(2 * block)
    );
    assert_eq!(
        next.map(|(offset, header)| (offset, header.starting_sample)),
        Some((offsets[2], 2 * block))
    );
    assert_eq!(any_after.map(|(offset, _)| offset), Some(offsets[2]));
    assert_eq!(wrong_strategy, None);
    assert_eq!(too_late, None);
}

#[test]
fn should_bound_the_scan_by_inclusive_first_and_last_samples() {
    // Arrange
    let (encoded, offsets) = real_stream();
    let info = encoded.stream_info();
    let block = u64::from(info.min_block_size());
    let mut decoder = FlacDecoder::new(info);
    let frame_2 = 2 * block;
    let search = |decoder: &mut FlacDecoder, samples: core::ops::RangeInclusive<u64>| {
        decoder
            .find_next_confirmed_frame(
                &encoded.audio,
                offsets[1] + 1,
                samples,
                None,
                &mut FlacBudget::new(),
            )
            .map(|(offset, header)| (offset, header.starting_sample))
    };

    // Act
    let exact = search(&mut decoder, frame_2..=frame_2);
    let first_is_inclusive = search(&mut decoder, frame_2..=u64::MAX);
    let last_is_inclusive = search(&mut decoder, 0..=frame_2);
    let one_past = search(&mut decoder, frame_2 + 1..=u64::MAX);
    let one_short = search(&mut decoder, 0..=frame_2 - 1);
    let header_only = decoder
        .find_next_header(
            &encoded.audio,
            offsets[1] + 1,
            encoded.audio.len(),
            frame_2..=frame_2,
            None,
        )
        .map(|(offset, _)| offset);

    // Assert
    assert_eq!(exact, Some((offsets[2], frame_2)));
    assert_eq!(first_is_inclusive, Some((offsets[2], frame_2)));
    assert_eq!(last_is_inclusive, Some((offsets[2], frame_2)));
    assert_eq!(one_past, Some((offsets[3], 3 * block)));
    assert_eq!(one_short, None);
    assert_eq!(header_only, Some(offsets[2]));
}

/// `copies` false candidates for frame 2 (a good header for frame 2, then `body`), then real frame
/// 2.
fn false_candidates_then_frame_2(
    encoded: &EncodedFlac,
    offsets: &[usize],
    copies: usize,
    body: &[u8],
) -> Vec<u8> {
    let block = u32::from(encoded.stream_info().min_block_size());
    let mut header = HeaderSpec::new(block, INDEPENDENT_STEREO);
    header.number = 2;
    let mut bytes = Vec::new();
    for _ in 0..copies {
        bytes.extend(header.bytes());
        bytes.extend(body);
    }
    bytes.extend(&encoded.audio[offsets[2]..offsets[3]]);

    bytes
}

#[test]
fn should_stop_confirming_after_32_candidates_in_one_budget() {
    // Arrange
    let (encoded, offsets) = real_stream();
    let info = encoded.stream_info();
    let frame_2_sample = 2 * u64::from(info.min_block_size());
    let mut decoder = FlacDecoder::new(info);
    let junk = [0_u8; 24];
    let few = false_candidates_then_frame_2(&encoded, &offsets, 10, &junk);
    let many = false_candidates_then_frame_2(&encoded, &offsets, 40, &junk);
    let mut few_budget = FlacBudget::new();
    let mut many_budget = FlacBudget::new();

    // Act
    let after_few = decoder.find_next_confirmed_frame(
        &few,
        0,
        frame_2_sample..=frame_2_sample,
        None,
        &mut few_budget,
    );
    let after_many = decoder.find_next_confirmed_frame(
        &many,
        0,
        frame_2_sample..=frame_2_sample,
        None,
        &mut many_budget,
    );

    // Assert
    assert_eq!(
        after_few.map(|(offset, _)| offset),
        Some(few.len() - (offsets[3] - offsets[2]))
    );
    assert_eq!(
        few_budget.attempts(),
        32 - 11,
        "10 false candidates and the real frame"
    );
    assert_eq!(after_many, None, "the real frame is the 41st candidate");
    assert_eq!(many_budget.attempts(), 0);
}

#[test]
fn should_stop_confirming_once_candidates_spend_byte_budget() {
    // Arrange: 24-bit stereo 4,096-sample frames (~24 KiB each), byte budget 64 KiB.
    let info = FlacStreamInfo::parse(&stream_info_bytes(4096, 4096, 48_000, 2, 24, 0))
        .expect("valid STREAMINFO");
    let mut decoder = FlacDecoder::new(info);
    let mut noise = XorShift32::new(99);
    let channel = |noise: &mut XorShift32| {
        (0..4096)
            .map(|_| i64::from(noise.next_signed(24)))
            .collect::<Vec<_>>()
    };
    let mut real_frame = FrameSpec::new(
        HeaderSpec::new(4096, INDEPENDENT_STEREO),
        vec![
            Subframe::new(24, Prediction::Verbatim(channel(&mut noise))),
            Subframe::new(24, Prediction::Verbatim(channel(&mut noise))),
        ],
    );
    real_frame.header.number = 2;
    let real_bytes = real_frame.build();
    let mut false_frame = real_frame;
    false_frame.crc16_xor = 1;
    let false_bytes = false_frame.build();

    let span = |copies: usize| {
        let mut bytes: Vec<u8> = (0..copies).flat_map(|_| false_bytes.clone()).collect();
        bytes.extend(&real_bytes);
        bytes
    };
    let one = span(1);
    let three = span(3);
    let mut one_budget = FlacBudget::with_bytes(65_536);
    let mut three_budget = FlacBudget::with_bytes(65_536);

    // Act
    let after_one = decoder.find_next_confirmed_frame(&one, 0, 8192..=8192, None, &mut one_budget);
    let after_three =
        decoder.find_next_confirmed_frame(&three, 0, 8192..=8192, None, &mut three_budget);

    // Assert
    assert_eq!(after_one.map(|(offset, _)| offset), Some(false_bytes.len()));
    assert_eq!(
        after_three, None,
        "three 24 KiB false frames spend the 64 KiB byte budget"
    );
    assert_eq!(three_budget.bytes(), 0);
    assert!(
        three_budget.attempts() >= 29,
        "bytes ran out, not candidates"
    );
}

/// A run of Rice values read straight from the bytes leaves the reader where the values end, so it
/// charges the budget no read-ahead past them: two 14-byte frames, the first failing its CRC-16,
/// confirm the second in 29 bytes.
#[test]
fn should_confirm_the_next_frame_when_a_fast_rice_run_leaves_a_tight_budget() {
    // Arrange
    let info = stream(1, 16, 16);
    let frame = |number: u64, crc16_xor: u16| {
        let mut header = HeaderSpec::new(16, MONO);
        header.number = number;
        let mut spec = FrameSpec::new(header, vec![Subframe::fixed(16, &[0; 16], 0, 0)]);
        spec.crc16_xor = crc16_xor;
        spec.build()
    };
    let bad = frame(0, 1);
    let good = frame(1, 0);
    let bytes = [bad.as_slice(), good.as_slice()].concat();
    let mut decoder = FlacDecoder::new(info);
    let mut budget = FlacBudget::with_bytes(29);

    // Act
    let next = decoder.find_next_confirmed_frame(&bytes, 0, 0..=u64::MAX, None, &mut budget);

    // Assert
    assert_eq!((bad.len(), good.len()), (14, 14));
    assert_eq!(next.map(|(offset, _)| offset), Some(14));
}

#[test]
fn should_preserve_corrupt_when_rice2_unary_overflows_near_eof() {
    let info = stream(1, 24, 64);
    let mut decoder = FlacDecoder::new(info);

    // Case 1: Rice2 k=30 (max_quotient=3), quotient=4 (4 zeros + stop bit) with fewer than 30
    // remainder bits left before EOF.
    let mut terminated = BitWriter::default();
    terminated.write_bytes(&HeaderSpec::new(16, MONO).bytes());
    terminated.write(0, 1); // zero_bit
    terminated.write(8, 6); // FIXED order 0
    terminated.write(0, 1); // no wasted bits
    terminated.write(1, 2); // Rice2
    terminated.write(0, 4); // partition_order = 0
    terminated.write(30, 5); // parameter = 30 -> max_quotient = 3
    terminated.write_unary(4); // quotient = 4 > 3 (CORRUPT)
    terminated.pad_to_byte(false); // leaves only 5 bits (< 30) before EOF

    // Case 2: Rice2 k=30, 8 zero bits running straight into EOF with no stop bit.
    let mut unterminated = BitWriter::default();
    unterminated.write_bytes(&HeaderSpec::new(16, MONO).bytes());
    unterminated.write(0, 1);
    unterminated.write(8, 6); // FIXED order 0
    unterminated.write(0, 1);
    unterminated.write(1, 2); // Rice2
    unterminated.write(0, 4); // partition_order = 0
    unterminated.write(30, 5); // parameter = 30 -> max_quotient = 3
    unterminated.write(0, 8); // 8 zeros > 3 straight at EOF
    unterminated.pad_to_byte(false);

    let terminated_result = decoder.decode_frame(&terminated.into_bytes());
    let unterminated_result = decoder.decode_frame(&unterminated.into_bytes());

    assert_eq!(terminated_result, Err(FlacError::Corrupt));
    assert_eq!(unterminated_result, Err(FlacError::Corrupt));
}

#[test]
fn should_exit_early_without_clobbering_tail_on_truncated_65535_sample_flac_frames() {
    const SENTINEL: i32 = 0x5a5a_5a5a;

    let info = FlacStreamInfo::parse(&stream_info_bytes(65_535, 65_535, 48_000, 1, 16, 65_535))
        .expect("valid 65,535-sample STREAMINFO");
    let header_bytes = HeaderSpec::new(65_535, MONO).bytes();

    // 1. CONSTANT truncated inside the 16-bit constant sample.
    let mut constant = header_bytes.clone();
    constant.extend_from_slice(&[0x00, 0x12]);

    // 2. VERBATIM truncated after 2 samples.
    let mut verbatim = header_bytes.clone();
    verbatim.extend_from_slice(&[0x02, 0x00, 0x01, 0x00, 0x02]);

    // 3. ESCAPE truncated before its 5-bit raw_bits field completes (would otherwise read raw_bits=0
    // and zero-fill all 65,535 samples). Using wasted_bits=2 (2 unary bits) puts the end of the
    // 4-bit escape parameter at bit offset 20, leaving only 4 bits (< 5) before the byte boundary.
    let mut escape_hdr = BitWriter::default();
    escape_hdr.write_bytes(&header_bytes);
    escape_hdr.write(0, 1);
    escape_hdr.write(8, 6); // FIXED order 0
    escape_hdr.write(1, 1); // has_wasted = 1
    escape_hdr.write_unary(1); // wasted = 2 (2 bits -> bit 10)
    escape_hdr.write(0, 2); // Rice (bit 12)
    escape_hdr.write(0, 4); // partition_order = 0 (bit 16)
    escape_hdr.write(15, 4); // escape (bit 20)
    escape_hdr.pad_to_byte(false); // only 4 bits left (< 5 bits for raw_bits)

    // 4. ESCAPE with raw_bits=16 truncated after 2 residual values.
    let mut escape_body = BitWriter::default();
    escape_body.write_bytes(&header_bytes);
    escape_body.write(0, 1);
    escape_body.write(8, 6); // FIXED order 0
    escape_body.write(0, 1);
    escape_body.write(0, 2); // Rice
    escape_body.write(0, 4); // partition_order = 0
    escape_body.write(15, 4); // escape
    escape_body.write(16, 5); // raw_bits = 16
    escape_body.write_signed(10, 16);
    escape_body.write_signed(-20, 16);
    escape_body.pad_to_byte(false);

    let cases: [(&str, Vec<u8>, bool); 4] = [
        ("truncated CONSTANT", constant, true),
        ("truncated VERBATIM", verbatim, false),
        ("truncated ESCAPE raw_bits", escape_hdr.into_bytes(), true),
        ("truncated ESCAPE body", escape_body.into_bytes(), false),
    ];

    for (name, bytes, expect_head_untouched) in cases {
        let mut left = vec![SENTINEL; 65_535];

        let result = info.decode_frame_into(
            &bytes,
            FlacPlanes {
                left: &mut left,
                right: None,
            },
        );

        assert_eq!(result, Err(FlacError::NeedData), "{name}");
        assert_eq!(left[65_534], SENTINEL, "{name}: tail sentinel clobbered");

        if expect_head_untouched {
            assert_eq!(left[0], SENTINEL, "{name}: head sentinel clobbered");
        }
    }
}

#[test]
fn should_leave_budget_untouched_when_confirm_or_scan_misses_stereo_right_plane() {
    let info = stream(2, 16, 64);
    let (valid, _, _) = valid_stereo_frame();
    let frame_bytes = valid.build();
    let mut left = vec![0_i32; 64];

    let mut confirm_budget = FlacBudget::with_limits(4096, 5);
    let confirm_result = info.confirm_frame_with(
        &frame_bytes,
        &mut confirm_budget,
        FlacPlanes {
            left: &mut left,
            right: None,
        },
    );

    let mut scan_budget = FlacBudget::with_limits(4096, 5);
    let scan_result = info.find_next_confirmed_frame_with(
        &frame_bytes,
        0,
        0..=u64::MAX,
        None,
        &mut scan_budget,
        FlacPlanes {
            left: &mut left,
            right: None,
        },
    );

    assert_eq!(confirm_result, Err(FlacError::Unsupported));
    assert_eq!(confirm_budget, FlacBudget::with_limits(4096, 5));
    assert_eq!(scan_result, None);
    assert_eq!(scan_budget, FlacBudget::with_limits(4096, 5));
}

#[test]
fn should_confirm_and_scan_with_caller_owned_planes_and_explicit_budget_limits() {
    let (encoded, offsets) = real_stream();
    let info = encoded.stream_info();
    let block = usize::from(info.max_block_size());
    let frame_0 = &encoded.audio[offsets[0]..offsets[1]];
    let mut left = vec![0_i32; block];
    let mut right = vec![0_i32; block];

    // FlacBudget::with_limits + FlacStreamInfo::confirm_frame_with
    let mut budget = FlacBudget::with_limits(frame_0.len() as u32, 1);
    let confirmed = info.confirm_frame_with(
        frame_0,
        &mut budget,
        FlacPlanes {
            left: &mut left,
            right: Some(&mut right),
        },
    );
    let exhausted = info.confirm_frame_with(
        frame_0,
        &mut budget,
        FlacPlanes {
            left: &mut left,
            right: Some(&mut right),
        },
    );

    assert_eq!(confirmed, Ok(()));
    assert_eq!(budget.attempts(), 0);
    assert_eq!(budget.bytes(), 0);
    assert_eq!(exhausted, Err(FlacError::BudgetSpent));

    // FlacStreamInfo::find_next_confirmed_frame_with skipping a false sync
    let mut damaged = encoded.audio.clone();
    damaged[offsets[1] + 20] ^= 0x80;
    let mut scan_budget = FlacBudget::with_limits(65_536, 4);
    let found = info.find_next_confirmed_frame_with(
        &damaged,
        offsets[1] + 1,
        0..=u64::MAX,
        Some(BlockingStrategy::Fixed),
        &mut scan_budget,
        FlacPlanes {
            left: &mut left,
            right: Some(&mut right),
        },
    );

    assert_eq!(
        found.map(|(offset, header)| (offset, header.starting_sample)),
        Some((offsets[2], 2 * block as u64))
    );
    assert!(scan_budget.attempts() < 4);

    // FlacDecoder::with_capacity enforces its capped capacity without touching planes
    let mut capped = FlacDecoder::with_capacity(info, block - 1);
    let mut exact = FlacDecoder::with_capacity(info, block);

    assert_eq!(capped.stream_info(), &info);
    assert_eq!(capped.capacity(), block - 1);
    assert_eq!(capped.decode_frame(frame_0), Err(FlacError::BufferTooSmall));
    assert!(capped.left_plane().iter().all(|&sample| sample == 0));
    assert_eq!(exact.decode_frame(frame_0).map(|f| f.block_size), Ok(block));
}

#[test]
fn should_reject_nonzero_subframe_zero_bit_and_reserved_residual_methods() {
    let samples = tone(32, 16, 0.1);
    let mut decoder = FlacDecoder::new(stream(1, 16, 64));

    let mut bad_zero_bit = Subframe::new(16, Prediction::Constant(42));
    bad_zero_bit.zero_bit = true;
    let zero_bit_frame = FrameSpec::new(HeaderSpec::new(32, MONO), vec![bad_zero_bit]).build();

    let mut fixed_m2 = Subframe::fixed(16, &samples, 1, 6);
    fixed_m2.residual_method_override = Some(2);
    let fixed_m2_frame = FrameSpec::new(HeaderSpec::new(32, MONO), vec![fixed_m2]).build();

    let mut fixed_m3 = Subframe::fixed(16, &samples, 1, 6);
    fixed_m3.residual_method_override = Some(3);
    let fixed_m3_frame = FrameSpec::new(HeaderSpec::new(32, MONO), vec![fixed_m3]).build();

    let mut lpc_m2 = Subframe::lpc(16, &samples, &[1], 8, 0, 6);
    lpc_m2.residual_method_override = Some(2);
    let lpc_m2_frame = FrameSpec::new(HeaderSpec::new(32, MONO), vec![lpc_m2]).build();

    let mut lpc_m3 = Subframe::lpc(16, &samples, &[1], 8, 0, 6);
    lpc_m3.residual_method_override = Some(3);
    let lpc_m3_frame = FrameSpec::new(HeaderSpec::new(32, MONO), vec![lpc_m3]).build();

    assert_eq!(
        decoder.decode_frame(&zero_bit_frame),
        Err(FlacError::Corrupt)
    );
    assert_eq!(
        decoder.decode_frame(&fixed_m2_frame),
        Err(FlacError::Unsupported)
    );
    assert_eq!(
        decoder.decode_frame(&fixed_m3_frame),
        Err(FlacError::Unsupported)
    );
    assert_eq!(
        decoder.decode_frame(&lpc_m2_frame),
        Err(FlacError::Unsupported)
    );
    assert_eq!(
        decoder.decode_frame(&lpc_m3_frame),
        Err(FlacError::Unsupported)
    );
}

#[test]
fn should_decode_wasted_bits_up_to_bits_minus_one_and_single_sample_blocks() {
    // 1. wasted_bits == bits - 1 leaves 1 coded bit (values 0 and -1 -> 0 and -2^(bits-1)).
    for bits in [16_u8, 24] {
        let mut decoder = FlacDecoder::new(stream(1, bits, 64));
        let coded = vec![0_i64, -1, -1, 0, -1, 0, 0, -1, 0, -1, 0, 0, -1, -1, 0, 0];
        let mut subframe = Subframe::new(u32::from(bits), Prediction::Verbatim(coded.clone()));
        subframe.wasted_bits = u32::from(bits - 1);
        let frame = FrameSpec::new(HeaderSpec::new(16, MONO), vec![subframe]).build();

        let decoded_info = decoder
            .decode_frame(&frame)
            .expect("wasted == bits - 1 is valid");
        let expected: Vec<i64> = coded.iter().map(|&v| v << (bits - 1)).collect();

        assert_eq!(decoded_info.block_size, 16);
        assert_eq!(decoded(&decoder, 16).0, expected);
    }

    // 2. Single-sample final blocks (block_size == 1) across valid predictors.
    let mut decoder = FlacDecoder::new(stream(1, 16, 64));
    let sample = -12_345_i64;
    let valid_single = [
        ("CONSTANT", Subframe::new(16, Prediction::Constant(sample))),
        (
            "VERBATIM",
            Subframe::new(16, Prediction::Verbatim(vec![sample])),
        ),
        ("FIXED order 0", Subframe::fixed(16, &[sample], 0, 12)),
        ("FIXED order 1", Subframe::fixed(16, &[sample], 1, 0)),
        ("LPC order 1", Subframe::lpc(16, &[sample], &[1], 8, 0, 0)),
    ];

    for (name, subframe) in valid_single {
        let frame = FrameSpec::new(HeaderSpec::new(1, MONO), vec![subframe]).build();

        let info = decoder
            .decode_frame(&frame)
            .unwrap_or_else(|err| panic!("block_size=1 {name} failed: {err:?}"));

        assert_eq!(info.block_size, 1, "{name}");
        assert_eq!(decoder.left_plane()[0], sample as i32, "{name}");
    }

    // FIXED order 2 exceeds block_size == 1 and must fail as Corrupt.
    let too_long = FrameSpec::new(
        HeaderSpec::new(1, MONO),
        vec![Subframe::new(
            16,
            Prediction::Fixed {
                order: 2,
                warmup: vec![0, 0],
                residual: Residual::rice(Vec::new(), 0),
            },
        )],
    )
    .build();

    assert_eq!(decoder.decode_frame(&too_long), Err(FlacError::Corrupt));
}
