#pragma once

#include <cstdint>

namespace Input {

/**
 * @brief One key's press, click, long press and hold, as a state machine with no I/O.
 *
 * KeyService polls the key and feeds the level here with the time
 * (milliseconds, monotonic), so the timing is host-tested without waiting.
 *
 *   up --press--> Down --held LONG_PRESS_MS--> LongPress --held HOLD_MS--> Hold
 *                   \--release before that---> Click
 *
 * A press gives Down, then either Click (on release) or LongPress (while
 * still held, nothing on release), and Hold if it is held on to HOLD_MS (a
 * deliberate press: approving an agent's question).
 */
class KeyGesture {
public:
    enum class Event : uint8_t { None, Down, LongPress, Click, Hold };

    static constexpr uint32_t LONG_PRESS_MS = 500;
    static constexpr uint32_t HOLD_MS = 1500;

    Event update(bool pressed, uint32_t now_ms);

    bool down() const { return m_down; }

private:
    bool m_down = false;
    bool m_long = false;       // LongPress given for this press
    bool m_hold = false;       // Hold given for this press
    uint32_t m_down_ms = 0;
};

} // namespace Input
