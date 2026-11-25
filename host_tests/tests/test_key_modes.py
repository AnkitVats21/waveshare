"""KeyModes: the key mode stack (design "Pluto" 6.5) — fall-through, stacking,
and a press staying with the mode that owned its key when it went down."""

import pytest
import waveshare_host as wh


@pytest.fixture
def k():
    return wh.KeyModes()


def test_normal_mode_is_todays_table(k):
    assert k.top() == "normal"
    assert k.down(2) == "stop_recording"
    assert k.gesture(2, "click") == "record"
    assert k.gesture(2, "long") == "record_stereo"
    k.release(2)
    for key, click, long in [(3, "volume_up", "next_track"), (4, "play_key", "next_volume_target"),
                             (5, "volume_down", "previous_track")]:
        assert k.down(key) == ""
        assert k.gesture(key, "click") == click
        assert k.gesture(key, "long") == long
        assert k.gesture(key, "hold") == ""
        k.release(key)


def test_normal_cannot_be_turned_off(k):
    k.set("normal", False)
    assert k.on("normal") and k.top() == "normal"


def test_alarm_takes_every_key_on_the_press(k):
    k.set("alarm", True)
    assert k.top() == "alarm"
    assert k.down(2) == "alarm_stop"
    assert k.gesture(2, "click") == ""     # the press is the alarm's: no recording
    k.release(2)
    for key in (3, 4, 5):
        assert k.owner(key) == "alarm"
        assert k.down(key) == "alarm_snooze"
        assert k.gesture(key, "click") == "" and k.gesture(key, "long") == ""
        k.release(key)


def test_approval_takes_keys_2_and_4_and_the_others_fall_through(k):
    k.set("approval", True)
    assert k.top() == "approval"
    assert k.owner(2) == "approval" and k.owner(4) == "approval"
    assert k.owner(3) == "normal" and k.owner(5) == "normal"
    assert k.down(2) == ""                  # no stop_recording while asking
    assert k.gesture(2, "click") == "deny"
    k.release(2)
    assert k.down(4) == ""
    assert k.gesture(4, "click") == ""      # play / pause off while asking
    assert k.gesture(4, "long") == ""       # no volume target switch either
    assert k.gesture(4, "hold") == "approve"
    k.release(4)
    k.down(3)
    assert k.gesture(3, "click") == "volume_up"   # the volume stays usable
    k.release(3)


def test_alarm_over_a_pending_question(k):
    k.set("approval", True)
    k.set("alarm", True)
    assert k.top() == "alarm"
    assert k.down(4) == "alarm_snooze"
    assert k.gesture(4, "hold") == ""       # holding to snooze approves nothing
    k.release(4)
    k.set("alarm", False)                   # the alarm is done: the question is back on top
    assert k.top() == "approval"
    k.down(4)
    assert k.gesture(4, "hold") == "approve"
    k.release(4)


def test_a_press_stays_with_the_mode_it_started_in(k):
    # Pressed before the question was asked: a press before it doesn't count.
    k.down(4)
    k.set("approval", True)
    assert k.gesture(4, "hold") == ""
    assert k.gesture(4, "click") == "play_key"
    k.release(4)
    # Pressed while asking, then the question is answered elsewhere mid-press.
    k.down(4)
    k.set("approval", False)
    assert k.gesture(4, "hold") == "approve"   # the caller checks the question is still open
    k.release(4)
    assert k.gesture(4, "click") == ""         # released: nothing more


def test_unknown_keys_do_nothing(k):
    assert k.down(1) == "" and k.down(6) == ""
    assert k.gesture(1, "click") == ""
