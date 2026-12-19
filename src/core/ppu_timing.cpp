#include "gba/core/ppu_timing.hpp"

#include "gba/core/state_hash.hpp"

#include <algorithm>
#include <cstddef>

namespace gba::core {
namespace {

constexpr std::uint16_t kVblankIrqEnable = 0x0008;
constexpr std::uint16_t kHblankIrqEnable = 0x0010;
constexpr std::uint16_t kVcountIrqEnable = 0x0020;
constexpr std::uint16_t kWritableDispstatMask =
    kVblankIrqEnable | kHblankIrqEnable | kVcountIrqEnable | 0xFF00;
constexpr std::uint16_t kVblankFlag = 0x0001;
constexpr std::uint16_t kHblankFlag = 0x0002;
constexpr std::uint16_t kVcountFlag = 0x0004;
constexpr std::uint32_t kLcdControlStart = 0x04000000;
constexpr std::uint32_t kLcdControlEnd = 0x04000054;
constexpr std::uint32_t kDispstatAddress = 0x04000004;
constexpr std::uint32_t kVcountAddress = 0x04000006;
constexpr std::array<std::uint32_t, 2> kVerticalWindowRegisters = {0x04000044, 0x04000046};

[[nodiscard]] constexpr bool is_lcd_control_address(std::uint32_t address) {
  if ((address & 0x1U) != 0 || address < kLcdControlStart || address > kLcdControlEnd) {
    return false;
  }
  if (address == kDispstatAddress || address == kVcountAddress) {
    return false;
  }
  if (address <= 0x0400001EU) {
    return true;
  }
  if (address >= 0x04000020U && address <= 0x0400003EU) {
    return true;
  }
  if (address >= 0x04000040U && address <= kLcdControlEnd) {
    return true;
  }
  return false;
}

[[nodiscard]] constexpr std::size_t lcd_control_index(std::uint32_t address) {
  return static_cast<std::size_t>((address - kLcdControlStart) / 2U);
}

[[nodiscard]] constexpr std::uint16_t lcd_control_read_mask(std::uint32_t address) {
  switch (address) {
    case 0x04000000U:
      return 0xFFFFU;
    case 0x04000002U:
      return 0x0001U;
    case 0x04000008U:
    case 0x0400000AU:
      return 0xDFFFU;
    case 0x04000048U:
    case 0x0400004AU:
      return 0x3F3FU;
    case 0x04000050U:
      return 0x3FFFU;
    case 0x04000052U:
      return 0x1F1FU;
    default:
      return 0xFFFFU;
  }
}

[[nodiscard]] constexpr bool is_lcd_control_readable(std::uint32_t address) {
  switch (address) {
    case 0x04000000U:
    case 0x04000002U:
    case 0x04000008U:
    case 0x0400000AU:
    case 0x0400000CU:
    case 0x0400000EU:
    case 0x04000048U:
    case 0x0400004AU:
    case 0x04000050U:
    case 0x04000052U:
      return true;
    default:
      return false;
  }
}

}  // namespace

PpuTiming::PpuTiming() {
  reset();
}

void PpuTiming::reset() {
  line_ = 0;
  line_cycle_ = 0;
  dispstat_control_ = 0;
  lcd_control_.fill(0);
  layer_enables_.fill(0);
  text_ = {};
  evaluated_oam_.reset();
  affine_origins_.fill(0);
  mosaic_row_ = 0;
  vertical_window_mask_ = 0;
}

void PpuTiming::write_dispstat(std::uint16_t value) {
  dispstat_control_ = static_cast<std::uint16_t>(value & kWritableDispstatMask);
}

// DISPSTAT writes re-evaluate the VCOUNT match flag immediately on hardware;
// returns true only when the write newly asserts the match so the caller can
// raise the VCOUNT IRQ (Ppu has no InterruptController access).
bool PpuTiming::recheck_vcount_match(std::uint16_t new_dispstat) {
  const bool was_matching = vcount_match();
  write_dispstat(new_dispstat);
  return !was_matching && vcount_match();
}

std::optional<std::uint16_t> PpuTiming::read_lcd_control(std::uint32_t address) const {
  if (!is_lcd_control_address(address) || !is_lcd_control_readable(address)) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(lcd_control_.at(lcd_control_index(address)) &
                                    lcd_control_read_mask(address));
}

bool PpuTiming::write_lcd_control(std::uint32_t address, std::uint16_t value) {
  if (!is_lcd_control_address(address)) {
    return false;
  }
  if (address == kLcdControlStart && line_ < kVisibleLines && line_cycle_ < kVisibleCycles) {
    const auto rising = (value & ~lcd_control_[0]) >> 8;
    for (unsigned bg = 0; bg < 4; ++bg) {
      if (rising & (1U << bg)) text_.enabled_at[bg] = line_cycle_;
    }
  }
  lcd_control_.at(lcd_control_index(address)) =
      static_cast<std::uint16_t>(value & lcd_control_read_mask(address));
  // Either halfword write reloads the internal reference for this axis.
  for (unsigned axis = 0; axis < affine_origins_.size(); ++axis) {
    const auto low_address = 0x04000028U + 16U * (axis / 2U) + 4U * (axis % 2U);
    if ((address & ~2U) == low_address) affine_origins_[axis] = programmed_origin(axis);
  }
  return true;
}

std::uint32_t PpuTiming::programmed_origin(unsigned axis) const {
  const auto low = lcd_control_index(0x04000028U + 16U * (axis / 2U) + 4U * (axis % 2U));
  return lcd_control_[low] | (static_cast<std::uint32_t>(lcd_control_[low + 1] & 0xFFFU) << 16);
}

void PpuTiming::advance_affine_origins() {
  const auto mosaic_height = 1U + ((lcd_control_[lcd_control_index(0x0400004C)] >> 4) & 15U);
  mosaic_row_ = (mosaic_row_ + 1U) & 15U;
  if (mosaic_row_ == mosaic_height || line_ == kVisibleLines - 1) mosaic_row_ = 0;
  const auto dispcnt = lcd_control_[0];
  const auto mode = dispcnt & 7U;
  for (unsigned bg = 2; bg <= 3; ++bg) {
    if ((layer_enables_[0] & (dispcnt >> 8U) & (1U << bg)) == 0 ||
        mode == 0 || mode > 5 || (bg == 3 && mode != 2)) continue;
    const bool mosaic = (lcd_control_[lcd_control_index(0x04000008U + 2U * bg)] & 0x40U) != 0;
    if (mosaic && mosaic_row_ != 0) continue;
    for (unsigned xy = 0; xy < 2; ++xy) {
      const auto axis = (bg - 2U) * 2U + xy;
      const auto reg = lcd_control_index(0x04000022U + 16U * (bg - 2U) + 4U * xy);
      const auto step = static_cast<std::int16_t>(lcd_control_[reg]);
      affine_origins_[axis] = (affine_origins_[axis] + step * (mosaic ? mosaic_height : 1U)) & 0x0FFFFFFFU;
    }
  }
}

PpuRenderControl PpuTiming::render_control() const {
  PpuRenderControl control{};
  control.dispcnt = lcd_control_.at(lcd_control_index(0x04000000U));
  for (std::size_t index = 0; index < control.bg_control.size(); ++index) {
    const std::uint32_t bg_base = 0x04000008U + static_cast<std::uint32_t>(index * 2U);
    const std::uint32_t scroll_base =
        0x04000010U + static_cast<std::uint32_t>(index * 4U);
    control.bg_control.at(index) = lcd_control_.at(lcd_control_index(bg_base));
    control.bg_scroll_x.at(index) = lcd_control_.at(lcd_control_index(scroll_base));
    control.bg_scroll_y.at(index) =
        lcd_control_.at(lcd_control_index(scroll_base + 2U));
    if (index >= 2) {
      // BG2/BG3 affine parameter blocks: PA/PB/PC/PD then reference X/Y.
      const std::uint32_t affine_base =
          index == 2 ? 0x04000020U : 0x04000030U;
      control.bg_affine_pa.at(index) =
          lcd_control_.at(lcd_control_index(affine_base));
      control.bg_affine_pb.at(index) =
          lcd_control_.at(lcd_control_index(affine_base + 2U));
      control.bg_affine_pc.at(index) =
          lcd_control_.at(lcd_control_index(affine_base + 4U));
      control.bg_affine_pd.at(index) =
          lcd_control_.at(lcd_control_index(affine_base + 6U));
      const std::uint32_t ref_x_low =
          lcd_control_.at(lcd_control_index(affine_base + 8U));
      const std::uint32_t ref_x_high =
          lcd_control_.at(lcd_control_index(affine_base + 0xAU));
      const std::uint32_t ref_y_low =
          lcd_control_.at(lcd_control_index(affine_base + 0xCU));
      const std::uint32_t ref_y_high =
          lcd_control_.at(lcd_control_index(affine_base + 0xEU));
      control.bg_reference_x.at(index) =
          (ref_x_high & 0x0FFFU) << 16 | ref_x_low;
      control.bg_reference_y.at(index) =
          (ref_y_high & 0x0FFFU) << 16 | ref_y_low;
    }
  }
  control.win0h = lcd_control_.at(lcd_control_index(0x04000040U));
  control.win0v = lcd_control_.at(lcd_control_index(0x04000044U));
  control.win1h = lcd_control_.at(lcd_control_index(0x04000042U));
  control.win1v = lcd_control_.at(lcd_control_index(0x04000046U));
  control.winin = lcd_control_.at(lcd_control_index(0x04000048U));
  control.winout = lcd_control_.at(lcd_control_index(0x0400004AU));
  control.bldcnt = lcd_control_.at(lcd_control_index(0x04000050U));
  control.bldalpha = lcd_control_.at(lcd_control_index(0x04000052U));
  control.bldy = lcd_control_.at(lcd_control_index(0x04000054U));
  control.mosaic = lcd_control_.at(lcd_control_index(0x0400004CU));
  return control;
}

PpuRenderControl PpuTiming::scanline_render_control() const {
  PpuRenderControl control = render_control();
  control.vertical_window_mask = vertical_window_mask_;
  control.current_affine_origins = true;
  control.text = text_;
  for (unsigned bg = 2; bg <= 3; ++bg) {
    control.bg_reference_x[bg] = affine_origins_[(bg - 2) * 2];
    control.bg_reference_y[bg] = affine_origins_[(bg - 2) * 2 + 1];
  }
  control.dispcnt &= static_cast<std::uint16_t>(0xE0FFU | (layer_enables_[0] << 8U));
  return control;
}

void PpuTiming::latch_text_tiles(const MemoryBus& memory) {
  const unsigned mode = lcd_control_[0] & 7U;
  if (mode > 1 || (lcd_control_[0] & 0x80U)) return;
  const unsigned enabled = layer_enables_[0] & (lcd_control_[0] >> 8);
  const auto mosaic_height = 1U + ((lcd_control_[lcd_control_index(0x0400004C)] >> 4) & 15U);
  for (unsigned bg = 0; bg < (mode == 0 ? 4U : 2U); ++bg) {
    if (!(enabled & (1U << bg))) continue;
    const auto control = PpuBackgroundFetcher::decode_control(
        lcd_control_[lcd_control_index(0x04000008U + bg * 2U)]);
    const auto scroll = lcd_control_index(0x04000010U + bg * 4U);
    const auto row = (control.raw & 0x40U) ? line_ - line_ % mosaic_height : line_;
    const auto y = static_cast<std::uint16_t>(row + lcd_control_[scroll + 1]);
    // The final aligned fetch straddles or follows the right edge. Retain
    // indices, so later palette writes still affect a reused tile. This is
    // a scanline approximation, not a simulation of individual VRAM beats.
    const unsigned tile_x = (lcd_control_[scroll] + kVisibleWidth) & ~7U;
    for (unsigned i = 0; i < 8; ++i) {
      const auto pixel = PpuBackgroundFetcher::fetch_text_pixel(
          memory, control, static_cast<std::uint16_t>(tile_x + i), y);
      const unsigned bank = pixel && control.color_mode == BgColorMode::bpp4
                                ? pixel->palette_bank * 16U : 0U;
      text_.tile[bg][i] = pixel && !pixel->transparent
          ? static_cast<std::uint8_t>(bank + pixel->color_index) : 0;
    }
  }
}

void PpuTiming::clock_vertical_windows() {
  for (std::size_t window = 0; window < kVerticalWindowRegisters.size(); ++window) {
    const auto edges = lcd_control_[lcd_control_index(kVerticalWindowRegisters[window])];
    const auto bit = static_cast<std::uint8_t>(1U << window);
    if (line_ == (edges >> 8U)) {
      vertical_window_mask_ |= bit;
    }
    if (line_ == (edges & 0xFFU)) {
      vertical_window_mask_ &= static_cast<std::uint8_t>(~bit);
    }
  }
}

PpuTickEvents PpuTiming::tick(std::uint32_t cycles, InterruptController& interrupts) {
  PpuTickEvents events{};
  while (cycles > 0) {
    const std::uint16_t next_event_cycle =
        line_cycle_ < kHblankFlagCycles ? kHblankFlagCycles : kCyclesPerLine;
    const std::uint32_t cycles_to_event = next_event_cycle - line_cycle_;
    const std::uint32_t step = std::min(cycles, cycles_to_event);
    // Layer enable is sampled early in HDraw and reaches the display two
    // lines later. A cleared DISPCNT bit also gates the compositor directly.
    // Keep the sampled enable separate from the live gate and map fetch
    // schedule. The edge at cycle 36 remains an approximation.
    constexpr unsigned layer_sample_cycle = 36;
    const bool before_sample = line_cycle_ < layer_sample_cycle;
    const bool before_capture = line_cycle_ < kVisibleCycles;
    line_cycle_ = static_cast<std::uint16_t>(line_cycle_ + step);
    cycles -= step;

    if (before_sample && line_cycle_ >= layer_sample_cycle &&
        (line_ < kVisibleLines || line_ >= kTotalLines - 3)) {
      layer_enables_[0] = layer_enables_[1];
      layer_enables_[1] = layer_enables_[2];
      layer_enables_[2] = (lcd_control_[0] >> 8U) & 31U;
    }
    if (before_capture && line_cycle_ >= kVisibleCycles) {
      clock_vertical_windows();
    }
    if (line_cycle_ == kHblankFlagCycles) {
      enter_hblank(interrupts, events);
    }
    if (line_cycle_ == kCyclesPerLine) {
      enter_next_line(interrupts, events);
    }
  }
  return events;
}

std::uint16_t PpuTiming::dispstat() const {
  std::uint16_t value = dispstat_control_;
  if (vblank()) {
    value = static_cast<std::uint16_t>(value | kVblankFlag);
  }
  if (hblank()) {
    value = static_cast<std::uint16_t>(value | kHblankFlag);
  }
  if (vcount_match()) {
    value = static_cast<std::uint16_t>(value | kVcountFlag);
  }
  return value;
}

std::uint16_t PpuTiming::vcount() const {
  return line_;
}

std::uint16_t PpuTiming::line_cycle() const {
  return line_cycle_;
}

std::uint32_t PpuTiming::frame_cycle() const {
  return static_cast<std::uint32_t>(line_) * kCyclesPerLine + line_cycle_;
}

std::uint8_t PpuTiming::vcount_setting() const {
  return static_cast<std::uint8_t>((dispstat_control_ >> 8) & 0xFFU);
}

bool PpuTiming::vblank() const {
  return line_ >= kVisibleLines && line_ < kTotalLines - 1;
}

bool PpuTiming::hblank() const {
  return line_cycle_ >= kHblankFlagCycles;
}

bool PpuTiming::vcount_match() const {
  return line_ == vcount_setting();
}

bool PpuTiming::vblank_irq_enabled() const {
  return (dispstat_control_ & kVblankIrqEnable) != 0;
}

bool PpuTiming::hblank_irq_enabled() const {
  return (dispstat_control_ & kHblankIrqEnable) != 0;
}

bool PpuTiming::vcount_irq_enabled() const {
  return (dispstat_control_ & kVcountIrqEnable) != 0;
}

PpuPhase PpuTiming::phase() const {
  if (vblank()) {
    return PpuPhase::vblank;
  }
  if (line_cycle_ >= kVisibleCycles) {
    return PpuPhase::hblank;
  }
  return PpuPhase::visible;
}

std::uint64_t PpuTiming::state_hash() const {
  StateHasher hasher;
  hasher.add_u16(line_);
  hasher.add_u16(line_cycle_);
  hasher.add_u16(dispstat_control_);
  for (const std::uint16_t value : lcd_control_) {
    hasher.add_u16(value);
  }
  // An absent latch in old save states hashes as the inactive latch until
  // the decoder has validated the legacy payload and seeded its window state.
  if (vertical_window_mask_ != 0) {
    hasher.add_u8(vertical_window_mask_);
  }
  if (layer_enables_ != decltype(layer_enables_){}) {
    hasher.add_u8(0x4C);
    hasher.add_bytes(layer_enables_);
  }
  if (text_.active()) {
    hasher.add_u8(0x54);
    for (const auto cycle : text_.enabled_at) hasher.add_u16(cycle);
    for (const auto& tile : text_.tile) hasher.add_bytes(tile);
  }
  if (evaluated_oam_) {
    hasher.add_u8(0x4F);
    hasher.add_bytes(*evaluated_oam_);
  }
  if (affine_origins_ != AffineOrigins{} || mosaic_row_ != 0) {
    hasher.add_u8(0x41);
    for (const auto origin : affine_origins_) hasher.add_u32(origin);
    hasher.add_u8(mosaic_row_);
  }
  return hasher.value();
}

PpuTiming::State PpuTiming::save_state() const {
  State state;
  state.line = line_;
  state.line_cycle = line_cycle_;
  state.dispstat_control = dispstat_control_;
  state.lcd_control = lcd_control_;
  state.vertical_window_mask = vertical_window_mask_;
  state.layer_enables = layer_enables_;
  state.text = text_;
  state.evaluated_oam = evaluated_oam_;
  state.affine_origins = affine_origins_;
  state.mosaic_row = mosaic_row_;
  return state;
}

bool PpuTiming::load_state(const State& state) {
  if (state.vertical_window_mask > 3 || state.mosaic_row > 15 ||
      std::any_of(state.text.enabled_at.begin(), state.text.enabled_at.end(),
                  [&](auto cycle) { return cycle >= kVisibleCycles || cycle > state.line_cycle; }) ||
      std::any_of(state.layer_enables.begin(), state.layer_enables.end(),
                  [](auto bits) { return bits > 31; }) ||
      std::any_of(state.affine_origins.begin(), state.affine_origins.end(),
                  [](auto origin) { return origin > 0x0FFFFFFFU; })) {
    return false;
  }
  line_ = state.line;
  line_cycle_ = state.line_cycle;
  dispstat_control_ = state.dispstat_control;
  lcd_control_ = state.lcd_control;
  vertical_window_mask_ = state.vertical_window_mask;
  layer_enables_ = state.layer_enables;
  text_ = state.text;
  evaluated_oam_ = state.evaluated_oam;
  affine_origins_ = state.affine_origins;
  mosaic_row_ = state.mosaic_row;
  return true;
}

void PpuTiming::restore_legacy_display_history() {
  // Old files only recorded programmed registers. Reconstruct their static
  // frame-origin interpretation after validating their original machine hash.
  layer_enables_.fill((lcd_control_[0] >> 8U) & 31U);
  const auto row = line_ < kVisibleLines ? line_ + (line_cycle_ >= kHblankFlagCycles) : 0;
  const auto height = 1U + ((lcd_control_[lcd_control_index(0x0400004C)] >> 4) & 15U);
  mosaic_row_ = row % height;
  for (unsigned axis = 0; axis < affine_origins_.size(); ++axis) {
    const auto reg = lcd_control_index(0x04000022U + (axis / 2) * 16U + (axis % 2) * 4U);
    const auto bgcnt = lcd_control_index(0x0400000CU + (axis / 2) * 2U);
    const auto sampled = (lcd_control_[bgcnt] & 0x40U) ? row - mosaic_row_ : row;
    affine_origins_[axis] = (programmed_origin(axis) +
        sampled * static_cast<std::int16_t>(lcd_control_[reg])) & 0x0FFFFFFFU;
  }
}

void PpuTiming::restore_legacy_vertical_windows() {
  // Earlier saves contain the current edges but no history of when they
  // changed. Seed them from the most recent edge assuming fixed registers.
  vertical_window_mask_ = 0;
  const auto last = (line_ + kTotalLines - (line_cycle_ < kVisibleCycles ? 1U : 0U)) % kTotalLines;
  const auto age = [&](std::uint16_t edge) {
    return edge < kTotalLines ? (last + kTotalLines - edge) % kTotalLines
                              : static_cast<unsigned>(kTotalLines);
  };
  for (std::size_t window = 0; window < kVerticalWindowRegisters.size(); ++window) {
    const auto edges = lcd_control_[lcd_control_index(kVerticalWindowRegisters[window])];
    if (age(edges >> 8U) < age(edges & 0xFFU)) {
      vertical_window_mask_ |= static_cast<std::uint8_t>(1U << window);
    }
  }
}

void PpuTiming::enter_hblank(InterruptController& interrupts, PpuTickEvents& events) {
  // HBlank DMA is only triggered by the 160 visible scanlines. VBlank lines
  // have no HBlank transfer window on hardware, so the event counter must stay
  // visible-only even though the DISPSTAT HBlank flag/IRQ assert at
  // kHblankFlagCycles on every line (PpuTiming::hblank()).
  if (line_ < kVisibleLines) {
    advance_affine_origins();
    ++events.hblank_entries;
  }
  if (hblank_irq_enabled()) {
    interrupts.request(InterruptSource::hblank);
  }
}

void PpuTiming::enter_next_line(InterruptController& interrupts, PpuTickEvents& events) {
  text_.enabled_at.fill(0);
  line_cycle_ = 0;
  ++line_;
  if (line_ == kTotalLines) {
    line_ = 0;
    for (unsigned axis = 0; axis < affine_origins_.size(); ++axis) {
      affine_origins_[axis] = programmed_origin(axis);
    }
    mosaic_row_ = 0;
  }

  if (line_ == kVisibleLines && vblank_irq_enabled()) {
    interrupts.request(InterruptSource::vblank);
  }
  if (line_ == kVisibleLines) {
    ++events.vblank_entries;
  }
  if (vcount_match() && vcount_irq_enabled()) {
    interrupts.request(InterruptSource::vcount);
  }
  if (vcount_match()) {
    ++events.vcount_matches;
  }
}

}  // namespace gba::core
