# main/services/announce

Everything the device says unprompted: due reminders and actions, the
briefing after an alarm, and messages from agents (`/api/announce`, the
Pluto design's M1).

| File | What |
|---|---|
| `Announcer` | The queue and the delivery as plain C++ with no ESP-IDF calls, host-tested (`test_announcer.py`). The device's side (chime, open a session, send the turn) is a `Port` |

How a delivery goes:

1. Everything that may go now is taken as one batch: one chime (none if the
   batch is only actions or the briefing), then a session opens, or the turn
   joins the open one between turns.
2. The first turn lists the items; Gemini says them in its own words (word
   for word when `verbatim`). The batch is **spoken** once Gemini starts
   speaking.
3. No Wi-Fi, a session that can't open, or no speech within 25 s: reminders
   and agent messages are **chimed** (three chimes), actions and the
   briefing **skipped**.

Timing rules:

| Going on | Reminders, actions, briefing, `urgent` | Agent messages (`info`, `done`, `needs_answer`, `failed`) |
|---|---|---|
| Nothing | now | now |
| Music | the chime ducks it, the voice pauses it (as for any session) | the same |
| A session between turns | join it | wait until it has ended |
| A session mid-turn | wait for the turn to end | wait until it has ended |
| Alarm ringing or snoozed | wait; a delivery cut short by an alarm goes back to the queue | the same |

Quiet hours don't exist on the board yet; when they do, they belong here.
