#pragma once

#include <cstddef>
#include <cstdint>

namespace Input {

/**
 * @brief Which action a key gesture runs, given the key modes that are on
 * (design "Pluto", 6.5). Plain C++ with no I/O, host-tested.
 *
 * A mode is a binding table plus the keys it takes. Modes stack in a fixed
 * order, top first: Alarm (ringing or snoozed), Approval (an agent's question
 * waits for a key), Normal (always on). The top mode that takes a key owns
 * it; keys it doesn't take fall through to the mode below. A press belongs
 * to the mode that owned its key when it went down, until it is released, so
 * a mode that comes or goes mid-press never gets half a press.
 *
 * Keys are 2-5 (key 1 is the chip's reset line and can't be read).
 */
class KeyModes {
public:
    enum class Mode : uint8_t { Normal, Approval, Alarm };
    enum class Gesture : uint8_t { Down, Click, LongPress, Hold };
    enum class Action : uint8_t {
        None,
        StopRecording,      // down; takes the press only if a recording ran
        StartProcessedRecording,
        StartStereoRecording,
        VolumeUp,
        VolumeDown,
        NextTrack,
        PreviousTrack,
        PlayKey,            // play / pause, or start / end a voice session
        NextVolumeTarget,
        AlarmStop,          // down; takes the press
        AlarmSnooze,        // down; takes the press
        Approve,            // hold
        Deny,
    };

    static constexpr int FIRST_KEY = 2;
    static constexpr int LAST_KEY = 5;

    void set(Mode m, bool on);
    bool on(Mode m) const;
    Mode top() const;

    // The mode that owns a key now: the top one that takes it.
    Mode owner(int key) const;

    // Key went down: remembers its owner for this press and returns the down
    // action (None if it has none).
    Action down(int key);
    // Click, long press or hold of the current press; None after release or
    // when the owner has nothing for it.
    Action gesture(int key, Gesture g) const;
    void release(int key);

    // The binding of one mode (for the tables in the docs and the tests).
    static Action binding(Mode m, int key, Gesture g);
    static bool takes(Mode m, int key);
    static const char* name(Mode m);
    static const char* name(Action a);

private:
    static constexpr size_t KEY_COUNT = LAST_KEY - FIRST_KEY + 1;
    static bool valid(int key) { return key >= FIRST_KEY && key <= LAST_KEY; }

    bool m_on[3] = {true, false, false};  // by Mode; Normal is always on
    Mode m_press_owner[KEY_COUNT] = {};
    bool m_pressed[KEY_COUNT] = {};
};

} // namespace Input
