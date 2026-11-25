"""Announcer: the queue and delivery of everything the device says unprompted."""

import pytest
import waveshare_host as wh

CHIME = wh.ANNOUNCE_CHIME_MS
SPEAK = wh.ANNOUNCE_SPEAK_TIMEOUT_MS
GAP = wh.ANNOUNCE_OFFLINE_GAP_MS


@pytest.fixture
def a():
    return wh.Announcer()


def turns(events):
    return [e[len("turn:"):] for e in events if e.startswith("turn:")]


def deliver(a, t=0, session="idle"):
    """Chime, open and send; returns the events and the time after."""
    a.tick(t, session=session)
    a.tick(t + CHIME, session=session)
    return a.events(), t + CHIME


# ── Queue ────────────────────────────────────────────────────────────────────

def test_submit_gives_ids_and_queued(a):
    i = a.submit("agent", "Tests pass", level="done", source="Claude")
    j = a.submit("agent", "Second")
    assert i and j == i + 1
    assert a.status(i) == "queued" and a.live(i)
    assert a.status(9999) is None


def test_first_id_is_seeded():
    assert wh.Announcer(first_id=5000).submit("agent", "x") == 5000


def test_empty_text_is_refused(a):
    assert a.submit("agent", "") == 0


def test_queue_is_bounded(a):
    for n in range(wh.ANNOUNCE_MAX_QUEUED):
        assert a.submit("agent", f"m{n}")
    assert a.submit("agent", "one too many") == 0


def test_long_text_is_cut(a):
    a.submit("agent", "x" * (wh.ANNOUNCE_MAX_TEXT + 100))
    ev, _ = deliver(a)
    assert "x" * wh.ANNOUNCE_MAX_TEXT in turns(ev)[0]
    assert "x" * (wh.ANNOUNCE_MAX_TEXT + 1) not in turns(ev)[0]


def test_cancel_only_while_queued(a):
    i = a.submit("agent", "never mind")
    assert a.cancel(i)
    assert a.status(i) == "cancelled" and not a.live(i)
    assert not a.cancel(i)
    assert a.tick(0) == 0                  # nothing left to deliver
    assert a.events() == [f"settled:{i}:cancelled"]


def test_cannot_cancel_while_delivering(a):
    i = a.submit("agent", "hi")
    a.tick(0)
    assert a.status(i) == "delivering" and not a.cancel(i)


def test_history_is_bounded(a):
    first = a.submit("agent", "first")
    a.cancel(first)
    for n in range(wh.ANNOUNCE_HISTORY):
        a.cancel(a.submit("agent", f"m{n}"))
    assert a.status(first) is None         # pruned, oldest first


# ── Delivery ─────────────────────────────────────────────────────────────────

def test_idle_chimes_opens_sends_then_spoken(a):
    i = a.submit("agent", "Tests pass; the fix is pushed.", level="done", source="Claude")
    assert a.tick(0) == CHIME
    assert a.events() == ["chime"]
    assert a.tick(CHIME - 1) == 1          # still chiming
    a.tick(CHIME, turns=7)
    ev = a.events()
    assert ev[0] == "open:chimes:0"
    assert "[from Claude, done] Tests pass; the fix is pushed." in turns(ev)[0]
    assert a.delivering() and a.scheduled_turn() == 7
    assert a.in_scheduled_turn(CHIME + 10, 7)
    assert not a.in_scheduled_turn(CHIME + 10, 8)      # that turn completed
    a.tick(CHIME + 2000, session="busy")
    assert a.status(i) == "delivering"
    a.tick(CHIME + 3000, session="speaking")
    assert a.status(i) == "spoken" and not a.delivering()
    assert a.events() == [f"settled:{i}:spoken"]


def test_scheduled_turn_ends_after_its_window(a):
    a.submit("reminder", "call the bank", ref=3)
    _, t = deliver(a)
    assert not a.in_scheduled_turn(t + SPEAK + wh.ANNOUNCE_SCHEDULED_TURN_MS, 0)


def test_actions_alone_open_quietly_without_chime(a):
    a.submit("action", "play lofi", ref=4)
    a.tick(0)
    ev = a.events()
    assert ev[0] == "open:quiet:0" and len(turns(ev)) == 1


def test_briefing_followup_is_passed_on(a):
    a.submit("briefing", "brief them", followup_ms=8000)
    a.tick(0)
    assert a.events()[0] == "open:quiet:8000"


def test_everything_due_together_is_one_session(a):
    a.submit("reminder", "call the bank", ref=1)
    a.submit("action", "set volume 20", ref=2)
    a.submit("agent", "Build is green", source="Claude")
    ev, _ = deliver(a)
    assert ev.count("chime") == 1 and len(turns(ev)) == 1
    t = turns(ev)[0]
    assert "1. [reminder] call the bank" in t
    assert "2. [action] set volume 20" in t
    assert "3. [from Claude] Build is green" in t
    assert "Tell the user each reminder" in t and "message from an agent" in t


def test_reminder_only_prompt_is_unchanged(a):
    # The wording reminders were tuned with before the Announcer.
    a.submit("reminder", "call the bank", ref=1)
    ev, _ = deliver(a)
    assert turns(ev)[0] == (
        "[Automatic message from the device, not spoken by the user] An item the user scheduled is due now:"
        "\n1. [reminder] call the bank"
        "\nTell the user each reminder briefly and naturally. Carry out each action with your tools, then "
        "confirm it in a few words; don't call it a reminder. If an action names a routine, read the note "
        "'routines' and follow its steps.")


