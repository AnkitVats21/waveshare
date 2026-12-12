#include "audio_core/WakeWordEngine.h"
#include "app/AppController.h"
#include "media_player/MusicTools.h"
#include "services/tools/DeviceTools.h"
#include "services/alarm/AlarmTools.h"
#include "services/weather/Weather.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "app/audio/AudioService.h"
#include "audio_core/AudioOrchestrator.h"
#include "audio_core/AlertPlayer.h"
#include "app/led/LedService.h"
#include "voice_session/AssistantService.h"
#include "voice_session/VoiceSession.h"
#include "app/input/KeyService.h"
#include "app/audio/recording/AudioRecorder.h"
#include "gemini_live/GeminiProtocol.h"
#include "gemini_live/VoiceUplinkPump.h"
#include "media_player/NexusPlayer.h"
#include "media_player/MusicPlaybackService.h"
#include "core_sysdb/AppLogger.h"
#include "core_sysdb/LogRouter.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "hal/Board.h"
#include "credentials/Credentials.h"
#include "nexus_db/StressTest.h"
#include "services/storage/RecordingsDatabase.h"
#include "services/storage/SystemDatabase.h"
#include "services/profiles/Profiles.h"
#include "services/alarm/AlarmService.h"
#include "services/time/TimeSyncHelper.h"
#include "services/storage/SysDbSyncReactor.h"
#include "services/alerts/AlertLibrary.h"
#include "hal/input/ExpanderKeyInput.h"
#include "services/network/WifiService.h"
#if CONFIG_WAVESHARE_USB_NET
#include "services/network/UsbNet.h"
#endif
#include "services/http/HttpService.h"
#include "services/http/ControlChannel.h"
#if CONFIG_WAVESHARE_VOICE_HUB
#include "hub_link/HubAgent.h"
#include "hub_link/HubLink.h"
#include "hub_link/HubMusic.h"
#include "hub_link/RelayLink.h"
#endif
#include "services/http/OrbitChannel.h"
#include "services/mcp/McpTrackSource.h"
#include "services/mcp/McpService.h"
#include "core_sysdb/BufferManager.h"
#if CONFIG_DISPLAY_ENABLE
#include "hal/display/LcdManager.h"
#endif

#include "esp_netif.h"
#include "esp_event.h"
#include "esp_ota_ops.h"

