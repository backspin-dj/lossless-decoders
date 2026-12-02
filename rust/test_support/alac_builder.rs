// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Hand-built ALAC packets: an atom, element specs, and an adaptive Golomb encoder tracking the
//! history exactly as the decoder does, for edge cases encoders never emit (large packets, mode 15,
//! negative `mix_res`, filler and data elements, 9 to 30 taps, small `kb`).

use super::frame_builder::BitWriter;

/// Element tags.
const ID_SCE: u64 = 0;
const ID_CPE: u64 = 1;
const ID_DSE: u64 = 4;
const ID_FIL: u64 = 6;
const ID_END: u64 = 7;

/// A stream's `ALACSpecificConfig`.
#[derive(Clone, Copy, Debug)]
pub(crate) struct AlacParams {
    pub(crate) frame_length: u32,
    pub(crate) bit_depth: u8,
    pub(crate) channels: u8,
    pub(crate) sample_rate: u32,
    pub(crate) pb: u8,
    pub(crate) mb: u8,
    pub(crate) kb: u8,
    pub(crate) max_run: u16,
}

impl AlacParams {
    /// Apple's standard history parameters (`pb` 40, `mb` 10, `kb` 14, `max_run` 255).
    pub(crate) fn new(frame_length: u32, bit_depth: u8, channels: u8, sample_rate: u32) -> Self {
        Self {
            frame_length,
            bit_depth,
            channels,
            sample_rate,
            pb: 40,
            mb: 10,
            kb: 14,
            max_run: 255,
        }
    }

    /// The 24-byte `ALACSpecificConfig`, as a CAF's magic cookie holds it.
    pub(crate) fn config_bytes(&self) -> Vec<u8> {
        let mut bytes = Vec::with_capacity(24);
        bytes.extend_from_slice(&self.frame_length.to_be_bytes());
        bytes.push(0);
        bytes.push(self.bit_depth);
        bytes.push(self.pb);
        bytes.push(self.mb);
        bytes.push(self.kb);
        bytes.push(self.channels);
        bytes.extend_from_slice(&self.max_run.to_be_bytes());
        bytes.extend_from_slice(&0_u32.to_be_bytes());
        bytes.extend_from_slice(&0_u32.to_be_bytes());
        bytes.extend_from_slice(&self.sample_rate.to_be_bytes());
        bytes
    }

    /// The 36-byte `alac` atom, as an MP4 sample entry holds it.
    pub(crate) fn atom(&self) -> Vec<u8> {
        atom_from_config(&self.config_bytes())
    }
}

/// A 24-byte `ALACSpecificConfig` wrapped in its 36-byte `alac` atom.
pub(crate) fn atom_from_config(config: &[u8]) -> Vec<u8> {
    assert_eq!(config.len(), 24, "an ALACSpecificConfig is 24 bytes");
    let mut atom = Vec::with_capacity(36);
    atom.extend_from_slice(&36_u32.to_be_bytes());
    atom.extend_from_slice(b"alac");
    atom.extend_from_slice(&[0; 4]);
    atom.extend_from_slice(config);
    atom
}

/// One channel's coded predictor and its residuals.
#[derive(Clone, Debug)]
pub(crate) struct ChannelSpec {
    pub(crate) mode: u8,
    pub(crate) den_shift: u8,
    pub(crate) pb_factor: u8,
    pub(crate) coefs: Vec<i16>,
    pub(crate) residuals: Vec<i32>,
}

impl ChannelSpec {
    /// No prediction (`num_coefs` 0) at Apple's usual `pb_factor` of 4.
    pub(crate) fn plain(residuals: Vec<i32>) -> Self {
        Self {
            mode: 0,
            den_shift: 0,
            pb_factor: 4,
            coefs: Vec::new(),
            residuals,
        }
    }
}

/// The audio element's body.
#[derive(Clone, Debug)]
pub(crate) enum ElementBody {
    Compressed {
        mix_bits: u8,
        mix_res: i8,
        bytes_shifted: u8,
        /// Each sample's shifted-off low bits, a channel at a time: `shifted[i][ch]`.
        shifted: Vec<[u32; 2]>,
        channels: Vec<ChannelSpec>,
    },
    /// Each sample's verbatim values: `samples[i][ch]`.
    Verbatim {
        bytes_shifted: u8,
        samples: Vec<[i32; 2]>,
    },
}

/// An element before the audio.
#[derive(Clone, Debug)]
pub(crate) enum Prefix {
    Fill(Vec<u8>),
    Data { align: bool, bytes: Vec<u8> },
}

