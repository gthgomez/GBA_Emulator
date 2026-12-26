#include "gba/core/apu.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>

#include "test_helpers.hpp"

namespace {
using gba::core::Apu;

void guest_tone_timing() {
  Apu pulse;
  pulse.write_soundcnt_x(0x80);
  pulse.write_soundcnt_l(0x0207);
  pulse.write_psg(4, 0xF0BF);  // Channel 2, 50% duty, one length clock.
  pulse.write_psg(6, 0xC780);
  // At 131072 / (2048 - 1920) Hz, a duty step takes 2048 CPU cycles.
  (void)pulse.tick(512);
  const auto quarter = pulse.last_mixed_sample();
  pulse.write_soundcnt_h(1);
  (void)pulse.tick(512);
  const auto half = pulse.last_mixed_sample();
  pulse.write_soundcnt_h(2);
  (void)pulse.tick(512);
  const auto full = pulse.last_mixed_sample();
  expect(quarter.left == 0 && quarter.right > 0 && half.right == quarter.right * 2 &&
             full.right == quarter.right * 4, "PSG ratio and right-only routing apply");
  (void)pulse.tick(8192 - 1536);
  expect(pulse.last_mixed_sample().right == -full.right, "50% pulse changes at half period");
  (void)pulse.tick(65535 - 8192);
  expect(pulse.psg_channel_enabled(1), "length holds until the 256 Hz edge");
  (void)pulse.tick(1);
  expect(pulse.soundcnt_x() == 0x80 && pulse.last_mixed_sample().right == 0,
         "expired length removes output and channel status");

  Apu sweep;
  sweep.write_soundcnt_x(0x80);
  sweep.write_psg(0, 0x11);
  sweep.write_psg(1, 0xF080);
  sweep.write_psg(2, 0x8600);
  expect(!sweep.psg_channel_enabled(0), "initial positive sweep overflow stops the pulse");
  sweep.write_psg(2, 0x8400);
  expect(sweep.psg_channel_enabled(0), "a valid retrigger starts the pulse");
  (void)sweep.tick(65536);
  expect(!sweep.psg_channel_enabled(0) && sweep.save_state().psg.sweep_shadow == 1536,
         "second overflow check follows the first positive sweep update");
  sweep.write_psg(0, 0x19);
  sweep.write_psg(2, 0x8400);
  (void)sweep.tick(131072);
  expect(sweep.save_state().psg.sweep_shadow == 512, "negative sweep halves the shadow");
  sweep.write_psg(0, 0x11);
  expect(!sweep.psg_channel_enabled(0), "changing direction after a subtraction stops sweep");
}

void guest_wave_and_noise() {
  Apu wave;
  wave.write_soundcnt_x(0x80);
  wave.write_soundcnt_l(0x4400);
  wave.write_soundcnt_h(2);
  wave.write_wave_ram(0, 0xAB89);  // Bank 1.
  wave.write_psg(8, 0x0040);
  wave.write_wave_ram(0, 0);      // Bank 0.
  wave.write_psg(8, 0x00A0);
  wave.write_psg(9, 0x8000);     // Force 75% even when normal volume is mute.
  wave.write_psg(10, 0x8780);    // One nibble per 1024 CPU cycles.
  (void)wave.tick(512);
  expect(wave.last_mixed_sample().left == 720 && wave.wave_ram(0) == 0xAB89,
         "guest wave starts on the selected bank and CPU sees the opposite one");
  (void)wave.tick(32 * 1024 - 512);
  expect(wave.last_mixed_sample().left == -48, "64-digit mode enters the second bank");
  (void)wave.tick(1024);
  expect(wave.last_mixed_sample().right == -144, "second nibble follows the high nibble");
  (void)wave.tick(31 * 1024);
  expect(wave.last_mixed_sample().left == 720, "64-digit playback wraps to its first bank");
  wave.write_psg(8, 0);
  expect(!wave.psg_channel_enabled(2), "NR30 clears wave status immediately");
  wave.set_wave_bank_select(true);
  wave.configure_wave_channel(1, 128);
  (void)wave.tick(96 * Apu::kCpuCyclesPerAudioSample);
  expect(!wave.save_state().psg.active() && wave.load_state(wave.save_state()),
         "direct configuration releases guest dividers for long wave periods");
  wave.write_psg(9, 0x2000);
  expect(wave.read_psg(8) == 0x40 && wave.load_state(wave.save_state()),
         "switching back to guest latches preserves the selected bank");

  Apu noise;
  noise.write_soundcnt_x(0x80);
  noise.write_psg(12, 0xF000);
  noise.write_psg(14, 0x8008);
  (void)noise.tick(31);
  expect(noise.save_state().noise_channel.lfsr == 0x7FFF, "noise waits for divisor zero's edge");
  (void)noise.tick(1);
  expect(noise.save_state().noise_channel.lfsr == 0x3FBF, "7-bit feedback reaches bit six");
  noise.write_psg(14, 0x8021);
  (void)noise.tick(256);
  expect(noise.save_state().noise_channel.lfsr == 0x3FFF, "15-bit noise uses shifted divisor");
}

void guest_batching_and_restore() {
  Apu batch;
  batch.write_soundcnt_x(0x80);
  batch.write_soundcnt_l(0xFF77);
  batch.write_psg(4, 0xC180);
  batch.write_psg(6, 0x87EF);  // 272 CPU cycles per step, fractional in mixer samples.
  batch.write_psg(12, 0x2900);
  batch.write_psg(14, 0x8008);
  (void)batch.tick(207);
  const auto snapshot = batch.save_state();
  Apu split;
  expect(split.load_state(snapshot), "mid-divider snapshot restores");
  constexpr auto duration = 7 * Apu::kCpuCyclesPerFrameSequencerStep;
  (void)batch.tick(duration);
  for (unsigned i = 0; i < duration / 137U; ++i) (void)split.tick(137);
  (void)split.tick(duration % 137U);
  expect(split.state_hash() == batch.state_hash(), "scheduler batching preserves PCM and phase");
  const auto mixed = batch.save_state();
  expect(mixed.square_channels[1].volume == 11 && mixed.noise_channel.volume == 3,
         "64 Hz envelope tick updates decreasing and increasing volumes");
  const auto before = batch.state_hash();
  auto invalid = snapshot;
  invalid.psg.cycles_until_edge[1] = 0;
  expect(!batch.load_state(invalid), "active guest divider cannot be zero");
  invalid = snapshot;
  invalid.psg.registers[5] = 1;
  expect(!batch.load_state(invalid), "unmapped register cannot carry state");
  invalid = snapshot;
  invalid.psg.length[3] = 65;
  expect(!batch.load_state(invalid), "out-of-range length rejected");
  invalid = snapshot;
  invalid.audio_cycle_remainder = 512;
  expect(!batch.load_state(invalid) && before == batch.state_hash(),
         "rejected snapshots never alter the running mixer");
}
}  // namespace

