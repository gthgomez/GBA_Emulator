#include "gba/core/core_session.hpp"
#include "gba/core/dma_controller.hpp"
#include "gba/core/io_registers.hpp"
#include "gba/core/keypad.hpp"
#include "gba/core/memory_bus.hpp"
#include "gba/core/save_state_codec.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>
#include <vector>

#include "test_helpers.hpp"

namespace {
void guest_psg_round_trip() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto target = std::make_unique<CoreSession>();
  auto& memory = source->memory();
  expect(memory.write16(0x04000084, 0x0080) && memory.write16(0x04000080, 0x1177) &&
             memory.write16(0x04000060, 0x002A) && memory.write16(0x04000062, 0xC382) &&
             memory.write16(0x04000064, 0xC401),
         "program guest square with sweep, length and envelope");
  (void)source->apu().tick(12345);
  const auto data = SaveStateCodec::encode(*source);
  const auto decoded = SaveStateCodec::decode_into(*target, data);
  expect(data.at(4) == 14 && decoded.version == SaveStateCodec::kVersion &&
             decoded.status == SaveStateDecodeStatus::ok &&
             source->state_hash() == target->state_hash(),
         "guest PSG snapshot reproduces immediate machine hash");
  expect(SaveStateCodec::encode(*target) == data, "PSG re-encoding is byte stable");

  // Exercise both envelope and sweep clocks after a mid-period restore.
  bool audible = false;
  for (unsigned i = 0; i < 1800; ++i) {
    (void)source->apu().tick(512);
    (void)target->apu().tick(512);
    auto a = source->apu().last_mixed_sample();
    auto b = target->apu().last_mixed_sample();
    audible |= a.left != 0 || a.right != 0;
    expect(a.left == b.left && a.right == b.right, "PSG sample changes after restore");
  }
  expect(audible && source->state_hash() == target->state_hash(),
         "guest sound is audible and deterministic after restore");

  constexpr std::size_t psg_size = 1 + 16 * 2 + 4 * 2 + 4 * 4 + 4 + 2 + 1 + 2;
  const auto prior = target->state_hash();
  auto reject = [&](const auto& invalid) {
    expect(SaveStateCodec::decode_into(*target, invalid).status != SaveStateDecodeStatus::ok &&
               target->state_hash() == prior,
           "invalid PSG snapshot must leave the session unchanged");
  };
  auto invalid = data;
  invalid[4] = 13;
  reject(invalid);
  invalid = data;
  invalid.back() = 2;
  reject(invalid);
  invalid = data;
  invalid.at(data.size() - psg_size) = 0;
  reject(invalid);
  invalid = data;
  invalid.at(data.size() - psg_size - 1) &= 0xBF;
  reject(invalid);
  invalid = data;
  invalid.pop_back();
  reject(invalid);
  invalid = data;
  invalid.push_back(0);
  reject(invalid);
  // A valid write-only frequency bit must still participate in the hash.
  invalid = data;
  invalid.at(data.size() - psg_size + 1 + 2 * 2) ^= 1;
  reject(invalid);
}

