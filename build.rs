// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Compiles the portable C11 lossless decoders (`src/lossless_flac.c`, `src/lossless_alac.c`) for the host
//! with strict C11 settings (`-pedantic -fno-common`, plus `-Werror` in CI), and sanitizer traps on signed
//! integer overflow, integer divide-by-zero, and out-of-range shifts so every test traps on
//! undefined behaviour.

#![deny(unsafe_code)]

fn main() {
    println!("cargo::rerun-if-changed=build.rs");
    println!("cargo::rerun-if-changed=include");
    println!("cargo::rerun-if-changed=src");
    println!("cargo::rerun-if-env-changed=CI");

    let warnings_as_errors = std::env::var_os("CI").is_some();

    let mut build = cc::Build::new();
    build
        .include("include")
        .include("src")
        .file("src/lossless_flac.c")
        .file("src/lossless_alac.c")
        .std("c11")
        .warnings(true)
        .extra_warnings(true)
        .warnings_into_errors(warnings_as_errors);

    let compiler = build.get_compiler();
    if compiler.is_like_gnu() || compiler.is_like_clang() {
        build
            .flag("-fno-common")
            .flag("-pedantic")
            .flag("-fsanitize=signed-integer-overflow,integer-divide-by-zero,shift")
            .flag(if compiler.is_like_clang() {
                "-fsanitize-trap=signed-integer-overflow,integer-divide-by-zero,shift"
            } else {
                "-fsanitize-undefined-trap-on-error"
            });
    }

    build.compile("lossless_decoders_c");
}
