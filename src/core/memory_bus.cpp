#include "gba/core/memory_bus.hpp"
#include "gba/core/state_hash.hpp"
#include "gba/core/wait_state_control.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace gba::core {
namespace {

constexpr std::uint32_t kBiosEnd = 0x00003FFF;
constexpr std::uint32_t kGamePakRomWait0Start = 0x08000000;
constexpr std::uint32_t kGamePakRomWait0End = 0x09FFFFFF;
constexpr std::uint32_t kGamePakRomWait1Start = 0x0A000000;
constexpr std::uint32_t kGamePakRomWait1End = 0x0BFFFFFF;
constexpr std::uint32_t kGamePakRomWait2Start = 0x0C000000;
constexpr std::uint32_t kGamePakRomWait2End = 0x0DFFFFFF;
// Widened EEPROM candidacy window: every ROM-bus access at or above
// 0x0D000000 is treated as a potential 1-bit serial EEPROM transfer. Real
// cartridges place the EEPROM anywhere in the upper ROM mirror; games pick
// addresses in this range so candidacy must not depend on a narrow tail
// window. Purely metadata: ordinary ROM data reads/writes below and inside
// the window keep using the parallel ROM path.
constexpr std::uint32_t kGamePakEepromLargeRomStart = 0x0D000000;
constexpr std::uint32_t kGamePakSaveStart = 0x0E000000;
constexpr std::uint32_t kGamePakSaveEnd = 0x0FFFFFFF;
constexpr std::uint32_t kMgbaDebugEnable = 0x04FFF780;
constexpr std::uint16_t kMgbaDebugEnableMagic = 0x1DEA;
constexpr std::uint32_t kMgbaDebugStringStart = 0x04FFF600;
constexpr std::uint32_t kMgbaDebugStringEnd = 0x04FFF6FF;
constexpr std::uint32_t kMgbaDebugFlags = 0x04FFF700;
constexpr std::uint32_t kNoCashGbaDebugIdStart = 0x04FFFA00;
constexpr std::string_view kNoCashGbaDebugId = "no$gba ";
constexpr std::uint32_t kNoCashGbaDebugOut = 0x04FFFA10;
constexpr std::uint32_t kNoCashGbaDebugChar = 0x04FFFA1C;
constexpr std::uint32_t kBankOffsetMask = 0x00FFFFFF;
constexpr std::uint32_t kDisplayControlAddress = 0x04000000;
constexpr std::uint32_t kVramBankMask = 0x1FFFF;
constexpr std::uint32_t kTileObjectStart = 0x10000;
constexpr std::uint32_t kBitmapObjectStart = 0x14000;
constexpr std::uint32_t kBitmapObjectMirror = 0x1C000;
constexpr std::uint8_t kGamePakRomBusWidthBits = 16;
constexpr std::uint8_t kGamePakSaveBusWidthBits = 8;
constexpr std::uint8_t kGamePakEepromBusWidthBits = 1;
constexpr std::size_t kCartridgeTitleOffset = 0xA0;
constexpr std::size_t kCartridgeTitleSize = 12;
constexpr std::size_t kCartridgeGameCodeOffset = 0xAC;
constexpr std::size_t kCartridgeGameCodeSize = 4;
constexpr std::size_t kCartridgeMakerCodeOffset = 0xB0;
constexpr std::size_t kCartridgeMakerCodeSize = 2;
constexpr std::size_t kCartridgeFixedValueOffset = 0xB2;
constexpr std::size_t kCartridgeUnitCodeOffset = 0xB3;
constexpr std::size_t kCartridgeDeviceTypeOffset = 0xB4;
constexpr std::size_t kCartridgeVersionOffset = 0xBC;
constexpr std::size_t kCartridgeComplementCheckOffset = 0xBD;
constexpr std::size_t kMinimumCartridgeHeaderSize = kCartridgeComplementCheckOffset + 1;
constexpr std::uint8_t kCartridgeExpectedFixedValue = 0x96;
constexpr std::uint32_t kFlashUnlockAddress1 = 0x5555;
constexpr std::uint32_t kFlashUnlockAddress2 = 0x2AAA;
constexpr std::uint32_t kFlashBankSelectAddress = 0x0000;
constexpr std::size_t kFlashBankSize = 64 * 1024;
constexpr std::size_t kFlashSectorSize = 4 * 1024;
constexpr std::uint8_t kFlashManufacturerId = 0xC2;
constexpr std::uint8_t kFlash64DeviceId = 0x1C;
constexpr std::uint8_t kFlash128DeviceId = 0x09;
constexpr std::array<std::uint8_t, 16> kHleBiosVectorBytes{
    0x04, 0x20, 0xA0, 0xE3, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x20, 0xA0, 0xE3, 0x07, 0x20, 0xA0, 0xE3,
};

[[nodiscard]] bool in_range(std::uint32_t value, std::uint32_t start, std::uint32_t end) {
  return value >= start && value <= end;
}

[[nodiscard]] bool is_word(AccessWidth width) {
  return width == AccessWidth::word;
}

[[nodiscard]] std::uint32_t bank_offset(std::uint32_t address) {
  return address & kBankOffsetMask;
}

[[nodiscard]] std::uint32_t align_word(std::uint32_t address) {
  return address & ~0x3U;
}

[[nodiscard]] std::uint32_t rotate_right(std::uint32_t value, std::uint8_t amount) {
  const std::uint8_t shift = static_cast<std::uint8_t>(amount % 32U);
  if (shift == 0) {
    return value;
  }
  return (value >> shift) | (value << (32U - shift));
}

[[nodiscard]] constexpr std::uint16_t repeat_byte16(std::uint8_t value) {
  return static_cast<std::uint16_t>(value) |
         (static_cast<std::uint16_t>(value) << 8U);
}

[[nodiscard]] constexpr std::uint32_t repeat_byte32(std::uint8_t value) {
  return static_cast<std::uint32_t>(value) |
         (static_cast<std::uint32_t>(value) << 8U) |
         (static_cast<std::uint32_t>(value) << 16U) |
         (static_cast<std::uint32_t>(value) << 24U);
}

[[nodiscard]] std::uint32_t game_pak_open_bus_aligned_word(std::uint32_t address) {
  const std::uint32_t aligned = align_word(address);
  const std::uint16_t low =
      static_cast<std::uint16_t>((aligned >> 1U) & 0xFFFFU);
  const std::uint16_t high = static_cast<std::uint16_t>(low + 1U);
  return static_cast<std::uint32_t>(low) | (static_cast<std::uint32_t>(high) << 16U);
}

[[nodiscard]] std::uint32_t game_pak_open_bus_word(std::uint32_t address) {
  const std::uint32_t aligned_value = game_pak_open_bus_aligned_word(address);
  return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
}

[[nodiscard]] CartridgeAddressInfo cartridge_none() {
  return {CartridgeWindow::none, CartridgeSaveKind::none, 0, 0, 0,
          false, false, false, false, false};
}

[[nodiscard]] CartridgeAddressInfo cartridge_rom_info(std::uint32_t address,
                                                      std::uint32_t window_start,
                                                      CartridgeWindow window,
                                                      bool mirrored) {
  const std::uint32_t offset = address - window_start;
  const bool eeprom_candidate = address >= kGamePakEepromLargeRomStart;
  return {window,
          eeprom_candidate ? CartridgeSaveKind::eeprom_serial : CartridgeSaveKind::none,
          offset,
          static_cast<std::uint32_t>(MemoryBus::kGamePakRomWindowSize),
          eeprom_candidate ? kGamePakEepromBusWidthBits : kGamePakRomBusWidthBits,
          false,
          false,
          true,
          eeprom_candidate,
          mirrored};
}

[[nodiscard]] bool contains_ascii_marker(const std::vector<std::uint8_t>& data,
                                         std::string_view marker) {
  // A binary view also searches past embedded NULs, without allocating a copy.
  if (data.empty()) return false;
  const std::string_view bytes(reinterpret_cast<const char*>(data.data()), data.size());
  return bytes.find(marker) != std::string_view::npos;
}

}  // namespace

