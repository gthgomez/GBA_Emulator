# Cartridge clock

A cartridge with the standard `SIIRTC_V` library marker exposes the three-wire
RTC through the Game Pak GPIO data, direction and control halfwords. Other
cartridges keep their ordinary ROM mapping. An RTC starts in 24-hour mode with
the power-loss bit clear. Guest software can read and set the time and date,
change hour format and force a reset. Calendar writes commit only after a full
valid BCD response. The output is latched when the command completes so the
date and time remain consistent if a serial transaction spans midnight.

## Time base and limits

The deterministic runtime entry point `load_rom` starts at 2000-01-01
00:00:00, weekday 6. A host can instead call `AndroidRuntime::load_rom_at`
with a validated calendar on a fresh cartridge launch. Its seven binary
fields are year since 2000, month, day, weekday (Sunday 0), hour, minute and
second. An invalid calendar fails before the previous game is reset.
Unmarked cartridges never gain GPIO hardware. The core reads no host clock.
The compile-time feature flag is `GBA_ANDROID_RUNTIME_HAS_RTC_SEED`.

Each second takes 16,777,216 emulated cycles, including DMA. Pausing freezes
the clock and fast-forward advances it at guest speed. A soft memory reset
keeps the clock. Raw SRAM, Flash and EEPROM contain no clock metadata. A new
host-supplied seed reflects elapsed local time between ordinary cold boots,
but changes made by guest software, extra time gained with fast-forward,
and changes of host time zone can move the next launch's clock relative to
the last save. Compatible full snapshots restore their original calendar,
fraction and serial transfer without resampling civil time.

Clock alarms, IRQ generation, other GPIO peripherals and detection without
the library marker remain open.
No conclusion about a particular game's startup warning follows from a GPIO
transaction alone.

## Verification

Run `android_runtime_test` for cold boot, leap-day rollover, invalid seed
rejection and snapshot replay. Run the native `save_state_codec_test` verifier. It drives the bus directly,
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
