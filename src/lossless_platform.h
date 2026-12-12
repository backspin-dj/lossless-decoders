/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 */

/**
 * Thin compiler/architecture seam for the portable C11 lossless decoders (`lossless_flac.c`, `lossless_alac.c`).
 * Compiles cleanly under strict host C11 (`clang`/`gcc` `-pedantic -Werror`, with signed-overflow, divide-by-zero and
 * shift sanitizer traps) and TI C6000 CGT (`cl6x --abi=eabi -O3 --c11 --interrupt_threshold=1000`).
 *
 * Every arithmetic helper is free of undefined behaviour: no signed overflow, no left shift of a negative value, and no
 * shift by the operand's width or more. No helper shifts a 64-bit value by a variable count, which `cl6x` turns into a
 * call to TI's run-time `__c6xabi_llshl`/`__c6xabi_llshru`: a 64-bit value is split into its two 32-bit words, and
 * `>> 32` and `<< 32` by a constant are free register-pair moves.
 *
 * Section placement on TI CGT defaults to `.text:lossless_flac`, `.const:lossless_flac` and `.text:lossless_alac`.
 * Override `LOSSLESS_FLAC_CODE_SECTION`, `LOSSLESS_FLAC_CONST_SECTION` or `LOSSLESS_ALAC_CODE_SECTION` at compile time
 * to redirect them, or define `LOSSLESS_NO_CUSTOM_SECTIONS` to emit into the toolchain's default sections.
 */
#ifndef LOSSLESS_PLATFORM_H
#define LOSSLESS_PLATFORM_H

#include <limits.h>
#include <stdint.h>

/** Two-stage pragma so macro arguments expand before `_Pragma` stringizes them. */
#define LOSSLESS_PRAGMA_STR(x) _Pragma(#x)
#define LOSSLESS_PRAGMA(text) LOSSLESS_PRAGMA_STR(text)

#ifndef LOSSLESS_FLAC_CODE_SECTION
#define LOSSLESS_FLAC_CODE_SECTION ".text:lossless_flac"
#endif

#ifndef LOSSLESS_FLAC_CONST_SECTION
#define LOSSLESS_FLAC_CONST_SECTION ".const:lossless_flac"
#endif

#ifndef LOSSLESS_ALAC_CODE_SECTION
#define LOSSLESS_ALAC_CODE_SECTION ".text:lossless_alac"
#endif

#ifdef __TI_COMPILER_VERSION__

#include <c6x.h>

#ifdef LOSSLESS_NO_CUSTOM_SECTIONS
#define LOSSLESS_CODE_SECTION(name)
#define LOSSLESS_CONST_SECTION(name)
#else
#define LOSSLESS_CODE_SECTION(name) __attribute__((section(name)))
#define LOSSLESS_CONST_SECTION(name) __attribute__((section(name)))
#endif
#define LOSSLESS_UNROLL(n) LOSSLESS_PRAGMA(UNROLL(n))
#define LOSSLESS_NASSERT(cond) _nassert(cond)
#define LOSSLESS_ALWAYS_INLINE(fn) LOSSLESS_PRAGMA(FUNC_ALWAYS_INLINE(fn))
/** Keeps every loop of `fn` interruptible so real-time interrupts are never held off by a decode loop. */
#define LOSSLESS_INTERRUPTIBLE(fn) LOSSLESS_PRAGMA(FUNC_INTERRUPT_THRESHOLD(fn, 1))

/** Leading zero count of `x` (`0..32`), one `LMBD`. */
LOSSLESS_ALWAYS_INLINE(lossless_lmbd1)
static inline uint32_t lossless_lmbd1(uint32_t x)
{
    return _lmbd(1u, x);
}

/** Leading one count of `x` (`0..32`), one `LMBD`. */
LOSSLESS_ALWAYS_INLINE(lossless_lmbd0)
static inline uint32_t lossless_lmbd0(uint32_t x)
{
    return _lmbd(0u, x);
}

/** Loads 4 unaligned bytes at `p` most significant byte first: `LDNW` + `SWAP4` + `PACKLH2`. */
LOSSLESS_ALWAYS_INLINE(lossless_load_be32)
static inline uint32_t lossless_load_be32(const uint8_t *p)
{
    const uint32_t swapped = _swap4(_mem4_const(p));

    return _packlh2(swapped, swapped);
}

/** Exact signed 32 x 32 -> 64-bit product, one `MPY32` (never `__c6xabi_mpyll`). */
LOSSLESS_ALWAYS_INLINE(lossless_mpy32ll)
static inline int64_t lossless_mpy32ll(int32_t a, int32_t b)
{
    return (int64_t)_mpy32ll(a, b);
}

