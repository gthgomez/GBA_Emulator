// Verifies the host-side save-data safety helpers used by the SDL desktop
// frontend: atomic replacement, rejected-save preservation, and save-path
// derivation. Uses only temporary files and synthetic content; never touches
// a real cartridge save.
//
// The helper header is SDL-free (apps/desktop/desktop_persistence.hpp), so
// this runs as a plain headless g++ verifier like the core tests.

#include "../apps/desktop/desktop_persistence.hpp"
#include "../apps/desktop/async_save_writer.hpp"

#include <cstdint>
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "test_helpers.hpp"

namespace {

namespace fs = std::filesystem;
using gba::desktop::persistence::backup_file;
using gba::desktop::persistence::cartridge_save_path;
using gba::desktop::persistence::ExistingFile;
using gba::desktop::persistence::read_binary_file;
using gba::desktop::persistence::recover_file_orphan;
using gba::desktop::persistence::save_data_prefix;
using gba::desktop::persistence::save_state_path;
using gba::desktop::persistence::write_file_atomic;

std::vector<std::uint8_t> bytes_of(const std::string& text) {
  return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::string contents_of(const std::string& path) {
  const std::vector<std::uint8_t> bytes = read_binary_file(path);
  return std::string(bytes.begin(), bytes.end());
}

fs::path make_scratch_dir() {
  const fs::path dir = fs::temp_directory_path() / "gba-desktop-persistence-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  expect(!ec, "scratch directory created");
  return dir;
}

void test_read_missing_is_empty(const fs::path& dir) {
  expect(read_binary_file((dir / "does-not-exist.sav").string()).empty(),
         "missing file reads as empty");
  expect(read_binary_file(dir.string()).empty(), "directory path reads as empty");
}

void test_atomic_create_and_replace(const fs::path& dir) {
  const std::string path = (dir / "game.sav").string();
  expect(write_file_atomic(path, bytes_of("first")), "atomic write creates file");
  expect(contents_of(path) == "first", "atomic write stores bytes");
  expect(!fs::exists(path + ".tmp"), "atomic write leaves no temp file");

  expect(write_file_atomic(path, bytes_of("second-longer")),
         "atomic write replaces existing file");
  expect(contents_of(path) == "second-longer", "atomic replacement swaps content");

  expect(write_file_atomic(path, {}), "atomic write of empty payload succeeds");
  expect(contents_of(path).empty(), "atomic write of empty payload is empty");
}

void test_atomic_failure_leaves_previous_intact(const fs::path& dir) {
  // Force temporary-file creation to fail by making the target's parent a
  // regular file, and confirm an unrelated good file is left untouched.
  const std::string good = (dir / "keep.sav").string();
  expect(write_file_atomic(good, bytes_of("GOOD")), "seed good save");
  const std::string bogus_parent = (dir / "not-a-dir").string();
  {
    std::ofstream out(bogus_parent, std::ios::binary | std::ios::trunc);
    out << "x";
  }
  expect(!write_file_atomic(bogus_parent + "/game.sav", bytes_of("NEW")),
         "atomic write into a file-as-directory fails");
  expect(contents_of(good) == "GOOD", "failed write leaves other saves intact");

#ifndef _WIN32
  // Read-only parent directory: the temp file cannot be created. Skipped as
  // root, where the permission bits do not restrict writes.
  if (geteuid() != 0) {
    const fs::path ro_dir = dir / "readonly";
    fs::create_directories(ro_dir);
    const std::string ro_path = (ro_dir / "game.sav").string();
    expect(write_file_atomic(ro_path, bytes_of("ORIGINAL")), "seed read-only-dir save");
    std::error_code ec;
    fs::permissions(ro_dir, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    const bool failed = !write_file_atomic(ro_path, bytes_of("REPLACEMENT"));
    fs::permissions(ro_dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    expect(failed, "atomic write into read-only directory fails");
    expect(contents_of(ro_path) == "ORIGINAL",
           "failed atomic write does not truncate the original save");
  }
#endif
}

void test_atomic_preserves_non_save_entries(const fs::path& dir) {
  const auto destination = dir / "directory.sav";
  fs::create_directory(destination);
  expect(!write_file_atomic(destination.u8string(), bytes_of("NEW")),
         "a directory at the destination must be refused");
  expect(fs::is_directory(destination), "a failed save keeps the directory intact");

#ifndef _WIN32
  const auto target = dir / "safe.sav";
  const auto other = dir / "other.sav";
  expect(write_file_atomic(other.u8string(), bytes_of("OTHER")), "seed unrelated save");
  const auto temp = dir / "safe.sav.tmp";
  fs::create_symlink(other, temp);
  expect(write_file_atomic(target.u8string(), bytes_of("NEW")),
         "stale temporary name does not prevent a fresh save");
  expect(contents_of(other.u8string()) == "OTHER", "staging must not overwrite another save");
  expect(fs::is_symlink(temp), "staging must not remove an unrelated link");
#endif
}

void test_fallback_recovers_crash_orphan(const fs::path& dir) {
  // Simulate a crash between the fallback renames: the original exists only
  // as the `.old` sibling. The cartridge loader restores the orphan before
  // resuming with ordinary writes.
  const std::string path = (dir / "crashed.sav").string();
  expect(write_file_atomic(path, bytes_of("only-copy")), "seed crashed-save original");
  std::error_code ec;
  fs::rename(path, path + ".old", ec);
  expect(!ec, "crash simulation moved original to .old");
  expect(!fs::exists(path), "crash simulation removed target");

  expect(recover_file_orphan(fs::u8path(path), ec), "recover crash orphan");
  expect(contents_of(path) == "only-copy", "restore orphan content before replacement");
  expect(write_file_atomic(path, bytes_of("replacement")), "write after recovery succeeds");
  expect(contents_of(path) == "replacement",
         "successful write installs new content over the recovered orphan");
  expect(!fs::exists(path + ".old"), "orphan copy is consumed once superseded");
  expect(!fs::exists(path + ".tmp"), "recovered write leaves no temp file");

  const auto output = (dir / "custom.state").u8string();
  expect(write_file_atomic(output + ".old", bytes_of("other file")), "seed unrelated file");
  expect(write_file_atomic(output, bytes_of("checkpoint")), "write fresh checkpoint");
  expect(contents_of(output + ".old") == "other file", "explicit output preserves its neighbor");

  // A second crash-orphan write that fails must leave the orphan untouched.
  const std::string doomed = (dir / "not-a-dir").string();
  {
    std::ofstream out(doomed, std::ios::binary | std::ios::trunc);
    out << "x";
  }
  expect(!write_file_atomic(doomed + "/game.sav", bytes_of("NEW")),
         "write into a file-as-directory fails");
  expect(!fs::exists(doomed + "/game.sav.old"),
         "failed write creates no stray fallback copies");
}

void test_backup_preserves_rejected_save(const fs::path& dir) {
  const std::string path = (dir / "corrupt.sav").string();
  expect(write_file_atomic(path, bytes_of("rejected-payload")), "seed rejected save");

  const auto first = backup_file(path, ".rejected");
  expect(first.has_value(), "rejected save backed up");
  expect(contents_of(*first) == "rejected-payload", "backup preserves bytes");
  expect(contents_of(path) == "rejected-payload", "backup does not consume original");

  const auto second = backup_file(path, ".rejected");
  expect(second.has_value(), "second backup succeeds");
  expect(*second != *first, "second backup uses a distinct path");

  expect(!backup_file((dir / "absent.sav").string(), ".rejected").has_value(),
         "backup of a missing file reports nothing to preserve");
}

void test_utf8_paths(const fs::path& dir) {
  // Persistence path strings are UTF-8 (SDL dialogs/drag-and-drop provide
  // UTF-8; main() converts argv). On Windows a plain fs::path(std::string)
  // would decode with the ANSI code page, so exercise a non-ASCII name.
  const std::string path =
      (dir / std::filesystem::u8path(u8"caf\u00e9-rom.sav")).u8string();
  expect(write_file_atomic(path, bytes_of("utf8-payload")),
         "atomic write creates a UTF-8-named file");
  expect(contents_of(path) == "utf8-payload", "UTF-8-named file reads back");
  expect(fs::exists(std::filesystem::u8path(path)),
         "UTF-8-named file is visible on disk");

  const auto backup = backup_file(path, ".rejected");
  expect(backup.has_value(), "UTF-8-named file can be backed up");
  expect(contents_of(*backup) == "utf8-payload", "UTF-8 backup preserves bytes");

  const std::string prefix =
      save_data_prefix(path, (dir / std::filesystem::u8path(u8"saves\u00e9"))
                                 .u8string(), "digest", "sram32k");
  expect(cartridge_save_path(prefix) == prefix + ".sav",
         "save path suffix works for UTF-8 prefixes");
}

void test_save_paths(const fs::path& dir) {
  const std::string rom = (dir / "My Game (USA).gba").string();
  const auto managed_dir = (dir / "saves").u8string();
  expect(save_data_prefix(rom, "", "", "sram32k") == rom, "prefix defaults to ROM path");
  const auto prefix = save_data_prefix(rom, managed_dir, "digest", "sram32k");
  expect(prefix == (dir / "saves" / "digest.sram32k").u8string(),
         "managed prefix uses the ROM digest and hardware type");
  expect(save_data_prefix("renamed.gba", managed_dir, "digest", "sram32k") == prefix,
         "renaming a ROM keeps its slot");
  expect(save_data_prefix(rom, managed_dir, "different-digest", "sram32k") != prefix,
         "different ROM bytes get a different slot");
  expect(save_data_prefix(rom, managed_dir, "digest", "eeprom8k") != prefix,
         "different backup hardware gets a different slot");
  expect(cartridge_save_path(rom) == rom + ".sav", "cartridge save path suffix");
  expect(save_state_path(rom, 1) == rom + ".state1", "save-state path suffix");
  expect(save_state_path(prefix, 2) == prefix + ".state2",
         "save-state path independent of cartridge saving");
}

void test_exclusive_creation(const fs::path& dir) {
  const auto path = (dir / "import.sav").u8string();
  std::promise<void> ready;
  auto start = ready.get_future().share();
  auto write = [&](const char* value) {
    return std::async(std::launch::async, [&, value] {
      start.wait();
      return write_file_atomic(path, bytes_of(value), ExistingFile::preserve);
    });
  };
  auto first = write("first");
  auto second = write("second");
  ready.set_value();
  const bool first_won = first.get();
  expect(first_won != second.get(), "only one concurrent import creates the save");
  expect(contents_of(path) == (first_won ? "first" : "second"),
         "the complete winning payload remains in the save");
}

void test_cartridge_write_lock(const fs::path& dir) {
  using gba::desktop::persistence::CartridgeWriteLock;
  const auto path = dir / "cartridge.sav.lock";
  {
    CartridgeWriteLock owner(path);
    expect(owner.held(), "first writer holds the slot lock");
    CartridgeWriteLock competing(path);
    expect(!competing.held(), "another writer cannot enter the same transaction");
  }
  CartridgeWriteLock reopened(path);
  expect(reopened.held(), "the slot can be acquired while its sidecar still exists");
}

void test_async_save(const fs::path& dir) {
  using gba::desktop::AsyncSaveWriter;
  AsyncSaveWriter writer;
  const std::string path = (dir / "async.state").u8string();
  expect(write_file_atomic(path, bytes_of("previous")), "seed asynchronous destination");
  std::promise<void> started, release;
  auto began = started.get_future();
  auto gate = release.get_future();
  std::vector<std::uint8_t> captured = bytes_of("captured");
  expect(writer.start(path, [bytes = captured, signal = std::move(started),
                             gate = std::move(gate)]() mutable {
    signal.set_value();
    gate.wait();
    return bytes;
  }), "first async request starts");
  expect(began.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
         "worker runs independently of caller");
  captured = bytes_of("changed live input");
  expect(writer.busy() && !writer.poll(), "poll returns while encoder is blocked");
  expect(contents_of(path) == "previous", "pending encode preserves existing save");
  std::atomic<bool> second_called{false};
  expect(!writer.start((dir / "wrong.state").u8string(), [&] {
    second_called = true; return bytes_of("wrong");
  }), "one pending save bounds worker count");
  expect(!second_called, "rejected second job never runs");
  release.set_value();
  const auto result = writer.finish();
  expect(result && result->written && result->path == path && result->error.empty(),
         "finish joins and reports the captured destination");
  expect(!writer.busy() && !writer.poll() && !writer.finish(), "result collected once");
  expect(contents_of(path) == "captured", "worker uses owned capture, not changed inputs");
  expect(!fs::exists(dir / "wrong.state"), "rejected job cannot write another destination");

  expect(writer.start(path, []() -> std::vector<std::uint8_t> {
    throw std::runtime_error("test encoder failure");
  }), "writer can be reused after collecting result");
  const auto exception = writer.finish();
  expect(exception && !exception->written && exception->error == "test encoder failure",
         "encoder exception becomes an observable failed result");
  expect(contents_of(path) == "captured", "encoder failure preserves previous save");
  const auto missing = (dir / "missing-parent" / "failed.state").u8string();
  expect(writer.start(missing, [] { return bytes_of("failed"); }), "start failed-write probe");
  const auto failure = writer.finish();
  expect(failure && !failure->written && failure->path == missing && !failure->error.empty(),
         "atomic write failure reported with destination");
}

}  // namespace

int main() {
  const fs::path dir = make_scratch_dir();
  test_read_missing_is_empty(dir);
  test_atomic_create_and_replace(dir);
  test_atomic_failure_leaves_previous_intact(dir);
  test_atomic_preserves_non_save_entries(dir);
  test_fallback_recovers_crash_orphan(dir);
  test_backup_preserves_rejected_save(dir);
  test_utf8_paths(dir);
  test_save_paths(dir);
  test_exclusive_creation(dir);
  test_cartridge_write_lock(dir);
  test_async_save(dir);

  std::error_code ec;
  fs::remove_all(dir, ec);
  std::cout << "desktop_persistence_test: PASS\n";
  return 0;
}
