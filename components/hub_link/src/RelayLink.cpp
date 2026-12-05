#include "hub_link/RelayLink.h"

#include "credentials/Credentials.h"
#include "core_sysdb/EmbeddedSysDb.h"
#include "core_sysdb/thread_config.h"

#include <ArduinoJson.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace Services {

namespace {

std::string urlHost(const std::string& url) {
    size_t start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    size_t end = url.find_first_of("/:", start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

// A public address of host, IPv4 first; false if it has none.
bool resolve(const std::string& host, int port, sockaddr_storage& out, socklen_t& out_len) {
    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    bool found = false;
    for (int want : {AF_INET, AF_INET6}) {
        for (addrinfo* a = res; a && !found; a = a->ai_next) {
            if (a->ai_family != want) continue;
            if (want == AF_INET) {
                auto* in = reinterpret_cast<sockaddr_in*>(a->ai_addr);
                if (!relay::publicV4(reinterpret_cast<const uint8_t*>(&in->sin_addr.s_addr))) continue;
                sockaddr_in addr = *in;
                addr.sin_port = htons(port);
                memcpy(&out, &addr, sizeof(addr));
                out_len = sizeof(addr);
            } else {
                auto* in6 = reinterpret_cast<sockaddr_in6*>(a->ai_addr);
                if (!relay::publicV6(reinterpret_cast<const uint8_t*>(&in6->sin6_addr))) continue;
                sockaddr_in6 addr = *in6;
                addr.sin6_port = htons(port);
                memcpy(&out, &addr, sizeof(addr));
                out_len = sizeof(addr);
            }
            found = true;
        }
    }
    freeaddrinfo(res);
    return found;
}

} // namespace

RelayLink& RelayLink::getInstance() {
    static RelayLink s_instance;
    return s_instance;
}

void RelayLink::start() {
    if (m_task) return;
    m_frame = static_cast<uint8_t*>(heap_caps_malloc(relay::HEADER + relay::CHUNK, MALLOC_CAP_SPIRAM));
    m_rx_queue = xQueueCreate(RX_QUEUE_LEN, sizeof(std::string*));
    if (!m_frame || !m_rx_queue ||
        xTaskCreatePinnedToCoreWithCaps(taskEntry, "relay_link", TASK_STACK, this, ThreadConfig::LOW, &m_task,
                                        ThreadConfig::CORE_NETWORK, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "Could not start the relay link task");
        m_task = nullptr;
    }
}

void RelayLink::reconfigure() {
    if (m_task) xTaskNotify(m_task, BIT_RECONFIGURE, eSetBits);
}

RelayLink::Status RelayLink::status() {
    Status s;
    s.up = m_up.load();
    s.connected = m_connected.load();
    s.opened = m_opened.load();
    s.refused = m_refused.load();
    s.bytes_up = m_bytes_up.load();
    s.bytes_down = m_bytes_down.load();
    {
        std::lock_guard<std::mutex> lock(m_streams_mutex);
        for (const Stream& st : m_streams) s.streams += st.fd >= 0;
    }
    std::lock_guard<std::mutex> lock(m_status_mutex);
    s.url = m_url;
    s.enabled = !m_url.empty();
    s.last_error = m_last_error;
    return s;
}

void RelayLink::setError(const std::string& error) {
    std::lock_guard<std::mutex> lock(m_status_mutex);
    m_last_error = error;
}

// ─────────────────────────────────────────────────────────────────────────────
// The link
// ─────────────────────────────────────────────────────────────────────────────

void RelayLink::taskEntry(void* arg) {
    static_cast<RelayLink*>(arg)->run();
}

void RelayLink::run() {
    int64_t retry_at_us = 0;
    for (;;) {
        bool busy = false;
        for (const Stream& s : m_streams) busy |= s.fd >= 0;
        int64_t now = esp_timer_get_time();
        uint32_t wait_ms = busy ? 0 : IDLE_WAIT_MS;
        if (!busy && !m_client && retry_at_us > now) {
            wait_ms = std::min<int64_t>(wait_ms, (retry_at_us - now) / 1000 + 1);
        }
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(wait_ms));

        if (bits & BIT_RECONFIGURE) {
            ESP_LOGI(TAG, "Settings changed; reconnecting");
            close();
            m_rejected = false;
            retry_at_us = 0;
        }
        if (bits & BIT_DOWN) closeAll();
        if ((bits & BIT_CONNECTED) && m_connected.load()) sendHello();
        std::string* frame = nullptr;
        while (xQueueReceive(m_rx_queue, &frame, 0) == pdTRUE) {
            handleMessage(*frame);
            delete frame;
        }
        now = esp_timer_get_time();
        if (busy) pumpStreams(now);   // waits up to SELECT_MS

        if (m_rejected) {
            // A wrong token stays wrong: try again much later (or on reconfigure).
            close();
            m_rejected = false;
            retry_at_us = now + REJECTED_RETRY_MS * 1000LL;
            continue;
        }
        if (m_client || now < retry_at_us) continue;

        std::string url = m_url_source ? m_url_source() : "";
        {
            std::lock_guard<std::mutex> lock(m_status_mutex);
            m_url = url;
        }
        if (url.empty() || !EmbeddedSysDb::getInstance().wifiConnected()) continue;
        if (credentials::relayToken().empty()) {
            setError("no relay token");
            retry_at_us = now + RETRY_MS * 1000LL;
            continue;
        }
        if (!open(url)) retry_at_us = now + RETRY_MS * 1000LL;
    }
}

bool RelayLink::open(const std::string& url) {
    bool is_wss = strncmp(url.c_str(), "wss://", 6) == 0;
    esp_websocket_client_config_t cfg = {};
    cfg.uri = url.c_str();
    cfg.task_name = "relay_ws";
    cfg.task_stack = is_wss ? CLIENT_TASK_STACK_WSS : CLIENT_TASK_STACK;
    cfg.task_prio = ThreadConfig::NORMAL;
    cfg.task_core_id = ThreadConfig::CORE_NETWORK;
    cfg.task_core_id_set = true;
    cfg.buffer_size = CLIENT_BUFFER;
    cfg.reconnect_timeout_ms = RECONNECT_MS;
    cfg.network_timeout_ms = 10000;
    cfg.ping_interval_sec = 15;
    cfg.pingpong_timeout_sec = 45;
    if (is_wss) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.skip_cert_common_name_check = false;
    }
    esp_websocket_client_handle_t client = esp_websocket_client_init(&cfg);
    if (!client) {
        setError("client init failed");
        return false;
    }
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, onEvent, this);
    {
        std::lock_guard<std::mutex> lock(m_client_mutex);
        m_client = client;
    }
    if (esp_websocket_client_start(client) != ESP_OK) {
        setError("client start failed");
        close();
        return false;
    }
    ESP_LOGI(TAG, "Connecting to the relay hub at %s", urlHost(url).c_str());
    return true;
}