MemoryBus::MemoryBus()
    : mgba_debug_string_{},
      debug_output_(),
      game_pak_save_type_(GamePakSaveType::none),
      flash_command_state_(FlashCommandState::idle),
      flash_id_mode_(false),
      flash_bank_(0),
      open_bus_latch_(0),
      open_bus_latch_valid_(false),
      io_callbacks_() {
  reset();
  clear_game_pak_save();
}

AddressInfo MemoryBus::describe(std::uint32_t address) {
  return classify(address);
}

MemoryReadPolicy MemoryBus::read_policy(std::uint32_t address) {
  const AddressInfo info = classify(address);
  switch (info.region) {
    case Region::ewram:
    case Region::iwram:
    case Region::palette:
    case Region::vram:
    case Region::oam:
      return {info.region, true, MemoryReadFailure::none};
    case Region::bios:
      return {info.region, info.offset <= kBiosEnd,
              info.offset <= kBiosEnd ? MemoryReadFailure::none
                                      : MemoryReadFailure::protected_bios_open_bus_unmodeled};
    case Region::io:
      return {info.region, false, MemoryReadFailure::io_register_facade_required};
    case Region::game_pak_rom:
    case Region::game_pak_save:
      return {info.region, false, MemoryReadFailure::external_data_required};
    case Region::unknown:
      return {info.region, false, MemoryReadFailure::unmapped_open_bus_unmodeled};
  }
  return {Region::unknown, false, MemoryReadFailure::unmapped_open_bus_unmodeled};
}

VideoAccessPolicy MemoryBus::video_access_policy(std::uint32_t address) {
  const AddressInfo info = classify(address);
  switch (info.region) {
    case Region::palette:
    case Region::vram:
    case Region::oam:
      return {info.region, VideoAccessWindow::ppu_contention_unmodeled, true, false};
    case Region::bios:
    case Region::ewram:
    case Region::iwram:
    case Region::io:
    case Region::game_pak_rom:
    case Region::game_pak_save:
      return {info.region, VideoAccessWindow::not_video_memory, true, false};
    case Region::unknown:
      return {info.region, VideoAccessWindow::not_video_memory, false, false};
  }
  return {Region::unknown, VideoAccessWindow::not_video_memory, false, false};
}

CartridgeAddressInfo MemoryBus::describe_cartridge(std::uint32_t address) {
  if (in_range(address, kGamePakRomWait0Start, kGamePakRomWait0End)) {
    return cartridge_rom_info(address, kGamePakRomWait0Start, CartridgeWindow::rom_wait0,
                              false);
  }
  if (in_range(address, kGamePakRomWait1Start, kGamePakRomWait1End)) {
    return cartridge_rom_info(address, kGamePakRomWait1Start, CartridgeWindow::rom_wait1,
                              true);
  }
  if (in_range(address, kGamePakRomWait2Start, kGamePakRomWait2End)) {
    return cartridge_rom_info(address, kGamePakRomWait2Start, CartridgeWindow::rom_wait2,
                              true);
  }
  if (in_range(address, kGamePakSaveStart, kGamePakSaveEnd)) {
    return {CartridgeWindow::save,
            CartridgeSaveKind::sram_or_flash,
            static_cast<std::uint32_t>(bank_offset(address) % kGamePakSaveWindowSize),
            static_cast<std::uint32_t>(kGamePakSaveWindowSize),
            kGamePakSaveBusWidthBits,
            false,
            false,
            true,
            false,
            address >= 0x0F000000 || bank_offset(address) >= kGamePakSaveWindowSize};
  }
  return cartridge_none();
}

MemoryAccessTiming MemoryBus::timing(std::uint32_t address, AccessWidth width) {
  const AddressInfo info = classify(address);
  switch (info.region) {
    case Region::bios:
      return {1, 1, info.offset <= kBiosEnd, false};
    case Region::ewram:
      return {static_cast<std::uint8_t>(is_word(width) ? 6U : 3U),
              static_cast<std::uint8_t>(is_word(width) ? 6U : 3U), true, true};
    case Region::iwram:
      return {1, 1, true, true};
    case Region::palette:
    case Region::vram:
    case Region::oam:
      return {static_cast<std::uint8_t>(is_word(width) ? 2U : 1U),
              static_cast<std::uint8_t>(is_word(width) ? 2U : 1U), true, true};
    case Region::io:
    case Region::game_pak_rom:
    case Region::game_pak_save:
      return {1, 1, false, false};
    case Region::unknown:
      // Unused addresses have no external wait states. Raw reads still need
      // CPU pipeline context; this describes the bus cycle, not readable data.
      return {1, 1, false, false};
  }
  return {0, 0, false, false};
}

MemoryAccessTiming MemoryBus::timing(std::uint32_t address, AccessWidth width,
                                     const WaitStateControl& waitcnt) {
  const AddressInfo info = classify(address);
  if (info.region == Region::game_pak_rom) {
    const CartridgeAddressInfo cartridge = describe_cartridge(address);
    const GamePakWaitStates wait_states = waitcnt.rom_wait_states(cartridge.window);
    return {wait_states.nonsequential, wait_states.sequential, false, false};
  }
  if (info.region == Region::game_pak_save) {
    const std::uint8_t wait_states = waitcnt.save_wait_states();
    return {wait_states, wait_states, false, false};
  }
  return timing(address, width);
}

bool MemoryBus::bitmap_video_mode() const {
  return io_callbacks_.read16 != nullptr &&
         (io_callbacks_.read16(io_callbacks_.context, kDisplayControlAddress).value_or(0) & 7U) >= 3U;
}

bool MemoryBus::disabled_vram_mirror(std::uint32_t address) const {
  const std::uint32_t bank = address & kVramBankMask;
  return bank >= kVramSize && bank < kBitmapObjectMirror && bitmap_video_mode();
}

