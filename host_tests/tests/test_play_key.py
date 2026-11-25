"""Input::PlayKey: what a click of the play key (key 4) does.

Music playing: pause. Paused: resume after the double-click window, or a
voice session on a double click. Nothing playing: a session. A session
open: end it."""
from waveshare_host import PlayKey, DOUBLE_CLICK_MS


def test_session_open_click_ends_it():
    k = PlayKey()
    assert k.click(True, "none", 0) == "end"
    # Music paused under the session: still ends the session (it resumes then).
    assert k.click(True, "paused", 1000) == "end"
    assert not k.pending()


def test_playing_click_pauses_at_once():
    assert PlayKey().click(False, "playing", 0) == "toggle"


def test_nothing_playing_click_starts_a_session():
    assert PlayKey().click(False, "none", 0) == "start"


def test_paused_single_click_resumes_after_the_window():
    k = PlayKey()
    assert k.click(False, "paused", 1000) == ""
    assert k.pending()
    assert k.tick(1000 + DOUBLE_CLICK_MS - 1) == ""
    assert k.tick(1000 + DOUBLE_CLICK_MS) == "toggle"
    assert not k.pending()
    assert k.tick(1000 + 2 * DOUBLE_CLICK_MS) == ""   # once


def test_paused_double_click_starts_a_session_and_keeps_paused():
    k = PlayKey()
    assert k.click(False, "paused", 1000) == ""
    assert k.tick(1000 + 200) == ""
    assert k.click(False, "paused", 1000 + 250) == "start"
    assert not k.pending()
    # No resume follows the double click.
    assert k.tick(1000 + 2 * DOUBLE_CLICK_MS) == ""


def test_window_survives_the_clock_wrapping():
    k = PlayKey()
    start = 2**32 - 100
    assert k.click(False, "paused", start) == ""
    assert k.tick((start + DOUBLE_CLICK_MS - 1) % 2**32) == ""
    assert k.tick((start + DOUBLE_CLICK_MS) % 2**32) == "toggle"
