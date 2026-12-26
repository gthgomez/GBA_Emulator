"""Exercise desktop save failures and restart recovery using generated ROMs."""

import argparse
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def run(host, *args):
    return subprocess.run([host, *map(str, args)], capture_output=True,
                          text=True, timeout=30)


@contextmanager
def running_host(log, host, *args):
    with log.open("w") as stderr:
        process = subprocess.Popen([host, *map(str, args)], stderr=stderr)
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)


def require(condition, details):
    if not condition:
        raise AssertionError(details)


def wait_for_log(process, log, message):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline and process.poll() is None:
        if message in log.read_text():
            return
        time.sleep(0.05)
    raise AssertionError(f"did not observe {message!r}\n{log.read_text()}")


def managed_save_safety(host, root, rom):
    saves = root / "managed"
    saves.mkdir()
    raw = saves / f"{rom.name}.sav"
    legacy = b"\x44" * 32768
    raw.write_bytes(legacy)
    imported = run(host, "--rom", rom, "--save-directory", saves, "--import-save", raw,
                   "--quit-after", 2)
    require(imported.returncode == 0 and "imported and verified cartridge save" in imported.stderr,
            imported.stderr)
    first = saves / f"{hashlib.sha256(rom.read_bytes()).hexdigest()}.sram32k.sav"
    require(first.read_bytes() == b"\x45" + legacy[1:], "imported save did not reach the game")

    repeated = run(host, "--rom", rom, "--save-directory", saves, "--import-save", raw,
                   "--quit-after", 2)
    require(repeated.returncode == 3 and "needs an unused save slot" in repeated.stderr,
            repeated.stderr)
    require(first.read_bytes() == b"\x45" + legacy[1:], "repeat import replaced live data")

    duplicate = root / "another" / rom.name
    duplicate.parent.mkdir()
    duplicate.write_bytes(rom.read_bytes() + b"\x00" * 4)
    second = saves / f"{hashlib.sha256(duplicate.read_bytes()).hexdigest()}.sram32k.sav"
    invalid = root / "invalid.sav"
    invalid.write_bytes(b"too short")
    rejected = run(host, "--rom", duplicate, "--save-directory", saves, "--import-save", invalid,
                   "--quit-after", 2)
    require(rejected.returncode == 3 and "raw save unreadable or incompatible" in rejected.stderr,
            rejected.stderr)
    require(not second.exists(), "invalid import created a slot")
    fresh = run(host, "--rom", duplicate, "--save-directory", saves, "--quit-after", 2)
    require(fresh.returncode == 0 and second.read_bytes()[:1] == b"\x00", fresh.stderr)
    require(raw.read_bytes() == legacy, "a duplicate display name changed the legacy raw save")

    renamed = root / "renamed.gba"
    renamed.write_bytes(rom.read_bytes())
    resumed = run(host, "--rom", renamed, "--save-directory", saves, "--quit-after", 2)
    require(resumed.returncode == 0 and "loaded cartridge save" in resumed.stderr
            and first.read_bytes() == b"\x46" + legacy[1:], resumed.stderr)
    require(second.read_bytes()[:1] == b"\x00", "other ROM's save changed")


def competing_first_write(host, root, rom):
    saves = root / "competing"
    saves.mkdir()
    raw = saves / f"{rom.name}.sav"
    legacy = b"\x6A" * 32768
    raw.write_bytes(legacy)
    target = saves / f"{hashlib.sha256(rom.read_bytes()).hexdigest()}.sram32k.sav"
    log = root / "competing.log"
    with running_host(log, host, "--rom", rom, "--save-directory", saves, "--quit-after", 240) as process:
        wait_for_log(process, log, "legacy raw save at")
        imported = run(host, "--rom", rom, "--save-directory", saves, "--import-save", raw,
                       "--quit-after", 2)
        require(imported.returncode == 0 and "imported and verified cartridge save" in imported.stderr,
                imported.stderr)
        require(process.wait(timeout=10) == 3 and "another session changed the save" in log.read_text(),
                "the concurrent first writer did not report the now occupied slot")
    require(target.read_bytes() == b"\x6B" + legacy[1:] and raw.read_bytes() == legacy,
            "the concurrent first writer replaced the imported save")


