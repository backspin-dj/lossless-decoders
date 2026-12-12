// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Hand-built FLAC frames (RFC 9639): a bit writer, a header spec, and subframe specs for edge
//! cases encoders never emit. Values are written verbatim so specs can break any rule on purpose.

/// MSB-first bit writer.
#[derive(Default)]
pub(crate) struct BitWriter {
    bytes: Vec<u8>,
    bit_len: usize,
}

impl BitWriter {
    pub(crate) fn write(&mut self, value: u64, bits: u32) {
        for bit in (0..bits).rev() {
            self.push_bit((value >> bit) & 1 == 1);
        }
    }

    pub(crate) fn write_signed(&mut self, value: i64, bits: u32) {
        self.write(value as u64 & ((1_u64 << bits) - 1), bits);
    }

    /// `zeros` 0 bits then a 1.
    pub(crate) fn write_unary(&mut self, zeros: u32) {
        for _ in 0..zeros {
            self.push_bit(false);
        }
        self.push_bit(true);
    }

    pub(crate) fn write_bytes(&mut self, bytes: &[u8]) {
        for &byte in bytes {
            self.write(u64::from(byte), 8);
        }
    }

    /// Fills to the next byte boundary with `fill`'s bits (0 is the format's padding).
    pub(crate) fn pad_to_byte(&mut self, fill: bool) {
        while !self.bit_len.is_multiple_of(8) {
            self.push_bit(fill);
        }
    }

    pub(crate) fn into_bytes(self) -> Vec<u8> {
        assert!(
            self.bit_len.is_multiple_of(8),
            "a frame ends on a byte boundary"
        );
        self.bytes
    }

    fn push_bit(&mut self, bit: bool) {
        if self.bit_len.is_multiple_of(8) {
            self.bytes.push(0);
        }
        if bit {
            let last = self.bytes.last_mut().expect("a byte was pushed");
            *last |= 0x80 >> (self.bit_len % 8);
        }
        self.bit_len += 1;
    }
}

/// FLAC's CRC-8 (polynomial `0x07`).
pub(crate) fn crc8(bytes: &[u8]) -> u8 {
    bytes.iter().fold(0_u8, |crc, &byte| {
        (0..8).fold(crc ^ byte, |crc, _| {
            if crc & 0x80 != 0 {
                (crc << 1) ^ 0x07
            } else {
                crc << 1
            }
        })
    })
}

/// FLAC's CRC-16 (polynomial `0x8005`).
pub(crate) fn crc16(bytes: &[u8]) -> u16 {
    bytes.iter().fold(0_u16, |crc, &byte| {
        (0..8).fold(crc ^ (u16::from(byte) << 8), |crc, _| {
            if crc & 0x8000 != 0 {
                (crc << 1) ^ 0x8005
            } else {
                crc << 1
            }
        })
    })
}

/// The canonical UTF-8-style coding of a frame or sample number (1 to 7 bytes).
pub(crate) fn coded_number(value: u64) -> Vec<u8> {
    if value < 0x80 {
        return vec![value as u8];
    }
    let (count, lead): (u32, u8) = match value {
        0..0x800 => (2, 0xc0),
        0x800..0x1_0000 => (3, 0xe0),
        0x1_0000..0x20_0000 => (4, 0xf0),
        0x20_0000..0x400_0000 => (5, 0xf8),
        0x400_0000..0x8000_0000 => (6, 0xfc),
        _ => (7, 0xfe),
    };
    let mut bytes = vec![lead | (value >> (6 * (count - 1))) as u8];
    for i in (0..count - 1).rev() {
        bytes.push(0x80 | ((value >> (6 * i)) & 0x3f) as u8);
    }

    bytes
}

