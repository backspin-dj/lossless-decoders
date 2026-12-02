// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Deterministic interleaved PCM test signals and reference digest helpers.

use core::f64::consts::PI;

/// Interleaved signed PCM at `bits`, `channels` samples a frame.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Pcm {
    pub(crate) sample_rate: u32,
    pub(crate) channels: u8,
    pub(crate) bits: u8,
    pub(crate) samples: Vec<i32>,
}

/// Parameters for generating cross-platform integer-only test PCM matching the embedded fixtures.
#[derive(Clone, Copy, Debug)]
pub(crate) struct WaveSpec {
    pub(crate) sample_rate: u32,
    pub(crate) channels: u8,
    pub(crate) bits: u8,
    pub(crate) frames: usize,
    pub(crate) seed: u32,
    pub(crate) silent_all: bool,
    pub(crate) silence_slice: bool,
    pub(crate) dither_bits: u32,
    pub(crate) wasted_bits: u32,
}

fn triangle_wave(n: i64, period: i64) -> i64 {
    let m = n % (4 * period);
    if m < period {
        m
    } else if m < 3 * period {
        2 * period - m
    } else {
        m - 4 * period
    }
}

impl Pcm {
    /// Cross-platform integer-only waveform (no floating-point `libm` calls), matching the
    /// embedded real-encoder test vectors bit-for-bit on every architecture.
    pub(crate) fn integer_wave(spec: WaveSpec) -> Self {
        let mut rng = XorShift32::new(spec.seed);
        if spec.silent_all {
            return Self::silence(spec.sample_rate, spec.channels, spec.bits, spec.frames);
        }

        let mut samples = Vec::with_capacity(spec.frames * usize::from(spec.channels));
        let sil_start = spec.frames / 3;
        let sil_end = if spec.silence_slice {
            sil_start + spec.frames / 3
        } else {
            sil_start
        };
        let half = 1_i64 << (spec.bits - 1);
        let max_v = half - 1;
        let min_v = -half;
        let mask = if spec.wasted_bits > 0 {
            !((1_i64 << spec.wasted_bits) - 1)
        } else {
            -1_i64
        };

        for frame in 0..spec.frames {
            let in_sil = (sil_start..sil_end).contains(&frame);
            for ch in 0..i64::from(spec.channels) {
                if in_sil {
                    samples.push(0);
                    continue;
                }
                let f = frame as i64;
                let t1 = triangle_wave(f + ch * 11, 29 + ch * 7);
                let t2 = triangle_wave(f * 3 + ch * 5, 17 + ch * 4);
                let sign_t1 = if t1 >= 0 { 1 } else { -1 };
                let wave = t1 * 18 + t2 * 11 + (t1 * t1 * sign_t1).div_euclid(4);
                let scaled = (wave * (half / 4)).div_euclid(384);
                let dither = if spec.dither_bits > 0 {
                    i64::from(rng.next_signed(spec.dither_bits))
                } else {
                    0
                };
                let mut val = (scaled + dither).clamp(min_v, max_v);
                if spec.wasted_bits > 0 {
                    val &= mask;
                }
                samples.push(val as i32);
            }
        }

        Self {
            sample_rate: spec.sample_rate,
            channels: spec.channels,
            bits: spec.bits,
            samples,
        }
    }

    /// Two swept tones per channel over low-level noise, with a stretch of digital silence a third
    /// of the way in (so encoders emit CONSTANT subframes), at about half full scale.
    pub(crate) fn music(
        sample_rate: u32,
        channels: u8,
        bits: u8,
        frames: usize,
        seed: u32,
    ) -> Self {
        let full_scale = f64::from(1_u32 << (bits - 1));
        let silence = frames / 3..(frames / 3 + 4_700).min(frames);
        let mut noise = XorShift32::new(seed);
        let mut samples = Vec::with_capacity(frames * usize::from(channels));

        for frame in 0..frames {
            let t = frame as f64 / f64::from(sample_rate);
            for channel in 0..channels {
                if silence.contains(&frame) {
                    samples.push(0);
                    continue;
                }
                let base = 180.0 + 70.0 * f64::from(channel);
                let tone = 0.45 * (2.0 * PI * (base + 300.0 * t) * t).sin()
                    + 0.18 * (2.0 * PI * (1_730.0 + 410.0 * f64::from(channel)) * t).sin();
                let dither = f64::from(noise.next_signed(9)) / 512.0 * 0.01;
                samples.push(((tone + dither) * full_scale * 0.95) as i32);
            }
        }

        Self {
            sample_rate,
            channels,
            bits,
            samples,
        }
    }

