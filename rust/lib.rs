// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Safe `#![no_std]` Rust bindings for the clean-room, zero-heap, zero-global C11 FLAC (RFC 9639)
//! and Apple Lossless (ALAC) decoders (`include/lossless_flac.h`, `include/lossless_alac.h`).
//!
//! Both decoders support mono and stereo streams without container demuxing, performing all
//! entropy decoding, prediction, and stereo decorrelation into caller-owned `i32` sample planes.
//!
//! With default features (`alloc`), `FlacDecoder` and `AlacDecoder` own heap-allocated sample
//! planes for convenience. Disable default features (`default-features = false`) for strict
//! zero-allocation `#![no_std]` usage via [`FlacStreamInfo::decode_frame_into`],
//! [`FlacStreamInfo::confirm_frame_with`], [`FlacStreamInfo::find_next_confirmed_frame_with`], and
//! [`AlacConfig::decode_packet_into`].
//!
//! # Supported formats
//!
//! - **FLAC (RFC 9639):** 1 to 655,350 Hz, 1 or 2 channels, 4 to 24 bits per sample, block sizes
//!   from 16 to [`FLAC_MAX_BLOCK_SIZE`] (65,535), all four channel assignments, CONSTANT / VERBATIM
//!   / FIXED (orders 0-4) / LPC (orders 1-32) subframes, wasted bits, Rice / Rice2 / escaped
//!   residuals, CRC-8 / CRC-16 verification, and bounded recovery scanning.
//! - **ALAC:** 8,000 to 384,000 Hz, 1 or 2 channels, 16 or 24 bits per sample, packet lengths from
//!   1 to [`ALAC_MAX_FRAME_LENGTH`] (65,535), adaptive Golomb residuals with zero-runs, 0-30 tap
//!   adaptive prediction, mode 15 dual-pass prediction, verbatim packets, 24-bit shifted low bytes,
//!   and stereo unmixing.
//!
//! # Example (zero-allocation decoding)
//!
//! ```
//! use backspin_lossless_decoders::{FlacError, FlacPlanes, FlacStreamInfo};
//!
//! fn decode_mono_constant() -> Result<(), FlacError> {
//!     let stream_info_bytes = [
//!         0x00, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0xc4,
//!         0x40, 0xf0, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
//!         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
//!     ];
//!     let frame_bytes = [
//!         0xff, 0xf8, 0x69, 0x08, 0x00, 0x0f, 0x30, 0x00, 0x12, 0x34, 0xaa, 0x3b,
//!     ];
//!
//!     let info = FlacStreamInfo::parse(&stream_info_bytes)?;
//!     let mut left = [0_i32; 16];
//!
//!     let frame = info.decode_frame_into(
//!         &frame_bytes,
//!         FlacPlanes {
//!             left: &mut left,
//!             right: None,
//!         },
//!     )?;
//!
//!     assert_eq!(frame.block_size, 16);
//!     assert_eq!(frame.bytes_consumed, frame_bytes.len());
//!     assert_eq!(left, [0x1234; 16]);
//!
//!     Ok(())
//! }
//!
//! assert_eq!(decode_mono_constant(), Ok(()));
//! ```

#![no_std]
#![deny(missing_docs)]
#![expect(
    unsafe_code,
    reason = "Safe wrappers delegating validated buffers to the C11 FLAC and ALAC decoder entry points"
)]

#[cfg(feature = "alloc")]
extern crate alloc;

#[cfg(feature = "alloc")]
use alloc::{boxed::Box, vec};
use core::fmt;

mod ffi;

/// A length or offset as the C API's `uint32_t`, saturating at `u32::MAX`.
///
/// The C decoders clamp or refuse anything longer than their own caps (512 KiB FLAC reads, 512 KiB
/// ALAC packets, 40-byte ALAC atoms), so a saturated value reaches the same outcome as the true
/// one and no length can make a wrapper panic.
fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
}

/// Largest FLAC block size, in samples per channel, accepted by default (65,535).
pub const FLAC_MAX_BLOCK_SIZE: usize = ffi::FLAC_MAX_BLOCK_SIZE;

