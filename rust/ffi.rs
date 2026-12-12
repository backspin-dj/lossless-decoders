// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! FFI declarations for the C11 FLAC and ALAC decoders (`include/lossless_flac.h`, `include/lossless_alac.h`),
//! mirroring their pointer-free C records.
#![expect(
    unsafe_code,
    reason = "FFI declarations for the C11 FLAC and ALAC decoder entry points"
)]

pub(crate) const FLAC_MAX_BLOCK_SIZE: usize = 65_535;
pub(crate) const FLAC_MAX_FRAME_BYTES: usize = 524_288;

pub(crate) const FLAC_STATUS_OK: u32 = 0;
pub(crate) const FLAC_STATUS_NEED_DATA: u32 = 1;
pub(crate) const FLAC_STATUS_INVALID_SYNC: u32 = 2;
pub(crate) const FLAC_STATUS_CRC8_MISMATCH: u32 = 3;
pub(crate) const FLAC_STATUS_CRC16_MISMATCH: u32 = 4;
pub(crate) const FLAC_STATUS_UNSUPPORTED: u32 = 5;
pub(crate) const FLAC_STATUS_CORRUPT: u32 = 6;
pub(crate) const FLAC_STATUS_BUDGET_SPENT: u32 = 7;
pub(crate) const FLAC_STATUS_BUFFER_TOO_SMALL: u32 = 8;

/// `LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY`: accepts fixed and variable blocksize frames alike.
pub(crate) const LOSSLESS_FLAC_ANY_BLOCKING_STRATEGY: u8 = 2;

pub(crate) const FLAC_CONFIRM_BUDGET_BYTES: u32 = 524_288;
pub(crate) const FLAC_CONFIRM_BUDGET_ATTEMPTS: u32 = 32;

/// `struct lossless_flac_stream_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessFlacStreamInfo {
    pub(crate) total_samples: u64,
    pub(crate) sample_rate: u32,
    pub(crate) min_block_size: u16,
    pub(crate) max_block_size: u16,
    pub(crate) channels: u8,
    pub(crate) bits_per_sample: u8,
    pub(crate) reserved: [u8; 6],
}

/// `struct lossless_flac_frame_header`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessFlacFrameHeader {
    pub(crate) starting_sample: u64,
    pub(crate) sample_rate: u32,
    pub(crate) block_size: u16,
    pub(crate) header_bytes: u8,
    pub(crate) channels: u8,
    pub(crate) channel_assignment: u8,
    pub(crate) bits_per_sample: u8,
    pub(crate) blocking_strategy: u8,
    pub(crate) reserved: [u8; 5],
}

/// `struct lossless_flac_frame_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessFlacFrameInfo {
    pub(crate) starting_sample: u64,
    pub(crate) bytes_consumed: u32,
    pub(crate) sample_rate: u32,
    pub(crate) block_size: u16,
    pub(crate) channels: u8,
    pub(crate) bits_per_sample: u8,
    pub(crate) blocking_strategy: u8,
    pub(crate) reserved: [u8; 3],
}

/// `struct lossless_flac_budget`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessFlacBudget {
    pub(crate) bytes: u32,
    pub(crate) attempts: u32,
}

unsafe extern "C" {
    pub(crate) fn lossless_flac_parse_stream_info(
        bytes: *const u8,
        byte_len: u32,
        out: *mut LosslessFlacStreamInfo,
    ) -> u32;

    pub(crate) fn lossless_flac_parse_frame_header(
        info: *const LosslessFlacStreamInfo,
        bytes: *const u8,
        byte_len: u32,
        out: *mut LosslessFlacFrameHeader,
    ) -> u32;

    pub(crate) fn lossless_flac_decode_frame(
        info: *const LosslessFlacStreamInfo,
        bytes: *const u8,
        byte_len: u32,
        out_ch0: *mut i32,
        out_ch1: *mut i32,
        buffer_capacity: u32,
        out_info: *mut LosslessFlacFrameInfo,
    ) -> u32;

    pub(crate) fn lossless_flac_find_next_header(
        info: *const LosslessFlacStreamInfo,
        bytes: *const u8,
        byte_len: u32,
        start_offset: u32,
        end_offset: u32,
        min_sample: u64,
        max_sample: u64,
        blocking_strategy: u32,
        offset_out: *mut u32,
        header_out: *mut LosslessFlacFrameHeader,
    ) -> u32;

    pub(crate) fn lossless_flac_confirm_frame(
        info: *const LosslessFlacStreamInfo,
        bytes: *const u8,
        byte_len: u32,
        budget: *mut LosslessFlacBudget,
        scratch_ch0: *mut i32,
        scratch_ch1: *mut i32,
        buffer_capacity: u32,
    ) -> u32;

    pub(crate) fn lossless_flac_find_next_confirmed_frame(
        info: *const LosslessFlacStreamInfo,
        bytes: *const u8,
        byte_len: u32,
        start_offset: u32,
        min_sample: u64,
        max_sample: u64,
        blocking_strategy: u32,
        budget: *mut LosslessFlacBudget,
        scratch_ch0: *mut i32,
        scratch_ch1: *mut i32,
        buffer_capacity: u32,
        offset_out: *mut u32,
        header_out: *mut LosslessFlacFrameHeader,
    ) -> u32;
}

