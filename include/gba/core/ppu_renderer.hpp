#pragma once

#include "gba/core/memory_bus.hpp"
#include "gba/core/ppu_background.hpp"
#include "gba/core/ppu_sprites.hpp"

#include <array>
#include <cstdint>
#include <optional>

namespace gba::core {

// Timed text fetch history. Index zero is transparent in either color mode.
struct TextFetchState {
  std::array<std::uint16_t, 4> enabled_at{};
  std::array<std::array<std::uint8_t, 8>, 4> tile{};
  [[nodiscard]] bool active() const {
    return enabled_at != decltype(enabled_at){} || tile != decltype(tile){};
  }
};

struct PpuRenderControl {
  std::uint16_t dispcnt;
  std::array<std::uint16_t, 4> bg_control;
  std::array<std::uint16_t, 4> bg_scroll_x;
  std::array<std::uint16_t, 4> bg_scroll_y;
  std::uint16_t win0h = 0;
  std::uint16_t win0v = 0;
  std::uint16_t win1h = 0;
  std::uint16_t win1v = 0;
  std::uint16_t winin = 0x003F;
  std::uint16_t winout = 0x003F;
  std::uint16_t bldcnt = 0;
  std::uint16_t bldalpha = 0;
  std::uint16_t bldy = 0;
  std::array<std::uint16_t, 4> bg_affine_pa{};
  std::array<std::uint16_t, 4> bg_affine_pb{};
  std::array<std::uint16_t, 4> bg_affine_pc{};
  std::array<std::uint16_t, 4> bg_affine_pd{};
  std::array<std::uint32_t, 4> bg_reference_x{};
  std::array<std::uint32_t, 4> bg_reference_y{};
  std::uint16_t mosaic = 0;
  bool current_affine_origins = false;
  // Timed scanlines supply the vertical comparator state. Static diagnostic
  // renders have only the register rectangle.
  std::optional<std::uint8_t> vertical_window_mask{};
  TextFetchState text{};
};

struct PpuRenderStats {
  std::uint16_t scanline;
  std::uint16_t bg_pixels;
  std::uint16_t obj_pixels;
  bool supported_mode;
  bool forced_blank = false;
  std::uint16_t bitmap_pixels = 0;
  std::uint16_t window_masked_pixels = 0;
  std::uint16_t blend_pixels = 0;
};

class PpuRenderer {
 public:
  static constexpr std::uint16_t kScreenWidth = 240;
  static constexpr std::uint16_t kScreenHeight = 160;
  static constexpr std::uint32_t kFramebufferPixels =
      static_cast<std::uint32_t>(kScreenWidth) * kScreenHeight;
  using Framebuffer = std::array<std::uint16_t, kFramebufferPixels>;

  PpuRenderer();

  void clear(std::uint16_t color = 0);
  [[nodiscard]] PpuRenderStats render_scanline(const MemoryBus& memory,
                                               const PpuRenderControl& control,
                                               std::uint16_t scanline,
                                               const MemoryBus::Oam* evaluated_oam = nullptr);
  [[nodiscard]] std::uint16_t pixel(std::uint16_t x, std::uint16_t y) const;
  [[nodiscard]] const Framebuffer& framebuffer() const;

 private:
  Framebuffer framebuffer_;
};

}  // namespace gba::core