void eeprom_dma_round_trip() {
  using namespace gba::core;
  constexpr std::uint32_t serial = 0x0DFFFF00, buffer = 0x02000100;
  const std::array<std::uint8_t, 8> pattern{0xCD, 0x12, 0x42, 0, 0xFF, 0x01, 0x80, 0x69};
  // The SDK marker does not identify capacity. Exercise an explicit small
  // backing and both address widths on the automatically selected backing.
  for (unsigned trial : {0U, 1U, 2U}) {
    auto source = std::make_unique<CoreSession>();
    auto restored = std::make_unique<CoreSession>();
    auto& bus = source->memory();
    const bool small = trial != 2;
    std::vector<std::uint8_t> rom(small ? 256 : 0x01000002, 0);
    for (char c : std::string_view("EEPROM_V124")) rom.push_back(c);
    expect(bus.load_game_pak_rom(rom) && bus.detect_game_pak_save_type() == GamePakSaveType::eeprom8k,
           "EEPROM marker defaults to backing large enough for both protocols");
    const auto type = trial == 0 ? GamePakSaveType::eeprom512 : *bus.detect_game_pak_save_type();
    expect(bus.configure_game_pak_save(type), "EEPROM backing configured");
    expect(bus.read16(0x0D000000) == (small ? 1 : 0) && bus.read16(serial) == 1,
           "large ROM only maps the final 256 bytes to EEPROM");
    auto transfer = [&](CoreSession& machine, bool request, unsigned count,
                        std::uint32_t port = 0x0DFFFF00) {
      auto& dma = machine.dma();
      dma.write_source(3, request ? buffer : port);
      dma.write_destination(3, request ? port : buffer);
      dma.write_word_count(3, count);
      dma.write_control(3, 0x8000);
      const auto burst = machine.scheduler().advance_devices(3).immediate_dma;
      expect(burst.units_transferred == count && burst.bus_cycles > count &&
                 !burst.unsupported_request && !dma.enabled(3), "complete DMA3 serial burst");
    };
    const unsigned width = small ? 6 : 14;
    const unsigned block = small ? 63 : 1023;
    auto send = [&](bool read, bool stop = false) {
      unsigned n = 0;
      auto bit = [&](unsigned b) {
        expect(bus.write16(buffer + 2 * n++, 0xA55A | (b & 1)), "write serial bit to EWRAM");
      };
      bit(1);
      bit(read);
      for (unsigned i = width; i > 0; --i) bit(block >> (i - 1));
      if (!read) {
        for (auto byte : pattern) {
          for (int i = 7; i >= 0; --i) bit(byte >> i);
        }
      }
      bit(stop);
      transfer(*source, true, n);
    };
    const auto erased = bus.export_game_pak_save();
    auto legacy = SaveStateCodec::encode(*source);
    legacy[4] = 11;
    expect(SaveStateCodec::decode_into(*restored, legacy).status == SaveStateDecodeStatus::ok &&
               restored->state_hash() == source->state_hash(), "v11 EEPROM decodes idle");
    send(false, true);
    expect(bus.export_game_pak_save() == erased && bus.read16(serial) == 1,
           "bad stop bit preserves the last save");
    send(false);
    expect(bus.eeprom_read_block(block) == pattern && bus.read16(serial) == 0,
           "write commits in stream order and EEPROM reports busy");
    const auto pending = SaveStateCodec::encode(*source);
    expect(SaveStateCodec::decode_into(*restored, pending).status == SaveStateDecodeStatus::ok &&
               restored->state_hash() == source->state_hash(), "snapshot preserves program latency");
    for (auto* machine : {source.get(), restored.get()}) {
      (void)machine->scheduler().advance_devices(MemoryBus::kEepromWriteCycles - 1);
      expect(machine->memory().read16(serial) == 0, "busy before program completes");
      (void)machine->scheduler().advance_devices(1);
      expect(machine->memory().read16(serial) == 1, "ready after program completes");
    }
    const auto raw = bus.export_game_pak_save();
    expect(bus.configure_game_pak_save(type) && bus.import_game_pak_save(type, raw),
           "reopen raw EEPROM bytes");
    if (!small) {
      // A syntactically complete short write could also be a truncated
      // 81-bit packet. Reject it after evidence of a wide chip.
      for (unsigned i = 0; i < 73; ++i) {
        expect(bus.write16(buffer + i * 2, i == 0), "stage short write");
      }
      transfer(*source, true, 73);
      expect(bus.export_game_pak_save() == raw && bus.read16(serial) == 1,
             "wide EEPROM rejects truncated write after battery reopen");
    }
    send(true);
    transfer(*source, false, 68, 0x0DFFFF80);
    expect(bus.read16(buffer) == 1, "crossing out of WS2 cannot return EEPROM payload");
    transfer(*source, false, 68);
    expect(bus.read16(buffer) == 1, "invalid burst cannot leave a stale read selected");
    send(true);
    const auto selected = SaveStateCodec::encode(*source);
    auto damaged = selected;
    damaged.at(damaged.size() - 5) = 0x7F;
    const auto prior = restored->state_hash();
    expect(SaveStateCodec::decode_into(*restored, damaged).status == SaveStateDecodeStatus::restore_rejected &&
               restored->state_hash() == prior, "out-of-range EEPROM selection refused atomically");
    damaged = selected;
    damaged[4] = 11;
    expect(SaveStateCodec::decode_into(*restored, damaged).status == SaveStateDecodeStatus::corrupt_payload &&
               restored->state_hash() == prior, "old versions cannot contain an EEPROM extension");
    expect(SaveStateCodec::decode_into(*restored, selected).status == SaveStateDecodeStatus::ok,
           "restore between read request and response");
    for (auto* machine : {source.get(), restored.get()}) {
      transfer(*machine, false, 68);
      for (unsigned i = 0; i < 68; ++i) {
        const unsigned j = i - 4;
        const auto expected = i < 4 ? 0 : (pattern[j / 8] >> (7 - j % 8)) & 1;
        expect(machine->memory().read16(buffer + 2 * i) == expected,
               "EEPROM response has four dummy bits followed by MSB-first bytes");
      }
      transfer(*machine, false, 68);
      expect(machine->memory().read16(buffer) == 1, "read selection consumed once");
    }
    expect(source->state_hash() == restored->state_hash(), "matched serial replay");
  }
}

void cartridge_clock_test() {
  using namespace gba::core;
  constexpr std::uint32_t data = 0x080000C4, direction = data + 2, enable = data + 4;
  auto source = std::make_unique<CoreSession>();
  auto restored = std::make_unique<CoreSession>();
  auto& bus = source->memory();
  std::vector<std::uint8_t> rom(256);
  rom[0xC4] = 0xAB;
  expect(bus.load_game_pak_rom(rom) && bus.write16(enable, 1) && bus.read16(data) == 0xAB,
         "GPIO absent without clock signature");
  for (char c : std::string_view("SIIRTC_V001")) rom.push_back(c);
  expect(bus.load_game_pak_rom(rom) && bus.read16(data) == 0xAB,
         "write-only GPIO initially exposes ROM bytes");

  auto old = SaveStateCodec::encode(*source);
  old.resize(old.size() - 25);  // Strip extension flags and 24-byte RTC.
  const auto initial_hash = restored->state_hash();
  expect(SaveStateCodec::decode_into(*restored, old).status == SaveStateDecodeStatus::corrupt_payload &&
             restored->state_hash() == initial_hash, "v11 cannot omit its initial RTC extension");
  old[4] = 10;
  expect(SaveStateCodec::decode_into(*restored, old).status == SaveStateDecodeStatus::ok &&
             restored->state_hash() == source->state_hash(),
         "legacy clock cartridge migrates with the original hash");

  auto send = [&](unsigned byte, bool msb_first) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      const unsigned mask = 4 | (((byte >> (msb_first ? 7 - bit : bit)) & 1) << 1);
      expect(bus.write16(data, mask) && bus.write16(data, mask | 1), "RTC clock writes");
    }
  };
  auto command = [&](unsigned cmd) {
    expect(bus.write16(enable, 1) && bus.write16(direction, 7) && bus.write16(data, 1) &&
               bus.write16(data, 5), "RTC select");
    send(cmd, true);
    if (cmd & 1) expect(bus.write16(direction, 5), "RTC input");
  };
  auto receive = [&](MemoryBus& active) {
    unsigned value = 0;
    for (unsigned bit = 0; bit < 8; ++bit) {
      expect(active.write16(data, 4) && active.write16(data, 4) && active.write16(data, 5),
             "duplicate low write is not a new edge");
      value |= ((active.read16(data).value() >> 1) & 1) << bit;
    }
    return value;
  };
  command(0x63);
  expect(receive(bus) == 0x40, "24 hour clock with no power failure");
  command(0x64);
  for (unsigned n : {0x24, 0x02, 0x28, 3, 0x23, 0x59, 0x59}) send(n, false);
  (void)source->scheduler().advance_devices(CartridgeRtc::kCyclesPerSecond - 1);
  command(0x65);
  expect(receive(bus) == 0x24 && receive(bus) == 2, "BCD date transferred LSB first");
  auto encoded = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*restored, encoded).status == SaveStateDecodeStatus::ok &&
             restored->state_hash() == source->state_hash(), "restore within a serial read");
  for (auto version : {11U, 12U}) {
    auto legacy = encoded;
    legacy[4] = static_cast<std::uint8_t>(version);
    expect(SaveStateCodec::decode_into(*restored, legacy).status == SaveStateDecodeStatus::ok &&
               restored->state_hash() == source->state_hash(), "legacy RTC transfer replays");
  }
  auto broken = encoded;
  broken.back() ^= 1;
  const auto before = restored->state_hash();
  expect(SaveStateCodec::decode_into(*restored, broken).status ==
             SaveStateDecodeStatus::state_hash_mismatch && restored->state_hash() == before,
         "corrupted clock transfer rejected atomically");
  broken = encoded;
  broken.at(encoded.size() - 23) = 13;
  expect(SaveStateCodec::decode_into(*restored, broken).status ==
             SaveStateDecodeStatus::restore_rejected && restored->state_hash() == before,
         "invalid month rejected before clock can advance");
  for (auto* machine : {source.get(), restored.get()}) {
    (void)machine->scheduler().advance_devices(1);
    for (unsigned n : {0x28, 3, 0xA3, 0x59, 0x59}) {
      expect(receive(machine->memory()) == n, "response latched across midnight");
    }
  }
  expect(source->state_hash() == restored->state_hash(), "same clock after snapshot replay");
  command(0x65);
  for (unsigned n : {0x24, 2, 0x29, 4, 0, 0, 0}) expect(receive(bus) == n, "leap day");
  command(0x66);
  for (unsigned n : {0x13, 0x37, 0x04}) send(n, false);
  command(0x62);
  send(0, false);
  command(0x67);
  expect(receive(bus) == 0x81 && receive(bus) == 0x37 && receive(bus) == 4,
         "12-hour PM transfer");
  command(0x66);
  for (unsigned n : {0x0A, 0x42, 0}) send(n, false);
  command(0x67);
  expect(receive(bus) == 0x81 && receive(bus) == 0x37, "invalid BCD rejected atomically");
  command(0x60);
  command(0x63);
  expect(receive(bus) == 0, "force reset restores control defaults");
}

