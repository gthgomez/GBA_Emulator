# Fixture And License Registry

Status: Phase 58 fixture gate
Date: 2026-05-07

## Current Fixtures

No ROMs, BIOS images, copyrighted game assets, homebrew binaries, third-party emulator
code, or downloaded compatibility fixture binaries are present.

Current tests use only hand-authored byte values inside source code. Phase 58 adds an
in-memory legal-program harness, but it still does not admit checked-in ROM files or
external fixtures.

## Downloaded Source-Only Test Suites

The mGBA Game Boy Advance Test Suite source has been downloaded locally for
provenance and future reproducible benchmarking, but no generated `.gba` binary has
been admitted as a fixture.

| Suite | Local Path | Upstream | License | Commit | Binary Assets |
| --- | --- | --- | --- | --- | --- |
| mGBA GBA Test Suite | `external/test-suites/mgba-suite` | `https://github.com/mgba-emu/suite` | MIT | `aac98dca785eaec3932af217aa658275737a8ed8` | No `.gba`, `.gb`, `.gbc`, BIOS, save, or `.bin` files found at download time. |

The suite contains source, headers, assembly, `.grit` metadata, and MIT-licensed BMP
graphics source assets. It has been built with the official `devkitpro/devkitarm`
Docker image into `build/test-suite-build/mgba-suite/suite.gba` with SHA-256
`073AC37DB89B791A589EC93853074043B31D0C931F43F4A69AFA7319248EC8BB`. That generated
ROM remains a local build artifact, not a checked-in fixture.

## Admission Rule

Before any fixture or reference implementation is added, record:

- Source URL or local provenance.
- License text or redistribution permission.
- Whether the artifact contains copyrighted game content.
- Whether counsel review is needed.
- Exact file paths added.

Commercial ROMs, BIOS images, copyrighted audio, ROM patches requiring copyrighted inputs, and unclear-provenance compatibility packs remain disallowed. Commercial-game screenshots are disallowed except for the single documented local boot/portfolio capture in `docs/evidence/2026-11-18-emerald-boot.md`; that image is not a test fixture and is not used for compatibility verification.

## Future Fixture Gate

Any future checked-in homebrew or test ROM must be explicitly authorized before it is
added. The admission record must include:

- Fixture name and exact path.
- Upstream project or author.
- Source URL or local provenance.
- License text or clear redistribution permission.
- Build recipe or checksum if the binary is generated.
- Confirmation that it contains no copyrighted game content and no BIOS data.
- Whether legal counsel review is required before public release or distribution.

The default test path remains source-owned byte arrays inside C++ verifier code.

### Second public suite control

The [newer source](https://github.com/mgba-emu/suite/tree/e6942030d25ffe3ba76c72b73a86da073ec857cc) is distributed under the same MIT license as aac98dc. The diff changes five C files and introduces no binary assets. Both source pins are built with the same digest-pinned, network-disabled devkitARM image. The workflow checks the generated cartridge against an independently recorded SHA-256, retains the license with the generated public fixture and symbols, and runs identical strict gates. Neither lane uses a personal cartridge or a BIOS image.
