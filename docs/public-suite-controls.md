# Reading the two public hardware controls

Use the same toolchain and compare individual guest assertions. All thirteen numeric suites and seven paired video probes run on each pin. Each pin must also reject all seven truncated one-step attempts. A green native CI job cannot establish these results.

| Upstream | Generated suite.gba SHA-256 |
| --- | --- |
| [aac98dc](https://github.com/mgba-emu/suite/tree/aac98dca785eaec3932af217aa658275737a8ed8) | 073ac37db89b791a589ec93853074043b31d0c931f43f4a69afa7319248ec8bb |
| [e694203](https://github.com/mgba-emu/suite/tree/e6942030d25ffe3ba76c72b73a86da073ec857cc) | 446757bc15ec7a5379be3bf443580941e54d584bbda47d2453a264d6be2120ed |

The original GCC 15.2 build omits initialization of the DMA Prefetch source word. It also tests one specific instruction encoding. The [upstream change](https://github.com/mgba-emu/suite/commit/8c97f2c9721e5d5382583dd6a959fba766f75310) makes the source volatile, masks register bits and changes the loop layout. The expected break address consequently differs. Always compare the observed value against the matching guest and executable symbols.

The [modern-compiler HBlank correction](https://github.com/mgba-emu/suite/commit/a58437f320074ae62312bd9f70bf1a8aec96332e) expects a 1232-cycle line interval. The older guest asks for 1233. Additional upstream changes initialize the VRAM data used by the DMA0 address-mask tests and restore aliased store targets. In the new Memory test, ROM store cleanup writes to an address masked by 0x07FFFFFF. A CPU store to the BIOS aperture must retire without altering protected bytes. Previously the Thumb STR at 0x080038C2 terminated the guest as unsupported. Preserve raw memory write rejection when checking that repair.

Use the exact workflow in .github/workflows/public-conformance.yml to reproduce. Never patch a guest expectation, supply missing stack data in the host or detect a test by PC. A failed historical assertion remains visible even if the newer build changes the test.
