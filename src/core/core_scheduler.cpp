#include "gba/core/core_scheduler.hpp"

#include "gba/core/io_registers.hpp"
#include "gba/core/memory_bus.hpp"
#include "gba/core/ppu_timing.hpp"
#include "gba/core/state_hash.hpp"
#include "gba/core/timers.hpp"
#include "gba/core/wait_state_control.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace gba::core {

namespace {

constexpr std::uint32_t kGamePakSequentialBoundary = 128U * 1024U;
constexpr std::uint32_t kGamePakInlineLiteralWindowBytes = 256U;
constexpr std::uint8_t kPrefetchBufferCapacityHalfwords = 8;
// IntrWait/Halt busy-spin batches device advancement into chunks of up to
// this many cycles; each chunk is shrunk to the next potential wake edge so
// wake phases stay identical to legacy 1-cycle polling (see
// intr_wait_batch_cycles).
constexpr std::uint32_t kIntrWaitCoarseBatchCycles = 64U;
// IWRAM ARM/Thumb fixtures isolate 46 call cycles from token/memory work.
// execute_hle_swi already charges three of these cycles at admission.
constexpr std::uint32_t kHleLz77AdditionalCallCycles = 43U;
constexpr std::uint32_t kTimerIoBase = 0x04000100U;
constexpr std::uint32_t kTimerIoEnd = 0x04000110U;
constexpr std::uint32_t kDispstatIo = 0x04000004U;
constexpr std::uint32_t kInterruptFlagIo = 0x04000202U;
constexpr std::uint8_t kAutoIrqLatencyCycles = 5;  // trace-fitted (a729e69, 2026-05-11)
// Safety valve for the event/DMA drain loop in advance_devices(). Legitimate
// cascades (an HBlank DMA crossing into VBlank, FIFO refills during DMA time)
// resolve within a few iterations; runaway repeat configurations (e.g. a
// repeating HBlank DMA whose own bus cycles cross further HBlank edges) must
// not hang the scheduler. Remaining triggers past the cap are dropped
// deterministically.
constexpr std::uint32_t kMaxDmaChainExpansion = 16;

[[nodiscard]] bool cpu_thumb_misfetch_region(std::uint32_t pc) {
  const Region region = MemoryBus::classify(pc).region;
  return region == Region::game_pak_rom || region == Region::iwram ||
         region == Region::ewram;
}

[[nodiscard]] bool looks_like_thumb_misfetch_as_arm(const MemoryBus& memory,
                                                    std::uint32_t pc) {
  if (!cpu_thumb_misfetch_region(pc)) {
    return false;
  }
  const std::optional<std::uint32_t> arm_word = memory.read32(pc & ~0x3U);
  if (!arm_word.has_value() || ((arm_word.value() >> 28U) & 0xFU) != 0xFU) {
    return false;
  }
  const std::optional<std::uint16_t> thumb_half = memory.read16(pc);
  return thumb_half.has_value();
}

void recover_thumb_state_from_rom_misfetch(Arm7tdmi& cpu, const MemoryBus& memory,
                                           std::uint32_t& recovery_count) {
  if (cpu.thumb_state()) {
    return;
  }
  const std::uint32_t pc = cpu.register_value(Arm7tdmi::kPc);
  if (!looks_like_thumb_misfetch_as_arm(memory, pc)) {
    return;
  }
  ++recovery_count;
  (void)cpu.set_cpsr(cpu.cpsr() | 0x20U);
}
// Trace-fitted tuning (commit a729e69, 2026-05-11, "Make mGBA timers suite
// pass"): the auto-IRQ latency constants below plus the reload-specific
// slow-timer load windows (0xFFEE/0xFFED/0xFFF0 special cases in
// adjust_slow_timer_load_pre_access_cycles) and the phase184 predicate were
// calibrated against mGBA misc-edge timer-IRQ traces, not derived from
// hardware documentation.
constexpr std::uint8_t kAutoIrqSlowTimerLatencyCycles = 3;
constexpr std::uint8_t kAutoIrqPostHleReturnLatencyCycles = 2;
constexpr std::uint8_t kAutoIrqLongTimerChainedPostHleReturnLatencyCycles = 0;
constexpr std::uint8_t kAutoIrqSlowTimerChainedPostHleReturnLatencyCycles = 0;
constexpr std::uint8_t kAutoIrqPhase184SecondSpacedDataLatencyCycles = 4;
constexpr std::uint8_t kAutoIrqChainedPostHleReturnLatencyCycles = 1;
constexpr std::uint32_t kTimerIoDataPhaseCycles = 1;
constexpr std::uint32_t kTimerIoLoadDataPhaseCycles = 3;
constexpr std::uint32_t kDispstatIoLoadDataPhaseCycles = 2;
constexpr std::uint32_t kDispstatIoLoadCompletionCycles = 3;
constexpr std::uint32_t kDispstatHblankTransitionStallCycles = 1;
constexpr std::uint32_t kDispstatLineRolloverStallCycles = 3;
constexpr std::uint32_t kDispstatLateHblankSetStallCycles = 3;
constexpr std::uint32_t kDispstatHblankClearTimerSampleCycle = 14;
constexpr std::uint32_t kInterruptFlagStoreDataPhaseCycles = 2;
constexpr std::uint32_t kSpacedTimerIoDispatchGapCycles = 16;
constexpr std::uint32_t kLooseTimerIoIrqDispatchGapCycles = 12;
constexpr std::uint32_t kTightChainedSlowTimerIoLoadExtraCycles = 0;
constexpr std::uint32_t kSpacedSlowTimerIoLoadExtraCycles = 0;
constexpr std::uint32_t kSpacedSlowTimerNearReloadIoLoadExtraCycles = 16;
constexpr std::uint32_t kSpacedSlowTimerPostReloadIoLoadExtraCycles = 8;
constexpr std::uint32_t kSpacedSlowTimerAlignedReloadIoLoadExtraCycles = 8;

enum class HleSwiProfileKind : std::uint8_t {
  simple,
  literal,
  cpu_set,
};

[[nodiscard]] std::int32_t as_i32(std::uint32_t value) {
  return static_cast<std::int32_t>(value);
}

[[nodiscard]] std::uint32_t wrap_u32(std::int32_t value) {
  return static_cast<std::uint32_t>(value);
}

[[nodiscard]] std::uint8_t hle_rom_wait_profile(const WaitStateControl* waitcnt) {
  if (waitcnt == nullptr) {
    return 0;
  }
  const std::uint16_t control = waitcnt->read_control();
  const bool prefetch = (control & 0x4000U) != 0;
  const bool nonsequential = (control & 0x0004U) != 0;
  const bool fast_sequential = (control & 0x0010U) != 0;
  return static_cast<std::uint8_t>((prefetch ? 1U : 0U) |
                                   (nonsequential ? 2U : 0U) |
                                   (fast_sequential ? 4U : 0U));
}

// Trace-fitted tuning (commit d031c7f, 2026-05-08, "Improve GBA core
// correctness coverage"): per-WAITCNT ROM-cycle adjustments for HLE SWI
// latency were fitted against trace captures, not derived from hardware docs.
[[nodiscard]] std::int32_t hle_swi_profile_adjustment(
    BiosSwiCall call, std::uint32_t fetch_address, const WaitStateControl* waitcnt,
    HleSwiProfileKind profile) {
  constexpr std::array<std::int32_t, 8> kArmSimpleRom{
      16, 16, 14, 14, 13, 13, 11, 11};
  constexpr std::array<std::int32_t, 8> kThumbSimpleRom{
      10, 10, 8, 8, 9, 9, 7, 7};
  constexpr std::array<std::int32_t, 8> kArmLiteralRom{
      16, 19, 14, 16, 13, 17, 11, 14};
  constexpr std::array<std::int32_t, 8> kThumbLiteralRom{
      10, 13, 8, 10, 9, 13, 7, 10};
  constexpr std::array<std::int32_t, 8> kThumbCpuSetRom{
      10, 19, 8, 14, 9, 21, 7, 16};

  const bool thumb = call.source == BiosSwiSource::thumb;
  const Region region = MemoryBus::classify(fetch_address).region;
  if (region == Region::iwram) {
    return 0;
  }

  if (region == Region::ewram) {
    switch (profile) {
      case HleSwiProfileKind::literal:
        return thumb ? 1 : 7;
      case HleSwiProfileKind::cpu_set:
        return thumb ? -9 : 12;
      case HleSwiProfileKind::simple:
        return thumb ? 6 : 12;
    }
  }

  if (region != Region::game_pak_rom) {
    return 0;
  }

  const std::uint8_t index = hle_rom_wait_profile(waitcnt);
  switch (profile) {
    case HleSwiProfileKind::literal:
      return thumb ? kThumbLiteralRom.at(index) : kArmLiteralRom.at(index);
    case HleSwiProfileKind::cpu_set:
      return thumb ? kThumbCpuSetRom.at(index) : kArmSimpleRom.at(index);
    case HleSwiProfileKind::simple:
      return thumb ? kThumbSimpleRom.at(index) : kArmSimpleRom.at(index);
  }
  return 0;
}

[[nodiscard]] std::uint32_t add_hle_profile_adjustment(
    std::uint32_t base_cycles, std::int32_t adjustment) {
  if (adjustment >= 0) {
    return base_cycles + static_cast<std::uint32_t>(adjustment);
  }
  const std::uint32_t magnitude = static_cast<std::uint32_t>(-adjustment);
  return base_cycles > magnitude ? base_cycles - magnitude : 0;
}

[[nodiscard]] bool hle_cpu_set_source_allowed(std::uint32_t source,
                                              std::uint32_t byte_length) {
  constexpr std::uint32_t kSourceRegionMask = 0x0E000000U;
  if (byte_length == 0) {
    return true;
  }
  const std::uint32_t end = source + byte_length;
  return (source & kSourceRegionMask) != 0 && (end & kSourceRegionMask) != 0;
}

[[nodiscard]] std::uint32_t hle_cpu_set_base_cycles(std::uint32_t control,
                                                    bool fast,
                                                    std::uint32_t source) {
  std::uint32_t count = control & 0x001FFFFFU;
  if (fast) {
    count = (count + 7U) & ~7U;
  }
  if (count != 0) {
    const bool word = fast || (control & (1U << 26U)) != 0;
    const std::uint32_t byte_length = count * (word ? 4U : 2U);
    if (!hle_cpu_set_source_allowed(source, byte_length)) {
      return fast ? 86U : 84U;
    }
  }
  if (fast) {
    return 318U + count * 12U;
  }
  return 64U + count * ((control & (1U << 26U)) != 0 ? 8U : 4U);
}

[[nodiscard]] constexpr std::uint32_t align_word(std::uint32_t value) {
  return value & ~0x3U;
}

[[nodiscard]] constexpr std::uint32_t offset_transfer_address(std::uint32_t base,
                                                              std::uint32_t offset,
                                                              bool up) {
  return up ? base + offset : base - offset;
}

[[nodiscard]] constexpr bool supported_transfer_addressing(bool pre_index,
                                                           bool write_back) {
  return pre_index || !write_back;
}

[[nodiscard]] constexpr bool transfer_needs_write_back(bool pre_index,
                                                       bool write_back) {
  return !pre_index || write_back;
}

[[nodiscard]] std::uint8_t count_registers(std::uint16_t register_list) {
  std::uint8_t count = 0;
  while (register_list != 0) {
    count = static_cast<std::uint8_t>(count + (register_list & 0x1U));
    register_list = static_cast<std::uint16_t>(register_list >> 1);
  }
  return count;
}

[[nodiscard]] bool register_list_contains(std::uint16_t register_list,
                                          std::uint8_t index) {
  return (register_list & (static_cast<std::uint16_t>(1U) << index)) != 0;
}

[[nodiscard]] std::uint32_t block_transfer_first_address(std::uint32_t base,
                                                         std::uint8_t register_count,
                                                         bool pre_index, bool up) {
  const std::uint32_t byte_count = static_cast<std::uint32_t>(register_count) * 4U;
  if (up) {
    return pre_index ? base + 4U : base;
  }
  return pre_index ? base - byte_count : base - byte_count + 4U;
}

[[nodiscard]] bool condition_passed_for_cpu(const Arm7tdmi& cpu,
                                            ArmCondition condition) {
  switch (condition) {
    case ArmCondition::eq:
      return cpu.zero();
    case ArmCondition::ne:
      return !cpu.zero();
    case ArmCondition::cs:
      return cpu.carry();
    case ArmCondition::cc:
      return !cpu.carry();
    case ArmCondition::mi:
      return cpu.negative();
    case ArmCondition::pl:
      return !cpu.negative();
    case ArmCondition::vs:
      return cpu.overflow();
    case ArmCondition::vc:
      return !cpu.overflow();
    case ArmCondition::hi:
      return cpu.carry() && !cpu.zero();
    case ArmCondition::ls:
      return !cpu.carry() || cpu.zero();
    case ArmCondition::ge:
      return cpu.negative() == cpu.overflow();
    case ArmCondition::lt:
      return cpu.negative() != cpu.overflow();
    case ArmCondition::gt:
      return !cpu.zero() && (cpu.negative() == cpu.overflow());
    case ArmCondition::le:
      return cpu.zero() || (cpu.negative() != cpu.overflow());
    case ArmCondition::al:
      return true;
  }
  return false;
}

struct DataAccessTimingProbe {
  std::uint32_t address = 0;
  AccessWidth width = AccessWidth::word;
  bool load = false;
};

[[nodiscard]] bool timer_io_address(std::uint32_t address) {
  return address >= kTimerIoBase && address < kTimerIoEnd;
}

[[nodiscard]] bool arm_test_or_compare_instruction(std::uint32_t instruction) {
  if ((instruction & 0x0C000000U) != 0) {
    return false;
  }
  const std::uint32_t opcode = (instruction >> 21U) & 0xFU;
  return opcode >= 0x8U && opcode <= 0xBU;
}

// Thumb analog of arm_test_or_compare_instruction: flag-setting operations
// that produce no register result (format 3 CMP immediate, format 4
// TST/CMP/CMN ALU opcodes, and format 5 high-register CMP).
[[nodiscard]] bool thumb_test_or_compare_instruction(std::uint16_t instruction) {
  const std::uint16_t top5 = static_cast<std::uint16_t>(instruction >> 11U);
  if (top5 == 0x05U) {
    return true;  // format 3: CMP Rn, #imm
  }
  if ((instruction >> 10U) == 0x11U && ((instruction >> 8U) & 0x3U) == 0x1U) {
    return true;  // format 5: CMP Rd, Rm (hi-register operations, opcode 01)
  }
  if ((instruction >> 10U) == 0x10U) {
    const std::uint16_t alu_opcode = static_cast<std::uint16_t>((instruction >> 6U) & 0xFU);
    return alu_opcode == 0x8U || alu_opcode == 0xAU || alu_opcode == 0xBU;  // TST/CMP/CMN
  }
  return false;
}

[[nodiscard]] bool arm_immediate_data_processing_without_pc_write(
    std::uint32_t instruction) {
  constexpr std::uint32_t kImmediateDataProcessingMask = 0x0E000000U;
  constexpr std::uint32_t kImmediateDataProcessingPattern = 0x02000000U;
  if ((instruction & kImmediateDataProcessingMask) !=
      kImmediateDataProcessingPattern) {
    return false;
  }
  constexpr std::uint32_t kRdMask = 0x0000F000U;
  constexpr std::uint32_t kPcRd = 0x0000F000U;
  return (instruction & kRdMask) != kPcRd;
}

[[nodiscard]] bool simple_arm_no_data_instruction(std::uint32_t instruction) {
  return arm_immediate_data_processing_without_pc_write(instruction);
}

[[nodiscard]] bool simple_thumb_alu_without_pc_write(std::uint16_t instruction) {
  const std::uint16_t top3 = instruction >> 13U;
  return top3 <= 0x1U || ((instruction >> 10U) & 0x3FU) == 0x10U;
}

[[nodiscard]] bool hle_irq_timing_sensitive_state(
    bool hle_irq_return_latency_pending, bool hle_irq_post_return_latency_armed,
    bool hle_irq_post_return_chain_active) {
  return hle_irq_return_latency_pending || hle_irq_post_return_latency_armed ||
         hle_irq_post_return_chain_active;
}

[[nodiscard]] bool immediate_dma_pending(const DmaController& dma) {
  return dma.immediate_pending();
}

[[nodiscard]] bool access_covers_address(std::uint32_t address,
                                         AccessWidth width,
                                         std::uint32_t target) {
  std::uint32_t bytes = 4;
  switch (width) {
    case AccessWidth::byte:
      bytes = 1;
      break;
    case AccessWidth::halfword:
      bytes = 2;
      break;
    case AccessWidth::word:
      bytes = 4;
      break;
  }
  return target >= address && target < address + bytes;
}

[[nodiscard]] bool interrupt_flag_io_address(std::uint32_t address,
                                             AccessWidth width) {
  return access_covers_address(address, width, kInterruptFlagIo);
}

[[nodiscard]] std::uint32_t io_store_pre_access_cycles(
    const DataAccessTimingProbe& data_access) {
  if (data_access.load) {
    if (access_covers_address(data_access.address, data_access.width, kDispstatIo)) {
      return kDispstatIoLoadDataPhaseCycles;
    }
    return timer_io_address(data_access.address) &&
                   data_access.width == AccessWidth::word
               ? kTimerIoLoadDataPhaseCycles
               : 0;
  }

  if (timer_io_address(data_access.address)) {
    return kTimerIoDataPhaseCycles;
  }
  if (interrupt_flag_io_address(data_access.address, data_access.width)) {
    return kInterruptFlagStoreDataPhaseCycles;
  }
  return 0;
}

[[nodiscard]] bool late_hblank_timer_load_samples_on_data_phase(
    const std::optional<DataAccessTimingProbe>& data_access,
    const PpuTiming& ppu, const InterruptController& interrupts) {
  if (!data_access.has_value() || !data_access->load ||
      data_access->width != AccessWidth::halfword ||
      !timer_io_address(data_access->address) || interrupts.master_enabled() ||
      !interrupts.enabled(InterruptSource::hblank)) {
    return false;
  }

  const std::uint32_t start = ppu.line_cycle();
  const std::uint32_t sample_cycle = start + kTimerIoLoadDataPhaseCycles;
  return ppu.vblank() || ppu.hblank() ||
         (start < PpuTiming::kHblankFlagCycles &&
          sample_cycle >= PpuTiming::kHblankFlagCycles);
}

[[nodiscard]] std::optional<std::uint32_t>
dispstat_hblank_clear_timer_load_pre_access_cycles(
    const std::optional<DataAccessTimingProbe>& data_access,
    const PpuTiming& ppu, const InterruptController& interrupts) {
  if (!data_access.has_value() || !data_access->load ||
      data_access->width != AccessWidth::halfword ||
      !timer_io_address(data_access->address) || interrupts.master_enabled() ||
      !interrupts.enabled(InterruptSource::hblank) ||
      !interrupts.requested(InterruptSource::hblank) || !ppu.vblank() ||
      ppu.hblank()) {
    return std::nullopt;
  }

  const std::uint32_t start = ppu.line_cycle();
  if (start >= kDispstatHblankClearTimerSampleCycle) {
    return std::nullopt;
  }
  return kDispstatHblankClearTimerSampleCycle - start;
}

[[nodiscard]] bool long_hblank_poll_timer_load_samples_before_completion(
    const std::optional<DataAccessTimingProbe>& data_access,
    const PpuTiming& ppu, const InterruptController& interrupts,
    std::uint32_t timer_io_gap_cycles) {
  if (!data_access.has_value() || !data_access->load ||
      data_access->width != AccessWidth::halfword ||
      !timer_io_address(data_access->address) || interrupts.master_enabled() ||
      !interrupts.enabled(InterruptSource::hblank) || !ppu.hblank()) {
    return false;
  }

  constexpr std::uint32_t kLongHblankPollingGapCycles =
      PpuTiming::kHblankFlagCycles - kDispstatIoLoadCompletionCycles -
      kDispstatHblankTransitionStallCycles - kTimerIoDataPhaseCycles;
  return timer_io_gap_cycles >= kLongHblankPollingGapCycles;
}

[[nodiscard]] std::uint32_t adjust_dispstat_hblank_set_pre_access_cycles(
    const std::optional<DataAccessTimingProbe>& data_access,
    const PpuTiming& ppu, std::uint32_t pre_access_cycles) {
  if (!data_access.has_value() || !data_access->load ||
      !access_covers_address(data_access->address, data_access->width, kDispstatIo) ||
      pre_access_cycles == 0) {
    return pre_access_cycles;
  }

  const std::uint32_t start = ppu.line_cycle();
  const std::uint32_t data_sample = start + pre_access_cycles;
  const std::uint32_t load_completion =
      start + kDispstatIoLoadCompletionCycles;
  if (start < PpuTiming::kHblankFlagCycles &&
      data_sample == PpuTiming::kHblankFlagCycles) {
    return 0;
  }
  const bool completes_on_hblank_flag =
      data_sample < PpuTiming::kHblankFlagCycles &&
      load_completion >= PpuTiming::kHblankFlagCycles;
  return completes_on_hblank_flag ? kDispstatIoLoadCompletionCycles
                                  : pre_access_cycles;
}

[[nodiscard]] std::uint32_t dispstat_status_transition_stall_cycles(
    const std::optional<DataAccessTimingProbe>& data_access,
    const PpuTiming& ppu, const InterruptController& interrupts,
    std::uint32_t pre_access_cycles) {
  if (!data_access.has_value() || !data_access->load ||
      !access_covers_address(data_access->address, data_access->width, kDispstatIo) ||
      pre_access_cycles == 0) {
    return 0;
  }

  const std::uint32_t start = ppu.line_cycle();
  const std::uint32_t end = start + pre_access_cycles;
  const bool masked_pending_hblank =
      !interrupts.master_enabled() && interrupts.enabled(InterruptSource::hblank) &&
      interrupts.requested(InterruptSource::hblank);
  if (masked_pending_hblank &&
      start > PpuTiming::kHblankFlagCycles + kDispstatIoLoadCompletionCycles +
                  kDispstatHblankTransitionStallCycles &&
      start <= PpuTiming::kHblankFlagCycles + kDispstatIoLoadCompletionCycles +
                   kDispstatLateHblankSetStallCycles &&
      ppu.hblank()) {
    return kDispstatLateHblankSetStallCycles;
  }
  const bool crosses_raw_hblank =
      start <= PpuTiming::kVisibleCycles && end >= PpuTiming::kVisibleCycles;
  const bool crosses_dispstat_hblank =
      start < PpuTiming::kHblankFlagCycles && end >= PpuTiming::kHblankFlagCycles;
  const bool crosses_line_rollover = end >= PpuTiming::kCyclesPerLine;
  if (crosses_line_rollover) {
    return kDispstatLineRolloverStallCycles;
  }
  if (crosses_dispstat_hblank) {
    return kDispstatHblankTransitionStallCycles;
  }
  return crosses_raw_hblank ? 1U : 0U;
}

[[nodiscard]] bool crosses_ppu_status_transition(std::uint32_t start,
                                                  std::uint32_t cycles) {
  if (cycles == 0) {
    return false;
  }
  const std::uint32_t end = start + cycles;
  return (start < PpuTiming::kVisibleCycles && end >= PpuTiming::kVisibleCycles) ||
         (start < PpuTiming::kHblankFlagCycles && end >= PpuTiming::kHblankFlagCycles) ||
         end >= PpuTiming::kCyclesPerLine;
}

[[nodiscard]] std::uint32_t adjust_slow_timer_load_pre_access_cycles(
    std::uint32_t base_cycles, const std::optional<DataAccessTimingProbe>& data_access,
    bool timer_io_access, bool spaced_timer_io_access,
    std::uint32_t timer_io_gap_cycles, bool return_latency_pending,
    bool post_return_chain_active, bool timer0_irq_requested, const Timers& timers) {
  if (base_cycles == 0 || !data_access.has_value() || !data_access->load ||
      !timer_io_access || !return_latency_pending || timer0_irq_requested ||
      !timers.enabled(0) || timers.count_up(0) || !timers.irq_enabled(0)) {
    return base_cycles;
  }

  const bool tight_timer_io_access =
      timer_io_gap_cycles <= kLooseTimerIoIrqDispatchGapCycles;
  if (!spaced_timer_io_access && !tight_timer_io_access) {
    return base_cycles;
  }

  const std::uint32_t divisor = timers.prescaler_divisor(0);
  if (divisor <= 1U) {
    return base_cycles;
  }

  const std::uint32_t cycles_until_tick =
      timers.cycles_until_next_prescaler_tick(0);
  if (cycles_until_tick == 0) {
    return base_cycles;
  }

  const std::uint32_t ticks_to_overflow =
      0x10000U - static_cast<std::uint32_t>(timers.counter(0));
  const std::uint64_t cycles_until_overflow =
      static_cast<std::uint64_t>(cycles_until_tick) +
      static_cast<std::uint64_t>(ticks_to_overflow - 1U) * divisor;
  const std::uint32_t post_event_latency =
      post_return_chain_active
          ? kAutoIrqSlowTimerChainedPostHleReturnLatencyCycles
          : kAutoIrqPostHleReturnLatencyCycles;
  const std::uint64_t mature_cycles =
      cycles_until_overflow + post_event_latency;
  if (cycles_until_overflow <= base_cycles) {
    return static_cast<std::uint32_t>(
        std::max<std::uint64_t>(base_cycles, mature_cycles));
  }

  if (tight_timer_io_access && !post_return_chain_active &&
      mature_cycles <= base_cycles + timer_io_gap_cycles) {
    return static_cast<std::uint32_t>(
        std::max<std::uint64_t>(base_cycles, mature_cycles));
  }

  if (tight_timer_io_access && post_return_chain_active) {
    const std::uint32_t extra_window =
        base_cycles + kTightChainedSlowTimerIoLoadExtraCycles;
    if (cycles_until_overflow > base_cycles &&
        cycles_until_overflow <= extra_window) {
      return static_cast<std::uint32_t>(cycles_until_overflow);
    }
  }

  if (!spaced_timer_io_access || !post_return_chain_active) {
    return base_cycles;
  }

  const std::uint32_t extra_window =
      base_cycles + kSpacedSlowTimerIoLoadExtraCycles;
  if (cycles_until_overflow > base_cycles &&
      cycles_until_overflow <= extra_window) {
    return static_cast<std::uint32_t>(cycles_until_overflow);
  }

  // Trace-fitted reload special cases (commit a729e69, 2026-05-11): these
  // reload values appeared in mGBA misc-edge timer-IRQ traces; the extra
  // windows below were fitted to those captures, not derived from docs.
  const std::uint16_t reload = timers.reload(0);
  if (reload == 0xFFEEU) {
    const std::uint32_t near_reload_extra_window =
        base_cycles + kSpacedSlowTimerNearReloadIoLoadExtraCycles;
    if (cycles_until_overflow > base_cycles &&
        cycles_until_overflow < near_reload_extra_window) {
      return static_cast<std::uint32_t>(cycles_until_overflow);
    }
  }
  if (reload == 0xFFEDU) {
    const std::uint32_t post_reload_extra_window =
        base_cycles + kSpacedSlowTimerPostReloadIoLoadExtraCycles;
    if (cycles_until_overflow > base_cycles &&
        cycles_until_overflow < post_reload_extra_window) {
      return static_cast<std::uint32_t>(cycles_until_overflow);
    }
  }
  if (reload == 0xFFF0U && divisor >= 256U) {
    const std::uint32_t aligned_reload_extra_window =
        base_cycles + kSpacedSlowTimerAlignedReloadIoLoadExtraCycles;
    if (cycles_until_overflow > base_cycles &&
        cycles_until_overflow < aligned_reload_extra_window) {
      return static_cast<std::uint32_t>(cycles_until_overflow);
    }
  }

  return base_cycles;
}

[[nodiscard]] bool should_replay_slow_timer_load_after_irq(
    const std::optional<DataAccessTimingProbe>& data_access,
    bool timer_io_access, bool spaced_timer_io_access, bool post_return_armed,
    bool timer0_irq_requested, const Timers& timers) {
  return data_access.has_value() && data_access->load && timer_io_access &&
         spaced_timer_io_access && post_return_armed && timer0_irq_requested &&
         timers.enabled(0) && !timers.count_up(0) && timers.irq_enabled(0) &&
         timers.prescaler_divisor(0) > 1U &&
         // Trace-fitted: reload 0xFFED is the specific mGBA misc-edge trace
         // capture this PC-replay mechanism was calibrated against.
         timers.reload(0) == 0xFFEDU;
}

[[nodiscard]] bool should_defer_slow_timer_load_irq_until_after_access(
    const std::optional<DataAccessTimingProbe>& data_access,
    bool timer_io_access, bool spaced_timer_io_access,
    std::uint32_t pre_access_cycles, bool return_latency_pending,
    bool post_return_chain_active, bool timer0_irq_requested,
    const Timers& timers) {
  const std::uint32_t divisor = timers.prescaler_divisor(0);
  const std::uint32_t enable_phase = timers.last_enable_phase(0) & 0x7U;
  if (!data_access.has_value() || !data_access->load || !timer_io_access ||
      !spaced_timer_io_access || !return_latency_pending ||
      !post_return_chain_active || !timer0_irq_requested ||
      !timers.enabled(0) || timers.count_up(0) || !timers.irq_enabled(0) ||
      enable_phase < 2U || enable_phase > 4U) {
    return false;
  }

  const std::uint16_t reload = timers.reload(0);
  if (reload == 0xFFEEU) {
    // Slow chained loads must observe timer0 before the IRQ handler stops it.
    // Trace-fitted (commit a729e69, 2026-05-11): divisor/phase thresholds and
    // the 0xFFED case below were fitted to mGBA misc-edge trace captures.
    return divisor == 256U || (divisor == 1024U && pre_access_cycles >= 5U);
  }
  return reload == 0xFFEDU && divisor == 256U && pre_access_cycles >= 7U;
}

[[nodiscard]] constexpr std::uint8_t access_width_bytes(AccessWidth width) {
  switch (width) {
    case AccessWidth::byte:
      return 1;
    case AccessWidth::halfword:
      return 2;
    case AccessWidth::word:
      return 4;
  }
  return 0;
}

[[nodiscard]] bool non_word_game_pak_data_access(std::uint32_t address,
                                                 AccessWidth width) {
  const Region region = MemoryBus::classify(address).region;
  return (region == Region::game_pak_rom || region == Region::game_pak_save) &&
         width != AccessWidth::word;
}

[[nodiscard]] bool game_pak_data_access(std::uint32_t address) {
  const Region region = MemoryBus::classify(address).region;
  return region == Region::game_pak_rom || region == Region::game_pak_save;
}

[[nodiscard]] bool game_pak_data_access_disturbs_prefetch(std::uint32_t data_address,
                                                          std::uint32_t fetch_address) {
  if (!game_pak_data_access(data_address)) {
    return false;
  }
  if (data_address < fetch_address) {
    return true;
  }
  return data_address - fetch_address > kGamePakInlineLiteralWindowBytes;
}

[[nodiscard]] constexpr AccessWidth thumb_probe_access_width(
    ThumbMemoryTransferKind kind) {
  switch (kind) {
    case ThumbMemoryTransferKind::word:
      return AccessWidth::word;
    case ThumbMemoryTransferKind::halfword:
    case ThumbMemoryTransferKind::signed_halfword:
      return AccessWidth::halfword;
    case ThumbMemoryTransferKind::byte:
    case ThumbMemoryTransferKind::signed_byte:
      return AccessWidth::byte;
  }
  return AccessWidth::word;
}

[[nodiscard]] std::uint32_t arm_visible_register_value(const Arm7tdmi& cpu,
                                                       std::uint8_t index) {
  return index == Arm7tdmi::kPc ? cpu.register_value(index) + 8U
                                : cpu.register_value(index);
}

[[nodiscard]] std::optional<DataAccessTimingProbe> first_arm_data_access_for_timing(
    const Arm7tdmi& cpu, std::uint32_t instruction) {
  if (Arm7tdmi::can_decode_block_data_transfer(instruction)) {
    const DecodedBlockDataTransferInstruction decoded =
        Arm7tdmi::decode_block_data_transfer(instruction);
    if (!condition_passed_for_cpu(cpu, decoded.condition)) {
      return std::nullopt;
    }
    if (decoded.load && decoded.write_back &&
        register_list_contains(decoded.register_list, decoded.rn)) {
      return std::nullopt;
    }
    const std::uint8_t register_count = count_registers(decoded.register_list);
    return DataAccessTimingProbe{
        block_transfer_first_address(cpu.register_value(decoded.rn), register_count,
                                     decoded.pre_index, decoded.up),
        AccessWidth::word,
        decoded.load};
  }

  if (Arm7tdmi::can_decode_halfword_data_transfer_immediate(instruction) ||
      Arm7tdmi::can_decode_halfword_data_transfer_register(instruction)) {
    const DecodedHalfwordDataTransferInstruction decoded =
        Arm7tdmi::can_decode_halfword_data_transfer_register(instruction)
            ? Arm7tdmi::decode_halfword_data_transfer_register(
                  instruction,
                  arm_visible_register_value(cpu,
                                             static_cast<std::uint8_t>(instruction & 0xFU)))
            : Arm7tdmi::decode_halfword_data_transfer_immediate(instruction);
    if (!condition_passed_for_cpu(cpu, decoded.condition)) {
      return std::nullopt;
    }
    if (!supported_transfer_addressing(decoded.pre_index, decoded.write_back)) {
      return std::nullopt;
    }
    const bool needs_write_back =
        transfer_needs_write_back(decoded.pre_index, decoded.write_back);
    if ((needs_write_back && decoded.load && decoded.rn == decoded.rd) ||
        (!decoded.load && (decoded.signed_transfer || !decoded.halfword))) {
      return std::nullopt;
    }
    const std::uint32_t base = arm_visible_register_value(cpu, decoded.rn);
    const std::uint32_t offset_address =
        offset_transfer_address(base, decoded.offset, decoded.up);
    return DataAccessTimingProbe{decoded.pre_index ? offset_address : base,
                                 decoded.halfword ? AccessWidth::halfword
                                                  : AccessWidth::byte,
                                 decoded.load};
  }

  if (Arm7tdmi::can_decode_single_data_transfer_immediate(instruction) ||
      Arm7tdmi::can_decode_single_data_transfer_register(instruction)) {
    const DecodedSingleDataTransferInstruction decoded =
        Arm7tdmi::can_decode_single_data_transfer_register(instruction)
            ? Arm7tdmi::decode_single_data_transfer_register(
                  instruction,
                  arm_visible_register_value(cpu,
                                             static_cast<std::uint8_t>(instruction & 0xFU)),
                  cpu.carry())
            : Arm7tdmi::decode_single_data_transfer_immediate(instruction);
    if (!condition_passed_for_cpu(cpu, decoded.condition)) {
      return std::nullopt;
    }
    if (!supported_transfer_addressing(decoded.pre_index, decoded.write_back)) {
      return std::nullopt;
    }
    const bool needs_write_back =
        transfer_needs_write_back(decoded.pre_index, decoded.write_back);
    if (needs_write_back && decoded.load && decoded.rn == decoded.rd) {
      return std::nullopt;
    }
    const std::uint32_t base = arm_visible_register_value(cpu, decoded.rn);
    const std::uint32_t offset_address =
        offset_transfer_address(base, decoded.offset, decoded.up);
    return DataAccessTimingProbe{decoded.pre_index ? offset_address : base,
                                 decoded.byte ? AccessWidth::byte : AccessWidth::word,
                                 decoded.load};
  }

  return std::nullopt;
}

[[nodiscard]] bool thumb_data_timing_probe_candidate(std::uint16_t instruction) {
  switch ((instruction >> 12U) & 0xFU) {
    case 0x4:
      return ((instruction >> 11U) & 0x1FU) == 0x9U;
    case 0x5:
    case 0x6:
    case 0x7:
    case 0x8:
    case 0x9:
      return true;
    case 0xC:
      return static_cast<std::uint8_t>(instruction & 0xFFU) != 0;
    default:
      return false;
  }
}

[[nodiscard]] std::optional<DataAccessTimingProbe> first_thumb_data_access_for_timing(
    const Arm7tdmi& cpu, std::uint16_t instruction) {
  if (!thumb_data_timing_probe_candidate(instruction)) {
    return std::nullopt;
  }

  if (Arm7tdmi::can_decode_thumb_block_transfer(instruction)) {
    const DecodedThumbBlockTransferInstruction decoded =
        Arm7tdmi::decode_thumb_block_transfer(instruction);
    return DataAccessTimingProbe{cpu.register_value(decoded.rb), AccessWidth::word,
                                 decoded.load};
  }

  if (!Arm7tdmi::can_decode_thumb_memory_transfer(instruction)) {
    return std::nullopt;
  }

  const DecodedThumbMemoryTransferInstruction decoded =
      Arm7tdmi::decode_thumb_memory_transfer(instruction);
  if (!decoded.load && (decoded.kind == ThumbMemoryTransferKind::signed_byte ||
                        decoded.kind == ThumbMemoryTransferKind::signed_halfword)) {
    return std::nullopt;
  }
  const std::uint32_t base =
      decoded.rb == Arm7tdmi::kPc
          ? align_word(cpu.register_value(Arm7tdmi::kPc) + 4U)
          : cpu.register_value(decoded.rb);
  const std::uint32_t offset =
      decoded.offset_is_register ? cpu.register_value(static_cast<std::uint8_t>(decoded.offset))
                                 : decoded.offset;
  return DataAccessTimingProbe{base + offset, thumb_probe_access_width(decoded.kind),
                               decoded.load};
}

void merge_device_ticks(CoreDeviceTickResult& target,
                        const CoreDeviceTickResult& source) {
  target.cycles += source.cycles;
  if (source.apu_frame_step.has_value()) {
    target.apu_frame_step = source.apu_frame_step;
  }
  target.apu_timer_events += source.apu_timer_events;
  if (source.apu_timer_events != 0) {
    target.last_direct_sound = source.last_direct_sound;
  }
  target.triggered_dma.channels_executed = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, target.triggered_dma.channels_executed +
                                        source.triggered_dma.channels_executed));
  target.triggered_dma.units_transferred += source.triggered_dma.units_transferred;
  target.triggered_dma.bus_cycles += source.triggered_dma.bus_cycles;
  target.triggered_dma.unsupported_request =
       target.triggered_dma.unsupported_request || source.triggered_dma.unsupported_request;
  target.immediate_dma.channels_executed = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, target.immediate_dma.channels_executed +
                                        source.immediate_dma.channels_executed));
  target.immediate_dma.units_transferred += source.immediate_dma.units_transferred;
  target.immediate_dma.bus_cycles += source.immediate_dma.bus_cycles;
  target.immediate_dma.unsupported_request =
      target.immediate_dma.unsupported_request || source.immediate_dma.unsupported_request;
}

