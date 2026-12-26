# Desktop host (`gba-desktop`)

One desktop executable, two modes, one engine. Both modes go through the same
platform-neutral `gba::core::EmulatorRuntime` facade (`include/gba/core/emulator_runtime.hpp`);
no emulation logic lives in the host.

## Build (Windows, MinGW-w64 g++)

```powershell
.\tools\setup-desktop-deps.ps1        # pinned SDL3 3.4.18 devel -> external\SDL3 (gitignored)
cmake -S . -B build/desktop -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH="$PWD\external\SDL3\x86_64-w64-mingw32"
cmake --build build/desktop --config Release
```

The executable lands at `build\desktop\apps\desktop\gba-desktop.exe` and needs
`SDL3.dll` beside it (the smoke scripts copy it automatically). To produce a
self-contained portable ZIP — the exe, every non-system DLL it imports, and
license/attribution files — run:

```powershell
.\tools\package-windows-portable.ps1 -Version 0.1.0
# -> dist\gba-desktop-0.1.0-windows-x64.zip
```

### Build on Linux

Install a C++17 compiler, CMake 3.24 or newer, and the SDL3 development
package. With SDL3 installed in the system prefix, run from the repository root.

```sh
cmake -S . -B build/desktop -DCMAKE_BUILD_TYPE=Release
cmake --build build/desktop --parallel
./build/desktop/apps/desktop/gba-desktop
```

The Linux CI build uses [SDL 3.4.18](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.18).
If you install SDL3 from source into your own prefix, add
`-DCMAKE_PREFIX_PATH=/path/to/sdl-install` to the first command. For native
ROM selection, SDL uses a desktop file chooser such as the file chooser portal
or Zenity. You can also pass the ROM path directly.

## Play mode

```powershell
.\build\desktop\apps\desktop\gba-desktop.exe            # opens a ROM file dialog
.\build\desktop\apps\desktop\gba-desktop.exe D:\ROMs\game.gba
```

Launching with no arguments opens a file picker. Choose a legally obtained
`.gba` image up to 32 MiB with a valid cartridge header. The host accepts
generated homebrew fixtures with a valid fixed header byte and checksum.
From a Linux terminal, for example, run
`./build/desktop/apps/desktop/gba-desktop "/path/to/My Test.gba"`.
To resume a checkpoint at launch, pass both the ROM and `--load-state`, for
example `gba-desktop --rom game.gba --load-state checkpoint.state`. The host
rejects states for a different ROM or save type; keep checkpoints and cartridge
saves outside the repository.

Paths containing spaces are fine (quote them in the shell as usual). The window
shows the engine framebuffer with nearest-neighbor scaling and letterboxing.
The title shows the active ROM, pause state, and mute state. Press F1 for the
keyboard controls while the app is open.

| Input | Action |
| --- | --- |
| Arrow keys / gamepad d-pad | D-pad |
| Z / X (gamepad B / A) | A / B |
| Enter / Backspace | Start / Select |
| A / S | R / L |
| Tab (hold) | Fast-forward |
| P or Space | Pause/resume |
| F5 / F8 | Save / load state (slot 1) |
| F9 | Reset (full re-boot; keeps cartridge save) |
| M | Mute |
| F1 | Show keyboard controls |
| O | Open ROM dialog |
| Drag-and-drop | Open ROM |
| Esc | Quit |

Keyboard and gamepad input are aggregated from independent sources: an idle or
disconnected controller can never cancel a held key, presses from multiple
controllers are OR-combined, and losing window focus releases the keyboard mask
so no button stays stuck.

### Saves and data safety

- `--save-type TYPE` overrides automatic detection for the starting ROM file.
  Accepted values are `auto` (default), `none`, `sram32k`, `flash64k`, `flash128k`,
  `eeprom512`, and `eeprom8k`. For example:
  `gba-desktop --rom game.gba --save-type sram32k` enables SRAM when conflicting
  ROM markers make automatic detection inconclusive. Select the known backup
  hardware for that title. The override also works in headless lab mode and
  requires an explicit ROM path. It survives reset and reopening the original
  file; opening another ROM uses that ROM's automatic detection. `none` disables
  cartridge saving. The selection is a launch option, not a persisted preference.
- Cartridge saves persist to `<rom>.sav` next to the ROM by default. With
  `--save-directory DIR`, the host uses `<rom-sha256>.<save-type>.sav` in DIR.
  Renaming a ROM keeps its managed slot, and identically named ROMs with
  different contents have separate slots. Save states use the same prefix.
  The host imports the save at boot, checks for changes
  about every five seconds of play, and flushes changes when you quit or
  switch ROMs. Games with no cartridge-backed save never create a `.sav`.
