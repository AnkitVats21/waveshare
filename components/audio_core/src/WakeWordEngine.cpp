#include "audio_core/WakeWordEngine.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_process_sdkconfig.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"

#include "audio_core/HalfBandDecimator.h"
#include "audio_core/MicCapture.h"  // for Buffers::MIC_TX_BUF
#include "audio_core/SpeakerPlayback.h"
#include "audio_core/AudioOrchestrator.h"
#include "core_sysdb/AppLogger.h"
#include "core_sysdb/AudioRates.h"
#include "audio_core/Resampler.h"
#include "core_sysdb/BufferManager.h"

#include "esp_log.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

DEFINE_BUFFER_WITH_TYPE(RECORD_TX_BUF, "record_tx", 320 * 1024, RINGBUF_TYPE_NOSPLIT)

// ============================================================================
// Singleton
// ============================================================================

WakeWordEngine::WakeWordEngine() {
    m_feed_done        = xSemaphoreCreateBinary();
    m_detect_done      = xSemaphoreCreateBinary();
    m_audio_event_group = xEventGroupCreate();
    // Start in "running" state so tasks begin processing immediately after begin()
    if (m_audio_event_group) {
        xEventGroupSetBits(m_audio_event_group, AUDIO_RUNNING_BIT);
    }
}

WakeWordEngine::~WakeWordEngine() {
    if (m_feed_done)         vSemaphoreDelete(m_feed_done);
    if (m_detect_done)       vSemaphoreDelete(m_detect_done);
    if (m_audio_event_group) vEventGroupDelete(m_audio_event_group);
}

WakeWordEngine &WakeWordEngine::getInstance() {
    static WakeWordEngine instance;
    return instance;
}

// ============================================================================
// State helpers
// ============================================================================

void WakeWordEngine::setAssistantActive(bool active) {
    m_assistant_active = active;
    if (active) {
        m_interruption_triggered = false;
    }
}

bool WakeWordEngine::requestManualWake(uint32_t silence_timeout_ms) {
    if (!isRunning() || m_streaming_active || m_wake_word_suppressed || m_speaker_mode) return false;
    m_manual_silence_ms = silence_timeout_ms;
    m_manual_wake_requested = true;
    return true;
}

// ============================================================================
// setWakeWordSuppressed — suppress WakeNet only, mic feed keeps running.
// ============================================================================

void WakeWordEngine::setWakeWordSuppressed(bool suppressed) {
    m_wake_word_suppressed = suppressed;
    if (m_afe_handle && m_afe_data) {
        if (suppressed) {
            m_afe_handle->disable_wakenet(m_afe_data);
            ESP_LOGI(TAG, "setWakeWordSuppressed(true): WakeNet suppressed (feed/AFE still running)");
        } else {
            m_afe_handle->enable_wakenet(m_afe_data);
            ESP_LOGI(TAG, "setWakeWordSuppressed(false): WakeNet re-armed");
        }
    }
}

// ============================================================================
// Recording tap control — driven by AudioRecorder, consumed by feedTask/detectTask.
// ============================================================================

void WakeWordEngine::startStereoRecording() {
    m_recording_drop_count    = 0;
    m_stereo_tap_seq          = 0;
    m_recording_stereo_active = true;
}

void WakeWordEngine::startResampledRecording() {
    m_recording_drop_count       = 0;
    m_resampled_tap_seq          = 0;
    m_recording_resampled_active = true;
}

void WakeWordEngine::stopRecordingTap() {
    m_recording_stereo_active    = false;
    m_recording_resampled_active = false;
}

// ============================================================================
// begin() — init AFE + launch tasks
// ============================================================================

