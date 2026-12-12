// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Compiles the portable C11 lossless decoders (`src/lossless_flac.c`, `src/lossless_alac.c`) for
//! the target with strict C11 settings (`-pedantic -fno-common`) and, where supported by the
//! compiler, sanitizer traps on signed integer overflow, integer divide-by-zero, and out-of-range
//! shifts so undefined behaviour traps immediately without requiring a sanitizer runtime library.

#![deny(unsafe_code)]

fn main() {
    println!("cargo::rerun-if-changed=build.rs");
    println!("cargo::rerun-if-changed=include");
    println!("cargo::rerun-if-changed=src");

    let mut build = cc::Build::new();
    build
        .include("include")
        .include("src")
        .file("src/lossless_flac.c")
        .file("src/lossless_alac.c")
        .std("c11")
        .warnings(true)
        .extra_warnings(true);

    let compiler = build.get_compiler();

    if compiler.is_like_gnu() || compiler.is_like_clang() {
        build
            .flag_if_supported("-fno-common")
            .flag_if_supported("-pedantic");

        let sanitize = "-fsanitize=signed-integer-overflow,integer-divide-by-zero,shift";
        let trap = if compiler.is_like_clang() {
            "-fsanitize-trap=signed-integer-overflow,integer-divide-by-zero,shift"
        } else {
            "-fsanitize-undefined-trap-on-error"
        };

        if build.is_flag_supported(sanitize).unwrap_or(false)
            && build.is_flag_supported(trap).unwrap_or(false)
        {
            build.flag_if_supported(sanitize).flag_if_supported(trap);
        }
    }

    build.compile("lossless_decoders_c");
}