int main() {
  using gba::core::Apu;
  using gba::core::DirectSoundChannel;

  guest_tone_timing();
  guest_wave_and_noise();
  guest_batching_and_restore();

  Apu apu;
  expect(!apu.master_enabled(), "APU master starts disabled");
  expect(apu.soundcnt_l() == 0, "SOUNDCNT_L resets clear");
  expect(apu.soundcnt_h() == 0, "SOUNDCNT_H resets clear");
  expect(apu.soundcnt_x() == 0, "SOUNDCNT_X resets clear");
  expect(apu.soundbias() == 0x0200, "SOUNDBIAS resets to midpoint bias");
  expect(apu.frame_step() == 0, "frame sequencer step resets");
  expect(apu.frame_step_count() == 0, "frame sequencer count resets");
  expect(apu.fifo_size(DirectSoundChannel::a) == 0, "FIFO A resets empty");
  expect(apu.fifo_size(DirectSoundChannel::b) == 0, "FIFO B resets empty");

  apu.write_soundcnt_l(0xFFFF);
  apu.write_soundcnt_h(0xFFFF);
  apu.write_soundbias(0xFFFF);
  apu.write_wave_ram(0, 0xBEEF);
  apu.write_fifo(DirectSoundChannel::b, 0x11223344);
  expect(apu.soundcnt_l() == 0, "disabled APU ignores SOUNDCNT_L writes");
  expect(apu.soundcnt_h() == 0x770F, "disabled APU stores masked SOUNDCNT_H");
  expect(apu.soundbias() == 0xC3FE, "disabled APU stores masked SOUNDBIAS");
  expect(!apu.direct_sound_enabled(DirectSoundChannel::b) &&
             !apu.direct_sound_uses_timer(DirectSoundChannel::b, 1) &&
             !apu.timer_overflow(1).fifo_b.produced,
         "preconfigured routes cannot consume samples while master sound is off");
  expect(apu.wave_ram(0) == 0xBEEF,
         "wave RAM writes land while disabled (DMA preloads must survive)");
  expect(apu.fifo_size(DirectSoundChannel::b) == 4,
         "FIFO writes land while disabled (DMA preloads must survive)");

  apu.write_soundcnt_x(0x0080);
  expect(apu.master_enabled(), "SOUNDCNT_X bit 7 enables master sound");
  expect(apu.soundcnt_x() == 0x0080, "SOUNDCNT_X exposes master enable");
  expect(apu.direct_sound_uses_timer(DirectSoundChannel::b, 1) &&
             apu.soundbias() == 0xC3FE,
         "master enable activates the preconfigured timer and preserves bias");

  apu.write_soundcnt_h(0x8800);
  expect(apu.fifo_size(DirectSoundChannel::b) == 0,
         "FIFO reset pulses clear the pre-enable preload");

  apu.write_soundcnt_l(0xFFFF);
  expect(apu.soundcnt_l() == 0xFF77, "SOUNDCNT_L masks writable bits");
  apu.write_soundbias(0xFFFF);
  expect(apu.soundbias() == 0xC3FE, "SOUNDBIAS masks bit 0 and bits 10 through 13");
  for (std::uint16_t mode = 0; mode < 4; ++mode) {
    const auto bias = static_cast<std::uint16_t>((mode << 14U) | 0x0200U);
    apu.write_soundbias(bias);
    expect(apu.soundbias() == bias, "both SOUNDBIAS resolution bits round-trip");
  }
  apu.write_wave_ram(2, 0xBEEF);
  expect(apu.wave_ram(2) == 0xBEEF, "enabled APU stores wave RAM");

  apu.write_soundcnt_h(0xFFFF);
  expect(apu.soundcnt_h() == 0x770F, "SOUNDCNT_H masks writable bits and reset pulses");
  expect(apu.direct_sound_enabled(DirectSoundChannel::a), "direct sound A route enables channel");
  expect(apu.direct_sound_enabled(DirectSoundChannel::b), "direct sound B route enables channel");
  expect(apu.direct_sound_uses_timer(DirectSoundChannel::a, 1),
         "direct sound A timer bit selects timer 1");
  expect(apu.direct_sound_uses_timer(DirectSoundChannel::b, 1),
         "direct sound B timer bit selects timer 1");
  expect(!apu.direct_sound_uses_timer(DirectSoundChannel::a, 0),
         "direct sound A ignores unselected timer");
  expect(!apu.direct_sound_uses_timer(DirectSoundChannel::b, 2),
         "direct sound B rejects timers outside 0/1");

  apu.write_fifo(DirectSoundChannel::a, 0x04030201);
  apu.write_fifo(DirectSoundChannel::a, 0x08070605);
  expect(apu.fifo_size(DirectSoundChannel::a) == 8, "FIFO A stores two words");
  expect(apu.fifo_refill_needed(DirectSoundChannel::a), "FIFO A below threshold asks refill");
  apu.write_fifo(DirectSoundChannel::b, 0xFCFDFEFF);
  expect(apu.fifo_size(DirectSoundChannel::b) == 4, "FIFO B stores one word");
  const gba::core::DirectSoundTimerResult timer0 = apu.timer_overflow(0);
  expect(!timer0.fifo_a.produced, "timer0 does not pop FIFO A when timer1 selected");
  expect(!timer0.fifo_b.produced, "timer0 does not pop FIFO B when timer1 selected");
  const gba::core::DirectSoundTimerResult timer1 = apu.timer_overflow(1);
  expect(timer1.fifo_a.produced, "timer1 pops FIFO A");
  expect(timer1.fifo_a.sample == 1, "FIFO A pops little-endian byte 0 first");
  expect(timer1.fifo_a.refill_request, "FIFO A pop reports refill request when low");
  expect(timer1.fifo_b.produced, "timer1 pops FIFO B");
  expect(timer1.fifo_b.sample == -1, "FIFO B stores samples as signed 8-bit values");
  expect(apu.fifo_size(DirectSoundChannel::a) == 7, "FIFO A size decreases after pop");
  expect(apu.fifo_size(DirectSoundChannel::b) == 3, "FIFO B size decreases after pop");

  apu.write_soundcnt_h(0x0800);
  expect(apu.fifo_size(DirectSoundChannel::a) == 0, "FIFO A reset pulse clears FIFO");
  expect(apu.soundcnt_h() == 0, "FIFO A reset pulse is not stored");

  for (std::uint8_t word = 0; word < 9; ++word) {
    apu.write_fifo(DirectSoundChannel::a,
                   static_cast<std::uint32_t>(0x03020100U + word * 0x04040404U));
  }
  expect(apu.fifo_size(DirectSoundChannel::a) == Apu::kFifoCapacity,
         "FIFO A saturates at 32 samples");
  expect(!apu.fifo_refill_needed(DirectSoundChannel::a), "full FIFO A does not ask refill");

  expect(!apu.tick(Apu::kCpuCyclesPerFrameSequencerStep - 1).has_value(),
         "frame sequencer waits for full 32768 cycles");
  expect(apu.frame_cycle_remainder() == Apu::kCpuCyclesPerFrameSequencerStep - 1,
         "frame sequencer keeps cycle remainder");
  const std::optional<gba::core::ApuFrameStep> step1 = apu.tick(1);
  expect(step1.has_value(), "frame sequencer emits event at 32768 cycles");
  expect(step1->step == 1, "frame sequencer advances to step 1");
  expect(!step1->length_clock, "frame sequencer step 1 does not clock length");
  expect(!step1->sweep_clock, "frame sequencer step 1 does not clock sweep");
  expect(!step1->envelope_clock, "frame sequencer step 1 does not clock envelope");
  expect(apu.frame_step_count() == 1, "frame sequencer count increments");
  const std::optional<gba::core::ApuFrameStep> step2 =
      apu.tick(Apu::kCpuCyclesPerFrameSequencerStep);
  expect(step2.has_value(), "frame sequencer reaches step 2");
  expect(step2->step == 2, "frame sequencer reports step 2");
  expect(step2->length_clock, "frame sequencer step 2 clocks length");
  expect(step2->sweep_clock, "frame sequencer step 2 clocks sweep");
  const std::optional<gba::core::ApuFrameStep> step3 =
      apu.tick(Apu::kCpuCyclesPerFrameSequencerStep);
  expect(step3.has_value(), "frame sequencer reaches step 3");
  expect(step3->step == 3, "frame sequencer reports step 3");
  for (std::uint8_t i = 0; i < 4; ++i) {
    const std::optional<gba::core::ApuFrameStep> ignored_step =
        apu.tick(Apu::kCpuCyclesPerFrameSequencerStep);
    expect(ignored_step.has_value(), "frame sequencer advances through later steps");
  }
  const std::optional<gba::core::ApuFrameStep> step0 =
      apu.tick(Apu::kCpuCyclesPerFrameSequencerStep);
  expect(step0.has_value(), "frame sequencer wraps after step 7");
  expect(step0->step == 0, "frame sequencer wraps to step 0");
  expect(step0->length_clock, "frame sequencer step 0 clocks length");
  const std::optional<gba::core::ApuFrameStep> step7 =
      apu.tick(Apu::kCpuCyclesPerFrameSequencerStep * 7U);
  expect(step7.has_value(), "frame sequencer can emit later event");
  expect(step7->step == 7, "large tick advances through multiple frame steps");
  expect(step7->envelope_clock, "frame sequencer step 7 clocks envelope");
  expect(apu.frame_step_count() == 15, "large tick increments total frame-step count");

  Apu audio;
  expect(!audio.tick(Apu::kCpuCyclesPerAudioSample).has_value(),
         "disabled APU does not generate audio samples");
  expect(audio.available_audio_samples() == 0,
         "disabled APU leaves audio buffer empty");

  audio.write_soundcnt_x(0x0080);
  audio.write_soundcnt_h(0x0304);
  audio.write_fifo(DirectSoundChannel::a, 0x00000040);
  expect(!audio.tick(Apu::kCpuCyclesPerAudioSample - 1U).has_value(),
         "audio resampler waits for full sample interval");
  expect(audio.available_audio_samples() == 0,
         "partial audio interval does not publish sample");
  const gba::core::DirectSoundTimerResult audio_timer = audio.timer_overflow(0);
  expect(audio_timer.fifo_a.produced, "timer0 pops Direct Sound A for audio mix");
  expect(audio_timer.fifo_a.sample == 0x40,
         "Direct Sound A latches signed FIFO sample for mixer");
  expect(!audio.tick(1).has_value(),
         "audio sample tick need not coincide with frame sequencer event");
  expect(audio.audio_cycle_remainder() == 0, "audio sample interval consumes remainder");
  expect(audio.audio_sample_count() == 1, "audio sample count increments");
  expect(audio.available_audio_samples() == 1, "mixed sample enters audio buffer");
  expect(audio.last_mixed_sample().left == 16384,
         "Direct Sound A full-volume left mix is deterministic");
  expect(audio.last_mixed_sample().right == 16384,
         "Direct Sound A full-volume right mix is deterministic");
  const std::optional<gba::core::ApuMixedSample> mixed = audio.pop_audio_sample();
  expect(mixed.has_value(), "mixed sample can be popped from audio buffer");
  expect(mixed->left == 16384 && mixed->right == 16384,
         "popped sample matches last mixed sample");
  expect(audio.available_audio_samples() == 0, "popping audio drains buffer");

  audio.reset();
  audio.write_soundcnt_x(0x0080);
  audio.write_soundcnt_h(0x0104);
  audio.write_fifo(DirectSoundChannel::a, 0x0000007F);
  [[maybe_unused]] const gba::core::DirectSoundTimerResult routed_timer =
      audio.timer_overflow(0);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> routed_step =
      audio.tick(Apu::kCpuCyclesPerAudioSample);
  expect(audio.last_mixed_sample().left == 0,
         "Direct Sound A left route stays silent when disabled");
  expect(audio.last_mixed_sample().right == 32512,
         "Direct Sound A right route emits scaled sample");

  audio.clear_audio_buffer();
  for (std::size_t i = 0; i < Apu::kAudioBufferCapacity + 2U; ++i) {
    [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> fill_step =
        audio.tick(Apu::kCpuCyclesPerAudioSample);
  }
  expect(audio.available_audio_samples() == Apu::kAudioBufferCapacity,
         "audio buffer stays fixed capacity under sustained generation");

  Apu psg;
  psg.write_soundcnt_x(0x0080);
  psg.write_soundcnt_l(0xFF77);
  psg.configure_square_channel(0, 2, 8, 4);
  psg.configure_square_channel(1, 1, 4, 8);
  expect(psg.psg_channel_enabled(0), "square channel 1 enables");
  expect(psg.psg_channel_enabled(1), "square channel 2 enables");
  const std::uint64_t psg_start_hash = psg.state_hash();
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> square_tick =
      psg.tick(Apu::kCpuCyclesPerAudioSample * 4U);
  expect(psg.available_audio_samples() == 4, "square PSG generates audio samples");
  expect(psg.state_hash() != psg_start_hash, "square PSG advances deterministic state");
  const std::optional<gba::core::ApuMixedSample> square_sample = psg.pop_audio_sample();
  expect(square_sample.has_value(), "square PSG exposes mixed sample");
  expect(square_sample->left != 0 || square_sample->right != 0,
         "square PSG contributes nonzero mixer output");

  psg.write_wave_ram(0, 0x0123);
  psg.write_wave_ram(1, 0x4567);
  psg.configure_wave_channel(1, 8);
  expect(psg.psg_channel_enabled(2), "wave channel enables");
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> wave_tick =
      psg.tick(Apu::kCpuCyclesPerAudioSample * 2U);
  expect(psg.available_audio_samples() >= 2, "wave PSG generates buffered samples");

  psg.configure_noise_channel(6, 2, true);
  expect(psg.psg_channel_enabled(3), "noise channel enables");
  const std::uint64_t noise_start_hash = psg.state_hash();
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> noise_tick =
      psg.tick(Apu::kCpuCyclesPerAudioSample * 6U);
  expect(psg.state_hash() != noise_start_hash, "noise LFSR advances deterministic state");
  psg.disable_psg_channel(3);
  expect(!psg.psg_channel_enabled(3), "noise channel disables explicitly");

  Apu pan;
  pan.write_soundcnt_x(0x0080);
  // SOUNDCNT_L bytes: low = NR50 master volume, high = NR51 channel routing.
  pan.write_soundcnt_l(0x0177);
  pan.configure_square_channel(0, 3, 15, 4);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> pan_tick_right =
      pan.tick(Apu::kCpuCyclesPerAudioSample);
  expect(pan.last_mixed_sample().left == 0, "NR51 keeps unrouted channel off the left mix");
  expect(pan.last_mixed_sample().right == 15360,
         "NR50 full right volume scales the routed channel");
  pan.write_soundcnt_l(0x0173);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> pan_tick_quiet =
      pan.tick(Apu::kCpuCyclesPerAudioSample);
  expect(pan.last_mixed_sample().right == 7680,
         "NR50 lower right volume halves the routed channel");
  pan.write_soundcnt_l(0x1173);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> pan_tick_both =
      pan.tick(Apu::kCpuCyclesPerAudioSample);
  expect(pan.last_mixed_sample().left == 15360, "NR51 routes channel to the left mix");
  expect(pan.last_mixed_sample().right == 7680, "right mix keeps its own NR51 routing");

  Apu nr52;
  nr52.write_soundcnt_x(0x0080);
  nr52.write_soundcnt_l(0xFF77);
  nr52.configure_square_channel(0, 2, 8, 4);
  nr52.configure_square_channel(1, 2, 8, 4);
  nr52.configure_wave_channel(1, 8);
  nr52.configure_noise_channel(8, 4, false);
  expect((nr52.soundcnt_x() & 0x000FU) == 0x000F,
         "NR52 readback exposes channel-active bits 0-3");
  nr52.disable_psg_channel(1);
  nr52.disable_psg_channel(3);
  expect((nr52.soundcnt_x() & 0x000FU) == 0x0005,
         "disabled channels clear their NR52 active bits");

  Apu bank;
  bank.write_soundcnt_x(0x0080);
  bank.write_soundcnt_l(0x4477);
  bank.set_wave_bank_select(false);
  bank.write_wave_ram(0, 0xAAAA);
  expect(bank.wave_ram(0) == 0xAAAA, "CPU wave RAM write is visible in the accessed bank");
  expect(bank.wave_ram_playing(0) == 0, "playing bank stays clear before the switch");
  bank.configure_wave_channel(1, 32);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> bank_silent_tick =
      bank.tick(Apu::kCpuCyclesPerAudioSample);
  expect(bank.last_mixed_sample().left == -8192,
         "mixing reads the playing bank while it is still empty");
  bank.set_wave_bank_select(true);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> bank_play_tick =
      bank.tick(Apu::kCpuCyclesPerAudioSample);
  expect(bank.last_mixed_sample().left == 2048,
         "mixing reads the selected bank after NR30 bank switch");
  expect(bank.last_mixed_sample().right == 2048,
         "banked wave playback reaches both mixer outputs");
  bank.write_wave_ram(0, 0x5555);
  expect(bank.wave_ram_playing(0) == 0xAAAA, "CPU writes never clobber the playing bank");
  expect(bank.wave_ram(0) == 0x5555, "CPU writes follow the opposite bank after switch");

  Apu sequence;
  sequence.write_soundcnt_x(0x0080);
  sequence.write_soundcnt_l(0x4400);
  sequence.write_wave_ram(0, 0xAB89);  // Low byte 0x89 plays before 0xAB.
  sequence.write_wave_ram(1, 0xEFCD);
  sequence.set_wave_bank_select(true);
  sequence.configure_wave_channel(1, 32);
  for (int sample = 0; sample < 8; ++sample) {
    (void)sequence.tick(Apu::kCpuCyclesPerAudioSample);
    const auto mixed_wave = sequence.last_mixed_sample();
    expect(mixed_wave.left == sample * 128 && mixed_wave.right == sample * 128,
           "wave playback advances high nibble first within ascending bytes");
  }

  Apu preserve;
  preserve.write_soundcnt_x(0x0080);
  preserve.write_wave_ram(3, 0xCAFE);
  preserve.write_soundcnt_x(0);
  preserve.write_soundcnt_x(0x0080);
  expect(preserve.wave_ram(3) == 0xCAFE,
         "NR52-off cycle preserves wave RAM contents");

  Apu persist;
  persist.write_soundcnt_x(0x0080);
  persist.write_soundcnt_l(0xFF77);
  persist.set_wave_bank_select(true);
  persist.write_wave_ram(0, 0x1234);
  persist.write_fifo(DirectSoundChannel::a, 0x01020304);
  persist.configure_square_channel(0, 2, 9, 4);
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> persist_warmup =
      persist.tick(Apu::kCpuCyclesPerFrameSequencerStep * 2U);
  const std::uint64_t hash_before = persist.state_hash();
  const gba::core::Apu::State snapshot = persist.save_state();
  [[maybe_unused]] const std::optional<gba::core::ApuFrameStep> persist_drift =
      persist.tick(Apu::kCpuCyclesPerAudioSample * 5U);
  expect(persist.state_hash() != hash_before, "APU state advances before restore");
  expect(persist.load_state(snapshot), "APU state loads");
  expect(persist.state_hash() == hash_before, "restored APU hash matches snapshot");
  expect(persist.fifo_size(DirectSoundChannel::a) == 4,
         "restored FIFO contents survive a save/load roundtrip");
  expect(persist.wave_ram(0) == 0x1234,
         "restored wave RAM survives a save/load roundtrip");
  gba::core::Apu::State corrupt = snapshot;
  corrupt.fifos.at(0).head = Apu::kFifoCapacity;
  expect(!persist.load_state(corrupt), "invalid FIFO head rejects load_state");

  // Invalid oscillator cursors must never become live mixer inputs.
  const auto reject = [&](const Apu::State& invalid) {
    expect(!persist.load_state(invalid) && persist.state_hash() == hash_before,
           "invalid oscillator state rejected without changing active audio");
  };
  corrupt = snapshot;
  corrupt.square_channels[0].period_samples = 0;
  reject(corrupt);
  corrupt = snapshot;
  corrupt.wave_channel.phase = corrupt.wave_channel.period_samples;
  reject(corrupt);
  corrupt = snapshot;
  corrupt.noise_channel.period_samples = 0;
  reject(corrupt);
  corrupt = snapshot;
  corrupt.square_channels[1].duty = 4;
  reject(corrupt);
  corrupt = snapshot;
  corrupt.wave_channel.volume_shift = 5;
  reject(corrupt);

  apu.write_soundcnt_h(0x0304);
  apu.write_soundbias(0x8201);
  apu.write_soundcnt_x(0);
  expect(!apu.master_enabled(), "clearing SOUNDCNT_X bit 7 disables master sound");
  expect(apu.soundcnt_l() == 0, "master disable clears SOUNDCNT_L");
  expect(apu.soundcnt_h() == 0x0304 && apu.soundbias() == 0x8200,
         "master disable preserves Direct Sound and bias controls");
  expect(apu.fifo_size(DirectSoundChannel::a) == 0, "master disable clears FIFO A");
  expect(apu.wave_ram(2) == 0xBEEF, "master disable preserves wave RAM in this seed");
  expect(!apu.tick(Apu::kCpuCyclesPerFrameSequencerStep).has_value(),
         "disabled APU does not tick frame sequencer");
  apu.write_fifo(DirectSoundChannel::a, 0x00000040);
  apu.write_soundcnt_x(0x0080);
  expect(apu.timer_overflow(0).fifo_a.produced, "retained routing resumes on master enable");
  (void)apu.tick(Apu::kCpuCyclesPerAudioSample);
  expect(apu.last_mixed_sample().left == 16384 && apu.last_mixed_sample().right == 16384,
         "a sample reaches both retained Direct Sound routes after re-enable");

  auto legacy = apu.save_state();
  legacy.soundbias = 0xC3FF;
  expect(apu.load_state(legacy) && apu.soundbias() == 0xC3FE &&
             apu.save_state().soundbias == legacy.soundbias,
         "older snapshots keep their serialized bias but expose only readable bits");

  std::cout << "apu_test: PASS\n";
  return 0;
}