bool WakeWordEngine::begin() {
    if (m_task_flag) {
        ESP_LOGW(TAG, "Already running");
        return true;
    }

    if (!m_feed_source) {
        ESP_LOGE(TAG, "No IAudioFeedSource set — call setFeedSource() first");
        return false;
    }
    if (!m_listener) {
        ESP_LOGE(TAG, "No IWakeWordListener set — call setListener() first");
        return false;
    }

    // 1. Load SR models from the 'model' flash partition (once: restart()
    //    builds the AFE again from the same list)
    if (!m_models) m_models = esp_srmodel_init("model");
    srmodel_list_t *models = static_cast<srmodel_list_t *>(m_models);
    if (!models) {
        ESP_LOGE(TAG,
                 "esp_srmodel_init failed — check partitions.csv for 'model' entry");
        return false;
    }

    // 2. Build AFE config (4-channel RMNM, low-cost mode)
    const char  *input_format = m_feed_source->feedInputFormat();
    afe_config_t *afe_config  = afe_config_init(input_format, models,
                                                 AFE_TYPE_SR, AFE_MODE_LOW_COST);
    // NS off: in AFE_TYPE_SR the WebRTC noise suppressor sits in front of WakeNet and
    // VAD, but WakeNet9 is trained on un-suppressed audio (ESP-SR advises against NS for
    // recognition), and it cost CPU we don't have while AEC + BSS + Opus decode run.
    afe_config->ns_init  = false;
    afe_config->vad_init = true; // needed for VAD-based streaming timeout

    // AEC settings (setAecOptions; 0 keeps ESP-SR's default).
    // No VoIP modes: VOIP_LOW_COST overflowed the 3 KB ww_feed stack in
    // feed() (2026-12-12), and they're for calls, not recognition.
    static const aec_mode_t kAecModes[] = {
        AEC_MODE_SR_LOW_COST, AEC_MODE_SR_LOW_COST, AEC_MODE_SR_HIGH_PERF,
        AEC_MODE_FD_LOW_COST, AEC_MODE_FD_HIGH_PERF,
    };
    if (m_aec.mode > 0 && m_aec.mode < sizeof(kAecModes) / sizeof(kAecModes[0])) {
        afe_config->aec_mode = kAecModes[m_aec.mode];
    }
    if (m_aec.filter_len > 0) afe_config->aec_filter_length = m_aec.filter_len;
    if (m_aec.nlp >= 1 && m_aec.nlp <= 3) {
        afe_config->aec_nlp_level = static_cast<aec_nlp_level_t>(m_aec.nlp - 1);
    }
    snprintf(m_aec_desc, sizeof(m_aec_desc), "aec mode %d len %d nlp %d",
             (int)afe_config->aec_mode, afe_config->aec_filter_length,
             (int)afe_config->aec_nlp_level);
    LOGI_AUDIO("AFE: %s", m_aec_desc);

    // 3. Create AFE handle + data
    m_afe_handle = esp_afe_handle_from_config(afe_config);
    if (!m_afe_handle) {
        ESP_LOGE(TAG, "esp_afe_handle_from_config failed");
        afe_config_free(afe_config);
        return false;
    }

    esp_afe_sr_data_t *afe_data = m_afe_handle->create_from_config(afe_config);
    afe_config_free(afe_config);
    if (!afe_data) {
        ESP_LOGE(TAG, "AFE create_from_config failed");
        return false;
    }

    m_task_flag              = 1;
    m_streaming_active       = false;
    m_interruption_triggered = false;
    // Ensure both tasks start in the running state
    if (m_audio_event_group) {
        xEventGroupSetBits(m_audio_event_group, AUDIO_RUNNING_BIT);
    }

    // 4. Launch tasks on separate cores. In AFE_MODE_LOW_COST the 2-mic pipeline runs
    // AEC *and* BSS inside feed(), so ww_feed is the heavy task (~70-85% of a core
    // while audio plays) and ww_detect (NS/VAD/WakeNet via fetch) is ~30%. Measured
    // with both on Core 1 they overran real time and the I2S RX DMA dropped mic audio;
    // with feed on Core 0 it starved IDLE0 next to Wi-Fi/lwIP/Opus. So the heavy feed
    // gets the audio core (Core 1: otherwise just the speaker mixer and audio pump) and
    // detect goes to Core 0, where at prio 12 it outranks the media/network tasks.
    // Its core made no difference to network throughput once received frames
    // are copied out of the Wi-Fi buffers (LWIP_L2_TO_L3_COPY, 2026-10-02).
    xTaskCreatePinnedToCore(detectTaskBridge, "ww_detect", ThreadConfig::StackSize::STACK_WW_DET,
                            afe_data, ThreadConfig::Priority::WAKE_WORD_DETECT, nullptr,
                            ThreadConfig::CORE_NETWORK);
    xTaskCreatePinnedToCore(feedTaskBridge,   "ww_feed",   ThreadConfig::StackSize::STACK_WW_FEED,
                            afe_data, ThreadConfig::Priority::WAKE_WORD_FEED, nullptr, ThreadConfig::CORE_AUDIO);

    LOGI_SYSTEM("WakeWordEngine started (feed: %s)", input_format);
    return true;
}

// ============================================================================
// stop() — semaphore-based safe teardown
// ============================================================================

bool WakeWordEngine::stop() {
    if (!m_task_flag)
        return true;

    m_task_flag = 0;
    // Unblock any parked tasks so they can see m_task_flag == 0 and exit cleanly.
    // Without this, a paused task would block forever on xEventGroupWaitBits.
    if (m_audio_event_group) {
        xEventGroupSetBits(m_audio_event_group, AUDIO_RUNNING_BIT);
    }
    ESP_LOGI(TAG, "stop(): waiting for feedTask...");
    bool feed_done = xSemaphoreTake(m_feed_done, pdMS_TO_TICKS(3000)) == pdTRUE;
    ESP_LOGI(TAG, "stop(): waiting for detectTask...");
    bool detect_done = xSemaphoreTake(m_detect_done, pdMS_TO_TICKS(3000)) == pdTRUE;
    if (!feed_done || !detect_done) {
        ESP_LOGE(TAG, "stop(): %s still running", feed_done ? "detectTask" : "feedTask");
        return false;
    }
    ESP_LOGI(TAG, "stop(): both tasks exited.");
    return true;
}

