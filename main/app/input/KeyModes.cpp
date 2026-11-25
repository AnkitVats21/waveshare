#include "app/input/KeyModes.h"

namespace Input {

namespace {

using Mode = KeyModes::Mode;
using Gesture = KeyModes::Gesture;
using Action = KeyModes::Action;

struct Row {
    int key;
    Action down, click, longPress, hold;
};

//                       down                    click                             long press                      hold
constexpr Row NORMAL[] = {
    {2, Action::StopRecording, Action::StartProcessedRecording, Action::StartStereoRecording, Action::None},
    {3, Action::None,          Action::VolumeUp,                Action::NextTrack,            Action::None},
    {4, Action::None,          Action::PlayKey,                 Action::NextVolumeTarget,     Action::None},
    {5, Action::None,          Action::VolumeDown,              Action::PreviousTrack,        Action::None},
};
// Key 2 denies, holding key 4 approves; recording and play are off while
// asking. Keys 3 and 5 fall through: the volume stays usable.
constexpr Row APPROVAL[] = {
    {2, Action::None, Action::Deny, Action::None, Action::None},
    {4, Action::None, Action::None, Action::None, Action::Approve},
};
// Today's alarm keys: key 2 stops it, any other snoozes it, on the press.
constexpr Row ALARM[] = {
    {2, Action::AlarmStop,   Action::None, Action::None, Action::None},
    {3, Action::AlarmSnooze, Action::None, Action::None, Action::None},
    {4, Action::AlarmSnooze, Action::None, Action::None, Action::None},
    {5, Action::AlarmSnooze, Action::None, Action::None, Action::None},
};

template <size_t N>
const Row* find(const Row (&table)[N], int key) {
    for (const Row& r : table) {
        if (r.key == key) return &r;
    }
    return nullptr;
}

const Row* rowOf(Mode m, int key) {
    switch (m) {
    case Mode::Normal: return find(NORMAL, key);
    case Mode::Approval: return find(APPROVAL, key);
    case Mode::Alarm: return find(ALARM, key);
    }
    return nullptr;
}

constexpr Mode TOP_FIRST[] = {Mode::Alarm, Mode::Approval, Mode::Normal};

} // namespace

void KeyModes::set(Mode m, bool on) {
    if (m == Mode::Normal) return;  // always on: the bottom of the stack
    m_on[(int)m] = on;
}

bool KeyModes::on(Mode m) const { return m_on[(int)m]; }

KeyModes::Mode KeyModes::top() const {
    for (Mode m : TOP_FIRST) {
        if (on(m)) return m;
    }
    return Mode::Normal;
}

bool KeyModes::takes(Mode m, int key) { return rowOf(m, key) != nullptr; }

KeyModes::Mode KeyModes::owner(int key) const {
    for (Mode m : TOP_FIRST) {
        if (on(m) && takes(m, key)) return m;
    }
    return Mode::Normal;
}

KeyModes::Action KeyModes::binding(Mode m, int key, Gesture g) {
    const Row* r = rowOf(m, key);
    if (!r) return Action::None;
    switch (g) {
    case Gesture::Down: return r->down;
    case Gesture::Click: return r->click;
    case Gesture::LongPress: return r->longPress;
    case Gesture::Hold: return r->hold;
    }
    return Action::None;
}

KeyModes::Action KeyModes::down(int key) {
    if (!valid(key)) return Action::None;
    const size_t i = key - FIRST_KEY;
    m_pressed[i] = true;
    m_press_owner[i] = owner(key);
    return binding(m_press_owner[i], key, Gesture::Down);
}

KeyModes::Action KeyModes::gesture(int key, Gesture g) const {
    if (!valid(key) || g == Gesture::Down) return Action::None;
    const size_t i = key - FIRST_KEY;
    if (!m_pressed[i]) return Action::None;
    return binding(m_press_owner[i], key, g);
}

void KeyModes::release(int key) {
    if (valid(key)) m_pressed[key - FIRST_KEY] = false;
}

const char* KeyModes::name(Mode m) {
    switch (m) {
    case Mode::Normal: return "normal";
    case Mode::Approval: return "approval";
    case Mode::Alarm: return "alarm";
    }
    return "?";
}

const char* KeyModes::name(Action a) {
    switch (a) {
    case Action::None: return "";
    case Action::StopRecording: return "stop_recording";
    case Action::StartProcessedRecording: return "record";
    case Action::StartStereoRecording: return "record_stereo";
    case Action::VolumeUp: return "volume_up";
    case Action::VolumeDown: return "volume_down";
    case Action::NextTrack: return "next_track";
    case Action::PreviousTrack: return "previous_track";
    case Action::PlayKey: return "play_key";
    case Action::NextVolumeTarget: return "next_volume_target";
    case Action::AlarmStop: return "alarm_stop";
    case Action::AlarmSnooze: return "alarm_snooze";
    case Action::Approve: return "approve";
    case Action::Deny: return "deny";
    }
    return "?";
}

} // namespace Input
