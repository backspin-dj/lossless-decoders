// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! CAF ALAC container reader/writer and optional Apple `afconvert` / `ffmpeg` differential oracles.

use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU32, Ordering};

use super::alac_builder::{AlacParams, atom_from_config};
use super::signal::Pcm;

/// An ALAC CAF file's stream: its configuration and its packets.
#[derive(Clone, Debug)]
pub(crate) struct AlacCaf {
    /// The 24-byte `ALACSpecificConfig`.
    pub(crate) config: Vec<u8>,
    pub(crate) packets: Vec<Vec<u8>>,
    /// Samples per channel the file says are valid (the packet table's valid frames).
    pub(crate) valid_frames: u64,
    pub(crate) sample_rate: u32,
    pub(crate) channels: u8,
    pub(crate) bits: u8,
}

impl AlacCaf {
    /// A CAF of hand-built packets for the stream `params`, `valid_frames` per channel.
    pub(crate) fn new(params: &AlacParams, packets: Vec<Vec<u8>>, valid_frames: u64) -> Self {
        Self {
            config: params.config_bytes(),
            packets,
            valid_frames,
            sample_rate: params.sample_rate,
            channels: params.channels,
            bits: params.bit_depth,
        }
    }

    /// The 36-byte `alac` atom wrapping `self.config`.
    pub(crate) fn atom(&self) -> Vec<u8> {
        atom_from_config(&self.config)
    }

    pub(crate) fn frame_length(&self) -> u32 {
        u32::from_be_bytes(self.config[..4].try_into().expect("4 bytes"))
    }

    /// Reads a CAF's `desc`, `kuki`, `pakt`, and `data` chunks.
    pub(crate) fn parse(file: &[u8]) -> Self {
        assert_eq!(&file[..4], b"caff", "a CAF starts with its marker");
        let mut offset = 8;
        let mut config = Vec::new();
        let mut sizes = Vec::new();
        let mut data: &[u8] = &[];
        let mut valid_frames = 0;
        let mut sample_rate = 0;
        let mut channels = 0;
        while offset + 12 <= file.len() {
            let kind = &file[offset..offset + 4];
            let size =
                i64::from_be_bytes(file[offset + 4..offset + 12].try_into().expect("8 bytes"));
            let body_end = if size < 0 {
                file.len()
            } else {
                offset + 12 + size as usize
            };
            let body = &file[offset + 12..body_end];
            match kind {
                b"desc" => {
                    sample_rate = f64::from_be_bytes(body[..8].try_into().expect("8 bytes")) as u32;
                    assert_eq!(&body[8..12], b"alac", "the CAF holds ALAC");
                    channels =
                        u8::try_from(u32::from_be_bytes(body[24..28].try_into().expect("4")))
                            .expect("channels fit u8");
                }
                b"kuki" => config = cookie_config(body),
                b"pakt" => {
                    valid_frames = u64::from_be_bytes(body[8..16].try_into().expect("8 bytes"));
                    let packets = u64::from_be_bytes(body[..8].try_into().expect("8 bytes"));
                    let mut at = 24;
                    for _ in 0..packets {
                        let (size, used) = read_varint(&body[at..]);
                        sizes.push(size);
                        at += used;
                    }
                }
                b"data" => data = &body[4..],
                _ => {}
            }
            offset = body_end;
        }
        let mut packets = Vec::with_capacity(sizes.len());
        let mut at = 0;
        for size in sizes {
            packets.push(data[at..at + size].to_vec());
            at += size;
        }
        let bits = config[5];

        Self {
            config,
            packets,
            valid_frames,
            sample_rate,
            channels,
            bits,
        }
    }

