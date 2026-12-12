#include "AudioService.h"

#include <atomic>

#include "audio_core/AudioOrchestrator.h"
#include "audio_core/MicCapture.h"
#include "audio_core/SpeakerPlayback.h"
#include "audio_core/AlertPlayer.h"
#include "audio_core/WakeWordEngine.h"
#include "audio_core/OutputRate.h"
#include "core_sysdb/AppLogger.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "core_sysdb/thread_config.h"
#include "voice_session/AssistantService.h"
#include "gemini_live/VoiceAgent.h"
#include "esp_timer.h"
#include "hal/Board.h"
#include "hal/audio/AudioHal.h"
#include "core_sysdb/BufferManager.h"

static auto &sysdb = EmbeddedSysDb::getInstance();

// ─────────────────────────────────────────────────────────────────────────────
// Construction
// ─────────────────────────────────────────────────────────────────────────────

AudioService::AudioService(AudioHal& hal, const HardwareAudioHandles& handles)
    : ReactorTask({
          "audio_svc",
          ThreadConfig::StackSize::STACK_NORMAL,
          ThreadConfig::AUDIO_SERVICE,
          ThreadConfig::CORE_AUDIO,
          COMP::AUDIO | COMP::PIPELINE | COMP::ASSISTANT
      })
    , m_hal(hal)
    , m_handles(handles)
{}

