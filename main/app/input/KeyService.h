#pragma once

#include "core_sysdb/ReactorTask.h"
#include "hal/input/ExpanderKeyInput.h"
#include "app/input/KeyGesture.h"
#include "app/input/PlayKey.h"
#include "app/input/KeyModes.h"
#include <string>

class MusicPlaybackService;
class AudioRecorder;

/**
 * @brief Polls the keys and runs their actions (app/README.md, "Keys").
 *
 * Each key's gestures come from a KeyGesture; which action they run comes
 * from Input::KeyModes, the mode stack (Alarm over Approval over Normal).
 * While an alarm rings or is snoozed, the Alarm mode is on: key 2 stops the
 * alarm, the others snooze it, and nothing else runs for that press. The
 * Approval mode (an agent's question, Pluto M4) takes keys 2 and 4.
 * Key 1 is the chip's reset line and can't be read, so it isn't polled.
 *
 * Key 4's click plays or pauses music, and starts or ends a voice session
 * when no music is playing (Input::PlayKey; a double click while paused).
 *
 * The volume keys step the board's volume, or a hub speaker's (an Orbit
 * speaker) after a long press of key 4 picks it; the ring shows the level,
 * white for the board, blue for a speaker. A speaker that leaves the hub
 * gives the keys back to the board.
 */
class KeyService : public ReactorTask {
public:
    KeyService(ExpanderKeyInput& input, MusicPlaybackService& music, AudioRecorder& recorder);

    // Pure writer: watches no state.
    void onStateChanged(ComponentMask, const SystemState&) override {}

protected:
    void run() override;

private:
    using KeyId = ExpanderKeyInput::KeyId;
    using Event = Input::KeyGesture::Event;

    using Action = Input::KeyModes::Action;

    static constexpr size_t KEY_COUNT = 4;   // keys 2-5
    static const KeyId KEYS[KEY_COUNT];

    struct Key {
        Input::KeyGesture gesture;
        bool taken = false;   // by a down action (the alarm, a stopped recording), until release
    };

    void handle(int n, Key& k, Event e);
    // Runs an action; for a down action, true when it takes the whole press
    // (no click, long press or hold follows).
    bool run(Action a, int n);
    void alarmKey(bool stop);

    // Actions
    bool stopRecording();
    void startProcessedRecording();
    void startStereoRecording();
    void volumeUp();
    void volumeDown();
    void stepVolume(int delta);
    void togglePlay();
    void playKey();
    void runPlayAction(Input::PlayKey::Action a);
    void nextVolumeTarget();
    void nextTrack();
    void previousTrack();

    ExpanderKeyInput& m_input;
    MusicPlaybackService& m_music;
    AudioRecorder& m_recorder;
    Key m_keys[KEY_COUNT];
    Input::PlayKey m_play;   // key 4's click: music or a voice session
    Input::KeyModes m_modes;
    std::string m_volume_target;   // a hub speaker's id; empty: the board

    static constexpr const char* TAG = "KeySvc";
};
