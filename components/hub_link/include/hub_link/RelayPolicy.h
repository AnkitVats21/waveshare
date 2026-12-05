#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// What the relay role connects to (nexus docs/PROTOCOL.md section 8). The
// board decides, never the hub: YouTube host names on port 443, resolved
// here and only to public addresses. Free of ESP-IDF calls (host-tested).
namespace Services::relay {

inline constexpr int STREAMS = 4;               // open at once
inline constexpr size_t WINDOW = 64 * 1024;     // bytes in flight on a stream, each way; only hub-to-host bytes wait here (PSRAM)
inline constexpr size_t CHUNK = 4096;           // most bytes read from a host at once
inline constexpr uint8_t CHANNEL = 3;           // binary frames: [3][0][stream, 4 bytes BE][bytes]
inline constexpr size_t HEADER = 6;

// Lowercase, without a trailing dot.
std::string normalizeHost(const std::string& host);

// A YouTube host name (not an address) and port 443; host normalized.
bool allowed(const std::string& host, int port);

// An address on the internet: not private, loopback, link-local, CGNAT,
// multicast, reserved or documentation. Bytes in network order.
bool publicV4(const uint8_t a[4]);
bool publicV6(const uint8_t a[16]);

} // namespace Services::relay
