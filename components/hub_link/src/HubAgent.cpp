#include "hub_link/HubAgent.h"
#include "voice_session/VoiceSession.h"
#include "voice_session/AssistantService.h"

#include "hub_link/HubLink.h"
#include "hub_link/UplinkFraming.h"
#include "hub_link/UplinkEncoder.h"
#include "gemini_live/GeminiProtocol.h"
#include "gemini_live/PsramAllocator.h"
#include "gemini_live/TranscriptLog.h"
#include "gemini_live/VoiceUplinkPump.h"
#include "core_sysdb/AppLogger.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "core_sysdb/thread_config.h"
#include "core_sysdb/BufferManager.h"
#include "audio_core/AudioOrchestrator.h"
#include "audio_core/SpeakerPlayback.h"

#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include "opus.h"
#include <cstring>

namespace Services {

static auto& sysdb = EmbeddedSysDb::getInstance();

HubAgent& HubAgent::getInstance() {
    static HubAgent s_instance;
    return s_instance;
}

HubAgent::HubAgent()
    : ReactorTask({
          "hub_agent",
          STACK_SIZE,
          ThreadConfig::Priority::GEMINI_PROTOCOL,
          ThreadConfig::CORE_NETWORK,
          COMP::ASSISTANT | COMP::SYSTEM
      })
{
    m_rx_queue = xQueueCreate(RX_QUEUE_LEN, sizeof(std::string*));
    m_mic_frame = static_cast<uint8_t*>(heap_caps_malloc(MIC_FRAME_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    m_accumulator = static_cast<PcmAccumulator*>(heap_caps_malloc(sizeof(PcmAccumulator), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (m_accumulator) new (m_accumulator) PcmAccumulator();
    m_frame_builder = static_cast<OpusFrameBuilder*>(heap_caps_malloc(sizeof(OpusFrameBuilder), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (m_frame_builder) new (m_frame_builder) OpusFrameBuilder(m_mic_frame, MIC_FRAME_MAX);
    m_packet_buf = static_cast<uint8_t*>(heap_caps_malloc(UplinkEncoder::MAX_PACKET_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    assert(m_rx_queue && m_mic_frame && m_accumulator && m_frame_builder && m_packet_buf);
    HubLink::getInstance().setVoiceListener({onMessage, onAudio, onLinkChange, this});
}

// ─────────────────────────────────────────────────────────────────────────────
// Session
// ─────────────────────────────────────────────────────────────────────────────

void HubAgent::onStateChanged(ComponentMask, const SystemState& snap) {
    if (!isActive()) return;
    auto state = snap.assistant.session_state;
    auto ws = snap.assistant.ws_state;
    // The hub was away at the wake: fail once AssistantService is in
    // Connecting, so its ErrorCooldown (and the error chime) isn't
    // overwritten by that transition.
    if (m_fail_pending) {
        if (state == AssistantState::Connecting) {
            m_fail_pending = false;
            reportSessionError(-1, "the hub link is down");
            failSession("the hub is not available");
        } else if (state == AssistantState::Idle || state == AssistantState::ErrorCooldown) {
            m_fail_pending = false;
        }
        return;
    }
    // The wake asks for the connection; ws_state must leave DISCONNECTED at
    // once (Connecting reads DISCONNECTED as a failed connect).
    if (snap.assistant.connect_requested && !m_session &&
        (ws == WsState::DISCONNECTED || ws == WsState::ERROR_STATE || ws == WsState::CONNECTING)) {
        if (!HubLink::getInstance().voiceAvailable()) {
            m_fail_pending = true;
            sysdb.mutate([](SystemState& s) { s.assistant.ws_state = WsState::CONNECTING; });
            return;
        }
        sysdb.mutate([](SystemState& s) {
            s.assistant.ws_state = WsState::CONNECTING;
            s.assistant.connect_requested = false;
        });
        startSession();
    }
}

void HubAgent::startSession() {
    m_session = true;
    m_ready = false;
    m_dropping = false;
    m_reply_audio = false;
    m_accept_audio = true;
    sysdb.mutate([](SystemState& s) {
        s.assistant.ws_state = WsState::CONNECTING;
        s.assistant.connect_requested = false;
    });

    auto cfg = GeminiProtocol::getInstance().settings();
    m_record_transcripts = cfg.transcripts;

    // Reset uplink state & metrics for this session
    m_using_opus = false;
    m_opus_frames = 0;
    m_pcm_frames = 0;
    m_uplink_bytes = 0;
    m_total_encode_us = 0;
    m_max_encode_us = 0;
    m_fallback_reason.clear();
    resetRollingEncodeTime();
    if (m_accumulator) m_accumulator->reset();
    if (m_frame_builder) m_frame_builder->reset();

    const HubSettings sys_settings = HubLink::getInstance().settings();
    if (HubLink::getInstance().opusUplinkAllowed()) {
        if (!m_encoder) {
            void* mem = heap_caps_malloc(sizeof(UplinkEncoder), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (mem) {
                m_encoder = new (mem) UplinkEncoder();
                if (!m_encoder->init(sys_settings.uplink_opus_kbps, sys_settings.uplink_opus_complexity)) {
                    m_fallback_reason = "encoder init failed";
                    LOGW_NET("Hub uplink Opus fallback to PCM: %s", m_fallback_reason.c_str());
                    m_encoder->~UplinkEncoder();
                    heap_caps_free(m_encoder);
                    m_encoder = nullptr;
                } else {
                    m_using_opus = true;
                }
            } else {
                m_fallback_reason = "out of PSRAM for UplinkEncoder";
                LOGW_NET("Hub uplink Opus fallback to PCM: %s", m_fallback_reason.c_str());
            }
        } else {
            if (!m_encoder->reset(sys_settings.uplink_opus_kbps, sys_settings.uplink_opus_complexity)) {
                m_fallback_reason = "encoder reset failed";
                LOGW_NET("Hub uplink Opus fallback to PCM: %s", m_fallback_reason.c_str());
            } else {
                m_using_opus = true;
            }
        }
    }

    // {"setup": ...} from the builder, the rest added beside it (a copy of
    // the setup into another document recursed off the end of the stack).
    PsramAllocator psram;
    JsonDocument doc(&psram);
    if (!GeminiProtocol::buildSessionSetup(doc, cfg)) {
        failSession("no setup");
        return;
    }
    doc["type"] = "session_start";
    doc["web_search"] = cfg.web_search;
    doc["keepalive_s"] = cfg.keepalive_s;
    // A new conversation (another profile): the hub neither resumes the
    // last one nor reuses its kept connection, whose setup is the old one.
    const bool fresh = m_conversation != VoiceAgent::conversation();
    m_conversation = VoiceAgent::conversation();
    doc["resume_min"] = fresh ? 0 : cfg.resume_min;
    if (fresh) doc["fresh"] = true;
    std::string out;
    serializeJson(doc, out);

    // This task can wait (no watchdog): the setup is ~13-20 KB, several
    // frames through a 5.7 KB socket buffer, and one lost segment on a busy
    // Wi-Fi stalled a frame past 1 s, which closed the link mid-message.
    if (!sendJson(out, SESSION_START_TIMEOUT_MS)) {
        failSession("session_start not sent");
        return;
    }
    LOGI_NET("Hub session started (setup %u bytes, uplink=%s)", (unsigned)out.size(),
             m_using_opus.load() ? "opus" : "pcm");
}

void HubAgent::endSession() {
    if (!m_session.exchange(false)) return;
    m_ready = false;
    m_accept_audio = false;
    logSessionStats();
    {
        std::lock_guard<std::mutex> lock(m_turn_mutex);
        m_pending_turn.clear();
        m_reply_wait_us = 0;
        m_hub_tool_us = 0;
    }
    sendJson("{\"type\":\"session_end\"}");
    sysdb.mutate([](SystemState& s) {
        s.assistant.ws_state = WsState::DISCONNECTED;
        s.assistant.connect_requested = false;
        s.audio.assistant_speaking = false;
    });
}

// The session can't go on: error chime, back to idle (AssistantService).
void HubAgent::failSession(const char* why) {
    LOGW_NET("Hub session failed: %s", why);
    bool was = m_session.exchange(false);
    m_ready = false;
    m_accept_audio = false;
    if (was) logSessionStats();
    BufferManager::getInstance().flush(Buffers::VOICE_RX_BUF);
    {
        std::lock_guard<std::mutex> lock(m_turn_mutex);
        m_pending_turn.clear();
        m_reply_wait_us = 0;
        m_hub_tool_us = 0;
    }
    if (was) sendJson("{\"type\":\"session_end\"}");
    sysdb.mutate([](SystemState& s) {
        s.assistant.ws_state = WsState::ERROR_STATE;
        s.audio.assistant_speaking = false;
        s.assistant.connect_requested = false;
        if (s.assistant.session_state != AssistantState::Idle) {
            s.assistant.session_state = AssistantState::ErrorCooldown;
        }
    });
}

// ─────────────────────────────────────────────────────────────────────────────
// VoiceAgent
// ─────────────────────────────────────────────────────────────────────────────

bool HubAgent::sendJson(const std::string& text, uint32_t timeout_ms) {
    return HubLink::getInstance().sendText(text, timeout_ms);
}

void HubAgent::sendMicAudio(const uint8_t* pcm, size_t len) {
    if (!m_ready || !pcm || len == 0) return;
    // Half-duplex: no uplink while the assistant speaks, unless barge-in or
    // an open line (a call: both ways at once, echo-cancelled).
    if (!m_barge_in && !AssistantService::lineOpen() && sysdb.assistantSpeaking()) return;

    if (!m_using_opus.load()) {
        sendPcmMicChunk(pcm, len);
        return;
    }

    m_accumulator->feed(pcm, len, [this](const int16_t* frame_320) {
        if (!m_using_opus.load()) {
            sendPcmMicChunk(reinterpret_cast<const uint8_t*>(frame_320), BYTES_PER_FRAME);
            return;
        }

        const int64_t t0 = esp_timer_get_time();
        int n = m_encoder->encode(frame_320, m_packet_buf, UplinkEncoder::MAX_PACKET_BYTES);
        const int64_t took_us = esp_timer_get_time() - t0;

        if (n < 0) {
            m_fallback_reason = std::string("opus_encode failed: ") + opus_strerror(n);
            LOGW_NET("Hub uplink Opus fallback to PCM: %s", m_fallback_reason.c_str());
            m_using_opus = false;
            if (!m_frame_builder->empty()) {
                sendFrame(m_frame_builder->data(), m_frame_builder->size());
                m_frame_builder->reset();
            }
            sendPcmMicChunk(reinterpret_cast<const uint8_t*>(frame_320), BYTES_PER_FRAME);
            flushAccumulatorRemainderAsPcm();
            return;
        }

        m_opus_frames++;
        m_total_encode_us += took_us;
        if (took_us > m_max_encode_us) {
            m_max_encode_us = took_us;
        }

        recordRollingEncodeTime(took_us);
        if (m_rolling_count >= ROLLING_WINDOW_FRAMES &&
            (m_rolling_sum_us / m_rolling_count) > 8000 &&
            HubLink::uplinkCodec() != 2) {
            uint32_t avg = static_cast<uint32_t>(m_rolling_sum_us / m_rolling_count);
            m_fallback_reason = "slow encode: avg " + std::to_string(avg) + " us > 8000 us";
            LOGW_NET("Hub uplink Opus fallback to PCM: %s", m_fallback_reason.c_str());
            m_using_opus = false;
            if (!m_frame_builder->addPacket(m_packet_buf, static_cast<size_t>(n))) {
                sendFrame(m_frame_builder->data(), m_frame_builder->size());
                m_frame_builder->reset();
                m_frame_builder->addPacket(m_packet_buf, static_cast<size_t>(n));
            }
            sendFrame(m_frame_builder->data(), m_frame_builder->size());
            m_frame_builder->reset();
            flushAccumulatorRemainderAsPcm();
            return;
        }

        if (!m_frame_builder->addPacket(m_packet_buf, static_cast<size_t>(n))) {
            sendFrame(m_frame_builder->data(), m_frame_builder->size());
            m_frame_builder->reset();
            m_frame_builder->addPacket(m_packet_buf, static_cast<size_t>(n));
        }
    });

    if (m_using_opus.load() && !m_frame_builder->empty()) {
        sendFrame(m_frame_builder->data(), m_frame_builder->size());
        m_frame_builder->reset();
    }
}

void HubAgent::sendPcmMicChunk(const uint8_t* pcm, size_t len) {
    if (len == 0) return;
    while (len > 0) {
        size_t chunk = len > (MIC_FRAME_MAX - 2) ? (MIC_FRAME_MAX - 2) : len;
        m_mic_frame[0] = CHANNEL_MIC;
        m_mic_frame[1] = FLAG_PCM;
        std::memcpy(m_mic_frame + 2, pcm, chunk);
        m_pcm_frames++;
        sendFrame(m_mic_frame, chunk + 2);
        pcm += chunk;
        len -= chunk;
    }
}

bool HubAgent::sendFrame(const uint8_t* frame, size_t len) {
    const int64_t t0 = esp_timer_get_time();
    const bool sent = HubLink::getInstance().sendBinary(frame, len, MIC_SEND_TIMEOUT_MS);
    const int64_t took_ms = (esp_timer_get_time() - t0) / 1000;
    if (sent) {
        m_uplink_bytes += len;
    } else {
        LOGW_NET("Mic frame not sent to the hub (%d ms)", (int)took_ms);
    }
    if (took_ms > 300) {
        LOGW_NET("Slow mic write to the hub: %d ms", (int)took_ms);
    }
    return sent;
}

void HubAgent::flushAccumulatorRemainderAsPcm() {
    if (!m_accumulator || m_accumulator->remainderBytes() == 0) return;
    int16_t rem[SAMPLES_PER_FRAME];
    size_t samples = m_accumulator->flushSamples(rem);
    if (samples > 0) {
        sendPcmMicChunk(reinterpret_cast<const uint8_t*>(rem), samples * sizeof(int16_t));
    }
}

void HubAgent::resetRollingEncodeTime() {
    m_rolling_idx = 0;
    m_rolling_count = 0;
    m_rolling_sum_us = 0;
    for (size_t i = 0; i < ROLLING_WINDOW_FRAMES; ++i) {
        m_rolling_window[i] = 0;
    }
}

void HubAgent::recordRollingEncodeTime(int64_t us) {
    if (m_rolling_count == ROLLING_WINDOW_FRAMES) {
        m_rolling_sum_us -= m_rolling_window[m_rolling_idx];
    } else {
        m_rolling_count++;
    }
    m_rolling_window[m_rolling_idx] = us;
    m_rolling_sum_us += us;
    m_rolling_idx = (m_rolling_idx + 1) % ROLLING_WINDOW_FRAMES;
}

void HubAgent::logSessionStats() {
    if (m_opus_frames == 0 && m_pcm_frames == 0) return;

    const char* fmt = "none";
    if (m_opus_frames > 0 && m_pcm_frames > 0) {
        fmt = "opus, pcm";
    } else if (m_opus_frames > 0) {
        fmt = "opus";
    } else if (m_pcm_frames > 0) {
        fmt = "pcm";
    }

    uint32_t avg_us = m_opus_frames > 0 ? static_cast<uint32_t>(m_total_encode_us / m_opus_frames) : 0;
    const char* fallback = m_fallback_reason.empty() ? "none" : m_fallback_reason.c_str();

    UBaseType_t pump_hwm = 0;
    TaskHandle_t pump = VoiceUplinkPump::getInstance().getHandle();
    if (pump) {
        pump_hwm = uxTaskGetStackHighWaterMark(pump);
    }

    LOGI_NET("Hub uplink stats: formats=%s, frames=%u (opus=%u, pcm=%u), bytes=%u, avg_encode_us=%u, max_encode_us=%u, fallback=%s, pump_stack_hwm=%u",
             fmt, (unsigned)(m_opus_frames + m_pcm_frames), (unsigned)m_opus_frames, (unsigned)m_pcm_frames,
             (unsigned)m_uplink_bytes, (unsigned)avg_us, (unsigned)m_max_encode_us,
             fallback, (unsigned)pump_hwm);
}

void HubAgent::sendTextTurn(const std::string& text) {
    std::lock_guard<std::mutex> lock(m_turn_mutex);
    m_reply_wait_us = esp_timer_get_time();
    if (!m_ready) {
        m_pending_turn = text;
        return;
    }
    JsonDocument doc;
    doc["type"] = "text_turn";
    doc["text"] = text;
    std::string out;
    serializeJson(doc, out);
    LOGI_NET("Sending a text turn (%u chars)", (unsigned)text.size());
    sendJson(out);
}

void HubAgent::sendToolResponse(const char* call_id, const char* json_result) {
    if (!call_id || !m_session) return;
    expectReply();   // the model speaks about the result next
    // The result is a JSON object; spliced in as it is. (serializeJson
    // replaces a std::string's content, so the id is quoted separately.)
    JsonDocument id;
    id.set(call_id);
    std::string quoted_id;
    serializeJson(id, quoted_id);
    std::string out = "{\"type\":\"tool_response\",\"id\":" + quoted_id + ",\"result\":";
    JsonDocument check;
    out += (json_result && !deserializeJson(check, json_result) && check.is<JsonObject>()) ? json_result : "{}";
    out += "}";
    if (!sendJson(out)) LOGE_NET("Tool response %s not sent to the hub", call_id);
}

bool HubAgent::remoteToolRunning() {
    std::lock_guard<std::mutex> lock(m_turn_mutex);
    if (m_hub_tool_us == 0) return false;
    if (esp_timer_get_time() - m_hub_tool_us >= int64_t(TOOL_WAIT_MS) * 1000) {
        m_hub_tool_us = 0;   // the answer never came
        if (m_voice_session) m_voice_session->onHubToolEnded();
        return false;
    }
    return true;
}

bool HubAgent::awaitingReply() {
    std::lock_guard<std::mutex> lock(m_turn_mutex);
    return m_reply_wait_us != 0 && esp_timer_get_time() - m_reply_wait_us < REPLY_WAIT_US;
}

void HubAgent::expectReply() {
    std::lock_guard<std::mutex> lock(m_turn_mutex);
    m_reply_wait_us = esp_timer_get_time();
}

void HubAgent::interruptReply() {
    auto snap = sysdb.snapshot();
    if (!snap.audio.assistant_speaking) return;
    // The hub drops what it queued and the rest of the reply; audio already
    // on its way is dropped here until the turn ends.
    bool arriving = !snap.audio.turn_complete_pending;
    if (arriving) m_dropping = true;
    BufferManager::getInstance().flush(Buffers::VOICE_RX_BUF);
    sysdb.mutate([](SystemState& s) {
        if (s.audio.assistant_speaking) s.audio.turn_complete_pending = true;
    });
    expectReply();   // to what the person says next; holds the silence timeout
    sendJson("{\"type\":\"interrupt\"}");
    LOGI_NET("Interrupting the reply%s.", arriving ? "" : " (fully received; flushed)");
}

// ─────────────────────────────────────────────────────────────────────────────
// From the hub
// ─────────────────────────────────────────────────────────────────────────────

void HubAgent::onMessage(const std::string& text, void* ctx) {
    auto* self = static_cast<HubAgent*>(ctx);
    auto* msg = new std::string(text);
    if (xQueueSend(self->m_rx_queue, &msg, 0) != pdTRUE) {
        std::string msg_type = "unknown";
        JsonDocument drop_doc;
        if (deserializeJson(drop_doc, *msg) == DeserializationError::Ok) {
            const char* t = drop_doc["type"] | "";
            if (t && t[0] != '\0') msg_type = t;
        }
        LOGE_NET("Hub voice queue full; dropped message type='%s'", msg_type.c_str());
        delete msg;
        return;
    }
    xTaskNotify(self->getHandle(), BIT_RX, eSetBits);
}

void HubAgent::onLinkChange(bool, void* ctx) {
    auto* self = static_cast<HubAgent*>(ctx);
    if (self->getHandle()) xTaskNotify(self->getHandle(), BIT_LINK, eSetBits);
}

// The client's task (3.5 KB internal stack): copy into VOICE_RX_BUF and return.
void HubAgent::onAudio(uint8_t channel, const uint8_t* data, size_t len, bool start, void* ctx) {
    auto* self = static_cast<HubAgent*>(ctx);
    if (channel != CHANNEL_VOICE || !self->m_accept_audio || self->m_dropping || len == 0) return;
    auto& bm = BufferManager::getInstance();
    if (!self->m_reply_audio.exchange(true)) {
        bm.flush(Buffers::VOICE_RX_BUF);   // a stale reply's tail
        if (self->getHandle()) xTaskNotify(self->getHandle(), BIT_REPLY_STARTED, eSetBits);
    }
    if (start) {
        const int64_t now = esp_timer_get_time();
        const int64_t last = self->m_reply_last_us.exchange(now);
        if (self->m_reply_first_us.load() == 0) {
            self->m_reply_first_us = now;
        } else if (last && now - last > self->m_reply_max_gap_us.load()) {
            self->m_reply_max_gap_us = now - last;
        }
    }
    self->m_reply_bytes += len;
    // The hub sends at most ~1.5 s ahead and the buffer holds ~5 s: a full
    // buffer means playback stalled. Never block the link.
    if (!bm.send(Buffers::VOICE_RX_BUF, data, len, pdMS_TO_TICKS(VOICE_SEND_WAIT_MS))) {
        self->m_reply_dropped += len;
    }
}

void HubAgent::replyStarted() {
    {
        std::lock_guard<std::mutex> lock(m_turn_mutex);
        m_reply_wait_us = 0;
        if (m_hub_tool_us && m_hub_tool_turn_ended) {
            // The hub tool's answer is playing.
            LOGI_NET("Hub tool answered after %lld ms", (esp_timer_get_time() - m_hub_tool_us) / 1000);
            m_hub_tool_us = 0;
            if (m_voice_session) m_voice_session->onHubToolEnded();
        }
    }
    if (!m_accept_audio || sysdb.assistantSpeaking()) return;
    sysdb.mutate([](SystemState& s) {
        s.assistant.session_state = AssistantState::AssistantSpeaking;
        s.assistant.visual_state  = AssistantVisualState::Speaking;
        s.audio.assistant_speaking = true;
    });
    AudioOrchestrator::getInstance().notifyVoiceStarted();
}

// Logs the reply's delivery, like GeminiProtocol's line (24 kHz 16-bit mono
// is 48 bytes per ms).
void HubAgent::replyEnded(const char* how) {
    m_reply_audio = false;
    const int64_t first = m_reply_first_us.exchange(0);
    const int64_t last = m_reply_last_us.exchange(0);
    const int64_t gap = m_reply_max_gap_us.exchange(0);
    const uint32_t bytes = m_reply_bytes.exchange(0);
    const uint32_t dropped = m_reply_dropped.exchange(0);
    if (bytes == 0) return;
    const uint32_t audio_ms = bytes / 48;
    const uint32_t span_ms = (uint32_t)((last - first) / 1000);
    LOGI_NET("Reply delivery (hub, %s): ~%u ms audio over %u ms (%u.%02ux real time), largest gap %u ms, "
             "dropped %u ms",
             how, (unsigned)audio_ms, (unsigned)span_ms,
             span_ms ? (unsigned)(audio_ms / span_ms) : 0u,
             span_ms ? (unsigned)(audio_ms * 100 / span_ms % 100) : 0u,
             (unsigned)(gap / 1000), (unsigned)(dropped / 48));
}

void HubAgent::handleMessage(const std::string& text) {
    JsonDocument doc;
    if (deserializeJson(doc, text)) {
        LOGW_NET("Unreadable hub message (%u bytes)", (unsigned)text.size());
        return;
    }
    const char* type = doc["type"] | "";
    if (!m_session) {
        return;   // a late message of a session already over
    }

    if (strcmp(type, "session_ready") == 0) {
        auto assistant_state = sysdb.snapshot().assistant.session_state;
        if (assistant_state == AssistantState::Idle || assistant_state == AssistantState::ErrorCooldown ||
            assistant_state == AssistantState::Closing) {
            LOGW_NET("Hub session ready received while assistant state is not active (state=%d); ending orphan session",
                     static_cast<int>(assistant_state));
            endSession();
            return;
        }
        m_ready = true;
        LOGI_NET("Hub session ready%s", (doc["resumed"] | false) ? " (conversation resumed)" : "");
        sysdb.mutate([](SystemState& s) { s.assistant.ws_state = WsState::CONNECTED; });
        std::string pending;
        {
            std::lock_guard<std::mutex> lock(m_turn_mutex);
            pending.swap(m_pending_turn);
        }
        if (!pending.empty()) sendTextTurn(pending);
    } else if (strcmp(type, "transcription") == 0) {
        const char* role = doc["role"] | "";
        const char* t = doc["text"] | "";
        bool user = strcmp(role, "user") == 0;
        // Gemini heard the person, so a reply follows (possibly seconds later).
        if (user) expectReply();
        if (user && t[0]) VoiceAgent::noteInputWords();
        if (t[0] && m_record_transcripts) {
            TranscriptLog::instance().append(user ? TranscriptLog::Role::User : TranscriptLog::Role::Model,
                                             t, strlen(t));
        }
    } else if (strcmp(type, "line_open") == 0) {
        // The voice line to the PC opened (hub: pkg/hub/line.go): the mic
        // goes there, and the session stays open however quiet it is.
        LOGI_NET("The voice line is open.");
        AssistantService::setLine(true);
    } else if (strcmp(type, "line_close") == 0) {
        LOGI_NET("The voice line closed (%s).", doc["reason"] | "");
        AssistantService::setLine(false);
        AssistantService::closeNow();
    } else if (strcmp(type, "end_after_reply") == 0) {
        // A music command ran on the hub: voice_session decides what
        // follows (today: close once the reply has played, as in direct
        // mode; the music may be on another speaker that the mic hears).
        LOGI_NET("The hub ran a music command.");
        if (m_voice_session) m_voice_session->onHubMusicDone();
    } else if (strcmp(type, "reply_owed") == 0) {
        // A tool runs on the hub (music, Bluetooth, MCP); its answer goes to
        // Gemini, not here. The turn that called it ends first (Gemini
        // sends turnComplete right after the call, measured with
        // gemini-3.8-live: a Bluetooth scan took 10.4 s after it, and the
        // session had closed on silence 3 s after that turn_complete).
        // reply_owed also comes ahead of audio the hub still has queued (a
        // "let me check" said before the call). So the tool counts as
        // running until reply audio starts after that turn has ended: the
        // answer.
        expectReply();
        {
            std::lock_guard<std::mutex> lock(m_turn_mutex);
            m_hub_tool_us = esp_timer_get_time();
            m_hub_tool_turn_ended = false;
        }
        if (m_voice_session) m_voice_session->onHubToolStarted(doc["name"] | "tool", doc["kind"] | "other");
    } else if (strcmp(type, "tool_call") == 0) {
        const char* id = doc["id"] | "";
        const char* tool = doc["name"] | "";
        if (id[0] && dispatchToolCall(id, tool, doc["args"].as<JsonObjectConst>())) {
            expectReply();   // the model answers after our tool_response
        }
    } else if (strcmp(type, "turn_complete") == 0) {
        LOGI_NET("Assistant turn complete");
        replyEnded("complete");
        m_dropping = false;
        m_turns_completed++;
        {
            std::lock_guard<std::mutex> lock(m_turn_mutex);
            m_reply_wait_us = 0;
            if (m_hub_tool_us) m_hub_tool_turn_ended = true;
        }
        TranscriptLog::instance().closeTurn();
        sysdb.mutate([](SystemState& s) { s.audio.turn_complete_pending = true; });
    } else if (strcmp(type, "interrupted") == 0) {
        // Barge-in heard by Gemini: drop what is queued; the drain after
        // turn_complete_pending ends the voice.
        LOGI_NET("Reply interrupted by the user.");
        replyEnded("interrupted");
        m_dropping = false;
        BufferManager::getInstance().flush(Buffers::VOICE_RX_BUF);
        sysdb.mutate([](SystemState& s) {
            if (s.audio.assistant_speaking) s.audio.turn_complete_pending = true;
        });
    } else if (strcmp(type, "session_error") == 0) {
        // Gemini's close code and reason as the hub saw them (older hubs
        // send the reason only).
        LOGW_NET("Hub session error: %d %s", doc["code"] | 0, doc["reason"] | "?");
        reportSessionError(doc["code"] | 0, doc["reason"] | "");
        failSession("the hub ended the session");
    } else {
        LOGD_NET("Ignoring hub message '%s'", type);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Task
// ─────────────────────────────────────────────────────────────────────────────

void HubAgent::run() {
    while (m_running) {
        uint32_t bits = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY) != pdTRUE) continue;

        if (bits & BIT_REPLY_STARTED) replyStarted();
        if (bits & BIT_RX) {
            std::string* msg = nullptr;
            while (xQueueReceive(m_rx_queue, &msg, 0) == pdTRUE) {
                handleMessage(*msg);
                delete msg;
            }
        }
        if ((bits & BIT_LINK) && m_session && !HubLink::getInstance().isUp()) {
            reportSessionError(-1, "the hub link dropped");
            failSession("the hub link dropped");
        }
        uint32_t db_changed = bits & ~(BIT_RX | BIT_REPLY_STARTED | BIT_LINK);
        if (db_changed) {
            m_last_changed = db_changed;
            onStateChanged(db_changed, sysdb.snapshot());
        }
    }
}

} // namespace Services
