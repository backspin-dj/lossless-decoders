// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Thomas Geraghty

//! Pre-encoded real FLAC (`ffmpeg`) and ALAC (Apple `afconvert` / `ffmpeg`) test streams
//! for self-contained default `cargo test` verification without external binaries.
//!
//! Streams shared with the C tests are parsed from `tests/fixtures/test_vectors.h`; the rest are embedded
//! here as whole-file hex.

#![expect(
    clippy::unreadable_literal,
    reason = "Pre-computed 64-bit FNV-1a reference digests for embedded test fixtures"
)]

use super::alac_stream::AlacCaf;
use super::ffmpeg::EncodedFlac;

const VECTORS_HEADER: &str = include_str!("../../tests/fixtures/test_vectors.h");

/// Bytes of the `alac` atom's header (size, type, version and flags) before its 24-byte config.
const ALAC_ATOM_HEADER_BYTES: usize = 12;

/// Where a vector's stream bytes come from.
pub(crate) enum VectorSource {
    /// The `TV_*` arrays in `tests/fixtures/test_vectors.h` that start with this prefix.
    Header(&'static str),
    /// A whole FLAC or CAF file as lowercase hex.
    FileHex(&'static str),
}

pub(crate) struct FlacVector {
    pub(crate) name: &'static str,
    pub(crate) sample_rate: u32,
    pub(crate) channels: u8,
    pub(crate) bits: u8,
    pub(crate) frames: usize,
    pub(crate) seed: u32,
    pub(crate) silent_all: bool,
    pub(crate) silence_slice: bool,
    pub(crate) dither_bits: u32,
    pub(crate) wasted_bits: u32,
    pub(crate) pcm_fnv1a: u64,
    pub(crate) source: VectorSource,
}

impl FlacVector {
    /// The stream split into its `STREAMINFO` body and audio frames.
    pub(crate) fn encoded(&self) -> EncodedFlac {
        match self.source {
            VectorSource::Header(prefix) => EncodedFlac {
                stream_info: header_bytes(&format!("{prefix}_SI")),
                audio: header_bytes(&format!("{prefix}_AUDIO")),
            },
            VectorSource::FileHex(hex) => EncodedFlac::split(&decode_hex(hex)),
        }
    }
}

pub(crate) struct AlacVector {
    pub(crate) name: &'static str,
    pub(crate) sample_rate: u32,
    pub(crate) channels: u8,
    pub(crate) bits: u8,
    pub(crate) frames: usize,
    pub(crate) seed: u32,
    pub(crate) silent_all: bool,
    pub(crate) silence_slice: bool,
    pub(crate) dither_bits: u32,
    pub(crate) pcm_fnv1a: u64,
    pub(crate) source: VectorSource,
}

impl AlacVector {
    /// The stream's configuration and packets.
    pub(crate) fn caf(&self) -> AlacCaf {
        match self.source {
            VectorSource::Header(prefix) => {
                let atom = header_bytes(&format!("{prefix}_ATOM"));
                let packets = (0..)
                    .map(|index| header_array_body(&format!("{prefix}_PKT{index}")))
                    .take_while(Option::is_some)
                    .flatten()
                    .map(parse_c_bytes)
                    .collect();

                AlacCaf {
                    config: atom[ALAC_ATOM_HEADER_BYTES..].to_vec(),
                    packets,
                    valid_frames: header_define(&format!("{prefix}_FRAMES")),
                    sample_rate: self.sample_rate,
                    channels: self.channels,
                    bits: self.bits,
                }
            }
            VectorSource::FileHex(hex) => AlacCaf::parse(&decode_hex(hex)),
        }
    }
}

/// Decodes a lowercase hex string into raw bytes.
fn decode_hex(hex: &str) -> Vec<u8> {
    let (pairs, remainder) = hex.as_bytes().as_chunks::<2>();
    assert!(remainder.is_empty(), "even hex length");
    pairs
        .iter()
        .map(|pair| {
            let hi = (pair[0] as char).to_digit(16).expect("hex digit");
            let lo = (pair[1] as char).to_digit(16).expect("hex digit");
            ((hi << 4) | lo) as u8
        })
        .collect()
}

/// The bytes of `static const uint8_t <name>[...] = { 0x..u, ... };` in `tests/fixtures/test_vectors.h`.
fn header_bytes(name: &str) -> Vec<u8> {
    let body = header_array_body(name)
        .unwrap_or_else(|| panic!("`{name}` not found in tests/fixtures/test_vectors.h"));

    parse_c_bytes(body)
}

/// The text between the braces of the named array, if the header has it.
fn header_array_body(name: &str) -> Option<&'static str> {
    let declaration = format!("static const uint8_t {name}[");
    let rest = &VECTORS_HEADER[VECTORS_HEADER.find(&declaration)?..];
    let open = rest.find('{').expect("an array has an opening brace");
    let close = rest.find('}').expect("an array has a closing brace");

    Some(&rest[open + 1..close])
}

fn parse_c_bytes(body: &str) -> Vec<u8> {
    body.split(',')
        .map(str::trim)
        .filter(|token| !token.is_empty())
        .map(|token| {
            let hex = token
                .strip_prefix("0x")
                .and_then(|digits| digits.strip_suffix('u'))
                .unwrap_or_else(|| panic!("expected a `0x..u` byte, got `{token}`"));

            u8::from_str_radix(hex, 16).unwrap_or_else(|error| panic!("`{token}`: {error}"))
        })
        .collect()
}

/// The unsigned value of `#define <name> <number>u` in `tests/fixtures/test_vectors.h`.
fn header_define(name: &str) -> u64 {
    let definition = format!("#define {name} ");
    let rest = &VECTORS_HEADER[VECTORS_HEADER
        .find(&definition)
        .unwrap_or_else(|| panic!("`{name}` not found in tests/fixtures/test_vectors.h"))
        + definition.len()..];
    let digits = rest
        .split_whitespace()
        .next()
        .and_then(|value| value.strip_suffix('u'))
        .unwrap_or_else(|| panic!("`{name}` is not an unsigned decimal"));

    digits
        .parse()
        .unwrap_or_else(|error| panic!("`{name}`: {error}"))
}

const FLAC_16B_STEREO_44K_LPC: FlacVector = FlacVector {
    name: "16-bit stereo 44.1 kHz, LPC + mid-side",
    sample_rate: 44_100,
    channels: 2,
    bits: 16,
    frames: 309,
    seed: 1,
    silent_all: false,
    silence_slice: true,
    dither_bits: 4,
    wasted_bits: 0,
    pcm_fnv1a: 0xe09956fa33bdd34f,
    source: VectorSource::Header("TV_FLAC_16B_STEREO_44K_LPC"),
};

pub(crate) const FLAC_24B_STEREO_48K_4FRAMES: FlacVector = FlacVector {
    name: "24-bit stereo 48 kHz, 4 frames",
    sample_rate: 48_000,
    channels: 2,
    bits: 24,
    frames: 512,
    seed: 2,
    silent_all: false,
    silence_slice: false,
    dither_bits: 5,
    wasted_bits: 0,
    pcm_fnv1a: 0x357c1c152c739430,
    source: VectorSource::Header("TV_FLAC_24B_STEREO_48K_4FRAMES"),
};

const FLAC_16B_MONO_96K_FIXED: FlacVector = FlacVector {
    name: "16-bit mono 96 kHz, FIXED predictors",
    sample_rate: 96_000,
    channels: 1,
    bits: 16,
    frames: 275,
    seed: 3,
    silent_all: false,
    silence_slice: true,
    dither_bits: 4,
    wasted_bits: 0,
    pcm_fnv1a: 0xd73d1e98dfcbc8d5,
    source: VectorSource::Header("TV_FLAC_16B_MONO_96K_FIXED"),
};

const FLAC_24B_MONO_96K_LPC12: FlacVector = FlacVector {
    name: "24-bit mono 96 kHz, level 12 LPC + Rice2",
    sample_rate: 96_000,
    channels: 1,
    bits: 24,
    frames: 265,
    seed: 4,
    silent_all: false,
    silence_slice: false,
    dither_bits: 5,
    wasted_bits: 0,
    pcm_fnv1a: 0x2f90b0fa4c342343,
    source: VectorSource::FileHex(concat!(
        "664c6143800000220080008000000000019617700170000000000000000000000000000000000000",
        "0000fff86b0c007fe042fffff0043ff2e6bcbcc59684108c640a714de8521788afb8125afd795605",
        "4b494577ecce065bcfb29396872c6fe58b1000623e17daa737e9cdd023cd047cb0b82b1717e3876c",
        "713804613027676003a3528d0d23809ccbee76d602b3067d35469c85451bc6697805608baa01b2c0",
        "f0dd6ff1bde8dce54ff49776d90f00f759003be771e998accd776ea9bb9c53c959a08e3d3295c02d",
        "18e5067ed842cbb844b4257db68ce2175a732f9fd28ec9f073ce6397b6014dd952545eafb6639c9d",
        "77bd33e62f549dd69de6731ce62654e011d722d08601e5de540f75e76813ad89df6c83169db583cc",
        "da805da047b56d13d3cffea404bac194b4bf747e9db6f251d4b393a1fc05631a84a917b7c14649f7",
        "38361668effad739793ff64e910017a7db02d60c6aa8f177bea4dc5b55280b0052affff86b0c017f",
        "f5420bd5510b155ce6bd16c51e84295b402eaa419c824c65978305b491b4d26a7d1f1a679f389807",
        "126524ee94144a5690c17cb6004bbbf05f58ebca4b05554220a91d0e939c801e5dcd0e473e1354c1",
        "d868da1f789337db9ed46e5187e4a80bf408a7b2cc64640df6185a832e4236fedfbf2dd683a2ece7",
        "337809c1b41f4efb6f012cbabec25a2dc23102ab38ac5862c35a00793155d5d4009d98834edadd42",
        "b5df548872b6a1a53a85f3870e435122fc6de053de76e5ec0194fadffbca21f0c4f10caa6a18b0ef",
        "80dffee2a9d08b7c95ea22a39bb946b174bfe92baec235312d00286793cc9ab0a42e570d4524a2db",
        "5454ef3cb11821e44d580bd8f888c0c8232883117409da043a72676506dc962c402f074310069861",
        "2bf8480b166fc56b81a21865bf9de5674e608dd51116c0ecacfff86b0c020888143cd5593c954842",
        "12aec801fcac120092006aa66001b2a9c0bc2a",
    )),
};

const FLAC_16B_STEREO_44K_VERBATIM: FlacVector = FlacVector {
    name: "16-bit stereo 44.1 kHz, verbatim + constant",
    sample_rate: 44_100,
    channels: 2,
    bits: 16,
    frames: 192,
    seed: 5,
    silent_all: false,
    silence_slice: true,
    dither_bits: 4,
    wasted_bits: 0,
    pcm_fnv1a: 0x00339bfa4fc9d4ee,
    source: VectorSource::FileHex(concat!(
        "664c614380000022004000400000000001200ac442f0000000000000000000000000000000000000",
        "0000fff86918003f021003600fa223122e78114e2b8461a4bb4167d2b2653149f4932824ce46e488",
        "d10847f88a7219f13e04282232803ccc13a60c77079101394064081ac5055543fc81a9b0aa28fff8",
        "d610ac888319b522c844c549cd142e298c55c4b0716d12f1e61a4ca09a24361c5a689083b54ca1a9",
        "e2848274fc03f88142a6a8055cf8805dbc73c5a211125e92abc2faf30e530672fed2f7d2f0d2eb92",
        "e6e2e222dea2db872d922d862d702d6a310e36ac3c3c10f289e6c5ab22d1616758b300595e2c9716",
        "47b8b264594c290e11e21f379c9199f3975e14c81240bf6d74d8d59d8422b954d86cd8d72dbc35fd",
        "245d135454d172a6469b5475d9fd424545299faa5ce04ed0fff86918013f17000000000000279cff",
        "f86918023f281007abd15630a9956b1b2536e76f10884fc9934adb4c238d6e4ec08408423c711cc0",
        "8e0446e07c06712466805bcc515446e0f8f5c89b97873d8e9c1d71bb7c782cd7314eb39e2c3dd87e",
        "e8e73984d278ef9e3572b29a3e0933ed77d807eb146fe857fef3f3cfad9e3cf6fbd58f385c80f053",
        "bc0787744a6b03daf98803a9195332a89f55c697ffd55d346c2f8dd6552b8937224050a5899443bd",
        "825342eb830ce2f802e262cf42bd22ac429d828fe281e277226cc266225da2570e4c8a575862366d",
        "1e782821a813a28b3b46526384e1c0c8df9c6f7037a919f60b9b051c623783e1938c633622e2228e",
        "923bf7d1ee5e1a352f695c20baa97a0aff003704",
    )),
};

const FLAC_16B_MONO_22K_WASTED8: FlacVector = FlacVector {
    name: "16-bit mono 22.05 kHz, 8 wasted bits",
    sample_rate: 22_050,
    channels: 1,
    bits: 16,
    frames: 141,
    seed: 6,
    silent_all: false,
    silence_slice: true,
    dither_bits: 0,
    wasted_bits: 8,
    pcm_fnv1a: 0x7f52dcf643bdcef5,
    source: VectorSource::Header("TV_FLAC_16B_MONO_22K_WASTED8"),
};

const FLAC_24B_STEREO_96K_LARGE_BLOCK: FlacVector = FlacVector {
    name: "24-bit stereo 96 kHz, 4,800-sample block with 16 wasted bits",
    sample_rate: 96_000,
    channels: 2,
    bits: 24,
    frames: 4800,
    seed: 7,
    silent_all: false,
    silence_slice: true,
    dither_bits: 0,
    wasted_bits: 16,
    pcm_fnv1a: 0xf8a98b0681551c5c,
    source: VectorSource::FileHex(concat!(
        "664c61438000002212c012c00000000072f217700370000000000000000000000000000000000000",
        "0000fff87b1c0012bfd35700010004080c1115181716151413e6acb6f1b7f733efa7d3a016005000",
        "287e15ffc1f2842278a2491240410444444221619c9692908a56aa41eeeaec895757636ff7f98901",
        "11522a37a914911042449124423e4924890410888888844b48dd81380108669a4111b789024fe900",
        "4145515484a804099a08e1990c0021024242424aa4924861002102108421084020c8421015242012",
        "4333a028d76200427f84104555561955002121005a69c20402108484848639249248004081084212",
        "10815842121082240210c8485301456da1009e7d01456aa810ad5500305dd3020444449112247ca4",
        "9248408844488889349112222492449124466fafed092a954867fdff2157dfc61892ad5c10889222",
        "245b92924a1022122444484f484911222080847a491243f5ff4c225552a63dddf388aefbd036d844",
        "ae884491112249d24924b02109222448ba4489112102104423e4883e97f590a5506682236d88049b",
        "6d04041514021c8109324c21072492490200421212121244c849090900080408408408414a2327d2",
        "0127f90045bb612776a0220aa28884808922a5116d4914922084248891211f244912208211108888",
        "4461fa54ab08a56aa8dbabae849575d066ddfbf4041294a96f5229250110912489098f2449224408",
        "42222111104e0fd2b482114ad570dd775b089555719bfffdc5408915243f54522821091224894e49",
        "24914041091108888ae22372590424053348028db70843fb405155541009aa00421d074cc9080108",
        "1090909204072492490080420421084210970842104680042432192888adb48127fc0111542aa425",
        "5a8040c1536864008408424242428324c9242004204212108421142121084210120109212432808a",
        "ed601099fc40516aac0f5abf7740201021212108a29c92524a041091222222f51122224202749148",
        "91bfafec84a955263dddfcc455df7986c22a0000000000000200000c030664bc8802aaaaaaaaaaaa",
        "aaaaaaa0fffffffffffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffff",
        "ffff0fffffffffffffffffffffffffffffffffffffc3ffffffffffffffffffffffffffffffffffff",
        "f0fffffffffffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0f",
        "ffffffffffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0ffff",
        "fffffffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0fffffff",
        "fffffc00100c051554504026a80108741d332420042042424248101c92492402010810842108425c",
        "2108411a001090c864a222b42d2049ff004455aa90956a0103054da1900210210909090a0c932490",
        "80108108484210845084842108404804248490ca022bb5804267f10145aab03d6a0fddd008040848",
        "4842431924c930020102424210842a61090842408004724321208aead08139f22028dab1021dad41",
        "0044021f6408426108424082c924c902208848911125e89112228042088f9125babfad089555441b",
        "fbbec92bbbe6367b0895604494444916d4924a44108489122423a44891220808444223d29f01e550",
        "093fe208edb819bb6008228a880424201272490c1c92493000810909092108e48490908400810084",
        "21021020c01749950819d3e00a3a3620109d1aeccdfefde08111524a443d48a49208424892449392",
        "4491240410444444221619c9692908a56aa41eeeaec895757636ff7f9890111522a37a9148511042",
        "449124423e4924890410888888844b48dda54088a56ad1b77753424aaab419eff7fa25e1094acdd1",
        "4a45011091224497e924914408844444444109c88887e9104914a558f77d73044aaaa8cdffffc52f",
        "f044883ed5aa2104444891229d2492490108444448885f1112223682229122d43dfddd904839f405",
        "15aaa042b55400c1774c081021092109090599249204008408424210848924212108492484909210",
        "4117569024f3c8082ad5640eb5608020498dab82111244448b72524942044244888909e912224441",
        "0108f4922487ebfe9844aaa54c7bbbe7115df7a06db0895d108922224493a4924960421244484917",
        "48912224204208847c9107d2feb214aaa566ddddcc24aeeecc67ef08a90892925111d24924908111",
        "22448926a449122404108844223d6dc95568e00022e38424bcd50d7f5dff1cfb6c14442fd2929249",
        "0204084104f4444458ffbfffc411492492448cdbdef6f6c852d72aa430ccd99b12bf104489222111",
        "1133d5555504108844221108842dd0c5252520408108210420827a26dd74fff108489292492637bf",
        "7bdec8452529528633366cd99b120822244912222133f5caaa82044422221108845bd52a52508204",
        "10821042084108208186fee9dbc421228a24a22333f7efdec42492525290c66cdb366cd8d1010844",
        "891221137f777de2044242442222116faa54a904082104210821084208568433feed884489122448",
        "899efbb7ef20929492524319b6db36cd992ef04211224237dd7776208488912111089beaaa950408",
        "2108421042108215a4442420cff841122491224499bbef9fb108922925248c66db6db6cda157ba81",
        "084467d55d76104444448890884df6aaaa8204110842108421042f49249244199042224922491266",
        "ffef9bc844892489248c67b6db6db64552feea2feaaab8408888911112109beaaeaa082088421108",
        "42108534a22492490202f44492484919fffff36422492449244636f6f6db6c854ba9750c31b12bff",
        "f1088884444488899f5555704104422110842210bf4a4a49240810210413d1111163fef1fff10452",
        "4924912336f7bdbdb214b5caa90c333666c4afc41122488844444cf5555541042211088442210b75",
        "1494948102042084108209e89b75d3ffc4212124a492498defdef7b211494a54a18ccd9b3666c482",
        "0889124488884cfd72aaa08111088884422116f54a949408104208410821042082061bfba76f1084",
        "8a28928884ccfdfbf7b109249494a4319b36cd9b363440421122448844dfdddf7881109091088884",
        "5bea952a410208410842084108215a10cffbb6211224489122267beed8fbc824a5249490c66db6cd",
        "b3664bbc108448908df75ddd8821222448444226faaaa54102084210841084200000000000000003",
        "00004000800aaaaaaaaaaaaaaaaaaaaaaa83fffffffffffffffffffffffffffffffffffff0ffffff",
        "fffffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0fffffffff",
        "ffffffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0ffffffffffff",
        "fffffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0fffffffffffffff",
        "ffffffffffffffffffffffc3fffffffffffffffffffffffffffffffffffff0ffffffffffffffffff",
        "fffffffffffffffffffc6aaaaaaaaaaaaaaaaaaaaaaaa8000000000000000002000003000180074f",
        "ff108489292492637bf7bdec8452529528633366cd99b120822244912222133f5caaa82044422222",
        "1108845bd52a525020410821042084108208186fee9dbc421228a24a22333f7efdec42492525290c",
        "66cdb366cd8d1010844891221137f777de2044242442222110efaa54a90408210421082104208568",
        "433feed884489122448899efbb7ef20929492524319b6db36cd992ef04211224237dd77762084889",
        "12111089beaaa19504082108421042108215a444420cff841122491224499bbef9fb108922925248",
        "c66db6db6cda157ba81084467d55d76104444448890884df6aaaa82041108422108421042f492492",
        "4419904224922491266ffef9bc844892489248c67b6db6db64552feea2feaaab8408888911112109",
        "beaaeaa082088421108421085314a22492490202f4449248919fffff36422492449244636f6f6db6",
        "c854ba9750c31b12bfff1088884444488899f5555704104422110842210bf4a4a490a40810210413",
        "d1111163feffff104524924912336f7bdbdb214b5caa90c333666c4afc41122488844444cf555554",
        "1042211088442210b7514949481020420841084209e89b75d3ffc421224a492498defdef7b211494",
        "a54a18ccd9b3666c4820889124488884cfd72aaa08111088884422116f54a9494081042084108210",
        "42082061bc7ba76f10848a2892888ccfdfbf7b109249494a4319b36cd9b363440421122448844dfd",
        "ddf78811090910888845bea952a410208410842084108215a10cffbb62211224489122267beedfbc",
        "824a5249490c66db6cdb3664bbc108448908df75ddd8821222448444226faaaa5410208421084108",
        "42085691110833fe1044892448491266efbe7ec42248a49492319b6db6db36855eea0421119f5575",
        "d84111111222422137daaaaa081044210842108410bd249249106641089248924499bfc0cab1",
    )),
};

pub(crate) const FLAC_VECTORS: &[&FlacVector] = &[
    &FLAC_16B_STEREO_44K_LPC,
    &FLAC_24B_STEREO_48K_4FRAMES,
    &FLAC_16B_MONO_96K_FIXED,
    &FLAC_24B_MONO_96K_LPC12,
    &FLAC_16B_STEREO_44K_VERBATIM,
    &FLAC_16B_MONO_22K_WASTED8,
    &FLAC_24B_STEREO_96K_LARGE_BLOCK,
];

const ALAC_AFCONVERT_16B_STEREO_44K: AlacVector = AlacVector {
    name: "afconvert 16-bit stereo 44.1 kHz",
    sample_rate: 44_100,
    channels: 2,
    bits: 16,
    frames: 192,
    seed: 11,
    silent_all: false,
    silence_slice: true,
    dither_bits: 4,
    pcm_fnv1a: 0x20207921cd7fab7f,
    source: VectorSource::Header("TV_ALAC_AFCONVERT_16B_STEREO_44K"),
};

const ALAC_AFCONVERT_24B_STEREO_96K: AlacVector = AlacVector {
    name: "afconvert 24-bit stereo 96 kHz, shifted + mixed",
    sample_rate: 96_000,
    channels: 2,
    bits: 24,
    frames: 192,
    seed: 12,
    silent_all: false,
    silence_slice: false,
    dither_bits: 5,
    pcm_fnv1a: 0x6c6ee9c90bea0c8f,
    source: VectorSource::Header("TV_ALAC_AFCONVERT_24B_STEREO_96K"),
};

const ALAC_AFCONVERT_16B_MONO_48K_SILENCE: AlacVector = AlacVector {
    name: "afconvert 16-bit mono 48 kHz, zero-run silence",
    sample_rate: 48_000,
    channels: 1,
    bits: 16,
    frames: 4160,
    seed: 13,
    silent_all: true,
    silence_slice: false,
    dither_bits: 0,
    pcm_fnv1a: 0x7dd7c2120fd0b725,
    source: VectorSource::Header("TV_ALAC_AFCONVERT_16B_MONO_48K_SILENCE"),
};

const ALAC_FFMPEG_16B_STEREO_48K_VERBATIM: AlacVector = AlacVector {
    name: "ffmpeg 16-bit stereo 48 kHz, verbatim",
    sample_rate: 48_000,
    channels: 2,
    bits: 16,
    frames: 64,
    seed: 14,
    silent_all: false,
    silence_slice: false,
    dither_bits: 4,
    pcm_fnv1a: 0x834f14ed4dcc88d5,
    source: VectorSource::Header("TV_ALAC_FFMPEG_16B_STEREO_48K_VERBATIM"),
};

const ALAC_FFMPEG_24B_MONO_96K_LPC20: AlacVector = AlacVector {
    name: "ffmpeg 24-bit mono 96 kHz, 12..20-tap LPC",
    sample_rate: 96_000,
    channels: 1,
    bits: 24,
    frames: 192,
    seed: 15,
    silent_all: false,
    silence_slice: false,
    dither_bits: 5,
    pcm_fnv1a: 0x8d7aaf6dd8aaf8fb,
    source: VectorSource::FileHex(concat!(
        "636166660001000064657363000000000000002040f7700000000000616c61630000000000000000",
        "0000100000000001000000006368616e000000000000000c0064000100000000000000006b756b69",
        "00000000000000300000000c66726d61616c616300000024616c616300000000000010000018280a",
        "0e010000000030040023280000017700696e666f000000000000001900000001656e636f64657200",
        "4c61766636332e312e313032006461746100000000000001eb000000000000140000018000000f1e",
        "01d3ff7bff7e0043ffee000600000007ffe20031ff4a00ca0053ff600021e1ee9b42b3e9717206a2",
        "1f416348069c0b4f7157feb1f1435b3e0095fdf49760b7e1effe9340ba0cb6bb6c073abcb8c939f1",
        "6e98c0993fef60b6960a16afe33a015d57f37169f943420098a1708ec572c09f6c98ad7294b69b46",
        "c4a54ea4ad68ad340d3d4e0b3d64154d6c1c15f890140c93f1f6a2c3400b6eaaa89d4bf56698b8c5",
        "4534c21df410bd44bfe20c1e1cb7f351eca21947693402aff3596171feabf93f5d45e7369806040a",
        "bd5a9fffff47ea8e041a940be0b00a0ebe1deec017fd0ff843fffc22b3fd67fedff36756600751d6",
        "6a9ac601805515612590e271d02227a2497caa4309c3428467fc2716fafe2cc57a9cdd9ce1793482",
        "019cfbe2e275c289e9a2d0242721cf1f9122043c1a0a2a060fc189cc8e4b4230ac5ca501a006e2ab",
        "00648bf888a87d884a5aa32bd4fb9fd17fe0955cdbfbb7e63f6b34aaeec635a88b3802421377ed05",
        "71328730243a0f12e39e78179b1d21130874c67f4cde1f52e6be2addfdfd9163c1780e2b8da5a66c",
        "284b919f6af65a764249cf139f277a27f117cddcf09bd0209303da8e214031ff55a48e21b2a3882c",
        "50b8d0452659844aa381e0d85c441eca3c04decad68e1a792b83e2414b9ff341e40756f070616b74",
        "000000000000001a000000000000000100000000000000c00000000000000f408367",
    )),
};

pub(crate) const ALAC_VECTORS: &[&AlacVector] = &[
    &ALAC_AFCONVERT_16B_STEREO_44K,
    &ALAC_AFCONVERT_24B_STEREO_96K,
    &ALAC_AFCONVERT_16B_MONO_48K_SILENCE,
    &ALAC_FFMPEG_16B_STEREO_48K_VERBATIM,
    &ALAC_FFMPEG_24B_MONO_96K_LPC20,
];
