# Cartridge clock

A cartridge with the standard `SIIRTC_V` library marker exposes the three-wire
RTC through the Game Pak GPIO data, direction and control halfwords. Other
cartridges keep their ordinary ROM mapping. An RTC starts in 24-hour mode with
the power-loss bit clear. Guest software can read and set the time and date,
change hour format and force a reset. Calendar writes commit only after a full
valid BCD response. The output is latched when the command completes so the
date and time remain consistent if a serial transaction spans midnight.

## Time base and limits

A fresh cartridge starts at 2000-01-01 00:00:00, weekday 6. One second elapses
per 16,777,216 emulated cycles, including DMA. Pausing freezes this clock.
Fast-forward advances it at guest speed. A soft memory reset keeps the clock.
Loading a ROM afresh starts a new clock. Raw SRAM, Flash and EEPROM saves
contain no host metadata. Use a compatible full state to resume the previous
clock. An in-game time-based event could stop progressing after a fresh
cartridge launch if the saved date is ahead of this initial date.

A host clock binding, elapsed time while closed, clock alarms, IRQ generation,
other GPIO peripherals and detection without the library marker remain open.
No conclusion about a particular game's startup warning follows from a GPIO
transaction alone.

## Verification

Run the native `save_state_codec_test` verifier. It drives the bus directly,
including duplicate low clock writes, a leap day, 12-hour PM, invalid input,
mid-transaction replay, corruption and a legacy snapshot. State version 11
adds a GPIO extension after the original display payload. Versions 3–10 are
readable with a fresh clock. Older decoders reject version 11. Keep previous
states separately when downgrading.

The [GBATEK RTC description](https://mgba-emu.github.io/gbatek/#gbacartrealtimeclockrtc)
places PM in hour bit 7 and refers to the DS rule for 24-hour PM. Consequently
23:59:59 reads as `A3 59 59`. The
[mGBA 0.10.5 implementation](https://github.com/mgba-emu/mgba/blob/26b7884bc25a5933960f3cdcd98bac1ae14d42e2/src/gba/cart/gpio.c#L289-L299)
returns `23 59 59` without PM. Keep this discrepancy visible until a hardware
trace settles it.