std::optional<std::uint8_t> MemoryBus::read8(std::uint32_t address) const {
  if (address >= kNoCashGbaDebugIdStart &&
      address < kNoCashGbaDebugIdStart + kNoCashGbaDebugId.size()) {
    return static_cast<std::uint8_t>(
        kNoCashGbaDebugId.at(address - kNoCashGbaDebugIdStart));
  }
  if (address >= kMgbaDebugStringStart && address <= kMgbaDebugStringEnd) {
    return mgba_debug_string_.at(address - kMgbaDebugStringStart);
  }

  const AddressInfo info = classify(address);
  switch (info.region) {
    case Region::ewram:
      return ewram_[info.offset];
    case Region::iwram:
      return iwram_[info.offset];
    case Region::palette:
      return palette_[info.offset];
    case Region::vram:
      return disabled_vram_mirror(address) ? 0 : vram_[info.offset];
    case Region::oam:
      return oam_[info.offset];
    case Region::bios:
      if (info.offset > kBiosEnd) {
        return std::nullopt;
      }
      if (info.offset < kHleBiosVectorBytes.size()) {
        return kHleBiosVectorBytes.at(info.offset);
      }
      return 0;
    case Region::game_pak_rom:
      if (rtc_ && rtc_->readable && info.offset >= 0xC4 && info.offset <= 0xC9) {
        const auto half = read16(address & ~1U);
        return static_cast<std::uint8_t>(half.value_or(0) >> ((address & 1U) * 8));
      }
      if (rom_bytes().empty()) {
        return std::nullopt;
      }
      if (info.offset >= rom_bytes().size()) {
        const std::uint32_t open_bus = game_pak_open_bus_aligned_word(address);
        return static_cast<std::uint8_t>((open_bus >> ((address & 0x3U) * 8U)) & 0xFFU);
      }
      return rom_bytes()[info.offset];
    case Region::game_pak_save:
      return read_game_pak_save_byte(info.offset);
    case Region::io:
      if (io_callbacks_.read16 != nullptr) {
        const std::uint32_t aligned = address & ~0x1U;
        const std::optional<std::uint16_t> half =
            io_callbacks_.read16(io_callbacks_.context, aligned);
        if (half.has_value()) {
          const std::uint8_t shift = static_cast<std::uint8_t>((address & 0x1U) * 8U);
          return static_cast<std::uint8_t>((half.value() >> shift) & 0xFFU);
        }
      }
      return std::nullopt;
    case Region::unknown:
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::uint16_t> MemoryBus::read16(std::uint32_t address) const {
  const AddressInfo info = classify(address);
  if (info.region == Region::game_pak_save) {
    const std::optional<std::uint8_t> byte = read_game_pak_save_byte(info.offset);
    if (!byte.has_value()) {
      return std::nullopt;
    }
    return repeat_byte16(byte.value());
  }

  if ((address % 2) != 0) {
    return std::nullopt;
  }

  if (info.region == Region::io && io_callbacks_.read16 != nullptr) {
    return io_callbacks_.read16(io_callbacks_.context, address);
  }
  if (address == kMgbaDebugEnable) {
    return kMgbaDebugEnableMagic;
  }

  // Fast paths for 16-bit reads
  switch (info.region) {
    case Region::iwram:
      return static_cast<std::uint16_t>(iwram_[info.offset]) |
             static_cast<std::uint16_t>(iwram_[info.offset + 1] << 8);
    case Region::ewram:
      return static_cast<std::uint16_t>(ewram_[info.offset]) |
             static_cast<std::uint16_t>(ewram_[info.offset + 1] << 8);
    case Region::vram:
      if (disabled_vram_mirror(address)) {
        return 0;
      }
      return static_cast<std::uint16_t>(vram_[info.offset]) |
             static_cast<std::uint16_t>(vram_[info.offset + 1] << 8);
    case Region::palette:
      return static_cast<std::uint16_t>(palette_[info.offset]) |
             static_cast<std::uint16_t>(palette_[info.offset + 1] << 8);
    case Region::oam:
      return static_cast<std::uint16_t>(oam_[info.offset]) |
             static_cast<std::uint16_t>(oam_[info.offset + 1] << 8);
    case Region::game_pak_rom: {
      if (rom_bytes().empty()) {
        return std::nullopt;
      }
      if (eeprom_address(address)) return eeprom_.busy_cycles ? 0 : 1;
      if (rtc_ && rtc_->readable) {
        if (info.offset == 0xC4) return rtc_->pins;
        if (info.offset == 0xC6) return rtc_->direction;
        if (info.offset == 0xC8) return rtc_->readable;
      }
      if (info.offset + 1 >= rom_bytes().size()) {
        break;
      }
      return static_cast<std::uint16_t>(rom_bytes()[info.offset]) |
             static_cast<std::uint16_t>(rom_bytes()[info.offset + 1] << 8);
    }
    default:
      break;
  }

  const std::optional<std::uint8_t> b0 = read8(address);
  const std::optional<std::uint8_t> b1 = read8(address + 1);
  if (!b0.has_value() || !b1.has_value()) {
    return std::nullopt;
  }

  return static_cast<std::uint16_t>(b0.value()) |
         static_cast<std::uint16_t>(b1.value() << 8);
}

std::optional<std::uint32_t> MemoryBus::read32(std::uint32_t address) const {
  const AddressInfo direct_info = classify(address);
  if (direct_info.region == Region::game_pak_save) {
    const std::optional<std::uint8_t> byte = read_game_pak_save_byte(direct_info.offset);
    if (!byte.has_value()) {
      return std::nullopt;
    }
    return repeat_byte32(byte.value());
  }
  if (direct_info.region == Region::game_pak_rom && !rom_bytes().empty() &&
      direct_info.offset >= rom_bytes().size()) {
    return game_pak_open_bus_word(address);
  }

  if ((address % 4) == 0) {
    if (direct_info.region == Region::io && io_callbacks_.read32 != nullptr) {
      return io_callbacks_.read32(io_callbacks_.context, address);
    }
  }

  const std::uint32_t aligned_address = align_word(address);
  const AddressInfo info = (aligned_address == address) ? direct_info : classify(aligned_address);

  // Fast paths for 32-bit reads
  switch (info.region) {
    case Region::iwram: {
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(iwram_[info.offset]) |
          (static_cast<std::uint32_t>(iwram_[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(iwram_[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(iwram_[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    case Region::ewram: {
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(ewram_[info.offset]) |
          (static_cast<std::uint32_t>(ewram_[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(ewram_[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(ewram_[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    case Region::vram: {
      if (disabled_vram_mirror(aligned_address)) {
        return 0;
      }
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(vram_[info.offset]) |
          (static_cast<std::uint32_t>(vram_[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(vram_[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(vram_[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    case Region::palette: {
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(palette_[info.offset]) |
          (static_cast<std::uint32_t>(palette_[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(palette_[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(palette_[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    case Region::oam: {
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(oam_[info.offset]) |
          (static_cast<std::uint32_t>(oam_[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(oam_[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(oam_[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    case Region::game_pak_rom: {
      if (rom_bytes().empty()) {
        return std::nullopt;
      }
      if (rtc_ && rtc_->readable && (info.offset == 0xC4 || info.offset == 0xC8)) {
        break;  // Read each byte through the GPIO overlay below.
      }
      if (info.offset + 3 >= rom_bytes().size()) {
        break;
      }
      const std::uint32_t aligned_value =
          static_cast<std::uint32_t>(rom_bytes()[info.offset]) |
          (static_cast<std::uint32_t>(rom_bytes()[info.offset + 1]) << 8) |
          (static_cast<std::uint32_t>(rom_bytes()[info.offset + 2]) << 16) |
          (static_cast<std::uint32_t>(rom_bytes()[info.offset + 3]) << 24);
      return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
    }
    default:
      break;
  }

  const std::optional<std::uint8_t> b0 = read8(aligned_address);
  const std::optional<std::uint8_t> b1 = read8(aligned_address + 1);
  const std::optional<std::uint8_t> b2 = read8(aligned_address + 2);
  const std::optional<std::uint8_t> b3 = read8(aligned_address + 3);
  if (!b0.has_value() || !b1.has_value() || !b2.has_value() || !b3.has_value()) {
    return std::nullopt;
  }

  const std::uint32_t aligned_value =
      static_cast<std::uint32_t>(b0.value()) |
      (static_cast<std::uint32_t>(b1.value()) << 8) |
      (static_cast<std::uint32_t>(b2.value()) << 16) |
      (static_cast<std::uint32_t>(b3.value()) << 24);
  return rotate_right(aligned_value, static_cast<std::uint8_t>((address & 0x3U) * 8U));
}

void MemoryBus::set_io_callbacks(MemoryBusIoCallbacks callbacks) {
  io_callbacks_ = callbacks;
}

void MemoryBus::clear_io_callbacks() {
  io_callbacks_ = {};
}

bool MemoryBus::load_game_pak_rom(const std::vector<std::uint8_t>& data) {
  return load_game_pak_rom_at(data, CartridgeRtc{}.calendar);
}

bool MemoryBus::load_game_pak_rom_at(const std::vector<std::uint8_t>& data,
                                     const CartridgeRtc::Calendar& initial_clock) {
  if (data.empty() || data.size() > kGamePakRomWindowSize ||
      !CartridgeRtc::valid_date(initial_clock)) {
    return false;
  }

  game_pak_rom_ = std::make_shared<const std::vector<std::uint8_t>>(data);
  eeprom_ = {};
  rtc_.reset();
  if (contains_ascii_marker(data, "SIIRTC_V")) {
    rtc_.emplace().calendar = initial_clock;
  }
  return true;
}

void MemoryBus::clear_game_pak_rom() {
  game_pak_rom_.reset();
  eeprom_ = {};
  rtc_.reset();
}

bool MemoryBus::has_game_pak_rom() const {
  return !rom_bytes().empty();
}

std::size_t MemoryBus::game_pak_rom_size() const {
  return rom_bytes().size();
}

std::vector<std::uint8_t> MemoryBus::export_game_pak_rom() const {
  return rom_bytes();
}

std::optional<CartridgeHeader> MemoryBus::game_pak_header() const {
  if (rom_bytes().size() < kMinimumCartridgeHeaderSize) {
    return std::nullopt;
  }

  CartridgeHeader header{};
  std::copy_n(rom_bytes().begin() + kCartridgeTitleOffset, kCartridgeTitleSize,
              header.title.begin());
  std::copy_n(rom_bytes().begin() + kCartridgeGameCodeOffset, kCartridgeGameCodeSize,
              header.game_code.begin());
  std::copy_n(rom_bytes().begin() + kCartridgeMakerCodeOffset, kCartridgeMakerCodeSize,
              header.maker_code.begin());
  header.fixed_value = rom_bytes().at(kCartridgeFixedValueOffset);
  header.unit_code = rom_bytes().at(kCartridgeUnitCodeOffset);
  header.device_type = rom_bytes().at(kCartridgeDeviceTypeOffset);
  header.version = rom_bytes().at(kCartridgeVersionOffset);
  header.complement_check = rom_bytes().at(kCartridgeComplementCheckOffset);
  header.fixed_value_valid = header.fixed_value == kCartridgeExpectedFixedValue;
  return header;
}

bool MemoryBus::cartridge_complement_valid(const std::vector<std::uint8_t>& rom) {
  if (rom.size() < kMinimumCartridgeHeaderSize) {
    return false;
  }
  std::uint32_t sum = 0x19U;
  for (std::size_t offset = kCartridgeTitleOffset; offset <= kCartridgeComplementCheckOffset;
       ++offset) {
    sum = (sum + rom.at(offset)) & 0xFFU;
  }
  return sum == 0U;
}

bool MemoryBus::cartridge_header_complement_valid() const {
  return cartridge_complement_valid(rom_bytes());
}

bool MemoryBus::cartridge_header_is_valid() const {
  const std::optional<CartridgeHeader> header = game_pak_header();
  return header.has_value() && header->fixed_value_valid &&
         cartridge_header_complement_valid();
}

std::optional<GamePakSaveType> MemoryBus::detect_game_pak_save_type() const {
  if (rom_bytes().empty()) {
    return std::nullopt;
  }

  const bool has_sram = contains_ascii_marker(rom_bytes(), "SRAM_V") ||
                        contains_ascii_marker(rom_bytes(), "SRAM_F_V");
  const bool has_flash128 = contains_ascii_marker(rom_bytes(), "FLASH1M_V");
  const bool has_flash64 = contains_ascii_marker(rom_bytes(), "FLASH512_V") ||
                           contains_ascii_marker(rom_bytes(), "FLASH_V");
  const bool has_eeprom = contains_ascii_marker(rom_bytes(), "EEPROM_V");
  const int found_kinds = static_cast<int>(has_sram) + static_cast<int>(has_flash128) +
                          static_cast<int>(has_flash64) + static_cast<int>(has_eeprom);
  if (found_kinds != 1) {
    return std::nullopt;
  }
  if (has_sram) {
    return GamePakSaveType::sram32k;
  }
  if (has_flash128) {
    return GamePakSaveType::flash128k;
  }
  if (has_flash64) {
    return GamePakSaveType::flash64k;
  }
  return GamePakSaveType::eeprom8k;
}

bool MemoryBus::configure_game_pak_save(GamePakSaveType type) {
  const std::size_t size = save_size_for_type(type);
  if (size == 0) {
    clear_game_pak_save();
    return type == GamePakSaveType::none;
  }

  eeprom_ = {};
  game_pak_save_type_ = type;
  game_pak_save_.assign(size, 0xFF);
  flash_bank_ = 0;
  reset_flash_protocol();
  return true;
}

void MemoryBus::clear_game_pak_save() {
  eeprom_ = {};
  game_pak_save_.clear();
  game_pak_save_type_ = GamePakSaveType::none;
  flash_bank_ = 0;
  reset_flash_protocol();
}

bool MemoryBus::has_game_pak_save() const {
  return game_pak_save_type_ != GamePakSaveType::none && !game_pak_save_.empty();
}

GamePakSaveType MemoryBus::game_pak_save_type() const {
  return game_pak_save_type_;
}

std::size_t MemoryBus::game_pak_save_size() const {
  return game_pak_save_.size();
}

FlashProtocolStatus MemoryBus::flash_protocol_status() const {
  return {flash_id_mode_, flash_bank_, flash_command_state_};
}

bool MemoryBus::eeprom_address(std::uint32_t address) const {
  // GBATEK, GBA Cart Backup EEPROM: only the last 256 bytes of WS2
  // select the serial device on a cartridge larger than 16 MiB.
  return (address >> 24) == 0x0D && has_game_pak_rom() && eeprom_block_count() != 0 &&
         (rom_bytes().size() <= 0x01000000 || address >= 0x0DFFFF00);
}

void MemoryBus::eeprom_command(const EepromCommand& bits, unsigned count) {
  if (eeprom_.busy_cycles != 0) return;
  eeprom_.read_block.reset();
  if (count != 9 && count != 17 && count != 73 && count != 81) return;
  if (bits[0] != 1 || bits[count - 1] != 0) return;
  const bool read = bits[1] == 1;
  if (read != (count < 73)) return;
  const unsigned address_bits = count - (read ? 3 : 67);
  if (address_bits == 14 && game_pak_save_type_ != GamePakSaveType::eeprom8k) return;
  // The marker alone does not distinguish chip capacities. Once a valid
  // wide request has been seen, never interpret a truncated wide write
  // as a new 6-bit transaction on the same backing.
  if (address_bits == 6 && eeprom_.wide_address) return;
  if (address_bits == 14) eeprom_.wide_address = true;
  std::uint16_t block = 0;
  for (unsigned i = 0; i < address_bits; ++i) block = (block << 1) | bits[2 + i];
  // The upper four address lines on 64-Kbit EEPROMs are ignored.
  block &= 0x03FF;
  if (block >= eeprom_block_count()) return;
  if (read) {
    eeprom_.read_block = block;
    return;
  }
  std::array<std::uint8_t, 8> data{};
  for (unsigned i = 0; i < 64; ++i) {
    data[i / 8] |= bits[2 + address_bits + i] << (7 - i % 8);
  }
  if (eeprom_write_block(block, data)) eeprom_.busy_cycles = kEepromWriteCycles;
}

std::optional<std::array<std::uint8_t, 8>> MemoryBus::take_eeprom_response() {
  if (!eeprom_.read_block) return std::nullopt;
  const auto data = eeprom_read_block(*eeprom_.read_block);
  eeprom_.read_block.reset();
  return data;
}

std::uint16_t MemoryBus::eeprom_block_count() const {
  if (game_pak_save_type_ != GamePakSaveType::eeprom512 &&
      game_pak_save_type_ != GamePakSaveType::eeprom8k) {
    return 0;
  }
  return static_cast<std::uint16_t>(game_pak_save_.size() / 8U);
}

bool MemoryBus::eeprom_write_block(std::uint16_t block_index,
                                   const std::array<std::uint8_t, 8>& data) {
  const std::uint16_t block_count = eeprom_block_count();
  if (block_count == 0 || block_index >= block_count) {
    return false;
  }

  std::copy(data.begin(), data.end(), game_pak_save_.begin() + (block_index * 8U));
  return true;
}

std::optional<std::array<std::uint8_t, 8>> MemoryBus::eeprom_read_block(
    std::uint16_t block_index) const {
  const std::uint16_t block_count = eeprom_block_count();
  if (block_count == 0 || block_index >= block_count) {
    return std::nullopt;
  }

  std::array<std::uint8_t, 8> data{};
  std::copy_n(game_pak_save_.begin() + (block_index * 8U), data.size(), data.begin());
  return data;
}

bool MemoryBus::import_game_pak_save(GamePakSaveType type,
                                     const std::vector<std::uint8_t>& data) {
  const std::size_t size = save_size_for_type(type);
  if (size == 0 || data.size() != size) {
    return false;
  }

  eeprom_ = {};
  game_pak_save_type_ = type;
  game_pak_save_ = data;
  if (type == GamePakSaveType::eeprom8k) {
    eeprom_.wide_address = std::any_of(data.begin() + kEeprom512Size, data.end(),
                                       [](std::uint8_t b) { return b != 0xFF; });
  }
  flash_bank_ = 0;
  reset_flash_protocol();
  return true;
}

std::vector<std::uint8_t> MemoryBus::export_game_pak_save() const {
  return game_pak_save_;
}

std::string MemoryBus::debug_output() const {
  return debug_output_;
}

void MemoryBus::clear_debug_output() {
  debug_output_.clear();
  mgba_debug_string_.fill(0);
}

void MemoryBus::drive_open_bus(std::uint32_t value) {
  open_bus_latch_ = value;
  open_bus_latch_valid_ = true;
}

void MemoryBus::clear_open_bus_latch() {
  open_bus_latch_valid_ = false;
}

std::optional<std::uint32_t> MemoryBus::open_bus_latch() const {
  if (!open_bus_latch_valid_) {
    return std::nullopt;
  }
  return open_bus_latch_;
}

std::uint64_t MemoryBus::state_hash() const {
  return compute_state_hash(true);
}

std::uint64_t MemoryBus::compute_state_hash(bool include_rom) const {
  StateHasher hasher;
  hasher.add_bytes(ewram_);
  hasher.add_bytes(iwram_);
  hasher.add_bytes(palette_);
  hasher.add_bytes(vram_);
  hasher.add_bytes(oam_);
  if (include_rom) hasher.add_bytes(rom_bytes());
  hasher.add_u8(static_cast<std::uint8_t>(game_pak_save_type_));
  hasher.add_u8(static_cast<std::uint8_t>(flash_command_state_));
  hasher.add_u8(flash_id_mode_ ? 1U : 0U);
  hasher.add_u8(flash_bank_);
  hasher.add_bool(open_bus_latch_valid_);
  hasher.add_u32(open_bus_latch_);
  hasher.add_bytes(game_pak_save_);
  hasher.add_bytes(mgba_debug_string_);
  hasher.add_bytes(debug_output_);
  if (eeprom_.active()) {
    hasher.add_u16(eeprom_.read_block.value_or(0xFFFF));
    hasher.add_u32(eeprom_.busy_cycles);
    hasher.add_bool(eeprom_.wide_address);
  }
  if (rtc_) {
    // Preserve legacy hashes when migrating a ROM that had no RTC snapshot.
    const CartridgeRtc initial{};
    const auto& r = *rtc_;
    if (r.calendar != initial.calendar || r.fraction || r.control != initial.control ||
        r.readable || r.direction || r.pins || r.command || r.bits || r.transfer != initial.transfer) {
      hasher.add_bytes(r.calendar);
      hasher.add_u32(r.fraction);
      hasher.add_u8(r.control);
      hasher.add_u8(r.readable);
      hasher.add_u8(r.direction);
      hasher.add_u8(r.pins);
      hasher.add_u8(r.command);
      hasher.add_u8(r.bits);
      hasher.add_bytes(r.transfer);
    }
  }
  return hasher.value();
}

MemoryBus::State MemoryBus::save_state() const {
  State state;
  save_state_into(state);
  return state;
}

void MemoryBus::save_state_into(State& state) const {
  state.ewram = ewram_;
  state.iwram = iwram_;
  state.palette = palette_;
  state.vram = vram_;
  state.oam = oam_;
  state.game_pak_rom = rom_bytes();
  state.game_pak_save = game_pak_save_;
  state.game_pak_save_type = game_pak_save_type_;
  state.flash_command_state = flash_command_state_;
  state.flash_id_mode = flash_id_mode_;
  state.flash_bank = flash_bank_;
  state.open_bus_latch = open_bus_latch_;
  state.open_bus_latch_valid = open_bus_latch_valid_;
  state.mgba_debug_string = mgba_debug_string_;
  state.debug_output = debug_output_;
  state.rtc = rtc_;
  state.eeprom = eeprom_;
}

bool MemoryBus::load_state(const State& state) {
  const std::size_t expected_save_size =
      state.game_pak_save_type == GamePakSaveType::none
          ? 0U
          : save_size_for_type(state.game_pak_save_type);
  if (expected_save_size != 0 && state.game_pak_save.size() != expected_save_size) {
    return false;
  }
  if (state.game_pak_save_type == GamePakSaveType::none &&
      !state.game_pak_save.empty()) {
    return false;
  }
  if (static_cast<std::uint8_t>(state.flash_command_state) >
      static_cast<std::uint8_t>(FlashCommandState::bank_select)) {
    return false;
  }
  if (state.flash_bank > 1U ||
      (state.flash_bank != 0U &&
       state.game_pak_save_type != GamePakSaveType::flash128k)) {
    return false;
  }
  if (!state.game_pak_rom.empty() &&
      state.game_pak_rom.size() > kGamePakRomWindowSize) {
    return false;
  }

  const bool has_rtc = contains_ascii_marker(state.game_pak_rom, "SIIRTC_V");
  if (state.rtc && (!has_rtc || !state.rtc->valid())) return false;
  if (state.eeprom.active()) {
    if (state.game_pak_save_type != GamePakSaveType::eeprom512 &&
        state.game_pak_save_type != GamePakSaveType::eeprom8k) return false;
    if ((state.eeprom.wide_address && state.game_pak_save_type != GamePakSaveType::eeprom8k) ||
        state.eeprom.busy_cycles > kEepromWriteCycles ||
        (state.eeprom.read_block && (state.eeprom.busy_cycles ||
         *state.eeprom.read_block >= expected_save_size / 8))) return false;
  }
  eeprom_ = state.eeprom;
  rtc_ = state.rtc;
  if (has_rtc && !rtc_) rtc_.emplace();  // v3-v10 snapshot.

  ewram_ = state.ewram;
  iwram_ = state.iwram;
  palette_ = state.palette;
  vram_ = state.vram;
  oam_ = state.oam;
  game_pak_rom_ = state.game_pak_rom.empty()
                      ? nullptr
                      : std::make_shared<const std::vector<std::uint8_t>>(state.game_pak_rom);
  game_pak_save_ = state.game_pak_save;
  game_pak_save_type_ = state.game_pak_save_type;
  flash_command_state_ = state.flash_command_state;
  flash_id_mode_ = state.flash_id_mode;
  flash_bank_ = state.flash_bank;
  open_bus_latch_ = state.open_bus_latch;
  open_bus_latch_valid_ = state.open_bus_latch_valid;
  mgba_debug_string_ = state.mgba_debug_string;
  debug_output_ = state.debug_output;
  return true;
}

bool MemoryBus::write8(std::uint32_t address, std::uint8_t value) {
  if (write_debug8(address, value)) {
    return true;
  }

  const AddressInfo info = classify(address);
  if (info.region == Region::unknown) {
    return true;
  }
  if (info.region == Region::game_pak_save) {
    return write_game_pak_save_byte(info.offset, value);
  }
  if (info.region == Region::game_pak_rom) {
    return has_game_pak_rom();
  }
  if (info.region == Region::io && io_callbacks_.write16 != nullptr) {
    if (io_callbacks_.write8 != nullptr &&
        io_callbacks_.write8(io_callbacks_.context, address, value)) {
      return true;
    }
    // Byte stores to IO must preserve the sibling byte of the addressed
    // halfword register. Read the current halfword back through the IO
    // facade and merge the stored value into the addressed lane (low byte
    // for even addresses, high lane for odd addresses). Read-only or
    // unmodeled registers reject the resulting write16, so they stay
    // untouched.
    const std::uint32_t aligned = address & ~0x1U;
    std::uint16_t merged = 0;
    if (io_callbacks_.read16 != nullptr) {
      merged = io_callbacks_.read16(io_callbacks_.context, aligned).value_or(0);
    }
    if ((address & 0x1U) != 0) {
      merged = static_cast<std::uint16_t>(
          (merged & 0x00FFU) | (static_cast<std::uint16_t>(value) << 8U));
    } else {
      merged = static_cast<std::uint16_t>((merged & 0xFF00U) | value);
    }
    [[maybe_unused]] const bool handled =
        io_callbacks_.write16(io_callbacks_.context, aligned, merged);
    return true;
  }

  if (!info.writable) {
    return false;
  }

  switch (info.region) {
    case Region::ewram:
      ewram_.at(info.offset) = value;
      return true;
    case Region::iwram:
      iwram_.at(info.offset) = value;
      return true;
    case Region::palette:
      palette_.at(info.offset & ~1U) = value;
      palette_.at((info.offset & ~1U) + 1U) = value;
      return true;
    case Region::vram: {
      const std::uint32_t bank = address & kVramBankMask;
      if (bank >= kTileObjectStart && (bank >= kBitmapObjectStart || !bitmap_video_mode())) {
        return true;
      }
      vram_.at(info.offset & ~1U) = value;
      vram_.at((info.offset & ~1U) + 1U) = value;
      return true;
    }
    case Region::oam:
      return true;
    case Region::bios:
    case Region::io:
    case Region::game_pak_rom:
    case Region::game_pak_save:
    case Region::unknown:
      return false;
  }
  return false;
}

bool MemoryBus::write16(std::uint32_t address, std::uint16_t value) {
  const AddressInfo direct_info = classify(address);
  if (direct_info.region == Region::game_pak_rom) {
    if (rtc_) {
      switch (direct_info.offset) {
        case 0xC4: rtc_->write_pins(value & 15); break;
        case 0xC6: rtc_->direction = value & 15; break;
        case 0xC8: rtc_->readable = value & 1; break;
      }
    }
    return has_game_pak_rom();
  }
  if (direct_info.region == Region::game_pak_save) {
    return write_game_pak_save_byte(direct_info.offset,
                                    static_cast<std::uint8_t>(value & 0xFFU));
  }
  if (write_debug16(address, value)) {
    return true;
  }

  const AddressInfo info = classify(address);
  if (info.region == Region::io && io_callbacks_.write16 != nullptr) {
    const std::uint32_t rotate = (address & 0x1U) * 8U;
    const std::uint32_t aligned = address & ~0x1U;
    const std::uint16_t rotated =
        rotate == 0 ? value
                    : static_cast<std::uint16_t>((value >> rotate) | (value << (16U - rotate)));
    [[maybe_unused]] const bool handled =
        io_callbacks_.write16(io_callbacks_.context, aligned, rotated);
    return true;
  }
  // Chosen unaligned-halfword semantics (deterministic): an odd-address
  // halfword store splits into two byte stores at the addressed lanes. This
  // mirrors the byte-lane symmetry of reads and inherits each region's
  // byte-store rules (palette/VRAM halfword duplication, OAM/BIOS
  // rejection, ROM/SRAM ignored or protocol writes). IO addresses never
  // reach here: they are handled above via the facade for any alignment.
  if ((address % 2) != 0) {
    return write8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
           write8(address + 1U, static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  }
  if (info.region == Region::unknown) {
    return true;
  }

  const AddressInfo b0 = classify(address);
  const AddressInfo b1 = classify(address + 1);
  if (!b0.writable || !b1.writable) {
    return false;
  }

  if (b0.region == Region::palette && b1.region == Region::palette) {
    palette_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    palette_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    return true;
  }
  if (b0.region == Region::vram && b1.region == Region::vram) {
    if (disabled_vram_mirror(address)) {
      return true;
    }
    vram_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    vram_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    return true;
  }
  if (b0.region == Region::oam && b1.region == Region::oam) {
    oam_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    oam_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    return true;
  }

  return write8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
         write8(address + 1, static_cast<std::uint8_t>((value >> 8) & 0xFFU));
}

bool MemoryBus::write32(std::uint32_t address, std::uint32_t value) {
  const AddressInfo direct_info = classify(address);
  if (direct_info.region == Region::game_pak_rom) {
    if (rtc_ && (direct_info.offset == 0xC4 || direct_info.offset == 0xC8)) {
      return write16(address, value & 0xFFFF) && write16(address + 2, value >> 16);
    }
    return has_game_pak_rom();
  }
  if (direct_info.region == Region::game_pak_save) {
    return write_game_pak_save_byte(direct_info.offset,
                                    static_cast<std::uint8_t>(value & 0xFFU));
  }
  if (write_debug32(address, value)) {
    return true;
  }

  const AddressInfo info = classify(address);
  if (info.region == Region::io && io_callbacks_.write32 != nullptr) {
    const std::uint32_t rotate = (address & 0x3U) * 8U;
    const std::uint32_t aligned = address & ~0x3U;
    const std::uint32_t rotated =
        rotate == 0 ? value : (value >> rotate) | (value << (32U - rotate));
    [[maybe_unused]] const bool handled =
        io_callbacks_.write32(io_callbacks_.context, aligned, rotated);
    return true;
  }
  // Chosen unaligned-word semantics (deterministic): a word store whose
  // address is not 4-byte aligned splits into four byte stores at the
  // addressed lanes, so each stored byte lands in the lane a byte/halfword/
  // word read of the same address would fetch it back from. Region-specific
  // byte-store rules apply unchanged (palette/VRAM duplication, OAM/BIOS
  // rejection). ROM and SRAM save writes are handled above as accepted
  // ignored/protocol writes for any alignment; IO addresses are handled
  // above via the facade rotation path.
  if ((address % 4) != 0) {
    return write8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
           write8(address + 1U, static_cast<std::uint8_t>((value >> 8U) & 0xFFU)) &&
           write8(address + 2U, static_cast<std::uint8_t>((value >> 16U) & 0xFFU)) &&
           write8(address + 3U, static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
  }
  if (info.region == Region::unknown) {
    return true;
  }

  const AddressInfo b0 = classify(address);
  const AddressInfo b1 = classify(address + 1);
  const AddressInfo b2 = classify(address + 2);
  const AddressInfo b3 = classify(address + 3);
  if (!b0.writable || !b1.writable || !b2.writable || !b3.writable) {
    return false;
  }

  if (b0.region == Region::palette && b1.region == Region::palette &&
      b2.region == Region::palette && b3.region == Region::palette) {
    palette_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    palette_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    palette_.at(b2.offset) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    palette_.at(b3.offset) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
    return true;
  }
  if (b0.region == Region::vram && b1.region == Region::vram &&
      b2.region == Region::vram && b3.region == Region::vram) {
    if (disabled_vram_mirror(address)) {
      return true;
    }
    vram_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    vram_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    vram_.at(b2.offset) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    vram_.at(b3.offset) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
    return true;
  }
  if (b0.region == Region::oam && b1.region == Region::oam &&
      b2.region == Region::oam && b3.region == Region::oam) {
    oam_.at(b0.offset) = static_cast<std::uint8_t>(value & 0xFFU);
    oam_.at(b1.offset) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    oam_.at(b2.offset) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    oam_.at(b3.offset) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
    return true;
  }

  return write8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
         write8(address + 1, static_cast<std::uint8_t>((value >> 8) & 0xFFU)) &&
         write8(address + 2, static_cast<std::uint8_t>((value >> 16) & 0xFFU)) &&
         write8(address + 3, static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void MemoryBus::reset() {
  soft_reset();
}

void MemoryBus::soft_reset() {
  ewram_.fill(0);
  iwram_.fill(0);
  palette_.fill(0);
  vram_.fill(0);
  oam_.fill(0);
  open_bus_latch_ = 0;
  open_bus_latch_valid_ = false;
  clear_debug_output();
  reset_flash_protocol();
}

void MemoryBus::hard_reset() {
  soft_reset();
  clear_game_pak_rom();
  clear_game_pak_save();
}

void MemoryBus::register_ram_reset(std::uint32_t flags) {
  if ((flags & 0x0001U) != 0) {
    ewram_.fill(0);
  }
  if ((flags & 0x0002U) != 0) {
    // RegisterRamReset preserves the BIOS stack/IRQ area at 03007E00-03007FFF.
    std::fill(iwram_.begin(), iwram_.end() - 0x200, 0);
  }
  if ((flags & 0x0004U) != 0) {
    palette_.fill(0);
  }
  if ((flags & 0x0008U) != 0) {
    vram_.fill(0);
  }
  if ((flags & 0x0010U) != 0) {
    oam_.fill(0);
  }
}

std::size_t MemoryBus::save_size_for_type(GamePakSaveType type) {
  switch (type) {
    case GamePakSaveType::none:
      return 0;
    case GamePakSaveType::sram32k:
      return kSram32kSize;
    case GamePakSaveType::flash64k:
      return kFlash64kSize;
    case GamePakSaveType::flash128k:
      return kFlash128kSize;
    case GamePakSaveType::eeprom512:
      return kEeprom512Size;
    case GamePakSaveType::eeprom8k:
      return kEeprom8kSize;
  }
  return 0;
}

bool MemoryBus::game_pak_save_supports_memory_aperture() const {
  return has_game_pak_save() &&
         (game_pak_save_type_ == GamePakSaveType::sram32k ||
          game_pak_save_type_ == GamePakSaveType::flash64k ||
          game_pak_save_type_ == GamePakSaveType::flash128k);
}

bool MemoryBus::is_flash_save() const {
  return game_pak_save_type_ == GamePakSaveType::flash64k ||
         game_pak_save_type_ == GamePakSaveType::flash128k;
}

std::size_t MemoryBus::flash_effective_offset(std::uint32_t aperture_offset) const {
  const std::size_t bank_base =
      game_pak_save_type_ == GamePakSaveType::flash128k ? flash_bank_ * kFlashBankSize : 0U;
  return bank_base + (aperture_offset % kFlashBankSize);
}

std::optional<std::uint8_t> MemoryBus::read_game_pak_save_byte(
    std::uint32_t aperture_offset) const {
  if (!game_pak_save_supports_memory_aperture()) {
    return std::nullopt;
  }
  if (is_flash_save()) {
    return read_flash_byte(aperture_offset);
  }
  return game_pak_save_.at(aperture_offset % game_pak_save_.size());
}

bool MemoryBus::write_game_pak_save_byte(std::uint32_t aperture_offset,
                                         std::uint8_t value) {
  if (!game_pak_save_supports_memory_aperture()) {
    return false;
  }
  if (is_flash_save()) {
    return write_flash_byte(aperture_offset, value);
  }
  game_pak_save_.at(aperture_offset % game_pak_save_.size()) = value;
  return true;
}

std::optional<std::uint8_t> MemoryBus::read_flash_byte(
    std::uint32_t aperture_offset) const {
  if (!has_game_pak_save() || !is_flash_save()) {
    return std::nullopt;
  }

  if (flash_id_mode_) {
    const std::uint32_t id_offset = aperture_offset % kFlashBankSize;
    if (id_offset == 0) {
      return kFlashManufacturerId;
    }
    if (id_offset == 1) {
      return game_pak_save_type_ == GamePakSaveType::flash128k ? kFlash128DeviceId
                                                               : kFlash64DeviceId;
    }
    return 0xFF;
  }

  return game_pak_save_.at(flash_effective_offset(aperture_offset));
}

bool MemoryBus::write_flash_byte(std::uint32_t aperture_offset, std::uint8_t value) {
  if (!has_game_pak_save() || !is_flash_save()) {
    return false;
  }

  const std::uint32_t command_offset = aperture_offset % kFlashBankSize;
  if (flash_command_state_ == FlashCommandState::idle && value == 0xF0) {
    // Terminate self-timing command sequences / leave product-ID mode. Real
    // flash chips sample 0xF0 without address decoding, so any offset in the
    // save aperture is accepted while idle.
    reset_flash_protocol();
    return true;
  }

  switch (flash_command_state_) {
    case FlashCommandState::idle:
      if (command_offset == kFlashUnlockAddress1 && value == 0xAA) {
        flash_command_state_ = FlashCommandState::unlock1;
        return true;
      }
      return false;
    case FlashCommandState::unlock1:
      if (command_offset == kFlashUnlockAddress2 && value == 0x55) {
        flash_command_state_ = FlashCommandState::unlock2;
        return true;
      }
      reset_flash_protocol();
      return false;
    case FlashCommandState::unlock2:
      if (command_offset != kFlashUnlockAddress1) {
        reset_flash_protocol();
        return false;
      }
      if (value == 0x90) {
        flash_id_mode_ = true;
        flash_command_state_ = FlashCommandState::idle;
        return true;
      }
      if (value == 0xA0) {
        flash_command_state_ = FlashCommandState::program_data;
        return true;
      }
      if (value == 0x80) {
        flash_command_state_ = FlashCommandState::erase_unlock1;
        return true;
      }
      if (value == 0xB0) {
        flash_command_state_ = FlashCommandState::bank_select;
        return true;
      }
      if (value == 0xF0) {
        reset_flash_protocol();
        return true;
      }
      reset_flash_protocol();
      return false;
    case FlashCommandState::program_data: {
      const std::size_t data_offset = flash_effective_offset(aperture_offset);
      game_pak_save_.at(data_offset) = static_cast<std::uint8_t>(game_pak_save_.at(data_offset) & value);
      flash_command_state_ = FlashCommandState::idle;
      return true;
    }
    case FlashCommandState::erase_unlock1:
      if (command_offset == kFlashUnlockAddress1 && value == 0xAA) {
        flash_command_state_ = FlashCommandState::erase_unlock2;
        return true;
      }
      reset_flash_protocol();
      return false;
    case FlashCommandState::erase_unlock2:
      if (command_offset == kFlashUnlockAddress2 && value == 0x55) {
        flash_command_state_ = FlashCommandState::erase_command;
        return true;
      }
      reset_flash_protocol();
      return false;
    case FlashCommandState::erase_command:
      if (command_offset == kFlashUnlockAddress1 && value == 0x10) {
        std::fill(game_pak_save_.begin(), game_pak_save_.end(), 0xFF);
        flash_command_state_ = FlashCommandState::idle;
        return true;
      }
      if (value == 0x30) {
        const std::size_t data_offset = flash_effective_offset(aperture_offset);
        const std::size_t sector_start = (data_offset / kFlashSectorSize) * kFlashSectorSize;
        std::fill_n(game_pak_save_.begin() + sector_start, kFlashSectorSize, 0xFF);
        flash_command_state_ = FlashCommandState::idle;
        return true;
      }
      reset_flash_protocol();
      return false;
    case FlashCommandState::bank_select:
      if (command_offset == kFlashBankSelectAddress) {
        flash_bank_ = game_pak_save_type_ == GamePakSaveType::flash128k
                          ? static_cast<std::uint8_t>(value & 0x01U)
                          : 0U;
        flash_command_state_ = FlashCommandState::idle;
        return true;
      }
      reset_flash_protocol();
      return false;
  }
  reset_flash_protocol();
  return false;
}

bool MemoryBus::write_debug8(std::uint32_t address, std::uint8_t value) {
  if (address >= kMgbaDebugStringStart && address <= kMgbaDebugStringEnd) {
    mgba_debug_string_.at(address - kMgbaDebugStringStart) = value;
    return true;
  }
  if (address == kNoCashGbaDebugChar) {
    debug_output_.push_back(static_cast<char>(value));
    return true;
  }
  return false;
}

bool MemoryBus::write_debug16(std::uint32_t address, std::uint16_t value) {
  if (address == kMgbaDebugEnable) {
    return true;
  }
  if (address == kMgbaDebugFlags) {
    flush_mgba_debug_string(value);
    return true;
  }
  if (address >= kMgbaDebugStringStart && address < kMgbaDebugStringEnd) {
    return write_debug8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
           write_debug8(address + 1, static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  }
  if (address == kNoCashGbaDebugChar) {
    debug_output_.push_back(static_cast<char>(value & 0xFFU));
    debug_output_.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    return true;
  }
  return false;
}

bool MemoryBus::write_debug32(std::uint32_t address, std::uint32_t value) {
  if (address >= kMgbaDebugStringStart && address <= kMgbaDebugStringEnd - 3U) {
    return write_debug8(address, static_cast<std::uint8_t>(value & 0xFFU)) &&
           write_debug8(address + 1, static_cast<std::uint8_t>((value >> 8U) & 0xFFU)) &&
           write_debug8(address + 2, static_cast<std::uint8_t>((value >> 16U) & 0xFFU)) &&
           write_debug8(address + 3, static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
  }
  if (address == kNoCashGbaDebugChar) {
    debug_output_.push_back(static_cast<char>(value & 0xFFU));
    debug_output_.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    debug_output_.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    debug_output_.push_back(static_cast<char>((value >> 24U) & 0xFFU));
    return true;
  }
  if (address == kNoCashGbaDebugOut) {
    for (std::uint32_t offset = 0; offset < 256U; ++offset) {
      const std::optional<std::uint8_t> byte = read8(value + offset);
      if (!byte.has_value() || byte.value() == 0) {
        break;
      }
      debug_output_.push_back(static_cast<char>(byte.value()));
    }
    return true;
  }
  return false;
}

void MemoryBus::flush_mgba_debug_string(std::uint16_t flags) {
  if ((flags & 0x0100U) == 0) {
    return;
  }
  for (const std::uint8_t byte : mgba_debug_string_) {
    if (byte == 0) {
      break;
    }
    debug_output_.push_back(static_cast<char>(byte));
  }
  if (debug_output_.empty() || debug_output_.back() != '\n') {
    debug_output_.push_back('\n');
  }
}

void MemoryBus::reset_flash_protocol() {
  // Clears command/ID protocol state only. Bank selection survives: exiting
  // ID mode or aborting a sequence must not collapse a flash128k back to
  // bank 0 (the bank register is only reset when the save backing itself is
  // replaced or cleared).
  flash_command_state_ = FlashCommandState::idle;
  flash_id_mode_ = false;
}

}  // namespace gba::core
