#include "voice_session/AssistantService.h"
#include "audio_core/AlertPlayer.h"
#include "audio_core/WakeWordEngine.h"
#include "audio_core/AudioOrchestrator.h"
#include "gemini_live/VoiceAgent.h"
#include "core_sysdb/AppLogger.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "core_sysdb/BufferManager.h"
#include "audio_core/SpeakerPlayback.h"
#include "core_sysdb/thread_config.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static auto& sysdb = EmbeddedSysDb::getInstance();

// Non-blocking, thread-safe alert dispatch via AlertPlayer queue
static void playAlertAsync(AlertType type) {
    AlertPlayer::getInstance().playAlert(type);
}

// ─────────────────────────────────────────────────────────────────────────────
// Timer Callback Bridges
// ─────────────────────────────────────────────────────────────────────────────

void AssistantService::connectTimeoutCallback(void* arg) {
    auto svc = static_cast<AssistantService*>(arg);
    svc->handleConnectTimeout();
}

void AssistantService::idleTimeoutCallback(void* arg) {
    auto svc = static_cast<AssistantService*>(arg);
    svc->handleIdleTimeout();
}

void AssistantService::cooldownTimeoutCallback(void* arg) {
    auto svc = static_cast<AssistantService*>(arg);
    svc->handleCooldownElapsed();
}

void AssistantService::restartWakeCallback(void* arg) {
    auto svc = static_cast<AssistantService*>(arg);
    svc->m_restart_wake_pending = true;
    xTaskNotify(svc->m_task_handle, COMP::ASSISTANT, eSetBits);
}

void AssistantService::handleConnectTimeout() {
    m_connect_timeout_pending = true;
    xTaskNotify(m_task_handle, COMP::ASSISTANT, eSetBits);
}

void AssistantService::handleIdleTimeout() {
    m_idle_timeout_pending = true;
    xTaskNotify(m_task_handle, COMP::ASSISTANT, eSetBits);
}

void AssistantService::handleCooldownElapsed() {
    m_cooldown_elapsed_pending = true;
    xTaskNotify(m_task_handle, COMP::ASSISTANT, eSetBits);
}

// ─────────────────────────────────────────────────────────────────────────────
// Construction & Lifecycle
// ─────────────────────────────────────────────────────────────────────────────

AssistantService::AssistantService()
    : ReactorTask({
          "assistant_svc",
          ThreadConfig::StackSize::STACK_ASSISTANT,
          ThreadConfig::Priority::ASSISTANT,
          ThreadConfig::CORE_NETWORK,
          COMP::SYSTEM | COMP::AUDIO | COMP::ASSISTANT
      })
{}

AssistantService::~AssistantService() {
    if (m_idle_timer) {
        esp_timer_stop(m_idle_timer);
        esp_timer_delete(m_idle_timer);
    }
    if (m_connect_timer) {
        esp_timer_stop(m_connect_timer);
        esp_timer_delete(m_connect_timer);
    }
    if (m_cooldown_timer) {
        esp_timer_stop(m_cooldown_timer);
        esp_timer_delete(m_cooldown_timer);
    }
    if (m_restart_timer) {
        esp_timer_stop(m_restart_timer);
        esp_timer_delete(m_restart_timer);
    }
}