void wave_integrity_test() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto initial = source->apu().save_state();
  for (std::size_t bank = 0; bank < initial.wave_ram_banks.size(); ++bank) {
    for (std::size_t word = 0; word < initial.wave_ram_banks[bank].size(); ++word) {
      initial.wave_ram_banks[bank][word] = 0x9182 + bank * 0x1000 + word * 0x111;
    }
  }
  expect(source->apu().load_state(initial), "seed both wave RAM banks");
  const auto encoded = SaveStateCodec::encode(*source);
  const auto apu_hash = source->apu().state_hash();
  auto target = std::make_unique<CoreSession>();
  const auto target_hash = target->state_hash();
  for (std::size_t bank = 0; bank < initial.wave_ram_banks.size(); ++bank) {
    for (std::size_t word = 0; word < initial.wave_ram_banks[bank].size(); ++word) {
      for (unsigned byte = 0; byte < 2; ++byte) {
        auto altered = initial;
        altered.wave_ram_banks[bank][word] ^= 1U << (byte * 8);
        expect(source->apu().load_state(altered), "alter wave RAM byte");
        expect(source->apu().state_hash() != apu_hash,
               "wave RAM low and high bytes affect APU hash");
        const auto altered_bytes = SaveStateCodec::encode(*source);
        auto tampered = encoded;
        std::size_t payload_differences = 0;
        for (std::size_t i = 16; i < encoded.size(); ++i) {
          if (encoded[i] != altered_bytes[i]) {
            tampered[i] = altered_bytes[i];
            ++payload_differences;
          }
        }
        expect(payload_differences == 1, "corruption changes one wave RAM byte");
        expect(SaveStateCodec::decode_into(*target, tampered).status ==
                   SaveStateDecodeStatus::state_hash_mismatch,
               "codec rejects corruption of every wave RAM byte");
        expect(target->state_hash() == target_hash,
               "wave corruption rejection preserves target");
      }
    }
  }
  expect(source->apu().load_state(initial), "restore uncorrupted wave RAM");
  // Golden hash from the v4 encoder for this nonzero two-bank wave fixture.
  for (const unsigned version : {3U, 4U}) {
    auto legacy = encoded;
    legacy.pop_back(); // The vertical window latch was added in v7.
    legacy.resize(legacy.size() - 4); // Pending-work count was added in v6.
    legacy[4] = version;
    constexpr std::uint64_t legacy_hash = 839431053314699171ULL;
    for (unsigned i = 0; i < 8; ++i) legacy[8 + i] = (legacy_hash >> (8 * i)) & 0xff;
    if (version == 3) legacy.resize(legacy.size() - 4);
    expect(SaveStateCodec::decode_into(*target, legacy).status ==
               SaveStateDecodeStatus::ok,
           "legacy nonzero wave RAM snapshot remains readable");
    expect(target->state_hash() == source->state_hash(),
           "legacy wave RAM migrates to the full machine hash");
  }
  auto version5 = encoded;
  version5[4] = 5;
  version5.resize(version5.size() - 5);
  expect(SaveStateCodec::decode_into(*target, version5).status ==
             SaveStateDecodeStatus::ok,
         "v5 full-word hash snapshot remains readable");
  expect(target->state_hash() == source->state_hash(),
         "v5 state migrates without pending work");
  auto version6 = encoded;
  version6[4] = 6;
  version6.pop_back();
  expect(SaveStateCodec::decode_into(*target, version6).status ==
             SaveStateDecodeStatus::ok,
         "v6 snapshot remains readable");
  expect(target->state_hash() == source->state_hash(), "v6 state without windows is unchanged");
}