/// A 34-byte `STREAMINFO` body.
pub(crate) fn stream_info_bytes(
    min_block_size: u16,
    max_block_size: u16,
    sample_rate: u32,
    channels: u8,
    bits: u8,
    total_samples: u64,
) -> Vec<u8> {
    let mut writer = BitWriter::default();
    writer.write(u64::from(min_block_size), 16);
    writer.write(u64::from(max_block_size), 16);
    writer.write(0, 24);
    writer.write(0, 24);
    writer.write(u64::from(sample_rate), 20);
    writer.write(u64::from(channels - 1), 3);
    writer.write(u64::from(bits - 1), 5);
    writer.write(total_samples, 36);
    writer.write_bytes(&[0; 16]);

    writer.into_bytes()
}

/// A frame header, field by field. `bytes` codes it and appends its CRC-8.
#[derive(Clone, Debug)]
pub(crate) struct HeaderSpec {
    pub(crate) variable: bool,
    /// The frame number (fixed) or first sample number (variable).
    pub(crate) number: u64,
    pub(crate) block_size: u32,
    /// The block size code; `None` picks the canonical one for `block_size`.
    pub(crate) block_code: Option<u8>,
    pub(crate) rate_code: u8,
    pub(crate) rate_extra: Vec<u8>,
    pub(crate) channel_assignment: u8,
    pub(crate) size_code: u8,
    pub(crate) reserved_bit: bool,
    /// Coded number bytes to write in place of `number`'s canonical coding.
    pub(crate) coded_number: Option<Vec<u8>>,
    pub(crate) crc8_xor: u8,
}

impl HeaderSpec {
    pub(crate) fn new(block_size: u32, channel_assignment: u8) -> Self {
        Self {
            variable: false,
            number: 0,
            block_size,
            block_code: None,
            rate_code: 0,
            rate_extra: Vec::new(),
            channel_assignment,
            size_code: 0,
            reserved_bit: false,
            coded_number: None,
            crc8_xor: 0,
        }
    }

    pub(crate) fn bytes(&self) -> Vec<u8> {
        let block_code = self.block_code.unwrap_or(match self.block_size {
            192 => 1,
            576 => 2,
            1152 => 3,
            2304 => 4,
            4608 => 5,
            256 | 512 | 1024 | 2048 | 4096 | 8192 | 16_384 | 32_768 => {
                8 + (self.block_size / 256).trailing_zeros() as u8
            }
            1..=256 => 6,
            _ => 7,
        });
        let mut bytes = vec![
            0xff,
            0xf8 | u8::from(self.variable),
            block_code << 4 | self.rate_code,
            self.channel_assignment << 4 | self.size_code << 1 | u8::from(self.reserved_bit),
        ];
        bytes.extend(
            self.coded_number
                .clone()
                .unwrap_or_else(|| coded_number(self.number)),
        );
        match block_code {
            6 => bytes.push((self.block_size - 1) as u8),
            7 => bytes.extend(((self.block_size - 1) as u16).to_be_bytes()),
            _ => {}
        }
        bytes.extend(&self.rate_extra);
        bytes.push(crc8(&bytes) ^ self.crc8_xor);

        bytes
    }
}

/// One Rice partition, as values or as raw codes.
#[derive(Clone, Debug)]
pub(crate) enum Partition {
    Rice {
        parameter: u32,
        values: Vec<i64>,
    },
    Escape {
        raw_bits: u32,
        values: Vec<i64>,
    },
    /// `(quotient, remainder)` pairs written as they are, for folds no value makes.
    RiceCodes {
        parameter: u32,
        codes: Vec<(u32, u32)>,
    },
}

/// A partitioned Rice (4-bit parameters) or Rice2 (5-bit) residual.
#[derive(Clone, Debug)]
pub(crate) struct Residual {
    pub(crate) rice2: bool,
    pub(crate) partition_order: u32,
    pub(crate) partitions: Vec<Partition>,
}

impl Residual {
    /// One partition (order 0) of `values` with Rice parameter `parameter`.
    pub(crate) fn rice(values: Vec<i64>, parameter: u32) -> Self {
        Self {
            rice2: parameter >= 15,
            partition_order: 0,
            partitions: vec![Partition::Rice { parameter, values }],
        }
    }