/// One packet.
#[derive(Clone, Debug)]
pub(crate) struct PacketSpec {
    pub(crate) prefix: Vec<Prefix>,
    /// The audio element's tag: SCE for mono, CPE for stereo, unless a case breaks it.
    pub(crate) tag: u8,
    pub(crate) unused: u16,
    /// `Some(n)` writes `has_size` and `n`.
    pub(crate) num_samples: Option<u32>,
    pub(crate) body: ElementBody,
}

impl PacketSpec {
    /// A packet of `channels` compressed channels, unmixed and unshifted.
    pub(crate) fn compressed(params: &AlacParams, channels: Vec<ChannelSpec>) -> Self {
        let samples = channels[0].residuals.len();
        Self {
            prefix: Vec::new(),
            tag: audio_tag(params.channels),
            unused: 0,
            num_samples: partial_size(params, samples),
            body: ElementBody::Compressed {
                mix_bits: 0,
                mix_res: 0,
                bytes_shifted: 0,
                shifted: Vec::new(),
                channels,
            },
        }
    }

    /// The packet's bytes: its prefix elements, its audio element, `ID_END` and padding to a byte.
    pub(crate) fn build(&self, params: &AlacParams) -> Vec<u8> {
        let mut writer = BitWriter::default();
        for prefix in &self.prefix {
            write_prefix(&mut writer, prefix);
        }
        let (bytes_shifted, escape) = match &self.body {
            ElementBody::Compressed { bytes_shifted, .. } => (*bytes_shifted, 0),
            ElementBody::Verbatim { bytes_shifted, .. } => (*bytes_shifted, 1),
        };
        writer.write(u64::from(self.tag), 3);
        writer.write(0, 4);
        writer.write(u64::from(self.unused), 12);
        writer.write(u64::from(self.num_samples.is_some()), 1);
        writer.write(u64::from(bytes_shifted), 2);
        writer.write(escape, 1);
        if let Some(num_samples) = self.num_samples {
            writer.write(u64::from(num_samples), 32);
        }

        match &self.body {
            ElementBody::Compressed {
                mix_bits,
                mix_res,
                bytes_shifted,
                shifted,
                channels,
            } => {
                let stereo_extra = u32::from(u64::from(self.tag) == ID_CPE);
                let chan_bits =
                    u32::from(params.bit_depth) - u32::from(*bytes_shifted) * 8 + stereo_extra;
                writer.write(u64::from(*mix_bits), 8);
                writer.write(u64::from(*mix_res as u8), 8);
                for channel in channels {
                    writer.write(u64::from(channel.mode), 4);
                    writer.write(u64::from(channel.den_shift), 4);
                    writer.write(u64::from(channel.pb_factor), 3);
                    writer.write(channel.coefs.len() as u64, 5);
                    for &coef in &channel.coefs {
                        writer.write(u64::from(coef as u16), 16);
                    }
                }
                for low in shifted {
                    for &value in low.iter().take(channels.len()) {
                        writer.write(u64::from(value), u32::from(*bytes_shifted) * 8);
                    }
                }
                for channel in channels {
                    encode_residuals(
                        &mut writer,
                        params,
                        channel.pb_factor,
                        chan_bits,
                        &channel.residuals,
                    );
                }
            }
            ElementBody::Verbatim { samples, .. } => {
                for sample in samples {
                    for &value in sample.iter().take(usize::from(params.channels)) {
                        writer.write_signed(i64::from(value), u32::from(params.bit_depth));
                    }
                }
            }
        }

        writer.write(ID_END, 3);
        writer.pad_to_byte(false);
        writer.into_bytes()
    }
}

/// The audio element's tag for `channels`: a single channel, or a channel pair.
pub(crate) fn audio_tag(channels: u8) -> u8 {
    if channels == 2 {
        ID_CPE as u8
    } else {
        ID_SCE as u8
    }
}

/// `Some(samples)` for a packet shorter than the stream's frame length, which must say its size.
fn partial_size(params: &AlacParams, samples: usize) -> Option<u32> {
    let samples = u32::try_from(samples).expect("a packet's samples fit u32");
    (samples != params.frame_length).then_some(samples)
}

fn write_prefix(writer: &mut BitWriter, prefix: &Prefix) {
    match prefix {
        Prefix::Fill(bytes) => {
            writer.write(ID_FIL, 3);
            if bytes.len() < 15 {
                writer.write(bytes.len() as u64, 4);
            } else {
                writer.write(15, 4);
                writer.write(bytes.len() as u64 - 14, 8);
            }
            writer.write_bytes(bytes);
        }
        Prefix::Data { align, bytes } => {
            writer.write(ID_DSE, 3);
            writer.write(0, 4);
            writer.write(u64::from(*align), 1);
            if bytes.len() < 255 {
                writer.write(bytes.len() as u64, 8);
            } else {
                writer.write(255, 8);
                writer.write(bytes.len() as u64 - 255, 8);
            }
            if *align {
                writer.pad_to_byte(false);
            }
            writer.write_bytes(bytes);
        }
    }
}