void window_latch_test() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto target = std::make_unique<CoreSession>();
  expect(source->ppu().write_lcd_control(0x04000046, 0x50E4), "set a window with unreachable bottom");
  source->ppu().tick(PpuTiming::kCyclesPerFrame, source->interrupts());
  expect(source->ppu().scanline_render_control().vertical_window_mask == 2,
         "the still-active window carries into the next frame");
  const auto blob = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*target, blob).status == SaveStateDecodeStatus::ok,
         "active windows survive a new snapshot");
  expect(target->state_hash() == source->state_hash(), "restored window latch is in machine hash");
  expect(target->ppu().scanline_render_control().vertical_window_mask == 2,
         "restore retains the active window before reaching its start again");
  auto damaged = blob;
  damaged.back() ^= 1;
  expect(SaveStateCodec::decode_into(*target, damaged).status == SaveStateDecodeStatus::state_hash_mismatch,
         "window latch corruption is detected before changing the target");
  damaged.back() = 4;
  expect(SaveStateCodec::decode_into(*target, damaged).status == SaveStateDecodeStatus::restore_rejected,
         "reject reserved latch bits before changing the target");
  expect(target->state_hash() == source->state_hash(), "a bad latch leaves the target untouched");

  auto old_ppu = source->ppu().save_state();
  old_ppu.vertical_window_mask = 0;
  expect(source->ppu().load_state(old_ppu), "clear the derived latch for a v6 fixture");
  auto legacy = SaveStateCodec::encode(*source);
  legacy[4] = 6;
  legacy.pop_back();
  expect(SaveStateCodec::decode_into(*target, legacy).status == SaveStateDecodeStatus::ok,
         "v6 verifies the historical hash before restoring the derived latch");
  expect(target->ppu().scanline_render_control().vertical_window_mask == 2,
         "v6 derives a window that stayed open across frame wrap");
}
void late_text_enable_test() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto restored = std::make_unique<CoreSession>();
  auto& bus = source->memory();
  auto& ppu = source->ppu();
  constexpr auto line = PpuTiming::kCyclesPerLine;
  constexpr auto blank = PpuTiming::kHblankFlagCycles;
  constexpr auto display = 0x04000000U;
  // Distinguish the final fetched tile from the first and last visible
  // tiles. The right-edge prefetch uses bank 1 and a horizontal flip.
  expect(ppu.write_lcd_control(display, 0x100) &&
             ppu.write_lcd_control(display + 8, 0x100) &&
             bus.write16(0x06000800 + 30 * 2, 0x1401) &&
             bus.write32(0x06000020 + 2 * 4, 0x11112222) &&
             bus.write32(0x06000000 + 4 * 4, 0x33333333) &&
             bus.write16(0x05000006, 3) && bus.write16(0x05000022, 1) &&
             bus.write16(0x05000024, 2), "seed distinct text rows");
  (void)source->scheduler().advance_devices(2 * line + blank);
  expect(ppu.write_lcd_control(display, 0), "gate text during HBlank");
  // The retained data survives a VRAM overwrite, but palette changes are live.
  expect(bus.write32(0x06000020 + 2 * 4, 0) && bus.write16(0x05000022, 7),
         "overwrite tile and recolor its indices");
  (void)source->scheduler().advance_devices(2 * line - blank + 47);
  expect(ppu.write_lcd_control(display, 0x100), "late enable misses map slot");
  const auto pending = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*restored, pending).status == SaveStateDecodeStatus::ok &&
             source->state_hash() == restored->state_hash(), "restore pending fetch and gate");
  const auto before = restored->state_hash();
  for (int trial = 0; trial < 4; ++trial) {
    auto bad = pending;
    if (trial == 0) bad[4] = 12;
    if (trial == 1) bad.pop_back();
    if (trial == 2) bad.at(bad.size() - 40) = 48;  // future enable
    if (trial == 3) bad.back() ^= 1;
    expect(SaveStateCodec::decode_into(*restored, bad).status != SaveStateDecodeStatus::ok &&
               restored->state_hash() == before, "invalid fetch history rejected atomically");
  }
  for (auto* machine : {source.get(), restored.get()}) {
    (void)machine->scheduler().advance_devices(PpuTiming::kVisibleCycles - 47);
    PpuRenderer renderer;
    auto control = machine->ppu().scanline_render_control();
    const auto render = [&] {
      (void)renderer.render_scanline(machine->memory(), control, 4);
      return renderer.framebuffer().data() + 4 * PpuRenderer::kScreenWidth;
    };
    const auto* row = render();
    expect(row[0] == 0 && row[1] == 0 && row[2] == 7 && row[3] == 7 &&
               row[4] == 2 && row[7] == 2 && row[8] == 3,
           "gate hides two dots, retained tile ends at next map fetch");
    control.text.enabled_at[0] = 31;
    expect(render()[0] == 3, "enable before first map slot fetches current tile");
    control.text.enabled_at[0] = 37;
    control.bg_scroll_x[0] = 3;
    row = render();
    expect(row[0] == 7 && row[1] == 2 && row[4] == 2 && row[5] == 3,
           "fine scroll changes both tile column and next map slot");
    (void)machine->scheduler().advance_devices(line - PpuTiming::kVisibleCycles);
    expect(machine->ppu().scanline_render_control().text.enabled_at[0] == 0,
           "enable delay expires on the next line");
  }
  expect(source->state_hash() == restored->state_hash(), "late text replay is deterministic");
}