def legacy_import_after_visit(host, root, idle_rom):
    saves = root / "legacy-after-visit"
    saves.mkdir()
    raw = saves / f"{idle_rom.name}.sav"
    legacy = b"\x42" * 32768
    raw.write_bytes(legacy)
    options = ["--rom", idle_rom, "--save-type", "sram32k", "--save-directory", saves, "--quit-after", 2]
    visit = run(host, *options)
    require(visit.returncode == 0 and "legacy raw save at" in visit.stderr, visit.stderr)
    require(list(saves.glob("*.sav")) == [raw], "an unchanged visit filled the migration slot")
    imported = run(host, *options, "--import-save", raw)
    destination = saves / f"{hashlib.sha256(idle_rom.read_bytes()).hexdigest()}.sram32k.sav"
    require(imported.returncode == 0 and destination.read_bytes() == legacy and raw.read_bytes() == legacy,
            imported.stderr)


def competing_existing_save(host, root, rom):
    saves = root / "competing-existing"
    init = run(host, "--rom", rom, "--save-directory", saves, "--quit-after", 2)
    require(init.returncode == 0, init.stderr)
    target = saves / f"{hashlib.sha256(rom.read_bytes()).hexdigest()}.sram32k.sav"
    initial = target.read_bytes()
    log = root / "competing-existing.log"
    with running_host(log, host, "--rom", rom, "--save-directory", saves, "--quit-after", 240) as process:
        wait_for_log(process, log, "loaded cartridge save")
        updated = run(host, "--rom", rom, "--save-directory", saves, "--reset-after", 3,
                      "--quit-after", 6)
        require(updated.returncode == 0 and target.read_bytes() == b"\x02" + initial[1:],
                updated.stderr)
        require(process.wait(timeout=10) == 3 and "another session changed the save" in log.read_text(),
                "the stale writer did not report concurrent cartridge progress")
    require(target.read_bytes() == b"\x02" + initial[1:], "the stale writer erased newer progress")


