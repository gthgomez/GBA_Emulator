#pragma once

#include "gba/core/cartridge_rtc.hpp"
#include "gba/core/core_session.hpp"
#include "gba/core/ppu_renderer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// Hosts targeting older pinned cores can keep using the deterministic load_rom API.
#define GBA_ANDROID_RUNTIME_HAS_RTC_SEED 1
// This engine understands 6-bit EEPROM commands in erased-tail 8 KiB images.
#define GBA_ANDROID_RUNTIME_HAS_NARROW_EEPROM 1
#define GBA_ANDROID_RUNTIME_HAS_ROM_COMPARISON 1

namespace gba::core {

enum class AndroidRuntimeStatus : std::uint8_t {
  ok,
  invalid_argument,
  rom_rejected,
  input_rejected,
};

struct AndroidRuntimeFrameResult {
  AndroidRuntimeStatus status = AndroidRuntimeStatus::ok;
  CoreSchedulerRunResult run = {};
  std::uint16_t rendered_scanlines = 0;
  // A midframe state restore retains the last completed surface until a full
  // visible frame is observed. Such a call can complete guest time/audio with
  // rendered_scanlines == 0; partial rows are never exposed to consumers.
  std::uint32_t audio_samples = 0;
  std::uint32_t audio_underruns = 0;
  // True only when the frame cycle budget was fully met and stepping stopped
  // for a normal reason; false when the step budget exhausted early or the
  // frame aborted (fetch failure / unsupported instruction). Consumers must
  // treat the framebuffer/audio as stale whenever this is false.
  bool frame_complete = false;
  std::uint64_t state_hash = 0;
  std::uint64_t scheduler_cycles_delta = 0;
};

struct AndroidRuntimeFetchTraceEntry {
  std::uint32_t pc = 0;
  std::uint32_t insn = 0;
  bool thumb = false;
};

struct AndroidRuntimeUnsupportedDump {
  std::uint32_t final_pc = 0;
  std::uint32_t raw_insn = 0;
  bool thumb = false;
  std::uint8_t cpu_mode = 0;
  std::uint32_t cpsr = 0;
  std::optional<std::uint32_t> irq_spsr;
  bool hle_irq_return_lr_set = false;
  std::uint32_t hle_irq_return_lr = 0;
  std::optional<std::uint32_t> user_irq_handler;
  std::uint16_t ime = 0;
  std::uint16_t ie = 0;
  std::uint16_t interrupt_flags = 0;
  std::uint16_t dispcnt = 0;
  std::array<AndroidRuntimeFetchTraceEntry, 8> recent_fetches{};
  std::size_t fetch_trace_count = 0;
};

struct AndroidRuntimeVideoDiagnostics {
  std::uint16_t dispcnt = 0;
  bool forced_blank = false;
  std::uint8_t bg_enabled_mask = 0;
  std::uint32_t non_zero_pixel_count = 0;
  std::uint16_t sample_rgb565 = 0;
  std::uint32_t unique_color_count = 0;
  std::uint16_t dominant_color_rgb565 = 0;
  float dominant_color_ratio = 0.0F;
  std::uint32_t framebuffer_crc32 = 0;
  bool uniform_backdrop = false;
};

class AndroidRuntime {
 public:
  AndroidRuntime();

  [[nodiscard]] AndroidRuntimeStatus reset();
  [[nodiscard]] AndroidRuntimeStatus load_rom(const std::vector<std::uint8_t>& rom);
  // Caller-supplied civil time is used only at boot and only for RTC cartridges.
  [[nodiscard]] AndroidRuntimeStatus load_rom_at(const std::vector<std::uint8_t>& rom,
                                                 const CartridgeRtc::Calendar& initial_clock);
  [[nodiscard]] AndroidRuntimeStatus set_button_mask(std::uint16_t pressed_mask);
  void set_render_control(const PpuRenderControl& control);
  void set_state_hash_enabled(bool enabled);
  [[nodiscard]] bool state_hash_enabled() const;
  [[nodiscard]] AndroidRuntimeFrameResult step_frame(std::uint32_t max_steps);
  [[nodiscard]] AndroidRuntimeFrameResult step_frame_with_fetch_trace(
      std::uint32_t max_steps, AndroidRuntimeUnsupportedDump* dump_on_unsupported);

  [[nodiscard]] CoreSession& session();
  [[nodiscard]] const CoreSession& session() const;
  [[nodiscard]] const PpuRenderer::Framebuffer& framebuffer() const;
  [[nodiscard]] std::uint16_t pixel(std::uint16_t x, std::uint16_t y) const;
  [[nodiscard]] AndroidRuntimeVideoDiagnostics video_diagnostics() const;
  [[nodiscard]] const std::vector<ApuMixedSample>& last_audio_batch() const;

 private:
  struct Raster {
    PpuRenderer renderer;
    std::uint16_t next_scanline = 0;
    std::uint16_t supported_scanlines = 0;

    [[nodiscard]] bool ready() const { return next_scanline == PpuRenderer::kScreenHeight; }
    void reset() { next_scanline = supported_scanlines = 0; }
  };

  CoreSession session_;
  PpuRenderer renderer_;
  // Two scratch surfaces allocated together at construction. Keep the large
  // pixel arrays off the caller's stack and never allocate inside a scanline.
  std::vector<Raster> rasters_;
  std::size_t current_raster_ = 0;
  std::uint64_t presentation_generation_ = 0;
  std::uint64_t presentation_cycles_ = 0;
  void capture_scanline(std::uint16_t scanline);
  PpuRenderControl render_control_;
  std::vector<ApuMixedSample> last_audio_batch_;
  // Scratch histogram reused across video_diagnostics() calls to avoid a
  // per-call 256 KB allocation. Mutable because diagnostics are const.
  mutable std::vector<std::uint32_t> color_histogram_scratch_;
  bool state_hash_enabled_ = false;
};

}  // namespace gba::core
