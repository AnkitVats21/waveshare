#include "app/input/KeyService.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "core_sysdb/thread_config.h"
#include "media_player/MusicPlaybackService.h"
#include "app/audio/recording/AudioRecorder.h"
#include "app/led/LedService.h"
#include "audio_core/WakeWordEngine.h"
#include "voice_session/AssistantService.h"
#include "services/alarm/AlarmService.h"
#include "freertos/idf_additions.h"
#include <algorithm>

static auto& sysdb = EmbeddedSysDb::getInstance();

static constexpr uint32_t POLL_MS = 20;
static constexpr int VOLUME_STEP = 5;

// Keys 2-5 in polling order; what each gesture does is in Input::KeyModes.
const ExpanderKeyInput::KeyId KeyService::KEYS[KEY_COUNT] = {KeyId::KEY_2, KeyId::KEY_3, KeyId::KEY_4, KeyId::KEY_5};

KeyService::KeyService(ExpanderKeyInput& input, MusicPlaybackService& music, AudioRecorder& recorder)
    : ReactorTask({
          "key_svc",
          ThreadConfig::StackSize::STACK_MEDIUM,
          ThreadConfig::Priority::KEY_POLL,
          ThreadConfig::CORE_NETWORK,
          0 // Pure writer, does not watch any state components
      })
    , m_input(input)
    , m_music(music)
    , m_recorder(recorder)
{}

