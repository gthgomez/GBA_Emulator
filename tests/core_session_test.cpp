#include "gba/core/core_session.hpp"
#include "gba/core/rewind_history.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "test_helpers.hpp"

int main() {
  using gba::core::Arm7tdmi;
  using gba::core::BiosExecutionMode;
  using gba::core::CoreRunStopReason;
  using gba::core::CoreSession;
  using gba::core::ExecuteStatus;
  using gba::core::GamePakSaveType;
  using gba::core::InterruptSource;
  using gba::core::IoRegisters;
  using gba::core::PpuTiming;

  constexpr std::uint32_t kProgramBase = 0x08000000U;
  constexpr std::uint32_t kAddR0R0Imm1 = 0xE2800001U;
  constexpr std::uint32_t kBranchBackOneInstruction = 0xEAFFFFFDU;
  constexpr std::uint32_t kMovR0IoBase = 0xE3A00301U;
  constexpr std::uint32_t kStrR0Ime = 0xE5800208U;
  constexpr std::uint32_t kLdrR2R1Imm0 = 0xE5912000U;
  constexpr std::uint32_t kStrR5R4Imm0 = 0xE5845000U;
  constexpr std::uint32_t kArmSwiDiv = 0xEF060000U;
  constexpr std::uint32_t kArmSwiArcTan = 0xEF090000U;
  constexpr std::uint32_t kArmSwiArcTan2 = 0xEF0A0000U;
  constexpr std::uint16_t kThumbSwiHalt = 0xDF02U;
  constexpr std::uint16_t kHblankIrqBit =
      static_cast<std::uint16_t>(1U << static_cast<std::uint8_t>(InterruptSource::hblank));

  for (const std::size_t size : {16U << 20, (16U << 20) + 2U, 32U << 20}) {
    auto live = std::make_unique<CoreSession>();
    gba::core::RewindHistory history;
    std::vector<std::uint8_t> image(size);
    image.back() = 0xA5;
    expect(!history.capture(*live), "cannot rewind without a cartridge");
    expect(live->memory().load_game_pak_rom(image) &&
               live->memory().configure_game_pak_save(GamePakSaveType::flash128k),
           "load large cartridge with 128 KiB Flash");
    expect(live->memory().read8(kProgramBase + size - 1) == 0xA5,
           "last cartridge byte is visible");
    for (unsigned i = 0; i < 15; ++i) {
      expect(live->set_input_mask(i) && history.capture(*live), "capture gameplay input");
      expect(history.count() <= 12 && history.bytes() <= 8U * 1024U * 1024U,
             "history remains bounded");
    }
    const auto target = live->state_hash();
    expect(history.count() == 12 && !history.restore(*live, 13) &&
               !history.restore(*live, 0), "reject invalid point indices");
    expect(live->set_input_mask(24) && history.capture(*live) &&
               history.restore(*live, 2) && history.count() == 10 &&
               live->state_hash() == target, "restore exact state and discard future");
    expect(live->set_input_mask(42) && history.capture(*live) &&
               live->set_input_mask(0) && history.restore(*live, 1) &&
               live->keypad().pressed_mask() == 42, "input on new branch");
    expect(live->memory().configure_game_pak_save(GamePakSaveType::sram32k) &&
               !history.restore(*live, 1), "reject changed protocol");
    image.back() ^= 1;
    expect(live->memory().load_game_pak_rom(image) &&
               live->memory().configure_game_pak_save(GamePakSaveType::flash128k) &&
               !history.restore(*live, 1) && history.count() == 10 &&
               live->memory().read8(kProgramBase + size - 1) == 0xA4,
           "reject different cartridge without mutation");
    expect(history.capture(*live) && history.count() == 1, "drop stale cartridge history");
    history.clear();
    expect(!history.count() && !history.bytes(), "release retained storage");
  }

  CoreSession session;
  expect(session.state_hash() == session.state_hash(), "state hash is stable");
  expect(session.memory().configure_game_pak_save(GamePakSaveType::sram32k),
         "session exposes save backing API");
  expect(session.memory().write8(0x0E000000, 0x42),
         "session save backing writes through memory bus");
  const std::uint64_t with_save_hash = session.state_hash();
  expect(session.memory().write8(0x0E000000, 0x43),
         "changing save backing mutates session state");
  expect(session.state_hash() != with_save_hash, "state hash includes save backing");

  session.reset();
  std::vector<std::uint8_t> rom(256);
  write_word(rom, 0, kAddR0R0Imm1);
  write_word(rom, 4, kBranchBackOneInstruction);
  expect(session.memory().load_game_pak_rom(rom), "session loads explicit ROM bytes");
  session.waitcnt().write_control(gba::core::WaitStateControl::kStandardGamePakSetting);
  session.cpu().set_register(Arm7tdmi::kPc, kProgramBase);

  const gba::core::CoreSchedulerFetchStepResult first = session.step();
  expect(!first.fetch_failed, "session step fetches through owned scheduler");
  expect(first.step->cpu_step.status == ExecuteStatus::executed,
         "session step executes instruction");
  expect(session.cpu().register_value(0) == 1, "session step mutates owned CPU");
  const gba::core::CoreSessionState saved = session.save_state();
  const std::uint64_t saved_hash = session.state_hash();

  const gba::core::CoreSchedulerRunResult run_a = session.run(8);
  expect(run_a.stop_reason == CoreRunStopReason::max_steps,
         "session run reaches max-steps stop");
  const std::uint64_t after_a = session.state_hash();

  session.load_state(saved);
  expect(session.state_hash() == saved_hash, "state restore returns exact hash");
  const gba::core::CoreSchedulerRunResult run_b = session.run(8);
  expect(run_b.stop_reason == CoreRunStopReason::max_steps,
         "restored session run reaches max-steps stop");
  expect(session.state_hash() == after_a,
         "save/restore/run determinism produces identical final hash");
  expect(run_a.final_pc == run_b.final_pc, "restored run preserves final PC");
  expect(run_a.scheduler_cycles == run_b.scheduler_cycles,
         "restored run preserves scheduler-cycle result");

  CoreSession peer;
  expect(peer.memory().load_game_pak_rom(rom), "peer loads same explicit ROM bytes");
  peer.waitcnt().write_control(gba::core::WaitStateControl::kStandardGamePakSetting);
  peer.cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  [[maybe_unused]] const gba::core::CoreSchedulerRunResult peer_run = peer.run(9);
  expect(peer.state_hash() == after_a,
         "fresh peer with same inputs reaches same deterministic hash");

  CoreSession io_session;
  std::vector<std::uint8_t> io_rom(256);
  write_word(io_rom, 0, kMovR0IoBase);
  write_word(io_rom, 4, kStrR0Ime);
  expect(io_session.memory().load_game_pak_rom(io_rom),
         "IO-routing session loads explicit ROM bytes");
  expect(io_session.io().write16(IoRegisters::kIme, 1),
         "IO-routing test seeds IME before CPU store");
  io_session.cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  const gba::core::CoreSchedulerRunResult io_run = io_session.run(2);
  expect(io_run.stop_reason == CoreRunStopReason::max_steps,
         "CoreSession CPU stores can route through IO registers");
  expect(io_run.executed_steps == 2, "IO-routing program executes both instructions");
  const std::optional<std::uint16_t> ime_after = io_session.io().read16(IoRegisters::kIme);
  expect(ime_after.has_value() && ime_after.value() == 0,
         "CoreSession IO callback updates IME through MemoryBus");

  auto timer_phase_session = std::make_unique<CoreSession>();
  timer_phase_session->timers().write_reload(0, 0);
  timer_phase_session->timers().write_control(0, 0x0080);
  timer_phase_session->cpu().set_register(1, IoRegisters::kTimerBase);
  const gba::core::CoreSchedulerStepResult timer_load =
      timer_phase_session->scheduler().step_arm(kLdrR2R1Imm0);
  expect(timer_load.cpu_step.status == ExecuteStatus::executed,
         "timer IO phase fixture executes ARM LDR");
  expect(timer_load.devices.cycles == timer_load.cpu_step.elapsed_cycles,
         "timer IO phase fixture preserves total device cycle accounting");
  expect((timer_phase_session->cpu().register_value(2) & 0xFFFFU) == 3,
         "timer IO reads sample at the load data phase");

  auto timer_store_session = std::make_unique<CoreSession>();
  timer_store_session->cpu().set_register(4, IoRegisters::kTimerBase);
  timer_store_session->cpu().set_register(5, 0x00800000U);
  const gba::core::CoreSchedulerStepResult timer_store =
      timer_store_session->scheduler().step_arm(kStrR5R4Imm0);
  expect(timer_store.cpu_step.status == ExecuteStatus::executed,
         "timer IO store fixture executes ARM STR");
  expect(timer_store_session->timers().enabled(0),
         "timer IO store enables timer0 through CoreSession callbacks");
  expect(timer_store_session->timers().counter(0) == 0,
         "timer IO store loads timer0 reload value without ticking immediately");
  const gba::core::CoreSchedulerStepResult timer_store_tick_1 =
      timer_store_session->scheduler().step_arm(kAddR0R0Imm1);
  expect(timer_store_tick_1.cpu_step.status == ExecuteStatus::executed,
         "timer IO store delayed-start tick fixture executes first ARM ADD");
  expect(timer_store_session->timers().counter(0) == 1,
         "timer IO store starts timer0 after the one-cycle enable delay");
  const gba::core::CoreSchedulerStepResult timer_store_tick_2 =
      timer_store_session->scheduler().step_arm(kAddR0R0Imm1);
  expect(timer_store_tick_2.cpu_step.status == ExecuteStatus::executed,
         "timer IO store delayed-start tick fixture executes second ARM ADD");
  expect(timer_store_session->timers().counter(0) == 2,
         "timer IO store continues ticking after the delayed start");

  auto timer_word_store_session = std::make_unique<CoreSession>();
  timer_word_store_session->cpu().set_register(4, IoRegisters::kTimerBase);
  timer_word_store_session->cpu().set_register(5, 0x00C3FFEEU);
  const gba::core::CoreSchedulerStepResult timer_word_store =
      timer_word_store_session->scheduler().step_arm(kStrR5R4Imm0);
  expect(timer_word_store.cpu_step.status == ExecuteStatus::executed,
         "timer IO word-store fixture executes ARM STR");
  expect(timer_word_store_session->timers().reload(0) == 0xFFEE,
         "timer IO word store writes timer0 reload before control");
  expect(timer_word_store_session->timers().counter(0) == 0xFFEE,
         "timer IO word store enables timer0 with the new reload value");
  expect(timer_word_store_session->timers().control(0) == 0x00C3,
         "timer IO word store writes timer0 control after reload");

  auto irq_hle = std::make_unique<CoreSession>();
  irq_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> irq_rom(256);
  write_word(irq_rom, 0x40, kAddR0R0Imm1);
  expect(irq_hle->memory().load_game_pak_rom(irq_rom), "IRQ-HLE ROM loads");
  expect(irq_hle->memory().write32(0x03007FFC, 0x08000040),
         "IRQ-HLE fixture seeds libgba-style handler pointer");
  expect(irq_hle->cpu().set_cpsr(0x00000092), "IRQ-HLE fixture enters IRQ mode");
  irq_hle->cpu().set_register(Arm7tdmi::kPc, 0x00000018);
  const gba::core::CoreSchedulerFetchStepResult irq_dispatch = irq_hle->step();
  expect(!irq_dispatch.fetch_failed, "IRQ-HLE dispatch does not fetch BIOS bytes");
  expect(irq_dispatch.step->cpu_step.status == ExecuteStatus::executed,
         "IRQ-HLE dispatch reports executed");
  expect(irq_dispatch.step->cpu_step.elapsed_cycles == 21,
         "IRQ-HLE dispatch accounts for BIOS vector dispatch latency");
  expect(irq_hle->cpu().register_value(Arm7tdmi::kPc) == 0x08000040,
         "IRQ-HLE dispatch jumps to user IRQ handler pointer");

  auto hblank_halt_before = std::make_unique<CoreSession>();
  hblank_halt_before->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> halt_rom(256);
  halt_rom.at(0) = static_cast<std::uint8_t>(kThumbSwiHalt & 0xFFU);
  halt_rom.at(1) = static_cast<std::uint8_t>((kThumbSwiHalt >> 8U) & 0xFFU);
  expect(hblank_halt_before->memory().load_game_pak_rom(halt_rom),
         "HBlank Halt-HLE ROM loads");
  expect(hblank_halt_before->cpu().set_cpsr(0x00000030),
         "HBlank Halt-HLE fixture enters Thumb system mode");
  hblank_halt_before->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  hblank_halt_before->interrupts().write_interrupt_enable(kHblankIrqBit);
  hblank_halt_before->interrupts().write_ime(1);
  hblank_halt_before->ppu().tick(static_cast<std::uint32_t>(PpuTiming::kCyclesPerLine) *
                                     PpuTiming::kVisibleLines +
                                 PpuTiming::kVisibleCycles - 1U,
                                 hblank_halt_before->interrupts());
  hblank_halt_before->ppu().write_dispstat(0x0010);
  // S3: deterministic core must not read env vars — diagnostics flow through
  // the injectable trace sink instead of GBA_DEBUG_HALT.
  std::vector<std::string> halt_traces;
  hblank_halt_before->scheduler().set_debug_trace_sink(
      [&halt_traces](const char* message) { halt_traces.emplace_back(message); });
  const gba::core::CoreSchedulerFetchStepResult hblank_halt_before_step =
      hblank_halt_before->step();
  expect(hblank_halt_before_step.step->cpu_step.status == ExecuteStatus::executed,
         "HBlank Halt-HLE before event executes");
  expect(hblank_halt_before->scheduler().halted() && !hblank_halt_before_step.step->irq_serviced,
         "Halt suspends the CPU before the enabled peripheral edge");
  const auto wake = hblank_halt_before->step();
  expect(wake.step && wake.step->irq_serviced && !wake.instruction &&
             hblank_halt_before->ppu().line_cycle() == PpuTiming::kHblankFlagCycles + 1 &&
             hblank_halt_before->cpu().register_value(Arm7tdmi::kPc) == 0x18,
         "Halt wakes one cycle after the HBlank request and vectors without a guest fetch");
  expect(!halt_traces.empty() && halt_traces.front().find("HALT entry") == 0,
         "debug trace sink receives Halt entry diagnostics");

  // A save taken at the vector must preserve the suspended Halt return.
  expect(hblank_halt_before->memory().write32(0x03007FFC, 0x03000000) &&
             hblank_halt_before->memory().write32(0x03000000, 0xE12FFF1E),
         "seed a BX LR handler in IWRAM");
  auto resumed = std::make_unique<CoreSession>();
  resumed->load_state(hblank_halt_before->save_state());
  resumed->interrupts().write_interrupt_flags(kHblankIrqBit);
  const auto dispatch = resumed->step();
  expect(dispatch.step && !dispatch.instruction &&
             resumed->cpu().register_value(Arm7tdmi::kPc) == 0x03000000,
         "restored wake dispatches the IRQ before resuming Halt");
  expect(resumed->step().instruction == 0xE12FFF1EU, "execute the guest IRQ handler");
  const auto irq_return = resumed->step();
  expect(irq_return.step && !irq_return.instruction &&
             resumed->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 2,
         "IRQ returns to the suspended Thumb caller");
  const auto epilogue = resumed->step();
  expect(epilogue.step && !epilogue.instruction &&
             epilogue.step->cpu_step.elapsed_cycles == 31 &&
             resumed->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 2,
         "IRQ register restoration and Halt return complete before guest fetch");

  auto hblank_halt_pending = std::make_unique<CoreSession>();
  hblank_halt_pending->bios().set_mode(BiosExecutionMode::hle);
  expect(hblank_halt_pending->memory().load_game_pak_rom(halt_rom),
         "pending HBlank Halt-HLE ROM loads");
  expect(hblank_halt_pending->cpu().set_cpsr(0x00000030),
         "pending HBlank Halt-HLE fixture enters Thumb system mode");
  hblank_halt_pending->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  hblank_halt_pending->interrupts().write_interrupt_enable(kHblankIrqBit);
  hblank_halt_pending->interrupts().write_ime(1);
  hblank_halt_pending->ppu().tick(static_cast<std::uint32_t>(PpuTiming::kCyclesPerLine) *
                                      PpuTiming::kVisibleLines +
                                  PpuTiming::kVisibleCycles,
                                  hblank_halt_pending->interrupts());
  hblank_halt_pending->interrupts().request(InterruptSource::hblank);
  const gba::core::CoreSchedulerFetchStepResult hblank_halt_pending_step =
      hblank_halt_pending->step();
  expect(hblank_halt_pending_step.step && hblank_halt_pending->scheduler().halted(),
         "an already pending interrupt still goes through the Halt wake transition");
  const auto pending_wake = hblank_halt_pending->step();
  expect(pending_wake.step && pending_wake.step->irq_serviced && !pending_wake.instruction &&
             pending_wake.step->cpu_step.elapsed_cycles == 1 &&
             !hblank_halt_pending->scheduler().halted() &&
             hblank_halt_pending->cpu().register_value(Arm7tdmi::kPc) == 0x18 &&
             hblank_halt_pending->ppu().line_cycle() < PpuTiming::kHblankFlagCycles,
         "an already pending enabled IRQ wakes and vectors before another HBlank");

  auto masked_halt = std::make_unique<CoreSession>();
  masked_halt->configure_for_game_boot();
  masked_halt->scheduler().halt_until_interrupt();
  const auto frozen_pc = masked_halt->cpu().register_value(Arm7tdmi::kPc);
  auto idle = masked_halt->step();
  expect(idle.step && !idle.instruction && masked_halt->scheduler().halted() &&
             masked_halt->scheduler().scheduler_cycles() == PpuTiming::kCyclesPerFrame &&
             masked_halt->cpu().register_value(Arm7tdmi::kPc) == frozen_pc,
         "disabled sources yield a complete host frame without executing guest code");
  masked_halt->interrupts().write_interrupt_enable(1);
  masked_halt->interrupts().write_ime(0);
  masked_halt->interrupts().request(InterruptSource::vblank);
  idle = masked_halt->step();
  expect(idle.step && !idle.step->irq_serviced && !masked_halt->scheduler().halted() &&
             masked_halt->cpu().register_value(Arm7tdmi::kPc) == frozen_pc,
         "IME masks exception entry independently from halt wakeup");

  // A masked VBlank request separates raw wake time from guest IRQ handling.
  constexpr std::uint32_t halt_caller = 0x03000000;
  expect(masked_halt->memory().write32(halt_caller, 0xEF020000U),
         "seed an ARM Halt SWI in IWRAM");
  expect(masked_halt->memory().write32(halt_caller + 4, kAddR0R0Imm1),
         "seed the first instruction after Halt");
  masked_halt->cpu().set_register(Arm7tdmi::kPc, halt_caller);
  masked_halt->interrupts().write_interrupt_flags(1);
  expect(masked_halt->step().instruction == 0xEF020000U &&
             masked_halt->scheduler().halted(), "BIOS Halt suspends the caller");
  masked_halt->interrupts().request(InterruptSource::vblank);
  const auto request_cycle = masked_halt->scheduler().scheduler_cycles();
  const auto masked_wake = masked_halt->step();
  expect(masked_wake.step && !masked_wake.step->irq_serviced && !masked_wake.instruction &&
             masked_wake.step->cpu_step.elapsed_cycles == 1 &&
             masked_halt->scheduler().scheduler_cycles() == request_cycle + 1 &&
             masked_halt->cpu().register_value(Arm7tdmi::kPc) == halt_caller + 4,
         "an IME-masked wake advances one device cycle before fetching the caller");
  const auto halt_return = masked_halt->step();
  expect(halt_return.step && !halt_return.instruction &&
             halt_return.step->cpu_step.elapsed_cycles == 23 &&
             masked_halt->scheduler().scheduler_cycles() == request_cycle + 24 &&
             masked_halt->cpu().register_value(Arm7tdmi::kPc) == halt_caller + 4,
         "masked wake charges the SWI epilogue without an IRQ register restore");
  expect(masked_halt->step().instruction == kAddR0R0Imm1,
         "post-Halt guest instruction executes once the BIOS has returned");

  // Clock and wake edges stay separate from the BIOS return estimate.
  for (const bool call_bios : {false, true}) {
    for (const bool ime : {false, true}) {
      auto serial = std::make_unique<CoreSession>();
      serial->configure_for_game_boot();
      serial->interrupts().write_interrupt_enable(1U << 7);
      serial->interrupts().write_ime(ime);
      expect(serial->memory().write32(halt_caller, 0xEF020000U) &&
                 serial->memory().write32(halt_caller + 4, kAddR0R0Imm1),
             "seed serial wake caller");
      serial->cpu().set_register(Arm7tdmi::kPc, halt_caller + (call_bios ? 0U : 4U));
      expect(serial->io().write16(0x04000128, 0x4083), "start 8-bit fast serial transfer");
      if (call_bios) {
        expect(serial->step().instruction == 0xEF020000U, "call Halt during serial transfer");
      } else {
        serial->scheduler().halt_until_interrupt();
      }
      const auto serial_wake = serial->step();
      expect(serial_wake.step && serial_wake.step->irq_serviced == ime &&
                 serial->scheduler().scheduler_cycles() == 65 &&
                 serial->interrupts().requested(InterruptSource::serial) &&
                 !serial->io().sio_transfer_active(),
             "both Halt paths wake one cycle after the 64th serial clock");
      const auto saved = serial->scheduler().save_state();
      expect(saved.hle_work_frames.size() == (call_bios ? 1U : 0U),
             "raw HALTCNT never acquires a suspended BIOS return");
      if (call_bios) {
        expect(saved.hle_work_frames.back().remaining_cycles == (ime ? 40U : 23U),
               "only an IRQ-serviced serial wake carries the HLE IRQ latency");
      }
    }
  }

  {
    auto mixed = std::make_unique<CoreSession>();
    mixed->configure_for_game_boot();
    mixed->interrupts().write_interrupt_enable((1U << 7) | 1U);
    mixed->interrupts().write_ime(1);
    expect(mixed->memory().write32(halt_caller, 0xEF020000U), "seed mixed wake caller");
    mixed->cpu().set_register(Arm7tdmi::kPc, halt_caller);
    expect(mixed->step().instruction == 0xEF020000U, "enter Halt before concurrent IRQs");
    mixed->interrupts().request(InterruptSource::serial);
    mixed->interrupts().request(InterruptSource::vblank);
    const auto mixed_wake = mixed->step();
    const auto saved = mixed->scheduler().save_state();
    expect(mixed_wake.step && mixed_wake.step->irq_serviced &&
               saved.hle_work_frames.size() == 1 &&
               saved.hle_work_frames.back().remaining_cycles == 31U,
           "simultaneous enabled IRQs use a single generic Halt return");
  }

  {
    auto dma_wake = std::make_unique<CoreSession>();
    dma_wake->configure_for_game_boot();
    dma_wake->interrupts().write_interrupt_enable(1U << 8);  // DMA0 only.
    dma_wake->dma().write_source(0, 0x02000000);
    dma_wake->dma().write_destination(0, 0x03000000);
    dma_wake->dma().write_word_count(0, 1);
    dma_wake->dma().write_control(0, 0xE000);
    (void)dma_wake->scheduler().advance_devices(PpuTiming::kHblankFlagCycles - 5);
    dma_wake->scheduler().halt_until_interrupt();
    const auto wake = dma_wake->step();
    expect(wake.step && !dma_wake->scheduler().halted() &&
               wake.step->devices.triggered_dma.channels_executed == 1 &&
               dma_wake->ppu().line_cycle() ==
                   PpuTiming::kHblankFlagCycles + wake.step->devices.triggered_dma.bus_cycles + 1,
           "DMA completion wakes Halt as soon as the HBlank transfer releases the bus");
  }
  {
    auto timer_during_dma = std::make_unique<CoreSession>();
    timer_during_dma->configure_for_game_boot();
    timer_during_dma->interrupts().write_interrupt_enable(
        1U << static_cast<unsigned>(InterruptSource::timer0));
    (void)timer_during_dma->scheduler().advance_devices(PpuTiming::kHblankFlagCycles - 5);
    timer_during_dma->dma().write_source(0, 0x02000000);
    timer_during_dma->dma().write_destination(0, 0x03000000);
    timer_during_dma->dma().write_word_count(0, 64);
    timer_during_dma->dma().write_control(0, 0xA000);  // HBlank, no DMA IRQ.
    timer_during_dma->timers().write_reload(0, 0xFF80);
    timer_during_dma->timers().write_control(0, 0x00C0);  // Interrupt during the transfer.
    timer_during_dma->scheduler().halt_until_interrupt();
    const auto start = timer_during_dma->scheduler().scheduler_cycles();
    const auto wake = timer_during_dma->step();
    expect(wake.step && wake.step->devices.triggered_dma.bus_cycles > 128 &&
               timer_during_dma->scheduler().scheduler_cycles() ==
                   start + 5 + wake.step->devices.triggered_dma.bus_cycles + 1,
           "Halt returns the unused polling interval after an IRQ during unrelated DMA");
  }
  {
    auto dma_enables_irq = std::make_unique<CoreSession>();
    dma_enables_irq->configure_for_game_boot();
    dma_enables_irq->interrupts().write_interrupt_enable(0);
    dma_enables_irq->interrupts().request(InterruptSource::timer0);
    expect(dma_enables_irq->memory().write16(0x02000000, 1U << static_cast<unsigned>(InterruptSource::timer0)),
           "seed the IE value written by DMA");
    dma_enables_irq->dma().write_source(0, 0x02000000);
    dma_enables_irq->dma().write_destination(0, 0x04000200);  // IE
    dma_enables_irq->dma().write_word_count(0, 1);
    dma_enables_irq->dma().write_control(0, 0xA000);
    (void)dma_enables_irq->scheduler().advance_devices(PpuTiming::kHblankFlagCycles - 5);
    dma_enables_irq->scheduler().halt_until_interrupt();
    const auto wake = dma_enables_irq->step();
    expect(wake.step && wake.step->devices.triggered_dma.units_transferred == 1 &&
               dma_enables_irq->ppu().line_cycle() ==
                   PpuTiming::kHblankFlagCycles + wake.step->devices.triggered_dma.bus_cycles + 1,
           "a DMA write to IE can release Halt with every interrupt initially masked");
  }
  auto sound_wake = std::make_unique<CoreSession>();
  sound_wake->configure_for_game_boot();
  sound_wake->apu().write_soundcnt_x(0x0080);
  sound_wake->apu().write_soundcnt_h(0x0304);
  sound_wake->apu().write_fifo(gba::core::DirectSoundChannel::a, 0x04030201);
  sound_wake->timers().write_reload(0, 0xFFF0);
  sound_wake->timers().write_control(0, 0x00C0);
  sound_wake->interrupts().write_interrupt_enable(1U << static_cast<unsigned>(InterruptSource::timer0));
  sound_wake->interrupts().write_ime(0);
  sound_wake->scheduler().halt_until_interrupt();
  const auto timer_wake = sound_wake->step();
  expect(timer_wake.step && timer_wake.step->devices.apu_timer_events == 1 &&
             timer_wake.step->devices.last_direct_sound.fifo_a.produced &&
             timer_wake.step->devices.last_direct_sound.fifo_a.sample == 1,
         "Halt wake reports the FIFO sample produced by the timer that woke the CPU");

  // A DMA just before the LDM opcode fetch and one during its wait states
  // drive different values on an unmapped data read. Keep the bus timing
  // observable independently of any guest compiler or IRQ handler.
  for (unsigned until_hblank : {2U, 6U, 20U}) {
    auto machine = std::make_unique<CoreSession>();
    machine->configure_for_game_boot();
    auto& memory = machine->memory();
    std::vector<std::uint8_t> program(256);
    write_word(program, 0, 0xCA082000);  // movs r0,#0; ldmia r2!,{r3}
    write_word(program, 4, 0x215A46C0);  // nop; movs r1,#0x5a
    expect(memory.load_game_pak_rom(program), "load DMA open-bus probe");
    expect(machine->cpu().set_cpsr(0x30), "enter Thumb for DMA open-bus probe");
    machine->cpu().set_register(2, 0x10000000);
    machine->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
    expect(memory.write32(0x03000100, 0x12345678), "seed HBlank DMA source");
    machine->dma().write_source(3, 0x03000100);
    machine->dma().write_destination(3, 0x03000200);
    machine->dma().write_word_count(3, 1);
    machine->dma().write_control(3, 0xA400);
    (void)machine->scheduler().advance_devices(PpuTiming::kHblankFlagCycles - until_hblank);
    const auto mov = machine->step();
    expect(mov.step && mov.fetch_cycles == 4, "first ROM fetch uses default N waits");
    const auto ldm = machine->step();
    expect(ldm.step && ldm.fetch_sequential == (until_hblank != 2) &&
               ldm.fetch_cycles == (until_hblank == 2 ? 4U : 2U),
           "DMA between opcodes interrupts an unbuffered sequential fetch");
    expect(machine->cpu().register_value(2) == 0x10000004 &&
               machine->cpu().register_value(3) ==
                   (until_hblank == 6 ? 0x12345678U : 0x215A215AU),
           "only an intervening DMA drives the unmapped Thumb block load");
    expect(memory.read32(0x03000200).value_or(0) ==
               (until_hblank == 20 ? 0U : 0x12345678U),
           "HBlank DMA actually copied the source in both transfer cases");
  }

  for (const auto store : {0x7048U, 0x8008U, 0x6008U}) {
    auto machine = std::make_unique<CoreSession>();
    machine->configure_for_game_boot();
    expect(machine->cpu().set_cpsr(0x3F), "Thumb display store");
    machine->cpu().set_register(Arm7tdmi::kPc, 0x03000000);
    machine->cpu().set_register(0, store == 0x7048U ? 1U : 0x100U);
    machine->cpu().set_register(1, 0x04000000);
    (void)machine->scheduler().advance_devices(44);
    const auto step = machine->scheduler().step_thumb(store);
    expect(step.data_access && step.data_access->pre_access_cycles == 2 &&
               machine->ppu().scanline_render_control().text.enabled_at[0] == 46,
           "byte, halfword and word writes latch DISPCNT in the store data phase");
  }

  // IntrWait and VBlankIntrWait share one BIOS return path. Cartridge
  // sequential waits belong after wake, even for a return to Thumb code.
  for (const auto swi : {0xDF04U, 0xDF05U}) {
    for (const auto address : {kProgramBase, 0x03000000U}) {
      auto machine = std::make_unique<CoreSession>();
      machine->configure_for_game_boot();
      std::vector<std::uint8_t> program(256);
      write_word(program, 0, swi);
      expect(machine->memory().load_game_pak_rom(program) &&
                 machine->memory().write16(0x03000000, swi),
             "seed IntrWait return timing probe");
      expect(machine->cpu().set_cpsr(0x3F), "enter Thumb for IntrWait return timing");
      machine->cpu().set_register(Arm7tdmi::kPc, address);
      machine->cpu().set_register(0, 1);
      machine->cpu().set_register(1, 1);
      const auto wait = machine->step();
      const auto state = machine->scheduler().save_state();
      const bool cartridge = address == kProgramBase;
      expect(wait.step && state.hle_work_frames.size() == 1 &&
                 state.hle_work_frames.front().interrupt_mask == 1 &&
                 state.hle_work_frames.front().remaining_cycles == (cartridge ? 59U : 57U),
             "only the ROM return reserves the two sequential wait states");
      expect(wait.step->cpu_step.elapsed_cycles == (cartridge ? 11U : 3U),
             "the entry profile excludes reallocated return cycles");
    }
  }

  auto div_hle = std::make_unique<CoreSession>();
  div_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> swi_rom(256);
  swi_rom.at(0) = 0x06;
  swi_rom.at(1) = 0xDF;
  expect(div_hle->memory().load_game_pak_rom(swi_rom), "SWI-HLE ROM loads");
  expect(div_hle->cpu().set_cpsr(0x00000030), "SWI-HLE fixture enters Thumb user mode");
  div_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  div_hle->cpu().set_register(0, 7);
  div_hle->cpu().set_register(1, 3);
  const gba::core::CoreSchedulerFetchStepResult div_step = div_hle->step();
  expect(div_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE Div executes without trapping to BIOS vector");
  expect(div_hle->cpu().register_value(0) == 2, "SWI-HLE Div returns quotient");
  expect(div_hle->cpu().register_value(1) == 1, "SWI-HLE Div returns remainder");
  expect(div_hle->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 2,
         "SWI-HLE Div advances past Thumb SWI");

  auto arm_arctan_hle = std::make_unique<CoreSession>();
  arm_arctan_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> arm_arctan_rom(256);
  write_word(arm_arctan_rom, 0, kArmSwiArcTan);
  expect(arm_arctan_hle->memory().load_game_pak_rom(arm_arctan_rom),
         "SWI-HLE ArcTan ARM ROM loads");
  expect(arm_arctan_hle->cpu().set_cpsr(0x0000001F),
         "SWI-HLE ArcTan fixture enters ARM system mode");
  arm_arctan_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  arm_arctan_hle->cpu().set_register(0, 0);
  arm_arctan_hle->cpu().set_register(2, kArmSwiArcTan);
  const gba::core::CoreSchedulerFetchStepResult arctan_step = arm_arctan_hle->step();
  expect(arctan_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE ArcTan ARM executes without trapping to BIOS vector");
  expect(arm_arctan_hle->cpu().register_value(0) == 0,
         "SWI-HLE ArcTan zero returns zero");
  expect(arm_arctan_hle->cpu().register_value(1) == 0,
         "SWI-HLE ArcTan zero leaves polynomial scratch at zero");
  expect(arm_arctan_hle->cpu().register_value(2) == kArmSwiArcTan,
         "SWI-HLE ArcTan preserves r2 scratch instruction");
  expect(arm_arctan_hle->cpu().register_value(3) == 0xA2F9,
         "SWI-HLE ArcTan writes BIOS polynomial factor scratch");
  expect(arm_arctan_hle->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 4,
         "SWI-HLE ArcTan advances past ARM SWI");

  auto arm_arctan2_hle = std::make_unique<CoreSession>();
  arm_arctan2_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> arm_arctan2_rom(256);
  write_word(arm_arctan2_rom, 0, kArmSwiArcTan2);
  expect(arm_arctan2_hle->memory().load_game_pak_rom(arm_arctan2_rom),
         "SWI-HLE ArcTan2 ARM ROM loads");
  expect(arm_arctan2_hle->cpu().set_cpsr(0x0000001F),
         "SWI-HLE ArcTan2 fixture enters ARM system mode");
  arm_arctan2_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  arm_arctan2_hle->cpu().set_register(0, 1);
  arm_arctan2_hle->cpu().set_register(1, 1);
  arm_arctan2_hle->cpu().set_register(2, kArmSwiArcTan2);
  const gba::core::CoreSchedulerFetchStepResult arctan2_step = arm_arctan2_hle->step();
  expect(arctan2_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE ArcTan2 ARM executes without trapping to BIOS vector");
  expect(arm_arctan2_hle->cpu().register_value(0) == 0x2000,
         "SWI-HLE ArcTan2 1,1 returns eighth-turn angle");
  expect(arm_arctan2_hle->cpu().register_value(1) == 0xFFFFC000,
         "SWI-HLE ArcTan2 preserves BIOS ArcTan scratch");
  expect(arm_arctan2_hle->cpu().register_value(2) == kArmSwiArcTan2,
         "SWI-HLE ArcTan2 preserves r2 scratch instruction");
  expect(arm_arctan2_hle->cpu().register_value(3) == 0x170,
         "SWI-HLE ArcTan2 writes BIOS scratch r3");
  expect(arm_arctan2_hle->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 4,
         "SWI-HLE ArcTan2 advances past ARM SWI");

  auto arm_div_zero_hle = std::make_unique<CoreSession>();
  arm_div_zero_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> arm_div_rom(256);
  write_word(arm_div_rom, 0, kArmSwiDiv);
  expect(arm_div_zero_hle->memory().load_game_pak_rom(arm_div_rom),
         "SWI-HLE Div ARM ROM loads");
  expect(arm_div_zero_hle->cpu().set_cpsr(0x0000001F),
         "SWI-HLE Div fixture enters ARM system mode");
  arm_div_zero_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  arm_div_zero_hle->cpu().set_register(0, 0xFFFFFFFFU);
  arm_div_zero_hle->cpu().set_register(1, 0);
  const gba::core::CoreSchedulerFetchStepResult div_zero_step = arm_div_zero_hle->step();
  expect(div_zero_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE Div ARM denominator-zero executes");
  expect(arm_div_zero_hle->cpu().register_value(0) == 0xFFFFFFFFU,
         "SWI-HLE Div denominator-zero returns signed saturation for negative numerator");
  expect(arm_div_zero_hle->cpu().register_value(1) == 0xFFFFFFFFU,
         "SWI-HLE Div denominator-zero preserves numerator as remainder");
  expect(arm_div_zero_hle->cpu().register_value(3) == 1,
         "SWI-HLE Div denominator-zero writes BIOS abs scratch");

  auto arm_div_overflow_hle = std::make_unique<CoreSession>();
  arm_div_overflow_hle->bios().set_mode(BiosExecutionMode::hle);
  expect(arm_div_overflow_hle->memory().load_game_pak_rom(arm_div_rom),
         "SWI-HLE Div overflow ARM ROM loads");
  expect(arm_div_overflow_hle->cpu().set_cpsr(0x0000001F),
         "SWI-HLE Div overflow fixture enters ARM system mode");
  arm_div_overflow_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  arm_div_overflow_hle->cpu().set_register(0, 0x80000000U);
  arm_div_overflow_hle->cpu().set_register(1, 0xFFFFFFFFU);
  const gba::core::CoreSchedulerFetchStepResult div_overflow_step = arm_div_overflow_hle->step();
  expect(div_overflow_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE Div ARM INT_MIN/-1 executes");
  expect(arm_div_overflow_hle->cpu().register_value(0) == 0x80000000U,
         "SWI-HLE Div INT_MIN/-1 returns wrapped quotient");
  expect(arm_div_overflow_hle->cpu().register_value(1) == 0,
         "SWI-HLE Div INT_MIN/-1 returns zero remainder");
  expect(arm_div_overflow_hle->cpu().register_value(3) == 0x80000000U,
         "SWI-HLE Div INT_MIN/-1 writes wrapped abs scratch");

  auto cpuset_hle = std::make_unique<CoreSession>();
  cpuset_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> cpuset_rom(256);
  cpuset_rom.at(0) = 0x0B;
  cpuset_rom.at(1) = 0xDF;
  cpuset_rom.at(0x40) = 0xAA;
  cpuset_rom.at(0x41) = 0xBB;
  cpuset_rom.at(0x42) = 0xCC;
  cpuset_rom.at(0x43) = 0xDD;
  expect(cpuset_hle->memory().load_game_pak_rom(cpuset_rom), "CpuSet-HLE ROM loads");
  expect(cpuset_hle->cpu().set_cpsr(0x00000030), "CpuSet-HLE fixture enters Thumb user mode");
  cpuset_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  cpuset_hle->cpu().set_register(0, 0x08000041U);
  cpuset_hle->cpu().set_register(1, 0x02000000U);
  cpuset_hle->cpu().set_register(2, 2);
  const gba::core::CoreSchedulerFetchStepResult cpuset_step = cpuset_hle->step();
  expect(cpuset_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE CpuSet handles odd halfword source");
  expect(cpuset_hle->memory().read32(0x02000000).value_or(0) == 0x00DD00BB,
         "SWI-HLE CpuSet odd halfword source copies addressed bytes");

  auto cpuset_word_hle = std::make_unique<CoreSession>();
  cpuset_word_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> cpuset_word_rom(256);
  cpuset_word_rom.at(0) = 0x0B;
  cpuset_word_rom.at(1) = 0xDF;
  cpuset_word_rom.at(0x40) = 0xEF;
  cpuset_word_rom.at(0x41) = 0xBE;
  cpuset_word_rom.at(0x42) = 0xAD;
  cpuset_word_rom.at(0x43) = 0xDE;
  expect(cpuset_word_hle->memory().load_game_pak_rom(cpuset_word_rom),
         "CpuSet-HLE word ROM loads");
  expect(cpuset_word_hle->cpu().set_cpsr(0x00000030),
         "CpuSet-HLE word fixture enters Thumb user mode");
  cpuset_word_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  cpuset_word_hle->cpu().set_register(0, 0x08000041U);
  cpuset_word_hle->cpu().set_register(1, 0x02000003U);
  cpuset_word_hle->cpu().set_register(2, (1U << 26U) | 1U);
  const gba::core::CoreSchedulerFetchStepResult cpuset_word_step = cpuset_word_hle->step();
  expect(cpuset_word_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE CpuSet handles unaligned word source and destination");
  expect(cpuset_word_hle->memory().read32(0x02000000).value_or(0) == 0xDEADBEEF,
         "SWI-HLE CpuSet word path aligns source and destination");

  auto cpuset_bios_hle = std::make_unique<CoreSession>();
  cpuset_bios_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> cpuset_bios_rom(256);
  cpuset_bios_rom.at(0) = 0x0B;
  cpuset_bios_rom.at(1) = 0xDF;
  expect(cpuset_bios_hle->memory().load_game_pak_rom(cpuset_bios_rom),
         "CpuSet-HLE BIOS-source ROM loads");
  expect(cpuset_bios_hle->cpu().set_cpsr(0x00000030),
         "CpuSet-HLE BIOS-source fixture enters Thumb user mode");
  cpuset_bios_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  expect(cpuset_bios_hle->memory().write32(0x02000000U, 0xA5A55A5AU),
         "CpuSet-HLE BIOS-source sentinel seeds");
  cpuset_bios_hle->cpu().set_register(0, 0x00000100U);
  cpuset_bios_hle->cpu().set_register(1, 0x02000000U);
  cpuset_bios_hle->cpu().set_register(2, (1U << 26U) | 1U);
  const gba::core::CoreSchedulerFetchStepResult cpuset_bios_step = cpuset_bios_hle->step();
  expect(cpuset_bios_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE CpuSet returns for a protected BIOS source");
  expect(cpuset_bios_hle->memory().read32(0x02000000U).value_or(0) == 0xA5A55A5AU,
         "SWI-HLE CpuSet BIOS source guard leaves the destination untouched");

  auto cpufastset_bios_hle = std::make_unique<CoreSession>();
  cpufastset_bios_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> cpufastset_bios_rom(256);
  cpufastset_bios_rom.at(0) = 0x0C;
  cpufastset_bios_rom.at(1) = 0xDF;
  expect(cpufastset_bios_hle->memory().load_game_pak_rom(cpufastset_bios_rom),
         "CpuFastSet-HLE BIOS-source ROM loads");
  expect(cpufastset_bios_hle->cpu().set_cpsr(0x00000030),
         "CpuFastSet-HLE fixture enters Thumb user mode");
  cpufastset_bios_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  expect(cpufastset_bios_hle->memory().write32(0x02000000U, 0x5AA5C33CU),
         "CpuFastSet-HLE BIOS-source sentinel seeds");
  cpufastset_bios_hle->cpu().set_register(0, 0x00000100U);
  cpufastset_bios_hle->cpu().set_register(1, 0x02000000U);
  cpufastset_bios_hle->cpu().set_register(2, 8U);
  const gba::core::CoreSchedulerFetchStepResult cpufastset_bios_step =
      cpufastset_bios_hle->step();
  expect(cpufastset_bios_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE CpuFastSet returns for a protected BIOS source");
  expect(cpufastset_bios_hle->memory().read32(0x02000000U).value_or(0) == 0x5AA5C33CU,
         "SWI-HLE CpuFastSet BIOS source guard leaves the destination untouched");

  // Keep the low 28 bits identical. An unmapped source must not alias a
  // real cartridge address, and a real source must still transfer exactly.
  for (const auto service : {0x0BU, 0x0CU}) {
    for (const auto mode : {0U, 1U << 24U, 1U << 26U, (1U << 26U) | (1U << 24U)}) {
      auto machine = std::make_unique<CoreSession>();
      machine->bios().set_mode(BiosExecutionMode::hle);
      std::vector<std::uint8_t> rom(256);
      rom[0] = rom[2] = static_cast<std::uint8_t>(service);
      rom[1] = rom[3] = 0xDF;
      constexpr std::uint32_t dest = 0x02000100U;
      auto& bus = machine->memory();
      for (unsigned i = 0; i < 32; ++i) {
        rom[0x40 + i] = static_cast<std::uint8_t>(i + 1);
        expect(bus.write8(dest + i, 0xA5), "seed copy destination");
      }
      expect(bus.write8(dest - 1, 0xCC) && bus.write8(dest + 32, 0xDD), "seed copy edges");
      expect(bus.load_game_pak_rom(rom) && !bus.read32(0x18000040U), "unmapped source stays unmapped");
      auto& cpu = machine->cpu();
      expect(cpu.set_cpsr(0x30), "enter Thumb mode for high-source copy");
      cpu.set_register(Arm7tdmi::kPc, kProgramBase);
      const unsigned width = service == 0x0CU || (mode & (1U << 26U)) ? 4U : 2U;
      for (const auto src : {0x18000040U, 0x08000040U}) {
        cpu.set_register(0, src);
        cpu.set_register(1, dest);
        cpu.set_register(2, mode | (32 / width));
        const auto before = cpu.register_value(Arm7tdmi::kPc);
        const auto result = machine->step();
        expect(result.step && result.step->cpu_step.status == ExecuteStatus::executed &&
                   cpu.register_value(Arm7tdmi::kPc) == before + 2,
               "copy service returns and advances past the SWI");
        for (unsigned i = 0; i < 32; ++i) {
          const auto donor = (mode & (1U << 24U)) ? i % width : i;
          expect(bus.read8(dest + i) == (src == 0x18000040U ? 0xA5U : donor + 1),
                 "only a mapped donor changes destination bytes");
        }
        expect(bus.read8(dest - 1) == 0xCC && bus.read8(dest + 32) == 0xDD, "copy edges intact");
      }
    }
  }

  auto lz77_literal_hle = std::make_unique<CoreSession>();
  lz77_literal_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> lz77_literal_rom(256);
  lz77_literal_rom.at(0) = 0x12;
  lz77_literal_rom.at(1) = 0xDF;
  lz77_literal_rom.at(0x40) = 0x10;
  lz77_literal_rom.at(0x41) = 0x05;
  lz77_literal_rom.at(0x42) = 0x00;
  lz77_literal_rom.at(0x43) = 0x00;
  lz77_literal_rom.at(0x44) = 0x00;
  lz77_literal_rom.at(0x45) = 0x11;
  lz77_literal_rom.at(0x46) = 0x22;
  lz77_literal_rom.at(0x47) = 0x33;
  lz77_literal_rom.at(0x48) = 0x44;
  lz77_literal_rom.at(0x49) = 0x55;
  expect(lz77_literal_hle->memory().load_game_pak_rom(lz77_literal_rom),
         "LZ77UnCompVram literal ROM loads");
  expect(lz77_literal_hle->cpu().set_cpsr(0x00000030),
         "LZ77UnCompVram literal fixture enters Thumb user mode");
  lz77_literal_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  lz77_literal_hle->cpu().set_register(0, 0x08000040U);
  lz77_literal_hle->cpu().set_register(1, 0x06000000U);
  const gba::core::CoreSchedulerFetchStepResult lz77_literal_step =
      lz77_literal_hle->step();
  expect(lz77_literal_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE LZ77UnCompVram handles literal stream");
  expect(lz77_literal_hle->memory().read16(0x06000000).value_or(0) == 0x2211,
         "SWI-HLE LZ77UnCompVram writes first VRAM halfword");
  expect(lz77_literal_hle->memory().read16(0x06000002).value_or(0) == 0x4433,
         "SWI-HLE LZ77UnCompVram writes second VRAM halfword");
  expect(lz77_literal_hle->memory().read16(0x06000004).value_or(0xFFFFU) == 0x0055,
         "SWI-HLE LZ77UnCompVram pads odd final byte as halfword");
  expect(lz77_literal_hle->cpu().register_value(Arm7tdmi::kPc) == kProgramBase + 2,
         "SWI-HLE LZ77UnCompVram advances past Thumb SWI");

  auto lz77_backref_hle = std::make_unique<CoreSession>();
  lz77_backref_hle->bios().set_mode(BiosExecutionMode::hle);
  std::vector<std::uint8_t> lz77_backref_rom(256);
  lz77_backref_rom.at(0) = 0x12;
  lz77_backref_rom.at(1) = 0xDF;
  lz77_backref_rom.at(0x40) = 0x10;
  lz77_backref_rom.at(0x41) = 0x06;
  lz77_backref_rom.at(0x42) = 0x00;
  lz77_backref_rom.at(0x43) = 0x00;
  lz77_backref_rom.at(0x44) = 0x20;
  lz77_backref_rom.at(0x45) = 0xAA;
  lz77_backref_rom.at(0x46) = 0xBB;
  lz77_backref_rom.at(0x47) = 0x10;
  lz77_backref_rom.at(0x48) = 0x01;
  expect(lz77_backref_hle->memory().load_game_pak_rom(lz77_backref_rom),
         "LZ77UnCompVram back-reference ROM loads");
  expect(lz77_backref_hle->cpu().set_cpsr(0x00000030),
         "LZ77UnCompVram back-reference fixture enters Thumb user mode");
  lz77_backref_hle->cpu().set_register(Arm7tdmi::kPc, kProgramBase);
  lz77_backref_hle->cpu().set_register(0, 0x08000040U);
  lz77_backref_hle->cpu().set_register(1, 0x06000020U);
  const gba::core::CoreSchedulerFetchStepResult lz77_backref_step =
      lz77_backref_hle->step();
  expect(lz77_backref_step.step->cpu_step.status == ExecuteStatus::executed,
         "SWI-HLE LZ77UnCompVram handles back-reference stream");
  expect(lz77_backref_hle->memory().read32(0x06000020).value_or(0) == 0xBBAABBAA,
         "SWI-HLE LZ77UnCompVram expands repeated VRAM bytes");
  expect(lz77_backref_hle->memory().read16(0x06000024).value_or(0) == 0xBBAA,
         "SWI-HLE LZ77UnCompVram completes back-reference expansion");

  // S6: input changes through the session facade must poll the keypad IRQ so
  // a KEYCNT-enabled interrupt raises on press/release without waiting for a
  // KEYCNT register write.
  auto keypad_irq_session = std::make_unique<CoreSession>();
  expect(!keypad_irq_session->interrupts().requested(InterruptSource::keypad),
         "keypad IRQ idle before configuration");
  keypad_irq_session->keypad().write_keycnt(0x4003);
  expect(!keypad_irq_session->interrupts().requested(InterruptSource::keypad),
         "keypad IRQ stays idle until matching input arrives");
  keypad_irq_session->press_button(gba::core::KeypadButton::a);
  expect(keypad_irq_session->interrupts().requested(InterruptSource::keypad),
         "session facade press raises the KEYCNT keypad interrupt");
  keypad_irq_session->release_button(gba::core::KeypadButton::a);
  expect(keypad_irq_session->keypad().pressed_mask() == 0,
         "session facade release clears the pressed key");
  constexpr std::uint16_t kStartLPressed =
      static_cast<std::uint16_t>(gba::core::KeypadButton::start) |
      static_cast<std::uint16_t>(gba::core::KeypadButton::l);
  expect(keypad_irq_session->set_input_mask(kStartLPressed),
         "session facade accepts a valid button mask");
  expect(keypad_irq_session->keypad().pressed_mask() == kStartLPressed,
         "session facade mask reaches the owned keypad");
  expect(!keypad_irq_session->set_input_mask(0xFC00),
         "session facade rejects impossible button masks");

  // Frequency and length are write-only. A byte store to the adjacent lane
  // must neither erase the low frequency latch nor reload the length counter.
  auto tones = std::make_unique<CoreSession>();
  auto& bus = tones->memory();
  expect(bus.write8(0x04000084, 0x80) && bus.write8(0x04000068, 0xBE) &&
             bus.write8(0x04000069, 0xC0) && bus.write8(0x0400006C, 0x65) &&
             bus.write8(0x0400006D, 0xC7),
         "program channel 2 through individual CPU byte stores");
  auto& apu = tones->apu();
  expect(bus.read16(0x04000068) == 0xC080 && bus.read16(0x0400006C) == 0x4000 &&
             apu.save_state().psg.cycles_until_edge[1] == 16U * (2048 - 0x765),
         "read masks hide the low frequency byte without losing the divider");
  (void)apu.tick(65536);
  expect(bus.write8(0x04000069, 0xE0) && apu.save_state().psg.length[1] == 1,
         "envelope byte preserves the running length");
  (void)apu.tick(65536);
  expect(!apu.psg_channel_enabled(1), "channel expires on its second length clock");

  std::cout << "core_session_test: PASS\n";
  return 0;
}