AudioService::~AudioService() {
    if (m_speaker_task) {
        m_speaker_task->stop();
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Begin — called once after Board::begin()
// ─────────────────────────────────────────────────────────────────────────────

bool AudioService::begin() {
    if (m_initialized) return true;

    auto snap = sysdb.snapshot();

    // Verify ring buffers are allocated (done in app_main via BufferManager)
    if (!BufferManager::getInstance().handle(Buffers::MIC_TX_BUF) ||
        !BufferManager::getInstance().handle(Buffers::VOICE_RX_BUF) ||
        !BufferManager::getInstance().handle(Buffers::MEDIA_RX_BUF)) {
        LOGE_AUDIO("Ring buffers not allocated — was BufferManager initialized?");
        return false;
    }

    m_speaker_task = std::make_unique<SpeakerPlaybackTask>();
    m_speaker_task->setAmpControl([](bool on) {
        Board::getInstance().getIoExpanderInstance().setPowerRail(on);
    });
    m_speaker_task->setRateControl([](uint32_t hz) {
        return Board::getInstance().setHardwareSampleRate(hz);
    });
    m_speaker_task->start(m_handles.play_dev);
    AudioOrchestrator::getInstance().setSpeakerPlayback(m_speaker_task.get());

    // Wire WakeWordEngine — inject AudioHal& as IAudioFeedSource, self as listener
    auto& ww = WakeWordEngine::getInstance();
    ww.setFeedSource(&m_hal);
    ww.setListener(this);

#ifdef CONFIG_WAVESHARE_WAKEWORD_ENABLE
    if (ww.begin()) {
        LOGI_AUDIO("WakeWordEngine started.");
    } else {
        LOGW_AUDIO("WakeWordEngine failed to start (check 'model' partition).");
    }
#endif

    m_initialized = true;
    m_last_applied_session_active = snap.audio.session_active;
    
    // Sync initial hardware levels to match boot SysDb values
    m_hal.setPlayVolume(snap.audio.speaker_volume);
    m_speaker_task->setTone(snap.audio.bass_db, snap.audio.treble_db);
    m_hal.setRecordGain(snap.audio.mic_gain_db);
    m_last_applied_mic_enabled = snap.audio.mic_enabled;

    LOGI_AUDIO("AudioService operational — codec %lu Hz, music %lu Hz.",
               (unsigned long)snap.audio.sample_rate, (unsigned long)MEDIA_SAMPLE_RATE);
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// ReactorTask::onStateChanged — fast path, called from task context
// ─────────────────────────────────────────────────────────────────────────────

void AudioService::onStateChanged(ComponentMask changed, const SystemState& snap) {
    // 1. Reconcile Playback Volume
    if (((changed & COMP::AUDIO) && (changed & BIT_AUDIO::SPEAKER_VOLUME)) || (changed == 0)) {
        int target_vol = snap.audio.speaker_volume;
        if (m_hal.getPlayVolume() != target_vol) {
            m_hal.setPlayVolume(target_vol);
            LOGI_AUDIO("Volume applied: %d", target_vol);
        }
    }

    if (((changed & COMP::AUDIO) && (changed & BIT_AUDIO::TONE)) || (changed == 0)) {
        if (m_speaker_task) m_speaker_task->setTone(snap.audio.bass_db, snap.audio.treble_db);
    }

    // 2. Reconcile Mic Record Gain
    if (((changed & COMP::AUDIO) && (changed & BIT_AUDIO::MIC_GAIN)) || (changed == 0)) {
        float target_gain = snap.audio.mic_gain_db;
        if (m_hal.getRecordGain() != target_gain) {
            m_hal.setRecordGain(target_gain);
            LOGI_AUDIO("Mic gain applied: %.1f dB", target_gain);
        }
    }

    // 3. Reconcile Mic Enablement
    if (((changed & COMP::AUDIO) && (changed & BIT_AUDIO::MIC_ENABLED)) || (changed == 0)) {
        if (snap.audio.mic_enabled != m_last_applied_mic_enabled) {
            m_last_applied_mic_enabled = snap.audio.mic_enabled;
        }
    }

    // 3b. Speaker mode
    if (((changed & COMP::AUDIO) && (changed & BIT_AUDIO::SPEAKER_MODE)) || (changed == 0)) {
        if (snap.audio.speaker_mode != m_speaker_mode_applied) applySpeakerMode(snap.audio.speaker_mode);
    }

    // 4. Assistant session state management
    auto session = snap.assistant.session_state;
    bool session_changed = ((changed & COMP::ASSISTANT) && (changed & BIT_ASSISTANT::SESSION_STATE)) || 
                           ((changed & COMP::AUDIO) && (changed & (BIT_AUDIO::SESSION_ACTIVE | BIT_AUDIO::ASST_SPEAKING | BIT_AUDIO::TURN_COMPLETE))) ||
                           (changed == 0);

    if (session_changed) {
        // Transition A: Enter assistant speaking mode
        if (session == AssistantState::AssistantSpeaking && 
            !snap.audio.turn_complete_pending) {
            
            enterAssistantPlaybackModeNow();
        }

        // Transition B: Return to wake mode when session becomes Idle/Closing
        bool session_ended = (m_last_applied_session_active && !snap.audio.session_active);
        bool needs_wake_restore = (session == AssistantState::Idle || session == AssistantState::Closing);

        if (session_ended || needs_wake_restore) {
            returnToWakeMode();
            m_last_applied_session_active = snap.audio.session_active;
        } else if (snap.audio.session_active != m_last_applied_session_active) {
            m_last_applied_session_active = snap.audio.session_active;
        }
    }

    // 5. Reconcile Pipeline Mode (runs after session management)
    if (((changed & COMP::PIPELINE) && (changed & BIT_PIPELINE::MODE)) || (changed == 0)) {
        if (snap.pipeline.mode != m_current_pipeline_mode) {
            applyPipelineModeSwitch(snap.pipeline.mode);
        }
    }

    // Transition C: Turn-complete cleanup (re-arm WakeNet)
    if ((changed & COMP::AUDIO) && (changed & BIT_AUDIO::TURN_COMPLETE) && !snap.audio.turn_complete_pending) {
        auto& ww = WakeWordEngine::getInstance();
        ww.setAssistantActive(false);
        ww.setVadDeferred(false);
        ww.resumeHardware();
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// IWakeWordListener — callbacks from WakeWordEngine::detectTask
// ─────────────────────────────────────────────────────────────────────────────

void AudioService::onWakeWord(uint8_t channel) {
    LOGI_AUDIO("Wake word (ch %d) — mutating SysDb COMP_ASSISTANT.", channel);
    // The backend first: the connection is requested in the same mutation.
    VoiceAgent::selectForSession();
    m_guard.reset();
    sysdb.mutate([](SystemState& s) {
        s.assistant.session_state  = AssistantState::StartingSession;
        s.assistant.visual_state   = AssistantVisualState::Thinking;
        s.assistant.connect_requested = true;
    });
}

bool AudioService::mayEndOnSilence() {
    if (AssistantService::lineOpen()) return false;   // the line is mostly silence
    auto snap = sysdb.snapshot();
    // The silence counted from the wake; a cold connection can take 2 s of
    // it. Hold until the person has had a moment to speak after the ready
    // chime (the count then starts again).
    if (snap.assistant.session_state == AssistantState::StartingSession ||
        snap.assistant.session_state == AssistantState::Connecting) {
        LOGI_AUDIO("VAD timeout held (still connecting).");
        return false;
    }
    const int64_t listening_us = AssistantService::listeningSinceUs();
    if (listening_us && esp_timer_get_time() - listening_us < LISTEN_GRACE_US) {
        LOGI_AUDIO("VAD timeout held (listening for %d ms).", (int)((esp_timer_get_time() - listening_us) / 1000));
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000;
    // A running tool (a search, a song lookup, a speaker connecting) holds
    // the session without the reply-hold limit: its own cap is
    // VoiceAgent::TOOL_WAIT_MS.
    if (VoiceAgent::active().toolRunning()) {
        m_guard.holdExpired(now_ms, false);   // the reply hold starts after it
        LOGI_AUDIO("VAD timeout held (a tool is running).");
        return false;
    }
    const bool holding = snap.assistant.end_after_reply || VoiceAgent::active().awaitingReply();
    if (m_guard.holdExpired(now_ms, holding)) {
        LOGW_AUDIO("Ending: no reply for %d s (the hold on the silence timeout expired).",
                   (int)(App::SessionLimits::REPLY_HOLD_MAX_MS / 1000));
        return true;
    }
    if (snap.assistant.end_after_reply || snap.audio.assistant_speaking || snap.audio.turn_complete_pending) {
        LOGI_AUDIO("VAD timeout held (end_after_reply=%d, speaking=%d, turn_pending=%d).",
                   (int)snap.assistant.end_after_reply, (int)snap.audio.assistant_speaking, (int)snap.audio.turn_complete_pending);
        return false;
    }
    // Gemini heard a question (or a reminder's text turn, or a tool result)
    // and its reply hasn't started; over music it can take several seconds.
    if (VoiceAgent::active().awaitingReply()) {
        LOGI_AUDIO("VAD timeout held (waiting for the reply).");
        return false;
    }
    return true;
}

void AudioService::onVadTimeout() {
    LOGI_AUDIO("VAD timeout — returning to Idle.");
    sysdb.mutate([](SystemState& s) {
        if (s.assistant.session_state == AssistantState::StreamingUserAudio ||
            s.assistant.session_state == AssistantState::WaitingForFollowup) {
            s.assistant.session_state = AssistantState::Idle;
            s.assistant.visual_state  = s.system.wifi_connected
                                        ? AssistantVisualState::Idle
                                        : AssistantVisualState::Offline;
        }
    });
}

void AudioService::onUserSpeechDetected() {
    VoiceAgent::active().interruptReply();
}

void AudioService::onSpeechDetected() {
    m_guard.noteSpeech(esp_timer_get_time() / 1000);
}

bool AudioService::mustEndOnSpeech() {
    if (AssistantService::lineOpen()) return false;   // the PC decides what is for Claude
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!m_guard.dueForCheck(now_ms)) return false;
    auto snap = sysdb.snapshot();
    if (snap.assistant.session_state != AssistantState::StreamingUserAudio &&
        snap.assistant.session_state != AssistantState::WaitingForFollowup) {
        return false;   // connecting, or the reply is on
    }
    const int64_t listening_us = AssistantService::listeningSinceUs();
    if (!listening_us) return false;
    if (VoiceAgent::active().toolRunning()) {
        m_guard.check(now_ms, now_ms, true, false);   // sound without words while a tool runs is fine
        return false;
    }
    const bool holding = snap.assistant.end_after_reply || VoiceAgent::active().awaitingReply();
    const bool busy = holding || snap.audio.assistant_speaking || snap.audio.turn_complete_pending;
    const int64_t words_us = VoiceAgent::lastInputWordsUs();
    const int64_t words_ms = words_us ? words_us / 1000 : App::SessionGuard::kNone;
    switch (m_guard.check(now_ms, std::max<int64_t>(words_ms, listening_us / 1000), busy, holding)) {
        case App::SessionGuard::Verdict::SoundNoWords:
            LOGW_AUDIO("Ending: sound but no words for %d s (music or noise nearby).",
                       (int)(App::SessionLimits::SOUND_NO_WORDS_MS / 1000));
            return true;
        case App::SessionGuard::Verdict::ReplyHoldExpired:
            LOGW_AUDIO("Ending: no reply for %d s (the hold on the silence timeout expired).",
                       (int)(App::SessionLimits::REPLY_HOLD_MAX_MS / 1000));
            return true;
        default:
            return false;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Internal helpers
// ─────────────────────────────────────────────────────────────────────────────

static const char* pipelineModeToString(PipelineMode mode) {
    switch (mode) {
        case PipelineMode::WAKE_IDLE:    return "WAKE_IDLE";
        case PipelineMode::GEMINI_LIVE:  return "GEMINI_LIVE";
        default:                         return "Unknown";
    }
}

void AudioService::applyPipelineModeSwitch(PipelineMode mode) {
    if (m_current_pipeline_mode == mode && m_initialized) return;
    m_current_pipeline_mode = mode;

    LOGI_AUDIO("Pipeline mode switch → %s", pipelineModeToString(mode));
    switch (mode) {
        case PipelineMode::WAKE_IDLE:
            WakeWordEngine::getInstance().resumeHardware();
            break;
        case PipelineMode::GEMINI_LIVE:
            // VoiceUplinkPump handles its own uplink
            break;
    }
}

void AudioService::enterAssistantPlaybackModeNow() {
    auto& ww = WakeWordEngine::getInstance();
    ww.setAssistantActive(true);
    ww.setVadDeferred(true);
    // Half-duplex unless barge-in (or its echo measurement) needs the mic
    // during the reply; the codec runs at one rate, so it can keep recording.
    if (!ww.keepMicDuringVoice()) ww.pauseHardware();
}

bool AudioService::setAecOptions(uint8_t mode, uint8_t filter_len, uint8_t nlp) {
    auto& ww = WakeWordEngine::getInstance();
    WakeWordEngine::AecOptions o;
    o.mode = mode;
    o.filter_len = filter_len;
    o.nlp = nlp;
    ww.setAecOptions(o);
    if (!ww.isRunning()) return true;  // begin() will use them
    static std::atomic<bool> busy{false};
    if (!ww.canRestart() || busy.exchange(true)) return false;
    // The AFE is rebuilt off the caller's task (the HTTP server's stack is
    // in PSRAM; building it reads the models from flash), on an internal-RAM
    // stack. The task holds nothing with a destructor when it deletes itself.
    auto task = [](void*) {
        bool ok = WakeWordEngine::getInstance().restart();
        if (ok) {
            LOGI_AUDIO("AFE rebuilt: %s", WakeWordEngine::getInstance().aecDescription());
        } else {
            LOGE_AUDIO("AFE rebuild failed; the wake word is off until a reboot");
        }
        busy = false;
        vTaskDelete(nullptr);
    };
    if (xTaskCreatePinnedToCore(task, "afe_rebuild", 6144, nullptr, 5, nullptr, 0) != pdPASS) {
        busy = false;
        return false;
    }
    return true;
}

void AudioService::setFeedAntialias(bool on) {
    WakeWordEngine::getInstance().setFeedAntialias(on);
}

void AudioService::setVoiceOptions(bool echo_measure, bool barge_in) {
    WakeWordEngine::getInstance().setEchoMeasure(echo_measure);
    WakeWordEngine::getInstance().setBargeIn(barge_in);
    VoiceAgent::active().setBargeIn(barge_in);
}

void AudioService::returnToWakeMode() {
    auto& ww = WakeWordEngine::getInstance();
    ww.stopStreaming();
    ww.setAssistantActive(false);
    ww.setVadDeferred(false);
    ww.resumeHardware();

    LOGI_AUDIO("Wake mode restored.");
}

// ─────────────────────────────────────────────────────────────────────────────
// Speaker mode
// ─────────────────────────────────────────────────────────────────────────────

void AudioService::applySpeakerMode(bool on) {
    auto& ww = WakeWordEngine::getInstance();
    const uint32_t rate = on ? OutputRate::SPEAKER_MODE_RATE : LOCAL_SAMPLE_RATE;
    LOGI_AUDIO("Speaker mode %s: codec to %lu Hz.", on ? "on" : "off", (unsigned long)rate);

    if (on) {
        ww.setSpeakerMode(true);
        vTaskDelay(pdMS_TO_TICKS(100));   // the feed task parks before the clock changes
    }
    OutputRate::request(rate);
    // The mixer switches between two writes: within a frame or two, plus the
    // codec's settle time.
    for (int i = 0; i < 100 && OutputRate::current() != rate; ++i) vTaskDelay(pdMS_TO_TICKS(20));

    const uint32_t now = OutputRate::current();
    const bool ok = now == rate;
    if (!ok) {
        LOGE_AUDIO("Speaker mode: codec still at %lu Hz.", (unsigned long)now);
        OutputRate::request(now);   // no late switch under the mics
    }

    // Off, or on but the switch failed: the mics come back (at 32 kHz).
    if (!on || !ok) ww.setSpeakerMode(false);
    m_speaker_mode_applied = on && ok;
    const bool applied = m_speaker_mode_applied;
    sysdb.mutate([now, applied](SystemState& s) {
        s.audio.sample_rate = now;
        s.audio.speaker_mode = applied;
    });
}
