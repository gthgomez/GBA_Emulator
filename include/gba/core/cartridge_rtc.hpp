#pragma once

#include <array>
#include <cstdint>

namespace gba::core {

// S-3511A three-wire RTC. See GBATEK, "GBA Cart I/O Port (GPIO)",
// "GBA Cart Real-Time Clock" and "Serial Transfer Flowchart".
// The clock advances from the same oscillator as the guest. Never read the
// host clock here: even a mid-transfer save/restore must replay bit exactly.
struct CartridgeRtc {
  using Calendar = std::array<std::uint8_t, 7>;
  static constexpr std::uint32_t kCyclesPerSecond = 1U << 24;
  // Binary year since 2000, month, day, weekday, hour, minute, second.
  Calendar calendar{0, 1, 1, 6, 0, 0, 0};
  std::uint32_t fraction = 0;
  std::uint8_t control = 0x40;
  std::uint8_t readable = 0;
  std::uint8_t direction = 0;
  std::uint8_t pins = 0;
  std::uint8_t command = 0;
  std::uint8_t bits = 0;
  Calendar transfer{};

  static unsigned month_length(unsigned year, unsigned month) {
    constexpr unsigned lengths[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && year % 4 == 0 ? 29 : lengths[month];
  }

  static bool valid_date(const Calendar& c) {
    return c[0] <= 99 && c[1] >= 1 && c[1] <= 12 && c[2] >= 1 &&
           c[2] <= month_length(c[0], c[1]) && c[3] < 7 &&
           c[4] < 24 && c[5] < 60 && c[6] < 60;
  }

  bool valid() const {
    return valid_date(calendar) && fraction < kCyclesPerSecond &&
           (control & ~0x6AU) == 0 && readable < 2 && direction < 16 && pins < 16 &&
           bits <= 64;
  }

  void advance(std::uint32_t cycles) {
    auto elapsed = static_cast<std::uint64_t>(fraction) + cycles;
    fraction = elapsed % kCyclesPerSecond;
    for (; elapsed >= kCyclesPerSecond; elapsed -= kCyclesPerSecond) {
      auto& c = calendar;
      if (++c[6] < 60) continue;
      c[6] = 0;
      if (++c[5] < 60) continue;
      c[5] = 0;
      if (++c[4] < 24) continue;
      c[4] = 0;
      c[3] = (c[3] + 1) % 7;
      if (++c[2] <= month_length(c[0], c[1])) continue;
      c[2] = 1;
      if (++c[1] <= 12) continue;
      c[1] = 1;
      c[0] = (c[0] + 1) % 100;
    }
  }

  unsigned payload_bits() const {
    switch (command & 0xFE) {
      case 0x62: return 8;
      case 0x64: return 56;
      case 0x66: return 24;
      default: return 0;
    }
  }

  void begin_command() {
    // The first four wire bits are 0110. Remaining command bits select
    // register and direction. Parameter bytes always shift LSB first.
    if (command == 0x60 || command == 0x61) {
      calendar = {0, 1, 1, 0, 0, 0, 0};
      control = 0;
      fraction = 0;
    } else if (command == 0x63) {
      transfer[0] = control;
    } else if (command == 0x65 || command == 0x67) {
      // Latch the full response now so crossing midnight cannot tear it.
      const unsigned start = command == 0x65 ? 0 : 4;
      for (unsigned i = start; i < calendar.size(); ++i) {
        unsigned n = calendar[i];
        if (i == 4 && !(control & 0x40)) n %= 12;
        transfer[i - start] = ((n / 10) << 4) | (n % 10);
        if (i == 4 && calendar[i] >= 12) transfer[i - start] |= 0x80;
      }
    }
  }

  void commit_write() {
    if (command == 0x62) {
      control = transfer[0] & 0x6A;
      return;
    }
    Calendar next = calendar;
    const unsigned start = command == 0x64 ? 0 : 4;
    for (unsigned i = start; i < next.size(); ++i) {
      const auto raw = transfer[i - start];
      const auto bcd = i == 4 ? raw & 0x7F : raw;
      if ((bcd & 15) > 9 || (bcd >> 4) > 9) return;
      next[i] = (bcd >> 4) * 10 + (bcd & 15);
      if (i == 4 && !(control & 0x40)) {
        if (next[i] >= 12) return;
        if (raw & 0x80) next[i] += 12;
      }
    }
    if (valid_date(next)) {
      calendar = next;
      fraction = 0;
    }
  }

  void write_pins(std::uint8_t value) {
    const auto old = pins;
    pins = (value & direction) | (pins & ~direction);
    if (!(pins & 4) || !(old & 4)) {
      command = bits = 0;
      transfer.fill(0);
      pins &= direction;
      return;
    }
    const bool rising = !(old & 1) && (pins & 1);
    if (bits < 8) {
      if (rising && (direction & 2)) {
        command = (command << 1) | ((pins >> 1) & 1);
        if (++bits == 8) begin_command();
      }
      return;
    }
    const unsigned index = bits - 8;
    if (index >= payload_bits()) return;
    auto& byte = transfer[index / 8];
    const unsigned shift = index % 8;
    if (command & 1) {
      if ((old & 1) && !(pins & 1) && !(direction & 2)) {
        pins = (pins & ~2U) | (((byte >> shift) & 1U) << 1);
        ++bits;
      }
    } else if (rising && (direction & 2)) {
      byte |= ((pins >> 1) & 1) << shift;
      if (++bits == 8 + payload_bits()) commit_write();
    }
  }
};

}  // namespace gba::core
