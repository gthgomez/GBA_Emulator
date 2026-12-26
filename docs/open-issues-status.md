# Open Issues Status

The latest measured results are below. The dated entries that follow preserve
historical results and branch discussions.

## 2026-12-01 integration checks

- The source-built public ROM with SHA-256
  `073ac37db89b791a589ec93853074043b31d0c931f43f4a69afa7319248ec8bb`
  gave **130/130** I/O, **1956/2020** timing, **4/12** misc edge and all ten
  previously passing numeric suites. All 64 timing failures are near-immediate
  DMA/timer probes with an expected value of two cycles. The engine currently
  drains the entire immediate DMA at the end of the enabling instruction. DMA
  startup and CPU bus ownership need to be traced at the access boundary.
- The timed vertical window latch adds the offscreen-reset match for **4/7**.
  VCOUNT hits 227 on the last hidden line. It never reaches 228, so a window
  whose end is set to 228 stays open across the frame wrap. The remaining
  mismatches are both layer-toggle probes and OAM update delay. The one-step
  control still returns **0/7**. [Hosted evidence](https://github.com/gthgomez/GBA_Emulator/actions/runs/46774011268)

- Native Windows, MinGW 12.2.0. All 36 verifiers and the core benchmark checksums
  passed on the renderer baseline plus the Thumb fix. The I/O verifier ran all
  130 cases at each of two Thumb word alignments.
- The locally retained suite ROM with SHA-256
  `1bc2cfa7613a5fb8e1e04eaac751b8fc996b9f07ff676ef0420f7b65aea3aa49`
  gave 130/130 on `0d59523f6254` and the integrated engine. The 51/130 result
  below belongs to a different ROM build of the pinned suite source.
- The strict video runner returned RED 0/7 with `-MaxSteps 1`. The summary and
  individual probe results went into a fresh run directory.
- Review identified a layer-toggle false pass in the earlier harness. Both
  captures stopped at step 6,909,637, before the expected-view input, and
  reported the same machine hash. The old scanline field was a single-state
  re-render. The replacement identifies the guest test callback from the suite
  ROM and checks the guest's actual/expected navigation marker while collecting
  all 160 scanlines. Earlier green summaries require requalification.
- The resulting timed gate reported **3/7** on the retained fixture. Basic
  Mode 3, Basic Mode 4, and degenerate OBJ matched. Both layer-toggle cases,
  OAM update delay, and window offscreen reset reached their separate guest
  routines and returned different timed frame hashes on that baseline. The
  one-step control returned **0/7**.
- Windows consumes the runtime source list in `cmake/GbaCoreSources.cmake`.
  The Android host uses it when building against this revision. The desktop build adds its three local
  verification sources. The public conformance workflow builds the pinned MIT
  fixture and publishes textual results for numeric and timed video checks.

## 2026-11-19 rerun

- Baseline engine `e92389fbe8c1` passed 36/36 local verifiers. The branch-to-self
  correction is already merged ([PR #20](https://github.com/gthgomez/GBA_Emulator/pull/20)).
- The pinned [MIT suite source](https://github.com/mgba-emu/suite/tree/aac98dca785eaec3932af217aa658275737a8ed8)
  was built unmodified with devkitARM 15.2.0 from the documented toolchain image.
  This build's ROM SHA-256 is `f2b5c28b4a98df8a31c68bf9c77c2170d89649e77ea38766627834479a1e7ef7`.
  The build differs from the older ROM hash in the external fixture notes.
- `io-read` reproduced **51/130** on baseline. The ROM's LDRH is at
  `0x0800207E` with a branch immediately following it. The open bus returned that
  branch for 79 reads. With the Thumb halfword fix the same ROM gives **130/130**,
  and the native regression covers both instruction alignments.
- `misc-edge` gives **4/12**. The eight failures are DMA Prefetch Break and Read,
  H-blank bit start Hblank, and Flips 1, 3, 4, 5, and 6. The fixture source's
  pass/fail comparison is sound, but it passes values to its diagnostic printer
  in reverse order.
- `timing` gives **1956/2020**. Its 64 failures are the Trivial and Short DMA
  groups across 16/32-bit transfers, cartridge source/destination combinations,
  and four ARM/Thumb execution modes. Both remaining numeric gaps are open.
- `memory`, `timers`, `timer-irq`, `shifter`, `carry`, `multiply-long`,
  `bios-math`, `dma`, `sio-read`, and `sio-timing` pass. The then-current video
  runner reported **7/7**. The current `-Suite all` invocation covers numeric
  suites. Run the dedicated video command for the seven named probes.

Rebuild the fixture with `tools/build-mgba-suite.ps1` and run
`tools/run-mgba-suite.ps1 -Suite io-read` or the named numeric suites. Run
`tools/run-video-suite-all.ps1` for the seven dedicated comparisons.

## Claims Policy

| Claim | Allowed? |
| --- | --- |
| Legal mGBA Game Boy Advance Test Suite (locally built ROM) | Yes, with artifacts |
| Thirteen upstream suite targets at `pass=total` | Yes, when matrix is GREEN |
| Seven deterministic video oracle probes | Yes, as bounded framebuffer evidence |
| Retail/commercial GBA game compatibility | **No general claim** (one local Emerald boot smoke, 2026-11-18) |
| BIOS bundled or full hardware fidelity | **No** |

## Closed (Jun 2026)

### Workstation core gates

- `tools/run-core-tests.ps1` — all local C++ verifiers pass.
- `tools/run-core-benchmarks.ps1` and `tools/check-core-performance-regression.ps1` — synthetic performance gate passes (Jun 2026 calibrated ceilings).
- `tools/check-release-readiness.ps1` — release governance wording gate passes.

### mGBA public suite regression baseline

**2026-08-14 REGRESSION — `misc-edge` only.** The 2026-06-01 matrix (below) was GREEN, but
the 2026-08-14 run (`build/test-results/credibility-matrix-20260814-210843-10140.json`,
first valid pwsh-7 run since June) reported `io-read` and `misc-edge` as RED and the
`video` target as **missing**.

> **Doc corrections (2026-09-12):**
> - `io-read` is **GREEN 130/130**. Re-running the pinned suite (`aac98dca`) gives
>   130/130 on both `main` and the HBlank branch, and a direct CPU probe confirms the
>   values (write-only/INVALID registers → open bus `0xDEAD`; BG0CNT→`0xDFFF`,
>   WININ/OUT→`0x3F3F`, BLDCNT→`0x3FFF`, BLDALPHA→`0x1F1F`). The previously recorded
>   root cause was self-contradictory (the pipeline-open-bus fallback *is* what yields
>   `0xDEAD`). The contract is now locked natively by
>   `tests/io_read_open_bus_test.cpp` (130/130). The 2026-08-14 `io-read` figure is
>   treated as a stale/mis-built artifact.
> - The `video` target is **absent from the matrix by design**
>   (the default `-Suites` list in `tools/run-credibility-matrix.ps1:5-7` omits it;
>   note `tools/mgba-suite-green-baseline.json` lists `"video"` in `green_suites` even
>   though its notes treat it as outside the baseline); the 7 oracle probes
>   are verified separately via `tools/run-video-suite-all.ps1` and are GREEN.
>
> `misc-edge` remains the only genuinely measured regression (6/12, 2026-08-14). PR #6
> ("misc-edge HBlank flag start-cycle", merged 2026-09-12) landed investigation + groundwork
> only; no post-merge `misc-edge` rerun exists, so its current state is UNKNOWN.
>
> **Post-#6 timer/timing UNKNOWN (2026-09-29).** PR #6's scheduler/timer batching is merged
> to `main`. Open PR #8 (`fix/timer-tick-regression`, head `e1e0f99`) reports it regressed
> `timers` (576/936), `timer-irq` (69/90), `sio-timing` (0/4) and `timing` (1946/2020)
> relative to the #6 parent. PR #8 is **not merged** and no rerun of these suites on current
> `main` is on record, so the `GREEN` cells below for those suites are last-measured states
> from before 2026-09-12 and must not be read as a certification of current `main`. Do not
> label these regressions resolved until PR #8 merges or a fresh matrix run exists.

| Target | Pass/total (2026-06-01 baseline) | Last measured |
| --- | --- | --- |
| `memory` | 1552/1552 | GREEN |
| `io-read` | 130/130 | **GREEN 130/130** (re-verified 2026-09-12; 2026-08-14 "RED 51/130" disproven) |
| `bios-math` | 615/615 | GREEN |
| `dma` | 1256/1256 | GREEN |
| `shifter` | 140/140 | GREEN |
| `carry` | 93/93 | GREEN |
| `multiply-long` | 72/72 | GREEN |
| `timer-irq` | 90/90 | UNKNOWN on current main (open PR #8 reports 69/90 post-#6); last measured GREEN pre-2026-09-12 |
| `timers` | 936/936 | UNKNOWN on current main (open PR #8 reports 576/936 post-#6); last measured GREEN pre-2026-09-12 |
| `timing` | 2020/2020 | UNKNOWN on current main (open PR #8 reports 1946/2020 post-#6); last measured GREEN pre-2026-09-12 |
| `sio-read` | 90/90 | GREEN |
| `sio-timing` | 4/4 (four SKIPPED no-peer multiplayer cases) | UNKNOWN on current main (open PR #8 reports 0/4 post-#6); last measured GREEN pre-2026-09-12 |
| `misc-edge` | 12/12 | **RED 6/12** (H-blank bit start Hblank, 2026-08-14); PR #6 groundwork merged 2026-09-12, no rerun since — current state UNKNOWN |

Harness aliases (not in the regression baseline file, but green in the credibility matrix):
`loadstore`, `ldmia`, `stmia`.

### Video oracle evidence

Seven **video_oracle_alias** rows reach `video_probe` with `video_oracle_comparison: match`
(actual vs expected frame hash). These do **not** mark the upstream interactive `video` suite
green:

| Alias | Probe |
| --- | --- |
| `video-basic-mode-3` | `basic-mode-3-actual` |
| `video-basic-mode-4` | `basic-mode-4-actual` |
| `video-degenerate-obj` | `degenerate-obj-actual` |
| `video-layer-toggle` | `layer-toggle-actual` |
| `video-layer-toggle-2` | `layer-toggle-2-actual` |
| `video-oam-update-delay` | `oam-update-delay-actual` |
| `video-window-offscreen-reset` | `window-offscreen-reset-actual` |

### Android dev shell (sibling `GbaEmulatorAndroid`)

- C bridge API and workstation tests (`android_core_bridge_test`, `android_runtime_test`).
- Compose shell, CMake `libgbaemulator.so`, package `com.gba.emulator.shell`.
- JNI: `GbaCoreBridge` (bridge) + `GbaRuntimeBridge` (`step_frame`, RGB565 framebuffer,
  `stop_reason`, audio batch counts).
- UI: bridge + runtime self-tests, SAF **Open ROM** (`ACTION_OPEN_DOCUMENT`), `EmulatorSession`,
  `GameScreen` frame loop, `TouchGameControls` overlay.
- Map: `docs/android-integration-plan.md`, `docs/android-rom-play-roadmap.md`,
  `GbaEmulatorAndroid/PROJECT_CONTEXT.md` (sibling checkout `../GbaEmulatorAndroid`; not linked because the path resolves only on a side-by-side local clone).

### Device evidence (P0 synthetic)

- Dated artifact: [`docs/evidence/2026-06-03-android-device-soak-synthetic-pass.md`](evidence/2026-06-03-android-device-soak-synthetic-pass.md)
  — bridge + runtime self-test PASS criteria and adb replay steps (no ROMs in git).
- **Controlled external beta** remains blocked for audio output, save-state UX on device, and
  long thermal soak until follow-up artifacts exist.

### Governance

- Fixture licensing registry and unsupported-claim scanning (local).
- Controlled-beta rollback/recovery plan documented in `docs/controlled-beta-readiness.md`.

## Remaining

### Controlled beta blockers

| Blocker | Owner hint | Doc |
| --- | --- | --- |
| P0 synthetic device soak | Android | **PASS** — [`evidence/2026-06-03-android-device-soak-synthetic-pass.md`](evidence/2026-06-03-android-device-soak-synthetic-pass.md) |
| Audible Oboe/AAudio on device | Android | **FAIL** — [`evidence/2026-08-14-android-device-soak-p1-emerald-wireless.md`](evidence/2026-08-14-android-device-soak-p1-emerald-wireless.md): audible but choppy; 2,787 underruns @ frame 60, 710,778 after restart |
| Process lifecycle pause + save flush on stop | Android | PARTIAL — force-stop + relaunch clean (2026-08-14); lock/unlock does not recover a stalled presentation loop |
| Save import/export + save-state on device | Android | BLOCKED — workstation codec only; in-game save not reached on device (1.4 fps play) |
| Frame-cycle pacing + 10+ min thermal soak | Android / core | **FAIL** — 1.4–2 fps → full stall (0 presents), `coreUnderruns=0`; thermal unmeasured |

**Controlled external beta stays BLOCKED** until audio, durable saves, and measured pacing/thermal
artifacts exist — not merely synthetic self-test PASS.

### Accuracy / engine

| Area | Status | Notes |
| --- | --- | --- |
| Branch-to-self (`B #-8`, `0xEAFFFFFE`) | **FIXED in PR #20** | A branch whose target is the branch's own address (PC+8-8) runs away instead of looping; a branch-to-previous-instruction loop (`0xEAFFFFFD`) loops correctly. Reproduced deterministically on `main` for both ARM (`0xEAFFFFFE` — the scheduler forces the PC to fetch+4 each step) and Thumb (`0xE7FE`). Root cause: `CoreScheduler` decides "the instruction did not advance the PC" by comparing the PC to the fetch address, which a *taken* branch-to-self also satisfies, so the taken branch is rewritten into a fallthrough; the same comparison exists on both the ARM and Thumb step paths. Fix (routing a taken branch-to-self through the existing taken-branch/pipeline-refill machinery) is prepared as a separate core PR with a regression test. Real games use `b .` for idle loops, so this is a genuine CPU/scheduler correctness gap. The fixture avoids it for now. |
| Save-type detection with conflicting markers | **RESOLVED on desktop via explicit override (2026-10-10)** | Automatic detection remains conservative: conflicting save families return `nullopt`. Desktop play and lab modes accept `--save-type auto\|none\|sram32k\|flash64k\|flash128k\|eeprom512\|eeprom8k` for the starting ROM file. Persistence uses the configured type; reset preserves it, another ROM does not inherit it, and save-state type mismatches are refused. The synthetic save-lifecycle smoke covers restart, reset, incompatible-save preservation, and switching. Override selection is provided by the desktop host. |
| Upstream `video` suite | Absent from matrix **by design** (reconciled 2026-09-12) | the default `-Suites` list in `tools/run-credibility-matrix.ps1` omits it (interactive video emits no `END pass=total`); the 7 oracle aliases are verified separately via `tools/run-video-suite-all.ps1` (last run 2026-06-05; no newer rerun on record) |
| Additional video tests | Open | Beyond the seven oracle aliases |
| CPU pipeline / Thumb coverage | Partial | See `docs/production-engine-roadmap.md` |
| PPU/APU hardware completeness | Seed-level | Renderer/mixer seeds, not full hardware |
| Save-state on disk / migration UX | Bounded codec only | No production persistence promise |
| Flash128K save-state decoding | **RESOLVED (2026-10-10)** | The v3 decoder incorrectly capped backup storage at the 64 KiB bus aperture, rejecting valid two-bank Flash128K snapshots and preventing desktop rollback after a rejected ROM switch. It now accepts up to 128 KiB while retaining exact protocol-size and hash validation and transactional rejection. Core regressions cover every backup type, both banks, selected bank, ID mode, pending program commands and malformed payloads; desktop regressions cover guarded play-mode restore, failed-switch rollback and automatic/explicit headless save/resume. The wire format is unchanged, including compatibility with previously written Flash128K states. |
| BIOS | No bundle | HLE enabled on Android/runtime `load_rom` (`configure_for_game_boot`); RegisterRamReset SWI 0x01 HLE; no retail BIOS file execution |

### Android product path

| Item | Status |
| --- | --- |
| JNI + `AndroidRuntime` frame loop / `SurfaceView` RGB565 present | **Implemented** (`GbaRuntimeBridge`, `GameScreen`, `GameViewportSurfaceController`) |
| SAF ROM import (`OpenDocument`) | **Implemented** (`GbaEmulatorScreen`); cartridge save + save-state export/import via SAF — see rows below |
| Touch input overlay | **Implemented** (`TouchGameControls`) |
| `stop_reason` / audio batch counts via JNI | **Implemented** (counts + Oboe playback path) |
| Oboe playback (`ApuAudioEngine`) | **Implemented** — hardware output verified 2026-08-14; quality currently **FAIL** (underrun storm: 2,787 @ frame 60, 710,778 after restart) |
| Presentation | **Implemented** (`SurfaceView` + `Canvas.drawBitmap`); GLES not implemented |
| Cartridge save + save-state SAF UX | **Implemented** (`SaveRepository` + `CreateDocument`/`OpenDocument` flows); on-device round-trip verification still required |
| Process-wide pause / thermal soak | Not recorded |

### Explicit non-goals (until evidence exists)

- Broad commercial-ROM compatibility claims (the documented local boot smoke is not a compatibility claim).
- App-store readiness or public superiority claims.
- Device thermal/audio/frame pacing without measured artifacts.

## Verification Commands

```powershell
# Full matrix (suites + video oracles + performance)
.\tools\run-credibility-matrix.ps1

# Regression-only (13 baseline suites + performance)
.\tools\run-credibility-matrix.ps1 -FailOnRegression

# Core verifiers
.\tools\run-core-tests.ps1
```

## Related Documents

- `docs/controlled-beta-readiness.md` — beta gate checklist
- `docs/mgba-suite-test-results.md` — historical suite run log
- `docs/android-integration-plan.md` — Android module map
- `docs/production-engine-roadmap.md` — engine phase plan
- `docs/benchmark-comparison-roadmap.md` — credibility matrix goals