void display_history_snapshot_test() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto target = std::make_unique<CoreSession>();
  auto& ppu = source->ppu();
  auto& irq = source->interrupts();
  expect(ppu.write_lcd_control(0x04000000, 0x0403), "arm bitmap BG2");
  expect(ppu.write_lcd_control(0x04000022, 0xFF00), "set negative affine row step");
  // Match the measured layer-enable boundary exercised in ppu_timing_test.
  constexpr unsigned sample_cycle = 36;
  ppu.tick(2 * PpuTiming::kCyclesPerLine + sample_cycle - 1, irq);
  expect((ppu.scanline_render_control().dispcnt & 0x0400) == 0, "enable awaits third sample");
  const auto pending = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*target, pending).status == SaveStateDecodeStatus::ok &&
             target->state_hash() == source->state_hash(), "restore one cycle before sampling");
  for (auto* machine : {source.get(), target.get()}) {
    machine->ppu().tick(1, machine->interrupts());
    expect((machine->ppu().scanline_render_control().dispcnt & 0x0400) != 0,
           "enable matures at the sample");
  }
  expect(target->state_hash() == source->state_hash(), "third sample survives restore");
  expect(ppu.write_lcd_control(0x04000028, 0x1200), "write current line reference");
  expect(ppu.scanline_render_control().bg_reference_x[2] == 0x1200, "reload current scanline");
  ppu.tick(PpuTiming::kHblankFlagCycles - sample_cycle, irq);
  expect(ppu.scanline_render_control().bg_reference_x[2] == 0x1100, "subtract one row step");
  expect(ppu.write_lcd_control(0x04000028, 0x0500), "rewrite during HBlank");
  expect(source->memory().write16(0x07000000, 17), "write sprite attribute before evaluation");
  ppu.latch_oam(source->memory().oam());
  expect(source->memory().write16(0x07000000, 35), "overwrite live OAM after evaluation");
  const auto bytes = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*target, bytes).status == SaveStateDecodeStatus::ok &&
             target->state_hash() == source->state_hash(), "codec restores display pipeline");
  expect(target->ppu().evaluated_oam() && (*target->ppu().evaluated_oam())[0] == 17 &&
             target->memory().oam()[0] == 35, "evaluated and live OAM stay distinct");
  for (auto* machine : {source.get(), target.get()}) {
    machine->ppu().tick(PpuTiming::kCyclesPerLine - PpuTiming::kHblankFlagCycles,
                        machine->interrupts());
    expect(machine->ppu().scanline_render_control().bg_reference_x[2] == 0x0500,
           "HBlank rewrite sets next line directly");
    expect(machine->ppu().write_lcd_control(0x04000000, 3), "clear BG2");
    expect((machine->ppu().scanline_render_control().dispcnt & 0x0400) == 0,
           "disable gates current line immediately");
  }
  expect(target->state_hash() == source->state_hash(), "subsequent display state replays");
  auto corrupt = bytes;
  corrupt[corrupt.size() - 18] ^= 0x80;  // Last byte of evaluated OAM.
  const auto before = target->state_hash();
  expect(SaveStateCodec::decode_into(*target, corrupt).status == SaveStateDecodeStatus::state_hash_mismatch &&
             target->state_hash() == before, "damaged evaluated OAM cannot mutate running session");
}

void interrupt_wait_snapshot_test() {
  using namespace gba::core;
  auto source = std::make_unique<CoreSession>();
  auto restored = std::make_unique<CoreSession>();
  source->configure_for_game_boot();
  constexpr auto code = 0x03001000U;
  expect(source->memory().write32(code, 0xEF040000), "seed ARM IntrWait");
  expect(source->cpu().set_cpsr(0x9F), "start with IRQs masked");
  source->cpu().set_register(15, code);
  source->cpu().set_register(1, 0x80);
  expect(source->step().instruction == 0xEF040000, "enter real fetched wait");
  const auto payload = SaveStateCodec::encode(*source);
  expect(SaveStateCodec::decode_into(*restored, payload).status == SaveStateDecodeStatus::ok,
         "restore pending BIOS wait");
  auto work = restored->scheduler().save_state().hle_work_frames;
  expect(work.size() == 1 && work.back().interrupt_mask == 0x80 && work.back().restore_irq_disable,
         "restore the wait mask and interrupted CPSR.I");
  for (int i = 0; i < 3; ++i) {
    const auto step = source->step();
    expect(step.step && !step.instruction && !step.fetch_failed,
           "disabled IRQ source yields a host frame without fetching from the caller");
    expect(restored->step().step.has_value() && restored->state_hash() == source->state_hash(),
           "an indefinitely waiting snapshot remains deterministic");
  }
  // A v7 encoder wrote only the count, remaining cycles and owner depth.
  auto scheduler = source->scheduler().save_state();
  scheduler.hle_work_frames = {{37, 0}};
  source->scheduler().load_state(scheduler);
  auto legacy_display = source->ppu().save_state();
  legacy_display.evaluated_oam.reset();  // v7 had no OAM evaluation history.
  expect(source->ppu().load_state(legacy_display), "reconstruct historical PPU fields");
  auto v7 = SaveStateCodec::encode(*source);
  v7[4] = 7;
  v7.erase(v7.end() - 2);
  expect(SaveStateCodec::decode_into(*restored, v7).status == SaveStateDecodeStatus::ok &&
             restored->state_hash() == source->state_hash(),
         "v7 active decompression resumes with no interrupt wait");
}
}  // namespace

