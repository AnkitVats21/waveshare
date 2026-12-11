#include "audio_core/SpeakerPlayback.h"
#include "audio_core/AudioOrchestrator.h"
#include "audio_core/AlertPlayer.h"
#include "core_sysdb/AppLogger.h"
#include "audio_core/Resampler.h"
#include "audio_core/ToneControl.h"
#include "esp_timer.h"
#include <cstring>
#include <cstdlib>

// Defines + registers multi-track ring buffers with BufferManager
DEFINE_BUFFER(VOICE_RX_BUF, "spk_voice", 256 * 1024)
DEFINE_BUFFER(MEDIA_RX_BUF, "spk_media", 512 * 1024)

#include "core_sysdb/thread_config.h"
#include "core_sysdb/EmbeddedSysDb.h"

namespace {

size_t samplesForDurationMs(uint32_t sample_rate, uint32_t duration_ms) {
  uint64_t samples = (static_cast<uint64_t>(sample_rate) * duration_ms + 999) / 1000;
  if (samples == 0) samples = 1;
  return static_cast<size_t>(samples);
}

} // namespace

void SpeakerPlaybackTask::start(esp_codec_dev_handle_t device, IAudioSink* customSink) {
  this->m_device = device;
  this->m_custom_sink = customSink;
  TaskBase::start();
}