    /// Serialises as a CAF file: `desc`, `kuki` (bare config), `pakt`, and `data`.
    pub(crate) fn to_bytes(&self) -> Vec<u8> {
        let frame_length = self.frame_length();
        let mut file = b"caff\x00\x01\x00\x00".to_vec();

        let mut desc = Vec::new();
        desc.extend_from_slice(&f64::from(self.sample_rate).to_be_bytes());
        desc.extend_from_slice(b"alac");
        desc.extend_from_slice(&(if self.bits == 16 { 1_u32 } else { 3 }).to_be_bytes());
        desc.extend_from_slice(&0_u32.to_be_bytes());
        desc.extend_from_slice(&frame_length.to_be_bytes());
        desc.extend_from_slice(&u32::from(self.channels).to_be_bytes());
        desc.extend_from_slice(&0_u32.to_be_bytes());
        push_chunk(&mut file, b"desc", &desc);
        push_chunk(&mut file, b"kuki", &self.config);

        let mut pakt = Vec::new();
        let total = self.packets.len() as u64 * u64::from(frame_length);
        pakt.extend_from_slice(&(self.packets.len() as u64).to_be_bytes());
        pakt.extend_from_slice(&self.valid_frames.to_be_bytes());
        pakt.extend_from_slice(&0_u32.to_be_bytes());
        pakt.extend_from_slice(
            &u32::try_from(total - self.valid_frames)
                .expect("remainder fits u32")
                .to_be_bytes(),
        );
        for packet in &self.packets {
            write_varint(&mut pakt, packet.len());
        }
        push_chunk(&mut file, b"pakt", &pakt);

        let mut data = 0_u32.to_be_bytes().to_vec();
        for packet in &self.packets {
            data.extend_from_slice(packet);
        }
        push_chunk(&mut file, b"data", &data);

        file
    }
}

/// The 24-byte config inside a magic cookie: bare, as an `alac` atom, or after a `frma` atom.
fn cookie_config(cookie: &[u8]) -> Vec<u8> {
    let mut at = 0;
    if cookie.len() >= 12 && &cookie[4..8] == b"frma" {
        at = 12;
    }
    if cookie.len() >= at + 12 && &cookie[at + 4..at + 8] == b"alac" {
        at += 12;
    }

    cookie[at..at + 24].to_vec()
}

fn push_chunk(file: &mut Vec<u8>, kind: &[u8; 4], body: &[u8]) {
    file.extend_from_slice(kind);
    file.extend_from_slice(&(body.len() as i64).to_be_bytes());
    file.extend_from_slice(body);
}

fn read_varint(bytes: &[u8]) -> (usize, usize) {
    let mut value = 0;
    for (i, &byte) in bytes.iter().enumerate() {
        value = (value << 7) | usize::from(byte & 0x7f);
        if byte & 0x80 == 0 {
            return (value, i + 1);
        }
    }
    panic!("a varint ends");
}

fn write_varint(out: &mut Vec<u8>, value: usize) {
    let mut groups = vec![(value & 0x7f) as u8];
    let mut rest = value >> 7;
    while rest > 0 {
        groups.push((rest & 0x7f) as u8 | 0x80);
        rest >>= 7;
    }
    out.extend(groups.into_iter().rev());
}

/// A unique scratch file in the system temporary directory, removed when dropped so a panicking
/// oracle test leaves nothing behind.
struct TempFile {
    path: PathBuf,
}

impl TempFile {
    /// A path ending with `extension`; the file itself is created by whoever writes to it.
    fn new(extension: &str) -> Self {
        static NEXT: AtomicU32 = AtomicU32::new(0);
        let dir = std::env::temp_dir().join("backspin-lossless-decoders-alac-oracle");
        std::fs::create_dir_all(&dir).expect("the oracle's folder is made");
        let n = NEXT.fetch_add(1, Ordering::Relaxed);

        Self {
            path: dir.join(format!("{}-{n}.{extension}", std::process::id())),
        }
    }

    fn path(&self) -> &Path {
        &self.path
    }
}

impl Drop for TempFile {
    fn drop(&mut self) {
        // The file is absent when the tool failed before writing it.
        let _ = std::fs::remove_file(&self.path);
    }
}

fn run(command: &mut Command, what: &str) {
    let output = command
        .output()
        .unwrap_or_else(|error| panic!("{what} must be installed: {error}"));
    assert!(
        output.status.success(),
        "{what} failed: {}",
        String::from_utf8_lossy(&output.stderr)
    );
}

/// A WAV file of `pcm`.
fn wav_bytes(pcm: &Pcm) -> Vec<u8> {
    let data = pcm.to_le_bytes();
    let width = u32::from(pcm.bits / 8);
    let channels = u32::from(pcm.channels);
    let mut file = b"RIFF".to_vec();
    file.extend_from_slice(&(36 + data.len() as u32).to_le_bytes());
    file.extend_from_slice(b"WAVEfmt ");
    file.extend_from_slice(&16_u32.to_le_bytes());
    file.extend_from_slice(&1_u16.to_le_bytes());
    file.extend_from_slice(&(channels as u16).to_le_bytes());
    file.extend_from_slice(&pcm.sample_rate.to_le_bytes());
    file.extend_from_slice(&(pcm.sample_rate * channels * width).to_le_bytes());
    file.extend_from_slice(&((channels * width) as u16).to_le_bytes());
    file.extend_from_slice(&u16::from(pcm.bits).to_le_bytes());
    file.extend_from_slice(b"data");
    file.extend_from_slice(&(data.len() as u32).to_le_bytes());
    file.extend_from_slice(&data);
    file
}

