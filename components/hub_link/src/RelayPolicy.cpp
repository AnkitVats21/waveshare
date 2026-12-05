#include "hub_link/RelayPolicy.h"

#include <cstring>

namespace Services::relay {

namespace {

const char* const HOSTS[] = {
    "youtube.com", "youtube-nocookie.com", "youtu.be", "googlevideo.com", "ytimg.com", "ggpht.com", "googleapis.com",
};

bool endsWith(const std::string& s, const char* suffix) {
    size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// Only letters, digits, dots and dashes; then not an IPv4 address (an IPv6
// one has colons, refused by the first rule).
bool hostName(const std::string& host) {
    bool letter = false;
    for (char c : host) {
        if (c >= 'a' && c <= 'z') {
            letter = true;
        } else if (!((c >= '0' && c <= '9') || c == '.' || c == '-')) {
            return false;
        }
    }
    return letter;
}

} // namespace

std::string normalizeHost(const std::string& host) {
    std::string out = host;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (!out.empty() && out.back() == '.') out.pop_back();
    return out;
}

bool allowed(const std::string& host, int port) {
    if (port != 443 || !hostName(host)) return false;
    for (const char* domain : HOSTS) {
        if (host == domain) return true;
        std::string dotted = std::string(".") + domain;
        if (endsWith(host, dotted.c_str())) return true;
    }
    return false;
}

bool publicV4(const uint8_t a[4]) {
    if (a[0] == 0 || a[0] == 10 || a[0] == 127 || a[0] >= 224) return false;  // this net, private, loopback, multicast, reserved
    if (a[0] == 100 && (a[1] & 0xc0) == 64) return false;                     // CGNAT, Tailscale
    if (a[0] == 169 && a[1] == 254) return false;                             // link-local
    if (a[0] == 172 && (a[1] & 0xf0) == 16) return false;                     // private
    if (a[0] == 192 && a[1] == 168) return false;                             // private
    if (a[0] == 192 && a[1] == 0 && (a[2] == 0 || a[2] == 2)) return false;   // IETF, documentation
    if (a[0] == 198 && (a[1] & 0xfe) == 18) return false;                     // benchmarking
    if (a[0] == 198 && a[1] == 51 && a[2] == 100) return false;               // documentation
    if (a[0] == 203 && a[1] == 0 && a[2] == 113) return false;                // documentation
    return true;
}

bool publicV6(const uint8_t a[16]) {
    static const uint8_t zeros[10] = {};
    // ::ffff:a.b.c.d (IPv4-mapped): the IPv4 rules.
    if (memcmp(a, zeros, 10) == 0 && a[10] == 0xff && a[11] == 0xff) return publicV4(a + 12);
    // ::/96 (unspecified, loopback, IPv4-compatible).
    if (memcmp(a, zeros, 10) == 0 && a[10] == 0 && a[11] == 0) return false;
    // 64:ff9b::/96 (NAT64): the IPv4 inside.
    static const uint8_t nat64[12] = {0x00, 0x64, 0xff, 0x9b};
    if (memcmp(a, nat64, 12) == 0) return publicV4(a + 12);
    // 2002::/16 (6to4): the IPv4 inside.
    if (a[0] == 0x20 && a[1] == 0x02) return publicV4(a + 2);
    if (a[0] == 0xff) return false;                                  // multicast
    if ((a[0] & 0xfe) == 0xfc) return false;                         // unique local
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) return false;         // link-local
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0xc0) return false;         // site-local
    if (a[0] == 0x20 && a[1] == 0x01 && a[2] == 0x0d && a[3] == 0xb8) return false;  // documentation
    return true;
}

} // namespace Services::relay
