#pragma once

#include <cstdint>

namespace Input {

/**
 * @brief What a click of the play key (key 4) does: music or a voice session.
 *
 *   session open          click: end the session
 *   music playing         click: pause
 *   music paused          click: resume (after DOUBLE_CLICK_MS);
 *                         double click: start a session, the music stays paused
 *   nothing playing       click: start a session (like the wake word)
 *
 * A paused click waits DOUBLE_CLICK_MS for a second one, so KeyService calls
 * tick() every poll. Pure logic with the time passed in (host-tested:
 * host_tests/tests/test_play_key.py).
 */
class PlayKey {
public:
    enum class Media : uint8_t { None, Playing, Paused };
    enum class Action : uint8_t { None, TogglePlay, StartSession, EndSession };

    static constexpr uint32_t DOUBLE_CLICK_MS = 400;

    Action click(bool session_open, Media media, uint32_t now_ms);
    // The paused click's resume, once no second click came.
    Action tick(uint32_t now_ms);

    bool pending() const { return m_pending; }

private:
    bool m_pending = false;     // a click while paused, waiting for a second
    uint32_t m_click_ms = 0;
};

} // namespace Input