def test_verbatim_and_levels_in_prompt(a):
    a.submit("agent", "Deploy failed", level="failed", source="Claude", verbatim=True)
    a.submit("agent", "Push?", level="needs_answer", source="Codex")
    t = turns(deliver(a)[0])[0]
    assert "[from Claude, failed, word for word] Deploy failed" in t
    assert "[from Codex, needs an answer] Push?" in t
    assert "Messages for the user from agents" in t
    assert "Tell the user each reminder" not in t


def test_unnamed_agent(a):
    a.submit("agent", "hello")
    assert "[from an agent] hello" in turns(deliver(a)[0])[0]


# ── Timing rules ─────────────────────────────────────────────────────────────

@pytest.mark.parametrize("session", ["speaking", "busy"])
def test_waits_while_session_is_mid_turn(a, session):
    i = a.submit("reminder", "x", ref=1)
    assert a.tick(0, session=session) == 500
    assert a.events() == [] and a.status(i) == "queued"


def test_reminder_joins_open_session_without_opening_one(a):
    a.submit("reminder", "call the bank", ref=1)
    ev, _ = deliver(a, session="between")
    assert ev[0] == "chime"
    assert not any(e.startswith("open:") for e in ev)
    assert len(turns(ev)) == 1


def test_agent_message_waits_for_the_session_to_end(a):
    i = a.submit("agent", "done", level="done", source="Claude")
    a.tick(0, session="between")
    assert a.events() == [] and a.status(i) == "queued"
    ev, _ = deliver(a, t=5000, session="idle")
    assert "open:chimes:0" in ev


def test_urgent_agent_message_joins_open_session(a):
    a.submit("agent", "Prod is down", level="urgent", source="Claude")
    ev, _ = deliver(a, session="between")
    assert len(turns(ev)) == 1 and not any(e.startswith("open:") for e in ev)


def test_open_session_takes_only_what_may_join(a):
    r = a.submit("reminder", "call the bank", ref=1)
    g = a.submit("agent", "done", source="Claude")
    ev, t = deliver(a, session="between")
    assert "[from Claude]" not in turns(ev)[0]
    a.tick(t + 100, session="speaking")
    assert a.status(r) == "spoken" and a.status(g) == "queued"


def test_session_started_during_chime_puts_batch_back(a):
    i = a.submit("agent", "done", source="Claude")
    a.tick(0)
    a.events()
    a.tick(CHIME, session="busy")          # the user said the wake word
    assert a.status(i) == "queued" and a.events() == []
    ev, _ = deliver(a, t=10_000)
    assert ev[0] == "chime" and len(turns(ev)) == 1


def test_waits_while_alarm_rings(a):
    i = a.submit("agent", "done")
    a.tick(0, alarm=True)
    assert a.events() == [] and a.status(i) == "queued"


def test_alarm_during_delivery_requeues(a):
    i = a.submit("reminder", "call the bank", ref=1)
    _, t = deliver(a)
    a.tick(t + 100, alarm=True)
    assert a.status(i) == "queued" and not a.delivering()
    a.events()
    ev, _ = deliver(a, t=t + 60_000)
    assert len(turns(ev)) == 1


# ── Offline ──────────────────────────────────────────────────────────────────

def test_no_wifi_chimes_three_times(a):
    i = a.submit("agent", "done")
    a.tick(0, online=False)
    a.tick(CHIME, online=False)
    assert a.status(i) == "chimed"
    assert a.events() == ["chime", f"settled:{i}:chimed"]
    a.tick(CHIME + GAP - 1)
    assert a.events() == []
    a.tick(CHIME + GAP)
    a.tick(CHIME + 2 * GAP)
    a.tick(CHIME + 3 * GAP)
    assert a.events() == ["chime", "chime"]     # three in all
    assert a.tick(CHIME + 4 * GAP) == 0


def test_session_refused_is_offline(a):
    a.set_open_ok(False)
    i = a.submit("reminder", "x", ref=1)
    deliver(a)
    assert a.status(i) == "chimed"


def test_no_speech_in_time_is_offline(a):
    i = a.submit("reminder", "x", ref=1)
    _, t = deliver(a)
    a.tick(t + SPEAK - 1, session="busy")
    assert a.status(i) == "delivering"
    a.tick(t + SPEAK, session="busy")
    assert a.status(i) == "chimed"


def test_offline_actions_are_skipped_silently(a):
    i = a.submit("action", "play lofi", ref=1)
    b = a.submit("briefing", "brief")
    a.tick(0, online=False)
    assert a.status(i) == "skipped" and a.status(b) == "skipped"
    assert "chime" not in a.events()
    assert a.tick(GAP * 5) == 0


def test_offline_mixed_batch(a):
    r = a.submit("reminder", "x", ref=1)
    s = a.submit("action", "y", ref=2)
    a.tick(0, online=False)
    a.tick(CHIME, online=False)
    assert a.status(r) == "chimed" and a.status(s) == "skipped"


def test_next_item_waits_for_offline_chimes(a):
    a.submit("agent", "first")
    a.tick(0, online=False)
    a.tick(CHIME, online=False)
    j = a.submit("agent", "second")
    a.tick(CHIME + 1)
    assert a.status(j) == "queued"          # the offline chimes go first
    for k in range(1, 3):
        a.tick(CHIME + k * GAP)
    a.tick(CHIME + 2 * GAP + 1)
    assert a.status(j) == "delivering"
