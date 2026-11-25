# main/app

App logic on top of the components: what the keys do, how audio services
start and stop, the LED, and the recorder.

## AppController

Receives Gemini's decoded tool calls and sends the reply back:
`gemini_live`'s `DeviceCommandHandler` (volume, LED, notes, memory, and
alarm tools through `IDeviceCommandDelegate::handleAlarmTool`, which
`AppController` implements with `services/alarm/AlarmTools`) is tried
first, then `MediaCommandHandler` (music). After a music command the
session ends as soon as Gemini finishes speaking, rather than waiting for
the follow-up window.

## audio/

- **`AudioService`** — a `ReactorTask` watching audio settings (volume, mic
  gain, sample rate) and the pipeline mode; owns the wake-word engine and
  the speaker playback task. It is also the `IWakeWordListener` that starts
  an assistant session.
- **`recording/`** — the recorder:
  - `AudioRecorder`: records to `/sdcard/recordings` as Ogg Opus. Modes:
    **stereo** (both mics before processing, 24 kHz 48 kbps, or 16 kHz 32 kbps
    if music is playing when it starts, to save CPU) and **processed** (the
    AFE's mono output, what the wake word hears, 16 kHz 24 kbps). Wake word
    is suppressed while recording; playback continues. Stops by itself
    after 10 minutes. Files are named `rec_YYYYMMDD_HHMMSS_<mode><rate>k.opus`
    (or `rec_NNN_<mode>.opus` before the clock is set). On stop it adds the
    file to `recordings.ndb`.
  - `OggOpusEncoder` (behind `IRecordingEncoder`): 1 s Ogg pages (50
    packets of 20 ms), header pages alone, fsync every 10 pages.
  - `PolyphaseResampler`: 32 kHz mic feed to the encode rate.
  - `RecordingProbe`: length, rate and channels of an existing file (Ogg:
    OpusHead plus the last page's granule; WAV: fmt and data chunks). Used
    by the boot check of `recordings.ndb`. Host-tested.

## input/ — keys

`KeyService` polls keys 2-5 every 20 ms. `KeyGesture` (host-tested) turns
each key's level into a press, a click (released before 500 ms), a long
press (at 500 ms, while still held) and a hold (at 1.5 s). What each one
does comes from `KeyModes` (host-tested): the Normal mode's table is

| Key | Press | Long press |
|---|---|---|
| 2 | start a processed recording, or stop the active one | start a stereo recording |
| 3 | volume up | next track |
| 4 | play / pause, or start / end a voice session (below) | pick what the volume keys control |
| 5 | volume down | previous track |

**Play key.** A click of key 4 decides by what is going on (`PlayKey`,
host-tested):

| Now | Click | Double click (within 400 ms) |
|---|---|---|
| a voice session is open | ends it at once (paused music resumes) | |
| music playing | pauses | |
| music paused | resumes, after the 400 ms window | starts a voice session; the music stays paused |
| nothing playing | starts a voice session, as the wake word does | |

**Volume target.** A long press of key 4 moves the volume keys to the
next hub speaker (an Orbit speaker, while the hub runs the music) and back
to the board: board → each speaker → board. The ring shows the level for a
moment, white for the board and blue for a speaker, on each switch and each
step (`LedService::showLevel`). A speaker's step goes to the hub as
`music_action` `volume` with a `delta`; if the speaker has left the hub, the
keys go back to the board. Moving the music between speakers stays a voice
command.

Volume and play/pause act on release; key 2's stop acts on the press and
takes it (no recording starts on that release). Key 1 is the chip's reset
line and can't be read.

**Key modes.** Modes stack, top first: **Alarm** (on while an alarm rings
or is snoozed), **Approval** (an agent's question waiting for a key, Pluto
M4; nothing turns it on yet), **Normal**. The top mode that takes a key owns
it; keys it doesn't take fall through. A press stays with the mode that
owned its key when it went down, until release.

| Key | Alarm | Approval | Normal |
|---|---|---|---|
| 2 | press: stop the alarm | click: deny | as above |
| 3 | press: snooze | falls through (volume) | as above |
| 4 | press: snooze | hold 1.5 s: approve (click and long press off) | as above |
| 5 | press: snooze | falls through (volume) | as above |

## led/

`LedService` animates the LED ring from sysdb (`led.mode`, colour, speed)
and the assistant/player state.