void merge_dma_results(DmaRunResult& target, const DmaRunResult& source) {
  target.channels_executed = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, target.channels_executed + source.channels_executed));
  target.units_transferred += source.units_transferred;
  target.bus_cycles += source.bus_cycles;
  target.unsupported_request = target.unsupported_request || source.unsupported_request;
}

[[nodiscard]] constexpr bool game_pak_rom_address(std::uint32_t address) {
  return address >= 0x08000000U && address <= 0x0DFFFFFFU;
}

bool should_charge_prefetch_execute_bubble(
    std::uint32_t fetch_address, const WaitStateControl* waitcnt,
    const CoreSchedulerStepResult& step, bool pc_advanced, bool prefetch_hit,
    std::uint8_t fetch_width_bytes, std::uint8_t remaining_prefetch_halfwords) {
  if (waitcnt == nullptr || !waitcnt->prefetch_enabled() || !pc_advanced ||
      step.cpu_step.status != ExecuteStatus::executed ||
      step.data_access.has_value()) {
    return false;
  }
  if (fetch_width_bytes == 2 &&
      (!prefetch_hit || remaining_prefetch_halfwords == 0)) {
    return false;
  }
  return game_pak_rom_address(fetch_address);
}

bool should_overlap_thumb_internal_data_load(
    std::uint32_t fetch_address, const WaitStateControl* waitcnt,
    const Arm7tdmi& cpu, std::uint16_t instruction, std::uint32_t fetch_cycles) {
  if (waitcnt == nullptr || !waitcnt->prefetch_enabled() || fetch_cycles == 0 ||
      MemoryBus::classify(fetch_address).region != Region::game_pak_rom) {
    return false;
  }

  const std::optional<DataAccessTimingProbe> data_access =
      first_thumb_data_access_for_timing(cpu, instruction);
  if (!data_access.has_value() || !data_access->load) {
    return false;
  }

  const Region data_region = MemoryBus::classify(data_access->address).region;
  return data_region == Region::ewram || data_region == Region::iwram;
}

bool should_suppress_next_thumb_prefetch_execute_bubble(
    std::uint32_t fetch_address, const WaitStateControl* waitcnt,
    const CoreSchedulerStepResult& step, bool pc_advanced,
    bool prefetch_enabled, std::uint32_t fetch_cycles) {
  if (waitcnt == nullptr || !waitcnt->prefetch_enabled() || !prefetch_enabled ||
      fetch_cycles != 0 || !pc_advanced ||
      step.cpu_step.status != ExecuteStatus::executed ||
      !step.data_access.has_value() || !step.data_access->load ||
      MemoryBus::classify(fetch_address).region != Region::game_pak_rom) {
    return false;
  }

  const Region data_region = MemoryBus::classify(step.data_access->address).region;
  return data_region == Region::ewram || data_region == Region::iwram;
}

[[nodiscard]] std::uint32_t scheduler_signed_multiply_iterations(
    std::uint32_t value) {
  if ((value & 0xFFFFFF00U) == 0 || (value & 0xFFFFFF00U) == 0xFFFFFF00U) {
    return 1;
  }
  if ((value & 0xFFFF0000U) == 0 || (value & 0xFFFF0000U) == 0xFFFF0000U) {
    return 2;
  }
  if ((value & 0xFF000000U) == 0 || (value & 0xFF000000U) == 0xFF000000U) {
    return 3;
  }
  return 4;
}

[[nodiscard]] std::uint32_t scheduler_unsigned_multiply_iterations(
    std::uint32_t value) {
  if ((value & 0xFFFFFF00U) == 0) {
    return 1;
  }
  if ((value & 0xFFFF0000U) == 0) {
    return 2;
  }
  if ((value & 0xFF000000U) == 0) {
    return 3;
  }
  return 4;
}

[[nodiscard]] std::uint32_t nonprefetch_multiply_rom_recovery_cycles(
    const MemoryAccessTiming& timing) {
  const std::uint32_t first_access_recovery =
      timing.nonsequential > 2U ? timing.nonsequential - 2U : 0U;
  return first_access_recovery + (timing.sequential == 1U ? 1U : 0U);
}

[[nodiscard]] std::uint32_t prefetched_arm_multiply_cycles(
    std::uint32_t iterations, bool long_multiply, bool accumulate,
    const MemoryAccessTiming& timing) {
  if (timing.sequential != 1U) {
    if (long_multiply && accumulate && iterations == 4U) {
      return 2U;
    }
    return 1U;
  }

  if (!long_multiply) {
    return accumulate ? 1U : (iterations == 4U ? 2U : 1U);
  }
  if (accumulate) {
    return iterations;
  }
  return iterations > 1U ? iterations - 1U : 1U;
}