/// Maximum bytes read by a single FLAC frame decode or confirmed-frame scan window (512 KiB).
pub const FLAC_MAX_FRAME_BYTES: usize = ffi::FLAC_MAX_FRAME_BYTES;

/// Why a FLAC parse, decode, or scan failed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FlacError {
    /// The input ends before the header, frame, or CRC-16 footer completes.
    NeedData,
    /// Missing frame sync, reserved bit/code set, or malformed UTF-8-style coded number.
    InvalidSync,
    /// Frame header CRC-8 mismatch.
    Crc8Mismatch,
    /// Frame footer CRC-16 mismatch.
    Crc16Mismatch,
    /// A field outside the decoder's supported profile or disagreeing with `STREAMINFO`.
    Unsupported,
    /// The frame body violates the FLAC bitstream format or a sample exceeds its bit depth.
    Corrupt,
    /// The confirmation budget has been exhausted.
    BudgetSpent,
    /// The frame's block size exceeds the caller-provided plane capacity; no samples were written.
    BufferTooSmall,
}

impl fmt::Display for FlacError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let message = match self {
            Self::NeedData => "more FLAC input data needed",
            Self::InvalidSync => "invalid FLAC frame sync or reserved field",
            Self::Crc8Mismatch => "FLAC frame header CRC-8 mismatch",
            Self::Crc16Mismatch => "FLAC frame footer CRC-16 mismatch",
            Self::Unsupported => "unsupported FLAC stream or frame feature",
            Self::Corrupt => "corrupt FLAC frame body",
            Self::BudgetSpent => "FLAC frame confirmation budget exhausted",
            Self::BufferTooSmall => "output plane capacity smaller than FLAC block size",
        };

        f.write_str(message)
    }
}

impl core::error::Error for FlacError {}

impl FlacError {
    /// Converts a non-OK `enum lossless_flac_status`.
    fn from_status(status: u32) -> Self {
        match status {
            ffi::FLAC_STATUS_NEED_DATA => Self::NeedData,
            ffi::FLAC_STATUS_INVALID_SYNC => Self::InvalidSync,
            ffi::FLAC_STATUS_CRC8_MISMATCH => Self::Crc8Mismatch,
            ffi::FLAC_STATUS_CRC16_MISMATCH => Self::Crc16Mismatch,
            ffi::FLAC_STATUS_UNSUPPORTED => Self::Unsupported,
            ffi::FLAC_STATUS_CORRUPT => Self::Corrupt,
            ffi::FLAC_STATUS_BUDGET_SPENT => Self::BudgetSpent,
            ffi::FLAC_STATUS_BUFFER_TOO_SMALL => Self::BufferTooSmall,
            _ => panic!("lossless_flac status {status} is not a failure"),
        }
    }

    /// `Ok(())` for `LOSSLESS_FLAC_OK`, else the failure.
    fn check(status: u32) -> Result<(), Self> {
        if status == ffi::FLAC_STATUS_OK {
            return Ok(());
        }

        Err(Self::from_status(status))
    }
}

/// How a FLAC stream numbers its frames.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BlockingStrategy {
    /// Frames carry a frame number; a frame starts at `frame_number * min_block_size`.
    Fixed,
    /// Frames carry their first sample's number directly.
    Variable,
}

impl BlockingStrategy {
    fn from_raw(raw: u8) -> Self {
        if raw == 0 {
            Self::Fixed
        } else {
            Self::Variable
        }
    }

    /// The C `blocking_strategy` argument: `None` accepts either strategy.
    fn option_to_raw(strategy: Option<Self>) -> u32 {
        match strategy {
            Some(Self::Fixed) => 0,
            Some(Self::Variable) => 1,
            None => u32::from(ffi::LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY),
        }
    }
}

/// Bounded resource budget for FLAC candidate frame confirmation.
///
/// Tracks remaining bytes to read and candidate frames to attempt across calls to
/// [`FlacStreamInfo::find_next_confirmed_frame_with`], [`FlacStreamInfo::confirm_frame_with`],
/// and (when the `alloc` feature is enabled) `FlacDecoder::find_next_confirmed_frame`, preventing
/// pathological runs of false sync headers from causing unbounded work.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FlacBudget {
    raw: ffi::LosslessFlacBudget,
}