int main() {
  guest_psg_round_trip();
  eeprom_dma_round_trip();
  cartridge_clock_test();
  display_history_snapshot_test();
  late_text_enable_test();
  interrupt_wait_snapshot_test();
  wave_integrity_test();
  window_latch_test();
  using gba::core::Arm7tdmi;
  using gba::core::CoreRunStopReason;
  using gba::core::CoreSession;
  using gba::core::DirectSoundChannel;
  using gba::core::GamePakSaveType;
  using gba::core::InterruptSource;
  using gba::core::IoRegisters;
  using gba::core::MemoryBus;
  using gba::core::SaveStateCodec;
  using gba::core::SaveStateDecodeStatus;

  constexpr std::uint32_t kAddR0R0Imm1 = 0xE2800001U;
  constexpr std::uint32_t kBranchBackOneInstruction = 0xEAFFFFFDU;

  // v3 wire-layout anchors for the surgical corruption tests below.
  // Header: magic u32 | version u32 | state_hash u64. CPU section: elapsed
  // u64 | 16 registers | 7 flag bytes | mode | R8-R12 banks | SP/LR | SPSRs.
  constexpr std::size_t kHeaderBytes = 16;
  constexpr std::size_t kCpuSectionBytes =
      8 + Arm7tdmi::kRegisterCount * 4 + 7 + 1 + 10 * 4 + 12 * 4 + 5 * 4;
  const std::size_t kMemoryBase = kHeaderBytes + kCpuSectionBytes;
  const std::size_t kRamBytes =
      MemoryBus::kEwramSize + MemoryBus::kIwramSize + MemoryBus::kPaletteSize +
      MemoryBus::kVramSize + MemoryBus::kOamSize;
  const std::size_t kRomLenOffset = kMemoryBase + kRamBytes;
  const std::size_t kCpuFlagBase =
      kHeaderBytes + 8 + Arm7tdmi::kRegisterCount * 4;

  auto source = std::make_unique<CoreSession>();
  std::vector<std::uint8_t> rom(8);
  write_word(rom, 0, kAddR0R0Imm1);
  write_word(rom, 4, kBranchBackOneInstruction);
  expect(source->memory().load_game_pak_rom(rom), "codec test loads ROM");
  expect(source->memory().configure_game_pak_save(GamePakSaveType::sram32k),
         "codec test configures save");
  expect(source->memory().write8(0x0E000010, 0x5A), "codec test seeds save");
  expect(source->memory().write32(0x02000000, 0x11223344U), "seed EWRAM");
  expect(source->memory().write8(0x03007FF0, 0x99), "seed IWRAM");
  expect(source->memory().write16(0x05000000, 0x1234), "seed palette");
  expect(source->memory().write16(0x06000000, 0x7FFF), "seed VRAM");
  expect(source->memory().write32(0x07000000, 0xDEADBEEFU), "seed OAM");
  expect(source->keypad().set_pressed_mask(0x0001), "codec test seeds keypad");
  source->keypad().write_keycnt(0x4001);
  source->cpu().set_register(Arm7tdmi::kPc, 0x08000000U);

  // Run into mid-execution so scheduler prefetch/HLE state, PPU scanline,
  // APU counters, and timer phases are nontrivial before the snapshot.
  expect(source->run(12).stop_reason == CoreRunStopReason::max_steps,
         "pre-snapshot run completes");

  source->timers().tick(179, source->interrupts());
  source->timers().write_reload(0, 0xFFEE);
  source->timers().write_control(0, 0x00C3);
  source->timers().defer_newly_enabled_ticks();

  source->dma().write_source(0, 0x02000100U);
  source->dma().write_destination(0, 0x02000200U);
  source->dma().write_word_count(0, 0x0004);
  source->dma().write_control(0, 0x8000);  // Enable + immediate start timing.
  expect(source->dma().immediate_pending(), "immediate DMA armed pre-snapshot");

  source->ppu().tick(1234, source->interrupts());

  source->apu().write_soundcnt_x(0x80);
  source->apu().write_fifo(DirectSoundChannel::a, 0x11223344U);
  source->apu().write_wave_ram(3, 0x7FFF);
  source->apu().write_soundbias(0x0300);

  source->interrupts().write_interrupt_enable(0x0008);
  source->interrupts().request(gba::core::InterruptSource::timer0);
  source->interrupts().write_ime(1);

  (void)source->io().write16(IoRegisters::kDispcnt, 0x0040);
  (void)source->io().write16(IoRegisters::kDispstat, 0x0020);
  (void)source->io().write16(IoRegisters::kVcount, 0x0002);
  (void)source->io().write16(0x04000128U, 0x0001);  // SIOCNT, no start bit.
  source->memory().drive_open_bus(0xA5A5F00DU);

  const std::vector<std::uint8_t> encoded = SaveStateCodec::encode(*source);

  // Encoded-size growth sanity: the fixed RAM regions alone dominate the
  // payload, proving complete-machine capture (vs. the v2 partial dump).
  expect(encoded.size() >= kMemoryBase + kRamBytes,
         "encoded blob carries every RAM region");

  const std::uint64_t snapshot_hash = source->state_hash();
  const bool src_dma_pending = source->dma().immediate_pending();
  const std::size_t src_fifo_a_samples =
      source->apu().fifo_size(DirectSoundChannel::a);
  const std::uint16_t src_ppu_line_cycle = source->ppu().line_cycle();
  const std::uint8_t src_vcount_setting = source->ppu().vcount_setting();
  const std::uint64_t src_scheduler_cycles = source->scheduler().scheduler_cycles();

  // Continued-execution reference trace on the source machine.
  (void)source->run(24);
  const std::uint64_t trace_hash_step_24 = source->state_hash();
  (void)source->run(24);
  const std::uint64_t trace_hash_step_48 = source->state_hash();

  auto restored = std::make_unique<CoreSession>();
  const gba::core::SaveStateDecodeResult decoded =
      SaveStateCodec::decode_into(*restored, encoded);
  expect(decoded.status == SaveStateDecodeStatus::ok, "save-state decodes");
  expect(decoded.version == SaveStateCodec::kBaseVersion, "v13 retained without guest PSG data");
  expect(decoded.encoded_state_hash == snapshot_hash, "encoded hash echoes snapshot");
  expect(restored->state_hash() == snapshot_hash, "restored hash equals snapshot");
  expect(restored->memory().game_pak_rom_size() == rom.size(), "ROM bytes restore");
  expect(restored->memory().game_pak_save_type() == GamePakSaveType::sram32k,
         "save type restores");
  expect(restored->keypad().pressed_mask() == 0x0001, "keypad mask restores");
  expect(restored->keypad().keycnt() == 0x4001, "KEYCNT restores");
  expect(restored->interrupts().irq_line(),
         "interrupt save-state restores IE IF and IME");
  expect(restored->dma().immediate_pending() == src_dma_pending,
         "DMA latches restore");
  expect(restored->apu().fifo_size(DirectSoundChannel::a) == src_fifo_a_samples,
         "APU FIFO restores");
  expect(restored->ppu().line_cycle() == src_ppu_line_cycle &&
             restored->ppu().vcount_setting() == src_vcount_setting,
         "PPU timing restores");
  expect(restored->scheduler().scheduler_cycles() == src_scheduler_cycles,
         "scheduler cycles restore");
  expect(restored->memory().open_bus_latch().value_or(0) == 0xA5A5F00DU,
         "open-bus latch restores");

  // Continued-execution traces must match the source path exactly.
  (void)restored->run(24);
  expect(restored->state_hash() == trace_hash_step_24,
         "restored run matches source trace after 24 steps");
  (void)restored->run(24);
  expect(restored->state_hash() == trace_hash_step_48,
         "restored run matches source trace after 48 steps");

  // Timer prescaler phase survives the roundtrip.
  auto timer_session = std::make_unique<CoreSession>();
  timer_session->timers().tick(179, timer_session->interrupts());
  timer_session->timers().write_reload(0, 0xFFEE);
  timer_session->timers().write_control(0, 0x00C3);
  timer_session->timers().defer_newly_enabled_ticks();
  const std::vector<std::uint8_t> timer_encoded =
      SaveStateCodec::encode(*timer_session);
  auto timer_restored = std::make_unique<CoreSession>();
  expect(SaveStateCodec::decode_into(*timer_restored, timer_encoded).status ==
             SaveStateDecodeStatus::ok,
         "timer save-state decodes");
  timer_restored->timers().tick(1, timer_restored->interrupts());
  expect(timer_restored->timers().counter(0) == 0xFFEE,
         "timer save-state preserves deferred enable delay");
  timer_restored->timers().tick(843, timer_restored->interrupts());
  expect(timer_restored->timers().counter(0) == 0xFFEE,
         "timer save-state preserves prescaler phase before edge");
  timer_restored->timers().tick(1, timer_restored->interrupts());
  expect(timer_restored->timers().counter(0) == 0xFFEF,
         "timer save-state resumes from restored prescaler phase");

  // Rejection paths below prove the target session stays byte-identical.
  auto victim = std::make_unique<CoreSession>();
  expect(victim->keypad().set_pressed_mask(0x0002), "victim seeds keypad");

  std::vector<std::uint8_t> legacy = encoded;
  legacy.at(4) = 2;
  legacy.at(5) = 0;
  legacy.at(6) = 0;
  legacy.at(7) = 0;
  const std::uint64_t victim_hash = victim->state_hash();
  const gba::core::SaveStateDecodeResult legacy_result =
      SaveStateCodec::decode_into(*victim, legacy);
  expect(legacy_result.status == SaveStateDecodeStatus::unsupported_version,
         "crafted v2 blob rejected as unsupported_version");
  expect(legacy_result.version == 2, "rejected v2 blob reports its version");
  expect(victim->state_hash() == victim_hash && victim->keypad().pressed_mask() == 0x0002,
         "unsupported_version leaves session untouched");

  std::vector<std::uint8_t> ram_corrupted = encoded;
  ram_corrupted.at(kMemoryBase + 1000) ^= 0xFFU;
  const gba::core::SaveStateDecodeResult ram_result =
      SaveStateCodec::decode_into(*victim, ram_corrupted);
  expect(ram_result.status == SaveStateDecodeStatus::state_hash_mismatch,
         "interior RAM corruption detected via hash mismatch");
  expect(victim->state_hash() == victim_hash,
         "hash mismatch leaves session untouched");

  std::vector<std::uint8_t> flag_corrupted = encoded;
  flag_corrupted.at(kCpuFlagBase) = 2;  // Flag bytes are strictly boolean.
  const gba::core::SaveStateDecodeResult flag_result =
      SaveStateCodec::decode_into(*victim, flag_corrupted);
  expect(flag_result.status == SaveStateDecodeStatus::corrupt_payload,
         "non-boolean flag byte rejected structurally");
  expect(victim->state_hash() == victim_hash,
         "structural rejection leaves session untouched");

  std::vector<std::uint8_t> enum_corrupted = encoded;
  const std::size_t kSaveTypeOffset =
      kRomLenOffset + 4 + rom.size() + 4 + MemoryBus::kSram32kSize;
  expect(enum_corrupted.at(kSaveTypeOffset) ==
                 static_cast<std::uint8_t>(GamePakSaveType::sram32k),
         "save-type byte located where layout predicts");
  enum_corrupted.at(kSaveTypeOffset) = 6;
  const gba::core::SaveStateDecodeResult enum_result =
      SaveStateCodec::decode_into(*victim, enum_corrupted);
  expect(enum_result.status == SaveStateDecodeStatus::corrupt_payload,
         "out-of-range save-type byte rejected in validation phase");
  expect(victim->state_hash() == victim_hash,
         "enum validation rejection leaves session untouched");

  std::vector<std::uint8_t> truncated = encoded;
  truncated.pop_back();
  expect(SaveStateCodec::decode_into(*victim, truncated).status ==
             SaveStateDecodeStatus::corrupt_payload,
         "truncated tail rejects cleanly");
  std::vector<std::uint8_t> magic_corrupted = encoded;
  magic_corrupted.at(0) = 0;
  expect(SaveStateCodec::decode_into(*victim, magic_corrupted).status ==
             SaveStateDecodeStatus::bad_magic,
         "bad magic rejects");
  expect(SaveStateCodec::decode_into(*victim, {}).status ==
             SaveStateDecodeStatus::too_small,
         "empty blob rejects as too small");
  expect(victim->state_hash() == victim_hash,
         "all rejections leave the session untouched");

  // Minimal-session roundtrips: interrupt trio and BIOS mode.
  auto irq_session = std::make_unique<CoreSession>();
  irq_session->interrupts().write_interrupt_enable(0x0008);
  irq_session->interrupts().request(gba::core::InterruptSource::timer0);
  irq_session->interrupts().write_ime(1);
  const std::vector<std::uint8_t> irq_encoded =
      SaveStateCodec::encode(*irq_session);
  auto irq_restored = std::make_unique<CoreSession>();
  expect(SaveStateCodec::decode_into(*irq_restored, irq_encoded).status ==
             SaveStateDecodeStatus::ok,
         "interrupt save-state decodes");
  expect(irq_restored->state_hash() == irq_session->state_hash(),
         "interrupt save-state restores the encoded hash");
  expect(irq_restored->interrupts().irq_line(),
         "interrupt trio restores IE IF and IME");

  auto bios_session = std::make_unique<CoreSession>();
  bios_session->bios().set_mode(gba::core::BiosExecutionMode::hle);
  const std::vector<std::uint8_t> bios_encoded =
      SaveStateCodec::encode(*bios_session);
  auto bios_restored = std::make_unique<CoreSession>();
  expect(SaveStateCodec::decode_into(*bios_restored, bios_encoded).status ==
             SaveStateDecodeStatus::ok,
         "BIOS-mode save-state decodes");
  expect(bios_restored->bios().mode() == gba::core::BiosExecutionMode::hle,
         "BIOS-mode save-state restores HLE mode");
  expect(bios_restored->state_hash() == bios_session->state_hash(),
         "BIOS-mode save-state restores the encoded hash");

  // Every supported backup capacity must roundtrip, including banked storage
  // larger than the 64 KiB cartridge-save bus aperture.
  struct BackupCase {
    GamePakSaveType type;
    std::size_t size;
  };
  for (const auto& backup : {BackupCase{GamePakSaveType::none, 0},
                            BackupCase{GamePakSaveType::sram32k, 32768},
                            BackupCase{GamePakSaveType::flash64k, 65536},
                            BackupCase{GamePakSaveType::flash128k, 131072},
                            BackupCase{GamePakSaveType::eeprom512, 512},
                            BackupCase{GamePakSaveType::eeprom8k, 8192}}) {
    auto backup_source = std::make_unique<CoreSession>();
    expect(backup_source->memory().load_game_pak_rom(rom), "backup fixture loads ROM");
    expect(backup_source->memory().configure_game_pak_save(backup.type),
           "backup fixture configures protocol");
    std::vector<std::uint8_t> data(backup.size, 0xFF);
    if (!data.empty()) {
      data.front() = 0x12;
      data.back() = 0x34;
      expect(backup_source->memory().import_game_pak_save(backup.type, data),
             "backup fixture seeds boundary bytes");
    }
    auto backup_restored = std::make_unique<CoreSession>();
    expect(SaveStateCodec::decode_into(*backup_restored,
                                      SaveStateCodec::encode(*backup_source)).status ==
               SaveStateDecodeStatus::ok,
           "all backup capacities decode, including Flash128K");
    expect(backup_restored->memory().game_pak_save_type() == backup.type &&
               backup_restored->memory().export_game_pak_save() == data,
           "backup roundtrip preserves protocol and every byte");
    expect(backup_restored->state_hash() == backup_source->state_hash(),
           "backup roundtrip preserves machine hash");
  }

  auto flash_source = std::make_unique<CoreSession>();
  expect(flash_source->memory().load_game_pak_rom(rom), "Flash128K fixture loads ROM");
  std::vector<std::uint8_t> flash_data(131072, 0xFF);
  flash_data.at(0x10) = 0x9C;
  flash_data.at(65536 + 0x10) = 0x34;
  expect(flash_source->memory().import_game_pak_save(GamePakSaveType::flash128k, flash_data),
         "Flash128K fixture seeds distinct banks");
  const auto flash_command = [](MemoryBus& memory, std::uint8_t command) {
    expect(memory.write8(0x0E005555, 0xAA), "flash unlock byte 1");
    expect(memory.write8(0x0E002AAA, 0x55), "flash unlock byte 2");
    expect(memory.write8(0x0E005555, command), "flash command byte");
  };
  flash_command(flash_source->memory(), 0xB0);
  expect(flash_source->memory().write8(0x0E000000, 1), "select flash bank 1");
  flash_command(flash_source->memory(), 0x90);
  const auto flash_encoded = SaveStateCodec::encode(*flash_source);
  auto flash_restored = std::make_unique<CoreSession>();
  expect(SaveStateCodec::decode_into(*flash_restored, flash_encoded).status ==
             SaveStateDecodeStatus::ok,
         "Flash128K bank-1 ID-mode snapshot decodes");
  expect(flash_restored->state_hash() == flash_source->state_hash() &&
             flash_restored->memory().flash_protocol_status().bank == 1 &&
             flash_restored->memory().flash_protocol_status().id_mode,
         "Flash128K restores selected bank and ID mode");
  expect(flash_restored->memory().write8(0x0E000100, 0xF0), "restored flash exits ID mode");
  expect(flash_restored->memory().read8(0x0E000010).value_or(0) == 0x34,
         "restored bank 1 exposes its data");
  flash_command(flash_restored->memory(), 0xB0);
  expect(flash_restored->memory().write8(0x0E000000, 0), "restored flash selects bank 0");
  expect(flash_restored->memory().read8(0x0E000010).value_or(0) == 0x9C,
         "restored bank 0 exposes distinct data");

  expect(flash_source->memory().write8(0x0E000100, 0xF0), "source exits ID mode");
  flash_command(flash_source->memory(), 0xA0);
  expect(SaveStateCodec::decode_into(*flash_restored,
                                    SaveStateCodec::encode(*flash_source)).status ==
             SaveStateDecodeStatus::ok,
         "pending flash program command decodes");
  expect(flash_restored->memory().write8(0x0E000020, 0x56),
         "restored flash completes pending program command");
  expect(flash_source->memory().write8(0x0E000020, 0x56),
         "source completes pending program command");
  expect(flash_restored->state_hash() == flash_source->state_hash() &&
             flash_restored->memory().export_game_pak_save().at(65536 + 0x20) == 0x56,
         "pending program resumes deterministically in bank 1");

  const std::size_t flash_len_offset = kRomLenOffset + 4 + rom.size();
  const std::size_t flash_data_offset = flash_len_offset + 4;
  const auto reject_flash = [&](const std::vector<std::uint8_t>& blob,
                                SaveStateDecodeStatus status) {
    expect(SaveStateCodec::decode_into(*victim, blob).status == status,
           "malformed Flash128K snapshot is rejected");
    expect(victim->state_hash() == victim_hash,
           "Flash128K rejection leaves target untouched");
  };
  auto malformed_flash = flash_encoded;
  write_word(malformed_flash, flash_len_offset, 131073);
  reject_flash(malformed_flash, SaveStateDecodeStatus::corrupt_payload);
  malformed_flash = flash_encoded;
  malformed_flash.resize(flash_data_offset + 65536);
  reject_flash(malformed_flash, SaveStateDecodeStatus::corrupt_payload);
  malformed_flash = flash_encoded;
  // A complete 64 KiB blob falsely declaring Flash128K must reach and fail
  // protocol-size validation, rather than consuming subsequent state fields.
  malformed_flash.erase(malformed_flash.begin() + flash_data_offset + 65536,
                        malformed_flash.begin() + flash_data_offset + 131072);
  write_word(malformed_flash, flash_len_offset, 65536);
  reject_flash(malformed_flash, SaveStateDecodeStatus::restore_rejected);
  malformed_flash = flash_encoded;
  malformed_flash.at(flash_data_offset + 131071) ^= 1U;
  reject_flash(malformed_flash, SaveStateDecodeStatus::state_hash_mismatch);

  std::cout << "save_state_codec_test: PASS\n";
  return 0;
}