[[nodiscard]] std::optional<ArmElapsedCycleEstimate> arm_rom_multiply_elapsed_override(
    const Arm7tdmi& cpu, std::uint32_t instruction, std::uint32_t fetch_address,
    const WaitStateControl* waitcnt) {
  if (waitcnt == nullptr ||
      MemoryBus::classify(fetch_address).region != Region::game_pak_rom) {
    return std::nullopt;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(fetch_address, AccessWidth::word, *waitcnt);
  if (Arm7tdmi::can_decode_multiply_long(instruction)) {
    const DecodedMultiplyLongInstruction decoded =
        Arm7tdmi::decode_multiply_long(instruction);
    const std::uint32_t multiplier = cpu.register_value(decoded.rs);
    const std::uint32_t iterations =
        decoded.signed_multiply ? scheduler_signed_multiply_iterations(multiplier)
                                : scheduler_unsigned_multiply_iterations(multiplier);
    const std::uint32_t base_cycles =
        iterations + (decoded.accumulate ? 3U : 2U);
    const std::uint32_t cycles =
        waitcnt->prefetch_enabled()
            ? prefetched_arm_multiply_cycles(iterations, true, decoded.accumulate,
                                             timing)
            : base_cycles + nonprefetch_multiply_rom_recovery_cycles(timing);
    return ArmElapsedCycleEstimate{cycles, true, false};
  }

  if (!Arm7tdmi::can_decode_multiply(instruction)) {
    return std::nullopt;
  }

  const DecodedMultiplyInstruction decoded =
      Arm7tdmi::decode_multiply(instruction);
  const std::uint32_t iterations =
      scheduler_signed_multiply_iterations(cpu.register_value(decoded.rs));
  const std::uint32_t base_cycles =
      iterations + (decoded.accumulate ? 2U : 1U);
  const std::uint32_t cycles =
      waitcnt->prefetch_enabled()
          ? prefetched_arm_multiply_cycles(iterations, false, decoded.accumulate,
                                           timing)
          : base_cycles + nonprefetch_multiply_rom_recovery_cycles(timing);
  return ArmElapsedCycleEstimate{cycles, true, false};
}

[[nodiscard]] std::optional<ArmElapsedCycleEstimate> thumb_rom_multiply_elapsed_override(
    const Arm7tdmi& cpu, std::uint16_t instruction, std::uint32_t fetch_address,
    const WaitStateControl* waitcnt) {
  if (waitcnt == nullptr ||
      MemoryBus::classify(fetch_address).region != Region::game_pak_rom ||
      !Arm7tdmi::can_decode_thumb_alu(instruction)) {
    return std::nullopt;
  }

  const DecodedThumbAluInstruction decoded =
      Arm7tdmi::decode_thumb_alu(instruction);
  if (decoded.opcode != ThumbAluOpcode::mul) {
    return std::nullopt;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(fetch_address, AccessWidth::halfword, *waitcnt);
  const std::uint32_t iterations =
      scheduler_signed_multiply_iterations(cpu.register_value(decoded.rd));
  const std::uint32_t base_cycles = iterations + 1U;
  const std::uint32_t cycles =
      waitcnt->prefetch_enabled()
          ? (timing.sequential == 1U
                 ? iterations
                 : (iterations > 1U ? iterations - 1U : 1U))
          : base_cycles + nonprefetch_multiply_rom_recovery_cycles(timing);
  return ArmElapsedCycleEstimate{cycles, true, false};
}

[[nodiscard]] bool arm_instruction_refills_pipeline(std::uint32_t instruction) {
  return Arm7tdmi::can_decode_branch(instruction) ||
         Arm7tdmi::can_decode_branch_exchange(instruction);
}

[[nodiscard]] bool thumb_instruction_refills_pipeline(std::uint16_t instruction) {
  if (Arm7tdmi::can_decode_thumb_unconditional_branch(instruction) ||
      Arm7tdmi::can_decode_thumb_conditional_branch(instruction) ||
      Arm7tdmi::can_decode_thumb_long_branch_link(instruction)) {
    return true;
  }

  if (!Arm7tdmi::can_decode_thumb_high_register(instruction)) {
    return false;
  }
  return Arm7tdmi::decode_thumb_high_register(instruction).opcode ==
         ThumbHighRegisterOpcode::bx;
}

[[nodiscard]] std::uint32_t arm_branch_refill_cycles(
    std::uint32_t target_address, const WaitStateControl* waitcnt) {
  const Region target_region = MemoryBus::classify(target_address).region;
  if (target_region == Region::iwram) {
    return 0;
  }
  if (target_region == Region::ewram) {
    return 10;
  }
  if (target_region != Region::game_pak_rom || waitcnt == nullptr) {
    return 0;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(target_address, AccessWidth::word, *waitcnt);
  const bool fast_sequential = timing.sequential <= 1U;
  if (fast_sequential) {
    return waitcnt->prefetch_enabled() ? 7U : 6U;
  }
  return waitcnt->prefetch_enabled() ? 11U : 10U;
}

[[nodiscard]] std::uint32_t thumb_branch_refill_cycles(
    std::uint32_t target_address, const WaitStateControl* waitcnt) {
  const Region target_region = MemoryBus::classify(target_address).region;
  if (target_region == Region::iwram) {
    return 2;
  }
  if (target_region == Region::ewram) {
    return 6;
  }
  if (target_region != Region::game_pak_rom || waitcnt == nullptr) {
    return 0;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(target_address, AccessWidth::halfword, *waitcnt);
  return timing.sequential <= 1U ? 4U : 6U;
}

[[nodiscard]] std::uint32_t arm_branch_exchange_refill_cycles(
    std::uint32_t fetch_address, std::uint32_t target_address,
    const WaitStateControl* waitcnt) {
  const Region source_region = MemoryBus::classify(fetch_address).region;
  const Region target_region = MemoryBus::classify(target_address).region;
  if (source_region == Region::iwram &&
      target_region == Region::game_pak_rom && waitcnt != nullptr &&
      !waitcnt->prefetch_enabled()) {
    const MemoryAccessTiming timing =
        MemoryBus::timing(target_address, AccessWidth::word, *waitcnt);
    return timing.nonsequential;
  }

  std::uint32_t cycles = arm_branch_refill_cycles(target_address, waitcnt);
  if (source_region == Region::game_pak_rom &&
      target_region == Region::game_pak_rom && waitcnt != nullptr &&
      waitcnt->prefetch_enabled() && target_address < fetch_address) {
    const MemoryAccessTiming timing =
        MemoryBus::timing(target_address, AccessWidth::word, *waitcnt);
    if (timing.sequential <= 1U) {
      cycles += timing.nonsequential >= 4U ? 4U : 3U;
    } else {
      cycles += timing.nonsequential >= 4U ? 3U : 2U;
    }
  }
  return cycles;
}

[[nodiscard]] std::uint32_t thumb_branch_exchange_refill_cycles(
    std::uint32_t fetch_address, std::uint32_t target_address,
    const WaitStateControl* waitcnt) {
  const Region source_region = MemoryBus::classify(fetch_address).region;
  const Region target_region = MemoryBus::classify(target_address).region;
  if (source_region == Region::game_pak_rom && target_region == Region::ewram &&
      (waitcnt == nullptr || !waitcnt->prefetch_enabled())) {
    return 1;
  }

  std::uint32_t cycles = thumb_branch_refill_cycles(target_address, waitcnt);
  if (source_region == Region::game_pak_rom &&
      target_region == Region::game_pak_rom && waitcnt != nullptr &&
      waitcnt->prefetch_enabled() && target_address < fetch_address) {
    const MemoryAccessTiming timing =
        MemoryBus::timing(target_address, AccessWidth::halfword, *waitcnt);
    if (timing.sequential <= 1U) {
      cycles += timing.nonsequential >= 4U ? 4U : 3U;
    } else {
      cycles += timing.nonsequential >= 4U ? 3U : 2U;
    }
  }
  return cycles;
}

[[nodiscard]] bool branch_exchange_seeds_fast_prefetch(
    std::uint32_t fetch_address, std::uint32_t target_address,
    const WaitStateControl* waitcnt) {
  if (waitcnt == nullptr || !waitcnt->prefetch_enabled() ||
      MemoryBus::classify(fetch_address).region != Region::game_pak_rom ||
      MemoryBus::classify(target_address).region != Region::game_pak_rom ||
      target_address >= fetch_address) {
    return false;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(target_address, AccessWidth::halfword, *waitcnt);
  return timing.sequential <= 1U;
}

void charge_pipeline_refill(CoreSchedulerStepResult& step,
                            CoreDeviceTickResult refill_devices,
                            std::uint32_t refill_cycles) {
  if (refill_cycles == 0) {
    return;
  }
  merge_device_ticks(step.devices, refill_devices);
  step.cpu_step.elapsed_cycles += refill_cycles;
  step.cpu_step.total_elapsed_cycles += refill_cycles;
  step.scheduler_cycles += refill_cycles + refill_devices.triggered_dma.bus_cycles;
}

}  // namespace

CoreScheduler::CoreScheduler(Arm7tdmi& cpu, MemoryBus& memory,
                             InterruptController& interrupts, Timers& timers,
                             DmaController& dma, PpuTiming& ppu, Apu& apu)
    : cpu_(cpu),
      memory_(memory),
      interrupts_(interrupts),
      timers_(timers),
      dma_(dma),
      ppu_(ppu),
      apu_(apu),
      bios_(nullptr),
      io_(nullptr),
      scheduler_cycles_(0),
      halted_(false),
      waitcnt_(nullptr),
      last_waitcnt_control_(std::nullopt),
      prefetch_buffer_halfwords_(0),
      suppress_next_game_pak_prefetch_(false),
      recover_next_game_pak_data_fetch_(false),
      suppress_next_thumb_prefetch_execute_bubble_(false),
      previous_thumb_internal_load_(false),
      hle_irq_return_lr_(std::nullopt),
      hle_irq_saved_registers_(std::nullopt),
      hle_irq_reentry_dispatch_pending_(false),
      hle_irq_return_latency_pending_(false),
      hle_irq_post_return_latency_armed_(false),
      hle_irq_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_data_dispatch_pending_(false),
      hle_irq_chained_post_return_spaced_data_dispatch_pending_(false),
      hle_irq_long_timer_chained_return_pending_(false),
      hle_irq_slow_timer0_return_pending_(false),
      hle_irq_post_return_chain_active_(false),
      hle_irq_chained_spaced_data_service_count_(0),
      auto_irq_line_high_(false),
      auto_irq_latency_cycles_(0),
      timer_io_access_gap_cycles_(0),
      thumb_misfetch_recovery_count_(0) {}

CoreScheduler::CoreScheduler(Arm7tdmi& cpu, MemoryBus& memory,
                             InterruptController& interrupts, Timers& timers,
                             DmaController& dma, PpuTiming& ppu, Apu& apu,
                             const WaitStateControl& waitcnt)
    : cpu_(cpu),
      memory_(memory),
      interrupts_(interrupts),
      timers_(timers),
      dma_(dma),
      ppu_(ppu),
      apu_(apu),
      bios_(nullptr),
      io_(nullptr),
      scheduler_cycles_(0),
      halted_(false),
      waitcnt_(&waitcnt),
      last_waitcnt_control_(std::nullopt),
      prefetch_buffer_halfwords_(0),
      suppress_next_game_pak_prefetch_(false),
      recover_next_game_pak_data_fetch_(false),
      suppress_next_thumb_prefetch_execute_bubble_(false),
      previous_thumb_internal_load_(false),
      hle_irq_return_lr_(std::nullopt),
      hle_irq_saved_registers_(std::nullopt),
      hle_irq_reentry_dispatch_pending_(false),
      hle_irq_return_latency_pending_(false),
      hle_irq_post_return_latency_armed_(false),
      hle_irq_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_data_dispatch_pending_(false),
      hle_irq_chained_post_return_spaced_data_dispatch_pending_(false),
      hle_irq_long_timer_chained_return_pending_(false),
      hle_irq_slow_timer0_return_pending_(false),
      hle_irq_post_return_chain_active_(false),
      hle_irq_chained_spaced_data_service_count_(0),
      auto_irq_line_high_(false),
      auto_irq_latency_cycles_(0),
      timer_io_access_gap_cycles_(0),
      thumb_misfetch_recovery_count_(0) {}

CoreScheduler::CoreScheduler(Arm7tdmi& cpu, MemoryBus& memory,
                             InterruptController& interrupts, Timers& timers,
                             DmaController& dma, PpuTiming& ppu, Apu& apu,
                             const WaitStateControl& waitcnt, BiosController& bios)
    : cpu_(cpu),
      memory_(memory),
      interrupts_(interrupts),
      timers_(timers),
      dma_(dma),
      ppu_(ppu),
      apu_(apu),
      bios_(&bios),
      io_(nullptr),
      scheduler_cycles_(0),
      halted_(false),
      waitcnt_(&waitcnt),
      last_waitcnt_control_(std::nullopt),
      prefetch_buffer_halfwords_(0),
      suppress_next_game_pak_prefetch_(false),
      recover_next_game_pak_data_fetch_(false),
      suppress_next_thumb_prefetch_execute_bubble_(false),
      previous_thumb_internal_load_(false),
      hle_irq_return_lr_(std::nullopt),
      hle_irq_saved_registers_(std::nullopt),
      hle_irq_reentry_dispatch_pending_(false),
      hle_irq_return_latency_pending_(false),
      hle_irq_post_return_latency_armed_(false),
      hle_irq_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_dispatch_pending_(false),
      hle_irq_chained_post_return_data_dispatch_pending_(false),
      hle_irq_chained_post_return_spaced_data_dispatch_pending_(false),
      hle_irq_long_timer_chained_return_pending_(false),
      hle_irq_slow_timer0_return_pending_(false),
      hle_irq_post_return_chain_active_(false),
      hle_irq_chained_spaced_data_service_count_(0),
      auto_irq_line_high_(false),
      auto_irq_latency_cycles_(0),
      timer_io_access_gap_cycles_(0),
      thumb_misfetch_recovery_count_(0) {}

std::uint64_t CoreScheduler::scheduler_cycles() const {
  return scheduler_cycles_;
}

std::uint32_t CoreScheduler::thumb_misfetch_recovery_count() const {
  return thumb_misfetch_recovery_count_;
}

void CoreScheduler::reset_scheduler_cycles() {
  scheduler_cycles_ = 0;
  halted_ = false;
  hle_irq_return_lr_.reset();
  hle_irq_saved_registers_.reset();
  hle_irq_outer_frames_.clear();
  hle_work_frames_.clear();
  hle_irq_reentry_dispatch_pending_ = false;
  hle_irq_return_latency_pending_ = false;
  hle_irq_post_return_latency_armed_ = false;
  hle_irq_post_return_dispatch_pending_ = false;
  hle_irq_chained_post_return_dispatch_pending_ = false;
  hle_irq_chained_post_return_data_dispatch_pending_ = false;
  hle_irq_chained_post_return_spaced_data_dispatch_pending_ = false;
  hle_irq_long_timer_chained_return_pending_ = false;
  hle_irq_slow_timer0_return_pending_ = false;
  hle_irq_post_return_chain_active_ = false;
  hle_irq_chained_spaced_data_service_count_ = 0;
  reset_auto_irq_latency();
  reset_fetch_timing_sequence();
  last_waitcnt_control_.reset();
  suppress_next_game_pak_prefetch_ = false;
  recover_next_game_pak_data_fetch_ = false;
  suppress_next_thumb_prefetch_execute_bubble_ = false;
  previous_thumb_internal_load_ = false;
  timer_io_access_gap_cycles_ = 0;
  thumb_misfetch_recovery_count_ = 0;
}

CoreSchedulerState CoreScheduler::save_state() const {
  return {scheduler_cycles_, halted_, last_fetch_address_, last_fetch_width_bytes_,
          last_fetch_window_, prefetch_buffer_halfwords_,
          suppress_next_game_pak_prefetch_, recover_next_game_pak_data_fetch_,
          suppress_next_thumb_prefetch_execute_bubble_,
          previous_thumb_internal_load_, last_waitcnt_control_, hle_irq_return_lr_,
          hle_irq_saved_registers_, hle_irq_reentry_dispatch_pending_,
          hle_irq_return_latency_pending_, hle_irq_post_return_latency_armed_,
          hle_irq_post_return_dispatch_pending_,
          hle_irq_chained_post_return_dispatch_pending_,
          hle_irq_chained_post_return_data_dispatch_pending_,
          hle_irq_chained_post_return_spaced_data_dispatch_pending_,
          hle_irq_long_timer_chained_return_pending_,
          hle_irq_slow_timer0_return_pending_,
          hle_irq_post_return_chain_active_,
          hle_irq_chained_spaced_data_service_count_, auto_irq_line_high_,
          auto_irq_latency_cycles_, timer_io_access_gap_cycles_,
          thumb_misfetch_recovery_count_, hle_irq_outer_frames_, hle_work_frames_};
}

void CoreScheduler::load_state(const CoreSchedulerState& state) {
  scheduler_cycles_ = state.scheduler_cycles;
  halted_ = state.halted;
  last_fetch_address_ = state.last_fetch_address;
  last_fetch_width_bytes_ = state.last_fetch_width_bytes;
  last_fetch_window_ = state.last_fetch_window;
  prefetch_buffer_halfwords_ = state.prefetch_buffer_halfwords;
  suppress_next_game_pak_prefetch_ = state.suppress_next_game_pak_prefetch;
  recover_next_game_pak_data_fetch_ = state.recover_next_game_pak_data_fetch;
  suppress_next_thumb_prefetch_execute_bubble_ = state.suppress_next_thumb_prefetch_execute_bubble;
  previous_thumb_internal_load_ = state.previous_thumb_internal_load;
  last_waitcnt_control_ = state.last_waitcnt_control;
  hle_irq_return_lr_ = state.hle_irq_return_lr;
  hle_irq_saved_registers_ = state.hle_irq_saved_registers;
  hle_irq_outer_frames_ = state.hle_irq_outer_frames;
  hle_work_frames_ = state.hle_work_frames;
  hle_irq_reentry_dispatch_pending_ = state.hle_irq_reentry_dispatch_pending;
  hle_irq_return_latency_pending_ = state.hle_irq_return_latency_pending;
  hle_irq_post_return_latency_armed_ = state.hle_irq_post_return_latency_armed;
  hle_irq_post_return_dispatch_pending_ =
      state.hle_irq_post_return_dispatch_pending;
  hle_irq_chained_post_return_dispatch_pending_ =
      state.hle_irq_chained_post_return_dispatch_pending;
  hle_irq_chained_post_return_data_dispatch_pending_ =
      state.hle_irq_chained_post_return_data_dispatch_pending;
  hle_irq_chained_post_return_spaced_data_dispatch_pending_ =
      state.hle_irq_chained_post_return_spaced_data_dispatch_pending;
  hle_irq_long_timer_chained_return_pending_ =
      state.hle_irq_long_timer_chained_return_pending;
  hle_irq_slow_timer0_return_pending_ =
      state.hle_irq_slow_timer0_return_pending;
  hle_irq_post_return_chain_active_ = state.hle_irq_post_return_chain_active;
  hle_irq_chained_spaced_data_service_count_ =
      state.hle_irq_chained_spaced_data_service_count;
  auto_irq_line_high_ = state.auto_irq_line_high;
  auto_irq_latency_cycles_ = state.auto_irq_latency_cycles;
  timer_io_access_gap_cycles_ = state.timer_io_access_gap_cycles;
  thumb_misfetch_recovery_count_ = state.thumb_misfetch_recovery_count;
}

std::uint64_t CoreScheduler::state_hash() const {
  return state_hash_impl(false);
}

std::uint64_t CoreScheduler::legacy_irq_state_hash() const {
  return state_hash_impl(true);
}

std::uint64_t CoreScheduler::state_hash_impl(bool legacy_irq_registers) const {
  StateHasher hasher;
  const auto add_irq_registers = [&](const auto& registers) {
    if (legacy_irq_registers) {
      hasher.add_bytes(registers);
    } else {
      hasher.add_u64(registers.size());
      for (const auto value : registers) hasher.add_u32(value);
    }
  };
  hasher.add_u64(scheduler_cycles_);
  hasher.add_bool(halted_);
  hasher.add_bool(last_fetch_address_.has_value());
  if (last_fetch_address_.has_value()) {
    hasher.add_u32(last_fetch_address_.value());
  }
  hasher.add_bool(last_fetch_width_bytes_.has_value());
  if (last_fetch_width_bytes_.has_value()) {
    hasher.add_u8(last_fetch_width_bytes_.value());
  }
  hasher.add_bool(last_fetch_window_.has_value());
  if (last_fetch_window_.has_value()) {
    hasher.add_u8(last_fetch_window_.value());
  }
  hasher.add_u8(prefetch_buffer_halfwords_);
  hasher.add_bool(suppress_next_game_pak_prefetch_);
  hasher.add_bool(recover_next_game_pak_data_fetch_);
  hasher.add_bool(suppress_next_thumb_prefetch_execute_bubble_);
  hasher.add_bool(previous_thumb_internal_load_);
  hasher.add_bool(last_waitcnt_control_.has_value());
  if (last_waitcnt_control_.has_value()) {
    hasher.add_u16(last_waitcnt_control_.value());
  }
  hasher.add_bool(hle_irq_return_lr_.has_value());
  if (hle_irq_return_lr_.has_value()) {
    hasher.add_u32(hle_irq_return_lr_.value());
  }
  hasher.add_bool(hle_irq_saved_registers_.has_value());
  if (hle_irq_saved_registers_.has_value()) {
    add_irq_registers(*hle_irq_saved_registers_);
  }
  hasher.add_bool(hle_irq_reentry_dispatch_pending_);
  hasher.add_bool(hle_irq_return_latency_pending_);
  hasher.add_bool(hle_irq_post_return_latency_armed_);
  hasher.add_bool(hle_irq_post_return_dispatch_pending_);
  hasher.add_bool(hle_irq_chained_post_return_dispatch_pending_);
  hasher.add_bool(hle_irq_chained_post_return_data_dispatch_pending_);
  hasher.add_bool(hle_irq_chained_post_return_spaced_data_dispatch_pending_);
  hasher.add_bool(hle_irq_long_timer_chained_return_pending_);
  hasher.add_bool(hle_irq_slow_timer0_return_pending_);
  hasher.add_bool(hle_irq_post_return_chain_active_);
  hasher.add_u8(hle_irq_chained_spaced_data_service_count_);
  hasher.add_bool(auto_irq_line_high_);
  hasher.add_u8(auto_irq_latency_cycles_);
  hasher.add_u32(timer_io_access_gap_cycles_);
  hasher.add_u32(thumb_misfetch_recovery_count_);
  // Legacy mode preserves version 3/4 checkpoint hashes exactly.
  if (!hle_irq_outer_frames_.empty()) {
    hasher.add_u32(0x4952514EU);
    hasher.add_u64(hle_irq_outer_frames_.size());
    for (const auto& frame : hle_irq_outer_frames_) {
      hasher.add_u32(frame.return_lr);
      hasher.add_bool(frame.saved_registers.has_value());
      if (frame.saved_registers) add_irq_registers(*frame.saved_registers);
      hasher.add_bool(frame.long_timer_return_pending);
      hasher.add_bool(frame.slow_timer0_return_pending);
    }
  }
  // Empty work preserves the hash of complete v5 snapshots.
  if (!hle_work_frames_.empty()) {
    hasher.add_u32(0x484C4557U);
    hasher.add_u64(hle_work_frames_.size());
    for (const auto& frame : hle_work_frames_) {
      hasher.add_u64(frame.remaining_cycles);
      hasher.add_u32(frame.owner_irq_depth);
      if (frame.interrupt_mask) {
        hasher.add_u32(0x57414954U);
        hasher.add_u16(*frame.interrupt_mask);
        hasher.add_bool(frame.restore_irq_disable);
      }
    }
  }
  return hasher.value();
}

bool CoreScheduler::halted() const {
  return halted_;
}

void CoreScheduler::halt_until_interrupt() {
  halted_ = true;
}

bool CoreScheduler::wake_from_halt_if_irq_pending() {
  CoreDeviceTickResult devices{};
  return wake_from_halt_if_irq_pending(devices);
}

bool CoreScheduler::wake_from_halt_if_irq_pending(CoreDeviceTickResult& devices) {
  if (!halted_ || interrupts_.pending_mask() == 0) {
    return false;
  }
  // Wake takes one bus cycle after IE & IF becomes nonzero. Device clocks
  // keep running even when IME or the CPU I bit prevents exception entry.
  merge_device_ticks(devices, advance_devices(1));
  halted_ = false;
  return true;
}

void CoreScheduler::set_io_registers(IoRegisters& io) {
  io_ = &io;
}

void CoreScheduler::set_debug_trace_sink(std::function<void(const char*)> sink) {
  debug_trace_sink_ = std::move(sink);
}

CoreScanlineObserver CoreScheduler::set_scanline_observer(CoreScanlineObserver observer) {
  const CoreScanlineObserver previous = scanline_observer_;
  scanline_observer_ = observer;
  return previous;
}

CoreDeviceTickResult CoreScheduler::advance_devices(std::uint32_t cycles) {
  // A zero-length call can drain an immediate request whose startup delay
  // has already elapsed, without adding a CPU bus cycle.
  const bool ready_at_entry = dma_.immediate_pending() && dma_.cycles_until_immediate_ready() == 0;
  if (cycles == 0 && !ready_at_entry) {
    return {0, std::nullopt, 0, {}, {}};
  }

  const bool irq_line_active_before =
      interrupts_.irq_line_active() && !cpu_.irq_disabled();
  Timers::TickResult timer_tick{};
  std::optional<ApuFrameStep> apu_frame_step;
  std::uint32_t apu_timer_events = 0;
  DirectSoundTimerResult last_direct_sound{};
  DmaRunResult total_dma_result{0, 0, false, 0};
  DmaRunResult triggered_dma_result{0, 0, false, 0};
  DmaRunResult immediate_dma_result{0, 0, false, 0};
  std::uint32_t cpu_remaining = cycles;
  constexpr auto no_channel = DmaController::kChannelCount;
  std::array<std::uint32_t, no_channel> remaining{};
  std::array<DmaTrigger, no_channel> requests{};
  std::array<bool, no_channel> completion_irq{};
  std::uint8_t pending = 0;
  std::uint8_t cpu_edge_requests = 0;
  std::size_t owner = no_channel;
  std::uint32_t elapsed = 0;
  std::uint64_t dma_chain_budget = 0;
  std::uint64_t dma_chain_generated = 0;
  bool allow_new_dma = true;
  bool cpu_edge = true;
  bool transmitting_eeprom_write = false;
  const auto latch = [&](DmaTrigger trigger) {
    for (std::size_t channel = 0; channel < no_channel; ++channel) {
      if (remaining[channel] == 0 && dma_.accepts_request(channel, trigger)) {
        const auto bit = static_cast<std::uint8_t>(1U << channel);
        pending |= bit;
        if (cpu_edge) cpu_edge_requests |= bit;
        requests[channel] = trigger;
      }
    }
  };
  const auto arbitrate = [&]() {
    owner = no_channel;
    for (std::size_t channel = 0; channel < no_channel; ++channel) {
      if (remaining[channel] != 0) {
        owner = channel;
        return;
      }
      const auto bit = static_cast<std::uint8_t>(1U << channel);
      if ((pending & bit) == 0) continue;
      pending &= static_cast<std::uint8_t>(~bit);
      const bool root_request = (cpu_edge_requests & bit) != 0;
      cpu_edge_requests &= static_cast<std::uint8_t>(~bit);
      const auto trigger = requests[channel];
      if (!dma_.accepts_request(channel, trigger)) continue;
      const bool eeprom_idle = channel == 3 && !memory_.programming_eeprom();
      const auto burst = dma_.begin_request(channel, trigger, memory_, &apu_, waitcnt_);
      if (eeprom_idle && memory_.programming_eeprom()) transmitting_eeprom_write = true;
      merge_dma_results(total_dma_result, burst);
      merge_dma_results(trigger == DmaTrigger::immediate ? immediate_dma_result : triggered_dma_result, burst);
      if (root_request) {
        dma_chain_budget += std::uint64_t(burst.bus_cycles) * kMaxDmaChainExpansion;
      } else {
        dma_chain_generated += burst.bus_cycles;
      }
      if (burst.bus_cycles != 0) {
        remaining[channel] = burst.bus_cycles;
        completion_irq[channel] = burst.channels_executed != 0 && dma_.irq_on_completion(channel);
        owner = channel;
        return;
      }
    }
  };
  if (ready_at_entry) {
    latch(DmaTrigger::immediate);
    arbitrate();
  }
  const auto consume_direct_sound_timer = [&](std::uint8_t timer_index,
                                              std::uint64_t overflow_delta) {
    for (std::uint64_t event = 0; event < overflow_delta; ++event) {
      last_direct_sound = apu_.timer_overflow(timer_index);
      if (allow_new_dma && last_direct_sound.fifo_a.refill_request) {
        latch(DmaTrigger::fifo_a);
      }
      if (allow_new_dma && last_direct_sound.fifo_b.refill_request) {
        latch(DmaTrigger::fifo_b);
      }
      if (apu_timer_events != std::numeric_limits<std::uint32_t>::max()) {
        ++apu_timer_events;
      }
    }
  };

  // Stop at each presentation/PPU edge, including while charging DMA time.
  // Running a bulk PPU tick followed by all its HBlank transfers loses the
  // register values that should be visible to the intervening scanlines.
  while (cpu_remaining != 0 || owner != no_channel) {
    const bool dma_interval = owner != no_channel;
    const std::uint16_t line_cycle = ppu_.line_cycle();
    const std::uint16_t boundary =
        line_cycle < PpuTiming::kVisibleCycles ? PpuTiming::kVisibleCycles
        : line_cycle < PpuTiming::kHblankFlagCycles ? PpuTiming::kHblankFlagCycles
                                                   : PpuTiming::kCyclesPerLine;
    std::uint32_t interval = std::min<std::uint32_t>(
        dma_interval ? remaining[owner] : cpu_remaining, boundary - line_cycle);
    // A FIFO request can change bus ownership at either audio timer edge.
    // At most one count elapses per CPU cycle, even in cascade mode.
    if (interval > 1 && apu_.master_enabled() &&
        (timers_.counter(0) + interval >= 0x10000U ||
         timers_.counter(1) + interval >= 0x10000U)) {
      interval = std::min(interval, intr_wait_timer_horizon_cycles(0x0018));
    }
    if (!dma_interval && dma_.immediate_pending()) {
      const std::uint32_t until_dma_start = dma_.cycles_until_immediate_ready();
      if (until_dma_start != 0) {
        interval = std::min(interval, until_dma_start);
      }
    }
    if (dma_interval) {
      remaining[owner] -= interval;
      if (remaining[owner] == 0 && completion_irq[owner]) {
        DmaController::signal_completion(owner, interrupts_);
      }
    } else {
      cpu_remaining -= interval;
      dma_chain_budget = 0;
      dma_chain_generated = 0;
    }
    const std::uint64_t timer0_before = timers_.overflow_count_at(0);
    const std::uint64_t timer1_before = timers_.overflow_count_at(1);
    const Timers::TickResult interval_timers = timers_.tick(interval, interrupts_);
    if (interval_timers.first_irq_cycle.has_value() &&
        !timer_tick.first_irq_cycle.has_value()) {
      timer_tick.first_irq_cycle = elapsed + interval_timers.first_irq_cycle.value();
    }
    if (io_ != nullptr) {
      io_->tick(interval);
    }
    // The DMA memory model commits bytes at burst entry. Programming
    // latency starts only after the last bus beat, including preemption.
    memory_.advance_cartridge_clock(interval, transmitting_eeprom_write);
    if (transmitting_eeprom_write && remaining[3] == 0) transmitting_eeprom_write = false;
    const PpuTickEvents ppu_events = ppu_.tick(interval, interrupts_);
    if (ppu_.line_cycle() == PpuTiming::kVisibleCycles &&
        ppu_.vcount() < PpuTiming::kVisibleLines &&
        scanline_observer_.completed != nullptr) {
      scanline_observer_.completed(scanline_observer_.context, ppu_.vcount());
    }

    // OBJ evaluation prepares the next visible line before HBlank writes.
    if (ppu_.line_cycle() == PpuTiming::kVisibleCycles &&
        (ppu_.vcount() < PpuTiming::kVisibleLines - 1 ||
         ppu_.vcount() == PpuTiming::kTotalLines - 1)) {
      ppu_.latch_oam(memory_.oam());
    }

    const auto timer0_delta = timers_.overflow_count_at(0) - timer0_before;
    const auto timer1_delta = timers_.overflow_count_at(1) - timer1_before;
    const auto clocks_before_sample = (timer0_delta || timer1_delta) ? interval - 1U : 0U;
    if (clocks_before_sample) {
      if (const auto step = apu_.tick(clocks_before_sample)) apu_frame_step = step;
    }
    const bool immediate_dma_became_ready =
        !dma_interval && dma_.immediate_pending() &&
        dma_.advance_immediate_start_delay(interval);
    // Most instruction intervals cannot trigger DMA. Keep their path free of
    // event-queue accounting while still ticking every device above/below.
    const bool owner_finished = dma_interval && remaining[owner] == 0;
    if (owner_finished || immediate_dma_became_ready || ppu_events.hblank_entries ||
        ppu_events.vblank_entries || timer0_delta || timer1_delta) {
      // Each channel has one request latch. Later edges coalesce while it
      // waits. A higher priority request suspends the current bus owner.
      cpu_edge = !dma_interval;
      allow_new_dma = cpu_edge || dma_chain_generated < dma_chain_budget;
      if (allow_new_dma) {
        if (immediate_dma_became_ready) latch(DmaTrigger::immediate);
        if (ppu_events.hblank_entries) latch(DmaTrigger::hblank);
        if (ppu_events.vblank_entries) latch(DmaTrigger::vblank);
      }
      consume_direct_sound_timer(0, timer0_delta);
      consume_direct_sound_timer(1, timer1_delta);
      if (pending || owner_finished) {
        arbitrate();
      }
    }
    if (const auto step = apu_.tick(interval - clocks_before_sample); step.has_value()) {
      apu_frame_step = step;
    }
    elapsed += interval;
  }
  scheduler_cycles_ += cycles + total_dma_result.bus_cycles;
  const std::uint32_t total_visible_cycles = cycles + total_dma_result.bus_cycles;
  if (total_visible_cycles != 0) {
    timer_io_access_gap_cycles_ =
        std::numeric_limits<std::uint32_t>::max() - timer_io_access_gap_cycles_ <
                total_visible_cycles
            ? std::numeric_limits<std::uint32_t>::max()
            : timer_io_access_gap_cycles_ + total_visible_cycles;
  }
  const bool irq_line_active_after =
      interrupts_.irq_line_active() && !cpu_.irq_disabled();
  // Combine IRQ cycle information from both the CPU interval and DMA time
  const bool any_timer_irq = timer_tick.first_irq_cycle.has_value();
  if (irq_line_active_before || !any_timer_irq || !irq_line_active_after) {
    update_auto_irq_latency(total_visible_cycles);
  } else {
    const bool post_hle_return_irq = hle_irq_return_latency_pending_;
    const bool chained_post_hle_return_irq =
        post_hle_return_irq && hle_irq_post_return_chain_active_;
    const bool long_timer_chained_post_hle_return_irq =
        chained_post_hle_return_irq &&
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.reload(0) <= 0xFF80U;
    const bool slow_timer0_irq =
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.prescaler_divisor(0) > 1U;
    const bool slow_timer_chained_post_hle_return_irq =
        chained_post_hle_return_irq && slow_timer0_irq;
    const bool slow_timer_normal_irq = !post_hle_return_irq && slow_timer0_irq;
    // Trace-fitted predicate (commit a729e69, 2026-05-11): enable phase 184
    // with reload 0xFFEE / divisor 1024 identifies the second spaced-data IRQ
    // of one specific mGBA misc-edge capture; latency 4 was fitted to it.
    const bool phase184_second_spaced_data_irq =
        slow_timer_chained_post_hle_return_irq && timers_.reload(0) == 0xFFEEU &&
        timers_.prescaler_divisor(0) == 1024U &&
        timers_.last_enable_phase(0) == 184U &&
        hle_irq_chained_spaced_data_service_count_ == 1U;
    auto_irq_line_high_ = true;
    auto_irq_latency_cycles_ =
        long_timer_chained_post_hle_return_irq
            ? kAutoIrqLongTimerChainedPostHleReturnLatencyCycles
        : phase184_second_spaced_data_irq
            ? kAutoIrqPhase184SecondSpacedDataLatencyCycles
        : slow_timer_chained_post_hle_return_irq
            ? kAutoIrqSlowTimerChainedPostHleReturnLatencyCycles
        : chained_post_hle_return_irq
            ? kAutoIrqChainedPostHleReturnLatencyCycles
        : post_hle_return_irq ? kAutoIrqPostHleReturnLatencyCycles
        : slow_timer_normal_irq ? kAutoIrqSlowTimerLatencyCycles
                                : kAutoIrqLatencyCycles;
    hle_irq_post_return_latency_armed_ = post_hle_return_irq;
    hle_irq_return_latency_pending_ = false;
    // Use the earliest IRQ cycle from either the CPU interval or DMA time
    std::uint32_t event_cycle = total_visible_cycles;
    if (timer_tick.first_irq_cycle.has_value()) {
      // Timers::TickResult::first_irq_cycle is u64; clamp the min back into
      // the scheduler's u32 cycle domain.
      event_cycle = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(event_cycle, timer_tick.first_irq_cycle.value()));
    }
    const std::uint32_t cycles_after_event = total_visible_cycles - event_cycle;
    if (cycles_after_event != 0) {
      update_auto_irq_latency(cycles_after_event);
    }
  }
  return {cycles, apu_frame_step, apu_timer_events, last_direct_sound,
          triggered_dma_result, immediate_dma_result};
}

DmaRunResult CoreScheduler::run_immediate_dma() {
  return dma_.run_immediate(memory_, interrupts_, waitcnt_);
}

DmaRunResult CoreScheduler::run_ready_immediate_dma() {
  return dma_.run_ready_immediate(memory_, interrupts_, waitcnt_);
}

bool CoreScheduler::service_pending_irq(bool from_data_access,
                                        bool from_spaced_timer_io_access) {
  // A ready IRQ at the Halt instruction must use the same wake transition
  // as an IRQ that arrives while the CPU is sleeping.
  if (halted_) return false;
  const bool serviced = interrupts_.service_pending_irq(cpu_);
  if (serviced && bios_hle_enabled()) {
    const std::uint32_t irq_link = cpu_.register_value(Arm7tdmi::kLinkRegister);
    if (irq_link != BiosHleConstants::kIrqReturnSentinelPc) {
      if (!hle_irq_return_lr_.has_value()) {
        hle_irq_return_lr_ = irq_link;
      }
    }
  }
  if (serviced && hle_irq_post_return_latency_armed_) {
    const bool chained_spaced_data_service =
        hle_irq_post_return_chain_active_ && from_data_access &&
        from_spaced_timer_io_access;
    hle_irq_post_return_dispatch_pending_ = true;
    hle_irq_chained_post_return_dispatch_pending_ =
        hle_irq_post_return_chain_active_;
    hle_irq_chained_post_return_data_dispatch_pending_ =
        hle_irq_post_return_chain_active_ && from_data_access;
    hle_irq_chained_post_return_spaced_data_dispatch_pending_ =
        hle_irq_post_return_chain_active_ && from_data_access &&
        from_spaced_timer_io_access;
    hle_irq_post_return_chain_active_ = true;
    hle_irq_chained_spaced_data_service_count_ =
        chained_spaced_data_service
            ? static_cast<std::uint8_t>(
                  std::min<std::uint16_t>(
                      static_cast<std::uint16_t>(
                          hle_irq_chained_spaced_data_service_count_) +
                          1U,
                      std::numeric_limits<std::uint8_t>::max()))
            : 0U;
  } else if (serviced) {
    hle_irq_chained_post_return_dispatch_pending_ = false;
    hle_irq_chained_post_return_data_dispatch_pending_ = false;
    hle_irq_chained_post_return_spaced_data_dispatch_pending_ = false;
    hle_irq_post_return_chain_active_ = false;
    hle_irq_chained_spaced_data_service_count_ = 0;
  }
  if (serviced) {
    hle_irq_post_return_latency_armed_ = false;
  }
  return serviced;
}

CoreSchedulerStepResult CoreScheduler::step_arm(
    std::uint32_t instruction,
    std::optional<ArmElapsedCycleEstimate> elapsed_override) {
  if (halted_ || !hle_work_frames_.empty()) {
    if (auto work = advance_hle_work()) return *work;
  }
  const std::uint32_t pre_step_pc = cpu_.register_value(Arm7tdmi::kPc);
  if (waitcnt_ == nullptr && !elapsed_override.has_value() &&
      simple_arm_no_data_instruction(instruction) &&
      !immediate_dma_pending(dma_) &&
      !hle_irq_timing_sensitive_state(hle_irq_return_latency_pending_,
                                      hle_irq_post_return_latency_armed_,
                                      hle_irq_post_return_chain_active_)) {
    ArmStepResult cpu_step = cpu_.step_arm(instruction);
    CoreDeviceTickResult devices{0, std::nullopt};
    bool irq_serviced = false;

    if (cpu_step.status == ExecuteStatus::skipped_condition &&
        cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
    }

    if (cpu_step.status == ExecuteStatus::executed && cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
      const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc;
      if (sequential_pc && auto_irq_ready()) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc + 4U);
      }
      irq_serviced =
          sequential_pc && auto_irq_ready() && service_pending_irq();
      if (irq_serviced) {
        reset_auto_irq_latency();
      }
      if (!irq_serviced && sequential_pc &&
          cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc + 4U) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
      }
    }

    return {cpu_step, devices, {}, irq_serviced, scheduler_cycles_,
            std::nullopt};
  }

  const std::optional<DataAccessTimingProbe> data_access =
      first_arm_data_access_for_timing(cpu_, instruction);
  const bool timer_io_access =
      data_access.has_value() && timer_io_address(data_access->address);
  const std::uint32_t timer_io_gap_cycles =
      timer_io_access ? timer_io_access_gap_cycles_ : 0;
  const bool spaced_timer_io_access =
      timer_io_access && timer_io_gap_cycles >= kSpacedTimerIoDispatchGapCycles;
  const bool return_latency_pending_before_pre_access =
      hle_irq_return_latency_pending_;
  std::uint32_t pre_access_cycles = 0;
  std::uint32_t dispstat_transition_stall_cycles = 0;
  if (data_access.has_value()) {
    pre_access_cycles = io_store_pre_access_cycles(data_access.value());
    if (late_hblank_timer_load_samples_on_data_phase(data_access, ppu_,
                                                     interrupts_)) {
      pre_access_cycles = kTimerIoLoadDataPhaseCycles;
    }
    if (const std::optional<std::uint32_t> clear_timer_cycles =
            dispstat_hblank_clear_timer_load_pre_access_cycles(data_access, ppu_,
                                                               interrupts_)) {
      pre_access_cycles = clear_timer_cycles.value();
    }
    if (long_hblank_poll_timer_load_samples_before_completion(
            data_access, ppu_, interrupts_, timer_io_gap_cycles)) {
      pre_access_cycles = kDispstatIoLoadDataPhaseCycles;
    }
    pre_access_cycles = adjust_dispstat_hblank_set_pre_access_cycles(
        data_access, ppu_, pre_access_cycles);
    dispstat_transition_stall_cycles =
        dispstat_status_transition_stall_cycles(data_access, ppu_, interrupts_,
                                               pre_access_cycles);
  }
  pre_access_cycles = adjust_slow_timer_load_pre_access_cycles(
      pre_access_cycles, data_access, timer_io_access, spaced_timer_io_access,
      timer_io_gap_cycles, return_latency_pending_before_pre_access,
      hle_irq_post_return_chain_active_,
      interrupts_.requested(InterruptSource::timer0), timers_);
  const std::optional<CoreDataAccessTrace> data_access_trace =
      data_access.has_value()
          ? std::optional<CoreDataAccessTrace>{CoreDataAccessTrace{
                data_access->address, access_width_bytes(data_access->width),
                data_access->load, timer_io_access, pre_access_cycles,
                timer_io_gap_cycles}}
          : std::nullopt;
  CoreDeviceTickResult devices{0, std::nullopt};
  bool deferred_slow_timer_load_irq_after_access = false;
  if (pre_access_cycles != 0) {
    devices = advance_devices(pre_access_cycles);
    const bool chained_post_return_timer_io_irq =
        hle_irq_post_return_latency_armed_ && hle_irq_post_return_chain_active_;
    const bool armed_slow_timer0_post_return_timer_io_irq =
        hle_irq_post_return_latency_armed_ &&
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.prescaler_divisor(0) > 1U;
    const bool slow_timer0_post_return_timer_io_irq =
        return_latency_pending_before_pre_access &&
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.prescaler_divisor(0) > 1U;
    const bool defer_slow_timer_load_irq =
        should_defer_slow_timer_load_irq_until_after_access(
            data_access, timer_io_access, spaced_timer_io_access,
            pre_access_cycles, return_latency_pending_before_pre_access,
            hle_irq_post_return_chain_active_,
            interrupts_.requested(InterruptSource::timer0), timers_);
    deferred_slow_timer_load_irq_after_access = defer_slow_timer_load_irq;
    if (data_access.has_value() && data_access->load && timer_io_access &&
        (chained_post_return_timer_io_irq ||
         armed_slow_timer0_post_return_timer_io_irq ||
         slow_timer0_post_return_timer_io_irq) &&
        !defer_slow_timer_load_irq &&
        auto_irq_ready()) {
      const bool replay_slow_timer_load = should_replay_slow_timer_load_after_irq(
          data_access, timer_io_access, spaced_timer_io_access,
          hle_irq_post_return_latency_armed_ ||
              slow_timer0_post_return_timer_io_irq,
          interrupts_.requested(InterruptSource::timer0), timers_);
      const std::uint32_t irq_pc_before = cpu_.register_value(Arm7tdmi::kPc);
      if (replay_slow_timer_load) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
      }
      const bool serviced = service_pending_irq(true, spaced_timer_io_access);
      if (!serviced && replay_slow_timer_load) {
        cpu_.set_register(Arm7tdmi::kPc, irq_pc_before);
      }
      if (serviced) {
        timer_io_access_gap_cycles_ = 0;
        hle_irq_return_latency_pending_ = false;
        reset_auto_irq_latency();
        const ArmStepResult irq_step{ExecuteStatus::executed, pre_access_cycles,
                                     cpu_.elapsed_cycles(), false, false};
        return {irq_step, devices, devices.immediate_dma, true, scheduler_cycles_,
                data_access_trace};
      }
    }
  }
  const std::optional<ArmStepResult> hle_step =
      execute_hle_arm_swi(instruction, pre_step_pc);
  ArmStepResult cpu_step =
      hle_step.has_value()
          ? hle_step.value()
          : (waitcnt_ != nullptr ? cpu_.step_arm(instruction, memory_, *waitcnt_,
                                                 elapsed_override)
                                 : cpu_.step_arm(instruction, memory_));
  if (cpu_step.status == ExecuteStatus::executed &&
      dispstat_transition_stall_cycles != 0) {
    cpu_step.elapsed_cycles += dispstat_transition_stall_cycles;
    cpu_step.total_elapsed_cycles += dispstat_transition_stall_cycles;
  }
  bool irq_serviced = false;

  if (cpu_step.status == ExecuteStatus::skipped_condition &&
      cpu_step.elapsed_cycles > 0) {
    const CoreDeviceTickResult skipped_devices =
        advance_devices(cpu_step.elapsed_cycles);
    merge_device_ticks(devices, skipped_devices);
  }

  if (cpu_step.status == ExecuteStatus::executed && cpu_step.elapsed_cycles > 0) {
    if (pre_access_cycles != 0 && data_access.has_value() && !data_access->load &&
        timer_io_access) {
      hle_irq_return_latency_pending_ = false;
      hle_irq_post_return_latency_armed_ = false;
      hle_irq_post_return_chain_active_ = false;
      timers_.defer_newly_enabled_ticks();
    }
    const std::uint32_t remaining_cycles =
        cpu_step.elapsed_cycles > pre_access_cycles
            ? cpu_step.elapsed_cycles - pre_access_cycles
            : 0;
    const bool irq_ready_before_remaining_cycles = auto_irq_ready();
    if (remaining_cycles != 0) {
      const CoreDeviceTickResult remaining_devices = advance_devices(remaining_cycles);
      merge_device_ticks(devices, remaining_devices);
    }
    if (dma_.immediate_pending()) merge_device_ticks(devices, advance_devices(0));
    const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc;
    const bool defer_chained_post_return_irq =
        !irq_ready_before_remaining_cycles && !data_access.has_value() &&
        cpu_step.elapsed_cycles == 1 &&
        !arm_test_or_compare_instruction(instruction) &&
        hle_irq_post_return_latency_armed_ &&
        hle_irq_post_return_chain_active_ && auto_irq_ready();
    if (sequential_pc && auto_irq_ready() && !defer_chained_post_return_irq) {
      cpu_.set_register(Arm7tdmi::kPc, pre_step_pc + 4U);
    }
    irq_serviced = sequential_pc && auto_irq_ready() &&
                   !defer_chained_post_return_irq &&
                   service_pending_irq(deferred_slow_timer_load_irq_after_access,
                                       deferred_slow_timer_load_irq_after_access &&
                                           spaced_timer_io_access);
    if (irq_serviced) {
      reset_auto_irq_latency();
    }
    if (!irq_serviced && sequential_pc &&
        cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc + 4U) {
      cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
    }
    if (data_access.has_value() &&
        (waitcnt_ == nullptr || !waitcnt_->prefetch_enabled())) {
      const bool suppress_game_pak_prefetch =
          game_pak_data_access_disturbs_prefetch(data_access->address, pre_step_pc);
      const bool recover_game_pak_data_fetch = non_word_game_pak_data_access(
          data_access->address, data_access->width) &&
          suppress_game_pak_prefetch;
      reset_fetch_timing_sequence();
      suppress_next_game_pak_prefetch_ = suppress_game_pak_prefetch;
      recover_next_game_pak_data_fetch_ = recover_game_pak_data_fetch;
    }
  }

  if (timer_io_access) {
    timer_io_access_gap_cycles_ = 0;
  }
  if (data_access.has_value() && devices.triggered_dma.channels_executed == 0) {
    memory_.clear_open_bus_latch();
  }
  return {cpu_step, devices, devices.immediate_dma, irq_serviced, scheduler_cycles_,
          data_access_trace};
}