impl FlacBudget {
    /// A fresh default budget (512 KiB and 32 candidate attempts).
    pub fn new() -> Self {
        Self {
            raw: ffi::LosslessFlacBudget {
                bytes: ffi::FLAC_CONFIRM_BUDGET_BYTES,
                attempts: ffi::FLAC_CONFIRM_BUDGET_ATTEMPTS,
            },
        }
    }

    /// A budget of `bytes` bytes and the default 32 candidate attempts.
    pub fn with_bytes(bytes: u32) -> Self {
        Self {
            raw: ffi::LosslessFlacBudget {
                bytes,
                attempts: ffi::FLAC_CONFIRM_BUDGET_ATTEMPTS,
            },
        }
    }

    /// A budget with explicit byte and candidate-attempt limits.
    pub fn with_limits(bytes: u32, attempts: u32) -> Self {
        Self {
            raw: ffi::LosslessFlacBudget { bytes, attempts },
        }
    }

    /// Remaining byte budget.
    pub fn bytes(&self) -> u32 {
        self.raw.bytes
    }

    /// Remaining candidate attempt budget.
    pub fn attempts(&self) -> u32 {
        self.raw.attempts
    }
}

impl Default for FlacBudget {
    fn default() -> Self {
        Self::new()
    }
}

/// Caller-owned sample planes a FLAC frame decodes into.
pub struct FlacPlanes<'buf> {
    /// Left (or mono) channel output buffer.
    pub left: &'buf mut [i32],
    /// Right channel output buffer (`None` allowed for mono streams).
    pub right: Option<&'buf mut [i32]>,
}

impl FlacPlanes<'_> {
    /// Shortest provided plane length, saturated to `u32`.
    fn capacity(&self) -> u32 {
        let shortest = match &self.right {
            Some(right) => self.left.len().min(right.len()),
            None => self.left.len(),
        };

        saturating_u32(shortest)
    }
}

/// A validated FLAC `STREAMINFO` metadata block.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FlacStreamInfo {
    raw: ffi::LosslessFlacStreamInfo,
}

impl FlacStreamInfo {
    /// Parses a 34-byte `STREAMINFO` metadata body (RFC 9639 section 8.2).
    pub fn parse(bytes: &[u8]) -> Result<Self, FlacError> {
        let mut raw = ffi::LosslessFlacStreamInfo::default();
        let len = saturating_u32(bytes.len());

        // SAFETY: `bytes` is valid for `len` bytes and `raw` is a valid out record.
        let status =
            unsafe { ffi::lossless_flac_parse_stream_info(bytes.as_ptr(), len, &raw mut raw) };

        FlacError::check(status)?;

        Ok(Self { raw })
    }

    /// Total interchannel samples in the stream (`0` if unspecified).
    pub fn total_samples(&self) -> u64 {
        self.raw.total_samples
    }

    /// Sample rate in Hz (`1..=655_350`).
    pub fn sample_rate(&self) -> u32 {
        self.raw.sample_rate
    }

    /// Minimum block size in samples (`16..=max_block_size`).
    pub fn min_block_size(&self) -> u16 {
        self.raw.min_block_size
    }

    /// Maximum block size in samples (`min_block_size..=FLAC_MAX_BLOCK_SIZE`).
    pub fn max_block_size(&self) -> u16 {
        self.raw.max_block_size
    }

    /// Channel count (`1` or `2`).
    pub fn channels(&self) -> u8 {
        self.raw.channels
    }

    /// Sample bit depth (`4..=24`).
    pub fn bits_per_sample(&self) -> u8 {
        self.raw.bits_per_sample
    }

    /// Parses and CRC-8-verifies the frame header at the start of `bytes`.
    pub fn parse_frame_header(&self, bytes: &[u8]) -> Result<FlacFrameHeader, FlacError> {
        let mut raw = ffi::LosslessFlacFrameHeader::default();
        let len = saturating_u32(bytes.len());

        // SAFETY: `self.raw` and `raw` are valid records and `bytes` is valid for `len` bytes.
        let status = unsafe {
            ffi::lossless_flac_parse_frame_header(
                &raw const self.raw,
                bytes.as_ptr(),
                len,
                &raw mut raw,
            )
        };

        FlacError::check(status)?;

        Ok(FlacFrameHeader::from_raw(raw))
    }

