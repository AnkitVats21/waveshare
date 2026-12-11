#pragma once

#include "core_sysdb/app_types.h"
#include "core_sysdb/AudioRates.h"
#include "audio_core/OutputRate.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "core_sysdb/BufferManager.h"

// ---------------------------------------------------------------------------
// Buffer declarations — dedicated ring buffers for Multi-Track Audio Mixing
// (alerts are mixed from PSRAM clips by AlertPlayer, with no ring buffer):
//   - VOICE_RX_BUF: Gemini Live voice stream (256 KB PSRAM)
//   - MEDIA_RX_BUF: Music playback, local files (512 KB PSRAM)
// ---------------------------------------------------------------------------
DECLARE_BUFFER(VOICE_RX_BUF, "spk_voice", 256 * 1024)
DECLARE_BUFFER(MEDIA_RX_BUF, "spk_media", 512 * 1024)

#include "core_sysdb/TaskBase.h"
#include "core_sysdb/thread_config.h"

/**
 * @brief Output interface for mixed audio PCM samples.
 * Used for DMA output on hardware, or mock buffer output for host Python tests.
 */
class IAudioSink {
public:
    virtual ~IAudioSink() = default;
    virtual esp_err_t write(const void* data, size_t size, size_t* bytes_written, uint32_t timeout_ms) = 0;
};

class SpeakerPlaybackTask : public TaskBase {
public:
  SpeakerPlaybackTask()
      : TaskBase({
            "speaker_playback_task",
            4 * 1024,  // 1.7 KB used at worst (music + wake word + assistant)
            ThreadConfig::Priority::SPEAKER_PLAYBACK,
            ThreadConfig::CORE_AUDIO
        }) {}

  ~SpeakerPlaybackTask() override = default;

  /**
   * @brief Start the speaker playback task
   * @param device Pre-initialized codec device handle
   * @param customSink Optional custom audio sink (e.g. for testing / mocking)
   */
  void start(esp_codec_dev_handle_t device, IAudioSink* customSink = nullptr);

  /**
   * @brief Switches the speaker amplifier. Called from the mixer task: on as
   * soon as any track has audio, off after AMP_IDLE_OFF_MS of silence.
   * Set before start(); without it the amplifier is left as it is.
   */
  using AmpControl = void (*)(bool on);
  void setAmpControl(AmpControl fn) { m_amp_control = fn; }

  /**
   * @brief Changes the codec's rate (I2S clock). Called from the mixer task
   * between two writes when OutputRate::requested() differs from the rate in
   * use. Without it the mixer only changes its own rate (host tests).
   */
  using RateControl = esp_err_t (*)(uint32_t hz);
  void setRateControl(RateControl fn) { m_rate_control = fn; }

  /**
   * @brief Cleanly stop the task
   */
  void stop() override;

  /**
   * @brief Set target software ducking gain on the Media track with smooth slew-rate ramping.
   * @param targetGain Gain between 0.0f (muted) and 1.0f (full volume)
   * @param rampMs Duration in milliseconds to ramp to target gain (prevents clicks)
   */
  void setMediaGain(float targetGain, uint32_t rampMs = 50) {
      if (targetGain < 0.0f) targetGain = 0.0f;
      if (targetGain > 1.0f) targetGain = 1.0f;
      m_target_media_gain = targetGain;
      if (rampMs == 0) {
          m_media_gain = targetGain;
          m_media_ramp_step = 0.0f;
      } else {
          uint32_t ramp_samples = (OutputRate::current() * rampMs) / 1000;
          if (ramp_samples == 0) ramp_samples = 1;
          m_media_ramp_step = (m_target_media_gain - m_media_gain) / (float)ramp_samples;
      }
  }

  float getMediaGain() const { return m_media_gain; }

  // The reply's voice waits this long before it starts (it buffers
  // meanwhile), so music ducked at the same moment is down first.
  void holdVoice(uint32_t ms) { m_voice_hold_until_us = esp_timer_get_time() + (int64_t)ms * 1000; }

  // Bass and treble on the whole mix (ToneControl), -12..+6 dB each; the
  // mixer task picks them up at its next frame.
  void setTone(int bass_db, int treble_db) {
      m_bass_db = bass_db;
      m_treble_db = treble_db;
  }

protected:
  /**
   * @brief Internal worker thread — multi-track audio mixer & drain loop.
   */
  void run() override;

private:
  // ── Playback timing ──────────────────────────────────────────────────────
  static constexpr uint32_t TARGET_FRAME_MS           = 20;
  static constexpr uint32_t EMPTY_FILL_MS             = 10;
  // A reply ends (turn_complete finalised) once the voice track has been
  // empty this long, whatever the music and chimes are doing.
  static constexpr uint32_t TURN_COMPLETE_DRAIN_MS    = 150;
  static constexpr size_t   MIN_JITTER_CUSHION_BYTES  = 7200; // ~150ms of 24kHz 16-bit mono

  // ── Speaker amplifier ────────────────────────────────────────────────────
  static constexpr uint32_t AMP_IDLE_OFF_MS           = 30000; // silence before the amp goes off
  static constexpr uint32_t AMP_WAKE_SILENCE_MS       = 20;    // zeros written while it powers up

  // ── I/O chunk sizing ─────────────────────────────────────────────────────
  // A pass writes at most one 20 ms frame (960 samples at 48 kHz, and reads
  // as many music samples at 32 kHz); the
  // stereo 32-bit expansion of this many samples is internal RAM.
  static constexpr size_t   MAX_AUDIO_CHUNK_SAMPLES   = 1024;
  static constexpr size_t   MAX_AUDIO_CHUNK_BYTES     = MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t);
  static constexpr size_t   EXPANDED_BUF_BYTES        = MAX_AUDIO_CHUNK_SAMPLES * 2 * sizeof(int32_t);
  static constexpr size_t   MAX_SILENCE_SAMPLES       = 512;   // per silence write (<= MAX_AUDIO_CHUNK_SAMPLES)

  // ── State ─────────────────────────────────────────────────────────────────
  bool                      m_buffering         = true;
  volatile int64_t          m_voice_hold_until_us = 0;
  esp_codec_dev_handle_t    m_device            = nullptr;
  IAudioSink*               m_custom_sink       = nullptr;
  AmpControl                m_amp_control       = nullptr;
  RateControl               m_rate_control      = nullptr;
  volatile int              m_bass_db           = 0;
  volatile int              m_treble_db         = 0;

  // ── Mixer Gains ───────────────────────────────────────────────────────────
  volatile float            m_media_gain        = 1.0f;
  volatile float            m_target_media_gain = 1.0f;
  volatile float            m_media_ramp_step   = 0.0f;
};