bool WakeWordEngine::canRestart() const {
    return m_task_flag && !m_streaming_active && !m_assistant_active && !m_speaker_mode &&
           !m_recording_stereo_active && !m_recording_resampled_active;
}

bool WakeWordEngine::restart() {
    if (!stop()) return false;
    if (m_afe_handle && m_afe_data) {
        esp_afe_sr_data_t *old = m_afe_data;
        m_afe_data = nullptr;  // other callers check it before touching the AFE
        m_afe_handle->destroy(old);
    }
    return begin();
}

// ============================================================================
// FreeRTOS task bridges
// ============================================================================

void WakeWordEngine::feedTaskBridge(void *arg) {
    WakeWordEngine::getInstance().feedTask(
        static_cast<esp_afe_sr_data_t *>(arg));
}

void WakeWordEngine::detectTaskBridge(void *arg) {
    WakeWordEngine::getInstance().detectTask(
        static_cast<esp_afe_sr_data_t *>(arg));
}



// ============================================================================
// feedTask: read 4-ch mic data @ local hardware rate → downsample → feed AFE @ 16kHz
//
// The I2S hardware (shared with onboard speaker playback) runs at
// LOCAL_SAMPLE_RATE. The AFE requires 16kHz input.
// ============================================================================

void WakeWordEngine::feedTask(esp_afe_sr_data_t *afe_data) {
    int afe_chunksize   = m_afe_handle->get_feed_chunksize(afe_data); // 16kHz samples per ch
    int nch             = m_afe_handle->get_feed_channel_num(afe_data);
    int feed_channel    = m_feed_source->feedChannelCount();

    if (nch != feed_channel) {
        ESP_LOGE(TAG, "AFE channel mismatch: AFE wants %d, source provides %d",
                 nch, feed_channel);
        xSemaphoreGive(m_feed_done);
        vTaskDelete(nullptr);
        return;
    }

    // 32 kHz -> 16 kHz goes through the half-band filter: plain decimation
    // folds 8-16 kHz into the band, which the AEC can't cancel. Any other
    // rate ratio falls back to linear interpolation. The filter's history
    // (2.3 KB) is too big for this task's 3 KB stack: it goes in PSRAM,
    // where it stays in the data cache.
    LinearResampler resampler;

    // Capture buffer: read proportional samples for the local hardware rate
    // (LOCAL_SAMPLE_RATE / 16000 * afe_chunksize)
    constexpr uint32_t HW_RATE  = LOCAL_SAMPLE_RATE;
    constexpr uint32_t AFE_RATE = 16000;
    int hw_chunksize    = (afe_chunksize * HW_RATE + AFE_RATE - 1) / AFE_RATE;
    int hw_buf_bytes    = hw_chunksize * (int)sizeof(int16_t) * feed_channel;

    // 16kHz downsampled buffer: exactly what the AFE expects
    int afe_buf_bytes   = afe_chunksize * (int)sizeof(int16_t) * feed_channel;

    int16_t *hw_buff  = static_cast<int16_t *>(
        heap_caps_malloc(hw_buf_bytes, MALLOC_CAP_SPIRAM));
    int16_t *afe_buff = static_cast<int16_t *>(
        heap_caps_malloc(afe_buf_bytes, MALLOC_CAP_SPIRAM));

    HalfBandDecimator *decimator = nullptr;
    if (HW_RATE == 2 * AFE_RATE && feed_channel <= HalfBandDecimator::kMaxChannels) {
        void *mem = heap_caps_malloc(sizeof(HalfBandDecimator), MALLOC_CAP_SPIRAM);
        if (mem) decimator = new (mem) HalfBandDecimator();
    }
    if (!decimator) {
        ESP_LOGW(TAG, "feedTask: no anti-alias filter, linear downsample (ch=%d)", feed_channel);
    }

    if (!hw_buff || !afe_buff) {
        ESP_LOGE(TAG, "Failed to allocate feed buffers (hw=%d, afe=%d bytes)",
                 hw_buf_bytes, afe_buf_bytes);
        if (hw_buff)  heap_caps_free(hw_buff);
        if (afe_buff) heap_caps_free(afe_buff);
        if (decimator) heap_caps_free(decimator);
        xSemaphoreGive(m_feed_done);
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(TAG, "feedTask: %luHz→16kHz %s downsample (hw_chunk=%d, afe_chunk=%d, ch=%d)",
             (unsigned long)HW_RATE, decimator ? "half-band" : "linear",
             hw_chunksize, afe_chunksize, feed_channel);

    // The two mic channels of the feed format (e.g. "RMNM" -> 1 and 3) for
    // the stereo recording tap.
    int mic_ch[2] = {-1, -1};
    {
        const char *fmt = m_feed_source->feedInputFormat();
        for (int i = 0, n = 0; fmt[i] && i < feed_channel && n < 2; ++i) {
            if (fmt[i] == 'M') mic_ch[n++] = i;
        }
        if (mic_ch[1] < 0) mic_ch[1] = mic_ch[0];
    }

    // Scratch for the stereo recording tap (2 channels at hw_chunksize
    // frames). Allocated unconditionally (cheap, SPIRAM) so a recording can
    // start on demand without a task restart.
    size_t stereo_tap_scratch_bytes = sizeof(RecordChunkHeader) + (size_t)hw_chunksize * 2 * sizeof(int16_t);
    m_stereo_tap_scratch = mic_ch[0] < 0 ? nullptr : static_cast<uint8_t *>(
        heap_caps_malloc(stereo_tap_scratch_bytes, MALLOC_CAP_SPIRAM));
    if (!m_stereo_tap_scratch) {
        ESP_LOGW(TAG, "feedTask: no stereo recording tap (%u bytes, mics %d/%d)",
                 (unsigned)stereo_tap_scratch_bytes, mic_ch[0], mic_ch[1]);
    }

    esp_task_wdt_add(nullptr);

    bool filtering = decimator != nullptr;  // logs a change of feed_antialias

    // Warm-up: ignore the first ~800ms to let mic hardware bias settle
    int warmup_chunks = 50;



    while (m_task_flag) {
        // Use a timed wait so paused tasks still periodically service TWDT.
        EventBits_t bits = xEventGroupWaitBits(m_audio_event_group,
                                               AUDIO_RUNNING_BIT,
                                               pdFALSE,
                                               pdTRUE,
                                               pdMS_TO_TICKS(250));

        if ((bits & AUDIO_RUNNING_BIT) == 0) {
            esp_task_wdt_reset();
            continue;
        }

        // Re-check task flag after waking — stop() may have unblocked us to exit
        if (!m_task_flag) break;

        // Read 4-channel data at the local hardware rate
        esp_err_t err = m_feed_source->readFeedData(hw_buff, hw_buf_bytes);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "readFeedData failed (err=0x%x) — backing off", err);
            vTaskDelay(pdMS_TO_TICKS(10));
            esp_task_wdt_reset();
            continue;
        }

        if (warmup_chunks > 0) {
            --warmup_chunks;
            std::memset(hw_buff, 0, hw_buf_bytes);
        }

        // Downsample local hardware rate -> 16kHz across all channels
        const bool filter = decimator && m_feed_antialias;
        if (filter != filtering) {
            filtering = filter;
            if (filter) decimator->reset();  // its history is from before the switch
            LOGI_AUDIO("Feed downsample: %s", filter ? "half-band filter" : "every other sample");
        }
        if (filter) {
            decimator->process(hw_buff, hw_chunksize, afe_buff, feed_channel);
        } else {
            resampler.resample(hw_buff, hw_chunksize, afe_buff, afe_chunksize, feed_channel);
        }

        // Feed 16kHz data to AFE SR engine
        m_afe_handle->feed(afe_data, afe_buff);

        // ── Stereo recording tap (pre-AFE mics, native hw_chunksize/rate) ──
        // Bounded (not indefinite) wait: a few ms of backpressure tolerance
        // absorbs brief SD-write stalls without risking a real stall of this
        // already-starved task. seq is incremented every attempt (even on
        // drop) so the writer can detect exactly how many chunks were lost
        // and pad with silence instead of splicing non-adjacent audio.
        if (m_recording_stereo_active && m_stereo_tap_scratch) {
            size_t frame_bytes = (size_t)hw_chunksize * 2 * sizeof(int16_t);
            auto *hdr = reinterpret_cast<RecordChunkHeader *>(m_stereo_tap_scratch);
            hdr->type = RecordChunkType::DATA;
            hdr->size = (uint32_t)frame_bytes;
            hdr->seq  = m_stereo_tap_seq++;
            int16_t *payload = reinterpret_cast<int16_t *>(m_stereo_tap_scratch + sizeof(RecordChunkHeader));
            for (int f = 0; f < hw_chunksize; ++f) {
                payload[2 * f]     = hw_buff[f * feed_channel + mic_ch[0]];
                payload[2 * f + 1] = hw_buff[f * feed_channel + mic_ch[1]];
            }
            if (!BufferManager::getInstance().send(Buffers::RECORD_TX_BUF, m_stereo_tap_scratch,
                                                    sizeof(RecordChunkHeader) + frame_bytes,
                                                    pdMS_TO_TICKS(5))) {
                m_recording_drop_count = m_recording_drop_count + 1;
            }
        }

        // No vTaskDelay here: readFeedData() blocks on I2S DMA, which already yields,
        // and a 1-tick (10 ms) sleep per chunk only ate into the DMA headroom.
        esp_task_wdt_reset();
    }

    if (m_stereo_tap_scratch) {
        heap_caps_free(m_stereo_tap_scratch);
        m_stereo_tap_scratch = nullptr;
    }
    heap_caps_free(hw_buff);
    heap_caps_free(afe_buff);
    if (decimator) heap_caps_free(decimator);  // trivially destructible
    esp_task_wdt_delete(nullptr);
    xSemaphoreGive(m_feed_done);
    vTaskDelete(nullptr);
}