- To bring a flat legacy save or a raw `.sav` from another emulator into an
  unused slot, run `gba-desktop game.gba --save-directory DIR --import-save old.sav`.
  Select the save for the exact ROM. Raw files carry no ROM identity. The
  importer checks the selected backup hardware's length, stages a complete
  copy, creates it without replacing an existing slot and verifies readback.
  First writes to unused slots use a same-volume Windows move or a hard link
  on POSIX with exclusive destination creation. Concurrent first writers
  cannot replace each other's data. Later writes compare the current bytes
  with the last version this session observed before replacing them. A
  per-slot `.lock` file coordinates that check with other instances of this
  host. The OS releases the lock on exit or process termination.
  An unchanged session leaves a legacy migration slot empty. If a new game
  has written progress to the managed slot, choose a separate save directory
  to import the legacy copy and retain both histories.
  Take a copy of the `.sav` after quitting to export it. Use `--load-state`
  with the explicit path to open a legacy checkpoint from a flat directory.
- Save states use `.state1` etc. (core `SaveStateCodec` v7 format). Because
  the codec snapshot is self-contained, the host additionally refuses a state
  that was captured from a different ROM or uses a different save type. Headless
  `--load-state` also checks both identities when `--save-type` is explicit;
  it never reinitializes backup memory over the restored save data.
  Snapshots support every selectable backup capacity, including both Flash128K
  banks and their protocol state. The decoder still accepts v3–v6 states with
  their historical hashes, including Flash128K states written before the decoder
  fix. Version 5 added hashes covering every byte of saved IRQ registers and
  wave RAM words; the older formats did not hash their upper bytes. Version 6
  also preserves pending HLE work and its owning IRQ depth. Version 7 saves
  the vertical PPU window latch. Legacy snapshots have only the window edges,
  which the engine uses to reconstruct the latch. A v7-capable build is
  required to load newly written snapshots.
- F5 captures the current machine, then encodes and writes that owned snapshot
  in one background job. A second request reports busy until the first result
  is collected. Completion or failure is reported on stderr. F8 and exit wait
  for the pending save; changing ROM or resetting does not change its captured
  contents or destination. The snapshot format and atomic file replacement are
  the same as for synchronous/headless saves.
- Before a state load would rewind the cartridge battery, the host writes and
  verifies unique `.before-state` copies of the newer bytes. An unsuccessful
  backup leaves the current machine running. Use the raw importer with an
  unused slot to recover a backup.
- Cartridge saves and checkpoints are staged on the destination filesystem and
  committed with one rename. An interrupted process can leave a
  `.gba-save-*` staging directory. The existing save remains intact if the
  rename fails. Power-loss durability has not been verified.
  The host can recover an earlier build's regular `.old` file when the
  corresponding cartridge save or checkpoint is missing. Loading a legacy
  checkpoint leaves the recovery copy in place.
- Switching ROMs (dialog or drag-and-drop) flushes the outgoing cartridge save
  first and *refuses the switch* if that write fails, so unsaved progress can
  never be discarded; a rejected replacement ROM rolls the running session back
  rather than discarding it.
- Reset reboots the ROM already loaded in memory and preserves cartridge data,
  including changes that have yet to be written to disk.
- A corrupt/incompatible `.sav` is copied to `<rom>.sav.rejected` before the
  host starts fresh, so the original bytes are never destroyed. If even the
  backup cannot be created, the host goes fail-closed: cartridge save writes
  are disabled for the session (the window title shows
  `[save writes disabled]`) and the original file is left untouched.
- An empty machine snapshot is never written over a sized save file.
- Corrupt or wrong-ROM save states fail visibly on stderr and leave the running
  game untouched.

### Automation hooks (CI / scripting)

| Flag | Effect |
| --- | --- |
| `--quit-after N` | quit after N presented frames |
| `--frame-timing` | report intervals between SDL presentation calls at exit |
| `--reset-after N` | perform a full reset after N presented frames |
| `--switch-after N` + `--switch-to PATH` | switch to another ROM after N presented frames |
| `--window-screenshot PATH` | capture the presented window to a PNG |

With `--frame-timing`, the host reports the interval count, p95 and p99 upper
bounds rounded up to whole milliseconds, the maximum, and the number longer
than 25 ms. The first presentation has no interval; paused or unloaded periods
are excluded. Intervals are measured after `SDL_RenderPresent` returns and do
not prove the display's physical scanout timing. The histogram has fixed memory;
for a percentile in its 1,000 ms overflow bucket, the maximum is the reported
upper bound. This option is for play mode and cannot be used with `--headless`.

## Headless lab mode (primary verification surface)

```powershell
.\build\desktop\apps\desktop\gba-desktop.exe --headless `
  --rom D:\ROMs\game.gba --frames 600 `
  --input-script .\local\scripts\menu.json `
  --screenshot-frame 60 --screenshot-output build\lab\shots `
  --frame-hash --audio-hash --state-hash `
  --artifact build\lab\run.json