    fn write(&self, writer: &mut BitWriter, method_override: Option<u32>) {
        let parameter_bits = if self.rice2 { 5 } else { 4 };
        let escape = if self.rice2 { 31 } else { 15 };
        let method = method_override.unwrap_or_else(|| u32::from(self.rice2));
        writer.write(u64::from(method), 2);
        writer.write(u64::from(self.partition_order), 4);
        for partition in &self.partitions {
            match partition {
                Partition::Rice { parameter, values } => {
                    writer.write(u64::from(*parameter), parameter_bits);
                    for &value in values {
                        let folded = if value >= 0 {
                            (value as u64) << 1
                        } else {
                            ((-value as u64) << 1) - 1
                        };
                        writer.write_unary((folded >> parameter) as u32);
                        writer.write(folded & ((1_u64 << parameter) - 1), *parameter);
                    }
                }
                Partition::Escape { raw_bits, values } => {
                    writer.write(escape, parameter_bits);
                    writer.write(u64::from(*raw_bits), 5);
                    for &value in values {
                        writer.write_signed(value, *raw_bits);
                    }
                }
                Partition::RiceCodes { parameter, codes } => {
                    writer.write(u64::from(*parameter), parameter_bits);
                    for &(quotient, remainder) in codes {
                        writer.write_unary(quotient);
                        writer.write(u64::from(remainder), *parameter);
                    }
                }
            }
        }
    }
}

/// A subframe's predictor and its coded values.
#[derive(Clone, Debug)]
pub(crate) enum Prediction {
    Constant(i64),
    Verbatim(Vec<i64>),
    Fixed {
        order: u32,
        warmup: Vec<i64>,
        residual: Residual,
    },
    Lpc {
        precision: u32,
        shift: i32,
        coefficients: Vec<i64>,
        warmup: Vec<i64>,
        residual: Residual,
    },
    /// A bare 6-bit type with nothing after it, for reserved types.
    RawType(u32),
}

/// One subframe: `bits` is the channel's coded depth (the stream's, plus 1 for a side channel).
#[derive(Clone, Debug)]
pub(crate) struct Subframe {
    pub(crate) bits: u32,
    pub(crate) zero_bit: bool,
    pub(crate) wasted_bits: u32,
    pub(crate) residual_method_override: Option<u32>,
    pub(crate) prediction: Prediction,
}

impl Subframe {
    pub(crate) fn new(bits: u32, prediction: Prediction) -> Self {
        Self {
            bits,
            zero_bit: false,
            wasted_bits: 0,
            residual_method_override: None,
            prediction,
        }
    }

    /// `samples` coded with a FIXED predictor of `order` and one Rice partition.
    pub(crate) fn fixed(bits: u32, samples: &[i64], order: u32, parameter: u32) -> Self {
        let residual = fixed_residual(samples, order);
        Self::new(
            bits,
            Prediction::Fixed {
                order,
                warmup: samples[..order as usize].to_vec(),
                residual: Residual::rice(residual, parameter),
            },
        )
    }

    /// `samples` coded with LPC `coefficients` (`precision` bits each) shifted by `shift`, and one
    /// Rice partition.
    pub(crate) fn lpc(
        bits: u32,
        samples: &[i64],
        coefficients: &[i64],
        precision: u32,
        shift: i32,
        parameter: u32,
    ) -> Self {
        let order = coefficients.len();
        let residual = (order..samples.len())
            .map(|i| samples[i] - lpc_prediction(&samples[..i], coefficients, shift))
            .collect();
        Self::new(
            bits,
            Prediction::Lpc {
                precision,
                shift,
                coefficients: coefficients.to_vec(),
                warmup: samples[..order].to_vec(),
                residual: Residual::rice(residual, parameter),
            },
        )
    }