void KeyService::run() {
    ESP_LOGI(TAG, "KeyService polling loop active.");
    while (m_running) {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        runPlayAction(m_play.tick(now_ms));   // before the keys: a pending click is still in its window
        // The alarm's mode follows its state (ringing or snoozed); Approval
        // follows an agent's question that was spoken and waits for its answer.
        m_modes.set(Input::KeyModes::Mode::Alarm, sysdb.snapshot().alarm.state != AlarmRingState::IDLE);
        Announce::Item question;
        const bool asking = Services::AlarmService::getInstance().announcer().waitingQuestion(question);
        if (asking != m_modes.on(Input::KeyModes::Mode::Approval)) {
            ESP_LOGI(TAG, "Keys: %s", asking ? "approval mode (hold key 4 to allow, key 2 to refuse)" : "approval mode off");
            m_modes.set(Input::KeyModes::Mode::Approval, asking);
            LedService::setApproval(asking);
        }
        for (size_t i = 0; i < KEY_COUNT; ++i) {
            const int n = (int)KEYS[i] + 1;
            Key& k = m_keys[i];
            const bool was_down = k.gesture.down();
            const Event e = k.gesture.update(m_input.isPressed(KEYS[i]), now_ms);
            if (e != Event::None) handle(n, k, e);
            if (was_down && !k.gesture.down()) m_modes.release(n);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void KeyService::handle(int n, Key& k, Event e) {
    using G = Input::KeyModes::Gesture;
    if (e == Event::Down) {
        const Action a = m_modes.down(n);
        ESP_LOGI(TAG, "Key %d pressed (%s)", n, Input::KeyModes::name(m_modes.owner(n)));
        k.taken = run(a, n);
        return;
    }
    if (k.taken) return;
    const G g = e == Event::Click ? G::Click : e == Event::LongPress ? G::LongPress : G::Hold;
    run(m_modes.gesture(n, g), n);
}

bool KeyService::run(Action a, int n) {
    switch (a) {
    case Action::None: return false;
    case Action::StopRecording: return stopRecording();
    case Action::StartProcessedRecording: startProcessedRecording(); break;
    case Action::StartStereoRecording: startStereoRecording(); break;
    case Action::VolumeUp: volumeUp(); break;
    case Action::VolumeDown: volumeDown(); break;
    case Action::NextTrack: nextTrack(); break;
    case Action::PreviousTrack: previousTrack(); break;
    case Action::PlayKey: playKey(); break;
    case Action::NextVolumeTarget: nextVolumeTarget(); break;
    case Action::AlarmStop: alarmKey(true); return true;
    case Action::AlarmSnooze: alarmKey(false); return true;
    case Action::Approve:
    case Action::Deny: {
        const bool approve = a == Action::Approve;
        const uint64_t now = (uint64_t)(esp_timer_get_time() / 1000);
        // The question may have been answered or withdrawn mid-press.
        if (Services::AlarmService::getInstance().announcer().answer(0, approve, Announce::By::Key, now) ==
            Announce::AnswerResult::Answered) {
            ESP_LOGI(TAG, "Key %d: the agent's question is %s", n, approve ? "approved" : "refused");
        } else {
            ESP_LOGI(TAG, "Key %d: %s, but no question is waiting", n, Input::KeyModes::name(a));
        }
        break;
    }
    }
    return false;
}

// While an alarm rings or is snoozed, the keys belong to it: key 2 stops it,
// any other key snoozes it.
void KeyService::alarmKey(bool stop) {
    ESP_LOGI(TAG, "%s the alarm", stop ? "Stopping" : "Snoozing");
    sysdb.mutate([stop](SystemState& s) {
        if (stop) s.alarm.stop_requested = true;
        else s.alarm.snooze_requested = true;
    });
}

// ── Actions ─────────────────────────────────────────────────────────────────

bool KeyService::stopRecording() {
    if (!m_recorder.isRecording()) return false;
    ESP_LOGI(TAG, "Stopping the recording");
    m_recorder.stopRecording(AudioRecorder::StopReason::MANUAL);
    return true;
}

void KeyService::startProcessedRecording() {
    ESP_LOGI(TAG, "Starting a PROCESSED recording");
    m_recorder.startRecording(AudioRecorder::RecordMode::PROCESSED);
}

void KeyService::startStereoRecording() {
    ESP_LOGI(TAG, "Starting a STEREO recording");
    m_recorder.startRecording(AudioRecorder::RecordMode::STEREO);
}

void KeyService::volumeUp() { stepVolume(VOLUME_STEP); }
void KeyService::volumeDown() { stepVolume(-VOLUME_STEP); }

// The hub speaker with this id, from the hub's last music_state; nullptr if
// it isn't there (or the hub doesn't run the music).
static const MusicHub::Speaker* findSpeaker(const MusicHub::Speakers& sp, const std::string& id) {
    for (const MusicHub::Speaker& s : sp.list) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

void KeyService::stepVolume(int delta) {
    if (!m_volume_target.empty()) {
        const MusicHub::Speakers sp = m_music.hubActive() ? m_music.hubSpeakers() : MusicHub::Speakers{};
        const MusicHub::Speaker* s = findSpeaker(sp, m_volume_target);
        if (s && m_music.hubVolume(s->id.c_str(), delta)) {
            ESP_LOGI(TAG, "Volume of %s %+d", s->name.c_str(), delta);
            // The level it will report back (unknown: the step alone).
            if (s->volume >= 0) LedService::showLevel(s->volume + delta, BLUE_LED);
            return;
        }
        ESP_LOGI(TAG, "Speaker %s gone: the volume keys are the board's again", m_volume_target.c_str());
        m_volume_target.clear();
    }
    int level = 0;
    sysdb.mutate([delta, &level](SystemState& s) {
        const int old_vol = s.audio.speaker_volume;
        s.audio.speaker_volume = std::clamp(old_vol + delta, 0, 100);
        level = s.audio.speaker_volume;
        ESP_LOGI(TAG, "Volume %d -> %d", old_vol, level);
    });
    LedService::showLevel(level, WHITE_LED);
}

// Board, then each hub speaker in turn, then the board again. With no
// speakers it stays on the board (the ring shows the board's level).
void KeyService::nextVolumeTarget() {
    const MusicHub::Speakers sp = m_music.hubActive() ? m_music.hubSpeakers() : MusicHub::Speakers{};
    size_t at = 0;   // 0: the board; i + 1: sp.list[i]
    for (size_t i = 0; i < sp.list.size(); ++i) {
        if (sp.list[i].id == m_volume_target) at = i + 1;
    }
    at = (at + 1) % (sp.list.size() + 1);
    if (at == 0) {
        m_volume_target.clear();
        ESP_LOGI(TAG, "Volume keys: the board");
        LedService::showLevel(sysdb.snapshot().audio.speaker_volume, WHITE_LED);
        return;
    }
    const MusicHub::Speaker& s = sp.list[at - 1];
    m_volume_target = s.id;
    ESP_LOGI(TAG, "Volume keys: %s", s.name.c_str());
    // A speaker that hasn't said its level: one LED, so the colour still shows.
    LedService::showLevel(s.volume >= 0 ? s.volume : 1, BLUE_LED);
}

void KeyService::togglePlay() {
    ESP_LOGI(TAG, "Toggling playback");
    m_music.postCommand(MediaCmdType::TOGGLE_PLAY_PAUSE);
}

void KeyService::playKey() {
    using Media = Input::PlayKey::Media;
    const SystemState snap = sysdb.snapshot();
    const AssistantState st = snap.assistant.session_state;
    // Closing and the error cooldown count as no session: a click then
    // starts the next one (or is refused while the engine can't wake).
    const bool open = st != AssistantState::Idle && st != AssistantState::Closing &&
                      st != AssistantState::ErrorCooldown;
    Media media = Media::None;
    switch (snap.media.state) {
    case MediaPlaybackState::PLAYING:
    case MediaPlaybackState::BUFFERING:
    case MediaPlaybackState::RESOLVING:
        media = Media::Playing;
        break;
    case MediaPlaybackState::PAUSED:
        media = Media::Paused;
        break;
    default:
        break;
    }
    runPlayAction(m_play.click(open, media, (uint32_t)(esp_timer_get_time() / 1000)));
}

void KeyService::runPlayAction(Input::PlayKey::Action a) {
    using Action = Input::PlayKey::Action;
    switch (a) {
    case Action::TogglePlay:
        togglePlay();
        break;
    case Action::StartSession:
        ESP_LOGI(TAG, "Play key: starting a voice session");
        if (!WakeWordEngine::getInstance().requestManualWake(0)) {
            ESP_LOGW(TAG, "Play key: no session (the wake word is suppressed or a session is streaming)");
        }
        break;
    case Action::EndSession:
        ESP_LOGI(TAG, "Play key: ending the voice session");
        AssistantService::closeNow();
        break;
    default:
        break;
    }
}

void KeyService::nextTrack() {
    ESP_LOGI(TAG, "Next track");
    m_music.postCommand(MediaCmdType::NEXT);
}

void KeyService::previousTrack() {
    ESP_LOGI(TAG, "Previous track");
    m_music.postCommand(MediaCmdType::PREVIOUS);
}
