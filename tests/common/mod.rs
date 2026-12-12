// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Shared test fixtures for FLAC and ALAC verification: deterministic PCM, embedded pre-encoded
//! streams, hand-built frame/packet builders, and optional `ffmpeg` / macOS `afconvert` oracles.
#![deny(unsafe_code)]
#![expect(
    dead_code,
    reason = "Shared test helpers used across separate FLAC and ALAC integration test crates"
)]

pub(crate) mod alac_builder;
pub(crate) mod alac_stream;
pub(crate) mod ffmpeg;
pub(crate) mod frame_builder;
pub(crate) mod signal;
pub(crate) mod vectors;