    /// Decodes one FLAC frame directly into caller-owned planes without heap allocation.
    ///
    /// Returns [`FlacError::BufferTooSmall`] without modifying the planes if the frame's block
    /// size exceeds the shortest provided plane's length.
    pub fn decode_frame_into(
        &self,
        bytes: &[u8],
        planes: FlacPlanes<'_>,
    ) -> Result<FlacFrameInfo, FlacError> {
        let mut raw = ffi::LosslessFlacFrameInfo::default();
        let len = saturating_u32(bytes.len());
        let capacity = planes.capacity();
        let left = planes.left.as_mut_ptr();
        let right = planes
            .right
            .map_or(core::ptr::null_mut(), <[i32]>::as_mut_ptr);

        // SAFETY: each non-null plane holds at least `capacity` samples; `bytes` is valid for
        // `len` bytes and the records are valid.
        let status = unsafe {
            ffi::lossless_flac_decode_frame(
                &raw const self.raw,
                bytes.as_ptr(),
                len,
                left,
                right,
                capacity,
                &raw mut raw,
            )
        };

        FlacError::check(status)?;

        Ok(FlacFrameInfo::from_raw(raw))
    }

    /// Confirms that `bytes` starts with a complete, CRC-16-valid frame, spending from `budget`
    /// and using `planes` as scratch space.
    pub fn confirm_frame_with(
        &self,
        bytes: &[u8],
        budget: &mut FlacBudget,
        planes: FlacPlanes<'_>,
    ) -> Result<(), FlacError> {
        let len = saturating_u32(bytes.len());
        let capacity = planes.capacity();
        let left = planes.left.as_mut_ptr();
        let right = planes
            .right
            .map_or(core::ptr::null_mut(), <[i32]>::as_mut_ptr);

        // SAFETY: each non-null plane holds at least `capacity` samples; `bytes` is valid for
        // `len` bytes and the records are valid.
        let status = unsafe {
            ffi::lossless_flac_confirm_frame(
                &raw const self.raw,
                bytes.as_ptr(),
                len,
                &raw mut budget.raw,
                left,
                right,
                capacity,
            )
        };

        FlacError::check(status)
    }

    /// Header discovery alone: returns the first offset in `bytes[start..end)` whose header is
    /// valid, starts at a sample in `samples`, and matches `strategy` (either when `None`).
    /// Decodes no body.
    pub fn find_next_header(
        &self,
        bytes: &[u8],
        start: usize,
        end: usize,
        samples: core::ops::RangeInclusive<u64>,
        strategy: Option<BlockingStrategy>,
    ) -> Option<(usize, FlacFrameHeader)> {
        let mut offset = 0_u32;
        let mut header = ffi::LosslessFlacFrameHeader::default();
        let len = saturating_u32(bytes.len());

        // SAFETY: `bytes` is valid for `len` bytes and the records are valid.
        let status = unsafe {
            ffi::lossless_flac_find_next_header(
                &raw const self.raw,
                bytes.as_ptr(),
                len,
                saturating_u32(start),
                saturating_u32(end),
                *samples.start(),
                *samples.end(),
                BlockingStrategy::option_to_raw(strategy),
                &raw mut offset,
                &raw mut header,
            )
        };

        if status != ffi::FLAC_STATUS_OK {
            return None;
        }

        Some((offset as usize, FlacFrameHeader::from_raw(header)))
    }