    /// Full-scale white noise, every sample independent.
    pub(crate) fn noise(
        sample_rate: u32,
        channels: u8,
        bits: u8,
        frames: usize,
        seed: u32,
    ) -> Self {
        let mut noise = XorShift32::new(seed);
        let samples = (0..frames * usize::from(channels))
            .map(|_| noise.next_signed(u32::from(bits)))
            .collect();

        Self {
            sample_rate,
            channels,
            bits,
            samples,
        }
    }

    /// Digital silence.
    pub(crate) fn silence(sample_rate: u32, channels: u8, bits: u8, frames: usize) -> Self {
        Self {
            sample_rate,
            channels,
            bits,
            samples: vec![0; frames * usize::from(channels)],
        }
    }

    pub(crate) fn frames(&self) -> usize {
        self.samples.len() / usize::from(self.channels)
    }

    /// Interleaved frames as `[left, right]` (`[mono, 0]` for a mono stream).
    pub(crate) fn stereo_frames(&self) -> Vec<[i32; 2]> {
        let channels = usize::from(self.channels);

        self.samples
            .chunks_exact(channels)
            .map(|frame| [frame[0], if channels == 2 { frame[1] } else { 0 }])
            .collect()
    }

    /// Overwrites a run of frames near the middle with alternating full-scale extremes: left at
    /// the most negative value and right at the most positive, then the reverse.
    pub(crate) fn with_full_scale_extremes(mut self) -> Self {
        let min = -(1_i32 << (self.bits - 1));
        let max = (1_i32 << (self.bits - 1)) - 1;
        let start = self.frames() / 2;
        let channels = usize::from(self.channels);

        for frame in start..(start + 300).min(self.frames()) {
            let (first, second) = if frame % 2 == 0 {
                (min, max)
            } else {
                (max, min)
            };
            self.samples[frame * channels] = first;
            if channels == 2 {
                self.samples[frame * channels + 1] = second;
            }
        }

        self
    }

    /// Clears the low `wasted` bits of every sample.
    pub(crate) fn with_wasted_bits(mut self, wasted: u32) -> Self {
        let mask = !((1_i32 << wasted) - 1);
        for sample in &mut self.samples {
            *sample &= mask;
        }

        self
    }

    /// The samples as raw little-endian bytes (`u8`, `s16le`, or `s24le`).
    pub(crate) fn to_le_bytes(&self) -> Vec<u8> {
        if self.bits == 8 {
            return self
                .samples
                .iter()
                .map(|&sample| (sample + 128) as u8)
                .collect();
        }
        let width = if self.bits == 16 { 2 } else { 3 };
        self.samples
            .iter()
            .flat_map(|sample| sample.to_le_bytes().into_iter().take(width))
            .collect()
    }
}

/// 64-bit FNV-1a digest over little-endian `i32` samples.
pub(crate) fn fnv1a_i32(samples: &[i32]) -> u64 {
    let mut hash = 0xcbf2_9ce4_8422_2325_u64;
    for &sample in samples {
        for byte in sample.to_le_bytes() {
            hash ^= u64::from(byte);
            hash = hash.wrapping_mul(0x0100_0000_01b3);
        }
    }
    hash
}

/// Marsaglia's xorshift32, for repeatable noise and mutations.
pub(crate) struct XorShift32 {
    state: u32,
}

impl XorShift32 {
    pub(crate) fn new(seed: u32) -> Self {
        Self { state: seed.max(1) }
    }

    pub(crate) fn next_u32(&mut self) -> u32 {
        let mut x = self.state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        self.state = x;
        x
    }

    /// A value in `[-2^(bits-1), 2^(bits-1))`.
    pub(crate) fn next_signed(&mut self, bits: u32) -> i32 {
        let raw = self.next_u32() >> (32 - bits);
        raw as i32 - (1 << (bits - 1))
    }
}
