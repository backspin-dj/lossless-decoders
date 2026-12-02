/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 Thomas Geraghty
 *
 * Code shared by the FLAC and ALAC fuzz harnesses. Define `FUZZ_CODEC` (a string such as "FLAC") before including.
 * With `-DFUZZ_STANDALONE` it also provides a deterministic mutational driver in place of libFuzzer.
 */
#ifndef LOSSLESS_FUZZ_COMMON_H
#define LOSSLESS_FUZZ_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void fuzz_abort(const char *msg) {
    fprintf(stderr, "FUZZ INVARIANT VIOLATION (" FUZZ_CODEC "): %s\n", msg);
    abort();
}

static void check_decoded_samples(const int32_t *plane, uint32_t count, uint8_t bits) {
    int32_t max_val = (int32_t)((UINT32_C(1) << (bits - 1u)) - 1u);
    int32_t min_val = -max_val - 1;
    for (uint32_t i = 0u; i < count; ++i) {
        if (plane[i] < min_val || plane[i] > max_val) {
            fuzz_abort("decoded sample out of bit-depth range");
        }
    }
}

#ifdef FUZZ_STANDALONE

struct seed_buf {
    uint8_t *data;
    size_t len;
};

struct fuzz_driver {
    uint64_t rng_seed;
    size_t max_len;
    /* Byte values that mutations like to plant. */
    const uint8_t *interesting;
    size_t num_interesting;
    /* Optional codec-specific damage applied after the generic mutations; returns the new length. */
    size_t (*mutate_framing)(uint8_t *buf, size_t len, size_t max_len);
};

static uint64_t g_rng;

static uint64_t rng_next(void) {
    uint64_t x = g_rng;
    x ^= x >> 12u;
    x ^= x << 25u;
    x ^= x >> 27u;
    g_rng = x;
    return x * UINT64_C(0x2545f4914f6cdd1d);
}

static struct seed_buf make_concat_seed(const uint8_t *head, size_t head_len, const uint8_t *tail,
                                        size_t tail_len) {
    struct seed_buf s;
    s.len = head_len + tail_len;
    s.data = (uint8_t *)malloc(s.len);
    if (s.data == NULL) {
        abort();
    }
    memcpy(s.data, head, head_len);
    memcpy(s.data + head_len, tail, tail_len);
    return s;
}

/* The harnesses read byte 0 as the preset selector, so a prefix seed is "preset N + raw payload". */
static struct seed_buf make_prefix_seed(uint8_t prefix, const uint8_t *tail, size_t tail_len) {
    return make_concat_seed(&prefix, 1u, tail, tail_len);
}

static size_t mutate_input(const struct fuzz_driver *driver, const struct seed_buf *seeds,
                           size_t num_seeds, uint8_t *out) {
    const size_t max_len = driver->max_len;
    uint64_t mode = rng_next() % 10u;
    if (mode == 0u) {
        size_t len = (size_t)(rng_next() % 512u);
        for (size_t i = 0u; i < len; ++i) {
            out[i] = (uint8_t)rng_next();
        }
        return len;
    }

    const struct seed_buf *base = &seeds[rng_next() % num_seeds];
    size_t len = base->len <= max_len ? base->len : max_len;
    memcpy(out, base->data, len);

    if (mode == 1u && len > 0u) {
        len = (size_t)(rng_next() % len);
    } else if (mode == 2u && len > 4u) {
        const struct seed_buf *other = &seeds[rng_next() % num_seeds];
        size_t split = (size_t)(rng_next() % len);
        size_t copy = other->len;
        if (split + copy > max_len) {
            copy = max_len - split;
        }
        memcpy(out + split, other->data, copy);
        len = split + copy;
    }

    uint32_t n_muts = 1u + (uint32_t)(rng_next() % 8u);
    for (uint32_t m = 0u; m < n_muts && len > 0u; ++m) {
        size_t pos = (size_t)(rng_next() % len);
        switch (rng_next() % 5u) {
        case 0u:
            out[pos] ^= (uint8_t)(1u << (rng_next() & 7u));
            break;
        case 1u:
            out[pos] = (uint8_t)rng_next();
            break;
        case 2u:
            out[pos] = driver->interesting[rng_next() % driver->num_interesting];
            break;
        case 3u:
            out[pos] = (uint8_t)(out[pos] + (uint8_t)((rng_next() % 31u) - 15u));
            break;
        default:
            if (pos + 1u < len) {
                memmove(out + pos, out + pos + 1u, len - pos - 1u);
                len--;
            }
            break;
        }
    }

    if (driver->mutate_framing != NULL) {
        len = driver->mutate_framing(out, len, max_len);
    }
    return len;
}

/* Runs every unmutated seed once, then `argv[1]` (default 500000) mutated inputs. Takes ownership of the seeds. */
static int fuzz_main(const struct fuzz_driver *driver, struct seed_buf *seeds, size_t num_seeds,
                     int argc, char **argv) {
    uint64_t iterations = 500000u;
    if (argc > 1) {
        unsigned long long parsed = strtoull(argv[1], NULL, 10);
        if (parsed > 0u) {
            iterations = (uint64_t)parsed;
        }
    }
    g_rng = driver->rng_seed;

    for (size_t s = 0u; s < num_seeds; ++s) {
        LLVMFuzzerTestOneInput(seeds[s].data, seeds[s].len);
    }

    uint8_t *scratch = (uint8_t *)malloc(driver->max_len);
    if (scratch == NULL) {
        abort();
    }

    for (uint64_t iter = 0u; iter < iterations; ++iter) {
        size_t len = mutate_input(driver, seeds, num_seeds, scratch);
        /* Copy into an exact-sized heap allocation so ASan catches 1-byte OOB reads */
        uint8_t *exact = len > 0u ? (uint8_t *)malloc(len) : NULL;
        if (len > 0u) {
            if (exact == NULL) {
                abort();
            }
            memcpy(exact, scratch, len);
        }
        LLVMFuzzerTestOneInput(exact, len);
        free(exact);
    }

    free(scratch);
    for (size_t s = 0u; s < num_seeds; ++s) {
        free(seeds[s].data);
    }
    printf(FUZZ_CODEC " fuzz: %llu iterations completed with 0 errors.\n",
           (unsigned long long)iterations);
    return 0;
}

#endif /* FUZZ_STANDALONE */

#endif /* LOSSLESS_FUZZ_COMMON_H */