def older_state_preserves_newer_battery(host, root, idle_rom):
    saves = root / "older-state"
    saves.mkdir()
    checkpoint = root / "old.state"
    created = run(host, "--headless", "--rom", idle_rom, "--save-type", "sram32k",
                  "--frames", 2, "--save-state", checkpoint)
    require(created.returncode == 0, created.stderr)
    target = saves / f"{hashlib.sha256(idle_rom.read_bytes()).hexdigest()}.sram32k.sav"
    options = ["--rom", idle_rom, "--save-type", "sram32k", "--save-directory", saves,
               "--load-state", checkpoint, "--quit-after", 2]
    for byte in (0x51, 0x6F):
        newer = bytes([byte]) * 32768
        target.write_bytes(newer)
        resumed = run(host, *options)
        require(resumed.returncode == 0 and "save state loaded" in resumed.stderr, resumed.stderr)
        require(target.read_bytes() != newer, "checkpoint did not restore the old battery")
    backups = {path.read_bytes() for path in saves.glob("*.before-state*")}
    require(backups == {bytes([0x51]) * 32768, bytes([0x6F]) * 32768},
            "loading an older state lost a newer battery generation")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True, type=Path)
    args = parser.parse_args()
    host = args.exe.resolve()
    generator = Path(__file__).resolve().parents[1] / "tools" / "make-synthetic-rom.py"
    os.environ.update(SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")

    with tempfile.TemporaryDirectory(prefix="gba-save-safety-") as directory:
        root = Path(directory)
        rom = root / "progress.gba"
        save = root / "progress.gba.sav"
        subprocess.run([sys.executable, generator, "--kind", "sram", "--output", rom],
                       check=True, capture_output=True, timeout=10)
        managed_save_safety(host, root, rom)
        competing_first_write(host, root, rom)
        competing_existing_save(host, root, rom)
        file_at_directory = root / "no-directory"
        file_at_directory.write_bytes(b"keep this file")
        failed = run(host, "--rom", rom, "--save-directory", file_at_directory,
                     "--quit-after", 12)
        require(failed.returncode == 3 and "unsaved cartridge progress" in failed.stderr,
                f"failed cartridge save reported exit {failed.returncode}\n{failed.stderr}")
        require(file_at_directory.read_bytes() == b"keep this file",
                "save attempt changed the file blocking its destination")

        # The initial boot writes byte 0, then the reset increments it to 1.
        # Observe the periodic flush before killing the process so a successful
        # graceful-exit flush cannot hide a false clean snapshot after reset.
        log = root / "reset.log"
        with log.open("w") as stderr:
            process = subprocess.Popen(
                [host, "--rom", rom, "--reset-after", "10", "--quit-after", "1800"],
                stderr=stderr)
            try:
                deadline = time.monotonic() + 15
                while process.poll() is None and time.monotonic() < deadline:
                    if save.is_file() and save.read_bytes()[:1] == b"\x01":
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("no periodic save of the post-reset progress")
            finally:
                if process.poll() is None:
                    process.kill()
                process.wait(timeout=10)
        resumed = run(host, "--rom", rom, "--quit-after", 12)
        require(resumed.returncode == 0 and "loaded cartridge save" in resumed.stderr
                and save.read_bytes()[:1] == b"\x02",
                f"post-crash restart failed\n{resumed.stderr}")

        # Replace the input file after the first boot. A reset must still
        # reboot the active cartridge and preserve its save memory.
        replacement = root / "replacement.gba"
        subprocess.run([sys.executable, generator, "--kind", "video", "--output", replacement],
                       check=True, capture_output=True, timeout=10)
        legacy_import_after_visit(host, root, replacement)
        older_state_preserves_newer_battery(host, root, replacement)
        active = root / "active.gba"
        active.write_bytes(rom.read_bytes())
        active_save = root / "active.gba.sav"
        active_save.write_bytes(save.read_bytes())
        log = root / "replaced-rom.log"
        with running_host(log, host, "--rom", active, "--reset-after", 120, "--quit-after", 125) as process:
            wait_for_log(process, log, "loaded cartridge save")
            replacement.replace(active)
            require(process.wait(timeout=10) == 0, log.read_text())
        require(active_save.read_bytes()[:1] == b"\x04",
                "reset picked up a replacement ROM from disk")

        # If the user moves an unchanged save while the game is still open,
        # quitting should put back the live copy and preserve the moved one.
        idle_save = root / "active.gba.sav"
        moved_save = root / "moved.sav"
        log = root / "moved-save.log"
        with running_host(log, host, "--rom", active, "--save-type", "sram32k", "--quit-after", 75) as process:
            wait_for_log(process, log, "loaded cartridge save")
            idle_save.replace(moved_save)
            require(process.wait(timeout=10) == 0, log.read_text())
        require(idle_save.read_bytes() == moved_save.read_bytes(),
                "quit lost the live copy of a save moved during play")

        blocked_rom = root / "blocked.gba"
        blocked_rom.write_bytes(rom.read_bytes())
        blocked_save = root / "blocked.gba.sav"
        blocked_save.mkdir()
        moved_blocker = root / "moved-save-directory"
        log = root / "retry.log"
        with running_host(log, host, "--rom", blocked_rom, "--quit-after", 75) as process:
            wait_for_log(process, log, "cartridge save writes are DISABLED")
            blocked_save.rename(moved_blocker)
            require(process.wait(timeout=10) == 0, log.read_text())
        require(moved_blocker.is_dir() and blocked_save.read_bytes()[:1] == b"\x00",
                "save did not recover after the destination became writable")

        slot = root / "progress.gba.state1"
        orphan = slot.with_suffix(".state1.old")
        created = run(host, "--headless", "--rom", rom, "--frames", 2,
                      "--save-state", orphan)
        require(created.returncode == 0 and orphan.is_file(), created.stderr)
        restored = run(host, "--rom", rom, "--load-state", slot, "--quit-after", 2)
        require(restored.returncode == 0 and "save state loaded" in restored.stderr
                and not slot.exists() and orphan.is_file(), restored.stderr)
        resumed_lab = run(host, "--headless", "--rom", rom, "--load-state", slot,
                          "--frames", 2)
        require(resumed_lab.returncode == 0 and orphan.is_file(), resumed_lab.stderr)

        if os.name != "nt":
            untouched = root / "existing.state"
            untouched.write_bytes(b"keep this checkpoint")
            linked = root / "linked.state"
            linked.symlink_to(untouched)
            refused = run(host, "--headless", "--rom", rom, "--frames", 2,
                          "--save-state", linked)
            require(refused.returncode != 0 and untouched.read_bytes() == b"keep this checkpoint",
                    "headless checkpoint write overwrote another file")

    print("desktop_save_safety_check: PASS")


if __name__ == "__main__":
    main()
