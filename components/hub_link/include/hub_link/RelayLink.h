#pragma once

#include "hub_link/RelayPolicy.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace Services {

/**
 * @brief The relay role (nexus docs/PROTOCOL.md section 8): this board lends
 * a hub in a datacenter its home internet connection for YouTube.
 *
 * Its own WebSocket (usually wss://hub.wiztex.in/hub/relay), apart from the
 * HubLink, with its own token (NVS relay_token). The URL is the relay_url
 * setting; "" turns it off. The hub opens TCP streams through it; this board
 * decides what they may reach (RelayPolicy: YouTube names, port 443, public
 * addresses) and copies bytes. TLS runs end to end: nothing here reads them.
 *
 * One task (stack in PSRAM) holds the streams: non-blocking sockets and a
 * select() that wakes every 20 ms while any is open. Data from the hub
 * arrives on the client's task and waits in the stream's buffer (PSRAM, at
 * most WINDOW bytes, as the hub may not send more before an ack).
 */
class RelayLink {
public:
    static RelayLink& getInstance();

    // main wires this before start(): the relay_url setting.
    using UrlFn = std::string (*)();
    void setUrlSource(UrlFn source) { m_url_source = source; }

    void start();
    // relay_url or the token changed: drop the link and connect again.
    void reconfigure();

    struct Status {
        bool enabled = false;        // relay_url is set
        bool up = false;             // welcomed by the hub
        bool connected = false;
        std::string url;
        std::string last_error;
        int streams = 0;             // open now
        uint32_t opened = 0;         // since boot
        uint32_t refused = 0;        // not allowed or failed to connect
        uint64_t bytes_up = 0;       // host to hub
        uint64_t bytes_down = 0;     // hub to host
    };
    Status status();

private:
    RelayLink() = default;
    RelayLink(const RelayLink&) = delete;
    RelayLink& operator=(const RelayLink&) = delete;

    struct Stream {
        uint32_t id = 0;
        int fd = -1;                 // -1: slot free
        bool connecting = false;
        int64_t deadline_us = 0;     // connect must finish by then
        size_t credit = 0;           // bytes we may still send to the hub
        // Under m_streams_mutex: the client task appends, the relay task writes out.
        std::string to_host;
        bool overrun = false;
    };

    static void taskEntry(void* arg);
    void run();
    bool open(const std::string& url);
    void close();
    void sendHello();
    void handleMessage(const std::string& text);
    void setError(const std::string& error);

    // Streams (relay task).
    void openStream(uint32_t id, const std::string& host, int port);
    void closeStream(Stream& s, const char* reason);  // reason null: the hub closed it
    void closeAll();
    void pumpStreams(int64_t now_us);
    Stream* find(uint32_t id);   // relay task, or the client task under m_streams_mutex

    bool sendText(const std::string& text);
    bool sendBinary(const uint8_t* frame, size_t len);
    void sendClose(uint32_t id, const char* reason);
    void sendAck(uint32_t id, size_t bytes);

    static void onEvent(void* arg, esp_event_base_t base, int32_t id, void* data);
    void onBinary(const uint8_t* p, size_t len, bool start);

    UrlFn m_url_source = nullptr;
    TaskHandle_t m_task = nullptr;
    QueueHandle_t m_rx_queue = nullptr;   // std::string* text frames for the task

    std::mutex m_client_mutex;            // m_client, against close()
    esp_websocket_client_handle_t m_client = nullptr;
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_up{false};
    bool m_rejected = false;              // run() only

    std::mutex m_streams_mutex;
    Stream m_streams[relay::STREAMS];
    uint8_t* m_frame = nullptr;           // HEADER + CHUNK, PSRAM; relay task only

    std::mutex m_status_mutex;
    std::string m_url;
    std::string m_last_error;
    std::atomic<uint32_t> m_opened{0};
    std::atomic<uint32_t> m_refused{0};
    std::atomic<uint64_t> m_bytes_up{0};
    std::atomic<uint64_t> m_bytes_down{0};

    // Client task only: the frame being received.
    std::string m_rx;
    bool m_rx_dropping = false;
    bool m_rx_binary = false;
    uint8_t m_rx_header[relay::HEADER] = {};
    size_t m_rx_header_len = 0;

    static constexpr uint32_t BIT_CONNECTED   = 1u << 0;
    static constexpr uint32_t BIT_DOWN        = 1u << 1;
    static constexpr uint32_t BIT_RX          = 1u << 2;
    static constexpr uint32_t BIT_RECONFIGURE = 1u << 3;

    static constexpr size_t MAX_RX_FRAME = 2048;            // relay messages are small
    static constexpr int RX_QUEUE_LEN = 64;           // acks: up to WINDOW/CHUNK a stream
    static constexpr uint32_t TASK_STACK = 6 * 1024;        // PSRAM
    static constexpr int CLIENT_TASK_STACK = 3584;          // internal; ws://
    static constexpr int CLIENT_TASK_STACK_WSS = 8192;      // internal; the TLS handshake needs it
    static constexpr int CLIENT_BUFFER = 4608;              // PSRAM (above SPIRAM_MALLOC_ALWAYSINTERNAL)
    static constexpr uint32_t IDLE_WAIT_MS = 5000;
    static constexpr int SELECT_MS = 20;                    // while streams are open
    static constexpr int64_t CONNECT_TIMEOUT_US = 10LL * 1000 * 1000;
    static constexpr uint32_t SEND_TIMEOUT_MS = 5000;
    static constexpr uint32_t RETRY_MS = 30 * 1000;
    static constexpr uint32_t REJECTED_RETRY_MS = 5 * 60 * 1000;
    static constexpr int RECONNECT_MS = 10000;
    static constexpr int PROTOCOL_VERSION = 2;
    static constexpr const char* TAG = "RelayLink";
};

} // namespace Services