    fn write(&self, writer: &mut BitWriter) {
        let coded_bits = self.bits - self.wasted_bits;
        let kind = match &self.prediction {
            Prediction::Constant(_) => 0,
            Prediction::Verbatim(_) => 1,
            Prediction::Fixed { order, .. } => 8 + order,
            Prediction::Lpc { coefficients, .. } => 31 + coefficients.len() as u32,
            Prediction::RawType(kind) => *kind,
        };
        writer.write(u64::from(self.zero_bit), 1);
        writer.write(u64::from(kind), 6);
        if self.wasted_bits == 0 {
            writer.write(0, 1);
        } else {
            writer.write(1, 1);
            writer.write_unary(self.wasted_bits - 1);
        }
        match &self.prediction {
            Prediction::Constant(value) => writer.write_signed(*value, coded_bits),
            Prediction::Verbatim(values) => {
                for &value in values {
                    writer.write_signed(value, coded_bits);
                }
            }
            Prediction::Fixed {
                warmup, residual, ..
            } => {
                for &value in warmup {
                    writer.write_signed(value, coded_bits);
                }
                residual.write(writer, self.residual_method_override);
            }
            Prediction::Lpc {
                precision,
                shift,
                coefficients,
                warmup,
                residual,
            } => {
                for &value in warmup {
                    writer.write_signed(value, coded_bits);
                }
                writer.write(u64::from(precision - 1), 4);
                writer.write_signed(i64::from(*shift), 5);
                for &coefficient in coefficients {
                    writer.write_signed(coefficient, *precision);
                }
                residual.write(writer, self.residual_method_override);
            }
            Prediction::RawType(_) => {}
        }
    }
}

/// A whole frame: header, subframes, padding and CRC-16.
#[derive(Clone, Debug)]
pub(crate) struct FrameSpec {
    pub(crate) header: HeaderSpec,
    pub(crate) subframes: Vec<Subframe>,
    /// Pads to the byte boundary with 1 bits instead of 0s.
    pub(crate) padding_ones: bool,
    pub(crate) crc16_xor: u16,
}

impl FrameSpec {
    pub(crate) fn new(header: HeaderSpec, subframes: Vec<Subframe>) -> Self {
        Self {
            header,
            subframes,
            padding_ones: false,
            crc16_xor: 0,
        }
    }

    pub(crate) fn build(&self) -> Vec<u8> {
        let mut writer = BitWriter::default();
        writer.write_bytes(&self.header.bytes());
        for subframe in &self.subframes {
            subframe.write(&mut writer);
        }
        writer.pad_to_byte(self.padding_ones);
        let mut bytes = writer.into_bytes();
        let crc = crc16(&bytes) ^ self.crc16_xor;
        bytes.extend(crc.to_be_bytes());

        bytes
    }
}

/// The FIXED predictor's residual for `samples[order..]`.
pub(crate) fn fixed_residual(samples: &[i64], order: u32) -> Vec<i64> {
    (order as usize..samples.len())
        .map(|i| samples[i] - fixed_prediction(&samples[..i], order))
        .collect()
}

/// The FIXED predictor of `order` from `history`'s last samples.
pub(crate) fn fixed_prediction(history: &[i64], order: u32) -> i64 {
    let s = |back: usize| history[history.len() - back];
    match order {
        0 => 0,
        1 => s(1),
        2 => 2 * s(1) - s(2),
        3 => 3 * s(1) - 3 * s(2) + s(3),
        4 => 4 * s(1) - 6 * s(2) + 4 * s(3) - s(4),
        _ => panic!("FIXED orders are 0 to 4"),
    }
}

/// The LPC prediction from `history`'s last samples: `sum(c[j] * s[i-1-j]) >> shift`, flooring.
fn lpc_prediction(history: &[i64], coefficients: &[i64], shift: i32) -> i64 {
    let sum: i64 = coefficients
        .iter()
        .enumerate()
        .map(|(j, &c)| c * history[history.len() - 1 - j])
        .sum();

    sum >> shift
}
