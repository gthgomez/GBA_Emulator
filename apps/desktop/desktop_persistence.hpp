#pragma once

// Host-side file persistence helpers for the SDL desktop frontend.
//
// Deliberately free of SDL and of emulator core state so the data-safety
// behaviour (atomic replacement, rejected-save preservation, save-path
// derivation) can be verified headlessly by tests/desktop_persistence_test.cpp
// without a window or audio device.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gba::desktop::persistence {

// Narrow path strings crossing this API are UTF-8. SDL hands the host UTF-8
// paths for file dialogs and drag-and-drop, and main() converts command-line
// arguments (ANSI code page) to UTF-8 on the way in. All file access goes
// through this helper, so non-ASCII ROM names work on Windows regardless of
// the system's active code page (a plain fs::path(std::string) would decode
// with the ANSI code page and fail).
inline std::filesystem::path native_path(const std::string& utf8_path) {
  return std::filesystem::u8path(utf8_path);
}

inline std::optional<std::vector<std::uint8_t>> read_binary_file_checked(
    const std::string& path,
    std::size_t max_size = std::numeric_limits<std::size_t>::max()) {
  std::error_code ec;
  const std::filesystem::path native = native_path(path);
  // Directories can be opened on some platforms; reject anything that is not a
  // regular file so tellg() cannot report a nonsense size.
  if (!std::filesystem::is_regular_file(native, ec)) {
    return std::nullopt;
  }
  std::ifstream file(native, std::ios::binary | std::ios::ate);
  if (!file) {
    return std::nullopt;
  }
  const std::streamsize size = file.tellg();
  if (size < 0 || static_cast<std::uintmax_t>(size) > max_size) {
    return std::nullopt;
  }
  file.seekg(0, std::ios::beg);
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  if (!bytes.empty()) {
    file.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!file || file.gcount() != size) {
      return std::nullopt;
    }
  }
  return bytes;
}

// Old callers use empty as their file-read failure result.
inline std::vector<std::uint8_t> read_binary_file(
    const std::string& path,
    std::size_t max_size = std::numeric_limits<std::size_t>::max()) {
  return read_binary_file_checked(path, max_size).value_or(std::vector<std::uint8_t>{});
}

inline bool publish_file_if_absent(const std::filesystem::path& staged,
                                   const std::filesystem::path& target,
                                   std::error_code& ec) {
#ifdef _WIN32
  if (::MoveFileExW(staged.c_str(), target.c_str(), 0)) {
    ec.clear();
  } else {
    ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
  }
#else
  std::filesystem::create_hard_link(staged, target, ec);
#endif
  return !ec;
}

// Restore the original left by older versions' two-rename fallback.
inline bool recover_file_orphan(const std::filesystem::path& target,
                                std::error_code& ec) {
  namespace fs = std::filesystem;
  const auto target_status = fs::symlink_status(target, ec);
  if (target_status.type() != fs::file_type::not_found) {
    return !ec && fs::is_regular_file(target_status);
  }

  const auto backup = native_path(target.u8string() + ".old");
  const auto backup_status = fs::symlink_status(backup, ec);
  if (backup_status.type() == fs::file_type::not_found) {
    ec.clear();
    return true;
  }
  if (ec || !fs::is_regular_file(backup_status)) {
    return false;
  }
  if (!publish_file_if_absent(backup, target, ec)) {
    std::error_code target_error;
    if (!fs::is_regular_file(fs::symlink_status(target, target_error)) || target_error) {
      return false;
    }
    // A concurrent startup may already have recovered this slot.
    ec.clear();
    return true;
  }
#ifndef _WIN32
  std::error_code ignored;
  fs::remove(backup, ignored);
#endif
  return true;
}

inline std::vector<std::uint8_t> read_checkpoint(const std::string& path) {
  std::error_code ec;
  const auto target = native_path(path);
  if (std::filesystem::symlink_status(target, ec).type() ==
      std::filesystem::file_type::not_found) {
    const auto orphan = native_path(path + ".old");
    return std::filesystem::is_regular_file(std::filesystem::symlink_status(orphan, ec))
               ? read_binary_file(path + ".old")
               : std::vector<std::uint8_t>{};
  }
  return read_binary_file(path);
}

enum class ExistingFile { replace, preserve };

// Stage in a unique directory on the destination filesystem and publish a
// complete file. The preserve mode refuses an existing destination atomically.
// An interrupted process can leave debris, but the live file is never partial.
inline bool write_file_atomic(const std::string& path,
                              const std::vector<std::uint8_t>& bytes,
                              ExistingFile existing = ExistingFile::replace) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path target = native_path(path);
  const auto target_status = fs::symlink_status(target, ec);
  if (target_status.type() != fs::file_type::not_found &&
      (existing == ExistingFile::preserve || ec || !fs::is_regular_file(target_status))) {
    return false;
  }
  const fs::path dir =
      target.has_parent_path() ? target.parent_path() : fs::path(".");
  static std::atomic<std::uint64_t> next_id{0};
  fs::path staging;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    staging = dir / (".gba-save-" + std::to_string(stamp) + "-" +
                     std::to_string(next_id.fetch_add(1, std::memory_order_relaxed)));
    if (fs::create_directory(staging, ec)) {
      break;
    }
    if (ec && ec != std::errc::file_exists) {
      return false;
    }
    staging.clear();
  }
  if (staging.empty()) {
    return false;
  }

  const fs::path temp = staging / "payload";
  std::ofstream out(temp, std::ios::binary | std::ios::trunc);
  if (out && !bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  out.close();
  bool written = false;
  if (out) {
    if (existing == ExistingFile::preserve) {
      written = publish_file_if_absent(temp, target, ec);
    } else {
      fs::rename(temp, target, ec);
      written = !ec;
    }
  }
  std::error_code ignored;
  fs::remove(temp, ignored);
  fs::remove(staging, ignored);
  return written;
}