    /// Header discovery then body confirmation, candidate by candidate, using caller-owned
    /// scratch planes without heap allocation.
    ///
    /// Finds the first offset in `bytes[start..start + FLAC_MAX_FRAME_BYTES)` holding a frame that
    /// fits the shortest provided plane's length and decodes whole with a matching CRC-16,
    /// starting at a sample in `samples` (inclusive), matching `strategy` (either when `None`),
    /// and spending from `budget`.
    pub fn find_next_confirmed_frame_with(
        &self,
        bytes: &[u8],
        start: usize,
        samples: core::ops::RangeInclusive<u64>,
        strategy: Option<BlockingStrategy>,
        budget: &mut FlacBudget,
        planes: FlacPlanes<'_>,
    ) -> Option<(usize, FlacFrameHeader)> {
        let mut offset = 0_u32;
        let mut header = ffi::LosslessFlacFrameHeader::default();
        let len = saturating_u32(bytes.len());
        let start = saturating_u32(start);
        let capacity = planes.capacity();
        let left = planes.left.as_mut_ptr();
        let right = planes
            .right
            .map_or(core::ptr::null_mut(), <[i32]>::as_mut_ptr);

        // SAFETY: each non-null plane holds at least `capacity` samples; `bytes` is valid for
        // `len` bytes; the records are valid.
        let status = unsafe {
            ffi::lossless_flac_find_next_confirmed_frame(
                &raw const self.raw,
                bytes.as_ptr(),
                len,
                start,
                *samples.start(),
                *samples.end(),
                BlockingStrategy::option_to_raw(strategy),
                &raw mut budget.raw,
                left,
                right,
                capacity,
                &raw mut offset,
                &raw mut header,
            )
        };

        if status != ffi::FLAC_STATUS_OK {
            return None;
        }

        Some((offset as usize, FlacFrameHeader::from_raw(header)))
    }
}

/// A CRC-8-verified FLAC frame header.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FlacFrameHeader {
    /// Index of the frame's first sample.
    pub starting_sample: u64,
    /// Sample rate in Hz.
    pub sample_rate: u32,
    /// Interchannel samples in this frame.
    pub block_size: u16,
    /// Header length in bytes including the CRC-8 (`6..=16`).
    pub header_bytes: u8,
    /// Channel count (`1` or `2`).
    pub channels: u8,
    /// RFC 9639 channel assignment code (`0`, `1`, `8`, `9`, or `10`).
    pub channel_assignment: u8,
    /// Sample bit depth (`4..=24`).
    pub bits_per_sample: u8,
    /// Fixed or variable blocking strategy.
    pub blocking_strategy: BlockingStrategy,
}

impl FlacFrameHeader {
    fn from_raw(raw: ffi::LosslessFlacFrameHeader) -> Self {
        Self {
            starting_sample: raw.starting_sample,
            sample_rate: raw.sample_rate,
            block_size: raw.block_size,
            header_bytes: raw.header_bytes,
            channels: raw.channels,
            channel_assignment: raw.channel_assignment,
            bits_per_sample: raw.bits_per_sample,
            blocking_strategy: BlockingStrategy::from_raw(raw.blocking_strategy),
        }
    }
}

/// Metadata describing a decoded FLAC frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FlacFrameInfo {
    /// Index of the frame's first sample.
    pub starting_sample: u64,
    /// Total bytes consumed (header, subframes, zero padding, and CRC-16 footer).
    pub bytes_consumed: usize,
    /// Sample rate in Hz.
    pub sample_rate: u32,
    /// Interchannel samples decoded into each active plane.
    pub block_size: usize,
    /// Channel count (`1` or `2`).
    pub channels: u8,
    /// Sample bit depth (`4..=24`).
    pub bits_per_sample: u8,
    /// Fixed or variable blocking strategy.
    pub blocking_strategy: BlockingStrategy,
}

impl FlacFrameInfo {
    fn from_raw(raw: ffi::LosslessFlacFrameInfo) -> Self {
        Self {
            starting_sample: raw.starting_sample,
            bytes_consumed: raw.bytes_consumed as usize,
            sample_rate: raw.sample_rate,
            block_size: usize::from(raw.block_size),
            channels: raw.channels,
            bits_per_sample: raw.bits_per_sample,
            blocking_strategy: BlockingStrategy::from_raw(raw.blocking_strategy),
        }
    }
}

/// A frame-at-a-time FLAC decoder owning its decoded sample planes.
///
/// By default, planes are sized to `info.max_block_size()`. Use [`FlacDecoder::with_capacity`] to
/// cap plane allocation (or [`FlacStreamInfo::decode_frame_into`] for caller-owned zero-heap
/// decoding).
#[cfg(feature = "alloc")]
pub struct FlacDecoder {
    info: FlacStreamInfo,
    left: Box<[i32]>,
    right: Box<[i32]>,
}