bool AssistantService::begin(VoiceSession& session) {
    m_session = &session;
    // 1. Create ESP-IDF timers
    if (!m_idle_timer) {
        esp_timer_create_args_t idle_args = {};
        idle_args.callback = idleTimeoutCallback;
        idle_args.arg = this;
        idle_args.dispatch_method = ESP_TIMER_TASK;
        idle_args.name = "session_idle";
        esp_timer_create(&idle_args, &m_idle_timer);
    }

    if (!m_connect_timer) {
        esp_timer_create_args_t connect_args = {};
        connect_args.callback = connectTimeoutCallback;
        connect_args.arg = this;
        connect_args.dispatch_method = ESP_TIMER_TASK;
        connect_args.name = "connect_timeout";
        esp_timer_create(&connect_args, &m_connect_timer);
    }

    if (!m_cooldown_timer) {
        esp_timer_create_args_t cooldown_args = {};
        cooldown_args.callback = cooldownTimeoutCallback;
        cooldown_args.arg = this;
        cooldown_args.dispatch_method = ESP_TIMER_TASK;
        cooldown_args.name = "error_cooldown";
        esp_timer_create(&cooldown_args, &m_cooldown_timer);
    }

    if (!m_restart_timer) {
        esp_timer_create_args_t restart_args = {};
        restart_args.callback = restartWakeCallback;
        restart_args.arg = this;
        restart_args.dispatch_method = ESP_TIMER_TASK;
        restart_args.name = "session_restart";
        esp_timer_create(&restart_args, &m_restart_timer);
    }

    // Initialize state to Idle
    m_current_state = AssistantState::Idle;
    auto snap = sysdb.snapshot();
    bool wifi_ok = snap.system.wifi_connected;

    sysdb.mutate([wifi_ok](SystemState& s) {
        s.assistant.session_state = AssistantState::Idle;
        s.assistant.visual_state = wifi_ok ? AssistantVisualState::Idle : AssistantVisualState::Offline;
        s.assistant.connect_requested = false;
    });

    LOGI_SYSTEM("AssistantService operational.");
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// ReactorTask::onStateChanged
// ─────────────────────────────────────────────────────────────────────────────

void AssistantService::onStateChanged(ComponentMask changed, const SystemState& snap) {
    // 1. Process timer events and deferred transitions
    if (m_pending_idle_transition) {
        m_pending_idle_transition = false;
        transitionTo(AssistantState::Idle, &snap);
        return;
    }
    if (m_connect_timeout_pending) {
        m_connect_timeout_pending = false;
        ESP_LOGW(TAG, "Connection timeout elapsed.");
        transitionTo(AssistantState::ErrorCooldown, &snap);
        return;
    }
    if (m_idle_timeout_pending) {
        m_idle_timeout_pending = false;
        if (VoiceAgent::active().toolRunning() && m_idle_timer) {
            // A slow tool (capped by VoiceAgent::TOOL_WAIT_MS): its answer
            // is still to be spoken.
            ESP_LOGI(TAG, "Idle timeout held: a tool is running.");
            esp_timer_start_once(m_idle_timer, 10LL * 1000 * 1000);
            return;
        }
        ESP_LOGW(TAG, "Idle timeout elapsed.");
        transitionTo(AssistantState::Closing, &snap);
        return;
    }
    if (m_cooldown_elapsed_pending) {
        m_cooldown_elapsed_pending = false;
        ESP_LOGI(TAG, "Error cooldown elapsed.");
        transitionTo(AssistantState::Idle, &snap);
        return;
    }
    if (m_restart_wake_pending) {
        m_restart_wake_pending = false;
        restartWake();
    }

    // Get snapshot components
    auto session = snap.assistant.session_state;
    auto ws = snap.assistant.ws_state;
    bool wifi_ok = snap.system.wifi_connected;

    // 2. Synchronize current state shadow if external component changed session_state
    if (session != m_current_state) {
        executeTransition(session, snap, true);
    }

    // 3. React to state machine condition triggers
    switch (m_current_state) {
        case AssistantState::Idle: {
            AssistantVisualState targetVis = AssistantVisualState::Idle;
            if (snap.system.network_state == NetworkState::PortalActive) {
                targetVis = AssistantVisualState::Recovering;
            } else if (snap.system.network_state == NetworkState::Connecting) {
                targetVis = AssistantVisualState::Connecting;
            } else if (!wifi_ok) {
                targetVis = AssistantVisualState::Offline;
            }

            if (snap.assistant.visual_state != targetVis) {
                sysdb.mutate([targetVis](SystemState& s) {
                    s.assistant.visual_state = targetVis;
                });
            }
            break;
        }

        case AssistantState::StartingSession:
            if (!wifi_ok) {
                LOGW_SYSTEM("StartingSession: Wi-Fi reported down.");
                playAlertAsync(ALERT_OFFLINE);
                transitionTo(AssistantState::ErrorCooldown, &snap);
            } else {
                transitionTo(AssistantState::Connecting, &snap);
            }
            break;

        case AssistantState::Connecting:
            if (ws == WsState::CONNECTED) {
                transitionTo(AssistantState::StreamingUserAudio, &snap);
            } else if (ws == WsState::ERROR_STATE) {
                ESP_LOGE(TAG, "Connecting: WebSocket error.");
                transitionTo(AssistantState::Idle, &snap);
            } else if (ws == WsState::DISCONNECTED && !snap.assistant.connect_requested) {
                ESP_LOGE(TAG, "Connecting: WebSocket failed or disconnected.");
                transitionTo(AssistantState::Idle, &snap);
            }
            break;

        case AssistantState::StreamingUserAudio:
            if (snap.audio.assistant_speaking) {
                transitionTo(AssistantState::AssistantSpeaking, &snap);
            } else if (ws == WsState::DISCONNECTED || ws == WsState::GOING_AWAY || ws == WsState::ERROR_STATE) {
                ESP_LOGW(TAG, "StreamingUserAudio: WebSocket closed or error.");
                transitionTo(AssistantState::Closing, &snap);
            }
            break;

        case AssistantState::AssistantSpeaking:
            if (!snap.audio.assistant_speaking && !snap.audio.turn_complete_pending) {
                if (snap.assistant.end_after_reply) {
                    ESP_LOGI(TAG, "Media command was executed and speech playback completed. Transitioning directly to Closing to bypass VAD.");
                    transitionTo(AssistantState::Closing, &snap);
                } else {
                    transitionTo(AssistantState::WaitingForFollowup, &snap);
                }
            } else if (ws == WsState::DISCONNECTED || ws == WsState::GOING_AWAY || ws == WsState::ERROR_STATE) {
                ESP_LOGW(TAG, "AssistantSpeaking: WebSocket closed or error.");
                transitionTo(AssistantState::Closing, &snap);
            }
            break;

        case AssistantState::WaitingForFollowup:
            if (snap.assistant.end_after_reply) {
                ESP_LOGI(TAG, "Media command was executed. Transitioning directly to Closing from WaitingForFollowup.");
                transitionTo(AssistantState::Closing, &snap);
            } else if (ws == WsState::DISCONNECTED || ws == WsState::GOING_AWAY || ws == WsState::ERROR_STATE) {
                ESP_LOGW(TAG, "WaitingForFollowup: WebSocket lost (state=%d). Returning to Idle.", (int)ws);
                transitionTo(AssistantState::Idle, &snap);
            }
            break;

        default:
            break;
    }

    maybeRestart(snap);
}

void AssistantService::setLine(bool open) {
    s_line_open = open;
    auto& ww = WakeWordEngine::getInstance();
    ww.setFullDuplex(open);
    // Voice already playing when the line opened paused the mic (half
    // duplex); a call needs it back now, not at the next reply.
    if (open) ww.resumeHardware();
}

bool AssistantService::closeNow() {
    auto& db = EmbeddedSysDb::getInstance();
    if (db.snapshot().assistant.session_state == AssistantState::Idle) return false;
    db.mutate([](SystemState& s) {
        if (s.assistant.session_state != AssistantState::Idle) {
            s.assistant.session_state = AssistantState::Closing;
        }
        s.audio.assistant_speaking = false;
        s.audio.turn_complete_pending = false;
    });
    BufferManager::getInstance().flush(Buffers::VOICE_RX_BUF);
    return true;
}

void AssistantService::requestRestart(uint32_t silence_ms) {
    s_restart_after_turn = VoiceAgent::active().turnsCompleted();
    s_restart_silence_ms = int32_t(silence_ms);
}

// A requested restart: the session closes, quietly, once the model has
// finished a turn since the request and nothing more is playing or owed;
// a new one starts as soon as it is idle. A session that ends otherwise
// drops the request.
void AssistantService::maybeRestart(const SystemState& snap) {
    if (s_restart_silence_ms.load() < 0 || m_restarting) return;
    switch (m_current_state) {
        case AssistantState::StreamingUserAudio:
        case AssistantState::WaitingForFollowup:
            break;
        case AssistantState::Idle:
        case AssistantState::Closing:
        case AssistantState::ErrorCooldown:
            LOGW_SYSTEM("Session restart dropped: the session ended first.");
            s_restart_silence_ms = -1;
            return;
        default:
            return;
    }
    if (VoiceAgent::active().turnsCompleted() == s_restart_after_turn.load() ||
        snap.audio.assistant_speaking || snap.audio.turn_complete_pending ||
        VoiceAgent::active().awaitingReply()) {
        return;
    }
    m_restart_silence_ms = uint32_t(s_restart_silence_ms.exchange(-1));
    m_restarting = true;
    m_restart_tries = 0;
    LOGI_SYSTEM("Restarting the session (new profile).");
    transitionTo(AssistantState::Closing, &snap);
}

// The restart's new session: the wake engine takes it once the old session's
// streaming has stopped (AudioService, on the mode change), so retry briefly.
void AssistantService::restartWake() {
    if (!m_restarting) return;
    if (m_current_state == AssistantState::Idle &&
        WakeWordEngine::getInstance().requestManualWake(m_restart_silence_ms)) {
        return;   // m_restarting ends at StartingSession
    }
    if (++m_restart_tries >= RESTART_MAX_TRIES) {
        LOGW_SYSTEM("Session restart gave up: the wake engine did not take it.");
        m_restarting = false;
        return;
    }
    esp_timer_start_once(m_restart_timer, RESTART_RETRY_US);
}

// ─────────────────────────────────────────────────────────────────────────────
// State Machine Transitions
// ─────────────────────────────────────────────────────────────────────────────

static const char* assistantStateToString(AssistantState state) {
    switch (state) {
        case AssistantState::Idle:               return "Idle";
        case AssistantState::StartingSession:    return "StartingSession";
        case AssistantState::Connecting:         return "Connecting";
        case AssistantState::StreamingUserAudio: return "StreamingUserAudio";
        case AssistantState::AssistantSpeaking:  return "AssistantSpeaking";
        case AssistantState::WaitingForFollowup: return "WaitingForFollowup";
        case AssistantState::Closing:            return "Closing";
        case AssistantState::ErrorCooldown:      return "ErrorCooldown";
        default:                                 return "Unknown";
    }
}

void AssistantService::transitionTo(AssistantState newState, const SystemState* snap_ptr) {
    SystemState local_snap;
    if (!snap_ptr) {
        local_snap = sysdb.snapshot();
        snap_ptr = &local_snap;
    }
    executeTransition(newState, *snap_ptr, false);
}

void AssistantService::executeTransition(AssistantState newState, const SystemState& snap, bool is_external_sync) {
    AssistantState oldState = m_current_state;
    if (oldState == newState) {
        return;
    }

    if (is_external_sync) {
        LOGI_SYSTEM("Syncing local state machine from external change: %s ──> %s",
                    assistantStateToString(oldState), assistantStateToString(newState));
    } else {
        LOGI_SYSTEM("Assistant transition request: %s ──> %s",
                    assistantStateToString(oldState), assistantStateToString(newState));
    }

    // 1. Cleanup timers of the old state
    switch (oldState) {
        case AssistantState::Connecting:
            if (m_connect_timer) esp_timer_stop(m_connect_timer);
            break;
        case AssistantState::WaitingForFollowup:
            if (m_idle_timer) esp_timer_stop(m_idle_timer);
            break;
        case AssistantState::ErrorCooldown:
            if (m_cooldown_timer) esp_timer_stop(m_cooldown_timer);
            break;
        default:
            break;
    }

    // 2. Compute visual state, pipeline mode, and triggers for the new state
    AssistantVisualState visState = AssistantVisualState::Idle;
    PipelineMode pipeMode = PipelineMode::WAKE_IDLE;
    bool sessionActive = false;
    bool micEnabled = false;
    bool connectRequested = false;
    bool trigger_auto_transition_to_idle = false;
    bool wifi_connected = snap.system.wifi_connected;

    switch (newState) {
        case AssistantState::Idle:
            visState = wifi_connected ? AssistantVisualState::Idle : AssistantVisualState::Offline;
            pipeMode = PipelineMode::WAKE_IDLE;
            sessionActive = false;
            micEnabled = false;
            connectRequested = false;
            VoiceAgent::active().endSession();
            setLine(false);
            // Voice that started without a turnComplete to end it (reply audio
            // racing the close) would leave the orchestrator "speaking": the mic
            // stays muted in every later session and paused music stays paused.
            if (AudioOrchestrator::getInstance().isVoiceActive()) {
                ESP_LOGW(TAG, "Idle with assistant voice still active; ending it.");
                sysdb.mutate([](SystemState& s) {
                    s.audio.assistant_speaking = false;
                    s.audio.turn_complete_pending = false;
                });
                AudioOrchestrator::getInstance().notifyVoiceEnded();
            }
            break;

        case AssistantState::StartingSession:
            visState = AssistantVisualState::Thinking;
            pipeMode = PipelineMode::WAKE_IDLE;
            sessionActive = false;
            micEnabled = false;
            connectRequested = false;
            break;

        case AssistantState::Connecting:
            visState = AssistantVisualState::Connecting;
            pipeMode = PipelineMode::WAKE_IDLE;
            sessionActive = false;
            micEnabled = false;
            connectRequested = true;
            if (m_connect_timer) {
                esp_timer_start_once(m_connect_timer, CONNECT_TIMEOUT_US);
            }
            break;

        case AssistantState::StreamingUserAudio:
            visState = AssistantVisualState::Listening;
            pipeMode = PipelineMode::GEMINI_LIVE;
            sessionActive = true;
            micEnabled = true;
            connectRequested = false;
            break;

        case AssistantState::AssistantSpeaking:
            visState = AssistantVisualState::Speaking;
            pipeMode = PipelineMode::GEMINI_LIVE;
            sessionActive = true;
            micEnabled = false;
            connectRequested = false;
            break;

        case AssistantState::WaitingForFollowup:
            visState = AssistantVisualState::Thinking;
            pipeMode = PipelineMode::GEMINI_LIVE;
            sessionActive = true;
            micEnabled = false;
            connectRequested = false;
            if (m_idle_timer) {
                const uint64_t window_us = lineOpen() ? 24ULL * 3600 * 1000000
                    : uint64_t(m_session ? m_session->decision().window_ms : 60000) * 1000;
                esp_timer_start_once(m_idle_timer, window_us);
            }
            break;

        case AssistantState::Closing:
            visState = AssistantVisualState::Idle;
            pipeMode = PipelineMode::WAKE_IDLE;
            sessionActive = false;
            micEnabled = false;
            connectRequested = false;
            trigger_auto_transition_to_idle = true;
            break;

        case AssistantState::ErrorCooldown:
            visState = AssistantVisualState::Error;
            pipeMode = PipelineMode::WAKE_IDLE;
            sessionActive = false;
            micEnabled = false;
            connectRequested = false;
            if (m_cooldown_timer) {
                esp_timer_start_once(m_cooldown_timer, COOLDOWN_TIMEOUT_US);
            }
            break;
    }

    // 3. Single atomic SysDb mutation
    sysdb.mutate([newState, visState, pipeMode, sessionActive, micEnabled, connectRequested](SystemState& s) {
        s.assistant.session_state = newState;
        s.assistant.visual_state  = visState;
        s.pipeline.mode           = pipeMode;
        s.audio.session_active    = sessionActive;
        s.audio.mic_enabled       = micEnabled;
        s.assistant.connect_requested = connectRequested;
        if (newState == AssistantState::AssistantSpeaking) {
            s.audio.assistant_speaking = true;
        }
        if (newState == AssistantState::Idle) {
            s.assistant.end_after_reply = false;
            s.audio.turn_complete_pending  = false;
            s.audio.assistant_speaking     = false;
        }
    });

    m_current_state = newState;
    // A session starts or is over: the next one starts from no facts.
    if (m_session && (newState == AssistantState::StartingSession || newState == AssistantState::Idle)) {
        m_session->reset(newState == AssistantState::StartingSession);
    }

    // 4. Play audio alerts asynchronously
    switch (newState) {
        case AssistantState::StartingSession: {
            m_wake_us = esp_timer_get_time();
            s_listening_us = 0;
            const int64_t quiet_us = s_quiet_wake_us.exchange(0);
            m_quiet_session = quiet_us && m_wake_us - quiet_us < QUIET_WAKE_US;
            AudioOrchestrator::getInstance().notifyWakeWordDetected();
            if (!m_quiet_session && !m_restarting) playAlertAsync(ALERT_WAKE_CONFIRM);
            m_restarting = false;
            break;
        }
        case AssistantState::StreamingUserAudio:
            if (oldState == AssistantState::Connecting) s_listening_us = esp_timer_get_time();
            if (oldState == AssistantState::Connecting && m_wake_us) {
                LOGI_SYSTEM("Listening %d ms after the wake.",
                            (int)((esp_timer_get_time() - m_wake_us) / 1000));
            }
            if (!(oldState == AssistantState::Connecting && m_quiet_session)) playAlertAsync(ALERT_READY_TO_SPEAK);
            break;
        case AssistantState::Closing:
            if (!m_restarting) playAlertAsync(ALERT_SESSION_END);
            break;
        case AssistantState::ErrorCooldown:
            playAlertAsync(ALERT_ERROR);
            break;
        default:
            break;
    }

    if (newState == AssistantState::Idle && m_restarting) {
        esp_timer_start_once(m_restart_timer, RESTART_RETRY_US);
    }

    // Defer Closing→Idle via task notification to avoid recursive executeTransition()
    if (trigger_auto_transition_to_idle) {
        m_pending_idle_transition = true;
        xTaskNotify(m_task_handle, COMP::ASSISTANT, eSetBits);
    }
}