/** Exact unsigned 32 x 32 -> 64-bit product, one `MPY32U` (never `__c6xabi_mpyll`). */
LOSSLESS_ALWAYS_INLINE(lossless_mpy32u)
static inline uint64_t lossless_mpy32u(uint32_t a, uint32_t b)
{
    return (uint64_t)_mpy32u(a, b);
}

/** The low word of the low 16 bits of `a`, as a signed number, times `b`: one `MPYLI`. */
LOSSLESS_ALWAYS_INLINE(lossless_mpy16x32)
static inline uint32_t lossless_mpy16x32(uint32_t a, uint32_t b)
{
    return _loll(_mpylill(a, b));
}

#else

#define LOSSLESS_CODE_SECTION(name)
#define LOSSLESS_CONST_SECTION(name)
#define LOSSLESS_UNROLL(n)
#define LOSSLESS_NASSERT(cond) ((void)0)
#define LOSSLESS_ALWAYS_INLINE(fn)
#define LOSSLESS_INTERRUPTIBLE(fn)

/**
 * Leading zero count of `x` (`0..32`). Uses `__builtin_clz` on GCC/Clang (`CLZ`/`LZCNT` on
 * ARM/x86/RISC-V) with a branch-free-friendly portable C11 fallback for other compilers.
 */
static inline uint32_t lossless_lmbd1(uint32_t x)
{
    if (x == 0u) {
        return 32u;
    }
#if (defined(__GNUC__) || defined(__clang__)) && UINT_MAX == 0xffffffffu
    return (uint32_t)__builtin_clz(x);
#else
    {
        uint32_t n = 0u;

        if ((x & 0xffff0000u) == 0u) {
            n += 16u;
            x <<= 16u;
        }
        if ((x & 0xff000000u) == 0u) {
            n += 8u;
            x <<= 8u;
        }
        if ((x & 0xf0000000u) == 0u) {
            n += 4u;
            x <<= 4u;
        }
        if ((x & 0xc0000000u) == 0u) {
            n += 2u;
            x <<= 2u;
        }
        if ((x & 0x80000000u) == 0u) {
            n += 1u;
        }

        return n;
    }
#endif
}

/** Leading one count of `x` (`0..32`). */
static inline uint32_t lossless_lmbd0(uint32_t x)
{
    return lossless_lmbd1(~x);
}

static inline uint32_t lossless_load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) | ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
}

static inline int64_t lossless_mpy32ll(int32_t a, int32_t b)
{
    return (int64_t)a * (int64_t)b;
}

static inline uint64_t lossless_mpy32u(uint32_t a, uint32_t b)
{
    return (uint64_t)a * (uint64_t)b;
}

static inline uint32_t lossless_mpy16x32(uint32_t a, uint32_t b)
{
    const uint32_t sign = 0x8000u;

    return (((a & 0xffffu) ^ sign) - sign) * b;
}

#endif

/**
 * The `int32_t` whose two's complement bits are `bits`. C11 makes converting an unsigned value past `INT32_MAX` to
 * `int32_t` implementation-defined. TI defines it as keeping the bits, so on the DSP it's no instruction at all; on the
 * host the top bit's weight, `-2^31`, is subtracted as two in-range halves, so every conversion and every subtraction
 * stays in range.
 */
LOSSLESS_ALWAYS_INLINE(lossless_i32_from_bits)
static inline int32_t lossless_i32_from_bits(uint32_t bits)
{
#ifdef __TI_COMPILER_VERSION__
    return (int32_t)bits;
#else
    const int32_t half_top = (int32_t)((bits >> 31u) << 30u);

    return (int32_t)(bits & 0x7fffffffu) - half_top - half_top;
#endif
}

/** The `int64_t` whose two's complement bits are `bits`, as `lossless_i32_from_bits` builds it. */
LOSSLESS_ALWAYS_INLINE(lossless_i64_from_bits)
static inline int64_t lossless_i64_from_bits(uint64_t bits)
{
#ifdef __TI_COMPILER_VERSION__
    return (int64_t)bits;
#else
    const int64_t half_top = (int64_t)((bits >> 63u) << 62u);

    return (int64_t)(bits & UINT64_C(0x7fffffffffffffff)) - half_top - half_top;
#endif
}

/**
 * Wraps `raw` to its low `bits` (`1..32`) and sign-extends them to `int32_t`, so any 32-bit sum, however it wrapped,
 * reads as the `bits`-bit two's complement value its low bits hold (`(raw << (32 - bits)) >> (32 - bits)`, without
 * shifting a negative value).
 */
