#pragma once

#include "gba/core/core_session.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace gba::core {

// Process-local only. Unlike a portable save state, each point shares the
// live immutable cartridge. Require that exact allocation on restore and
// hash all mutable state without walking the cartridge on the frame thread.
class RewindHistory {
 public:
  RewindHistory() = default;
  RewindHistory(const RewindHistory&) = delete;
  RewindHistory& operator=(const RewindHistory&) = delete;

  static constexpr std::size_t kMaxPoints = 12;
  static constexpr std::size_t kMaxBytes = 8 * 1024 * 1024;

  [[nodiscard]] std::size_t count() const { return count_; }
  [[nodiscard]] std::size_t bytes() const { return bytes_; }

  void clear() { discard_from(0); }

  [[nodiscard]] bool capture(const CoreSession& session) {
    const auto& rom = session.memory().game_pak_rom_;
    if (!rom) return false;
    if (count_ && points_[0].state->memory.game_pak_rom_ != rom) clear();
    auto state = std::make_unique<CoreSessionState>();
    session.save_state_into(*state);
    const auto cost = retained_bytes(*state);
    if (cost > kMaxBytes) return false;
    const auto hash = session.compute_state_hash(false);
    while (count_ == kMaxPoints || bytes_ + cost > kMaxBytes) {
      bytes_ -= points_[0].cost;
      for (std::size_t i = 1; i < count_; ++i) points_[i - 1] = std::move(points_[i]);
      --count_;
    }
    points_[count_++] = {std::move(state), cost, hash};
    bytes_ += cost;
    return true;
  }

  // The host owns battery backup and confirmation. Reject stale or corrupt
  // points without changing the live machine or discarding the future.
  [[nodiscard]] bool restore(CoreSession& session, std::size_t steps) {
    if (!steps || steps > count_) return false;
    const auto& point = points_[count_ - steps];
    const auto& memory = point.state->memory;
    if (memory.game_pak_rom_ != session.memory().game_pak_rom_ ||
        memory.game_pak_save_type() != session.memory().game_pak_save_type()) return false;
    const auto scratch = std::make_unique<CoreSession>();
    scratch->load_state(*point.state);
    if (scratch->compute_state_hash(false) != point.hash) return false;
    session.load_state(*point.state);
    discard_from(count_ - steps);
    return true;
  }

 private:
  struct Point {
    std::unique_ptr<CoreSessionState> state;
    std::size_t cost;
    std::uint64_t hash;
  };

  // Count retained snapshot payload and variable-capacity storage. Excludes
  // allocator overhead, the shared ROM, and transient capture/restore scratch.
  static std::size_t retained_bytes(const CoreSessionState& state) {
    return sizeof(Point) + sizeof(state) + state.memory.game_pak_save_.capacity() +
           state.memory.debug_output_.capacity() + 1 +
           state.scheduler.hle_irq_outer_frames.capacity() * sizeof(HleIrqFrame) +
           state.scheduler.hle_work_frames.capacity() * sizeof(HleWorkFrame);
  }

  void discard_from(std::size_t index) {
    while (count_ > index) {
      auto& last = points_[--count_];
      bytes_ -= last.cost;
      last.state.reset();
    }
  }

  std::array<Point, kMaxPoints> points_{};
  std::size_t count_ = 0;
  std::size_t bytes_ = 0;
};

}  // namespace gba::core