#[cfg(feature = "alloc")]
impl FlacDecoder {
    /// Creates a decoder with planes sized to `info.max_block_size()`.
    pub fn new(info: FlacStreamInfo) -> Self {
        Self::with_capacity(info, usize::from(info.max_block_size()))
    }

    /// Creates a decoder with planes of `capacity` samples per channel.
    pub fn with_capacity(info: FlacStreamInfo, capacity: usize) -> Self {
        let right = if info.channels() == 2 {
            vec![0; capacity].into_boxed_slice()
        } else {
            Box::default()
        };

        Self {
            info,
            left: vec![0; capacity].into_boxed_slice(),
            right,
        }
    }

    /// Returns the stream's validated `STREAMINFO`.
    pub fn stream_info(&self) -> &FlacStreamInfo {
        &self.info
    }

    /// Returns the sample capacity of each owned plane.
    pub fn capacity(&self) -> usize {
        self.left.len()
    }

    /// Decodes the whole frame at the start of `bytes` into the owned planes.
    pub fn decode_frame(&mut self, bytes: &[u8]) -> Result<FlacFrameInfo, FlacError> {
        let right = if self.info.channels() == 2 {
            Some(&mut self.right[..])
        } else {
            None
        };
        let planes = FlacPlanes {
            left: &mut self.left[..],
            right,
        };

        self.info.decode_frame_into(bytes, planes)
    }

    /// The left (or mono) plane: the last decoded frame's samples occupy `[..frame.block_size]`.
    pub fn left_plane(&self) -> &[i32] {
        &self.left
    }

    /// The right plane (empty for mono streams).
    pub fn right_plane(&self) -> &[i32] {
        &self.right
    }

    /// Header discovery alone: forwards to [`FlacStreamInfo::find_next_header`].
    pub fn find_next_header(
        &self,
        bytes: &[u8],
        start: usize,
        end: usize,
        samples: core::ops::RangeInclusive<u64>,
        strategy: Option<BlockingStrategy>,
    ) -> Option<(usize, FlacFrameHeader)> {
        self.info
            .find_next_header(bytes, start, end, samples, strategy)
    }

    /// Finds the first offset in `bytes[start..start + FLAC_MAX_FRAME_BYTES)` holding a frame that
    /// fits this decoder's plane capacity and decodes whole with a matching CRC-16, starting at a
    /// sample in `samples` (inclusive), matching `strategy` (either when `None`), and spending
    /// from `budget`. Uses the owned planes as scratch.
    pub fn find_next_confirmed_frame(
        &mut self,
        bytes: &[u8],
        start: usize,
        samples: core::ops::RangeInclusive<u64>,
        strategy: Option<BlockingStrategy>,
        budget: &mut FlacBudget,
    ) -> Option<(usize, FlacFrameHeader)> {
        let right = if self.info.channels() == 2 {
            Some(&mut self.right[..])
        } else {
            None
        };
        let planes = FlacPlanes {
            left: &mut self.left[..],
            right,
        };

        self.info
            .find_next_confirmed_frame_with(bytes, start, samples, strategy, budget, planes)
    }
}

/// Largest ALAC `frame_length`, in samples per channel, accepted by default (65,535).
pub const ALAC_MAX_FRAME_LENGTH: usize = ffi::ALAC_MAX_FRAME_LENGTH;

/// Maximum ALAC packet payload size accepted by default (512 KiB).
pub const ALAC_MAX_PACKET_BYTES: usize = ffi::ALAC_MAX_PACKET_BYTES;

/// Why an ALAC parse or decode failed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AlacError {
    /// The input ends before the packet's audio element finishes.
    NeedData,
    /// Invalid `alac` atom box size, type, version, or header field.
    InvalidHeader,
    /// A field outside the decoder's supported profile/contract, or a buffer too small.
    Unsupported,
    /// The packet body violates the ALAC bitstream format.
    Corrupt,
}

impl fmt::Display for AlacError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let message = match self {
            Self::NeedData => "more ALAC input data needed",
            Self::InvalidHeader => "invalid ALAC atom header",
            Self::Unsupported => "unsupported ALAC stream feature or insufficient buffer capacity",
            Self::Corrupt => "corrupt ALAC packet body",
        };

        f.write_str(message)
    }
}

