# DMA data visibility across a Thumb fetch

## Reproduce the probe

Use each unmodified guest in [the public controls](public-suite-controls.md).
Build and run the matching ELF and GBA pair with the toolchain in
`.github/workflows/public-conformance.yml`. Inspect
`llvm-objdump --triple=thumbv4t-none-eabi --disassemble-symbols=dmaPrefetch suite.elf`.
Run `pwsh -File tools/run-mgba-suite.ps1 -Suite misc-edge -FailOnRed`,
then repeat for `dma`, `timers` and `timer-irq`.

The old aac98dc Thumb code writes SP to DMA3SAD at 0800659E, sets up the
destination and starts the transfer at 080065AC. No store initialized
the word at SP. In the [updated guest](https://github.com/mgba-emu/suite/commit/8c97f2c9721e5d5382583dd6a959fba766f75310)
the volatile source is initialized before enabling DMA. At 08006530 an
unmapped LDM normally reads 40034003, the duplicated halfword at PC+4.
The test captures the value before masking register bits. A DMA transfer
between opcode fetch and data read must expose the source word instead.

## Isolation

- f983b9c observed 10002488 for the updated Break and DEAD0000 for Read.
  A transfer during an earlier branch was still visible to the LDM.
  With mGBA 0.10.5 HLE, the same guest observed 10002764 and DEAD0000.
  Its HLE is a comparison point and does not define hardware timing.
- The synthetic `core_session_test` probe runs identical Thumb code with
  DMA3 starting two, six or twenty cycles later. It verifies the written
  destination, next Game Pak fetch waits, pointer writeback and the data
  read. The two-cycle case fails the fetch wait assertion on f983b9c.
- SWI 05 selects the VBlank arguments for SWI 04. Both restore through
  the same HLE path. The previous special return took 515 cycles. A
  trial of 58 cycles everywhere regressed the ARM IWRAM timer suite to
  918/936. Restoring the 57-cycle internal estimate and moving sequential
  cartridge waits from SWI entry to return preserves 936/936. The default
  Thumb ROM case moves two waits, conserving total profile cost.

## Independent phase control

To isolate the loop from BIOS timing, run the updated guest immediately
after its SWI, in Thumb system mode with WAITCNT zero. Point R4 at
03007A88, seed 03000200 with DEAD0000 and program DMA3 with source
03000200, destination 03000300 and CNT A7400001. Vary the first fetch
of 0800651C relative to the start of line 160. Observe R2 when reaching
0800653A and R3 immediately after the final LDM. For
[NanoBoyAdvance](https://github.com/nba-emu/NanoBoyAdvance/tree/55b5cf0ae3d929582ac5bfd486558173502b8354)
the local probe entered via an IWRAM ARM BX to 0800651D, with the
pipeline loaded before the branch. These are emulator controls. No
Nintendo BIOS or physical capture was used.

| First fetch cycle | Engine with both DMA changes, Break | NanoBoyAdvance Break |
|---:|---|---|
| 127 | 10002A0C | 10002A0C |
| 128 | 10002A94 | 10002A94 |
| 129 | 10002A94 | 10002A94 |
| 130 | 10002A94 | 10002B1C |
| 131 | 10002A94 | 10002A94 |

At cycle 129 both observe DEAD0000 on visible line 11. The comparison
also exposes a remaining boundary difference at cycle 130. The two
cores sample individual bus phases differently. Matching the upstream
pair establishes this guest result only. Recheck DMA startup and
pipeline refill boundaries against hardware before asserting cycle
accuracy across arbitrary alignments.

## Integrated replay

The official runner built from a clean archive of 9a221ce produced these
results on e694203 with `-TraceWindow 0 -FailOnRed`.

| Suite | Assertions |
|---|---:|
| Miscellaneous edge cases | 12/12 |
| DMA, including 308 DMA0 assertions | 1244/1244 |
| Timer count-up | 936/936 |
| Timer IRQ | 90/90 |

Running the same executable and miscellaneous input sequence on the
older aac98dc produced 4/12. The [HBlank comparison](hblank-timing.md)
accounts for six failures. Break stayed zero and Read was 428A428A,
the older loop's duplicated Thumb CMP. At this alignment the loop
exhausted its counter before observing a DMA word. The absent source
initializer explains why DEAD0000 is unreliable there. It does not
account for the separate loop timing difference. Keep both failures
visible in the historical control.