extern "C" void app_main(void) {
    // 1. Initialize Foundational Network Stack & Log Routing
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t loop_ret = esp_event_loop_create_default();
    if (loop_ret != ESP_OK && loop_ret != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(loop_ret);
    }

    LogRouter::getInstance().init();
    LOGI_SYSTEM("Initializing System Application Layer...");

    // 2. Boot SysDb with Kconfig defaults
    EmbeddedSysDb::getInstance().mutate(
        [](SystemState& s) {
            s.audio.sample_rate       = LOCAL_SAMPLE_RATE;
            s.audio.speaker_volume    = 80;
            s.audio.mic_gain_db       = 60.0f;  // 37.5 dB analog (PGA max) + 22.5 dB digital
        }
    );

    // 2.5 Initialize Ring Buffers in PSRAM
    if (!BufferManager::getInstance().initAll()) {
        LOGE_SYSTEM("Fatal: Failed to allocate ring buffers in PSRAM!");
    }

    // 3. Initialize Board Hardware
    Board &board = Board::getInstance();
    board.setSampleRate(EmbeddedSysDb::getInstance().snapshot().audio.sample_rate);
    if (!board.begin()) {
        LOGE_SYSTEM("Fatal: Failed to initialize board hardware!");
    } else {
        LOGI_SYSTEM("Board hardware and NVS ready.");
#if CONFIG_WAVESHARE_SDCARD_ENABLE
        if (board.initSdCard(CONFIG_WAVESHARE_SDCARD_MOUNT_POINT, 8) != ESP_OK) {
            LOGE_SYSTEM("Failed to mount SD card!");
        } else {
            LOGI_SYSTEM("SD Card mounted successfully at %s", CONFIG_WAVESHARE_SDCARD_MOUNT_POINT);
            // Moves any secrets on the card into NVS before Wi-Fi reads them,
            // and before system.ndb imports (and deletes) gemini_config.json.
            credentials::importFromSdCard();
            if (Services::openSystemDb()) Services::SysDbSyncReactor::getInstance().loadPersistentState();
            Services::Profiles::begin();
        }
#endif
#if CONFIG_NEXUS_DB_STRESS_TEST
        nexus_db::runStressTestIfRequested();
#endif
    }

    // 3.5 Start WiFi service early to secure internal DMA buffers before tasks allocate stacks
    WifiService::Config wifi_cfg = {
        .ssid        = CONFIG_WAVESHARE_WIFI_SSID,
        .password    = CONFIG_WAVESHARE_WIFI_PASSWORD,
        .max_retries = 5,
    };
    static WifiService wifi(wifi_cfg);
    // The USB port can carry the network instead (UsbNet.h); Wi-Fi stays off then.
#if CONFIG_WAVESHARE_USB_NET
    const bool usb_net = UsbNet::savedMode() == UsbNet::Mode::Ethernet && UsbNet::begin();
#else
    const bool usb_net = false;
#endif
    if (!usb_net) wifi.begin();

#if CONFIG_DISPLAY_ENABLE
    LcdManager::getInstance().begin();
#endif

    // 4. Extract typed HAL references (Dependency Injection)
    AudioHal&        audio_hal = board.getAudio();
    LedStripManager& led_strip = board.getLeds();
    IoExpander&      io_exp    = board.getIoExpanderInstance();

    HardwareAudioHandles handles = {
        .mic_rx_handle     = board.getRxHandle(),
        .speaker_tx_handle = board.getTxHandle(),
        .play_dev          = board.getPlayDev(),
        .record_dev        = board.getRecordDev(),
    };

    // 5. Construct ReactorTask services
    static AudioService         audio_svc(audio_hal, handles);
    static LedService           led_svc(led_strip);
    static AssistantService     assistant_svc;
    // The voice backend: Gemini Live direct, or (hub builds) the hub, chosen
    // per session from the voice_backend setting.
    static GeminiProtocol&      gemini_proto = GeminiProtocol::getInstance();
    VoiceAgent::setActive(gemini_proto);
#if CONFIG_WAVESHARE_VOICE_HUB
    static Services::HubAgent&  hub_agent = Services::HubAgent::getInstance();
    Services::HubAgent::setBackendSetting(Services::loadSettings().voice_backend);
    // Music: the hub runs it while its link is up, unless music_control is local.
    Services::HubLink::setMusicControl(Services::loadSettings().music_control);
    Services::HubLink::setUplinkCodec(Services::loadSettings().uplink_codec);
    static Services::HubMusic&  hub_music = Services::HubMusic::getInstance();
    MusicPlaybackService::getInstance().setMusicHub(&hub_music);
#endif
    // What a session does after each reply, its errors and the model's
    // fallback: one owner, told about tool starts and ends (the registry),
    // the hub's reports and the backends' errors.
    static VoiceSession voice_session(EmbeddedSysDb::getInstance());
    VoiceAgent::setErrorSink([](int code, const char* reason, void* ctx) {
        static_cast<VoiceSession*>(ctx)->onSessionError(code, reason);
    }, &voice_session);
    VoiceAgent::setSelector([](void*) -> VoiceAgent& {
#if CONFIG_WAVESHARE_VOICE_HUB
        // voice_backend: 0 direct, 1 hub, 2 auto (the hub if its link is up
        // and it takes voice). With "hub" and the hub away, the session fails
        // with the error chime.
        uint8_t backend = Services::HubAgent::backendSetting();
        if (backend == 1 || (backend == 2 && Services::HubLink::getInstance().voiceAvailable())) {
            return Services::HubAgent::getInstance();
        }
#endif
        return GeminiProtocol::getInstance();
    }, nullptr);
    // Voice, instructions and model from the active assistant profile (an
    // empty model: the global one), the rest from the settings.
    gemini_proto.setSettingsSource([]() {
        ndb::system::Settings s = Services::loadSettings();
        ndb::system::ProfileDoc p = Services::Profiles::active();
        std::string instructions = std::move(p.instructions);
        std::string line = Services::Profiles::instructionsLine();
        if (!line.empty()) instructions += (instructions.empty() ? "" : "\n\n") + line;
        // After a quota error, the fallback model for a while.
        std::string model = p.model.empty() ? s.gemini_model : p.model;
        model = voice_session.modelFor(model.empty() ? GeminiProtocol::DEFAULT_MODEL : model);
        return GeminiProtocol::SessionSettings{model, p.voice,
                                               std::move(instructions), s.transcripts, s.transcript_log,
                                               s.resume_min, s.keepalive_s, s.web_search, s.vad_start,
                                               s.vad_end, s.vad_prefix_ms, s.vad_silence_ms};
    });
    // The tools the voice model can call: each feature registers its own;
    // names nobody registered go to the MCP server. Answers go to the
    // active backend.
    static tools::Registry tool_registry;
    tool_registry.setClock([]() { return uint32_t(esp_timer_get_time() / 1000); });
    tool_registry.setResponder([](const char* id, const char* json, void*) {
        VoiceAgent::active().sendToolResponse(id, json);
    }, nullptr);
    registerMusicTools(tool_registry);
    Services::registerDeviceTools(tool_registry);
    Services::registerAlarmTools(tool_registry);
    Services::Weather::registerTool(tool_registry);
    Services::Profiles::registerTool(tool_registry);
    Mcp::McpService::registerAllWith(tool_registry);
    VoiceAgent::setToolRegistry(&tool_registry);
    voice_session.attach(tool_registry);
#if CONFIG_WAVESHARE_VOICE_HUB
    Services::HubAgent::getInstance().setVoiceSession(&voice_session);
#endif
    static VoiceUplinkPump&     uplink_pump = VoiceUplinkPump::getInstance();
    static AppController&       app_ctrl = AppController::getInstance();
    static Services::SysDbSyncReactor& sync_reactor = Services::SysDbSyncReactor::getInstance();
#if CONFIG_WAVESHARE_HTTP_FILE_SERVER_ENABLE
    static Services::HttpService& http_server = Services::HttpService::getInstance();
#endif

    // Start services. The AEC settings go in before the AFE is built. After
    // a crash they go back to the defaults (and are saved so): a bad one
    // would otherwise crash every boot before the web server is up to
    // change it (a VoIP mode overflowed the feed task's stack, 2026-12-12).
    {
        ndb::system::Settings s = Services::loadSettings();
        const esp_reset_reason_t why = esp_reset_reason();
        const bool crashed = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT ||
                             why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
        if (crashed && (s.aec_mode || s.aec_filter_len || s.aec_nlp)) {
            LOGW_AUDIO("Reset after a crash: AEC settings (mode %u len %u nlp %u) back to the defaults",
                       s.aec_mode, s.aec_filter_len, s.aec_nlp);
            s.aec_mode = s.aec_filter_len = s.aec_nlp = 0;
            Services::saveSettings(s, ndb::system::Settings::F_AEC_MODE |
                                      ndb::system::Settings::F_AEC_FILTER_LEN |
                                      ndb::system::Settings::F_AEC_NLP);
        }
        AudioService::setAecOptions(s.aec_mode, s.aec_filter_len, s.aec_nlp);
    }
    audio_svc.begin();
    {
        ndb::system::Settings s = Services::loadSettings();
        AudioService::setVoiceOptions(s.echo_measure, s.barge_in);
        AudioService::setFeedAntialias(s.feed_antialias);
    }
    AudioOrchestrator::getInstance().begin();
    AlertPlayer::getInstance().begin();
    // Decodes the SD alert files into PSRAM in the background; the built-in
    // tones play until each one is ready.
    Services::AlertLibrary::getInstance().start();
    Mcp::McpService::instance().start();
    Mcp::McpService::agent().start();
    assistant_svc.begin(voice_session);
    NexusPlayer::getInstance().begin();
    // Songs are looked up through the MCP server, with the board's own
    // Invidious client (if built) as the fallback.
    static Mcp::McpTrackSource track_source(MusicPlaybackService::getInstance().fallbackTrackSource());
    MusicPlaybackService::getInstance().setTrackSource(&track_source);
    MusicPlaybackService::getInstance().begin();
    uplink_pump.start();
    app_ctrl.begin();
    Services::TimeSyncHelper::instance().begin();
    Services::openRecordingsDbAsync();  // after the timezone: file times are local
    Services::AlarmService::getInstance().begin();
    sync_reactor.begin();
#if CONFIG_WAVESHARE_HTTP_FILE_SERVER_ENABLE
    Services::ControlChannel::getInstance().begin();
    Services::OrbitChannel::getInstance().begin();
    http_server.begin();
#endif

    // 6. Initialize Key Input service
    static ExpanderKeyInput key_input(io_exp);
    static KeyService key_svc(key_input, MusicPlaybackService::getInstance(), AudioRecorder::getInstance());

    // 6.5 Spawn ReactorTask background threads
    if (!usb_net) wifi.start();
    audio_svc.start();
    led_svc.start();
    assistant_svc.start();
    gemini_proto.start();
    app_ctrl.start();
    key_svc.start();
    sync_reactor.start();
    NexusPlayer::getInstance().start();
    Services::AlarmService::getInstance().start();
#if CONFIG_WAVESHARE_HTTP_FILE_SERVER_ENABLE
    Services::ControlChannel::getInstance().start();
    http_server.start();
#endif
#if CONFIG_WAVESHARE_VOICE_HUB
    hub_agent.start();
    hub_music.start();
    {
        auto& link = Services::HubLink::getInstance();
#if CONFIG_WAVESHARE_HTTP_FILE_SERVER_ENABLE
        link.setRelay(&Services::ControlChannel::getInstance());
#endif
        link.setSettingsSource([]() {
            ndb::system::Settings s = Services::loadSettings();
            Services::HubSettings h;
            h.url = s.hub_url;
            h.uplink_opus_kbps = s.uplink_opus_kbps;
            h.uplink_opus_complexity = s.uplink_opus_complexity;
            return h;
        });
        link.start();
        // The relay role: off while relay_url is "".
        Services::RelayLink::getInstance().setUrlSource([]() { return Services::loadSettings().relay_url; });
        Services::RelayLink::getInstance().start();
    }
#endif

    // 7. Confirm healthy boot for OTA rollback protection
    esp_ota_mark_app_valid_cancel_rollback();

    LOGI_SYSTEM("System initialization complete. Monitoring system events...");
}