impl core::error::Error for AlacError {}

impl AlacError {
    /// Converts a non-OK `enum lossless_alac_status`.
    fn from_status(status: u32) -> Self {
        match status {
            ffi::ALAC_STATUS_NEED_DATA => Self::NeedData,
            ffi::ALAC_STATUS_INVALID_HEADER => Self::InvalidHeader,
            ffi::ALAC_STATUS_UNSUPPORTED => Self::Unsupported,
            ffi::ALAC_STATUS_CORRUPT => Self::Corrupt,
            _ => panic!("lossless_alac status {status} is not a failure"),
        }
    }

    /// `Ok(())` for `LOSSLESS_ALAC_OK`, else the failure.
    fn check(status: u32) -> Result<(), Self> {
        if status == ffi::ALAC_STATUS_OK {
            return Ok(());
        }

        Err(Self::from_status(status))
    }
}

/// A validated ALAC stream configuration parsed from an MP4 `alac` atom.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AlacConfig {
    raw: ffi::LosslessAlacConfig,
}

impl AlacConfig {
    /// Parses a 36- to 40-byte `alac` atom, as stored inside an MP4 `stsd` sample entry.
    pub fn parse(atom: &[u8]) -> Result<Self, AlacError> {
        let mut raw = ffi::LosslessAlacConfig::default();
        let len = saturating_u32(atom.len());

        // SAFETY: `atom` is valid for `len` bytes (or `len` is refused before any read) and `raw`
        // is a valid out record.
        let status = unsafe { ffi::lossless_alac_parse_atom(atom.as_ptr(), len, &raw mut raw) };

        AlacError::check(status)?;

        Ok(Self { raw })
    }

    /// Nominal samples per channel per packet (`1..=ALAC_MAX_FRAME_LENGTH`).
    pub fn frame_length(&self) -> usize {
        self.raw.frame_length as usize
    }

    /// Sample rate in Hz (`8_000..=384_000`).
    pub fn sample_rate(&self) -> u32 {
        self.raw.sample_rate
    }

    /// Sample bit depth (`16` or `24`).
    pub fn bit_depth(&self) -> u8 {
        self.raw.bit_depth
    }

    /// Channel count (`1` or `2`).
    pub fn channels(&self) -> u8 {
        self.raw.channels
    }

    /// Adaptive Golomb history multiplier.
    pub fn pb(&self) -> u8 {
        self.raw.pb
    }

    /// Adaptive Golomb initial history.
    pub fn mb(&self) -> u8 {
        self.raw.mb
    }

    /// Adaptive Golomb Rice parameter limit (`0..=31`).
    pub fn kb(&self) -> u8 {
        self.raw.kb
    }

    /// Encoder-reported maximum zero run length.
    pub fn max_run(&self) -> u16 {
        self.raw.max_run
    }

    /// Returns how many samples per channel `payload` holds without decoding its audio data.
    pub fn packet_samples(&self, payload: &[u8]) -> Result<usize, AlacError> {
        let mut samples = 0_u32;
        let len = saturating_u32(payload.len());

        // SAFETY: `self.raw` is a valid record, `payload` is valid for `len` bytes and `samples`
        // is a valid out word.
        let status = unsafe {
            ffi::lossless_alac_packet_samples(
                &raw const self.raw,
                payload.as_ptr(),
                len,
                &raw mut samples,
            )
        };

        AlacError::check(status)?;

        Ok(samples as usize)
    }

