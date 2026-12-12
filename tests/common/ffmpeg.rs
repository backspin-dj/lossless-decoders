// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! FLAC stream container splitter and optional `ffmpeg` encoder oracle.

use std::io::Write;
use std::process::{Command, Stdio};
use std::thread;

use backspin_lossless_decoders::{FlacDecoder, FlacFrameInfo, FlacStreamInfo};

use super::signal::Pcm;

/// A FLAC file split at its first frame.
pub(crate) struct EncodedFlac {
    /// The 34-byte `STREAMINFO` body.
    pub(crate) stream_info: Vec<u8>,
    /// Every byte from the first frame to the end of the file.
    pub(crate) audio: Vec<u8>,
}

impl EncodedFlac {
    /// Encodes `pcm` with `ffmpeg`'s FLAC encoder and `options`.
    pub(crate) fn encode(pcm: &Pcm, options: &[&str]) -> Self {
        let (input_format, sample_format, extra): (&str, &str, &[&str]) = match pcm.bits {
            8 => ("u8", "s16", &["-bits_per_raw_sample", "8"]),
            16 => ("s16le", "s16", &[]),
            24 => ("s24le", "s32", &[]),
            bits => panic!("unsupported oracle bit depth {bits}"),
        };
        let rate = pcm.sample_rate.to_string();
        let channels = pcm.channels.to_string();
        let mut child = Command::new("ffmpeg")
            .args([
                "-v",
                "error",
                "-f",
                input_format,
                "-ar",
                &rate,
                "-ac",
                &channels,
            ])
            .args(["-i", "pipe:0", "-c:a", "flac", "-sample_fmt", sample_format])
            .args(extra)
            .args(options)
            .args(["-f", "flac", "pipe:1"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .expect("ffmpeg must be installed for ignored FLAC oracle tests");
        let mut stdin = child.stdin.take().expect("ffmpeg's stdin is piped");
        let input = pcm.to_le_bytes();
        let writer = thread::spawn(move || {
            stdin
                .write_all(&input)
                .expect("ffmpeg reads its whole input");
        });
        let output = child.wait_with_output().expect("ffmpeg finishes");
        writer.join().expect("the input writer finishes");
        assert!(
            output.status.success(),
            "ffmpeg FLAC encode with {options:?} failed: {}",
            String::from_utf8_lossy(&output.stderr)
        );

        Self::split(&output.stdout)
    }

    /// Splits a FLAC file into its `STREAMINFO` body and its audio frames.
    pub(crate) fn split(file: &[u8]) -> Self {
        assert_eq!(&file[..4], b"fLaC", "a FLAC file starts with its marker");
        let mut offset = 4;
        let mut stream_info = Vec::new();
        loop {
            let last = file[offset] & 0x80 != 0;
            let kind = file[offset] & 0x7f;
            let len = usize::from(file[offset + 1]) << 16
                | usize::from(file[offset + 2]) << 8
                | usize::from(file[offset + 3]);
            if kind == 0 {
                stream_info = file[offset + 4..offset + 4 + len].to_vec();
            }
            offset += 4 + len;
            if last {
                break;
            }
        }

        Self {
            stream_info,
            audio: file[offset..].to_vec(),
        }
    }

    pub(crate) fn stream_info(&self) -> FlacStreamInfo {
        FlacStreamInfo::parse(&self.stream_info).expect("valid STREAMINFO")
    }

    /// Byte offsets of every frame, found by decoding the stream from its start.
    pub(crate) fn frame_offsets(&self) -> Vec<usize> {
        let mut decoder = FlacDecoder::new(self.stream_info());
        let mut offsets = Vec::new();
        let mut offset = 0;
        while offset < self.audio.len() {
            offsets.push(offset);
            let frame = decoder
                .decode_frame(&self.audio[offset..])
                .unwrap_or_else(|error| panic!("frame at {offset} fails: {error:?}"));
            offset += frame.bytes_consumed;
        }

        offsets
    }

    /// Decodes every frame in turn, returning the interleaved samples and each frame's info.
    pub(crate) fn decode_all(&self) -> (Vec<i32>, Vec<FlacFrameInfo>) {
        let info = self.stream_info();
        let mut decoder = FlacDecoder::new(info);
        let mut samples = Vec::new();
        let mut frames = Vec::new();
        let mut offset = 0;
        while offset < self.audio.len() {
            let frame = decoder
                .decode_frame(&self.audio[offset..])
                .unwrap_or_else(|error| panic!("frame at byte {offset} fails: {error:?}"));
            for i in 0..frame.block_size {
                samples.push(decoder.left_plane()[i]);
                if info.channels() == 2 {
                    samples.push(decoder.right_plane()[i]);
                }
            }
            offset += frame.bytes_consumed;
            frames.push(frame);
        }

        (samples, frames)
    }
}