/// The decoder's sign fold, reversed: `+v` is `2v` and `-v` is `2v - 1`.
fn fold(residual: i32) -> u32 {
    if residual >= 0 {
        residual as u32 * 2
    } else {
        (residual.unsigned_abs() * 2) - 1
    }
}

fn write_ones(writer: &mut BitWriter, count: u32) {
    for _ in 0..count {
        writer.write(1, 1);
    }
}

/// One value's code: a unary quotient of at most 8 and a truncated binary remainder, or 9 ones and
/// the value raw.
fn write_value(writer: &mut BitWriter, value: u32, k: u32, divisor: u32, raw_bits: u32) {
    let quotient = if k == 1 { value } else { value / divisor };
    if quotient >= 9 {
        write_ones(writer, 9);
        writer.write(u64::from(value), raw_bits);
        return;
    }
    write_ones(writer, quotient);
    writer.write(0, 1);
    if k == 1 {
        return;
    }
    let remainder = value % divisor;
    if remainder == 0 {
        writer.write(0, k - 1);
    } else {
        writer.write(u64::from(remainder + 1), k);
    }
}

/// Codes `residuals` with the adaptive Golomb history the decoder keeps, zero runs included.
fn encode_residuals(
    writer: &mut BitWriter,
    params: &AlacParams,
    pb_factor: u8,
    chan_bits: u32,
    residuals: &[i32],
) {
    let pb = (u32::from(params.pb) * u32::from(pb_factor)) >> 2;
    let kb = u32::from(params.kb);
    let wb = (1_u32 << kb) - 1;
    let mut mb = u32::from(params.mb);
    let mut zmode = 0_u32;
    let mut c = 0;

    while c < residuals.len() {
        let folded = fold(residuals[c]);
        let value = folded
            .checked_sub(zmode)
            .expect("a value after a zero run shorter than 65,535 isn't 0");
        let k = (31 - ((mb >> 9) + 3).leading_zeros()).min(kb);
        write_value(writer, value, k, (1 << k) - 1, chan_bits);
        mb = pb
            .wrapping_mul(folded)
            .wrapping_add(mb)
            .wrapping_sub(pb.wrapping_mul(mb) >> 9);
        if value > 0xffff {
            mb = 0xffff;
        }
        zmode = 0;
        c += 1;

        if mb < 128 && c < residuals.len() {
            let run = residuals[c..]
                .iter()
                .take(65_535)
                .take_while(|&&residual| residual == 0)
                .count() as u32;
            let k = mb.leading_zeros() - 24 + ((mb + 16) >> 6);
            write_value(writer, run, k, ((1 << k) - 1) & wb, 16);
            c += run as usize;
            zmode = u32::from(run < 65_535);
            mb = 0;
        }
    }
}

/// How `encode_packet` codes a packet's PCM.
#[derive(Clone, Debug)]
pub(crate) struct EncodeOptions {
    pub(crate) mix_bits: u8,
    /// Any value of magnitude at most `2^mix_bits / 2`, negative too; 0 codes left and right
    /// unmixed.
    pub(crate) mix_res: i8,
    pub(crate) bytes_shifted: u8,
    /// 0, or 15 for a first-order pass before the adaptive one.
    pub(crate) mode: u8,
    pub(crate) den_shift: u8,
    pub(crate) pb_factor: u8,
    /// The adaptive predictor's starting coefficients: 0 to 30 of them, or 31 for the first-order
    /// pass alone.
    pub(crate) coefs: Vec<i16>,
}

impl EncodeOptions {
    /// Apple's usual shape: 4 taps, `den_shift` 9, unmixed and unshifted.
    pub(crate) fn new() -> Self {
        Self {
            mix_bits: 0,
            mix_res: 0,
            bytes_shifted: 0,
            mode: 0,
            den_shift: 9,
            pb_factor: 4,
            coefs: vec![900, -500, 200, -80],
        }
    }

    /// `order` starting coefficients, a decaying predictor (`order` 31 is the first-order pass's
    /// 31 ignored ones).
    pub(crate) fn with_order(mut self, order: usize) -> Self {
        self.coefs = (0..order)
            .map(|tap| (700_i32 >> tap.min(12)) as i16 * if tap % 2 == 0 { 1 } else { -1 })
            .collect();
        self
    }
}