pub(crate) const ALAC_MAX_FRAME_LENGTH: usize = 65_535;
pub(crate) const ALAC_MAX_PACKET_BYTES: usize = 524_288;

pub(crate) const ALAC_STATUS_OK: u32 = 0;
pub(crate) const ALAC_STATUS_NEED_DATA: u32 = 1;
pub(crate) const ALAC_STATUS_INVALID_HEADER: u32 = 2;
pub(crate) const ALAC_STATUS_UNSUPPORTED: u32 = 3;
pub(crate) const ALAC_STATUS_CORRUPT: u32 = 4;

/// `struct lossless_alac_config`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessAlacConfig {
    pub(crate) frame_length: u32,
    pub(crate) sample_rate: u32,
    pub(crate) max_run: u16,
    pub(crate) bit_depth: u8,
    pub(crate) channels: u8,
    pub(crate) pb: u8,
    pub(crate) mb: u8,
    pub(crate) kb: u8,
    pub(crate) reserved: [u8; 1],
}

/// `struct lossless_alac_packet_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct LosslessAlacPacketInfo {
    pub(crate) samples: u32,
    pub(crate) bytes_consumed: u32,
    pub(crate) channels: u8,
    pub(crate) bit_depth: u8,
    pub(crate) escape_mode: u8,
    pub(crate) reserved: [u8; 5],
}

unsafe extern "C" {
    pub(crate) fn lossless_alac_parse_atom(
        atom: *const u8,
        atom_len: u32,
        out: *mut LosslessAlacConfig,
    ) -> u32;

    pub(crate) fn lossless_alac_decode_packet(
        cfg: *const LosslessAlacConfig,
        payload: *const u8,
        payload_len: u32,
        out_ch0: *mut i32,
        out_ch1: *mut i32,
        shift_buf: *mut u32,
        buffer_capacity: u32,
        out_info: *mut LosslessAlacPacketInfo,
    ) -> u32;

    pub(crate) fn lossless_alac_packet_samples(
        cfg: *const LosslessAlacConfig,
        payload: *const u8,
        payload_len: u32,
        samples_out: *mut u32,
    ) -> u32;
}

// Layout checks mirroring the static assertions in `include/lossless_flac.h` and `include/lossless_alac.h`.
const _: () = {
    use core::mem::{align_of, offset_of, size_of};

    assert!(size_of::<LosslessFlacStreamInfo>() == 24);
    assert!(align_of::<LosslessFlacStreamInfo>() == align_of::<u64>());
    assert!(offset_of!(LosslessFlacStreamInfo, sample_rate) == 8);
    assert!(offset_of!(LosslessFlacStreamInfo, min_block_size) == 12);
    assert!(offset_of!(LosslessFlacStreamInfo, max_block_size) == 14);
    assert!(offset_of!(LosslessFlacStreamInfo, channels) == 16);
    assert!(offset_of!(LosslessFlacStreamInfo, bits_per_sample) == 17);
    assert!(offset_of!(LosslessFlacStreamInfo, reserved) == 18);

    assert!(size_of::<LosslessFlacFrameHeader>() == 24);
    assert!(align_of::<LosslessFlacFrameHeader>() == align_of::<u64>());
    assert!(offset_of!(LosslessFlacFrameHeader, sample_rate) == 8);
    assert!(offset_of!(LosslessFlacFrameHeader, block_size) == 12);
    assert!(offset_of!(LosslessFlacFrameHeader, header_bytes) == 14);
    assert!(offset_of!(LosslessFlacFrameHeader, blocking_strategy) == 18);
    assert!(offset_of!(LosslessFlacFrameHeader, reserved) == 19);

    assert!(size_of::<LosslessFlacFrameInfo>() == 24);
    assert!(align_of::<LosslessFlacFrameInfo>() == align_of::<u64>());
    assert!(offset_of!(LosslessFlacFrameInfo, bytes_consumed) == 8);
    assert!(offset_of!(LosslessFlacFrameInfo, sample_rate) == 12);
    assert!(offset_of!(LosslessFlacFrameInfo, block_size) == 16);
    assert!(offset_of!(LosslessFlacFrameInfo, blocking_strategy) == 20);
    assert!(offset_of!(LosslessFlacFrameInfo, reserved) == 21);

    assert!(size_of::<LosslessFlacBudget>() == 8);
    assert!(align_of::<LosslessFlacBudget>() == align_of::<u32>());
    assert!(offset_of!(LosslessFlacBudget, attempts) == 4);

    assert!(size_of::<LosslessAlacConfig>() == 16);
    assert!(align_of::<LosslessAlacConfig>() == align_of::<u32>());
    assert!(offset_of!(LosslessAlacConfig, sample_rate) == 4);
    assert!(offset_of!(LosslessAlacConfig, max_run) == 8);
    assert!(offset_of!(LosslessAlacConfig, bit_depth) == 10);
    assert!(offset_of!(LosslessAlacConfig, kb) == 14);
    assert!(offset_of!(LosslessAlacConfig, reserved) == 15);

    assert!(size_of::<LosslessAlacPacketInfo>() == 16);
    assert!(align_of::<LosslessAlacPacketInfo>() == align_of::<u32>());
    assert!(offset_of!(LosslessAlacPacketInfo, bytes_consumed) == 4);
    assert!(offset_of!(LosslessAlacPacketInfo, channels) == 8);
    assert!(offset_of!(LosslessAlacPacketInfo, reserved) == 11);
};