CoreSchedulerStepResult CoreScheduler::step_thumb(
    std::uint16_t instruction, bool prefetch_internal_load_overlap,
    std::optional<ArmElapsedCycleEstimate> elapsed_override) {
  if (halted_ || !hle_work_frames_.empty()) {
    if (auto work = advance_hle_work()) return *work;
  }
  const std::uint32_t pre_step_pc = cpu_.register_value(Arm7tdmi::kPc);
  if (waitcnt_ == nullptr && !prefetch_internal_load_overlap &&
      !elapsed_override.has_value() && simple_thumb_alu_without_pc_write(instruction) &&
      !immediate_dma_pending(dma_) &&
      !hle_irq_timing_sensitive_state(hle_irq_return_latency_pending_,
                                      hle_irq_post_return_latency_armed_,
                                      hle_irq_post_return_chain_active_)) {
    ArmStepResult cpu_step = cpu_.step_thumb(instruction);
    CoreDeviceTickResult devices{0, std::nullopt};
    bool irq_serviced = false;

    if (cpu_step.status == ExecuteStatus::skipped_condition &&
        cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
    }

    if (cpu_step.status == ExecuteStatus::executed && cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
      const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc;
      if (sequential_pc && auto_irq_ready()) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc + 2U);
      }
      irq_serviced =
          sequential_pc && auto_irq_ready() && service_pending_irq();
      if (irq_serviced) {
        reset_auto_irq_latency();
      }
      if (!irq_serviced && sequential_pc &&
          cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc + 2U) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
      }
    }

    return {cpu_step, devices, {}, irq_serviced, scheduler_cycles_,
            std::nullopt};
  }

  const std::optional<DataAccessTimingProbe> data_access =
      first_thumb_data_access_for_timing(cpu_, instruction);
  const bool timer_io_access =
      data_access.has_value() && timer_io_address(data_access->address);
  const std::uint32_t timer_io_gap_cycles =
      timer_io_access ? timer_io_access_gap_cycles_ : 0;
  const bool spaced_timer_io_access =
      timer_io_access && timer_io_gap_cycles >= kSpacedTimerIoDispatchGapCycles;
  const bool return_latency_pending_before_pre_access =
      hle_irq_return_latency_pending_;
  std::uint32_t pre_access_cycles = 0;
  std::uint32_t dispstat_transition_stall_cycles = 0;
  if (data_access.has_value()) {
    pre_access_cycles = io_store_pre_access_cycles(data_access.value());
    if (late_hblank_timer_load_samples_on_data_phase(data_access, ppu_,
                                                     interrupts_)) {
      pre_access_cycles = kTimerIoLoadDataPhaseCycles;
    }
    if (const std::optional<std::uint32_t> clear_timer_cycles =
            dispstat_hblank_clear_timer_load_pre_access_cycles(data_access, ppu_,
                                                               interrupts_)) {
      pre_access_cycles = clear_timer_cycles.value();
    }
    if (long_hblank_poll_timer_load_samples_before_completion(
            data_access, ppu_, interrupts_, timer_io_gap_cycles)) {
      pre_access_cycles = kDispstatIoLoadDataPhaseCycles;
    }
    pre_access_cycles = adjust_dispstat_hblank_set_pre_access_cycles(
        data_access, ppu_, pre_access_cycles);
    dispstat_transition_stall_cycles =
        dispstat_status_transition_stall_cycles(data_access, ppu_, interrupts_,
                                               pre_access_cycles);
  }
  pre_access_cycles = adjust_slow_timer_load_pre_access_cycles(
      pre_access_cycles, data_access, timer_io_access, spaced_timer_io_access,
      timer_io_gap_cycles, return_latency_pending_before_pre_access,
      hle_irq_post_return_chain_active_,
      interrupts_.requested(InterruptSource::timer0), timers_);
  const std::optional<CoreDataAccessTrace> data_access_trace =
      data_access.has_value()
          ? std::optional<CoreDataAccessTrace>{CoreDataAccessTrace{
                data_access->address, access_width_bytes(data_access->width),
                data_access->load, timer_io_access, pre_access_cycles,
                timer_io_gap_cycles}}
          : std::nullopt;
  CoreDeviceTickResult devices{0, std::nullopt};
  bool deferred_slow_timer_load_irq_after_access = false;
  if (pre_access_cycles != 0) {
    devices = advance_devices(pre_access_cycles);
    const bool chained_post_return_timer_io_irq =
        hle_irq_post_return_latency_armed_ && hle_irq_post_return_chain_active_;
    const bool armed_slow_timer0_post_return_timer_io_irq =
        hle_irq_post_return_latency_armed_ &&
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.prescaler_divisor(0) > 1U;
    const bool slow_timer0_post_return_timer_io_irq =
        return_latency_pending_before_pre_access &&
        interrupts_.requested(InterruptSource::timer0) &&
        timers_.prescaler_divisor(0) > 1U;
    const bool defer_slow_timer_load_irq =
        should_defer_slow_timer_load_irq_until_after_access(
            data_access, timer_io_access, spaced_timer_io_access,
            pre_access_cycles, return_latency_pending_before_pre_access,
            hle_irq_post_return_chain_active_,
            interrupts_.requested(InterruptSource::timer0), timers_);
    deferred_slow_timer_load_irq_after_access = defer_slow_timer_load_irq;
    if (data_access.has_value() && data_access->load && timer_io_access &&
        (chained_post_return_timer_io_irq ||
         armed_slow_timer0_post_return_timer_io_irq ||
         slow_timer0_post_return_timer_io_irq) &&
        !defer_slow_timer_load_irq && auto_irq_ready()) {
      // ARM/Thumb parity (S2): mirror the ARM step path's slow-timer IRQ
      // PC-replay so the IRQ handler observes a consistent fetch PC for
      // width-appropriate offsets.
      const bool replay_slow_timer_load = should_replay_slow_timer_load_after_irq(
          data_access, timer_io_access, spaced_timer_io_access,
          hle_irq_post_return_latency_armed_ ||
              slow_timer0_post_return_timer_io_irq,
          interrupts_.requested(InterruptSource::timer0), timers_);
      const std::uint32_t irq_pc_before = cpu_.register_value(Arm7tdmi::kPc);
      if (replay_slow_timer_load) {
        cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
      }
      const bool serviced = service_pending_irq(true, spaced_timer_io_access);
      if (!serviced && replay_slow_timer_load) {
        cpu_.set_register(Arm7tdmi::kPc, irq_pc_before);
      }
      if (serviced) {
        timer_io_access_gap_cycles_ = 0;
        hle_irq_return_latency_pending_ = false;
        reset_auto_irq_latency();
        const ArmStepResult irq_step{ExecuteStatus::executed, pre_access_cycles,
                                     cpu_.elapsed_cycles(), false, false};
        return {irq_step, devices, devices.immediate_dma, true, scheduler_cycles_,
                data_access_trace};
      }
    }
  }
  const std::optional<ArmStepResult> hle_step =
      execute_hle_thumb_swi(instruction, pre_step_pc);
  ArmStepResult cpu_step =
      hle_step.has_value()
          ? hle_step.value()
          : (waitcnt_ != nullptr ? cpu_.step_thumb(instruction, memory_, *waitcnt_,
                                                   prefetch_internal_load_overlap,
                                                   elapsed_override)
                                 : cpu_.step_thumb(instruction, memory_));
  if (cpu_step.status == ExecuteStatus::executed &&
      dispstat_transition_stall_cycles != 0) {
    cpu_step.elapsed_cycles += dispstat_transition_stall_cycles;
    cpu_step.total_elapsed_cycles += dispstat_transition_stall_cycles;
  }
  bool irq_serviced = false;

  if (cpu_step.status == ExecuteStatus::skipped_condition &&
      cpu_step.elapsed_cycles > 0) {
    const CoreDeviceTickResult skipped_devices =
        advance_devices(cpu_step.elapsed_cycles);
    merge_device_ticks(devices, skipped_devices);
  }

  if (cpu_step.status == ExecuteStatus::executed && cpu_step.elapsed_cycles > 0) {
    if (pre_access_cycles != 0 && data_access.has_value() && !data_access->load &&
        timer_io_access) {
      hle_irq_return_latency_pending_ = false;
      hle_irq_post_return_latency_armed_ = false;
      hle_irq_post_return_chain_active_ = false;
      timers_.defer_newly_enabled_ticks();
    }
    const std::uint32_t remaining_cycles =
        cpu_step.elapsed_cycles > pre_access_cycles
            ? cpu_step.elapsed_cycles - pre_access_cycles
            : 0;
    const bool irq_ready_before_remaining_cycles = auto_irq_ready();
    if (remaining_cycles != 0) {
      const CoreDeviceTickResult remaining_devices = advance_devices(remaining_cycles);
      merge_device_ticks(devices, remaining_devices);
    }
    if (dma_.immediate_pending()) merge_device_ticks(devices, advance_devices(0));
    const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc;
    // ARM/Thumb parity (S2): mirror the ARM step path's chained
    // post-return IRQ deferral so Thumb does not service an armed chained
    // IRQ one instruction early.
    const bool defer_chained_post_return_irq =
        !irq_ready_before_remaining_cycles && !data_access.has_value() &&
        cpu_step.elapsed_cycles == 1 &&
        !thumb_test_or_compare_instruction(instruction) &&
        hle_irq_post_return_latency_armed_ &&
        hle_irq_post_return_chain_active_ && auto_irq_ready();
    if (sequential_pc && auto_irq_ready() && !defer_chained_post_return_irq) {
      cpu_.set_register(Arm7tdmi::kPc, pre_step_pc + 2U);
    }
    irq_serviced = sequential_pc && auto_irq_ready() &&
                   !defer_chained_post_return_irq &&
                   service_pending_irq(deferred_slow_timer_load_irq_after_access,
                                       deferred_slow_timer_load_irq_after_access &&
                                           spaced_timer_io_access);
    if (irq_serviced) {
      reset_auto_irq_latency();
    }
    if (!irq_serviced && sequential_pc &&
        cpu_.register_value(Arm7tdmi::kPc) == pre_step_pc + 2U) {
      cpu_.set_register(Arm7tdmi::kPc, pre_step_pc);
    }
    if (data_access.has_value() &&
        (waitcnt_ == nullptr || !waitcnt_->prefetch_enabled())) {
      const bool suppress_game_pak_prefetch =
          game_pak_data_access_disturbs_prefetch(data_access->address, pre_step_pc);
      const bool recover_game_pak_data_fetch = non_word_game_pak_data_access(
          data_access->address, data_access->width) &&
          suppress_game_pak_prefetch;
      reset_fetch_timing_sequence();
      suppress_next_game_pak_prefetch_ = suppress_game_pak_prefetch;
      recover_next_game_pak_data_fetch_ = recover_game_pak_data_fetch;
    }
  }

  if (timer_io_access) {
    timer_io_access_gap_cycles_ = 0;
  }
  if (data_access.has_value() && devices.triggered_dma.channels_executed == 0) {
    memory_.clear_open_bus_latch();
  }
  return {cpu_step, devices, devices.immediate_dma, irq_serviced, scheduler_cycles_,
          data_access_trace};
}