// ============================================================================
// detectTask: fetch AFE results → WakeNet → fire IWakeWordListener callbacks
//
// MultiNet (command recognition) is intentionally removed — POC code only.
// ============================================================================

void WakeWordEngine::detectTask(esp_afe_sr_data_t *afe_data) {
    m_afe_data = afe_data;
    int fetch_chunksize  = m_afe_handle->get_fetch_chunksize(afe_data);

    // The silence timeout is set per session: the wake word's default, or the
    // one a manual wake asked for.
    auto silenceFrames = [fetch_chunksize](uint32_t ms) {
        return (int)((ms * 16000) / (fetch_chunksize * 1000));
    };
    uint32_t silence_timeout_ms = VAD_SILENCE_TIMEOUT_MS;
    int silence_timeout_frames = silenceFrames(silence_timeout_ms);

    ESP_LOGI(TAG, "detect: chunksize=%d  silence_timeout=%d frames",
             fetch_chunksize, silence_timeout_frames);

    esp_task_wdt_add(nullptr);

    // Convenience ref to the ring buffer we stream beamformed audio into
    auto &bm = BufferManager::getInstance();

    // Scratch for the RESAMPLED recording tap — AFE's fetch() output is
    // always mono; size for the worst case fetch_chunksize.
    size_t resampled_tap_scratch_bytes =
        sizeof(RecordChunkHeader) + (size_t)fetch_chunksize * sizeof(int16_t);
    m_resampled_tap_scratch = static_cast<uint8_t *>(
        heap_caps_malloc(resampled_tap_scratch_bytes, MALLOC_CAP_SPIRAM));
    if (!m_resampled_tap_scratch) {
        ESP_LOGW(TAG, "detectTask: failed to allocate resampled recording tap scratch (%u bytes)",
                 (unsigned)resampled_tap_scratch_bytes);
    }

    int silence_frames = 0;

    // Echo measurement (setEchoMeasure): how loud the echo-cancelled mic is
    // and how often the VAD calls it speech, per stretch of assistant voice,
    // and every MUSIC_WINDOW_MS while music plays (tagged with the feed
    // filter setting, to A/B it on one song).
    struct EchoStats {
        bool active = false;
        uint32_t frames = 0, speech = 0, run = 0, longest = 0;
        uint64_t sum_sq = 0, samples = 0;
        int32_t peak = 0;
        void add(const int16_t* pcm, size_t n, bool vad_speech) {
            frames++;
            if (vad_speech) {
                speech++;
                if (++run > longest) longest = run;
            } else {
                run = 0;
            }
            for (size_t i = 0; i < n; i++) {
                int32_t v = pcm[i];
                sum_sq += (uint64_t)(v * v);
                if (v < 0) v = -v;
                if (v > peak) peak = v;
            }
            samples += n;
        }
        void log(const char* what, int frame_ms, const char* tag) const {
            double rms = samples ? sqrt((double)sum_sq / samples) : 0;
            LOGI_AUDIO("Echo%s: %u ms of %s, VAD speech %u%% (longest %u ms), "
                       "AEC out rms %.0f dBFS peak %.0f dBFS",
                       tag, (unsigned)(frames * frame_ms), what,
                       frames ? (unsigned)(speech * 100 / frames) : 0,
                       (unsigned)(longest * frame_ms),
                       rms > 0 ? 20 * log10(rms / 32768) : -96.0,
                       peak > 0 ? 20 * log10(peak / 32768.0) : -96.0);
        }
    } echo, music_echo;
    bool music_filter_on = true;  // the filter setting of the open music window
    const int frame_ms = fetch_chunksize * 1000 / 16000;
    constexpr int MUSIC_WINDOW_MS = 10000;
    // Barge-in echo gate: the mic is streamed during a reply only if the
    // echo-cancelled level over its first second is low. Right after boot
    // the AEC hasn't adapted yet (-32 dBFS, and Gemini heard its own voice
    // and interrupted itself); adapted, replies measure about -53 dBFS.
    // With the gate open, speech over the reply is detected locally too
    // (VAD speech at least TALK_MARGIN_DB above the reply's echo for
    // TALK_MIN_MS): Gemini's own "interrupted" can wait behind the reply
    // audio queued on the connection.
    struct {
        bool active = false, open = false, talked = false;
        int frames = 0, talk_frames = 0, talk_peak = 0;
        uint64_t sum_sq = 0, samples = 0;
        double echo_dbfs = 0;
    } gate;
    const int gate_frames = 1000 / frame_ms;
    constexpr double GATE_MAX_DBFS = -45.0;
    constexpr double TALK_MARGIN_DB = 12.0;
    const int talk_min_frames = 400 / frame_ms;
    auto frameDbfs = [](const int16_t* pcm, size_t n) {
        uint64_t sum_sq = 0;
        for (size_t i = 0; i < n; i++) sum_sq += (uint64_t)((int32_t)pcm[i] * pcm[i]);
        double rms = n ? sqrt((double)sum_sq / n) : 0;
        return rms > 0 ? 20 * log10(rms / 32768) : -96.0;
    };

    while (m_task_flag) {
        // Timed wait keeps the task watchdog satisfied while processing is paused.
        EventBits_t bits = xEventGroupWaitBits(m_audio_event_group,
                                               AUDIO_RUNNING_BIT,
                                               pdFALSE,
                                               pdTRUE,
                                               pdMS_TO_TICKS(250));

        if ((bits & AUDIO_RUNNING_BIT) == 0) {
            esp_task_wdt_reset();
            continue;
        }

        // Re-check task flag after waking — stop() may have unblocked us to exit
        if (!m_task_flag) break;

        // Timed: when stop() ends the feed task first, no more data comes
        // and a plain fetch() would block this task forever.
        afe_fetch_result_t *res = m_afe_handle->fetch_with_delay(afe_data, pdMS_TO_TICKS(100));
        if (!m_task_flag) break;
        if (!res || res->ret_value == ESP_FAIL) {
            // Transient starvation on resume edge; back off briefly and retry.
            ESP_LOGW(TAG, "AFE fetch returned null/fail — possible resume edge, retrying");
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // ── Stream AFE-processed audio into MIC_TX_BUF ───────────────────────
        // res->data is the beamformed + AEC mono output (cleaner than raw Mic1).
        // Only block when assistant voice is actively playing out of the speaker.
        bool assistant_talking = m_assistant_active || AudioOrchestrator::getInstance().isVoiceActive();
        size_t buffered_voice_bytes = bm.getUsedBytes(Buffers::VOICE_RX_BUF);
        // A call streams the mic throughout; the barge-in gate (and its
        // interrupting) is for Gemini's replies only.
        bool barge_stream = m_full_duplex;
        if (m_barge_in && !m_full_duplex && assistant_talking && res->data && res->data_size > 0) {
            if (!gate.active) gate = {}, gate.active = true;
            if (gate.frames < gate_frames) {
                const int16_t* pcm = res->data;
                size_t n = res->data_size / sizeof(int16_t);
                for (size_t i = 0; i < n; i++) gate.sum_sq += (uint64_t)((int32_t)pcm[i] * pcm[i]);
                gate.samples += n;
                if (++gate.frames == gate_frames) {
                    double rms = sqrt((double)gate.sum_sq / gate.samples);
                    gate.echo_dbfs = rms > 0 ? 20 * log10(rms / 32768) : -96.0;
                    gate.open = gate.echo_dbfs < GATE_MAX_DBFS;
                    LOGI_AUDIO("Barge-in: reply echo %.0f dBFS, mic %s for this reply",
                               gate.echo_dbfs, gate.open ? "streams" : "stays off");
                }
            } else if (gate.open && !gate.talked) {
                double db = frameDbfs(res->data, res->data_size / sizeof(int16_t));
                bool talking = res->vad_state == VAD_SPEECH && db >= gate.echo_dbfs + TALK_MARGIN_DB;
                // Leaky count: the VAD flickers while the reply plays over the
                // person's voice, so a short gap doesn't restart it.
                gate.talk_frames = talking ? gate.talk_frames + 1
                                           : (gate.talk_frames > 0 ? gate.talk_frames - 1 : 0);
                if (gate.talk_frames > gate.talk_peak) gate.talk_peak = gate.talk_frames;
                if (gate.talk_frames >= talk_min_frames) {
                    gate.talked = true;
                    LOGI_AUDIO("Barge-in: speech over the reply (%.0f dBFS vs echo %.0f)", db, gate.echo_dbfs);
                    m_listener->onUserSpeechDetected();
                }
            }
            barge_stream = gate.open;
        } else if (!assistant_talking) {
            if (gate.active && gate.open && !gate.talked) {
                LOGI_AUDIO("Barge-in: no speech over the reply (peak %d ms of %d)",
                           gate.talk_peak * frame_ms, talk_min_frames * frame_ms);
            }
            gate.active = false;
        }
        bool block_mic_capture = !barge_stream && (assistant_talking || (buffered_voice_bytes > 0));

        if (m_streaming_active && !block_mic_capture && res->data && res->data_size > 0) {
            bm.send(Buffers::MIC_TX_BUF, res->data, res->data_size);
        }

        const bool have_data = res->data && res->data_size > 0;
        const size_t n_samples = have_data ? res->data_size / sizeof(int16_t) : 0;
        if (m_echo_measure && assistant_talking && have_data) {
            if (!echo.active) echo = {}, echo.active = true;
            echo.add(res->data, n_samples, res->vad_state == VAD_SPEECH);
        } else if (echo.active && !assistant_talking) {
            echo.active = false;
            echo.log("voice", frame_ms, "");
        }

        // Music on the board's speaker (not under a reply): a window at a
        // time, closed early when the music stops or the filter is switched.
        const bool music = m_echo_measure && !assistant_talking && have_data &&
                           AudioOrchestrator::getInstance().isMediaActive();
        const bool filter_on = m_feed_antialias;
        if (music_echo.active &&
            (!music || filter_on != music_filter_on ||
             (int)(music_echo.frames * frame_ms) >= MUSIC_WINDOW_MS)) {
            music_echo.active = false;
            // A window cut short by a switch or a stop is too short to count.
            if ((int)(music_echo.frames * frame_ms) >= MUSIC_WINDOW_MS) {
                char tag[64];
                snprintf(tag, sizeof(tag), " (filter %s, %s)", music_filter_on ? "on" : "off", m_aec_desc);
                music_echo.log("music", frame_ms, tag);
            }
        }
        if (music) {
            if (!music_echo.active) music_echo = {}, music_echo.active = true, music_filter_on = filter_on;
            music_echo.add(res->data, n_samples, res->vad_state == VAD_SPEECH);
        }

        // ── RESAMPLED recording tap ───────────────────────────────────────────
        // Independent of m_streaming_active — recording happens while idle
        // (WakeNet suppressed), so this must not be gated by the assistant
        // streaming state above. res->data stays valid even with WakeNet
        // suppressed (same guarantee the MIC_TX_BUF send above relies on
        // during active assistant sessions, which also run with WakeNet off).
        if (m_recording_resampled_active && m_resampled_tap_scratch &&
            res->data && res->data_size > 0) {
            auto *hdr = reinterpret_cast<RecordChunkHeader *>(m_resampled_tap_scratch);
            hdr->type = RecordChunkType::DATA;
            hdr->size = (uint32_t)res->data_size;
            hdr->seq  = m_resampled_tap_seq++;
            std::memcpy(m_resampled_tap_scratch + sizeof(RecordChunkHeader),
                        res->data, res->data_size);
            if (!bm.send(Buffers::RECORD_TX_BUF, m_resampled_tap_scratch,
                         sizeof(RecordChunkHeader) + res->data_size, pdMS_TO_TICKS(5))) {
                m_recording_drop_count = m_recording_drop_count + 1;
            }
        }

        // ── Wake word detection ───────────────────────────────────────────────
        bool detected = false;
        bool manual = false;
        uint8_t channel = 0;

        if (res->raw_data_channels == 1 &&
            res->wakeup_state == WAKENET_DETECTED) {
            detected = true;
            channel  = (uint8_t)res->trigger_channel_id;
            if (!m_streaming_active) LOGI_SYSTEM("Wake word detected (1-ch) — streaming started");
        } else if (res->raw_data_channels > 1 &&
                   res->wakeup_state == WAKENET_CHANNEL_VERIFIED) {
            detected = true;
            channel  = (uint8_t)res->trigger_channel_id;
            if (!m_streaming_active) LOGI_SYSTEM("Wake word detected (ch %d) — streaming started", channel);
        } else if (m_manual_wake_requested) {
            m_manual_wake_requested = false;
            if (!m_streaming_active) {
                detected = true;
                manual = true;
                LOGI_SYSTEM("Manual wake (API) — streaming started");
            }
        }

        if (detected && m_streaming_active) {
            detected = false;   // WakeNet is off in a session; never start a second one
        }

        if (detected) {
            silence_timeout_ms = VAD_SILENCE_TIMEOUT_MS;
            if (manual && m_manual_silence_ms > 0) {
                silence_timeout_ms = m_manual_silence_ms;
            }
            silence_timeout_frames = silenceFrames(silence_timeout_ms);
            m_streaming_active = true;
            // Disable WakeNet dynamically to save huge CPU cycles during active conversation
            m_afe_handle->disable_wakenet(afe_data);
            ESP_LOGI(TAG, "AFE WakeNet suspended (CPU cycles saved!)");

            // Listener (AudioService) handles EventBus, LEDs, mic gain
            m_listener->onWakeWord(channel);
        }

        // ── VAD-based inactivity supervisor ──────────────────────────────────
        if (m_streaming_active && !assistant_talking) {
            if (res->vad_state == VAD_SPEECH) {
                // Update inactivity timer on active user speech (completely immune to speaker echo)
                m_listener->onSpeechDetected();
                silence_frames = 0;
                if (m_listener->mustEndOnSpeech()) {
                    LOGW_AUDIO("VAD: session stuck. Suspending stream.");
                    m_streaming_active = false;
                    m_listener->onVadTimeout();
                }
            } else {
                silence_frames++;
                if (silence_frames >= silence_timeout_frames &&
                    !m_listener->mayEndOnSilence()) {
                    silence_frames = 0;   // count another full timeout
                } else if (silence_frames >= silence_timeout_frames) {
                    LOGW_AUDIO("VAD: Silence threshold reached (%d ms). Suspending stream.", (int)silence_timeout_ms);
                    m_streaming_active = false; // Suspend immediately to stop pump task
                    silence_frames = 0;
                    m_listener->onVadTimeout();
                }
            }
        } else {
            silence_frames = 0;
        }

        esp_task_wdt_reset();
    }

    if (m_resampled_tap_scratch) {
        heap_caps_free(m_resampled_tap_scratch);
        m_resampled_tap_scratch = nullptr;
    }
    ESP_LOGI(TAG, "detectTask exiting");
    esp_task_wdt_delete(nullptr);
    xSemaphoreGive(m_detect_done);
    vTaskDelete(nullptr);
}

void WakeWordEngine::stopStreaming() {
    m_streaming_active = false;
    m_interruption_triggered = false;
    m_assistant_active = false;
    m_vad_deferred = false;
    if (m_afe_handle && m_afe_data) {
        m_afe_handle->enable_wakenet(m_afe_data);
        ESP_LOGI(TAG, "stopStreaming(): AFE WakeNet re-armed successfully");
    }
}

// ============================================================================
// pauseProcessing / resumeProcessing — EventGroup-based task gating
// ============================================================================

void WakeWordEngine::pauseProcessing() {
    ESP_LOGI(TAG, "pauseProcessing(): parking feedTask and detectTask...");
    // 1. Drop RUNNING bit — both tasks will block at the top of their loops
    //    the next time they reach xEventGroupWaitBits (within one loop iteration).
    if (m_audio_event_group) {
        xEventGroupClearBits(m_audio_event_group, AUDIO_RUNNING_BIT);
    }

    // 2. Disable I2S RX DMA to prevent buffer overflows and save CPU during pause
    if (m_feed_source) {
        m_feed_source->pauseFeed();
    }

    // 3. Flush the AFE internal ring buffer so stale audio doesn't cause pitch/sync artifacts when we resume.
    if (m_afe_handle && m_afe_data) {
        m_afe_handle->reset_buffer(m_afe_data);
    }
    ESP_LOGI(TAG, "pauseProcessing(): pipeline paused and RX DMA disabled.");
}

void WakeWordEngine::setSpeakerMode(bool on) {
    if (on == m_speaker_mode) return;
    if (on) {
        m_speaker_mode = true;
        pauseProcessing();
    } else {
        m_speaker_mode = false;
        resumeProcessing();
    }
    ESP_LOGI(TAG, "Speaker mode %s: wake word and mics %s.", on ? "on" : "off", on ? "off" : "back on");
}

void WakeWordEngine::resumeProcessing() {
    if (m_speaker_mode) {
        ESP_LOGI(TAG, "resumeProcessing(): skipped, speaker mode keeps the mics off.");
        return;
    }
    ESP_LOGI(TAG, "resumeProcessing(): releasing feedTask and detectTask...");
    // 1. Re-enable I2S RX DMA to get a completely fresh stream of microphone audio
    if (m_feed_source) {
        m_feed_source->resumeFeed();
    }

    // 2. Set RUNNING bit — both tasks unblock simultaneously in the FreeRTOS scheduler
    if (m_audio_event_group) {
        xEventGroupSetBits(m_audio_event_group, AUDIO_RUNNING_BIT);
    }
    ESP_LOGI(TAG, "resumeProcessing(): pipeline resumed and RX DMA enabled.");
}