void RelayLink::close() {
    closeAll();
    std::lock_guard<std::mutex> lock(m_client_mutex);
    if (!m_client) return;
    m_up = false;
    m_connected = false;
    esp_websocket_client_destroy(m_client);
    m_client = nullptr;
    m_rx.clear();
    m_rx_dropping = false;
    m_rx_binary = false;
}

void RelayLink::sendHello() {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char id[20];
    snprintf(id, sizeof(id), "%02x%02x%02x%02x%02x%02x-relay", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_app_desc_t* app = esp_app_get_description();

    JsonDocument doc;
    doc["type"] = "hello";
    doc["proto"] = PROTOCOL_VERSION;
    doc["id"] = id;
    doc["name"] = "Nexus (relay)";
    doc["kind"] = "esp32-s3";
    doc["fw"] = app ? app->version : "unknown";
    doc["token"] = credentials::relayToken();
    JsonObject role = doc["roles"]["relay"].to<JsonObject>();
    role["streams"] = relay::STREAMS;
    role["window"] = relay::WINDOW;
    // A backup: the hub prefers a faster edge (the Pi's Orbit) while one is up.
    role["backup"] = true;
    std::string out;
    serializeJson(doc, out);

    std::lock_guard<std::mutex> lock(m_client_mutex);
    if (m_client && esp_websocket_client_send_text(m_client, out.data(), out.size(), pdMS_TO_TICKS(2000)) < 0) {
        ESP_LOGW(TAG, "Hello not sent");
    }
}

void RelayLink::handleMessage(const std::string& text) {
    JsonDocument doc;
    if (deserializeJson(doc, text)) return;
    const char* type = doc["type"] | "";
    uint32_t id = doc["stream"] | 0u;
    if (strcmp(type, "relay_open") == 0) {
        openStream(id, doc["host"] | "", doc["port"] | 0);
    } else if (strcmp(type, "relay_ack") == 0) {
        Stream* s = find(id);
        if (s) s->credit = std::min<size_t>(relay::WINDOW, s->credit + doc["bytes"].as<uint32_t>());
    } else if (strcmp(type, "relay_close") == 0) {
        Stream* s = find(id);
        if (s) closeStream(*s, nullptr);
    } else if (strcmp(type, "welcome") == 0) {
        m_up = true;
        setError("");
        ESP_LOGI(TAG, "Relay up: lending this connection (%s). Free internal heap: %u B", doc["hub"] | "?",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    } else if (strcmp(type, "rejected") == 0) {
        const char* reason = doc["reason"] | "rejected";
        ESP_LOGW(TAG, "The relay hub refused the board: %s", reason);
        setError(reason);
        m_rejected = true;
    }
}

bool RelayLink::sendText(const std::string& text) {
    std::lock_guard<std::mutex> lock(m_client_mutex);
    if (!m_client || !m_up.load()) return false;
    return esp_websocket_client_send_text(m_client, text.data(), text.size(), pdMS_TO_TICKS(SEND_TIMEOUT_MS)) ==
           static_cast<int>(text.size());
}

bool RelayLink::sendBinary(const uint8_t* frame, size_t len) {
    std::lock_guard<std::mutex> lock(m_client_mutex);
    if (!m_client || !m_up.load()) return false;
    return esp_websocket_client_send_bin(m_client, reinterpret_cast<const char*>(frame), len,
                                         pdMS_TO_TICKS(SEND_TIMEOUT_MS)) == static_cast<int>(len);
}

void RelayLink::sendClose(uint32_t id, const char* reason) {
    char buf[160];
    JsonDocument doc;
    doc["type"] = "relay_close";
    doc["stream"] = id;
    if (reason && reason[0]) doc["reason"] = reason;
    size_t n = serializeJson(doc, buf, sizeof(buf));
    sendText(std::string(buf, n));
}

void RelayLink::sendAck(uint32_t id, size_t bytes) {
    char buf[80];
    int n = snprintf(buf, sizeof(buf), "{\"type\":\"relay_ack\",\"stream\":%lu,\"bytes\":%u}", (unsigned long)id,
                     (unsigned)bytes);
    sendText(std::string(buf, n));
}

// ─────────────────────────────────────────────────────────────────────────────
// Streams (relay task)
// ─────────────────────────────────────────────────────────────────────────────

RelayLink::Stream* RelayLink::find(uint32_t id) {
    for (Stream& s : m_streams) {
        if (s.fd >= 0 && s.id == id) return &s;
    }
    return nullptr;
}

void RelayLink::openStream(uint32_t id, const std::string& raw_host, int port) {
    std::string host = relay::normalizeHost(raw_host);
    auto refuse = [&](const char* reason) {
        ++m_refused;
        ESP_LOGI(TAG, "Stream %lu to %s:%d refused: %s", (unsigned long)id, host.c_str(), port, reason);
        sendClose(id, reason);
    };
    if (find(id)) return refuse("stream already open");
    if (!relay::allowed(host, port)) return refuse("not allowed");
    Stream* slot = nullptr;
    for (Stream& s : m_streams) {
        if (s.fd < 0) {
            slot = &s;
            break;
        }
    }
    if (!slot) return refuse("too many streams");

    sockaddr_storage addr = {};
    socklen_t addr_len = 0;
    if (!resolve(host, port, addr, addr_len)) return refuse("no public address");
    int fd = socket(addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return refuse("out of sockets");
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), addr_len);
    if (rc != 0 && errno != EINPROGRESS) {
        ::close(fd);
        return refuse("connect failed");
    }
    std::lock_guard<std::mutex> lock(m_streams_mutex);
    slot->id = id;
    slot->fd = fd;
    slot->connecting = true;   // even if connect finished: select says so at once
    slot->deadline_us = esp_timer_get_time() + CONNECT_TIMEOUT_US;
    slot->credit = relay::WINDOW;
    slot->to_host.clear();
    slot->overrun = false;
}

void RelayLink::closeStream(Stream& s, const char* reason) {
    uint32_t id = s.id;
    {
        std::lock_guard<std::mutex> lock(m_streams_mutex);
        if (s.fd < 0) return;
        ::close(s.fd);
        s.fd = -1;
        s.to_host.clear();
        s.to_host.shrink_to_fit();
        s.overrun = false;
    }
    if (reason) sendClose(id, reason);
}

void RelayLink::closeAll() {
    for (Stream& s : m_streams) closeStream(s, nullptr);
}

void RelayLink::pumpStreams(int64_t now_us) {
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    int max_fd = -1;
    for (Stream& s : m_streams) {
        if (s.fd < 0) continue;
        bool pending, overrun;
        {
            std::lock_guard<std::mutex> lock(m_streams_mutex);
            pending = !s.to_host.empty();
            overrun = s.overrun;
        }
        if (overrun) {
            closeStream(s, "window overrun");
            continue;
        }
        if (s.connecting) {
            if (now_us > s.deadline_us) {
                ++m_refused;
                closeStream(s, "connect timed out");
                continue;
            }
            FD_SET(s.fd, &wr);
        } else {
            if (s.credit > 0) FD_SET(s.fd, &rd);
            if (pending) FD_SET(s.fd, &wr);
        }
        max_fd = std::max(max_fd, s.fd);
    }
    if (max_fd < 0) return;
    timeval tv = {0, SELECT_MS * 1000};
    if (select(max_fd + 1, &rd, &wr, nullptr, &tv) <= 0) return;

    for (Stream& s : m_streams) {
        if (s.fd < 0) continue;
        if (s.connecting) {
            if (!FD_ISSET(s.fd, &wr)) continue;
            int err = 0;
            socklen_t len = sizeof(err);
            getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &err, &len);
            if (err != 0) {
                ++m_refused;
                closeStream(s, "connect failed");
                continue;
            }
            s.connecting = false;
            ++m_opened;
            char buf[64];
            int n = snprintf(buf, sizeof(buf), "{\"type\":\"relay_opened\",\"stream\":%lu}", (unsigned long)s.id);
            sendText(std::string(buf, n));
            continue;
        }
        // Hub to host: write what waits, then ack it.
        if (FD_ISSET(s.fd, &wr)) {
            ssize_t n;
            {
                std::lock_guard<std::mutex> lock(m_streams_mutex);
                n = send(s.fd, s.to_host.data(), s.to_host.size(), MSG_DONTWAIT);
                if (n > 0) s.to_host.erase(0, n);
            }
            if (n > 0) {
                m_bytes_down += n;
                sendAck(s.id, n);
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                closeStream(s, "write failed");
                continue;
            }
        }
        // Host to hub, as far as the credit goes.
        if (FD_ISSET(s.fd, &rd) && s.credit > 0) {
            size_t room = std::min(s.credit, relay::CHUNK);
            ssize_t n = recv(s.fd, m_frame + relay::HEADER, room, MSG_DONTWAIT);
            if (n == 0) {
                closeStream(s, "closed");
            } else if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) closeStream(s, "read failed");
            } else {
                m_frame[0] = relay::CHANNEL;
                m_frame[1] = 0;
                m_frame[2] = s.id >> 24;
                m_frame[3] = s.id >> 16;
                m_frame[4] = s.id >> 8;
                m_frame[5] = s.id;
                s.credit -= n;
                m_bytes_up += n;
                if (!sendBinary(m_frame, relay::HEADER + n)) closeStream(s, nullptr);   // the link failed
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Client events (esp_websocket_client's task)
// ─────────────────────────────────────────────────────────────────────────────

// A piece of a binary frame: the header, then bytes for the stream's buffer.
void RelayLink::onBinary(const uint8_t* p, size_t len, bool start) {
    if (start) m_rx_header_len = 0;
    while (m_rx_header_len < relay::HEADER && len > 0) {
        m_rx_header[m_rx_header_len++] = *p++;
        --len;
    }
    if (m_rx_header_len < relay::HEADER || len == 0 || m_rx_header[0] != relay::CHANNEL) return;
    uint32_t id = (uint32_t(m_rx_header[2]) << 24) | (uint32_t(m_rx_header[3]) << 16) |
                  (uint32_t(m_rx_header[4]) << 8) | m_rx_header[5];
    std::lock_guard<std::mutex> lock(m_streams_mutex);
    Stream* s = find(id);
    if (!s || s->overrun) return;   // closed or unknown: dropped
    if (s->to_host.size() + len > relay::WINDOW) {
        s->overrun = true;
        return;
    }
    s->to_host.append(reinterpret_cast<const char*>(p), len);
}

void RelayLink::onEvent(void* arg, esp_event_base_t, int32_t id, void* data) {
    auto* self = static_cast<RelayLink*>(arg);
    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            self->m_connected = true;
            self->m_rx.clear();
            self->m_rx_dropping = false;
            self->m_rx_binary = false;
            xTaskNotify(self->m_task, BIT_CONNECTED, eSetBits);
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            if (self->m_connected.exchange(false) || self->m_up.load()) ESP_LOGI(TAG, "Relay link down");
            self->m_up = false;
            xTaskNotify(self->m_task, BIT_DOWN, eSetBits);
            break;

        case WEBSOCKET_EVENT_DATA: {
            auto* d = static_cast<esp_websocket_event_data_t*>(data);
            const auto* p = reinterpret_cast<const uint8_t*>(d->data_ptr);
            size_t len = d->data_len > 0 ? d->data_len : 0;
            if (d->op_code == 0x2 || (d->op_code == 0x0 && d->payload_offset > 0 && self->m_rx_binary)) {
                bool start = d->payload_offset == 0;
                if (start) self->m_rx_binary = true;
                self->onBinary(p, len, start);
                break;
            }
            if (d->op_code != 0x1 && !(d->op_code == 0x0 && d->payload_offset > 0)) break;   // text only
            self->m_rx_binary = false;
            if (d->payload_offset == 0) {
                self->m_rx.clear();
                self->m_rx_dropping = d->payload_len > static_cast<int>(MAX_RX_FRAME);
            }
            if (!self->m_rx_dropping && len > 0) self->m_rx.append(d->data_ptr, len);
            if (d->payload_offset + d->data_len < d->payload_len) break;   // more of this frame follows
            if (!self->m_rx_dropping && !self->m_rx.empty()) {
                auto* frame = new std::string(std::move(self->m_rx));
                if (xQueueSend(self->m_rx_queue, &frame, 0) == pdTRUE) {
                    xTaskNotify(self->m_task, BIT_RX, eSetBits);
                } else {
                    ESP_LOGW(TAG, "Message queue full; dropped a message");
                    delete frame;
                }
            }
            self->m_rx.clear();
            self->m_rx_dropping = false;
            break;
        }

        default:
            break;
    }
}

} // namespace Services