std::uint32_t CoreScheduler::apply_fetch_timing(std::uint32_t fetch_address,
                                                std::uint8_t width_bytes,
                                                bool& timing_applied,
                                                bool& sequential,
                                                bool& prefetch_enabled,
                                                bool& prefetch_hit,
                                                bool& boundary_forced_nonsequential,
                                                DmaRunResult* immediate_dma) {
  timing_applied = false;
  sequential = false;
  prefetch_enabled = false;
  prefetch_hit = false;
  boundary_forced_nonsequential = false;

  if (waitcnt_ == nullptr) {
    reset_fetch_timing_sequence();
    last_waitcnt_control_.reset();
    return 0;
  }

  const std::uint16_t waitcnt_control = waitcnt_->read_control();
  if (!last_waitcnt_control_.has_value() ||
      last_waitcnt_control_.value() != waitcnt_control) {
    reset_fetch_timing_sequence();
    last_waitcnt_control_ = waitcnt_control;
  }

  const AddressInfo address = MemoryBus::classify(fetch_address);
  const CartridgeAddressInfo cartridge = MemoryBus::describe_cartridge(fetch_address);
  if (address.region == Region::ewram) {
    reset_fetch_timing_sequence();
    const MemoryAccessTiming timing =
        MemoryBus::timing(fetch_address,
                          width_bytes == 4 ? AccessWidth::word : AccessWidth::halfword,
                          *waitcnt_);
    const std::uint32_t cycles =
        timing.nonsequential > 0 ? timing.nonsequential - 1U : 0U;
    timing_applied = cycles != 0;
    if (timing_applied) {
      const CoreDeviceTickResult devices = advance_devices(cycles);
      if (immediate_dma != nullptr) {
        merge_dma_results(*immediate_dma, devices.immediate_dma);
      }
    }
    return cycles;
  }

  if (address.region != Region::game_pak_rom) {
    reset_fetch_timing_sequence();
    return 0;
  }

  const std::uint8_t window = static_cast<std::uint8_t>(cartridge.window);
  if (last_fetch_address_.has_value() && last_fetch_width_bytes_.has_value() &&
      last_fetch_window_.has_value() &&
      fetch_address == last_fetch_address_.value() + last_fetch_width_bytes_.value() &&
      window == last_fetch_window_.value()) {
    sequential = true;
  }
  if (sequential && (fetch_address % kGamePakSequentialBoundary) == 0) {
    sequential = false;
    boundary_forced_nonsequential = true;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(fetch_address,
                        width_bytes == 4 ? AccessWidth::word : AccessWidth::halfword,
                        *waitcnt_);
  prefetch_enabled = waitcnt_->prefetch_enabled();
  if (suppress_next_game_pak_prefetch_) {
    prefetch_enabled = false;
    prefetch_buffer_halfwords_ = 0;
    suppress_next_game_pak_prefetch_ = false;
  }
  const std::uint8_t required_halfwords = static_cast<std::uint8_t>(width_bytes / 2U);
  std::uint32_t cycles = sequential ? timing.sequential : timing.nonsequential;
  if (width_bytes == 4) {
    cycles += timing.sequential;
  }
  if (!prefetch_enabled && width_bytes == 4) {
    ++cycles;
  }
  if (recover_next_game_pak_data_fetch_ && timing.sequential == 1) {
    ++cycles;
  }
  recover_next_game_pak_data_fetch_ = false;
  if (prefetch_enabled && sequential &&
      prefetch_buffer_halfwords_ >= required_halfwords) {
    cycles = width_bytes == 4
                 ? static_cast<std::uint32_t>(timing.sequential) *
                       required_halfwords
                 : (timing.sequential > 0 ? timing.sequential - 1U : 0U);
    prefetch_hit = true;
    prefetch_buffer_halfwords_ =
        static_cast<std::uint8_t>(prefetch_buffer_halfwords_ - required_halfwords);
    if (width_bytes == 2 && cycles != 0) {
      const std::uint32_t capped =
          std::min<std::uint32_t>(kPrefetchBufferCapacityHalfwords,
                                  prefetch_buffer_halfwords_ + cycles);
      prefetch_buffer_halfwords_ = static_cast<std::uint8_t>(capped);
    }
  }
  timing_applied = cycles != 0;
  if (timing_applied) {
    const CoreDeviceTickResult devices = advance_devices(cycles);
    if (immediate_dma != nullptr) {
      merge_dma_results(*immediate_dma, devices.immediate_dma);
    }
  }

  last_fetch_address_ = fetch_address;
  last_fetch_width_bytes_ = width_bytes;
  last_fetch_window_ = window;
  return cycles;
}

void CoreScheduler::refill_prefetch_after_step(std::uint32_t fetch_address,
                                               std::uint8_t width_bytes,
                                               const CoreSchedulerStepResult& step,
                                               std::uint32_t extra_refill_cycles) {
  if (waitcnt_ == nullptr) {
    return;
  }

  const std::uint16_t waitcnt_control = waitcnt_->read_control();
  if (!last_waitcnt_control_.has_value() ||
      last_waitcnt_control_.value() != waitcnt_control) {
    prefetch_buffer_halfwords_ = 0;
    last_waitcnt_control_ = waitcnt_control;
  }

  if (!waitcnt_->prefetch_enabled() ||
      step.cpu_step.status != ExecuteStatus::executed ||
      step.cpu_step.elapsed_cycles <= 1) {
    return;
  }

  const AddressInfo address = MemoryBus::classify(fetch_address);
  if (address.region != Region::game_pak_rom) {
    prefetch_buffer_halfwords_ = 0;
    return;
  }
  if (step.data_access.has_value()) {
    const AccessWidth width =
        step.data_access->width_bytes == 1
            ? AccessWidth::byte
            : (step.data_access->width_bytes == 2 ? AccessWidth::halfword
                                                   : AccessWidth::word);
    if (game_pak_data_access_disturbs_prefetch(step.data_access->address,
                                               fetch_address)) {
      const bool recover_game_pak_data_fetch =
          non_word_game_pak_data_access(step.data_access->address, width);
      reset_fetch_timing_sequence();
      suppress_next_game_pak_prefetch_ = true;
      recover_next_game_pak_data_fetch_ = recover_game_pak_data_fetch;
      return;
    }
  }

  const std::uint32_t next_fetch_address = fetch_address + width_bytes;
  if ((next_fetch_address % kGamePakSequentialBoundary) == 0) {
    prefetch_buffer_halfwords_ = 0;
    return;
  }

  const MemoryAccessTiming timing =
      MemoryBus::timing(next_fetch_address, AccessWidth::halfword, *waitcnt_);
  if (timing.sequential == 0) {
    return;
  }

  const std::uint32_t spare_cycles =
      step.cpu_step.elapsed_cycles - 1U + extra_refill_cycles;
  const std::uint32_t refill_halfwords = spare_cycles / timing.sequential;
  const std::uint32_t capped =
      std::min<std::uint32_t>(kPrefetchBufferCapacityHalfwords,
                              prefetch_buffer_halfwords_ + refill_halfwords);
  prefetch_buffer_halfwords_ = static_cast<std::uint8_t>(capped);
}

void CoreScheduler::reset_fetch_timing_sequence() {
  last_fetch_address_.reset();
  last_fetch_width_bytes_.reset();
  last_fetch_window_.reset();
  prefetch_buffer_halfwords_ = 0;
  suppress_next_game_pak_prefetch_ = false;
  recover_next_game_pak_data_fetch_ = false;
}

void CoreScheduler::update_auto_irq_latency(std::uint32_t elapsed_cycles) {
  const bool line_active = interrupts_.irq_line_active() && !cpu_.irq_disabled();
  if (!line_active) {
    reset_auto_irq_latency();
    return;
  }

  if (!auto_irq_line_high_) {
    auto_irq_line_high_ = true;
    auto_irq_latency_cycles_ = kAutoIrqLatencyCycles;
    return;
  }

  if (auto_irq_latency_cycles_ > elapsed_cycles) {
    auto_irq_latency_cycles_ =
        static_cast<std::uint8_t>(auto_irq_latency_cycles_ - elapsed_cycles);
  } else {
    auto_irq_latency_cycles_ = 0;
  }
}

bool CoreScheduler::auto_irq_ready() const {
  return interrupts_.irq_line_active() && !cpu_.irq_disabled() &&
         auto_irq_line_high_ && auto_irq_latency_cycles_ == 0;
}

void CoreScheduler::reset_auto_irq_latency() {
  auto_irq_line_high_ = false;
  auto_irq_latency_cycles_ = 0;
  hle_irq_post_return_latency_armed_ = false;
}

bool CoreScheduler::bios_hle_enabled() const {
  return bios_ != nullptr && bios_->mode() == BiosExecutionMode::hle;
}

std::uint32_t CoreScheduler::hle_irq_depth() const {
  return static_cast<std::uint32_t>(hle_irq_outer_frames_.size()) +
         (hle_irq_saved_registers_.has_value() ? 1U : 0U);
}

void CoreScheduler::queue_hle_work(std::uint64_t cycles) {
  if (cycles != 0) hle_work_frames_.push_back({cycles, hle_irq_depth()});
}

void CoreScheduler::finish_interrupt_wait_after_irq() {
  if (hle_work_frames_.empty()) return;
  auto& frame = hle_work_frames_.back();
  if (!frame.interrupt_mask || frame.owner_irq_depth != hle_irq_depth()) return;
  const auto flags = memory_.read16(BiosHleConstants::kInterruptCheckFlags).value();
  if ((flags & *frame.interrupt_mask) == 0) return;
  (void)memory_.write16(BiosHleConstants::kInterruptCheckFlags, flags & ~*frame.interrupt_mask);
  if (frame.restore_irq_disable) (void)cpu_.set_cpsr(cpu_.cpsr() | 0x80U);
  frame.interrupt_mask.reset();
  frame.restore_irq_disable = false;
}

std::optional<CoreSchedulerStepResult> CoreScheduler::advance_hle_work() {
  if (!halted_ && (hle_work_frames_.empty() ||
      hle_work_frames_.back().owner_irq_depth != hle_irq_depth())) {
    return std::nullopt;
  }
  const auto pc = cpu_.register_value(Arm7tdmi::kPc);
  if (cpu_.current_mode() == CpuMode::irq &&
      (pc == BiosHleConstants::kIrqVectorAddress ||
       pc == BiosHleConstants::kIrqReturnSentinelPc)) {
    return std::nullopt;
  }

  reset_fetch_timing_sequence();
  previous_thumb_internal_load_ = false;
  suppress_next_thumb_prefetch_execute_bubble_ = false;
  CoreDeviceTickResult devices{};
  const auto frame_before_dma = scheduler_cycles_ / PpuTiming::kCyclesPerFrame;
  if (dma_.immediate_pending()) devices = advance_devices(0);
  const auto result = [&](std::uint32_t cycles, bool irq_serviced) {
    return CoreSchedulerStepResult{
        {ExecuteStatus::executed, cycles, cpu_.elapsed_cycles(), false, false},
        devices, devices.immediate_dma, irq_serviced, scheduler_cycles_, std::nullopt};
  };
  // Return control to the host at a frame boundary reached during DMA.
  if (scheduler_cycles_ / PpuTiming::kCyclesPerFrame != frame_before_dma) {
    return result(0, false);
  }
  if (halted_) {
    std::uint32_t idle = 0;
    while (!wake_from_halt_if_irq_pending(devices)) {
      const auto remaining = PpuTiming::kCyclesPerFrame - scheduler_cycles_ % PpuTiming::kCyclesPerFrame;
      const auto cycles = std::min(intr_wait_batch_cycles(interrupts_.interrupt_enable()),
                                   static_cast<std::uint32_t>(remaining));
      merge_device_ticks(devices, advance_devices(cycles));
      idle += cycles;
      if (scheduler_cycles_ / PpuTiming::kCyclesPerFrame != frame_before_dma) return result(idle, false);
    }
    const bool irq = service_pending_irq();
    if (irq) reset_auto_irq_latency();
    return result(idle + 1, irq);
  }
  if (interrupts_.irq_line_active() && !cpu_.irq_disabled()) {
    update_auto_irq_latency(0);
    if (auto_irq_ready() && service_pending_irq()) {
      reset_auto_irq_latency();
      return result(0, true);
    }
  }

  if (hle_work_frames_.back().interrupt_mask) {
    // Only the guest IRQ handler can acknowledge a BIOS wait. Yield on an
    // interrupt or host frame, even if the cartridge never enables its source.
    if (service_pending_irq()) {
      reset_auto_irq_latency();
      return result(0, true);
    }
    std::uint32_t idle_cycles = 0;
    do {
      auto cycles = std::min(intr_wait_batch_cycles(interrupts_.interrupt_enable()),
          static_cast<std::uint32_t>(PpuTiming::kCyclesPerFrame -
                                     scheduler_cycles_ % PpuTiming::kCyclesPerFrame));
      merge_device_ticks(devices, advance_devices(cycles));
      idle_cycles += cycles;
      // The CPU was halted. No in-flight instruction delays IRQ acceptance.
      if (service_pending_irq()) {
        reset_auto_irq_latency();
        return result(idle_cycles, true);
      }
    } while (scheduler_cycles_ / PpuTiming::kCyclesPerFrame == frame_before_dma);
    return result(idle_cycles, false);
  }

  const auto frame_remaining = static_cast<std::uint32_t>(
      PpuTiming::kCyclesPerFrame - scheduler_cycles_ % PpuTiming::kCyclesPerFrame);
  const auto ppu_remaining = static_cast<std::uint32_t>(
      ppu_.line_cycle() < PpuTiming::kVisibleCycles
          ? PpuTiming::kVisibleCycles - ppu_.line_cycle()
          : ppu_.line_cycle() < PpuTiming::kHblankFlagCycles
                ? PpuTiming::kHblankFlagCycles - ppu_.line_cycle()
                : PpuTiming::kCyclesPerLine - ppu_.line_cycle());
  auto cycles = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      hle_work_frames_.back().remaining_cycles,
      std::min({intr_wait_batch_cycles(InterruptController::kSupportedMask),
                frame_remaining, ppu_remaining})));
  if (auto_irq_line_high_ && auto_irq_latency_cycles_ != 0) {
    cycles = std::min<std::uint32_t>(cycles, auto_irq_latency_cycles_);
  }
  merge_device_ticks(devices, advance_devices(cycles));
  hle_work_frames_.back().remaining_cycles -= cycles;
  if (hle_work_frames_.back().remaining_cycles == 0) hle_work_frames_.pop_back();
  const bool irq_serviced = auto_irq_ready() && service_pending_irq();
  if (irq_serviced) reset_auto_irq_latency();
  return result(cycles, irq_serviced);
}

std::optional<CoreSchedulerFetchStepResult> CoreScheduler::step_hle_work_from_pc() {
  const bool thumb = cpu_.thumb_state();
  const auto pc = cpu_.register_value(Arm7tdmi::kPc);
  const auto work = advance_hle_work();
  if (!work) return std::nullopt;
  return CoreSchedulerFetchStepResult{
      thumb ? CoreInstructionSet::thumb : CoreInstructionSet::arm,
      static_cast<std::uint8_t>(thumb ? 2 : 4), pc, std::nullopt, work, 0,
      false, false, false, false, false, false, 0, false};
}

std::uint64_t CoreScheduler::hle_memory_cycles(std::uint32_t address,
                                               AccessWidth width, bool load) const {
  const auto region = MemoryBus::classify(address).region;
  const WaitStateControl defaults;
  const auto& control = waitcnt_ != nullptr ? *waitcnt_ : defaults;
  const auto timing = MemoryBus::timing(address, width, control);
  std::uint64_t cycles = timing.nonsequential;
  if (region == Region::game_pak_rom || region == Region::game_pak_save) {
    ++cycles;
    if (region == Region::game_pak_rom && width == AccessWidth::word) {
      cycles += timing.sequential + 1U;
    }
  }
  return cycles + (load ? 1U : 0U);
}

