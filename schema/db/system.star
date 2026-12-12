// /sdcard/db/system.ndb: device state, settings, alert chimes and alarms. See
// docs/nexus-db-design.md. Tags are never reused; retire a removed field's
// tag with a comment.
database system path="/sdcard/db/system.ndb" flush=every_commit sysdb_include="core_sysdb/SystemState.generated.h" {

    // One document, key "state": the SystemState fields that survive a
    // reboot. sysdb= names the live field; the generated fromSysdb/toSysdb
    // copy them. Defaults must match sysdb.star, since a field missing from
    // the file is applied with its default.
    collection state id=1 key=string cache doc=SavedState {
        field speaker_volume:  i32 = 80    tag=1  sysdb=audio.speaker_volume
        field mic_gain_db:     f32 = 60    tag=2  sysdb=audio.mic_gain_db
        field led_color:       rgb         tag=3  sysdb=led.color
        field led_mode:        u8          tag=4  sysdb=led.mode       // LedMode
        field autoplay:        bool = true tag=5  sysdb=media.autoplay_enabled
        field cache_downloads: bool        tag=6  sysdb=media.cache_downloads
        field treble_db:       i32         tag=7  sysdb=audio.treble_db
        field bass_db:         i32         tag=8  sysdb=audio.bass_db
    }

    // One document, key "settings". Empty strings mean "use the default":
    // UTC, and the model and voice compiled into the firmware.
    collection settings id=2 key=string cache doc=Settings {
        field timezone:             string = "UTC" tag=1   // POSIX TZ, e.g. "IST-5:30"
        field gemini_model:         string         tag=2
        field gemini_voice:         string         tag=3
        field gemini_system_prompt: string         tag=4
        field transcripts:          bool = true    tag=5   // ask Gemini for transcriptions
        field transcript_log:       bool = true    tag=6   // print each turn to the log
        field manual_silence_s:     u8 = 10        tag=7   // silence timeout of a session started from the API
        field resume_min:           u8 = 60        tag=8   // continue the last conversation if it ended < this many minutes ago; 0 = never
        field keepalive_s:          u8 = 60        tag=9   // keep the connection open this long after a session (mic off); 0 = close at once
        field echo_measure:         bool           tag=10  // log the echo-cancelled mic during replies (barge-in study)
        field barge_in:             bool           tag=11  // stream the mic during replies so speaking interrupts them
        // Gemini's own voice detection (realtimeInputConfig). Sensitivity:
        // 0 = Gemini's default, 1 = low, 2 = high; ms: 0 = Gemini's default.
        field vad_start:            u8 = 1         tag=13  // low: echo and noise start a turn less often
        field vad_end:              u8             tag=14
        field vad_prefix_ms:        u16            tag=15  // speech needed before a start counts
        field vad_silence_ms:       u16            tag=16  // silence that ends the user's turn
        field weather_location:     string         tag=17  // home city for get_weather, e.g. "Pune"
        field web_search:           bool = false   tag=12  // give Gemini Google Search (some 2.5 Live models only; off: the MCP web_search tool, which shows progress)
        field mcp_url:              string         tag=18  // MCP server endpoint (e.g. "http://192.168.1.10:8788/mcp")
        field mcp_max_tools:        u8 = 32        tag=19  // maximum tools to import from MCP server
        // Pluto standalone: a coding agent's nexus-pet MCP (tell_agent,
        // agent_status), e.g. "http://laptop.local:8790/mcp"; its token is the
        // agent token. With the hub, the hub declares these tools instead.
        field agent_mcp_url:        string         tag=29
        field briefing_music:       string         tag=20  // file in /sdcard/media/alarm played under the briefing; "" = none
        field briefing_duck:        u8 = 20        tag=21  // music level (%) while the briefing speaks, 10-50
        field hub_url:              string         tag=22  // hub link (HubLink) "ws://host:port/hub/board"; "" = find the hub by mDNS (_nexus-hub._tcp)
        field voice_backend:        u8             tag=23  // 0 direct (Gemini from the board), 1 hub, 2 auto (the hub when its link is up, else direct)
        field music_control:        u8             tag=24  // 0 auto (the hub runs the music when its link is up and it offers music), 1 local (this board's own queue)
        field uplink_codec:         u8             tag=25  // 0 auto (Opus if hub allows, else PCM), 1 pcm, 2 opus
        field uplink_opus_kbps:     u8 = 24        tag=26  // 12-64 kbps (default 24)
        field uplink_opus_complexity: u8 = 3       tag=27  // 0-10 (default 3)
        // The assistant profile in use (a profiles id); 0 = none yet (made at
        // boot from gemini_voice and gemini_system_prompt, which then mirror
        // the active profile so older firmware keeps the persona).
        field active_profile:       u16            tag=28
        // The relay role (RelayLink): lend a datacenter hub this board's
        // connection for YouTube, e.g. "wss://hub.wiztex.in/hub/relay"; its
        // token is relay_token (NVS). "" = off.
        field relay_url:            string         tag=30
        // The wake-word feed's 32 -> 16 kHz step: true = the half-band
        // anti-alias filter, false = every other sample (the old way, kept
        // to A/B the AEC).
        field feed_antialias:       bool = true    tag=31
        // The AFE's echo canceller; 0 = ESP-SR's default. aec_mode: 1 SR low
        // cost, 2 SR high perf, 3 full duplex low cost, 4 full duplex high
        // perf (no VoIP modes: they overflowed the feed task's stack; after
        // a crash the board resets these to 0). aec_filter_len: filter
        // blocks (ESP-SR advises 4). aec_nlp: suppression after the filter,
        // 1 normal, 2 aggressive, 3 very aggressive.
        field aec_mode:             u8             tag=32
        field aec_filter_len:       u8             tag=33
        field aec_nlp:              u8             tag=34
    }

    // One document per assistant profile (persona), keyed by its id as a
    // decimal string. Empty voice and model mean the global ones. Memory,
    // skills and the other settings are shared by every profile.
    collection profiles id=6 key=string cache doc=ProfileDoc {
        field name:         string      tag=1    // unique, case-insensitively; spoken in voice switching
        field voice:        string      tag=2    // a prebuilt voice name; "" = the firmware default
        field instructions: string      tag=3    // the system prompt
        field model:        string      tag=4    // "" = settings.gemini_model
    }

    // One document per alert chime, keyed by its name ("wake_confirm",
    // "ready_to_speak", "session_end", "error", "offline"). No document means
    // the default: the file <name>.ogg in /sdcard/media/alert/ if present,
    // else the built-in tone.
    collection alerts id=3 key=string cache doc=AlertConfig {
        field enabled: bool = true tag=1
        field source:  string      tag=2   // "" default, "builtin", or a file name in /sdcard/media/alert/
        field gain_db: f32         tag=3   // -24..+6
    }

    // One document per alarm, keyed by its id as a decimal string ("1", "2", ...).
    // When: `at` (epoch seconds) for a one-shot alarm or timer, else hour:minute
    // on the `days` in local time (bit0 Mon .. bit6 Sun; 0 = next occurrence
    // only). A one-shot alarm is disabled after it fires; a timer is deleted.
    collection alarms id=4 key=string cache doc=AlarmDoc {
        field hour:         u8          tag=1
        field minute:       u8          tag=2
        field days:         u8          tag=3
        field at:           u32         tag=4    // epoch s; 0 = use hour/minute
        field label:        string      tag=5
        field enabled:      bool = true tag=6
        field tone:         string      tag=7    // CatalogDB song id; "" = built-in tone
        field snooze_min:   u8 = 9      tag=8
        field volume:       u8          tag=9    // 0 = the alarm floor (AlarmService::MIN_VOLUME)
        field last_fired:   u32         tag=10   // epoch s of the last fire
        field snooze_until: u32         tag=11   // epoch s; 0 = not snoozed
        field kind:         u8          tag=12   // 0 alarm, 1 timer, 2 briefing alarm (docs/alarm-design.md)
        field created:      u32         tag=13   // epoch s
        field briefing:     bool        tag=14   // old: a briefing after the alarm; converted to kind 2 at startup
        field briefing_start: u8        tag=15   // briefing alarm: 0 after the user stops it, 1 automatic
    }

    // One document per scheduled item (a reminder to say, or an action to
    // carry out), keyed like alarms. Same "when" fields.
    collection reminders id=5 key=string cache doc=ReminderDoc {
        field hour:       u8          tag=1
        field minute:     u8          tag=2
        field days:       u8          tag=3
        field at:         u32         tag=4
        field text:       string      tag=5
        field enabled:    bool = true tag=6
        field last_fired: u32         tag=7
        field pending:    bool        tag=8    // fired but not spoken; waits for acknowledgement
        field created:    u32         tag=9
        field action:     bool        tag=10   // text is an instruction to carry out; no chime, never pending
    }
}