    /// Decodes one raw ALAC packet payload directly into caller-owned planes without heap
    /// allocation.
    ///
    /// Every provided plane must hold at least `self.frame_length()` samples; `right` is required
    /// for stereo streams and `shift` is required for 24-bit streams.
    pub fn decode_packet_into(
        &self,
        payload: &[u8],
        planes: AlacPlanes<'_>,
    ) -> Result<AlacPacketInfo, AlacError> {
        let mut raw = ffi::LosslessAlacPacketInfo::default();
        let len = saturating_u32(payload.len());
        let capacity = planes.capacity();
        let left = planes.left.as_mut_ptr();
        let right = planes
            .right
            .map_or(core::ptr::null_mut(), <[i32]>::as_mut_ptr);
        let shift = planes
            .shift
            .map_or(core::ptr::null_mut(), <[u32]>::as_mut_ptr);

        // SAFETY: every plane given holds at least `capacity` samples and a missing one is NULL,
        // which the C decoder refuses where required; `payload` is valid for `len` bytes and the
        // records are valid.
        let status = unsafe {
            ffi::lossless_alac_decode_packet(
                &raw const self.raw,
                payload.as_ptr(),
                len,
                left,
                right,
                shift,
                capacity,
                &raw mut raw,
            )
        };

        AlacError::check(status)?;

        Ok(AlacPacketInfo {
            samples: raw.samples as usize,
            bytes_consumed: raw.bytes_consumed as usize,
            channels: raw.channels,
            bit_depth: raw.bit_depth,
            escaped: raw.escape_mode != 0,
        })
    }
}

/// Caller-owned buffers an ALAC packet decodes into.
pub struct AlacPlanes<'buf> {
    /// Left (or mono) channel output plane.
    pub left: &'buf mut [i32],
    /// Right channel output plane (`None` allowed for mono streams).
    pub right: Option<&'buf mut [i32]>,
    /// Scratch buffer for shifted-off low bytes (`None` allowed for 16-bit streams).
    pub shift: Option<&'buf mut [u32]>,
}

impl AlacPlanes<'_> {
    /// Shortest provided plane length, saturated to `u32`.
    fn capacity(&self) -> u32 {
        let mut shortest = self.left.len();

        if let Some(right) = &self.right {
            shortest = shortest.min(right.len());
        }

        if let Some(shift) = &self.shift {
            shortest = shortest.min(shift.len());
        }

        saturating_u32(shortest)
    }
}

/// Metadata describing a decoded ALAC packet.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AlacPacketInfo {
    /// Decoded samples per channel.
    pub samples: usize,
    /// Bytes consumed through the audio element's last bit.
    pub bytes_consumed: usize,
    /// Channel count (`1` or `2`).
    pub channels: u8,
    /// Sample bit depth (`16` or `24`).
    pub bit_depth: u8,
    /// `true` when the packet held uncompressed verbatim samples.
    pub escaped: bool,
}

/// A packet-at-a-time ALAC decoder owning planes sized to `config.frame_length()`.
#[cfg(feature = "alloc")]
pub struct AlacDecoder {
    config: AlacConfig,
    left: Box<[i32]>,
    right: Box<[i32]>,
    shift: Box<[u32]>,
}

#[cfg(feature = "alloc")]
impl AlacDecoder {
    /// Creates a decoder with planes sized to `config.frame_length()`.
    pub fn new(config: AlacConfig) -> Self {
        let len = config.frame_length();
        let right = if config.channels() == 2 {
            vec![0; len].into_boxed_slice()
        } else {
            Box::default()
        };
        let shift = if config.bit_depth() > 16 {
            vec![0; len].into_boxed_slice()
        } else {
            Box::default()
        };

        Self {
            config,
            left: vec![0; len].into_boxed_slice(),
            right,
            shift,
        }
    }

    /// Returns the stream's validated configuration.
    pub fn config(&self) -> &AlacConfig {
        &self.config
    }

    /// Decodes one packet payload into the owned planes.
    pub fn decode_packet(&mut self, payload: &[u8]) -> Result<AlacPacketInfo, AlacError> {
        let right = if self.config.channels() == 2 {
            Some(&mut self.right[..])
        } else {
            None
        };
        let shift = if self.config.bit_depth() > 16 {
            Some(&mut self.shift[..])
        } else {
            None
        };
        let planes = AlacPlanes {
            left: &mut self.left[..],
            right,
            shift,
        };

        self.config.decode_packet_into(payload, planes)
    }

    /// The left (or mono) plane: the last decoded packet's samples occupy `[..info.samples]`.
    pub fn left_plane(&self) -> &[i32] {
        &self.left
    }

    /// The right plane (empty for mono streams).
    pub fn right_plane(&self) -> &[i32] {
        &self.right
    }
}