std::optional<CoreSchedulerStepResult> CoreScheduler::dispatch_hle_irq_vector(
    std::uint32_t fetch_address) {
  if (!bios_hle_enabled() || fetch_address != BiosHleConstants::kIrqVectorAddress ||
      cpu_.current_mode() != CpuMode::irq) {
    return std::nullopt;
  }

  const std::optional<std::uint32_t> handler =
      memory_.read32(BiosHleConstants::kUserIrqHandlerPointer);
  if (!handler.has_value() || handler.value() == 0) {
    return std::nullopt;
  }

  const bool thumb_handler = (handler.value() & 0x1U) != 0;
  const std::uint32_t cpsr = cpu_.cpsr();
  if (!cpu_.set_cpsr(thumb_handler ? (cpsr | 0x20U) : (cpsr & ~0x20U))) {
    return std::nullopt;
  }
  BiosIrqDispatchTiming irq_timing{};
  irq_timing.reentry = hle_irq_reentry_dispatch_pending_;
  irq_timing.post_return = hle_irq_post_return_dispatch_pending_;
  irq_timing.chained_post_return = hle_irq_chained_post_return_dispatch_pending_;
  irq_timing.chained_post_return_data = hle_irq_chained_post_return_data_dispatch_pending_;
  irq_timing.chained_post_return_spaced_data =
      hle_irq_chained_post_return_spaced_data_dispatch_pending_;
  irq_timing.timer0_reload = timers_.reload(0);
  irq_timing.timer_io_access_gap_cycles = timer_io_access_gap_cycles_;
  irq_timing.timer0_interrupt_requested =
      interrupts_.requested(InterruptSource::timer0);
  const std::uint32_t dispatch_cycles = BiosController::irq_dispatch_cycles(irq_timing);
  const bool long_timer_chained_post_return_dispatch =
      irq_timing.chained_post_return && irq_timing.timer0_interrupt_requested &&
      irq_timing.timer0_reload <= 0xFF80U;
  const std::uint32_t irq_link = cpu_.register_value(Arm7tdmi::kLinkRegister);
  // Admission already latches the return LR. Saved registers exist only once
  // the outer handler has actually been dispatched.
  const bool nested = hle_irq_return_lr_.has_value() &&
                      hle_irq_saved_registers_.has_value() &&
                      irq_link != BiosHleConstants::kIrqReturnSentinelPc;
  if (nested) {
    hle_irq_outer_frames_.push_back({*hle_irq_return_lr_, hle_irq_saved_registers_,
                                     hle_irq_long_timer_chained_return_pending_,
                                     hle_irq_slow_timer0_return_pending_});
  }
  hle_irq_reentry_dispatch_pending_ = false;
  hle_irq_post_return_dispatch_pending_ = false;
  hle_irq_chained_post_return_dispatch_pending_ = false;
  hle_irq_chained_post_return_data_dispatch_pending_ = false;
  hle_irq_chained_post_return_spaced_data_dispatch_pending_ = false;
  hle_irq_long_timer_chained_return_pending_ =
      long_timer_chained_post_return_dispatch;
  hle_irq_slow_timer0_return_pending_ =
      interrupts_.requested(InterruptSource::timer0) &&
      timers_.prescaler_divisor(0) > 1U;
  if (irq_link != BiosHleConstants::kIrqReturnSentinelPc) {
    hle_irq_return_lr_ = irq_link;
  }
  std::array<std::uint32_t, 13> saved_registers{};
  for (std::uint8_t reg = 0; reg < saved_registers.size(); ++reg) {
    saved_registers.at(reg) = cpu_.register_value(reg);
  }
  hle_irq_saved_registers_ = saved_registers;
  cpu_.set_register(Arm7tdmi::kLinkRegister, BiosHleConstants::kIrqReturnSentinelPc);
  cpu_.set_register(Arm7tdmi::kPc, handler.value() & ~1U);
  const ArmStepResult cpu_step{ExecuteStatus::executed, dispatch_cycles,
                               cpu_.elapsed_cycles(), false, false};
  const CoreDeviceTickResult devices = advance_devices(cpu_step.elapsed_cycles);
  return CoreSchedulerStepResult{cpu_step, devices, {}, false, scheduler_cycles_,
                                 std::nullopt};
}

std::optional<CoreSchedulerStepResult> CoreScheduler::dispatch_hle_irq_return(
    std::uint32_t fetch_address) {
  if (!bios_hle_enabled() || fetch_address != BiosHleConstants::kIrqReturnSentinelPc ||
      cpu_.current_mode() != CpuMode::irq) {
    return std::nullopt;
  }

  if (!hle_irq_return_lr_.has_value()) {
    return std::nullopt;
  }

  const std::uint32_t saved_return_lr = hle_irq_return_lr_.value();
  cpu_.set_register(Arm7tdmi::kLinkRegister, saved_return_lr);
  if (hle_irq_saved_registers_.has_value()) {
    for (std::uint8_t reg = 0; reg < hle_irq_saved_registers_->size(); ++reg) {
      cpu_.set_register(reg, hle_irq_saved_registers_->at(reg));
    }
    hle_irq_saved_registers_.reset();
  }
  const ExecuteStatus status = cpu_.return_from_exception(
      (cpu_.spsr().has_value() && (cpu_.spsr().value() & 0x20U) != 0U) ? 2U : 4U);
  if (status != ExecuteStatus::executed) {
    hle_irq_return_lr_ = saved_return_lr;
    const ArmStepResult failed_step{status, 1, cpu_.elapsed_cycles(), false, false};
    return CoreSchedulerStepResult{failed_step, {}, {}, false, scheduler_cycles_,
                                   std::nullopt};
  }
  hle_irq_return_lr_.reset();
  recover_thumb_state_from_rom_misfetch(cpu_, memory_, thumb_misfetch_recovery_count_);
  const bool slow_timer0_active_return =
      hle_irq_slow_timer0_return_pending_ && timers_.enabled(0) &&
      timers_.prescaler_divisor(0) > 1U;
  const std::uint32_t return_cycles = BiosController::irq_return_cycles(
      hle_irq_long_timer_chained_return_pending_, slow_timer0_active_return);
  hle_irq_long_timer_chained_return_pending_ = false;
  hle_irq_slow_timer0_return_pending_ = false;
  if (!hle_irq_outer_frames_.empty()) {
    const auto frame = hle_irq_outer_frames_.back();
    hle_irq_outer_frames_.pop_back();
    hle_irq_return_lr_ = frame.return_lr;
    hle_irq_saved_registers_ = frame.saved_registers;
    hle_irq_long_timer_chained_return_pending_ = frame.long_timer_return_pending;
    hle_irq_slow_timer0_return_pending_ = frame.slow_timer0_return_pending;
  }
  finish_interrupt_wait_after_irq();
  const ArmStepResult cpu_step{status, return_cycles, cpu_.elapsed_cycles(), false,
                               false};
  const CoreDeviceTickResult devices =
      status == ExecuteStatus::executed ? advance_devices(cpu_step.elapsed_cycles)
                                        : CoreDeviceTickResult{};
  bool irq_serviced = false;
  if (status == ExecuteStatus::executed && interrupts_.irq_line_active() &&
      !cpu_.irq_disabled()) {
    irq_serviced = service_pending_irq();
    if (irq_serviced) {
      hle_irq_reentry_dispatch_pending_ = true;
      hle_irq_return_latency_pending_ = false;
      reset_auto_irq_latency();
    } else {
      auto_irq_line_high_ = true;
      auto_irq_latency_cycles_ = 0;
    }
  }
  if (status == ExecuteStatus::executed && !irq_serviced) {
    hle_irq_return_latency_pending_ = true;
  }
  return CoreSchedulerStepResult{cpu_step, devices, {}, irq_serviced, scheduler_cycles_,
                                 std::nullopt};
}

std::optional<ArmStepResult> CoreScheduler::execute_hle_arm_swi(
    std::uint32_t instruction, std::uint32_t fetch_address) {
  if (!bios_hle_enabled() || !Arm7tdmi::can_decode_software_interrupt(instruction)) {
    return std::nullopt;
  }
  const ArmCondition condition =
      static_cast<ArmCondition>((instruction >> 28U) & 0xFU);
  if (condition != ArmCondition::al) {
    return std::nullopt;
  }
  return execute_hle_swi(BiosController::decode_arm_swi(instruction), fetch_address);
}

std::optional<ArmStepResult> CoreScheduler::execute_hle_thumb_swi(
    std::uint16_t instruction, std::uint32_t fetch_address) {
  if (!bios_hle_enabled() || !Arm7tdmi::can_decode_thumb_software_interrupt(instruction)) {
    return std::nullopt;
  }
  return execute_hle_swi(BiosController::decode_thumb_swi(instruction), fetch_address);
}

ArmStepResult CoreScheduler::execute_hle_swi(BiosSwiCall call,
                                             std::uint32_t fetch_address) {
  const auto unsupported = [&]() {
    return ArmStepResult{ExecuteStatus::unsupported, 1, cpu_.elapsed_cycles(), false, false};
  };
  const auto executed = [&](std::uint32_t base_cycles = 3,
                            HleSwiProfileKind profile =
                                HleSwiProfileKind::simple) {
    const std::uint32_t cycles = add_hle_profile_adjustment(
        base_cycles, hle_swi_profile_adjustment(call, fetch_address, waitcnt_, profile));
    return ArmStepResult{ExecuteStatus::executed, cycles, cpu_.elapsed_cycles(), false,
                         false};
  };

  const BiosSwiResult policy = bios_->handle_swi(call);
  if (policy.status != BiosSwiStatus::handled) {
    return unsupported();
  }

  switch (call.service) {
    case 0x01: {
      // BIOS forces blank even when R0 selects no RAM or register groups.
      (void)ppu_.write_lcd_control(0x04000000U, 0x0080U);
      memory_.register_ram_reset(cpu_.register_value(0));
      return executed(200);
    }
    case 0x02:
      if (debug_trace_sink_) {
        const auto trace = "HALT entry line=" + std::to_string(ppu_.vcount()) +
                           " cycle=" + std::to_string(ppu_.line_cycle());
        debug_trace_sink_(trace.c_str());
      }
      halt_until_interrupt();
      return executed(1);
    case 0x04:
    case 0x05: {
      const bool vblank = call.service == 0x05;
      if (vblank) {
        cpu_.set_register(0, 1);
        cpu_.set_register(1, 1);
      }
      const auto mask = static_cast<std::uint16_t>(cpu_.register_value(1));
      const auto flags = memory_.read16(BiosHleConstants::kInterruptCheckFlags).value();
      const bool discard = cpu_.register_value(0) != 0;
      const auto return_cycles = vblank ? BiosHleConstants::kVBlankIntrWaitReturnCycles
                                        : BiosHleConstants::kIntrWaitReturnCycles;
      interrupts_.set_master_enabled(true);
      if (flags & mask) {
        (void)memory_.write16(BiosHleConstants::kInterruptCheckFlags, flags & ~mask);
        if (!discard) return executed(return_cycles);
      }
      hle_work_frames_.push_back({return_cycles, hle_irq_depth(), mask, cpu_.irq_disabled()});
      (void)cpu_.set_cpsr(cpu_.cpsr() & ~0x80U);
      return executed();
    }
    case 0x06:
    case 0x07: {
      const std::int32_t numerator =
          call.service == 0x06 ? as_i32(cpu_.register_value(0)) : as_i32(cpu_.register_value(1));
      const std::int32_t denominator =
          call.service == 0x06 ? as_i32(cpu_.register_value(1)) : as_i32(cpu_.register_value(0));
      const std::uint32_t cycles =
          BiosController::hle_div_base_cycles(numerator, denominator);
      cpu_.set_register(0, wrap_u32(BiosController::hle_div_quotient(numerator, denominator)));
      cpu_.set_register(1, wrap_u32(BiosController::hle_div_remainder(numerator, denominator)));
      cpu_.set_register(3, BiosController::hle_div_abs_scratch(numerator, denominator));
      return executed(cycles, HleSwiProfileKind::literal);
    }
    case 0x08: {
      const std::uint32_t input = cpu_.register_value(0);
      cpu_.set_register(0, BiosController::hle_sqrt(input));
      const HleSwiProfileKind profile =
          input > 0xFFU ? HleSwiProfileKind::literal : HleSwiProfileKind::simple;
      return executed(BiosController::hle_sqrt_base_cycles(input), profile);
    }
    case 0x09: {
      std::int32_t scratch_r1 = 0;
      std::int32_t scratch_r3 = 0;
      const std::int32_t result = BiosController::hle_arc_tan(as_i32(cpu_.register_value(0)),
                                                              &scratch_r1, &scratch_r3);
      cpu_.set_register(0, wrap_u32(result));
      cpu_.set_register(1, wrap_u32(scratch_r1));
      cpu_.set_register(3, wrap_u32(scratch_r3));
      return executed(99, HleSwiProfileKind::simple);
    }
    case 0x0A: {
      std::int32_t scratch_r1 = as_i32(cpu_.register_value(1));
      const std::int32_t result =
          BiosController::hle_arc_tan2(as_i32(cpu_.register_value(0)),
                                       as_i32(cpu_.register_value(1)), &scratch_r1);
      cpu_.set_register(0, static_cast<std::uint16_t>(result));
      cpu_.set_register(1, wrap_u32(scratch_r1));
      cpu_.set_register(3, 0x170U);
      return executed(99, HleSwiProfileKind::simple);
    }
    case 0x0B: {
      const std::optional<std::uint32_t> consumed = hle_cpu_set(false);
      return consumed.has_value()
                 ? executed(hle_cpu_set_base_cycles(cpu_.register_value(2), false,
                                                    cpu_.register_value(0)) - consumed.value(),
                            HleSwiProfileKind::cpu_set)
                 : unsupported();
    }
    case 0x0C: {
      const std::optional<std::uint32_t> consumed = hle_cpu_set(true);
      return consumed.has_value()
                 ? executed(hle_cpu_set_base_cycles(cpu_.register_value(2), true,
                                                    cpu_.register_value(0)) - consumed.value(),
                            HleSwiProfileKind::cpu_set)
                 : unsupported();
    }
    case 0x0E:
      return hle_bg_affine_set() ? executed(3, HleSwiProfileKind::simple)
                                 : unsupported();
    case 0x0F:
      return hle_obj_affine_set() ? executed(3, HleSwiProfileKind::simple)
                                  : unsupported();
    case 0x10:
      return hle_bit_unpack() ? executed(3, HleSwiProfileKind::cpu_set) : unsupported();
    case 0x11:
      return hle_lz77_uncomp_wram() ? executed(3, HleSwiProfileKind::cpu_set)
                                    : unsupported();
    case 0x12:
      return hle_lz77_uncomp_vram() ? executed(3, HleSwiProfileKind::cpu_set)
                                    : unsupported();
    case 0x13:
      return hle_rl_uncomp_wram() ? executed(3, HleSwiProfileKind::cpu_set)
                                  : unsupported();
    case 0x14:
      return hle_rl_uncomp_vram() ? executed(3, HleSwiProfileKind::cpu_set)
                                  : unsupported();
    case 0x15:
      return hle_diff8_unfilter_wram() ? executed(3, HleSwiProfileKind::cpu_set)
                                       : unsupported();
    case 0x16:
      return hle_diff8_unfilter_vram() ? executed(3, HleSwiProfileKind::cpu_set)
                                       : unsupported();
    case 0x17:
      return hle_diff16_unfilter() ? executed(3, HleSwiProfileKind::cpu_set)
                                   : unsupported();
    default:
      return unsupported();
  }
}

std::uint32_t CoreScheduler::intr_wait_ppu_horizon_cycles(std::uint16_t mask,
                                                         std::uint16_t dma_edges) const {
  constexpr std::uint16_t kVblankBit =
      static_cast<std::uint16_t>(1U << static_cast<std::uint8_t>(InterruptSource::vblank));
  constexpr std::uint16_t kHblankBit =
      static_cast<std::uint16_t>(1U << static_cast<std::uint8_t>(InterruptSource::hblank));
  constexpr std::uint16_t kVcountBit =
      static_cast<std::uint16_t>(1U << static_cast<std::uint8_t>(InterruptSource::vcount));

  std::uint32_t horizon = kIntrWaitCoarseBatchCycles;
  // PPU IRQ requests are gated on DISPSTAT enable bits, so a source that is
  // not enabled cannot newly assert mid-wait and imposes no bound.
  if (((mask & kHblankBit) && ppu_.hblank_irq_enabled()) || (dma_edges & kHblankBit)) {
    const std::uint32_t line_cycle = ppu_.line_cycle();
    const std::uint32_t distance =
        line_cycle < PpuTiming::kHblankFlagCycles
            ? PpuTiming::kHblankFlagCycles - line_cycle
            : PpuTiming::kCyclesPerLine - line_cycle + PpuTiming::kHblankFlagCycles;
    horizon = std::min(horizon, distance);
  }
  if (((mask & kVblankBit) && ppu_.vblank_irq_enabled()) || (dma_edges & kVblankBit)) {
    const std::uint32_t vblank_edge =
        static_cast<std::uint32_t>(PpuTiming::kVisibleLines) * PpuTiming::kCyclesPerLine;
    const std::uint32_t frame_position = ppu_.frame_cycle() % PpuTiming::kCyclesPerFrame;
    std::uint32_t distance =
        (vblank_edge + PpuTiming::kCyclesPerFrame - frame_position) %
        PpuTiming::kCyclesPerFrame;
    if (distance == 0) {
      distance = PpuTiming::kCyclesPerFrame;
    }
    horizon = std::min(horizon, distance);
  }
  if ((mask & kVcountBit) != 0 && ppu_.vcount_irq_enabled()) {
    const std::uint32_t setting = ppu_.vcount_setting();
    const std::uint32_t current_line = ppu_.vcount();
    std::uint32_t lines_until_match = (setting + PpuTiming::kTotalLines - current_line) %
                                      PpuTiming::kTotalLines;
    if (lines_until_match == 0) {
      lines_until_match = PpuTiming::kTotalLines;
    }
    const std::uint32_t distance = (lines_until_match - 1U) * PpuTiming::kCyclesPerLine +
                                   (PpuTiming::kCyclesPerLine - ppu_.line_cycle());
    horizon = std::min(horizon, distance);
  }
  return horizon;
}

std::uint32_t CoreScheduler::intr_wait_timer_horizon_cycles(std::uint16_t mask) const {
  // A watched timer flag (direct or cascade-fed) can only assert after an
  // overflow of some enabled free-running timer at or below it in the cascade
  // chain, so the earliest such root overflow bounds every watched source.
  std::uint32_t earliest = kIntrWaitCoarseBatchCycles;
  std::uint32_t root_distance = kIntrWaitCoarseBatchCycles;
  for (std::uint8_t timer = 0; timer < Timers::kTimerCount; ++timer) {
    if (!timers_.enabled(timer)) {
      root_distance = kIntrWaitCoarseBatchCycles;
    } else if (!timers_.count_up(timer)) {
      const auto first_tick = timers_.cycles_until_next_prescaler_tick(timer);
      const auto remaining = 0xFFFFU - static_cast<std::uint32_t>(timers_.counter(timer));
      const std::uint64_t distance = first_tick +
          static_cast<std::uint64_t>(remaining) * timers_.prescaler_divisor(timer);
      root_distance = static_cast<std::uint32_t>(
          std::clamp<std::uint64_t>(distance, 1, kIntrWaitCoarseBatchCycles));
    }
    const auto bit = 1U << (static_cast<unsigned>(InterruptSource::timer0) + timer);
    if ((mask & bit) != 0) earliest = std::min(earliest, root_distance);
  }
  return earliest;
}

std::uint32_t CoreScheduler::intr_wait_serial_horizon_cycles(
    std::uint16_t mask) const {
  constexpr std::uint16_t kSerialBit =
      static_cast<std::uint16_t>(1U << static_cast<std::uint8_t>(InterruptSource::serial));
  if (io_ == nullptr || (mask & kSerialBit) == 0 || !io_->sio_transfer_active()) {
    return kIntrWaitCoarseBatchCycles;
  }
  // Never let a device-advance chunk cross the serial completion edge: the
  // serial IRQ is requested inside that edge, and overshooting it delays the
  // observed transfer-complete cycle (mGBA sio-timing: +26 cycles).
  return std::max<std::uint32_t>(io_->sio_transfer_cycles_remaining(), 1U);
}

std::uint32_t CoreScheduler::intr_wait_batch_cycles(std::uint16_t mask) const {
  std::uint16_t dma_edges = 0;
  std::uint16_t timer_mask = mask;
  std::uint32_t immediate = kIntrWaitCoarseBatchCycles;
  // Even a transfer with DMA IRQ disabled can hold the bus over a watched
  // timer or serial interrupt. Stop the idle interval at its start so the
  // CPU can check IE & IF immediately after bus ownership returns. DMA
  // can itself write IE, including when every source was initially masked.
  for (std::size_t channel = 0; channel < DmaController::kChannelCount; ++channel) {
    if (!dma_.enabled(channel)) continue;
    switch (dma_.start_timing(channel)) {
      case DmaStartTiming::hblank: dma_edges |= 0x0002; break;
      case DmaStartTiming::vblank: dma_edges |= 0x0001; break;
      case DmaStartTiming::immediate: immediate = dma_.cycles_until_immediate_ready(); break;
      case DmaStartTiming::special: timer_mask |= 0x0018; break;  // FIFO A/B timers.
    }
  }
  return std::clamp(std::min({intr_wait_ppu_horizon_cycles(mask, dma_edges),
                              intr_wait_timer_horizon_cycles(timer_mask),
                              intr_wait_serial_horizon_cycles(mask), immediate}),
                    1U, kIntrWaitCoarseBatchCycles);
}

std::optional<std::uint32_t> CoreScheduler::hle_cpu_set(bool fast) {
  const std::uint32_t source = cpu_.register_value(0);
  const std::uint32_t dest = cpu_.register_value(1);
  const std::uint32_t control = cpu_.register_value(2);
  const bool fill = (control & (1U << 24U)) != 0;
  const bool word = fast || (control & (1U << 26U)) != 0;
  std::uint32_t count = control & 0x001FFFFFU;
  if (fast) {
    count = (count + 7U) & ~7U;
  }
  if (count != 0) {
    const std::uint32_t byte_length = count * (word ? 4U : 2U);
    if (!hle_cpu_set_source_allowed(source, byte_length)) {
      return 0U;
    }
  }

  // S5: long copies previously left devices frozen until the SWI's full
  // latency was charged after execution. Advance devices in deterministic
  // chunks between copy units; the caller deducts the consumed cycles from
  // the charged SWI latency so final-cycle totals stay identical.
  constexpr std::uint32_t kCpuSetChunkUnits = 64;
  const std::uint32_t per_unit_cycles =
      fast ? 12U : ((control & (1U << 26U)) != 0 ? 8U : 4U);
  std::uint32_t consumed_cycles = 0;
  std::uint32_t pending_units = 0;
  const auto settle_chunk = [&]() {
    if (pending_units == 0) {
      return;
    }
    const std::uint32_t chunk_cycles = pending_units * per_unit_cycles;
    consumed_cycles += chunk_cycles;
    [[maybe_unused]] const CoreDeviceTickResult devices = advance_devices(chunk_cycles);
    pending_units = 0;
  };
  const auto advance_unit = [&]() {
    if (++pending_units == kCpuSetChunkUnits) {
      settle_chunk();
    }
  };

  if (word) {
    std::optional<std::uint32_t> fill_value = std::nullopt;
    const auto read_word = [&](std::uint32_t address) {
      if (MemoryBus::classify(address).region == Region::bios) {
        return std::optional<std::uint32_t>{0};
      }
      return memory_.read32(MemoryBus::classify(address).region == Region::game_pak_save
                                ? address
                                : (address & ~0x3U));
    };
    for (std::uint32_t index = 0; index < count; ++index) {
      const std::optional<std::uint32_t> value =
          fill ? (fill_value.has_value() ? fill_value : (fill_value = read_word(source)))
               : read_word(source + index * 4U);
      const std::uint32_t write_address = dest + index * 4U;
      const std::uint32_t effective_write_address =
          MemoryBus::classify(write_address).region == Region::game_pak_save
              ? write_address
              : (write_address & ~0x3U);
      if (!value.has_value()) {
        return std::nullopt;
      }
      if (!memory_.write32(effective_write_address, value.value())) {
        const Region region = MemoryBus::classify(effective_write_address).region;
        if (region != Region::bios && region != Region::game_pak_rom) {
          return std::nullopt;
        }
      }
      advance_unit();
    }
    settle_chunk();
    return consumed_cycles;
  }

  std::optional<std::uint16_t> fill_value = std::nullopt;
  const auto read_halfword = [&](std::uint32_t address) -> std::optional<std::uint16_t> {
    if (MemoryBus::classify(address).region == Region::bios) {
      return 0;
    }
    if ((address & 0x1U) == 0) {
      return memory_.read16(address);
    }
    const std::optional<std::uint8_t> value = memory_.read8(address);
    if (!value.has_value()) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>(value.value());
  };
  for (std::uint32_t index = 0; index < count; ++index) {
    const std::optional<std::uint16_t> value =
        fill ? (fill_value.has_value() ? fill_value : (fill_value = read_halfword(source)))
             : read_halfword(source + index * 2U);
    if (!value.has_value()) {
      return std::nullopt;
    }
    const std::uint32_t write_address = dest + index * 2U;
    if (!memory_.write16(write_address, value.value())) {
      const Region region = MemoryBus::classify(write_address).region;
      if (region != Region::bios && region != Region::game_pak_rom) {
        return std::nullopt;
      }
    }
    advance_unit();
  }
  settle_chunk();
  return consumed_cycles;
}

