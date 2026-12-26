# Serial EEPROM

The `EEPROM_V` marker is common to 512-byte and 8 KiB devices. Automatic
selection keeps an 8 KiB file and accepts 6-bit commands in its first 512 bytes.
An explicitly configured 512-byte device accepts only 6-bit commands. Hosts
expecting an 8 KiB file will not directly import a 512-byte dump. Do not trim,
overwrite or convert the only copy of a cartridge save.

A valid 14-bit address request locks wide mode for the loaded session. Data
past byte 511 in an imported 8 KiB save also indicates a wide device when any
byte differs from the erased value FF. This prevents a truncated long write
from being interpreted as a valid 73-bit packet after wide access is
established. A completely erased upper area cannot establish width on its own.
A small save padded externally with zeros looks wide to this heuristic.

DMA3 transfers halfwords on the WS2 bus. A 9- or 17-bit read command selects
one block. Its response consumes the selection and begins with four dummy
bits followed by 64 payload bits. A 73- or 81-bit write updates eight bytes
in MSB-first stream order. The core validates the complete packet before
changing the save. A large ROM only selects EEPROM in the last 256 bytes of
WS2. The current DMA implementation commits memory at burst entry. The
programming countdown starts after the final bus interval. It reports busy
through normal halfword polling, without simulating partial programming or
power loss within the chip.

The [GBATEK description](https://mgba-emu.github.io/gbatek/#gbacartbackupeeprom)
estimates 108,368 programming cycles. The
[mGBA 0.10.5 reference](https://github.com/mgba-emu/mgba/blob/26b7884bc25a5933960f3cdcd98bac1ae14d42e2/src/gba/savedata.c#L31)
uses 115,000. A synthetic comparison with both address widths returned four
zero dummy bits and the same payload `CD 12 42 00 FF 01 80 69`. The reference
still reported busy at 108,368. Neither timing estimate is a hardware trace.

State version 12 adds optional selection, width and remaining program time.
Version 11 and earlier snapshots have no pending EEPROM transaction. Older
cores reject version 12. The native `save_state_codec_test` exercises DMA
through the scheduler, both capacities, malformed commands, an address
boundary crossing, raw save reopen and replay of both pending states.
