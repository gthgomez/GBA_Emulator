#include "gba/core/ppu_renderer.hpp"

#include <algorithm>
#include <array>

namespace gba::core {
namespace {

constexpr std::uint16_t kBgEnableBase = 0x0100;
constexpr std::uint16_t kObjEnable = 0x1000;
constexpr std::uint16_t kWin0Enable = 0x2000;
constexpr std::uint16_t kWin1Enable = 0x4000;
constexpr std::uint16_t kObjWindowEnable = 0x8000;
constexpr std::uint16_t kCharacterMapping1D = 0x0040;
constexpr std::uint16_t kHblankIntervalFree = 0x0020;
constexpr std::uint16_t kWindowLayerMask = 0x003FU;
constexpr std::uint16_t kWindowEffectsBit = 0x0020U;
constexpr std::uint8_t kBackdropLayerBit = 5;
constexpr std::uint16_t kForcedBlank = 0x0080;
constexpr std::uint16_t kDisplayFrameSelect = 0x0010;
constexpr std::uint16_t kModeMask = 0x0007;
constexpr std::uint16_t kBgMosaicEnable = 0x0040U;
constexpr std::uint32_t kBackdropColorAddress = 0x05000000;
constexpr std::uint32_t kBitmapBaseAddress = 0x06000000;
constexpr std::uint32_t kBitmapPageSize = 0xA000;
constexpr std::uint16_t kMode5Width = 160;
constexpr std::uint16_t kMode5Height = 128;
// BLDCNT bits 6-7 (GBATEK): 01 = alpha blend, 10 = brightness increase,
// 11 = brightness decrease.
constexpr std::uint16_t kEffectAlpha = 0x0040;
constexpr std::uint16_t kEffectBrightnessIncrease = 0x0080;
constexpr std::uint16_t kEffectBrightnessDecrease = 0x00C0;
constexpr std::uint16_t kColorMask = 0x7FFF;

[[nodiscard]] constexpr std::uint16_t normalize_color(std::uint16_t color) {
  return static_cast<std::uint16_t>(color & kColorMask);
}

[[nodiscard]] constexpr std::int16_t sprite_screen_width(
    const SpriteAttributes& sprite) {
  return static_cast<std::int16_t>(
      sprite.affine && sprite.double_size ? sprite.width * 2U : sprite.width);
}

[[nodiscard]] constexpr std::int16_t sprite_screen_height(
    const SpriteAttributes& sprite) {
  return static_cast<std::int16_t>(
      sprite.affine && sprite.double_size ? sprite.height * 2U : sprite.height);
}

// GBATEK OBJ geometry wraps modulo 512 horizontally / 256 vertically against
// the double-size-aware screen extents.
[[nodiscard]] bool line_intersects_sprite(const SpriteAttributes& sprite,
                                          std::uint16_t scanline) {
  const std::uint32_t delta =
      static_cast<std::uint32_t>(scanline - static_cast<std::uint16_t>(sprite.y));
  return (delta & 0xFFU) <
         static_cast<std::uint32_t>(sprite_screen_height(sprite));
}

[[nodiscard]] bool bg_enabled(std::uint16_t dispcnt, std::uint8_t bg_index) {
  return (dispcnt & static_cast<std::uint16_t>(kBgEnableBase << bg_index)) != 0;
}

[[nodiscard]] bool text_bg_available_in_mode(std::uint8_t mode,
                                             std::uint8_t bg_index) {
  if (mode == 0) {
    return bg_index < 4;
  }
  if (mode == 1) {
    return bg_index < 2;
  }
  return false;
}

[[nodiscard]] bool inside_window_axis(std::uint16_t edges, std::uint16_t position) {
  const auto start = static_cast<std::uint8_t>(edges >> 8U);
  const auto end = static_cast<std::uint8_t>(edges);
  return start <= end ? position >= start && position < end
                      : position >= start || position < end;
}

[[nodiscard]] std::uint16_t window_layer_mask(const PpuRenderControl& control,
                                              std::uint16_t x,
                                              bool win0_on_line, bool win1_on_line,
                                              bool obj_window_hit) {
  const bool win0_on = (control.dispcnt & kWin0Enable) != 0;
  const bool win1_on = (control.dispcnt & kWin1Enable) != 0;
  const bool obj_window_on = (control.dispcnt & kObjWindowEnable) != 0;
  if (!win0_on && !win1_on && !obj_window_on) {
    // Windowing disabled in DISPCNT: the window circuit is bypassed and every
    // layer is visible regardless of WINOUT. Games commonly leave WINOUT at
    // its power-on 0 (mGBA behaves the same way); applying WINOUT here blanked
    // real-game output (issue #15).
    return kWindowLayerMask;
  }
  if (win0_on && win0_on_line && inside_window_axis(control.win0h, x)) {
    return static_cast<std::uint16_t>(control.winin & kWindowLayerMask);
  }
  if (win1_on && win1_on_line && inside_window_axis(control.win1h, x)) {
    return static_cast<std::uint16_t>((control.winin >> 8) & kWindowLayerMask);
  }
  if (obj_window_on && obj_window_hit) {
    // WINOUT high byte controls the OBJ-window region.
    return static_cast<std::uint16_t>((control.winout >> 8) & kWindowLayerMask);
  }
  return static_cast<std::uint16_t>(control.winout & kWindowLayerMask);
}

[[nodiscard]] std::uint16_t mosaic_block(std::uint16_t coord, std::uint16_t size) {
  return size <= 1 ? coord : static_cast<std::uint16_t>((coord / size) * size);
}

[[nodiscard]] std::uint16_t alpha_blend_channel(std::uint16_t first,
                                                std::uint16_t second,
                                                std::uint16_t eva,
                                                std::uint16_t evb) {
  const std::uint32_t blended = (first * eva + second * evb) >> 4;
  return static_cast<std::uint16_t>(blended > 31U ? 31U : blended);
}

[[nodiscard]] std::uint16_t alpha_blend(std::uint16_t top, std::uint16_t bottom,
                                        std::uint16_t eva, std::uint16_t evb) {
  top = normalize_color(top);
  bottom = normalize_color(bottom);
  std::uint16_t result = 0;
  for (std::uint16_t shift = 0; shift <= 10; shift += 5) {
    const std::uint16_t first = static_cast<std::uint16_t>((top >> shift) & 0x1FU);
    const std::uint16_t second =
        static_cast<std::uint16_t>((bottom >> shift) & 0x1FU);
    result = static_cast<std::uint16_t>(
        result |
        (alpha_blend_channel(first, second, eva, evb) << shift));
  }
  return result;
}

[[nodiscard]] std::uint16_t brightness_blend(std::uint16_t color,
                                             std::uint16_t amount,
                                             bool increase) {
  color = normalize_color(color);
  std::uint16_t red = static_cast<std::uint16_t>(color & 0x1FU);
  std::uint16_t green = static_cast<std::uint16_t>((color >> 5) & 0x1FU);
  std::uint16_t blue = static_cast<std::uint16_t>((color >> 10) & 0x1FU);
  const auto apply = [&](std::uint16_t channel) -> std::uint16_t {
    if (increase) {
      return static_cast<std::uint16_t>(channel + (((31U - channel) * amount) >> 4));
    }
    return static_cast<std::uint16_t>(channel - ((channel * amount) >> 4));
  };
  red = apply(red);
  green = apply(green);
  blue = apply(blue);
  return static_cast<std::uint16_t>(red | (green << 5) | (blue << 10));
}

[[nodiscard]] std::optional<std::uint16_t> fetch_bitmap_pixel(
    const MemoryBus& memory, const PpuRenderControl& control, std::uint8_t mode,
    std::int32_t x, std::int32_t y) {
  const auto width = mode == 5 ? kMode5Width : PpuRenderer::kScreenWidth;
  const auto height = mode == 5 ? kMode5Height : PpuRenderer::kScreenHeight;
  // GBATEK, Area Overflow: bitmap backgrounds always clip, including
  // when the affine tile-map wraparound bit (BG2CNT.13) is set.
  if (x < 0 || y < 0 || x >= width || y >= height) {
    return std::nullopt;
  }
  const std::uint32_t offset = static_cast<std::uint32_t>(y * width + x);
  const std::uint32_t page =
      (control.dispcnt & kDisplayFrameSelect) != 0 ? kBitmapPageSize : 0;
  if (mode == 4) {
    const std::optional<std::uint8_t> color_index =
        memory.read8(kBitmapBaseAddress + page + offset);
    if (!color_index.has_value() || color_index.value() == 0) {
      return std::nullopt;
    }
    return memory.read16(kBackdropColorAddress + static_cast<std::uint32_t>(color_index.value()) * 2U);
  }
  return memory.read16(kBitmapBaseAddress + (mode == 5 ? page : 0U) + offset * 2U);
}

struct PixelCandidate {
  std::uint16_t color;
  std::uint8_t layer_bit;
  std::uint8_t priority;
};

[[nodiscard]] bool precedes(const PixelCandidate& candidate,
                            const PixelCandidate& other) {
  if (candidate.priority != other.priority) {
    return candidate.priority < other.priority;
  }
  // At equal priority OBJ precedes BG0, BG1, BG2, BG3, then backdrop.
  const unsigned candidate_order = candidate.layer_bit == 4 ? 0 : candidate.layer_bit + 1U;
  const unsigned other_order = other.layer_bit == 4 ? 0 : other.layer_bit + 1U;
  return candidate_order < other_order;
}

struct AffineParams {
  std::int32_t pa = 0;
  std::int32_t pc = 0;
  std::int32_t line_x = 0;
  std::int32_t line_y = 0;
};

[[nodiscard]] std::int32_t sign_extend_reference(std::uint32_t raw28) {
  // BGxX/Y are signed 28-bit values with eight fractional bits.
  const std::uint32_t value = raw28 & 0x0FFFFFFFU;
  if ((value & 0x08000000U) == 0) {
    return static_cast<std::int32_t>(value);
  }
  return static_cast<std::int32_t>(value) - 0x10000000;
}

[[nodiscard]] std::int32_t sign_extend_affine_param(std::uint16_t raw) {
  const std::int32_t value = raw;
  return (raw & 0x8000U) != 0 ? value - 0x10000 : value;
}

[[nodiscard]] std::int32_t fixed_8_8_to_integer_floor(std::int32_t value) {
  if (value >= 0) {
    return value / 256;
  }
  const std::int64_t magnitude = -static_cast<std::int64_t>(value);
  return -static_cast<std::int32_t>((magnitude + 255) / 256);
}

}  // namespace

PpuRenderer::PpuRenderer() {
  clear();
}

void PpuRenderer::clear(std::uint16_t color) {
  framebuffer_.fill(color);
}

PpuRenderStats PpuRenderer::render_scanline(const MemoryBus& memory,
                                            const PpuRenderControl& control,
                                            std::uint16_t scanline,
                                            const MemoryBus::Oam* evaluated_oam) {
  if (scanline >= kScreenHeight) {
    return {scanline, 0, 0, false};
  }

  const std::uint8_t mode = static_cast<std::uint8_t>(control.dispcnt & kModeMask);
  const bool supported_mode = mode <= 5;
  if (!supported_mode) {
    // Modes 6-7 do not exist on hardware; real units output white rather than
    // repeating the backdrop. (Deviation marker: exact open-circuit behavior
    // of the display matrix on illegal modes is UNVERIFIED-vs-hardware.)
    for (std::uint16_t x = 0; x < kScreenWidth; ++x) {
      framebuffer_.at(static_cast<std::uint32_t>(scanline) * kScreenWidth + x) = 0x7FFF;
    }
    return {scanline, 0, 0, false};
  }

  const bool obj_enabled = (control.dispcnt & kObjEnable) != 0;
  const bool obj_window_enabled = (control.dispcnt & kObjWindowEnable) != 0;
  const bool character_mapping_1d = (control.dispcnt & kCharacterMapping1D) != 0;
  const std::uint16_t backdrop =
      normalize_color(memory.read16(kBackdropColorAddress).value_or(0));
  std::uint16_t bg_pixels = 0;
  std::uint16_t obj_pixels = 0;
  std::uint16_t bitmap_pixels = 0;
  std::uint16_t window_masked_pixels = 0;
  std::uint16_t blend_pixels = 0;

  if ((control.dispcnt & kForcedBlank) != 0) {
    for (std::uint16_t x = 0; x < kScreenWidth; ++x) {
      framebuffer_.at(static_cast<std::uint32_t>(scanline) * kScreenWidth + x) = 0x7FFF;
    }
    return {scanline, 0, 0, supported_mode, true};
  }

  std::array<SpriteAttributes, PpuSpriteFetcher::kSpriteCount> active_sprites{};
  std::array<std::uint16_t, PpuSpriteFetcher::kSpriteCount> active_sprite_ends{};
  std::size_t active_sprite_count = 0;
  // Nominal per-line OBJ allowance (GBATEK LCD OBJ overview). Transparent
  // texels still cost work; affine double-size uses its drawing-area width.
  // The last OBJ keeps the prefix that fits this nominal allowance. Exact OAM
  // fetch overlap and the hardware's final-pixel cutoff remain unmodeled,
  // as does preceding-line fetch timing in this snapshot renderer. Do not
  // treat this work model as a cycle-exact pipeline.
  std::uint16_t obj_cycles_remaining =
      (control.dispcnt & kHblankIntervalFree) != 0 ? 954U : 1210U;
  if (obj_enabled) {
    for (std::uint16_t index = 0; index < PpuSpriteFetcher::kSpriteCount; ++index) {
      const std::optional<SpriteAttributes> sprite =
          PpuSpriteFetcher::read_sprite(memory, index, evaluated_oam);
      if (!sprite.has_value() || sprite->disabled ||
          !line_intersects_sprite(sprite.value(), scanline)) {
        continue;
      }
      if (obj_cycles_remaining == 0) {
        break;
      }
      const auto width = static_cast<std::uint16_t>(sprite_screen_width(*sprite));
      // Skip the invisible left prefix before spending pixel-fetch work.
      // Normal fetches produce pairs, so an edge-crossing pair still costs
      // work; affine fetches produce individual pixels. Right overflow keeps
      // consuming work. OAM scanning/setup for fully clipped OBJs is not modeled.
      std::uint16_t left_prefix = 0;
      if (sprite->x < 0) {
        const auto offscreen = static_cast<std::uint16_t>(-sprite->x);
        left_prefix = offscreen < width ? offscreen : width;
        if (!sprite->affine) {
          left_prefix &= 0xFFFEU;
        }
      }
      const auto fetch_width = static_cast<std::uint16_t>(width - left_prefix);
      if (fetch_width == 0) {
        continue;
      }
      const std::uint16_t cycles = sprite->affine ? 10U + fetch_width * 2U : fetch_width;
      std::uint16_t admitted_width = fetch_width;
      if (cycles > obj_cycles_remaining) {
        admitted_width = sprite->affine
                             ? (obj_cycles_remaining > 10U
                                    ? (obj_cycles_remaining - 10U) / 2U
                                    : 0U)
                             : obj_cycles_remaining;
      }
      if (admitted_width == 0) {
        break;
      }
      active_sprites.at(active_sprite_count) = sprite.value();
      active_sprite_ends.at(active_sprite_count++) = left_prefix + admitted_width;
      obj_cycles_remaining = cycles >= obj_cycles_remaining
                                 ? 0U
                                 : obj_cycles_remaining - cycles;
    }
  }

  const std::uint16_t bg_mosaic_w = static_cast<std::uint16_t>((control.mosaic & 0xFU) + 1U);
  const std::uint16_t bg_mosaic_h =
      static_cast<std::uint16_t>(((control.mosaic >> 4) & 0xFU) + 1U);
  const std::uint16_t obj_mosaic_w =
      static_cast<std::uint16_t>(((control.mosaic >> 8) & 0xFU) + 1U);
  const std::uint16_t obj_mosaic_h =
      static_cast<std::uint16_t>(((control.mosaic >> 12) & 0xFU) + 1U);

  // Background control registers are constant for this scanline. Decode them
  // once rather than repeating the same work for every visible pixel.
  std::array<BgControl, 4> decoded_bg{};
  for (std::size_t index = 0; index < decoded_bg.size(); ++index) {
    decoded_bg[index] = PpuBackgroundFetcher::decode_control(control.bg_control[index]);
  }

  std::array<AffineParams, 4> affine_params{};
  const unsigned affine_bg_end = mode == 0 ? 2 : (mode == 2 ? 4 : 3);
  for (unsigned index = 2; index < affine_bg_end; ++index) {
    auto& params = affine_params[index];
    params.pa = sign_extend_affine_param(control.bg_affine_pa[index]);
    params.pc = sign_extend_affine_param(control.bg_affine_pc[index]);
    const auto static_row = (decoded_bg[index].raw & kBgMosaicEnable) != 0
                                ? mosaic_block(scanline, bg_mosaic_h) : scanline;
    const auto y = control.current_affine_origins ? 0 : static_row;
    params.line_x = sign_extend_reference(control.bg_reference_x[index]) +
                    sign_extend_affine_param(control.bg_affine_pb[index]) * y;
    params.line_y = sign_extend_reference(control.bg_reference_y[index]) +
                    sign_extend_affine_param(control.bg_affine_pd[index]) * y;
  }

  // Resolve each OBJ row once, in OAM order, before background composition.
  // Work admission above still accounts for occluded and transparent objects.
  std::array<std::optional<PixelCandidate>, kScreenWidth> obj_row{};
  std::array<bool, kScreenWidth> obj_semi_row{};
  std::array<bool, kScreenWidth> obj_window_row{};
  for (std::size_t index = 0; index < active_sprite_count; ++index) {
    const auto& sprite = active_sprites.at(index);
    if (sprite.obj_window && !obj_window_enabled) continue;
    if (mode >= 3 && sprite.tile_id < 512) continue;
    const int start_x = sprite.x < 0 ? 0 : sprite.x;
    const int right = sprite.x + active_sprite_ends.at(index);
    const int end_x = right < kScreenWidth ? right : kScreenWidth;
    auto local_y = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(scanline) -
         static_cast<std::uint32_t>(static_cast<std::uint16_t>(sprite.y))) & 0xFFU);
    const bool color_mosaic = sprite.mosaic_enabled && !sprite.obj_window;
    if (color_mosaic) {
      local_y = static_cast<std::uint8_t>(mosaic_block(local_y, obj_mosaic_h));
    }
    for (int x = start_x; x < end_x; ++x) {
      if (sprite.obj_window ? obj_window_row[x] : obj_row[x].has_value()) continue;
      auto local_x = static_cast<std::uint8_t>(x - sprite.x);
      if (color_mosaic) {
        local_x = static_cast<std::uint8_t>(mosaic_block(local_x, obj_mosaic_w));
      }
      const auto pixel = PpuSpriteFetcher::fetch_sprite_pixel(
          memory, sprite, local_x, local_y, character_mapping_1d, evaluated_oam);
      if (!pixel.has_value() || pixel->transparent) continue;
      if (sprite.obj_window) {
        obj_window_row[x] = true;
      } else {
        obj_row[x] = PixelCandidate{normalize_color(pixel->color), 4, sprite.priority};
        obj_semi_row[x] = sprite.semi_transparent;
      }
    }
  }

  // BLDALPHA and BLDY weights are unsigned sixteenths, with 0x10..0x1F all equal to 1.
  const auto eva = std::min(16U, control.bldalpha & 0x1FU);
  const auto evb = std::min(16U, (control.bldalpha >> 8) & 0x1FU);
  const auto evy = std::min(16U, control.bldy & 0x1FU);
  const bool win0_on_line = control.vertical_window_mask
      ? (*control.vertical_window_mask & 1U) != 0 : inside_window_axis(control.win0v, scanline);
  const bool win1_on_line = control.vertical_window_mask
      ? (*control.vertical_window_mask & 2U) != 0 : inside_window_axis(control.win1v, scanline);
  for (std::uint16_t x = 0; x < kScreenWidth; ++x) {
    const bool obj_window_hit = obj_window_row[x];
    const std::uint16_t layer_mask =
        window_layer_mask(control, x, win0_on_line, win1_on_line, obj_window_hit);
    if (layer_mask == 0) {
      ++window_masked_pixels;
    }

    PixelCandidate best{backdrop, kBackdropLayerBit, 4};
    PixelCandidate second{backdrop, kBackdropLayerBit, 4};
    bool winner_is_semi_transparent = false;
    const auto consider = [&](PixelCandidate candidate) {
      if (precedes(candidate, best)) {
        second = best;
        best = candidate;
        return true;
      } else if (precedes(candidate, second)) {
        second = candidate;
      }
      return false;
    };

    if (layer_mask != 0) {
      if (text_bg_available_in_mode(mode, 0)) {
        for (std::uint8_t bg_index = 0; bg_index < 4; ++bg_index) {
          if (!text_bg_available_in_mode(mode, bg_index) ||
              !bg_enabled(control.dispcnt, bg_index) ||
              (layer_mask & static_cast<std::uint16_t>(1U << bg_index)) == 0) {
            continue;
          }
          const BgControl& bg = decoded_bg.at(bg_index);
          std::uint16_t sample_x = x;
          std::uint16_t sample_y = scanline;
          if ((bg.raw & kBgMosaicEnable) != 0) {
            sample_x = mosaic_block(sample_x, bg_mosaic_w);
            sample_y = mosaic_block(sample_y, bg_mosaic_h);
          }
          const auto rise = control.text.enabled_at[bg_index];
          if (rise != 0) {
            // Text map fetches repeat every eight dots, staggered by layer.
            // Estimate the live enable gate one dot before palette selection
            // (cycle 46). A missed request leaves the previous tile in place
            // until the next map slot. Sub-dot edge timing is approximate.
            if (rise >= 42U + 4U * x) continue;
            const auto column = (sample_x + control.bg_scroll_x[bg_index]) & 7U;
            const auto map_cycle = 32U + bg_index + 4U * sample_x - 4U * column;
            if (rise >= map_cycle) {
              const auto index = control.text.tile[bg_index][column];
              if (index != 0) {
                const auto color = memory.read_video16(
                    PpuBackgroundFetcher::kPaletteBase + 2U * index);
                if (color && consider({normalize_color(*color), bg_index, bg.priority})) ++bg_pixels;
              }
              continue;
            }
          }
          const std::optional<BgPixel> bg_pixel = PpuBackgroundFetcher::fetch_text_pixel(
              memory, bg,
              static_cast<std::uint16_t>(sample_x + control.bg_scroll_x.at(bg_index)),
              static_cast<std::uint16_t>(sample_y + control.bg_scroll_y.at(bg_index)));
          if (!bg_pixel.has_value() || bg_pixel->transparent) {
            continue;
          }
          const PixelCandidate candidate{
              normalize_color(bg_pixel->color), bg_index, bg.priority};
          if (consider(candidate)) {
            ++bg_pixels;
          }
        }
      }
      for (std::uint8_t bg_index = 2; bg_index < affine_bg_end; ++bg_index) {
        if (!bg_enabled(control.dispcnt, bg_index) ||
            (layer_mask & static_cast<std::uint16_t>(1U << bg_index)) == 0) {
          continue;
        }
        const auto& bg = decoded_bg[bg_index];
        const auto& params = affine_params[bg_index];
        const auto dx = (bg.raw & kBgMosaicEnable) != 0 ? mosaic_block(x, bg_mosaic_w) : x;
        const auto tex_x = fixed_8_8_to_integer_floor(params.line_x + params.pa * dx);
        const auto tex_y = fixed_8_8_to_integer_floor(params.line_y + params.pc * dx);
        if (mode >= 3) {
          const auto pixel = fetch_bitmap_pixel(memory, control, mode, tex_x, tex_y);
          if (pixel.has_value()) {
            ++bitmap_pixels;
            consider(PixelCandidate{normalize_color(*pixel), bg_index, bg.priority});
          }
        } else {
          const auto pixel = PpuBackgroundFetcher::fetch_affine_pixel(memory, bg, tex_x, tex_y);
          if (pixel.has_value() && !pixel->transparent &&
              consider(PixelCandidate{normalize_color(pixel->color), bg_index, bg.priority})) {
            ++bg_pixels;
          }
        }
      }

      if (obj_enabled &&
          (layer_mask & static_cast<std::uint16_t>(1U << 4)) != 0) {
        // Hardware resolves OBJ-to-OBJ priority before mixing the OBJ layer
        // with backgrounds. Only the lowest-numbered opaque OBJ survives.
        const auto& obj_candidate = obj_row[x];
        const bool obj_semi_transparent = obj_semi_row[x];
        if (obj_candidate.has_value()) {
          if (consider(*obj_candidate)) {
            ++obj_pixels;
            winner_is_semi_transparent = obj_semi_transparent;
          }
        }
      }
    }

    std::uint16_t color = normalize_color(best.color);
    bool blended = false;
    const std::uint16_t effect = static_cast<std::uint16_t>(control.bldcnt & 0x00C0U);
    const bool effects_allowed = (layer_mask & kWindowEffectsBit) != 0;
    const bool first_target =
        (control.bldcnt & static_cast<std::uint16_t>(1U << best.layer_bit)) != 0;
    // The backdrop initializes both slots, but has no layer below it.
    const bool second_target = best.layer_bit != kBackdropLayerBit &&
        (control.bldcnt & static_cast<std::uint16_t>(1U << (second.layer_bit + 8U))) != 0;
    const bool forced_obj_alpha = best.layer_bit == 4 && winner_is_semi_transparent;
    const bool do_alpha =
        effects_allowed && second_target && (forced_obj_alpha ||
                            (effect == kEffectAlpha && first_target));
    const bool do_brightness =
        effects_allowed && !do_alpha &&
        (effect == kEffectBrightnessIncrease ||
         effect == kEffectBrightnessDecrease) &&
        first_target;
    if (do_alpha) {
      color = alpha_blend(best.color, second.color, eva, evb);
      blended = true;
    } else if (do_brightness && evy != 0) {
      color = brightness_blend(color, evy, effect == kEffectBrightnessIncrease);
      blended = true;
    }
    if (blended) {
      ++blend_pixels;
    }
    framebuffer_.at(static_cast<std::uint32_t>(scanline) * kScreenWidth + x) =
        normalize_color(color);
  }

  return {scanline, bg_pixels, obj_pixels, supported_mode, false, bitmap_pixels,
          window_masked_pixels, blend_pixels};
}

std::uint16_t PpuRenderer::pixel(std::uint16_t x, std::uint16_t y) const {
  if (x >= kScreenWidth || y >= kScreenHeight) {
    return 0;
  }
  return framebuffer_.at(static_cast<std::uint32_t>(y) * kScreenWidth + x);
}

const PpuRenderer::Framebuffer& PpuRenderer::framebuffer() const {
  return framebuffer_;
}

}  // namespace gba::core