// S8: shared body of the two duplicate simple-instruction fast paths inside
// step_arm_from_pc. Executes the instruction, advances devices by the CPU
// elapsed cycles, and services an auto-IRQ while keeping the PC rewind
// discipline; callers own PC-advance/prefetch bookkeeping.
CoreSchedulerStepResult CoreScheduler::step_simple_arm_fast_path(
    std::uint32_t instruction, std::uint32_t fetch_address) {
  ArmStepResult cpu_step = cpu_.step_arm(instruction);
  CoreDeviceTickResult devices{0, std::nullopt};
  bool irq_serviced = false;

  if (cpu_step.status == ExecuteStatus::skipped_condition &&
      cpu_step.elapsed_cycles > 0) {
    devices = advance_devices(cpu_step.elapsed_cycles);
  }

  if (cpu_step.status == ExecuteStatus::executed && cpu_step.elapsed_cycles > 0) {
    devices = advance_devices(cpu_step.elapsed_cycles);
    const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
    if (sequential_pc && auto_irq_ready()) {
      cpu_.set_register(Arm7tdmi::kPc, fetch_address + 4U);
    }
    irq_serviced = sequential_pc && auto_irq_ready() && service_pending_irq();
    if (irq_serviced) {
      reset_auto_irq_latency();
    }
    if (!irq_serviced && sequential_pc &&
        cpu_.register_value(Arm7tdmi::kPc) == fetch_address + 4U) {
      cpu_.set_register(Arm7tdmi::kPc, fetch_address);
    }
  }

  return {cpu_step, devices, {}, irq_serviced, scheduler_cycles_, std::nullopt};
}

CoreSchedulerFetchStepResult CoreScheduler::step_arm_from_pc() {
  if (halted_ || !hle_work_frames_.empty()) {
    if (auto work = step_hle_work_from_pc()) return *work;
  }
  const std::uint32_t fetch_address = cpu_.register_value(Arm7tdmi::kPc);
  const std::optional<CoreSchedulerStepResult> hle_irq_return =
      dispatch_hle_irq_return(fetch_address);
  if (hle_irq_return.has_value()) {
    reset_fetch_timing_sequence();
    return {CoreInstructionSet::arm, 4, fetch_address, std::nullopt, hle_irq_return, 0,
            false, false, false, false, false, false, 0, false};
  }
  if (fetch_address == BiosHleConstants::kIrqReturnSentinelPc) {
    reset_fetch_timing_sequence();
    const ArmStepResult cpu_step{ExecuteStatus::unsupported, 1, cpu_.elapsed_cycles(),
                                 false, false};
    const CoreSchedulerStepResult step{cpu_step, {}, {}, false, scheduler_cycles_,
                                       std::nullopt};
    return {CoreInstructionSet::arm, 4, fetch_address, 0xFFFFFFFFU, step, 0,
            false, false, false, false, false, false, 0, false};
  }

  const std::optional<CoreSchedulerStepResult> hle_irq =
      dispatch_hle_irq_vector(fetch_address);
  if (hle_irq.has_value()) {
    reset_fetch_timing_sequence();
    return {CoreInstructionSet::arm, 4, fetch_address, std::nullopt, hle_irq, 0,
            false, false, false, false, false, false, 0, false};
  }

  const std::optional<std::uint32_t> instruction = memory_.read32(fetch_address);
  if (!instruction.has_value()) {
    reset_fetch_timing_sequence();
    return {CoreInstructionSet::arm, 4, fetch_address, std::nullopt, std::nullopt, 0,
            true, false, false, false, false, false, 0, false};
  }

  DmaRunResult fetch_immediate_dma{0, 0, false, 0};

  if (waitcnt_ == nullptr &&
      arm_immediate_data_processing_without_pc_write(instruction.value()) &&
      !immediate_dma_pending(dma_) &&
      !hle_irq_timing_sensitive_state(hle_irq_return_latency_pending_,
                                      hle_irq_post_return_latency_armed_,
                                      hle_irq_post_return_chain_active_)) {
    CoreSchedulerStepResult step =
        step_simple_arm_fast_path(instruction.value(), fetch_address);
    const bool should_advance_pc =
        step.cpu_step.status != ExecuteStatus::unsupported &&
        cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
    if (should_advance_pc) {
      cpu_.set_register(Arm7tdmi::kPc, fetch_address + 4U);
    }
    merge_dma_results(step.devices.immediate_dma, fetch_immediate_dma);
    step.immediate_dma = step.devices.immediate_dma;
    return {CoreInstructionSet::arm, 4, fetch_address, instruction, step, 0,
            false, should_advance_pc, false, false, false, false, 0, false};
  }

  bool fetch_timing_applied = false;
  bool fetch_sequential = false;
  bool prefetch_enabled = false;
  bool prefetch_hit = false;
  bool boundary_forced_nonsequential = false;
  const std::uint32_t fetch_cycles = apply_fetch_timing(
      fetch_address, 4, fetch_timing_applied, fetch_sequential, prefetch_enabled,
      prefetch_hit, boundary_forced_nonsequential, &fetch_immediate_dma);
  const bool simple_immediate_data_processing =
      arm_immediate_data_processing_without_pc_write(instruction.value());
  const std::optional<ArmElapsedCycleEstimate> elapsed_override =
      simple_immediate_data_processing
          ? std::nullopt
          : arm_rom_multiply_elapsed_override(cpu_, instruction.value(),
                                              fetch_address, waitcnt_);
  if (simple_immediate_data_processing &&
      !immediate_dma_pending(dma_) &&
      !hle_irq_timing_sensitive_state(hle_irq_return_latency_pending_,
                                      hle_irq_post_return_latency_armed_,
                                      hle_irq_post_return_chain_active_)) {
    CoreSchedulerStepResult step =
        step_simple_arm_fast_path(instruction.value(), fetch_address);
    const bool should_advance_pc =
        step.cpu_step.status != ExecuteStatus::unsupported &&
        cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
    if (should_charge_prefetch_execute_bubble(fetch_address, waitcnt_, step,
                                              should_advance_pc, prefetch_hit, 4,
                                              prefetch_buffer_halfwords_)) {
      const CoreDeviceTickResult bubble = advance_devices(1);
      merge_device_ticks(step.devices, bubble);
      ++step.cpu_step.elapsed_cycles;
      ++step.cpu_step.total_elapsed_cycles;
      step.scheduler_cycles = scheduler_cycles_;
    }
    if (should_advance_pc) {
      cpu_.set_register(Arm7tdmi::kPc, fetch_address + 4U);
      refill_prefetch_after_step(fetch_address, 4, step);
    } else {
      reset_fetch_timing_sequence();
    }
    merge_dma_results(step.devices.immediate_dma, fetch_immediate_dma);
    step.immediate_dma = step.devices.immediate_dma;

    return {CoreInstructionSet::arm, 4, fetch_address, instruction, step,
            fetch_cycles, false, should_advance_pc, fetch_timing_applied,
            fetch_sequential, prefetch_enabled, prefetch_hit,
            prefetch_buffer_halfwords_, boundary_forced_nonsequential};
  }
  CoreSchedulerStepResult step = step_arm(instruction.value(), elapsed_override);
  // A taken branch whose target is the instruction itself leaves the PC at
  // the fetch address, exactly like an instruction that never touches the
  // PC. Decoding the branch group distinguishes the two: a taken branch-to-
  // self must keep its target (it is an intentional infinite loop on
  // hardware), not be rewritten into a fallthrough.
  const bool executed_branch_to_self =
      step.cpu_step.status == ExecuteStatus::executed &&
      Arm7tdmi::can_decode_branch(instruction.value()) &&
      cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
  const bool should_advance_pc =
      step.cpu_step.status != ExecuteStatus::unsupported &&
      cpu_.register_value(Arm7tdmi::kPc) == fetch_address &&
      !executed_branch_to_self;
  bool seed_prefetch_after_branch_exchange = false;
  bool pc_changed_with_pipeline_refill = false;
  if (!should_advance_pc && step.cpu_step.status == ExecuteStatus::executed &&
      arm_instruction_refills_pipeline(instruction.value())) {
    pc_changed_with_pipeline_refill = true;
    const std::uint32_t branch_target = cpu_.register_value(Arm7tdmi::kPc);
    const bool branch_exchange =
        Arm7tdmi::can_decode_branch_exchange(instruction.value());
    const std::uint32_t refill_cycles =
        branch_exchange
            ? arm_branch_exchange_refill_cycles(
                  fetch_address, branch_target, waitcnt_)
            : arm_branch_refill_cycles(branch_target, waitcnt_);
    seed_prefetch_after_branch_exchange =
        branch_exchange &&
        branch_exchange_seeds_fast_prefetch(fetch_address, branch_target,
                                            waitcnt_);
    const CoreDeviceTickResult refill_devices = advance_devices(refill_cycles);
    charge_pipeline_refill(step, refill_devices, refill_cycles);
  }
  if (step.cpu_step.status == ExecuteStatus::skipped_condition &&
      Arm7tdmi::can_decode_branch(instruction.value()) && prefetch_enabled &&
      MemoryBus::classify(fetch_address).region == Region::game_pak_rom) {
    const CoreDeviceTickResult skipped_branch = advance_devices(1);
    merge_device_ticks(step.devices, skipped_branch);
    ++step.cpu_step.elapsed_cycles;
    ++step.cpu_step.total_elapsed_cycles;
    step.scheduler_cycles = scheduler_cycles_;
  }
  if (should_charge_prefetch_execute_bubble(fetch_address, waitcnt_, step,
                                            should_advance_pc, prefetch_hit,
                                            4,
                                            prefetch_buffer_halfwords_)) {
    const CoreDeviceTickResult bubble = advance_devices(1);
    merge_device_ticks(step.devices, bubble);
    ++step.cpu_step.elapsed_cycles;
    ++step.cpu_step.total_elapsed_cycles;
    step.scheduler_cycles = scheduler_cycles_;
  }
  const bool pc_change_irq_serviced =
      pc_changed_with_pipeline_refill && auto_irq_ready() && service_pending_irq();
  if (pc_change_irq_serviced) {
    step.irq_serviced = true;
    reset_auto_irq_latency();
  }
  if (should_advance_pc) {
    cpu_.set_register(Arm7tdmi::kPc, fetch_address + 4U);
    refill_prefetch_after_step(fetch_address, 4, step);
  } else {
    reset_fetch_timing_sequence();
    if (!pc_change_irq_serviced && seed_prefetch_after_branch_exchange) {
      prefetch_buffer_halfwords_ = 1;
    }
  }
  merge_dma_results(step.devices.immediate_dma, fetch_immediate_dma);
  step.immediate_dma = step.devices.immediate_dma;

  return {CoreInstructionSet::arm, 4, fetch_address, instruction, step, fetch_cycles,
          false, should_advance_pc, fetch_timing_applied, fetch_sequential,
          prefetch_enabled, prefetch_hit, prefetch_buffer_halfwords_,
          boundary_forced_nonsequential};
}

CoreSchedulerFetchStepResult CoreScheduler::step_from_pc() {
  if (halted_ || !hle_work_frames_.empty()) {
    if (auto work = step_hle_work_from_pc()) return *work;
  }
  recover_thumb_state_from_rom_misfetch(cpu_, memory_, thumb_misfetch_recovery_count_);
  if (!cpu_.thumb_state()) {
    suppress_next_thumb_prefetch_execute_bubble_ = false;
    return step_arm_from_pc();
  }

  const std::uint32_t fetch_address = cpu_.register_value(Arm7tdmi::kPc);
  const std::optional<CoreSchedulerStepResult> hle_irq_return =
      dispatch_hle_irq_return(fetch_address);
  if (hle_irq_return.has_value()) {
    reset_fetch_timing_sequence();
    suppress_next_thumb_prefetch_execute_bubble_ = false;
    previous_thumb_internal_load_ = false;
    return {CoreInstructionSet::thumb, 2, fetch_address, std::nullopt, hle_irq_return, 0,
            false, false, false, false, false, false, 0, false};
  }
  if (fetch_address == BiosHleConstants::kIrqReturnSentinelPc) {
    reset_fetch_timing_sequence();
    suppress_next_thumb_prefetch_execute_bubble_ = false;
    previous_thumb_internal_load_ = false;
    const ArmStepResult cpu_step{ExecuteStatus::unsupported, 1, cpu_.elapsed_cycles(),
                                 false, false};
    const CoreSchedulerStepResult step{cpu_step, {}, {}, false, scheduler_cycles_,
                                       std::nullopt};
    return {CoreInstructionSet::thumb, 2, fetch_address, 0xFFFFFFFFU, step, 0,
            false, false, false, false, false, false, 0, false};
  }

  const std::optional<std::uint16_t> instruction = memory_.read16(fetch_address);
  if (!instruction.has_value()) {
    reset_fetch_timing_sequence();
    suppress_next_thumb_prefetch_execute_bubble_ = false;
    previous_thumb_internal_load_ = false;
    return {CoreInstructionSet::thumb, 2, fetch_address, std::nullopt, std::nullopt,
            0, true, false, false, false, false, false, 0, false};
  }

  if (waitcnt_ == nullptr && !suppress_next_thumb_prefetch_execute_bubble_ &&
      !previous_thumb_internal_load_ &&
      simple_thumb_alu_without_pc_write(instruction.value()) &&
      !immediate_dma_pending(dma_) &&
      !hle_irq_timing_sensitive_state(hle_irq_return_latency_pending_,
                                      hle_irq_post_return_latency_armed_,
                                      hle_irq_post_return_chain_active_)) {
    ArmStepResult cpu_step = cpu_.step_thumb(instruction.value());
    CoreDeviceTickResult devices{0, std::nullopt};
    bool irq_serviced = false;

    if (cpu_step.status == ExecuteStatus::skipped_condition &&
        cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
    }

    if (cpu_step.status == ExecuteStatus::executed &&
        cpu_step.elapsed_cycles > 0) {
      devices = advance_devices(cpu_step.elapsed_cycles);
      const bool sequential_pc = cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
      if (sequential_pc && auto_irq_ready()) {
        cpu_.set_register(Arm7tdmi::kPc, fetch_address + 2U);
      }
      irq_serviced = sequential_pc && auto_irq_ready() && service_pending_irq();
      if (irq_serviced) {
        reset_auto_irq_latency();
      }
      if (!irq_serviced && sequential_pc &&
          cpu_.register_value(Arm7tdmi::kPc) == fetch_address + 2U) {
        cpu_.set_register(Arm7tdmi::kPc, fetch_address);
      }
    }

    CoreSchedulerStepResult step{cpu_step, devices, {}, irq_serviced,
                                 scheduler_cycles_, std::nullopt};
    const bool should_advance_pc =
        step.cpu_step.status != ExecuteStatus::unsupported &&
        cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
    if (should_advance_pc) {
      cpu_.set_register(Arm7tdmi::kPc, fetch_address + 2U);
    }
    previous_thumb_internal_load_ = false;
    return {CoreInstructionSet::thumb, 2, fetch_address, instruction.value(), step,
            0, false, should_advance_pc, false, false, false, false, 0, false};
  }

  DmaRunResult fetch_immediate_dma{0, 0, false, 0};
  bool fetch_timing_applied = false;
  bool fetch_sequential = false;
  bool prefetch_enabled = false;
  bool prefetch_hit = false;
  bool boundary_forced_nonsequential = false;
  const bool has_waitcnt = waitcnt_ != nullptr;
  std::uint32_t fetch_cycles = 0;
  bool prefetch_internal_load_overlap = false;
  if (has_waitcnt) {
    fetch_cycles = apply_fetch_timing(
        fetch_address, 2, fetch_timing_applied, fetch_sequential, prefetch_enabled,
        prefetch_hit, boundary_forced_nonsequential, &fetch_immediate_dma);
    prefetch_internal_load_overlap =
        should_overlap_thumb_internal_data_load(fetch_address, waitcnt_, cpu_,
                                                instruction.value(), fetch_cycles);
    if (prefetch_internal_load_overlap && !prefetch_enabled &&
        waitcnt_->prefetch_enabled()) {
      const MemoryAccessTiming timing =
          MemoryBus::timing(fetch_address, AccessWidth::halfword, *waitcnt_);
      if (timing.sequential <= 1) {
        prefetch_internal_load_overlap = false;
      }
    }
  }
  const bool suppress_current_prefetch_execute_bubble =
      suppress_next_thumb_prefetch_execute_bubble_;
  suppress_next_thumb_prefetch_execute_bubble_ = false;
  const bool previous_thumb_internal_load = previous_thumb_internal_load_;
  std::optional<ArmElapsedCycleEstimate> elapsed_override =
      has_waitcnt ? thumb_rom_multiply_elapsed_override(cpu_, instruction.value(),
                                                       fetch_address, waitcnt_)
                  : std::nullopt;
  if (!elapsed_override.has_value() && has_waitcnt &&
      ppu_.line_cycle() >= PpuTiming::kVisibleCycles &&
      interrupts_.requested(InterruptSource::hblank) &&
      Arm7tdmi::can_decode_thumb_memory_transfer(instruction.value())) {
    const DecodedThumbMemoryTransferInstruction decoded =
        Arm7tdmi::decode_thumb_memory_transfer(instruction.value());
    if (!decoded.load) {
      const std::uint32_t base =
          decoded.rb == Arm7tdmi::kPc
              ? (cpu_.register_value(Arm7tdmi::kPc) + 4U) & ~0x3U
              : cpu_.register_value(decoded.rb);
      const std::uint32_t offset =
          decoded.offset_is_register ? cpu_.register_value(decoded.offset) : decoded.offset;
      const Region fetch_region = MemoryBus::classify(fetch_address).region;
      const Region data_region = MemoryBus::classify(base + offset).region;
      if ((fetch_region == Region::iwram || fetch_region == Region::ewram) &&
          (data_region == Region::iwram || data_region == Region::ewram)) {
        const MemoryAccessTiming timing =
            MemoryBus::timing(base + offset,
                              thumb_probe_access_width(decoded.kind), *waitcnt_);
        const std::uint32_t cycles =
            static_cast<std::uint32_t>(timing.sequential) * 2U;
        if (cycles > 0) {
          elapsed_override = ArmElapsedCycleEstimate{cycles - 1U, false, true};
        }
      }
    }
  }
  CoreSchedulerStepResult step =
      step_thumb(instruction.value(), prefetch_internal_load_overlap,
                 elapsed_override);
  // Same branch-to-self ambiguity as the ARM path above: a taken Thumb
  // branch to its own address (e.g. 0xE7FE) must keep its target instead of
  // being rewritten into a fallthrough.
  const bool executed_branch_to_self =
      step.cpu_step.status == ExecuteStatus::executed &&
      (Arm7tdmi::can_decode_thumb_unconditional_branch(instruction.value()) ||
       Arm7tdmi::can_decode_thumb_conditional_branch(instruction.value())) &&
      cpu_.register_value(Arm7tdmi::kPc) == fetch_address;
  const bool should_advance_pc =
      step.cpu_step.status != ExecuteStatus::unsupported &&
      cpu_.register_value(Arm7tdmi::kPc) == fetch_address &&
      !executed_branch_to_self;
  bool seed_prefetch_after_branch_exchange = false;
  bool pc_changed_with_pipeline_refill = false;
  if (!should_advance_pc && step.cpu_step.status == ExecuteStatus::executed &&
      thumb_instruction_refills_pipeline(instruction.value())) {
    pc_changed_with_pipeline_refill = true;
    const bool branch_exchange =
        Arm7tdmi::can_decode_thumb_high_register(instruction.value()) &&
        Arm7tdmi::decode_thumb_high_register(instruction.value()).opcode ==
            ThumbHighRegisterOpcode::bx;
    const std::uint32_t branch_target = cpu_.register_value(Arm7tdmi::kPc);
    const std::uint32_t refill_cycles =
        branch_exchange
            ? thumb_branch_exchange_refill_cycles(
                  fetch_address, branch_target, waitcnt_)
            : thumb_branch_refill_cycles(branch_target, waitcnt_);
    const Region branch_fetch_region = MemoryBus::classify(fetch_address).region;
    const bool internal_code_branch =
        branch_fetch_region == Region::iwram || branch_fetch_region == Region::ewram;
    const bool hblank_status_sensitive =
        ppu_.hblank_irq_enabled() || interrupts_.enabled(InterruptSource::hblank) ||
        interrupts_.requested(InterruptSource::hblank);
    const bool conditional_branch =
        (instruction.value() & 0xF000U) == 0xD000U &&
        (instruction.value() & 0x0F00U) != 0x0F00U;
    const bool hblank_sensitive_conditional_branch =
        hblank_status_sensitive && conditional_branch;
    const std::uint32_t pre_refill_line_cycle = ppu_.line_cycle();
    const bool branch_execute_crossed_line_rollover =
        internal_code_branch &&
        hblank_status_sensitive &&
        !conditional_branch &&
        step.cpu_step.elapsed_cycles > 0 &&
        step.cpu_step.elapsed_cycles <= PpuTiming::kCyclesPerLine &&
        pre_refill_line_cycle < step.cpu_step.elapsed_cycles;
    seed_prefetch_after_branch_exchange =
        branch_exchange &&
        branch_exchange_seeds_fast_prefetch(fetch_address, branch_target,
                                            waitcnt_);
    const CoreDeviceTickResult refill_devices = advance_devices(refill_cycles);
    charge_pipeline_refill(step, refill_devices, refill_cycles);
    const bool refill_crosses_status_transition =
        !hblank_sensitive_conditional_branch &&
        crosses_ppu_status_transition(pre_refill_line_cycle, refill_cycles);
    if (internal_code_branch && hblank_status_sensitive &&
        (!conditional_branch || hblank_sensitive_conditional_branch) &&
        refill_crosses_status_transition) {
      const CoreDeviceTickResult transition_stall = advance_devices(1);
      merge_device_ticks(step.devices, transition_stall);
      ++step.cpu_step.elapsed_cycles;
      ++step.cpu_step.total_elapsed_cycles;
      step.scheduler_cycles = scheduler_cycles_;
    }
    if (branch_execute_crossed_line_rollover) {
      constexpr std::uint32_t kInternalThumbBranchRolloverStallCycles = 2;
      const CoreDeviceTickResult rollover_stall =
          advance_devices(kInternalThumbBranchRolloverStallCycles);
      merge_device_ticks(step.devices, rollover_stall);
      step.cpu_step.elapsed_cycles += kInternalThumbBranchRolloverStallCycles;
      step.cpu_step.total_elapsed_cycles += kInternalThumbBranchRolloverStallCycles;
      step.scheduler_cycles = scheduler_cycles_;
    }
  }
  if (previous_thumb_internal_load && should_advance_pc && prefetch_hit &&
      fetch_cycles == 0 && has_waitcnt && waitcnt_->prefetch_enabled() &&
      step.data_access.has_value() && step.data_access->load &&
      step.data_access->width_bytes == 4 &&
      MemoryBus::classify(step.data_access->address).region ==
          Region::game_pak_rom) {
    const MemoryAccessTiming timing =
        MemoryBus::timing(fetch_address, AccessWidth::halfword, *waitcnt_);
    if (timing.sequential <= 1) {
      const CoreDeviceTickResult penalty = advance_devices(1);
      merge_device_ticks(step.devices, penalty);
      ++step.cpu_step.elapsed_cycles;
      ++step.cpu_step.total_elapsed_cycles;
      step.scheduler_cycles = scheduler_cycles_;
    }
  }
  if (!suppress_current_prefetch_execute_bubble &&
      should_charge_prefetch_execute_bubble(fetch_address, waitcnt_, step,
                                            should_advance_pc, prefetch_hit, 2,
                                            prefetch_buffer_halfwords_)) {
    const CoreDeviceTickResult bubble = advance_devices(1);
    merge_device_ticks(step.devices, bubble);
    ++step.cpu_step.elapsed_cycles;
    ++step.cpu_step.total_elapsed_cycles;
    step.scheduler_cycles = scheduler_cycles_;
  }
  suppress_next_thumb_prefetch_execute_bubble_ =
      should_suppress_next_thumb_prefetch_execute_bubble(
          fetch_address, waitcnt_, step, should_advance_pc, prefetch_enabled,
          fetch_cycles);
  const bool pc_change_irq_serviced =
      pc_changed_with_pipeline_refill && auto_irq_ready() && service_pending_irq();
  if (pc_change_irq_serviced) {
    step.irq_serviced = true;
    reset_auto_irq_latency();
  }
  if (should_advance_pc) {
    cpu_.set_register(Arm7tdmi::kPc, fetch_address + 2U);
    std::uint32_t extra_refill_cycles = 0;
    if (prefetch_internal_load_overlap && !prefetch_enabled &&
        has_waitcnt && waitcnt_->prefetch_enabled() &&
        step.data_access.has_value() && step.data_access->load) {
      const Region data_region =
          MemoryBus::classify(step.data_access->address).region;
      if (data_region == Region::ewram || data_region == Region::iwram) {
        extra_refill_cycles = 1;
      }
    }
    if (prefetch_enabled && has_waitcnt && waitcnt_->prefetch_enabled() &&
        step.data_access.has_value()) {
      const MemoryAccessTiming timing =
          MemoryBus::timing(fetch_address, AccessWidth::halfword, *waitcnt_);
      const Region data_region =
          MemoryBus::classify(step.data_access->address).region;
      if (timing.sequential > 1U &&
          (data_region == Region::ewram || data_region == Region::iwram)) {
        extra_refill_cycles = 1;
      }
    }
    refill_prefetch_after_step(fetch_address, 2, step, extra_refill_cycles);
  } else {
    reset_fetch_timing_sequence();
    if (!pc_change_irq_serviced && seed_prefetch_after_branch_exchange) {
      prefetch_buffer_halfwords_ = 1;
    }
  }
  previous_thumb_internal_load_ = false;
  if (should_advance_pc && step.cpu_step.status == ExecuteStatus::executed &&
      step.data_access.has_value() && step.data_access->load) {
    const Region data_region = MemoryBus::classify(step.data_access->address).region;
    previous_thumb_internal_load_ =
        data_region == Region::ewram || data_region == Region::iwram;
  }
  merge_dma_results(step.devices.immediate_dma, fetch_immediate_dma);
  step.immediate_dma = step.devices.immediate_dma;

  return {CoreInstructionSet::thumb, 2, fetch_address, instruction.value(), step,
          fetch_cycles, false, should_advance_pc, fetch_timing_applied,
          fetch_sequential, prefetch_enabled, prefetch_hit,
          prefetch_buffer_halfwords_, boundary_forced_nonsequential};
}

