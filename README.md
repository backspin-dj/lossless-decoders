# lossless-decoders

[![Crates.io](https://img.shields.io/crates/v/backspin-lossless-decoders.svg)](https://crates.io/crates/backspin-lossless-decoders)
[![Docs.rs](https://docs.rs/backspin-lossless-decoders/badge.svg)](https://docs.rs/backspin-lossless-decoders)
[![CI](https://github.com/backspin-dj/lossless-decoders/actions/workflows/ci.yml/badge.svg)](https://github.com/backspin-dj/lossless-decoders/actions/workflows/ci.yml)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

Clean-room, zero-allocation **FLAC** (RFC 9639) and **Apple Lossless (ALAC)** frame/packet decoders written in freestanding C11, with safe `#![no_std]` Rust bindings.

Built for embedded, real-time, and desktop audio pipelines (ARM, x86-64, RISC-V, MCUs, DSPs, and WebAssembly) as part of the [Backspin](https://github.com/backspin-dj) project, the library compiles cleanly with zero external runtime dependencies.

## Key Properties

- **Freestanding C11 (`-ffreestanding -fno-builtin`)** - zero heap allocations, zero mutable globals (fully reentrant), zero runtime integer division, and zero `memcpy`/`memset` or `libc` symbol dependencies.
- **`#![no_std]` Rust bindings** - default `alloc` feature provides convenience `FlacDecoder` / `AlacDecoder` types owning heap-allocated planes; disable default features (`default-features = false`) for strict zero-allocation decoding directly into caller-owned `FlacPlanes` / `AlacPlanes`.
- **Caller-owned bounds-checked buffers** - both FLAC and ALAC validate headers and `buffer_capacity` before writing a single sample, allowing constrained targets to cap RAM at 4,096 or 4,608 samples without allocating for 65,535-sample streams.
- **UB-hardened** - built and tested with `-std=c11 -Wall -Wextra -Wpedantic -Werror -fno-common` and `-fsanitize=signed-integer-overflow,integer-divide-by-zero,shift` in trap mode (`-fsanitize-trap=signed-integer-overflow,integer-divide-by-zero,shift` on Clang, `-fsanitize-undefined-trap-on-error` on GCC), plus 1,000,000+ ASan + UBSan fuzz iterations with zero findings.
- **0-bit exact** - bit-for-bit identical PCM against `ffmpeg` (FLAC & ALAC) and Apple `afconvert` (ALAC).
- **Portable C11 with lightweight compiler intrinsics** - uses GCC/Clang `__builtin_clz` (`CLZ`/`LZCNT`) when available on 32-bit `int` targets, a pure C11 fallback for any other compiler, and an optional TI C6000 DSP backend (`__TI_COMPILER_VERSION__`) with interrupt-safe loops and overridable linker section macros.

## Supported Formats & Compile-Time Caps

### Format Matrix

| Feature | FLAC (`lossless_flac.h`) | ALAC (`lossless_alac.h`) |
| --- | --- | --- |
| Channels | Mono (1) or Stereo (2) | Mono (1) or Stereo (2) |
| Bit depth | 4-24 bits per sample | 16 or 24 bits per sample |
| Sample rate | 1-655,350 Hz (all RFC 9639 table & header-coded rates) | 8,000-384,000 Hz |
| Block / frame size | `STREAMINFO` requires `min_block_size >= 16`; frames hold 1-65,535 samples | 1-65,535 samples |
| Predictors | CONSTANT, VERBATIM, FIXED (0-4), LPC (1-32) | Verbatim (escape), LPC orders 0-31 (incl. order 31 diff) |
| Entropy coding | Rice & Rice2 (order 0-15, escape & 0-bit partitions) | Adaptive Golomb-Rice (incl. zero-run & escape) |
| Stereo modes | Independent, left-side, right-side, mid-side | Independent, mid-side interchannel decorrelation |
| Extras | Wasted bits, CRC-8 & CRC-16, budgeted resync/confirmation | 24-bit shifted low bytes, FILL/DSE skipping, `packet_samples` probe |

### Configurable Compile-Time Caps

All resource caps default to the full format maximums and may be overridden with `-D` flags (for example, to tighten worst-case latency and memory on a DSP):

| Macro | Default | Purpose |
| --- | --- | --- |
| `LOSSLESS_FLAC_MAX_BLOCK_SIZE` | `65535u` | Largest FLAC `max_block_size` accepted (`16..=65535`) |
| `LOSSLESS_FLAC_MAX_FRAME_BYTES` | `524288u` | Max bytes read per FLAC frame / confirmation window |
| `LOSSLESS_FLAC_MAX_PARTITION_ORDER` | `15u` | Max FLAC Rice partition order (`0..=15`) |
| `LOSSLESS_FLAC_CONFIRM_BUDGET_BYTES` | `LOSSLESS_FLAC_MAX_FRAME_BYTES` | Default byte budget for candidate confirmation |
| `LOSSLESS_FLAC_CONFIRM_BUDGET_ATTEMPTS` | `32u` | Default candidate attempt budget for confirmation |
| `LOSSLESS_ALAC_MAX_FRAME_LENGTH` | `65535u` | Largest ALAC `frame_length` accepted |
| `LOSSLESS_ALAC_MAX_PACKET_BYTES` | `524288u` | Max ALAC packet payload size accepted |
| `LOSSLESS_FLAC_CODE_SECTION` | `".text:lossless_flac"` | TI CGT section name for FLAC functions |
| `LOSSLESS_FLAC_CONST_SECTION` | `".const:lossless_flac"` | TI CGT section name for FLAC lookup tables |
| `LOSSLESS_ALAC_CODE_SECTION` | `".text:lossless_alac"` | TI CGT section name for ALAC functions |
| `LOSSLESS_NO_CUSTOM_SECTIONS` | *(unset)* | Define to suppress TI CGT custom section attributes |

### Explicit Non-Goals

- **No multichannel (>2 channels)** - streams with 3-8 channels return `UNSUPPORTED`.
- **No container demuxer** - callers supply raw FLAC `STREAMINFO`/frames or MP4 `alac` atoms (36-40 bytes; for CAF streams, wrap the 24-byte `ALACSpecificConfig` from `kuki` in a 36-byte `alac` box) and raw packets.
- **No streaming MD5 verification** - FLAC frames are verified per-frame via CRC-8 and CRC-16; whole-stream MD5 hashing is left to the caller.

## Memory Footprint

Measured on a 32-bit fixed-point embedded DSP target (TI C6000 CGT 8.5, `-O3`):

| Component | `.text` | Static Insns | `.const` | Mutable Globals | Heap |
| --- | --- | --- | --- | --- | --- |
| `lossless_flac.c` | 19,104 B | 5,013 | 2,304 B | 0 B | 0 B |
| `lossless_alac.c` | 20,448 B | 5,375 | 0 B | 0 B | 0 B |

**Caller-owned PCM plane buffers** (`int32_t` per sample, plus `uint32_t` `shift_buf` for 24-bit ALAC):

| Profile | Capacity (samples/ch) | Mono 16-bit | Stereo 16-bit | Stereo 24-bit ALAC (`+ shift_buf`) |
| --- | --- | --- | --- | --- |
| Embedded ALAC (standard) | 4,096 | 16 KiB | 32 KiB | 48 KiB |
| Embedded FLAC (subset max) | 4,608 | 18 KiB | 36 KiB | - |
| Full RFC / ALAC max | 65,535 | 256 KiB | 512 KiB | 768 KiB |

## Accuracy & Embedded Benchmark Example

- **Accuracy**: **0-bit exact** against `ffmpeg` (FLAC compression levels 0-12, all FIXED/LPC orders 1-32, all stereo modes, 8-192 kHz, >4,608-sample blocks; ALAC verbatim and LPC orders 1-30) and Apple `/usr/bin/afconvert` (ALAC 16-bit & 24-bit, mono & stereo, 44.1-96 kHz, zero-run silence, FILL/DSE elements).
- **Reference Embedded Hardware Benchmark (32-bit fixed-point embedded DSP)**:
  - **Dynamic instructions / frame**: FLAC 16-bit stereo (4,608 samples) ~241k mean / ~495k active; ALAC 16-bit stereo (4,096 samples) ~931k mean.

| Codec & Format | Frame / Packet Size | Mean Decode Time | Interrupt Hold-Offs (`DINT`/`RINT`) |
| --- | --- | --- | --- |
| FLAC 16-bit stereo | 4,096 samples | 1.70 ms | 0 |
| FLAC 24-bit stereo | 4,608 samples | 2.20 ms | 0 |
| ALAC 16-bit stereo | 4,096 samples | 1.79 ms | 0 |
| ALAC 24-bit stereo | 4,096 samples | 2.31 ms | 0 |

## Usage

### C11 Example

```c
#include "lossless_flac.h"
#include "lossless_alac.h"

/* FLAC: parse 34-byte STREAMINFO, then decode frames into caller-owned planes. */
struct lossless_flac_stream_info flac_info;
struct lossless_flac_frame_info frame_info;
int32_t left[4608], right[4608];

if (lossless_flac_parse_stream_info(streaminfo_bytes, 34u, &flac_info) == LOSSLESS_FLAC_OK) {
    uint32_t st = lossless_flac_decode_frame(
        &flac_info, frame_bytes, frame_len,
        left, flac_info.channels == 2u ? right : NULL,
        4608u, &frame_info);
    if (st == LOSSLESS_FLAC_OK) {
        /* frame_info.block_size samples ready in left[] / right[],
         * frame_info.bytes_consumed bytes consumed from frame_bytes. */
    }
}

/* ALAC: parse 36..40-byte MP4 `alac` atom (for CAF, wrap the 24-byte `kuki` config in a 36-byte `alac` box), then decode packets. */
struct lossless_alac_config alac_cfg;
struct lossless_alac_packet_info pkt_info;
uint32_t shift_buf[4096]; /* required only for 24-bit streams; NULL allowed for 16-bit */

if (lossless_alac_parse_atom(alac_atom, alac_atom_len, &alac_cfg) == LOSSLESS_ALAC_OK) {
    uint32_t st = lossless_alac_decode_packet(
        &alac_cfg, packet_bytes, packet_len,
        left, alac_cfg.channels == 2u ? right : NULL,
        alac_cfg.bit_depth == 24u ? shift_buf : NULL,
        4096u, &pkt_info);
    if (st == LOSSLESS_ALAC_OK) {
        /* pkt_info.samples ready in left[] / right[]. */
    }
}
```

See [examples/decode_lossless.c](examples/decode_lossless.c) for a complete runnable zero-allocation program.

### Rust Example

Add `backspin-lossless-decoders` to your `Cargo.toml`:

```toml
[dependencies]
backspin-lossless-decoders = "0.1"
```

```rust
use backspin_lossless_decoders::{AlacConfig, AlacDecoder, FlacDecoder, FlacStreamInfo};

// FLAC (default `alloc` feature)
let info = FlacStreamInfo::parse(&streaminfo_34_bytes)?;
let mut flac = FlacDecoder::new(info);
let frame = flac.decode_frame(&frame_bytes)?;
let left = &flac.left_plane()[..frame.block_size];
let right = &flac.right_plane()[..frame.block_size];

// ALAC (default `alloc` feature)
let config = AlacConfig::parse(&alac_atom_bytes)?;
let mut alac = AlacDecoder::new(config);
let packet = alac.decode_packet(&packet_bytes)?;
let left = &alac.left_plane()[..packet.samples];
let right = &alac.right_plane()[..packet.samples];
```

For `#![no_std]` targets without a heap allocator, disable default features (`default-features = false`) and decode directly into caller-owned planes using `FlacStreamInfo::decode_frame_into`, `FlacStreamInfo::find_next_confirmed_frame_with`, and `AlacConfig::decode_packet_into`.

## Building, Testing & Fuzzing

### CMake

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Options:
- `-DBUILD_TESTING=ON|OFF` - build and register `test_c_api` (default `ON`).
- `-DLOSSLESS_DECODERS_BUILD_EXAMPLES=ON|OFF` - build `decode_lossless` (default `ON`).
- `-DLOSSLESS_DECODERS_ENABLE_TRAPS=ON|OFF` - enable signed-overflow / divide-by-zero / shift UB traps where supported (default `ON`).

### Make

```sh
make              # builds build/liblossless_decoders.a
make test         # builds & runs C11 API test suite + example
make example      # builds & runs standalone example
make fuzz         # builds & runs ASan+UBSan standalone fuzzers (500,000 iters each)
make clean
```

Override `BUILD_DIR`, `CC`, or `FUZZ_ITERS` as needed (e.g., `make CC=clang FUZZ_ITERS=1000000 fuzz`).

### Rust (`cargo`)

The default test suite is 100% self-contained (using embedded real `ffmpeg` and Apple `afconvert` streams plus hand-crafted RFC 9639 / ALAC edge cases) and requires no external binaries:

```sh
cargo test
cargo check --no-default-features
cargo clippy --all-targets -- -D warnings
cargo fmt --check
```

To run the full live differential oracle suites against `ffmpeg` (and `/usr/bin/afconvert` on macOS):

```sh
cargo test -- --ignored
```

### Fuzzing (Standalone & libFuzzer)

Both [tests/fuzz/fuzz_flac.c](tests/fuzz/fuzz_flac.c) and [tests/fuzz/fuzz_alac.c](tests/fuzz/fuzz_alac.c) expose `LLVMFuzzerTestOneInput` and a `-DFUZZ_STANDALONE` mutational harness:

```sh
# Standalone ASan + UBSan fuzzer (500,000+ iterations)
make CC=clang FUZZ_ITERS=500000 fuzz

# libFuzzer (Linux / LLVM clang)
clang -O2 -g -std=c11 -fsanitize=fuzzer,address,undefined -Iinclude -Isrc tests/fuzz/fuzz_flac.c src/lossless_flac.c -o fuzz_flac
clang -O2 -g -std=c11 -fsanitize=fuzzer,address,undefined -Iinclude -Isrc tests/fuzz/fuzz_alac.c src/lossless_alac.c -o fuzz_alac
```

### Embedded Integration & Optional TI C6000 Backend

Compile `src/lossless_flac.c` and `src/lossless_alac.c` directly into any freestanding C11 build with `-Iinclude -Isrc` and optional cap overrides matching your buffer budget. On GCC/Clang, `src/lossless_platform.h` uses `__builtin_clz` automatically; under TI CGT (`__TI_COMPILER_VERSION__`), an optional C6000 backend activates:

```sh
cl6x -O3 --c11 --abi=eabi -Iinclude -Isrc \
  -DLOSSLESS_FLAC_MAX_BLOCK_SIZE=4608u \
  -DLOSSLESS_FLAC_MAX_FRAME_BYTES=65536u \
  -DLOSSLESS_FLAC_MAX_PARTITION_ORDER=12u \
  -DLOSSLESS_ALAC_MAX_FRAME_LENGTH=4608u \
  -DLOSSLESS_ALAC_MAX_PACKET_BYTES=65536u \
  -DLOSSLESS_FLAC_CODE_SECTION='".text:lossless_flac"' \
  -DLOSSLESS_FLAC_CONST_SECTION='".const:lossless_flac"' \
  -DLOSSLESS_ALAC_CODE_SECTION='".text:lossless_alac"' \
  src/lossless_flac.c src/lossless_alac.c
```

Define `-DLOSSLESS_NO_CUSTOM_SECTIONS` to place all code and tables in the default `.text` and `.const` sections instead.

## License & Attribution

Licensed under the **Apache License, Version 2.0** - see [LICENSE](LICENSE) and [NOTICE](NOTICE).

Copyright 2026 Thomas Geraghty. Originally developed as part of the [Backspin](https://github.com/backspin-dj) project.
