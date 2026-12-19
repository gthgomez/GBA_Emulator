# HBlank polling and Halt return

## Reproduction

Run `pwsh -File tools/run-mgba-suite.ps1 -Suite misc-edge -TraceFirstFailure -FailOnRed`
after building each guest with the devkitARM container in the public conformance
workflow. Keep both original guests and their expectations intact. Use each
matching ELF to inspect `hblankBit`, for example with
`llvm-objdump --disassemble-symbols=hblankBit --triple=thumbv4t suite.elf`.
A trace immediately before `session.step()` in the runner can record PC, VCOUNT,
line cycle, timer 0 and DISPSTAT between the two Halt calls and the final timer
sample. Count actual instruction fetches only. Pending HLE work can yield with
the same PC before an instruction is fetched.

The builds below used GCC 15.2. The disassembly of `hblankBit` was identical.

| mGBA suite revision | SHA-256 of public guest |
|---|---|
| aac98dca785eaec3932af217aa658275737a8ed8 | 073ac37db89b791a589ec93853074043b31d0c931f43f4a69afa7319248ec8bb |
| e6942030d25ffe3ba76c72b73a86da073ec857cc | 446757bc15ec7a5379be3bf443580941e54d584bbda47d2453a264d6be2120ed |

Upstream [a58437f](https://github.com/mgba-emu/suite/commit/a58437f320074ae62312bd9f70bf1a8aec96332e)
updates the HBlank expectations for modern GCC. [Issue 19](https://github.com/mgba-emu/suite/issues/19)
documents the compiler sensitivity. These are software conformance observations.
They do not establish identical behavior on every physical console or flash cart.

## Timing model

A masked interrupt can wake Halt without entering IRQ. A serviced interrupt
additionally restores six registers from internal RAM before returning to Halt.
The scheduler already charges for the IRQ exception return. The suspended SWI
now accounts for the remaining BIOS work through a resumable HLE work frame.
The 23-cycle estimate follows the [open HLE return sequence](https://github.com/mgba-emu/mgba/blob/26b7884bc25a5933960f3cdcd98bac1ae14d42e2/src/gba/hle-bios.s)
using ARM7 internal memory instruction timings. The two branches take six
cycles total, three dispatch slots take three, the three load-multiple
operations take four, three and five, and two status writes take two. A
serviced IRQ adds eight cycles for its six-register load. This models the
return path only. Raw HALTCNT wake has no SWI work frame.

IWRAM branches and stores keep their ordinary bus costs across a status
transition. In the absence of DMA, the IRQ flags and raster position do not
independently retime timer reads. DISPSTAT is sampled two cycles into the
three-cycle internal Thumb halfword load. Sampling monotonically across a
display edge matters because a later read must not see an earlier state.

## Evidence

On f983b9c the first two timer reads occurred at line cycle 1077. The
correction delays both by the IRQ restore and SWI epilogue. Subsequent
polls have eight-cycle taken loops, except for the ten-cycle final loop.
The first status sample was 0x1B on both builds.

| Timer load PC | VCOUNT | Line cycle | Delta | Fixed cycles + taken polls |
|---|---:|---:|---:|---|
| 03000110 | 160 | 1108 | — | — |
| 03000116 | 161 | 1108 | 1232 | one scanline |
| 0300013A | 162 | 11 | 135 | 31 + 13 × 8 |
| 03000150 | 162 | 1015 | 1004 | 20 + 123 × 8 |
| 03000168 | 163 | 12 | 229 | 21 + 26 × 8 |
| 0300017C | 163 | 1015 | 1003 | 19 + 123 × 8 |
| 03000190 | 164 | 10 | 227 | 19 + 26 × 8 |
| 030001A8 | 164 | 1021 | 1011 | 21 + 99 × 10 |

| HBlank comparison | Start | Period | Flip 1 | Flip 2 | Flip 3 | Flip 4 | Flip 5 | Flip 6 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| aac98dc expects | 0x1B | 1233 | 133 | 1004 | 228 | 1004 | 228 | 1013 |
| e694203 expects | 0x1B | 1232 | 135 | 1004 | 229 | 1003 | 227 | 1011 |
| f983b9c on e694203 | 0x1B | 1232 | 170 | 1004 | 227 | 1005 | 227 | 1013 |
| Revised scheduler | 0x1B | 1232 | 135 | 1004 | 229 | 1003 | 227 | 1011 |

Negative control with the former late HBlank IWRAM store discount restored
produced 228 and 226 on flips 3 and 5. Both disagree with e694203. The old
guest also requires 228 on flip 3, which cannot equal 21 plus an integer
multiple of eight. Keep its mismatches visible. The DMA assertions in the
same menu are a separate qualification.