```

Headless runs are never wall-clock throttled. Key flags: `--frames`,
`--max-steps-per-frame`, `--input-script` (JSON events `{frame, button, state}`),
`--screenshot-frame` (repeatable) + `--screenshot-output`, `--frame-hash` (CRC32s
sampled every 30 frames + final), `--audio-hash`, `--state-hash`,
`--save-state`/`--load-state` (round-trip verified), `--artifact` (versioned JSON,
schema_version 1).

The artifact records engine commit + build type, ROM sha256/size/save type, stop reason,
unsupported-instruction/fetch-failure counters, framebuffer CRC32, audio
sample count/hash/underruns, final state hash, and wall-clock timing
(excluded from all hashes). Exit code is non-zero on unsupported/fetch/step
failures, so scripts and CI can gate on it.
Loading a state always verifies that its embedded ROM matches `--rom`, including
automatic save-type mode, so artifacts cannot identify a ROM that was not run.

Incomplete frame budgets stop at the first unfinished frame, report
`frame_budget_exhausted`, and exit 1. The final PC always comes from the CPU.
The performance object includes completed FPS and p50/p95/p99/maximum frame
step durations, plus the number of steps over 16.67 ms. Step timing excludes
host hashing and PNG output; total elapsed time includes them. Intermediate
full-machine hashes are not computed; the final hash is retained.

Both SDL presentation and PNG capture interpret the core's native GBA 15-bit
color layout (red in bits 0–4), preserving framebuffer hashes in that layout.

For repeated local scripted runs with resource samples, input/binary provenance
and determinism checks, use `tools/run-rom-playthrough.ps1 -RomPath <path>`.
Add `-LoadState <checkpoint>` to repeat from a saved state and `-SaveState` to
retain a final state per run. The helper copies the starting state and records
SHA-256 hashes; keep its local output private because states contain game data.
See [the Emerald campaign](emerald-performance-campaign.md) for the measurement
protocol and current results. A headless timing result does not verify SDL
presentation or audio smoothness.

Input script format:

```json
{
  "events": [
    { "frame": 60, "button": "START", "state": "down" },
    { "frame": 62, "button": "START", "state": "up" }
  ]
}
```

## CI and local verification

`.github/workflows/ci.yml` runs a `desktop-host` job on Linux + Windows: pinned
SDL3, CMake Release build, then:

- `tools/run-desktop-smoke.{ps1,sh}` — synthetic legal ROM (never committed),
  two headless runs, asserts completion + bit-identical determinism.
- `tools/run-desktop-save-smoke.{ps1,sh}` — cartridge-save restart persistence,
  reset preservation, no spurious empty `.sav`, rejected-save preservation,
  fail-closed behaviour when a rejected save cannot be backed up, ROM-switch
  refusal while the save flush fails, defective-ROM switch surfacing exit 3
  with the outgoing save flushed, and crash-orphan (`.sav.old`) recovery.
- `tools/run-desktop-interactive-smoke.{ps1,sh}` — drives the *interactive* SDL
  host under the dummy video/audio drivers and asserts the captured window
  contains real (nonuniform) graphics, then checks that an undefined-instruction
  ROM exits non-zero.

The synthetic fixtures are generated by `tools/make-synthetic-rom.py`; PNG
content is checked by `tools/check-png-nonuniform.py`. No proprietary ROMs,
BIOS files, or private saves are used or committed.

## Known state

- The Pokemon Emerald uniform-black regression (issue #15) introduced by
  `6785fcc` was diagnosed in PR #14 and **fixed in PR #17** (PPU windowing
  bypass when no window is enabled). It is historical, not current.
- ARM and Thumb branches to self are covered by the regression merged in PR #20.
- mGBA `misc-edge` and `timing` conformance gaps remain (see
  `docs/open-issues-status.md`); they do not block desktop play.

## Remaining limitations

- CI still verifies the interactive host under dummy video/audio drivers. A
  real Windows display/audio qualification was performed manually on the
  development machine (2026-10-08: windowed rendering at ~60 fps from the
  extracted portable ZIP, save/restart/switch/reset/orphan-recovery lifecycle,
  20-minute/72,000-frame sustained run with zero audio underruns); physical
  gamepad testing was not performed (no controller connected), and audible
  audio / hands-on keyboard qualification remains with the user.
- Save-state and cartridge-save behaviour is verified through synthetic fixtures
  and unit tests; no general retail ROM compatibility is claimed. One local stock-Emerald boot smoke is documented in `docs/evidence/2026-11-18-emerald-boot.md`.
- Reset-preserves-cartridge-save is implemented in the desktop host, because the
  core `CoreSession::reset()` clears the game pak. Any other host (e.g. Android)
  must apply the same policy to be equivalent.
- Adjacent raw saves are associated by path. Keep the ROM and its adjacent
  save together when moving or replacing files. `--save-directory` can bind
  managed saves to the exact ROM bytes and hardware type.
- ROMs with conflicting save-family markers (`detect_game_pak_save_type()`
  returns `nullopt`) are treated as having no cartridge save: the host neither
  loads nor writes a `.sav` for them in automatic mode. Resolve conflicting
  save-family markers with `--save-type` when the title's backup hardware is known.
- A failed cartridge save is retried on the next flush interval. If quitting
  fails to save your progress, choose **Keep playing**, free disk space or
  restore write access, and try again. An unreadable existing file or a save
  updated by another session is preserved. Reload to observe that file, or
  move it to a safe location before retrying with this session's progress.
  Scripts using `--quit-after` exit with
  status 3 when cartridge progress could not be saved.
  If the system cannot show a dialog, the title bar displays the error. Esc
  retries the save, and Shift+Esc explicitly quits without saving.