/// Codes `frames` (each `[left, right]`, or `[mono, _]`) as one compressed packet with `options`.
pub(crate) fn encode_packet(
    params: &AlacParams,
    frames: &[[i32; 2]],
    options: &EncodeOptions,
) -> PacketSpec {
    let channels = usize::from(params.channels);
    let shift = u32::from(options.bytes_shifted) * 8;
    let chan_bits = u32::from(params.bit_depth) - shift + u32::from(params.channels == 2);
    let low_mask = (1_i32 << shift) - 1;
    let shifted = frames
        .iter()
        .map(|frame| [(frame[0] & low_mask) as u32, (frame[1] & low_mask) as u32])
        .collect();
    let high: Vec<[i32; 2]> = frames
        .iter()
        .map(|frame| [frame[0] >> shift, frame[1] >> shift])
        .collect();
    let planes: Vec<Vec<i32>> = if channels == 1 {
        vec![high.iter().map(|frame| frame[0]).collect()]
    } else if options.mix_res == 0 {
        vec![
            high.iter().map(|frame| frame[0]).collect(),
            high.iter().map(|frame| frame[1]).collect(),
        ]
    } else {
        let mix_res = i64::from(options.mix_res);
        let weight = (1_i64 << options.mix_bits) - mix_res;
        vec![
            high.iter()
                .map(|frame| {
                    ((mix_res * i64::from(frame[0]) + weight * i64::from(frame[1]))
                        >> options.mix_bits) as i32
                })
                .collect(),
            high.iter().map(|frame| frame[0] - frame[1]).collect(),
        ]
    };
    let channel_specs = planes
        .iter()
        .map(|plane| {
            let mut residuals = if options.coefs.len() == 31 {
                difference(plane, chan_bits)
            } else {
                adaptive_residuals(
                    plane,
                    &options.coefs,
                    u32::from(options.den_shift),
                    chan_bits,
                )
            };
            if options.mode == 15 {
                residuals = difference(&residuals, chan_bits);
            }
            ChannelSpec {
                mode: options.mode,
                den_shift: options.den_shift,
                pb_factor: options.pb_factor,
                coefs: options.coefs.clone(),
                residuals,
            }
        })
        .collect();

    PacketSpec {
        prefix: Vec::new(),
        tag: audio_tag(params.channels),
        unused: 0,
        num_samples: partial_size(params, frames.len()),
        body: ElementBody::Compressed {
            mix_bits: options.mix_bits,
            mix_res: options.mix_res,
            bytes_shifted: options.bytes_shifted,
            shifted: if shift == 0 { Vec::new() } else { shifted },
            channels: channel_specs,
        },
    }
}

/// `value` wrapped to `bits` two's complement bits.
pub(crate) fn wrap(value: i64, bits: u32) -> i32 {
    ((value << (64 - bits)) >> (64 - bits)) as i32
}

/// The first-order pass reversed: each sample less the one before, wrapped; the first as it is.
fn difference(samples: &[i32], chan_bits: u32) -> Vec<i32> {
    (0..samples.len())
        .map(|i| {
            if i == 0 {
                samples[0]
            } else {
                wrap(i64::from(samples[i]) - i64::from(samples[i - 1]), chan_bits)
            }
        })
        .collect()
}

/// The adaptive predictor reversed: each residual is the sample less the prediction the decoder
/// will make, and the coefficients adapt on it exactly as the decoder's do.
fn adaptive_residuals(samples: &[i32], start: &[i16], den_shift: u32, chan_bits: u32) -> Vec<i32> {
    let order = start.len();
    let mut coefs = start.to_vec();
    let mut residuals = difference(samples, chan_bits);
    if order == 0 {
        residuals.copy_from_slice(samples);
        return residuals;
    }

    for i in order + 1..samples.len() {
        let top = samples[i - order - 1];
        let sum = (0..order).fold(1_u32 << (den_shift - 1), |sum, j| {
            sum.wrapping_add(
                (i32::from(coefs[j]) as u32)
                    .wrapping_mul(samples[i - 1 - j].wrapping_sub(top) as u32),
            )
        });
        let prediction = top.wrapping_add((sum as i32) >> den_shift);
        let residual = wrap(i64::from(samples[i]) - i64::from(prediction), chan_bits);
        residuals[i] = residual;

        let toward = residual.signum();
        let mut error = residual;
        for j in (0..order).rev() {
            if toward == 0 {
                break;
            }
            let difference = top.wrapping_sub(samples[i - 1 - j]);
            let step = difference.signum() * toward;
            coefs[j] = coefs[j].wrapping_sub(step as i16);
            error = error.wrapping_sub(
                ((order - j) as i32).wrapping_mul(difference.wrapping_mul(step) >> den_shift),
            );
            if (toward > 0 && error <= 0) || (toward < 0 && error >= 0) {
                break;
            }
        }
    }

    residuals
}
