#pragma once

#include "core_sysdb/ReactorTask.h"
#include "common/hw_types.h"
#include "audio_core/IWakeWordListener.h"
#include "app/audio/SessionGuard.h"
#include <memory>

class AudioHal;
class SpeakerPlaybackTask;

/**
 * @brief Unified Audio Service — ReactorTask + IWakeWordListener.
 *
 * Replaces the old IService+TaskBase architecture.
 *
 * Watches:
 *   COMP::AUDIO    — volume, mic gain, sample rate, session flags
 *   COMP::PIPELINE — pipeline mode switches (GEMINI_LIVE ↔ RTP ↔ WAKE_IDLE)
 *
 * Owns:
 *   WakeWordEngine lifecycle (start/stop/pause/resume)
 *   SpeakerPlaybackTask lifecycle (mixing & I2S playback)
 *
 * Injected:
 *   AudioHal& — hardware driver (I2S + codecs)
 */
class AudioService : public ReactorTask, public IWakeWordListener {
public:
    explicit AudioService(AudioHal& hal, const HardwareAudioHandles& handles);
    ~AudioService() override;

    bool begin();

    // Echo measurement and barge-in (system.ndb settings), applied at once.
    static void setVoiceOptions(bool echo_measure, bool barge_in);
    // The wake-word feed's anti-alias filter (feed_antialias setting).
    static void setFeedAntialias(bool on);
    // The AFE's echo canceller settings (aec_* settings; 0 = default). Before
    // begin() they just take effect at start. After it, the AFE is rebuilt
    // on a worker task if nothing holds the pipeline; returns false if it
    // can't be now (the settings then apply at the next boot).
    static bool setAecOptions(uint8_t mode, uint8_t filter_len, uint8_t nlp);

    // IWakeWordListener interface
    void onWakeWord(uint8_t channel) override;
    void onVadTimeout() override;
    bool mayEndOnSilence() override;
    bool mustEndOnSpeech() override;
    void onUserSpeechDetected() override;
    void onSpeechDetected() override;

    // ReactorTask interface
    void onStateChanged(ComponentMask changed, const SystemState& snap) override;

protected:

private:
    AudioHal&             m_hal;
    HardwareAudioHandles  m_handles;
    bool                  m_initialized = false;

    PipelineMode m_current_pipeline_mode  = PipelineMode::WAKE_IDLE;
    bool                  m_last_applied_mic_enabled = true;
    bool                  m_speaker_mode_applied = false;
    bool                  m_last_applied_session_active = false;

    void applyPipelineModeSwitch(PipelineMode mode);
    void enterAssistantPlaybackModeNow();
    void returnToWakeMode();
    // Speaker mode on: wake word and mics off, then the codec to 48 kHz.
    // Off: the codec back to 32 kHz, then the mics. Blocks until the mixer
    // has switched (a few hundred ms).
    void applySpeakerMode(bool on);

    std::unique_ptr<SpeakerPlaybackTask> m_speaker_task;

    App::SessionGuard m_guard;   // the stuck-session rules (SessionLimits)

    static constexpr const char* TAG = "AudioSvc";
    // After the ready chime, silence ends the session only once this has
    // passed (mayEndOnSilence).
    static constexpr int64_t LISTEN_GRACE_US = 2500 * 1000;
};
