#pragma once

#include "gba/core/memory_bus.hpp"

#include <cstdint>
#include <vector>

namespace gba::core {

class CoreSession;

enum class SaveStateDecodeStatus : std::uint8_t {
  ok,
  too_small,
  bad_magic,
  unsupported_version,
  corrupt_payload,
  restore_rejected,
  // Decoded payload is structurally valid and passed every component loader
  // policy, but the restored machine hashes to a different value than the
  // hash stored in the blob header. The target session is NOT mutated.
  state_hash_mismatch,
};

struct SaveStateDecodeResult {
  SaveStateDecodeStatus status = SaveStateDecodeStatus::ok;
  std::uint32_t version = 0;
  std::uint64_t encoded_state_hash = 0;
};

// Wire format (little-endian, fixed-width, no padding):
//   u32 magic "GBSS", u32 version, u64 CoreSession state_hash, then the full
//   machine snapshot in a fixed field order: CPU registers/flags/banks,
//   MemoryBus RAM regions + cartridge blobs + flash FSM + open-bus latch +
//   debug surfaces, InterruptController IE/IF/IME, Timers, DMA channels,
//   PPU timing registers, APU channels/FIFOs/buffers, keypad, WAITCNT, BIOS
//   mode, serial/SIO IO state, and the complete scheduler state.
// Version history:
//   1-2: partial snapshots (visible CPU regs + CPSR, WAITCNT, keypad, IE/IF/
//        IME, scheduler_cycles + halted, Timers incl. prescaler_remainder,
//        ROM/save/type only). No longer decodable.
//   3  : complete-machine capture; every component serialized through its
//        own State struct. TimerState::prescaler_remainder dropped.
//   4  : adds saved outer HLE IRQ frames. Version 3 remains readable.
//   5  : hashes all bytes of active/outer IRQ registers and wave RAM words.
//        Layout unchanged; v3/v4 retain their historical integrity calculation.
//   6  : adds pending HLE work and its owning IRQ depth. Versions 3-5 readable.
//   7  : stores the vertical window latch. Versions 3-6 verify their original
//        hashes before deriving the latch from the saved window registers.
//   8  : records pending IntrWait masks at each suspended IRQ depth.
//   9  : stores per-channel startup delays when immediate DMA is pending.
//   10 : adds sampled display enables, evaluated OAM and affine/mosaic history.
//   11 : adds optional cartridge RTC and in-flight serial data after display history.
//   12 : preserves EEPROM read selection and remaining program time.
//   13 : retains pending text enables and fetched tile indices.
//   14 : appends guest PSG register latches, timers, envelopes and sweep.
//        Machines without guest PSG state keep the v13 format byte-for-byte.
class SaveStateCodec {
 public:
  static constexpr std::uint32_t kMagic = 0x53534247;  // GBSS, little-endian.
  static constexpr std::uint32_t kBaseVersion = 13;
  static constexpr std::uint32_t kVersion = 14;

  [[nodiscard]] static std::vector<std::uint8_t> encode(const CoreSession& session);
  [[nodiscard]] static SaveStateDecodeResult decode_into(
      CoreSession& session, const std::vector<std::uint8_t>& bytes);
};

}  // namespace gba::core