/// A WAV file's interleaved samples, `bits` wide.
fn wav_samples(file: &[u8], bits: u8) -> Vec<i32> {
    assert_eq!(&file[..4], b"RIFF", "a WAV starts with its marker");
    let mut offset = 12;
    loop {
        let size = u32::from_le_bytes(file[offset + 4..offset + 8].try_into().expect("4")) as usize;
        if &file[offset..offset + 4] == b"data" {
            return le_samples(&file[offset + 8..offset + 8 + size], bits);
        }
        offset += 8 + size + (size & 1);
    }
}

fn le_samples(bytes: &[u8], bits: u8) -> Vec<i32> {
    let width = usize::from(bits / 8);
    bytes
        .chunks_exact(width)
        .map(|sample| {
            let mut word = [0_u8; 4];
            word[4 - width..].copy_from_slice(sample);
            i32::from_le_bytes([word[0], word[1], word[2], word[3]]) >> (32 - u32::from(bits))
        })
        .collect()
}

/// Apple's encoder: `pcm` in, its ALAC CAF out.
pub(crate) fn encode_afconvert(pcm: &Pcm) -> AlacCaf {
    let input = TempFile::new("wav");
    let output = TempFile::new("caf");
    std::fs::write(input.path(), wav_bytes(pcm)).expect("the WAV is written");
    run(
        Command::new("/usr/bin/afconvert")
            .args(["-f", "caff", "-d", "alac"])
            .arg(input.path())
            .arg(output.path()),
        "afconvert",
    );
    AlacCaf::parse(&std::fs::read(output.path()).expect("afconvert wrote its CAF"))
}

/// `ffmpeg`'s encoder with `options`: `pcm` in, its ALAC CAF out.
pub(crate) fn encode_ffmpeg(pcm: &Pcm, options: &[&str]) -> AlacCaf {
    let input = TempFile::new("wav");
    let output = TempFile::new("caf");
    std::fs::write(input.path(), wav_bytes(pcm)).expect("the WAV is written");
    run(
        Command::new("ffmpeg")
            .args(["-v", "error", "-y", "-i"])
            .arg(input.path())
            .args([
                "-c:a",
                "alac",
                "-sample_fmt",
                if pcm.bits == 16 { "s16p" } else { "s32p" },
            ])
            .args(options)
            .arg(output.path()),
        "ffmpeg",
    );
    AlacCaf::parse(&std::fs::read(output.path()).expect("ffmpeg wrote its CAF"))
}

/// Apple's decoder: `caf` in, its interleaved samples out.
pub(crate) fn decode_afconvert(caf: &AlacCaf) -> Vec<i32> {
    let input = TempFile::new("caf");
    let output = TempFile::new("wav");
    std::fs::write(input.path(), caf.to_bytes()).expect("the CAF is written");
    run(
        Command::new("/usr/bin/afconvert")
            .args([
                "-f",
                "WAVE",
                "-d",
                if caf.bits == 16 { "LEI16" } else { "LEI24" },
            ])
            .arg(input.path())
            .arg(output.path()),
        "afconvert",
    );
    wav_samples(
        &std::fs::read(output.path()).expect("afconvert wrote its WAV"),
        caf.bits,
    )
}

/// `ffmpeg`'s decoder: `caf` in, its interleaved samples out.
pub(crate) fn decode_ffmpeg(caf: &AlacCaf) -> Vec<i32> {
    let input = TempFile::new("caf");
    std::fs::write(input.path(), caf.to_bytes()).expect("the CAF is written");
    let output = Command::new("ffmpeg")
        .args(["-v", "error", "-i"])
        .arg(input.path())
        .args([
            "-f",
            if caf.bits == 16 { "s16le" } else { "s32le" },
            "pipe:1",
        ])
        .output()
        .expect("ffmpeg must be installed");
    assert!(
        output.status.success(),
        "ffmpeg decode failed: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    if caf.bits == 16 {
        return le_samples(&output.stdout, 16);
    }

    // 24-bit ALAC decodes to 32-bit samples with the 24 bits on top.
    le_samples(&output.stdout, 32)
        .into_iter()
        .map(|sample| sample >> 8)
        .collect()
}