void SpeakerPlaybackTask::stop() {
  if (m_task_handle != nullptr) {
    m_running = false;
    while (m_task_handle != nullptr) {
      vTaskDelay(1);   // pdMS_TO_TICKS(5) is 0 at 100 Hz and would never sleep
    }
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// run() — Multi-Track Real-Time Audio Mixer & Output Loop
//
// Mixes Voice (Gemini 24kHz resampled to the mixer rate), Alert (chimes)
// and Media (music) with smooth ducking gain interpolation. Each track is
// converted to the codec's current rate (OutputRate: 32 kHz, 48 kHz in
// speaker mode) and the mix is written straight to esp_codec_dev_write().
// ─────────────────────────────────────────────────────────────────────────────
void SpeakerPlaybackTask::run() {
  esp_codec_dev_handle_t device = m_device;
  IAudioSink* custom_sink = m_custom_sink;
  if (device == nullptr && custom_sink == nullptr) {
    LOGE_HAL("SpeakerPlaybackTask started without a valid codec device or custom sink!");
    m_running = false;
    return;
  }

  auto writeAudio = [&](const void* buf, size_t bytes) -> int {
    if (custom_sink != nullptr) {
      size_t written = 0;
      return (custom_sink->write(buf, bytes, &written, 10) == ESP_OK) ? ESP_CODEC_DEV_OK : -1;
    } else if (device != nullptr) {
      return esp_codec_dev_write(device, const_cast<void*>(buf), bytes);
    }
    return ESP_CODEC_DEV_OK;
  };

  LOGI_HAL("Speaker Audio Multi-Track Mixer Active (codec %u Hz, music %u Hz, alerts %u Hz) — Voice/Alert/Media.",
           (unsigned)OutputRate::current(), (unsigned)MEDIA_SAMPLE_RATE, (unsigned)MIXER_SAMPLE_RATE);

  LinearResampler resampler;
  StreamResampler media_resampler;   // music 48 kHz -> codec rate, when they differ

  static_assert(MAX_SILENCE_SAMPLES <= MAX_AUDIO_CHUNK_SAMPLES,
                "silence is written from the expanded buffer");
  int32_t *expanded_buffer = (int32_t *)heap_caps_malloc(
      EXPANDED_BUF_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

  int16_t *voice_pcm = (int16_t *)heap_caps_malloc(
      MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *alert_pcm = (int16_t *)heap_caps_malloc(
      MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *media_pcm = (int16_t *)heap_caps_malloc(
      MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *mix_pcm = (int16_t *)heap_caps_malloc(
      MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // Alert clips are at MIXER_SAMPLE_RATE; at another codec rate they're
  // rendered here first, then resampled into alert_pcm.
  int16_t *alert_src = (int16_t *)heap_caps_malloc(
      MAX_AUDIO_CHUNK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (!expanded_buffer || !voice_pcm || !alert_pcm || !media_pcm || !mix_pcm || !alert_src) {
    LOGE_HAL("Failed to allocate Multi-Track Mixer buffers!");
    if (expanded_buffer)   heap_caps_free(expanded_buffer);
    if (voice_pcm)         heap_caps_free(voice_pcm);
    if (alert_pcm)         heap_caps_free(alert_pcm);
    if (media_pcm)         heap_caps_free(media_pcm);
    if (mix_pcm)           heap_caps_free(mix_pcm);
    if (alert_src)         heap_caps_free(alert_src);
    m_running = false;
    return;
  }

  // Zeros from the start of the expanded buffer (it is rewritten by every mix).
  auto writeSilence = [&](size_t frames) -> int {
    int ret = ESP_CODEC_DEV_OK;
    while (frames > 0 && ret == ESP_CODEC_DEV_OK) {
      size_t chunk = std::min(frames, MAX_SILENCE_SAMPLES);
      memset(expanded_buffer, 0, chunk * 2 * sizeof(int32_t));
      ret = writeAudio(expanded_buffer, chunk * 2 * sizeof(int32_t));
      frames -= chunk;
    }
    return ret;
  };

  auto &bm = BufferManager::getInstance();

  uint32_t sustained_empty = 0;

  // Per-reply voice stats, logged when the reply drains: how often the voice
  // track ran dry mid-reply (a network gap longer than the cushion). A dry
  // spell counts only once audio resumes, so the drain before turnComplete
  // at the end of every reply isn't one.
  struct VoiceTurnStats {
    bool     active = false;
    int64_t  start_us = 0;
    uint32_t played_bytes = 0;      // 24 kHz 16-bit mono
    uint32_t underruns = 0;
    int64_t  starved_since_us = 0;  // 0 = not starved
    int64_t  starved_us = 0;
    int64_t  longest_us = 0;
  } vt;
  constexpr uint32_t VOICE_BYTES_PER_MS = 24000 * sizeof(int16_t) / 1000;
  auto markUnderrun = [&]() {
    if (vt.active && vt.starved_since_us == 0) vt.starved_since_us = esp_timer_get_time();
  };
  // When the voice track last went empty (0 = it has audio).
  int64_t voice_empty_since_us = 0;

  // The amplifier is on from boot. It goes off after a stretch of silence
  // and comes back the moment any track has audio.
  AmpControl amp_control = m_amp_control;
  bool amp_on = true;
  TickType_t last_audio = xTaskGetTickCount();

  // The codec's rate: every track is converted to it, and the mix is
  // written to the codec as is.
  uint32_t out_rate = OutputRate::current();
  constexpr uint32_t VOICE_SRC_RATE = 24000;
  size_t target_samples = samplesForDurationMs(out_rate, TARGET_FRAME_MS);

  ToneControl tone;

  while (m_running) {
    // Speaker mode on or off: switch the codec between two writes.
    const uint32_t want_rate = OutputRate::requested();
    if (want_rate != out_rate) {
      const int64_t t0 = esp_timer_get_time();
      esp_err_t err = m_rate_control ? m_rate_control(want_rate) : ESP_OK;
      if (err == ESP_OK) {
        LOGI_HAL("Codec rate %u -> %u Hz (%u ms).", (unsigned)out_rate, (unsigned)want_rate,
                 (unsigned)((esp_timer_get_time() - t0) / 1000));
        out_rate = want_rate;
        target_samples = samplesForDurationMs(out_rate, TARGET_FRAME_MS);
        tone.set(m_bass_db, m_treble_db, out_rate);
        media_resampler.reset();
      } else {
        LOGE_HAL("Codec rate switch to %u Hz failed (%d); staying at %u Hz.",
                 (unsigned)want_rate, (int)err, (unsigned)out_rate);
        OutputRate::request(out_rate);
      }
      OutputRate::setCurrent(out_rate);
    }

    if (tone.bassDb() != m_bass_db || tone.trebleDb() != m_treble_db) {
      tone.set(m_bass_db, m_treble_db, out_rate);
      LOGI_HAL("Tone: bass %d dB, treble %d dB", tone.bassDb(), tone.trebleDb());
    }

    auto& sysdb = EmbeddedSysDb::getInstance();
    const uint32_t audio_flags = sysdb.hotAudioFlags();
    const bool asst_speaking   = (audio_flags & HotAudioBit::ASST_SPEAKING) != 0;
    const bool turn_pending    = (audio_flags & HotAudioBit::TURN_COMPLETE_PEND) != 0;

    bool has_voice = false;
    size_t num_voice = 0;
    bool has_alert = false;
    size_t num_alert = 0;
    bool has_media = false;
    size_t num_media = 0;

    // 1. Voice Track (Gemini Live 24kHz -> mixer rate)
    if (asst_speaking || turn_pending) {
      if (m_buffering && esp_timer_get_time() >= m_voice_hold_until_us) {
        size_t buffered = bm.getUsedBytes(Buffers::VOICE_RX_BUF);
        if (buffered >= MIN_JITTER_CUSHION_BYTES || turn_pending) {
          m_buffering = false;
        }
      }

      if (!m_buffering) {
        size_t target_voice_24k_samples = samplesForDurationMs(VOICE_SRC_RATE, TARGET_FRAME_MS);
        size_t target_voice_bytes = target_voice_24k_samples * sizeof(int16_t);
        size_t rx_bytes = 0;
        void *rx_ptr = bm.receive(Buffers::VOICE_RX_BUF, &rx_bytes, 0, target_voice_bytes);

        if (rx_ptr != nullptr && rx_bytes > 0) {
          const int64_t now_us = esp_timer_get_time();
          if (!vt.active) {
            vt = VoiceTurnStats{};
            vt.active = true;
            vt.start_us = now_us;
          } else if (vt.starved_since_us != 0) {
            const int64_t gap_us = now_us - vt.starved_since_us;
            vt.underruns++;
            vt.starved_us += gap_us;
            vt.longest_us = std::max(vt.longest_us, gap_us);
            vt.starved_since_us = 0;
          }
          vt.played_bytes += rx_bytes;
          size_t samples_24k = rx_bytes / sizeof(int16_t);
          num_voice = (samples_24k * out_rate) / VOICE_SRC_RATE;
          if (num_voice > MAX_AUDIO_CHUNK_SAMPLES) num_voice = MAX_AUDIO_CHUNK_SAMPLES;
          resampler.resample((const int16_t*)rx_ptr, samples_24k, voice_pcm, num_voice, 1);
          bm.returnItem(Buffers::VOICE_RX_BUF, rx_ptr);
          has_voice = true;
        } else if (!turn_pending) {
          // Starved mid-speech: rebuffer to avoid playing chopped syllables
          m_buffering = true;
          markUnderrun();
        }
      }
    } else {
      m_buffering = true;
      vt.active = false;   // ended without draining (interrupted, closed)
    }

    if (has_voice) {
      voice_empty_since_us = 0;
    } else if (voice_empty_since_us == 0) {
      voice_empty_since_us = esp_timer_get_time();
    }

    // 2. Alert Track (mono chimes at MIXER_SAMPLE_RATE, pulled from PSRAM clips)
    if (out_rate == MIXER_SAMPLE_RATE) {
      num_alert = AlertPlayer::getInstance().render(alert_pcm, target_samples);
    } else {
      size_t want = (target_samples * MIXER_SAMPLE_RATE) / out_rate;
      if (want > MAX_AUDIO_CHUNK_SAMPLES) want = MAX_AUDIO_CHUNK_SAMPLES;
      size_t got = AlertPlayer::getInstance().render(alert_src, want);
      num_alert = got ? computeResampledFrames(got, MIXER_SAMPLE_RATE, out_rate) : 0;
      if (num_alert > MAX_AUDIO_CHUNK_SAMPLES) num_alert = MAX_AUDIO_CHUNK_SAMPLES;
      if (num_alert) resampler.resample(alert_src, got, alert_pcm, num_alert, 1);
    }
    has_alert = num_alert > 0;

    // 3. Media Track (music at MEDIA_SAMPLE_RATE): copied when the codec runs
    // at that rate (speaker mode), otherwise resampled as a stream.
    bool is_media_active = AudioOrchestrator::getInstance().isMediaActive();
    if (is_media_active) {
      size_t want = (target_samples * MEDIA_SAMPLE_RATE) / out_rate;
      if (want > MAX_AUDIO_CHUNK_SAMPLES) want = MAX_AUDIO_CHUNK_SAMPLES;
      size_t rx_bytes = 0;
      void *rx_ptr = bm.receive(Buffers::MEDIA_RX_BUF, &rx_bytes, 0, want * sizeof(int16_t));
      if (rx_ptr != nullptr && rx_bytes > 0) {
        size_t n = rx_bytes / sizeof(int16_t);
        if (n > MAX_AUDIO_CHUNK_SAMPLES) n = MAX_AUDIO_CHUNK_SAMPLES;
        if (out_rate == MEDIA_SAMPLE_RATE) {
          memcpy(media_pcm, rx_ptr, n * sizeof(int16_t));
          num_media = n;
        } else {
          num_media = media_resampler.process((const int16_t *)rx_ptr, n, MEDIA_SAMPLE_RATE, out_rate,
                                              media_pcm, MAX_AUDIO_CHUNK_SAMPLES);
        }
        bm.returnItem(Buffers::MEDIA_RX_BUF, rx_ptr);
        has_media = num_media > 0;
      }
    }

    // ── Multi-Track Mixing & Saturation Clamping ──────────────────────────────
    if (has_voice || has_alert || has_media) {
      sustained_empty = 0;
      last_audio = xTaskGetTickCount();

      if (!amp_on && amp_control != nullptr) {
        amp_control(true);
        amp_on = true;
        LOGI_HAL("Speaker amp on.");
        // A few ms of zeros while the amp powers up, so the first syllable
        // or chime note isn't clipped.
        writeSilence(samplesForDurationMs(out_rate, AMP_WAKE_SILENCE_MS));
      }

      // Determine actual frames to write based on active sources
      size_t frames_to_write = target_samples;
      if (has_voice && !has_media && !has_alert) {
        // Pure voice: write exact number of decoded samples (never zero-pad!)
        frames_to_write = num_voice;
      } else if (!has_voice && has_media && !has_alert) {
        frames_to_write = num_media;
      } else if (!has_voice && !has_media && has_alert) {
        frames_to_write = num_alert;
      } else {
        frames_to_write = std::max(num_voice, std::max(num_alert, num_media));
      }
      if (frames_to_write > MAX_AUDIO_CHUNK_SAMPLES) frames_to_write = MAX_AUDIO_CHUNK_SAMPLES;
      if (frames_to_write == 0) frames_to_write = target_samples;

      for (size_t i = 0; i < frames_to_write; ++i) {
        // Linear slew rate interpolation for ducking gain
        if (m_media_gain != m_target_media_gain) {
          m_media_gain += m_media_ramp_step;
          if ((m_media_ramp_step > 0.0f && m_media_gain >= m_target_media_gain) ||
              (m_media_ramp_step < 0.0f && m_media_gain <= m_target_media_gain)) {
            m_media_gain = m_target_media_gain;
            m_media_ramp_step = 0.0f;
          }
        }

        int32_t mix = 0;
        if (has_voice && i < num_voice) {
          mix += (int32_t)voice_pcm[i];
        }
        if (has_alert && i < num_alert) {
          mix += (int32_t)alert_pcm[i];
        }
        if (has_media && i < num_media) {
          mix += (int32_t)((float)media_pcm[i] * m_media_gain);
        }
        if (tone.active()) mix = (int32_t)tone.process((float)mix);

        // Saturation clamping to avoid harsh int16 overflow wrap-around
        if (mix > 32767) mix = 32767;
        else if (mix < -32768) mix = -32768;

        int16_t s16 = static_cast<int16_t>(mix);
        mix_pcm[i] = s16;
      }

      // Expand the mono mix to 32-bit stereo DMA frames for the onboard codec.
      const size_t local_frames = frames_to_write;
      for (size_t i = 0; i < local_frames; ++i) {
        int32_t sample32 = ((int32_t)mix_pcm[i]) << 16;
        expanded_buffer[2 * i + 0] = sample32; // L
        expanded_buffer[2 * i + 1] = sample32; // R
      }

      int ret = writeAudio(expanded_buffer, local_frames * 2 * sizeof(int32_t));
      if (ret != ESP_CODEC_DEV_OK) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }

    } else {
      // All tracks starved/idle — output silence to keep I2S DMA alive.
      size_t local_silence_samples = samplesForDurationMs(out_rate, EMPTY_FILL_MS);
      if (local_silence_samples > MAX_SILENCE_SAMPLES) local_silence_samples = MAX_SILENCE_SAMPLES;

      int ret = writeSilence(local_silence_samples);
      tone.reset();
      if (ret != ESP_CODEC_DEV_OK) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      sustained_empty++;

      if (amp_on && amp_control != nullptr &&
          xTaskGetTickCount() - last_audio >= pdMS_TO_TICKS(AMP_IDLE_OFF_MS)) {
        amp_control(false);
        amp_on = false;
        LOGI_HAL("Speaker amp off after %u s of silence.", (unsigned)(AMP_IDLE_OFF_MS / 1000));
      }

      if (asst_speaking && sustained_empty >= 2 && !turn_pending) {
        if (!m_buffering) markUnderrun();
        m_buffering = true;
      }
    }

    // Finalise turn_complete once the voice has drained. Only the voice
    // track counts: music under the reply (the briefing) never goes quiet.
    if (turn_pending && voice_empty_since_us != 0 &&
        esp_timer_get_time() - voice_empty_since_us >= (int64_t)TURN_COMPLETE_DRAIN_MS * 1000 &&
        bm.getUsedBytes(Buffers::VOICE_RX_BUF) == 0) {
      LOGI_HAL("SpeakerPlayback: voice drained after turn_complete — finalising.");
      if (vt.active) {
        LOGI_HAL("Voice turn: %u ms audio in %u ms, underruns %u, starved %u ms, longest %u ms",
                 (unsigned)(vt.played_bytes / VOICE_BYTES_PER_MS),
                 (unsigned)((esp_timer_get_time() - vt.start_us) / 1000),
                 (unsigned)vt.underruns, (unsigned)(vt.starved_us / 1000),
                 (unsigned)(vt.longest_us / 1000));
        vt.active = false;
      }
      sysdb.mutate([](SystemState &s) {
        s.audio.turn_complete_pending = false;
        s.audio.assistant_speaking    = false;
      });
      AudioOrchestrator::getInstance().notifyVoiceEnded();
      sustained_empty = 0;
      voice_empty_since_us = 0;
      m_buffering = true;
    }
  }

  if (!amp_on && amp_control != nullptr) amp_control(true);
  LOGI_HAL("SpeakerPlaybackTask exiting.");
  heap_caps_free(expanded_buffer);
  heap_caps_free(voice_pcm);
  heap_caps_free(alert_pcm);
  heap_caps_free(media_pcm);
  heap_caps_free(mix_pcm);
  heap_caps_free(alert_src);
}