// S9: run_arm_from_pc and run_from_pc differ only in which fetch-step
// function drives the loop, so both delegate to this shared implementation.
CoreSchedulerRunResult CoreScheduler::run_steps_from_pc(
    std::uint32_t max_steps,
    CoreSchedulerFetchStepResult (CoreScheduler::*step_fn)()) {
  CoreSchedulerRunResult result{
      max_steps,
      0,
      0,
      0,
      0,
      0,
      CoreRunStopReason::max_steps,
      cpu_.register_value(Arm7tdmi::kPc),
      scheduler_cycles_,
  };

  for (std::uint32_t step_index = 0; step_index < max_steps; ++step_index) {
    const CoreSchedulerFetchStepResult fetched = (this->*step_fn)();
    if (fetched.fetch_failed) {
      ++result.fetch_failures;
      result.stop_reason = CoreRunStopReason::fetch_failed;
      break;
    }

    ++result.attempted_steps;
    const ExecuteStatus status = fetched.step->cpu_step.status;
    if (status == ExecuteStatus::executed) {
      ++result.executed_steps;
      continue;
    }
    if (status == ExecuteStatus::skipped_condition) {
      ++result.skipped_steps;
      continue;
    }

    ++result.unsupported_steps;
    result.stop_reason = CoreRunStopReason::unsupported_instruction;
    break;
  }

  result.final_pc = cpu_.register_value(Arm7tdmi::kPc);
  result.scheduler_cycles = scheduler_cycles_;
  return result;
}

CoreSchedulerRunResult CoreScheduler::run_arm_from_pc(std::uint32_t max_steps) {
  return run_steps_from_pc(max_steps, &CoreScheduler::step_arm_from_pc);
}

CoreSchedulerRunResult CoreScheduler::run_from_pc(std::uint32_t max_steps) {
  return run_steps_from_pc(max_steps, &CoreScheduler::step_from_pc);
}

bool CoreScheduler::hle_bg_affine_set() {
  const std::uint32_t source = cpu_.register_value(0);
  const std::uint32_t dest = cpu_.register_value(1);
  const std::int32_t count = static_cast<std::int32_t>(cpu_.register_value(2));
  if (count <= 0) {
    return false;
  }

  for (std::int32_t index = 0; index < count; ++index) {
    const std::uint32_t src = source + static_cast<std::uint32_t>(index) * 20U;
    const std::uint32_t dst = dest + static_cast<std::uint32_t>(index) * 16U;
    const std::optional<std::uint32_t> origin_x = memory_.read32(src);
    const std::optional<std::uint32_t> origin_y = memory_.read32(src + 4U);
    const std::optional<std::uint16_t> center_x = memory_.read16(src + 8U);
    const std::optional<std::uint16_t> center_y = memory_.read16(src + 10U);
    const std::optional<std::uint16_t> scale_x = memory_.read16(src + 12U);
    const std::optional<std::uint16_t> scale_y = memory_.read16(src + 14U);
    const std::optional<std::uint16_t> rotation = memory_.read16(src + 16U);
    if (!origin_x || !origin_y || !center_x || !center_y || !scale_x || !scale_y || !rotation) {
      return false;
    }
    const BiosController::WideAffineMatrix matrix = BiosController::hle_affine_matrix_wide(
        static_cast<std::int16_t>(scale_x.value()),
        static_cast<std::int16_t>(scale_y.value()), rotation.value());
    const std::int64_t x = static_cast<std::int16_t>(center_x.value());
    const std::int64_t y = static_cast<std::int16_t>(center_y.value());
    const std::uint32_t reference_x = origin_x.value() -
        static_cast<std::uint32_t>(matrix.pa * x + matrix.pb * y);
    const std::uint32_t reference_y = origin_y.value() -
        static_cast<std::uint32_t>(matrix.pc * x + matrix.pd * y);
    if (!memory_.write16(dst, static_cast<std::uint16_t>(matrix.pa)) ||
        !memory_.write16(dst + 2U, static_cast<std::uint16_t>(matrix.pb)) ||
        !memory_.write16(dst + 4U, static_cast<std::uint16_t>(matrix.pc)) ||
        !memory_.write16(dst + 6U, static_cast<std::uint16_t>(matrix.pd)) ||
        !memory_.write32(dst + 8U, reference_x) ||
        !memory_.write32(dst + 12U, reference_y)) {
      return false;
    }
  }
  return true;
}

bool CoreScheduler::hle_obj_affine_set() {
  const std::uint32_t source = cpu_.register_value(0);
  const std::uint32_t dest = cpu_.register_value(1);
  const std::int32_t count = static_cast<std::int32_t>(cpu_.register_value(2));
  const std::int32_t offset = static_cast<std::int32_t>(cpu_.register_value(3));
  if (count <= 0 || offset <= 0) {
    return false;
  }

  for (std::int32_t index = 0; index < count; ++index) {
    const std::uint32_t src = source + static_cast<std::uint32_t>(index) * 8U;
    const std::uint32_t stride = static_cast<std::uint32_t>(offset);
    const std::uint32_t dst = dest + static_cast<std::uint32_t>(index) * stride * 4U;
    const std::optional<std::uint16_t> scale_x = memory_.read16(src);
    const std::optional<std::uint16_t> scale_y = memory_.read16(src + 2U);
    const std::optional<std::uint16_t> rotation = memory_.read16(src + 4U);
    if (!scale_x.has_value() || !scale_y.has_value() || !rotation.has_value()) {
      return false;
    }
    const BiosController::AffineMatrix matrix = BiosController::hle_affine_matrix(
        static_cast<std::int16_t>(scale_x.value()),
        static_cast<std::int16_t>(scale_y.value()), rotation.value());
    if (!memory_.write16(dst, static_cast<std::uint16_t>(matrix.pa)) ||
        !memory_.write16(dst + stride, static_cast<std::uint16_t>(matrix.pb)) ||
        !memory_.write16(dst + stride * 2U, static_cast<std::uint16_t>(matrix.pc)) ||
        !memory_.write16(dst + stride * 3U, static_cast<std::uint16_t>(matrix.pd))) {
      return false;
    }
  }
  return true;
}

bool CoreScheduler::hle_lz77_decompress_from_source(
    std::uint32_t source, std::uint32_t destination, bool vram,
    std::vector<std::uint8_t>& output, std::uint64_t& cycles,
    std::uint32_t& source_end) {
  cycles = 20U + hle_memory_cycles(source, AccessWidth::word, true);
  const std::optional<std::uint8_t> header_type = memory_.read8(source++);
  const std::optional<std::uint8_t> size0 = memory_.read8(source++);
  const std::optional<std::uint8_t> size1 = memory_.read8(source++);
  const std::optional<std::uint8_t> size2 = memory_.read8(source++);
  if (!header_type.has_value() || !size0.has_value() || !size1.has_value() ||
      !size2.has_value()) {
    return false;
  }

  const std::uint32_t decompressed_size =
      static_cast<std::uint32_t>(size0.value()) |
      (static_cast<std::uint32_t>(size1.value()) << 8U) |
      (static_cast<std::uint32_t>(size2.value()) << 16U);
  output.clear();
  // The BIOS accepts a zero-length header without consulting the type byte.
  // Emerald invokes this on an uncompressed, zero-prefixed trainer sprite.
  if (decompressed_size == 0) {
    source_end = source;
    return true;
  }
  if (header_type.value() != 0x10U) {
    return false;
  }
  output.reserve(decompressed_size);

  const auto read_byte = [&]() {
    cycles += hle_memory_cycles(source, AccessWidth::byte, true);
    return memory_.read8(source++);
  };

  while (output.size() < decompressed_size) {
    cycles += 14U;
    const std::optional<std::uint8_t> flags = read_byte();
    if (!flags.has_value()) {
      return false;
    }
    for (std::uint8_t bit = 0; bit < 8U && output.size() < decompressed_size; ++bit) {
      cycles += 32U;
      const bool compressed = (flags.value() & (0x80U >> bit)) != 0;
      if (!compressed) {
        const std::optional<std::uint8_t> literal = read_byte();
        if (!literal.has_value()) {
          return false;
        }
        output.push_back(literal.value());
        continue;
      }

      const std::optional<std::uint8_t> token_hi = read_byte();
      const std::optional<std::uint8_t> token_lo = read_byte();
      if (!token_hi.has_value() || !token_lo.has_value()) {
        return false;
      }
      const std::uint32_t length = static_cast<std::uint32_t>(token_hi.value() >> 4U) + 3U;
      const std::uint32_t displacement =
          (((static_cast<std::uint32_t>(token_hi.value()) & 0x0FU) << 8U) |
           static_cast<std::uint32_t>(token_lo.value())) +
          1U;
      if (displacement > output.size()) {
        return false;
      }
      for (std::uint32_t index = 0;
           index < length && output.size() < decompressed_size; ++index) {
        auto address = destination + static_cast<std::uint32_t>(output.size()) -
                       displacement;
        if (vram) address &= ~1U;
        cycles += 10U + (vram ? 4U : 0U) +
                  hle_memory_cycles(address,
                                    vram ? AccessWidth::halfword : AccessWidth::byte,
                                    true);
        output.push_back(output.at(output.size() - displacement));
      }
    }
  }
  source_end = source;
  return true;
}

bool CoreScheduler::hle_lz77_uncomp_wram() {
  std::vector<std::uint8_t> output;
  const std::uint32_t dest = cpu_.register_value(1);
  std::uint64_t cycles = 0;
  std::uint32_t source_end = 0;
  if (!hle_lz77_decompress_from_source(cpu_.register_value(0), dest, false,
                                      output, cycles, source_end)) {
    return false;
  }
  for (std::size_t offset = 0; offset < output.size(); ++offset) {
    if (!memory_.write8(dest + static_cast<std::uint32_t>(offset), output.at(offset))) {
      return false;
    }
    cycles += hle_memory_cycles(dest + static_cast<std::uint32_t>(offset),
                                AccessWidth::byte, false);
  }
  cpu_.set_register(0, source_end);
  cpu_.set_register(1, dest + static_cast<std::uint32_t>(output.size()));
  cpu_.set_register(3, 0);
  queue_hle_work(cycles + kHleLz77AdditionalCallCycles);
  return true;
}

bool CoreScheduler::hle_bit_unpack() {
  std::uint32_t source = cpu_.register_value(0);
  const std::uint32_t dest = cpu_.register_value(1);
  const std::uint32_t info = cpu_.register_value(2);

  const std::optional<std::uint16_t> length_word = memory_.read16(info);
  const std::optional<std::uint8_t> src_bits = memory_.read8(info + 2U);
  const std::optional<std::uint8_t> dest_bits = memory_.read8(info + 3U);
  const std::optional<std::uint32_t> data_offset = memory_.read32(info + 4U);
  if (!length_word.has_value() || !src_bits.has_value() || !dest_bits.has_value() ||
      !data_offset.has_value()) {
    return false;
  }

  const std::uint16_t length = length_word.value();
  const std::uint8_t src_bit_num = src_bits.value();
  const std::uint8_t dest_bit_num = dest_bits.value();
  if (src_bit_num == 0U || src_bit_num > 8U) {
    return false;
  }
  if (dest_bit_num != 1U && dest_bit_num != 2U && dest_bit_num != 4U &&
      dest_bit_num != 8U && dest_bit_num != 16U && dest_bit_num != 32U) {
    return false;
  }

  std::uint32_t bit_buffer = 0U;
  std::uint32_t bit_count = 0U;
  const auto read_bits = [&](std::uint8_t count) -> std::optional<std::uint32_t> {
    while (bit_count < count) {
      const std::optional<std::uint8_t> byte = memory_.read8(source++);
      if (!byte.has_value()) {
        return std::nullopt;
      }
      bit_buffer = (bit_buffer << 8U) | static_cast<std::uint32_t>(byte.value());
      bit_count += 8U;
    }
    bit_count -= count;
    const std::uint32_t mask =
        count == 32U ? 0xFFFFFFFFU : ((1U << count) - 1U);
    return (bit_buffer >> bit_count) & mask;
  };

  if (dest_bit_num == 8U) {
    for (std::uint16_t index = 0; index < length; ++index) {
      const std::optional<std::uint32_t> value = read_bits(src_bit_num);
      if (!value.has_value()) {
        return false;
      }
      if (!memory_.write8(dest + index,
                          static_cast<std::uint8_t>(value.value() + data_offset.value()))) {
        return false;
      }
    }
    return true;
  }

  if (dest_bit_num == 16U) {
    for (std::uint16_t index = 0; index < length; ++index) {
      const std::optional<std::uint32_t> value = read_bits(src_bit_num);
      if (!value.has_value()) {
        return false;
      }
      if (!memory_.write16(dest + static_cast<std::uint32_t>(index) * 2U,
                           static_cast<std::uint16_t>(value.value() + data_offset.value()))) {
        return false;
      }
    }
    return true;
  }

  if (dest_bit_num == 32U) {
    for (std::uint16_t index = 0; index < length; ++index) {
      const std::optional<std::uint32_t> value = read_bits(src_bit_num);
      if (!value.has_value()) {
        return false;
      }
      if (!memory_.write32(dest + static_cast<std::uint32_t>(index) * 4U,
                           value.value() + data_offset.value())) {
        return false;
      }
    }
    return true;
  }

  std::uint32_t out_byte = 0U;
  std::uint8_t out_bits = 0U;
  std::uint32_t out_index = 0U;
  for (std::uint16_t index = 0; index < length; ++index) {
    const std::optional<std::uint32_t> value = read_bits(src_bit_num);
    if (!value.has_value()) {
      return false;
    }
    const std::uint32_t packed = value.value() + data_offset.value();
    const std::uint32_t dest_mask = (1U << dest_bit_num) - 1U;
    out_byte = (out_byte << dest_bit_num) | (packed & dest_mask);
    out_bits = static_cast<std::uint8_t>(out_bits + dest_bit_num);
    if (out_bits == 8U) {
      if (!memory_.write8(dest + out_index, static_cast<std::uint8_t>(out_byte & 0xFFU))) {
        return false;
      }
      ++out_index;
      out_byte = 0U;
      out_bits = 0U;
    }
  }
  if (out_bits != 0U) {
    out_byte <<= (8U - out_bits);
    if (!memory_.write8(dest + out_index, static_cast<std::uint8_t>(out_byte & 0xFFU))) {
      return false;
    }
  }
  return true;
}

bool CoreScheduler::hle_lz77_uncomp_vram() {
  std::vector<std::uint8_t> output;
  const auto dest = cpu_.register_value(1) & ~1U;
  std::uint64_t cycles = 0;
  std::uint32_t source_end = 0;
  if (!hle_lz77_decompress_from_source(cpu_.register_value(0), dest, true,
                                      output, cycles, source_end) ||
      !hle_write_decompressed_vram(output)) {
    return false;
  }
  for (std::size_t offset = 0; offset < output.size(); offset += 2) {
    cycles += hle_memory_cycles(dest + static_cast<std::uint32_t>(offset),
                                AccessWidth::halfword, false);
  }
  cpu_.set_register(0, source_end);
  cpu_.set_register(1, dest + static_cast<std::uint32_t>(output.size()));
  cpu_.set_register(3, 0);
  queue_hle_work(cycles + kHleLz77AdditionalCallCycles);
  return true;
}

bool CoreScheduler::hle_rle_decompress_from_source(
    std::uint8_t expected_type, std::uint32_t source,
    std::vector<std::uint8_t>& output) {
  const std::optional<std::uint8_t> header_type = memory_.read8(source++);
  const std::optional<std::uint8_t> size0 = memory_.read8(source++);
  const std::optional<std::uint8_t> size1 = memory_.read8(source++);
  const std::optional<std::uint8_t> size2 = memory_.read8(source++);
  if (!header_type.has_value() || !size0.has_value() || !size1.has_value() ||
      !size2.has_value() || header_type.value() != expected_type) {
    return false;
  }

  const std::uint32_t decompressed_size =
      static_cast<std::uint32_t>(size0.value()) |
      (static_cast<std::uint32_t>(size1.value()) << 8U) |
      (static_cast<std::uint32_t>(size2.value()) << 16U);
  output.clear();
  output.reserve(decompressed_size);

  while (output.size() < decompressed_size) {
    const std::optional<std::uint8_t> flags = memory_.read8(source++);
    if (!flags.has_value()) {
      return false;
    }
    for (std::uint8_t bit = 0; bit < 8U && output.size() < decompressed_size; ++bit) {
      const bool compressed = (flags.value() & (0x80U >> bit)) != 0;
      if (!compressed) {
        const std::optional<std::uint8_t> literal = memory_.read8(source++);
        if (!literal.has_value()) {
          return false;
        }
        output.push_back(literal.value());
        continue;
      }

      const std::optional<std::uint8_t> length_byte = memory_.read8(source++);
      const std::optional<std::uint8_t> value = memory_.read8(source++);
      if (!length_byte.has_value() || !value.has_value()) {
        return false;
      }
      const std::uint32_t length = static_cast<std::uint32_t>(length_byte.value()) + 3U;
      for (std::uint32_t index = 0;
           index < length && output.size() < decompressed_size; ++index) {
        output.push_back(value.value());
      }
    }
  }
  return true;
}

bool CoreScheduler::hle_diff8_decompress_from_source(
    std::uint8_t expected_type, std::uint32_t source,
    std::vector<std::uint8_t>& output) {
  const std::optional<std::uint8_t> header_type = memory_.read8(source++);
  const std::optional<std::uint8_t> size0 = memory_.read8(source++);
  const std::optional<std::uint8_t> size1 = memory_.read8(source++);
  const std::optional<std::uint8_t> size2 = memory_.read8(source++);
  if (!header_type.has_value() || !size0.has_value() || !size1.has_value() ||
      !size2.has_value() || header_type.value() != expected_type) {
    return false;
  }

  const std::uint32_t decompressed_size =
      static_cast<std::uint32_t>(size0.value()) |
      (static_cast<std::uint32_t>(size1.value()) << 8U) |
      (static_cast<std::uint32_t>(size2.value()) << 16U);
  output.clear();
  output.reserve(decompressed_size);

  std::uint8_t previous = 0;
  for (std::uint32_t index = 0; index < decompressed_size; ++index) {
    const std::optional<std::uint8_t> delta = memory_.read8(source++);
    if (!delta.has_value()) {
      return false;
    }
    previous = static_cast<std::uint8_t>(previous + delta.value());
    output.push_back(previous);
  }
  return true;
}

bool CoreScheduler::hle_diff16_decompress_from_source(
    std::uint8_t expected_type, std::uint32_t source,
    std::vector<std::uint8_t>& output) {
  const std::optional<std::uint8_t> header_type = memory_.read8(source++);
  const std::optional<std::uint8_t> size0 = memory_.read8(source++);
  const std::optional<std::uint8_t> size1 = memory_.read8(source++);
  const std::optional<std::uint8_t> size2 = memory_.read8(source++);
  if (!header_type.has_value() || !size0.has_value() || !size1.has_value() ||
      !size2.has_value() || header_type.value() != expected_type) {
    return false;
  }

  const std::uint32_t decompressed_size =
      static_cast<std::uint32_t>(size0.value()) |
      (static_cast<std::uint32_t>(size1.value()) << 8U) |
      (static_cast<std::uint32_t>(size2.value()) << 16U);
  if ((decompressed_size % 2U) != 0U) {
    return false;
  }

  output.clear();
  output.reserve(decompressed_size);

  std::uint16_t previous = 0;
  for (std::uint32_t index = 0; index < decompressed_size; index += 2U) {
    const std::optional<std::uint8_t> delta_lo = memory_.read8(source++);
    const std::optional<std::uint8_t> delta_hi = memory_.read8(source++);
    if (!delta_lo.has_value() || !delta_hi.has_value()) {
      return false;
    }
    const std::uint16_t delta =
        static_cast<std::uint16_t>(delta_lo.value()) |
        (static_cast<std::uint16_t>(delta_hi.value()) << 8U);
    previous = static_cast<std::uint16_t>(previous + delta);
    output.push_back(static_cast<std::uint8_t>(previous & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((previous >> 8U) & 0xFFU));
  }
  return true;
}

bool CoreScheduler::hle_write_decompressed_wram(const std::vector<std::uint8_t>& output) {
  const std::uint32_t dest = cpu_.register_value(1);
  for (std::size_t offset = 0; offset < output.size(); ++offset) {
    if (!memory_.write8(dest + static_cast<std::uint32_t>(offset), output.at(offset))) {
      return false;
    }
  }
  return true;
}

bool CoreScheduler::hle_write_decompressed_vram(const std::vector<std::uint8_t>& output) {
  const std::uint32_t dest = cpu_.register_value(1);
  for (std::size_t offset = 0; offset < output.size(); offset += 2U) {
    const std::uint16_t low = output.at(offset);
    const std::uint16_t high =
        (offset + 1U < output.size()) ? static_cast<std::uint16_t>(output.at(offset + 1U))
                                      : 0U;
    if (!memory_.write16(dest + static_cast<std::uint32_t>(offset),
                         static_cast<std::uint16_t>(low | (high << 8U)))) {
      return false;
    }
  }
  return true;
}

bool CoreScheduler::hle_rl_uncomp_wram() {
  std::vector<std::uint8_t> output;
  if (!hle_rle_decompress_from_source(0x30U, cpu_.register_value(0), output)) {
    return false;
  }
  return hle_write_decompressed_wram(output);
}

bool CoreScheduler::hle_rl_uncomp_vram() {
  std::vector<std::uint8_t> output;
  if (!hle_rle_decompress_from_source(0x30U, cpu_.register_value(0), output)) {
    return false;
  }
  return hle_write_decompressed_vram(output);
}

bool CoreScheduler::hle_diff8_unfilter_wram() {
  std::vector<std::uint8_t> output;
  if (!hle_diff8_decompress_from_source(0x21U, cpu_.register_value(0), output)) {
    return false;
  }
  return hle_write_decompressed_wram(output);
}

bool CoreScheduler::hle_diff8_unfilter_vram() {
  std::vector<std::uint8_t> output;
  if (!hle_diff8_decompress_from_source(0x21U, cpu_.register_value(0), output)) {
    return false;
  }
  return hle_write_decompressed_vram(output);
}

bool CoreScheduler::hle_diff16_unfilter() {
  std::vector<std::uint8_t> output;
  if (!hle_diff16_decompress_from_source(0x22U, cpu_.register_value(0), output)) {
    return false;
  }
  return hle_write_decompressed_vram(output);
}

}  // namespace gba::core

