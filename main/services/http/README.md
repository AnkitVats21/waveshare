# main/services/http

The device's web server: the REST API, the `/api/ws` control channel, the
dashboard bundle, the built-in recovery page and the setup portal. The
server itself (`Http::Server`, JSON helpers, the bundle from flash) is the
`http_server` component; this folder holds the app's routes.

| File | What |
|---|---|
| `HttpService` | Starts the server (112 URI handler slots, 97 used), registers the route groups |
| `ControlChannel` | `/api/ws`: one client at a time (a new one takes over); full state on connect, then on every relevant sysdb change (coalesced) and periodically; commands as `{"cmd": ...}`; opt-in transcript stream. Advertises `nexus.local` over mDNS. Also feeds the hub link (`HubLink`, `main/services/hub/`): the same pushes and transcript, and the hub's browsers' commands |
| `OrbitChannel` | `/api/orbit/ws`: satellites (nexus-orbit on a PC or Pi, up to 3) that can play the music instead of the board. The board keeps the queue and sends the active satellite `orbit_play` (video id + start position) / `orbit_pause` / `orbit_resume` / `orbit_seek` / `orbit_stop`; the satellite resolves the track itself and sends `orbit_report` every second (position, state) and `orbit_event` (`track_ended`, `error`). One silent for 5 s is dropped and the song continues on the board |
| `routes/*Routes.cpp` | One file per area, registered from `Routes.h` |
| `FlashUpload` | OTA and bundle writes on an internal-RAM stack (the httpd task's stack is in PSRAM, and flash writes freeze the cache) |
| `SystemInfo`, `StateNames.h` | Facts and names shared by the REST routes and the WebSocket push |
| `web/` | Built-in pages compiled into the firmware: recovery dashboard, captive portal |

Every reply carries CORS headers (the dashboard may be served from a PC
during development). Errors are `{"status":"error","message":...}` with a
matching HTTP status.

## Routes

| Area | Routes |
|---|---|
| Music | `POST /api/music/play` (`stream_url`, `id`, `title`, `artist`, `duration`), `POST /api/music/play_local` (`id`), `POST /api/music/control` (`action`: pause, resume, toggle, stop, next, prev, seek, repeat, autoplay, caching, shuffle, clear_queue; `value`), `GET /api/music/status`, `POST /api/music/library/scan` (checks the library against the card), `DELETE /api/music/library?id=` (deletes the saved file; the entry stays); the library is `GET /api/db/music`. Status has `output` (`local` or `satellite`; state `SATELLITE` while a satellite plays) |
| Orbit | `GET /api/orbit` (`active_target`, connected satellites), `POST /api/orbit/target` (`{"target": "local" \| satellite id or name}`: moves the current song there, at its position); on `/api/ws` the same as `{"cmd":"orbit_set_target","target":...}`, and the state push carries `orbit` |
| Recordings | `POST /api/recordings/play` (`id`), `POST /api/recordings/rename` (`id`, `name`), `DELETE /api/recordings?id=`; the list is `GET /api/db/recordings`; recording itself: `POST /api/audio/record/start?mode=stereo\|processed`, `POST /api/audio/record/stop` |
| Assistant | `POST /api/assistant/wake` (optional body `{"text": ...}`: sent as the person's turn), `/start`, `/stop`, `/handoff` (test: move the session to a new connection, as after a goAway), `GET /api/assistant/status` (with the active profile's name), `GET /api/assistant/transcript`, `GET/POST/DELETE /api/assistant/profiles` and `POST /api/assistant/profiles/activate` (assistant profiles; see `AssistantRoutes.cpp`) |
| Audio | `POST /api/audio/volume`, `/tone` (`{"bass", "treble"}`, -12..+6 dB), `/mic_gain`, `/mic_mute`, `/alert` |
| Alerts (chimes) | `GET /api/alerts`; `POST /api/alerts/<name>` (enabled, gain, source), `/<name>/upload`, `/<name>/play`, `/<name>/reset` |
| Announce | `POST /api/announce` (`text`, `source`, `level`: info, done, needs_answer, failed, urgent; `verbatim`) → 202 `{id}`; `GET /api/announce/<id>` (status: queued, delivering, spoken, chimed, skipped, cancelled; answers at once, poll it); `DELETE /api/announce/<id>` (while queued). See `services/announce/README.md` |
| Alarms | `GET/POST/DELETE /api/alarms`, `POST /api/alarms/*`, `GET /api/alarms/status`; `GET/POST/DELETE /api/reminders`, `POST /api/reminders/*` |
| Files | `GET /api/files?path=` (list), `GET /api/files/download?path=` (Range requests: 206 / 416), `POST /api/files/upload?path=` (raw body), `POST /api/files/mkdir`, `POST /api/files/rename`, `DELETE /api/files?path=`. Paths go through `sd_storage::PathPolicy`; the credential files are refused |
| Databases | `GET /api/db/<name>` (`system`, `recordings`, `music`): the raw `.ndb` file |
| Config | `GET/POST /api/config/gemini` (model, voice, prompt, transcript and session options, web_search, weather_location, vad_*; the key is write-only), `GET /api/config/gemini/models` (voice models this key can use, from Google, with whether search works on each), `GET/POST /api/config/settings` (timezone, …) |
| MCP | `GET /api/mcp` (status, tools list, last error), `POST /api/mcp` (`url`, `token`, `max_tools`), `POST /api/mcp/refresh` (trigger background tools refresh); `GET`/`POST /api/mcp/agent`, `POST /api/mcp/agent/refresh`: the same for a coding agent's nexus-pet MCP (Pluto standalone; `url`, `token`) |
| Hub | `GET /api/hub` (`backend`: the voice backend for the next session, `direct`/`hub`/`auto`; `music`: `auto` (the hub runs the music when up) or `local`, `music_active`; `uplink_codec`: `auto`/`pcm`/`opus`, `uplink_opus_kbps`: 12-64, `uplink_opus_complexity`: 0-10; link status: `up`, `url`, `from_mdns`, `hub_version`, `last_error`, `has_token`; `compiled: false` without `CONFIG_WAVESHARE_VOICE_HUB`), `POST /api/hub` (`url`: `ws://...` or `wss://...`, "" = mDNS; `token`: write-only, kept in NVS; `backend`; `music`, which reconnects the link; `uplink_codec`, which reconnects the link; `uplink_opus_kbps`; `uplink_opus_complexity`) |
| Time | `GET/POST /api/time`, `POST /api/time/sync` |
| Wi-Fi | `GET /api/wifi/status`, `GET /api/wifi/scan`, `POST /api/wifi/configure` |
| System | `GET /api/system/metrics`, `/init`, `/delta` (for the built-in page), `GET /api/system/tasks` (each task's stack: size, least free, internal or PSRAM), `GET /api/system/flash` (partitions: size and what is in use, e.g. firmware length and version), `GET /api/storage/info`, `GET /api/logs?since=<seq>` (~80 lines), `POST /api/led/set`, `POST /api/system/reboot`, `GET/POST /api/system/usb-mode` (`{"mode":"serial"|"ethernet"}`: the USB port as serial with Wi-Fi, or as a USB network adapter with Wi-Fi off; saving reboots; only built with `CONFIG_WAVESHARE_USB_NET`, off by default), `GET /api/system/nettest?url=&max=[&quiet=1]` (download speed from the board), `POST /api/system/nettest[?quiet=1]` (upload speed to the board; both report receive pauses and lwIP drops), `GET/POST /api/system/wifi-mode` (`{"mode":"bg"|"bgn"}`: "bg" (default) connects without 802.11n, for APs that drop to 1 Mbps on ISP-marked traffic; saving reboots) |
| OTA | `POST /api/ota` (firmware image as the body), `GET /api/ota/status`; `GET/POST /api/ota/frontend` (dashboard bundle), `POST /api/ota/frontend/rollback` |
| Pages | `GET /recovery` (built-in dashboard), `GET /setup` (captive portal), `GET /*` (the dashboard bundle; the portal while the setup access point is up) |
| Control | `/api/ws` (WebSocket), `/api/orbit/ws` (satellites) |

The dashboard bundle lives in two flash slots (`www_0`, `www_1`); an
upload goes to the inactive slot and switches over, so a bad bundle can be
rolled back, and `/recovery` works even with no bundle.
