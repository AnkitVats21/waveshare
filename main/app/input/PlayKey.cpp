#include "app/input/PlayKey.h"

namespace Input {

PlayKey::Action PlayKey::click(bool session_open, Media media, uint32_t now_ms) {
    if (m_pending) {
        // The second click of a double click (tick() runs first each poll,
        // so a pending click is still inside the window).
        m_pending = false;
        return Action::StartSession;
    }
    if (session_open) return Action::EndSession;
    switch (media) {
    case Media::Playing:
        return Action::TogglePlay;
    case Media::Paused:
        m_pending = true;
        m_click_ms = now_ms;
        return Action::None;
    default:
        return Action::StartSession;
    }
}

PlayKey::Action PlayKey::tick(uint32_t now_ms) {
    if (m_pending && uint32_t(now_ms - m_click_ms) >= DOUBLE_CLICK_MS) {
        m_pending = false;
        return Action::TogglePlay;   // resume
    }
    return Action::None;
}

} // namespace Input
