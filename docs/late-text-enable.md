# Late text background enables

## Reproduction

Use either public guest identified in [HBlank timing](hblank-timing.md).
Build it locally with its original expectations, then run the paired oracle.

```powershell
pwsh -File tools/run-mgba-suite.ps1 -Suite video -VideoProbe layer-toggle-2-actual -FailOnRed
pwsh -File tools/run-video-suite-all.ps1 -FailOnRed
pwsh -File tools/run-video-suite-all.ps1 -MaxSteps 1 -FailOnRed
```

The last command must fail all seven pairs before reaching their probes.
Inspect both timed captures in the result directory. Require 160 supported
lines on each side. The ordinary end-of-run framebuffer can miss mid-frame
register changes.

## Observations

At engine f983b9c the aac98dc guest differed at 16 of 38,400 pixels. Both
errors covered columns 0–7, on lines 65 and 146. The public
[guest](https://github.com/mgba-emu/suite/blob/aac98dca785eaec3932af217aa658275737a8ed8/src/video.c#L432-L675)
uses a repeated text tile. Its expected prefixes agree with the previously
enabled tile row in each case, with two transparent leading pixels on line
65. The previous pipeline rendered both from current VRAM.

With the new timing and fetch history, the local aac98dc suite passes all
seven paired oracles. A one-step run rejects all seven. The timed Layer
Toggle 2 actual and expected hashes both equal `13271459168318505049` on
aac98dc and e694203. The latter was checked separately with the same
runner input sequence. These results describe those public builds.
[Upstream issue 27](https://github.com/mgba-emu/suite/issues/27) reports
disagreement with a physical setup.

## Model and limits

A Thumb register shift incurs an internal cycle. With cartridge prefetch off,
the next opcode fetch starts a nonsequential access. The model charges
IntrWait IRQ acceptance before entering the handler and deducts it once
from the return budget upon acknowledgment. DISPCNT writes take effect in
the store data phase. The two observed writes land at cycles 47 and 37.
These agree numerically with an isolated IRQ replay on NanoBoyAdvance,
whose checkpoints are post-instruction. The replay used a synthetic ARM
exception stub and the public guest dispatcher. It was not a full guest boot.

The text map schedule follows a request every eight dots with a per-layer
offset and fine scroll, consistent with
[NanoBoyAdvance](https://github.com/nba-emu/NanoBoyAdvance/blob/55b5cf0ae3d929582ac5bfd486558173502b8354/src/nba/src/hw/ppu/background.inl)
and [Mesen2](https://github.com/SourMesen/Mesen2/blob/b9fa69ddc6d0a331fb103fdb5eef6904305703c2/Core/GBA/GbaPpu.cpp).
The scanline renderer approximates the retained row with the last aligned
right-edge fetch and estimates the live gate one dot before palette
selection. The repeated tile cannot uniquely identify the retained source.
A real-hardware probe varying the final tile independently of the first,
fine scroll and enable cycle would discriminate these models. Multiple
toggles, midline scrolling and VRAM writes between individual fetches
remain outside this approximation.

Save-state v13 retains the pending enables and tile palette indices.
Earlier snapshots start with empty fetch history. The codec regression
checks a flipped, banked tile distinct from its neighbors, VRAM overwrite,
live palette changes, fine scroll, corrupt history, replay and older clock
extensions. A trial changing failed ARM condition timing also required
correcting immediate operand timing. It retained the 2,020 general timing
assertions but regressed interrupt-sensitive suites, so those ARM changes
remain separate work.