LOSSLESS_ALWAYS_INLINE(lossless_sign_extend_masked_u32)
static inline int32_t lossless_sign_extend_masked_u32(uint32_t raw, uint32_t bits)
{
#ifdef __TI_COMPILER_VERSION__
    /* One `EXT`: shift up by `32 - bits` and arithmetically back down (TI's `EXT` is defined for every input). */
    const uint32_t shift = bits >= 32u ? 0u : 32u - bits;

    return _extr(raw, (shift << 5u) | shift);
#else
    if (bits >= 32u) {
        return lossless_i32_from_bits(raw);
    }

    {
        const uint32_t sign = 1u << (bits - 1u);
        const uint32_t low = raw & ((sign << 1u) - 1u);

        return (int32_t)(low ^ sign) - (int32_t)sign;
    }
#endif
}

/**
 * The 32 bits starting `bit_offset` (`0..7`) bits into `data[byte_pos]`, for a `byte_pos` with at least 4 more bytes
 * after it: no bound is checked.
 */
LOSSLESS_ALWAYS_INLINE(lossless_fast_peek32)
static inline uint32_t lossless_fast_peek32(const uint8_t *data, uint32_t byte_pos, uint32_t bit_offset)
{
    /* `>> (8 - bit_offset)` of a byte is 0 when the offset is 0. */
    return (lossless_load_be32(data + byte_pos) << bit_offset) | ((uint32_t)data[byte_pos + 4u] >> (8u - bit_offset));
}

/** `2^(bits - 1)` for `bits` in `1..32`, the magnitude of a `bits`-bit two's complement number's most negative value. */
LOSSLESS_ALWAYS_INLINE(lossless_half_range)
static inline int64_t lossless_half_range(uint32_t bits)
{
    return (int64_t)(1u << (bits - 1u));
}

/**
 * `floor(x / 2^shift)` for `shift` in `0..31`, branch-free on the two 32-bit words: the low word takes the high word's
 * bottom bits, and the high word shifts arithmetically by XOR with its sign, so C11's implementation-defined negative
 * right shift is never used and no 64-bit shift helper is called.
 */
LOSSLESS_ALWAYS_INLINE(lossless_asr64)
static inline int64_t lossless_asr64(int64_t x, uint32_t shift)
{
    const uint32_t lo = (uint32_t)(uint64_t)x;
    const uint32_t hi = (uint32_t)((uint64_t)x >> 32u);
    const uint32_t sign = 0u - (hi >> 31u);
    /* `(hi << 1) << (31 - shift)` is `hi << (32 - shift)` with no shift by 32 when `shift` is 0. */
    const uint32_t lo_shifted = (lo >> shift) | ((hi << 1u) << (31u - shift));
    const uint32_t hi_shifted = ((hi ^ sign) >> shift) ^ sign;

    return lossless_i64_from_bits(((uint64_t)hi_shifted << 32u) | (uint64_t)lo_shifted);
}

/** The low word of `lossless_asr64(x, shift)`: the low word shifted down, topped with the high word's bottom bits. */
LOSSLESS_ALWAYS_INLINE(lossless_asr64_low)
static inline uint32_t lossless_asr64_low(int64_t x, uint32_t shift)
{
    const uint32_t lo = (uint32_t)(uint64_t)x;
    const uint32_t hi = (uint32_t)((uint64_t)x >> 32u);

    return (lo >> shift) | ((hi << 1u) << (31u - shift));
}

/**
 * `floor(x / 2^shift)` for `shift` in `0..31` on one word: on the host by XOR with its sign (no negative shift), on the
 * DSP one `SHR`.
 */
LOSSLESS_ALWAYS_INLINE(lossless_asr32)
static inline int32_t lossless_asr32(int32_t x, uint32_t shift)
{
#ifdef __TI_COMPILER_VERSION__
    /* One `SHR`: TI defines `>>` of a negative `int` as the arithmetic shift. */
    return x >> shift;
#else
    const uint32_t sign = 0u - ((uint32_t)x >> 31u);

    return lossless_i32_from_bits((((uint32_t)x ^ sign) >> shift) ^ sign);
#endif
}

/** `a * 2^shift` through unsigned arithmetic, `shift` below 32 (callers prove the product fits). */
LOSSLESS_ALWAYS_INLINE(lossless_shl32)
static inline int32_t lossless_shl32(int32_t a, uint32_t shift)
{
    return lossless_i32_from_bits((uint32_t)a << (shift & 31u));
}

#endif
