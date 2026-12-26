#pragma once

#include "gba/core/interrupt_controller.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>

namespace gba::core {

class Timers {
 public:
  static constexpr std::size_t kTimerCount = 4;

  struct TickResult {
    // Cycle of the first timer IRQ, RELATIVE to the start of this tick()
    // call. Callers offset it by their own window base. Stored as u64 so
    // ordering survives scheduler cycle counters beyond 2^32.
    std::optional<std::uint64_t> first_irq_cycle;
  };

  struct TimerState {
    std::uint16_t counter = 0;
    std::uint16_t reload = 0;
    std::uint16_t control = 0;
    // DEPRECATED (dead field): always zero; prescaler phase is derived from
    // cycle_counter. Kept only because SaveStateCodec's wire format
    // serializes it field-by-field; removal needs a codec format bump.
    std::uint64_t prescaler_remainder = 0;
    std::uint64_t overflow_count = 0;
    std::uint32_t enable_delay_cycles = 0;
    // DEPRECATED (legacy diagnostic): core_scheduler phase heuristics still
    // read this via Timers::last_enable_phase(); removal requires updating
    // those consumers first.
    std::uint16_t last_enable_phase = 0;
    bool just_enabled = false;
  };

  struct State {
    std::array<TimerState, kTimerCount> timers{};
    std::uint64_t cycle_counter = 0;
  };

  Timers();

  void reset();

  void write_reload(std::size_t index, std::uint16_t value);
  void write_control(std::size_t index, std::uint16_t value);
  void defer_newly_enabled_ticks();
  TickResult tick(std::uint32_t cycles, InterruptController& interrupts);
  [[nodiscard]] State save_state() const;
  [[nodiscard]] bool load_state(const State& state);

  // Only timers 0 and 1 can drive a FIFO request. Even a cascade can
  // advance at most once per CPU cycle. Equality must take the slow path.
  [[nodiscard]] bool can_overflow_audio_timer(std::uint32_t cycles) const {
    return cycles >= 0x10000U - timers_[0].counter ||
           cycles >= 0x10000U - timers_[1].counter;
  }

  [[nodiscard]] std::uint16_t counter(std::size_t index) const;
  [[nodiscard]] std::uint16_t reload(std::size_t index) const;
  [[nodiscard]] std::uint16_t control(std::size_t index) const;
  [[nodiscard]] bool enabled(std::size_t index) const;
  [[nodiscard]] bool count_up(std::size_t index) const;
  [[nodiscard]] bool irq_enabled(std::size_t index) const;
  [[nodiscard]] std::uint16_t prescaler_divisor(std::size_t index) const;
  [[nodiscard]] std::uint16_t last_enable_phase(std::size_t index) const;
  [[nodiscard]] std::uint32_t cycles_until_next_prescaler_tick(
      std::size_t index) const;
  [[nodiscard]] std::uint64_t overflow_count(std::size_t index) const;
  [[nodiscard]] std::uint64_t overflow_count_at(std::size_t index) const {
    if (index >= kTimerCount) {
      throw std::out_of_range("timer index out of range");
    }
    return timers_[index].overflow_count;
  }
  [[nodiscard]] std::uint64_t state_hash() const;

 private:
  struct Timer {
    std::uint16_t counter;
    std::uint16_t reload;
    std::uint16_t control;
    std::uint64_t overflow_count;
    std::uint32_t enable_delay_cycles;
    // DEPRECATED (legacy diagnostic): core_scheduler phase heuristics still
    // read this via Timers::last_enable_phase(); removal requires updating
    // those consumers first.
    std::uint16_t last_enable_phase;
    // Absolute cycle at which the timer was enabled; anchors the cascade
    // enable-delay suppression window (see handle_overflow).
    std::uint64_t enabled_at_cycle;
    bool just_enabled;
  };

  std::array<Timer, kTimerCount> timers_;
  std::uint64_t cycle_counter_;

  [[nodiscard]] Timer& checked_timer(std::size_t index);
  [[nodiscard]] const Timer& checked_timer(std::size_t index) const;
  void increment_timer(std::size_t index, std::uint64_t ticks,
                       InterruptController& interrupts, TickResult& result,
                       std::uint64_t first_tick_cycle,
                       std::uint32_t tick_stride);
  void handle_overflow(std::size_t index, InterruptController& interrupts,
                       TickResult& result, std::uint64_t cycle);
};

}  // namespace gba::core