// A stable sidecar coordinates only the brief replace transaction. The OS
// releases ownership on process termination. Keeping the sidecar avoids
// unlinking a lock inode another process may already have opened.
class CartridgeWriteLock {
 public:
  explicit CartridgeWriteLock(const std::filesystem::path& path) {
#ifdef _WIN32
    handle_ = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle_ != INVALID_HANDLE_VALUE &&
        (!::GetFileInformationByHandle(handle_, &info) ||
         (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))) {
      ::CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
#else
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0666);
    struct stat info{};
    if (fd_ >= 0 && (::fstat(fd_, &info) != 0 || !S_ISREG(info.st_mode) ||
                     ::flock(fd_, LOCK_EX | LOCK_NB) != 0)) {
      ::close(fd_);
      fd_ = -1;
    }
#endif
  }
  CartridgeWriteLock(const CartridgeWriteLock&) = delete;
  CartridgeWriteLock& operator=(const CartridgeWriteLock&) = delete;

  ~CartridgeWriteLock() {
#ifdef _WIN32
    if (held()) ::CloseHandle(handle_);
#else
    if (held()) ::close(fd_);
#endif
  }

  bool held() const {
#ifdef _WIN32
    return handle_ != INVALID_HANDLE_VALUE;
#else
    return fd_ >= 0;
#endif
  }

 private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

constexpr std::size_t kMaxCartridgeSaveBytes = 128U * 1024U;

inline bool write_cartridge_save(
    const std::string& path, const std::vector<std::uint8_t>& bytes,
    const std::optional<std::vector<std::uint8_t>>& expected) {
  CartridgeWriteLock lock(native_path(path + ".lock"));
  if (!lock.held()) return false;
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(native_path(path), ec);
  if (status.type() == std::filesystem::file_type::not_found) {
    return write_file_atomic(path, bytes, ExistingFile::preserve);
  }
  if (ec || !std::filesystem::is_regular_file(status) || !expected ||
      read_binary_file_checked(path, kMaxCartridgeSaveBytes) != expected) {
    return false;
  }
  return write_file_atomic(path, bytes);
}

// Copies `path` to a unique sibling named `<path><suffix>` (appending
// ".1", ".2", ... if needed) so a rejected/corrupt save is preserved instead
// of being silently overwritten. Returns the backup path, or nullopt when
// there is nothing to back up or the copy failed.
inline std::optional<std::string> backup_file(const std::string& path,
                                              const std::string& suffix) {
  std::error_code ec;
  const std::filesystem::path native = native_path(path);
  const std::string base = path + suffix;
  for (int attempt = 0; attempt < 1000; ++attempt) {
    const std::string name = attempt == 0 ? base : base + "." + std::to_string(attempt);
    if (std::filesystem::copy_file(native, native_path(name), ec)) {
      return name;
    }
    if (ec != std::errc::file_exists) {
      break;
    }
  }
  return std::nullopt;
}

inline std::optional<std::string> preserve_battery_before_state(
    const std::string& path, const std::vector<std::uint8_t>& bytes) {
  const std::string base = path + ".before-state";
  for (int index = 0; index < 1000; ++index) {
    const std::string destination = index == 0 ? base : base + "." + std::to_string(index);
    if (write_file_atomic(destination, bytes, ExistingFile::preserve)) {
      if (read_binary_file_checked(destination, kMaxCartridgeSaveBytes) == bytes) {
        return destination;
      }
      return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::exists(native_path(destination), ec) || ec) break;
  }
  return std::nullopt;
}

// Adjacent files retain raw-save interoperability. A managed directory binds
// the slot to the exact ROM bytes and the selected backup hardware.
inline std::string save_data_prefix(const std::string& rom_path,
                                    const std::string& save_directory,
                                    const std::string& rom_sha256,
                                    const std::string& save_type) {
  if (save_directory.empty()) {
    return rom_path;
  }
  return (native_path(save_directory) / (rom_sha256 + "." + save_type)).u8string();
}

inline std::string cartridge_save_path(const std::string& prefix) {
  return prefix + ".sav";
}

// Save states are keyed to the ROM, independent of whether the game uses
// cartridge-backed saving, so a game with no SRAM/flash still gets states.
inline std::string save_state_path(const std::string& prefix, int slot) {
  return prefix + ".state" + std::to_string(slot);
}

}  // namespace gba::desktop::persistence
